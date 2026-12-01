#include "jmap/sync/MailboxFetch.h"

#include <QtGlobal>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace javelin::jmap::sync
{

    namespace
    {
        // Each chunked attempt restarts when the Mailbox state moves between calls.
        constexpr int maximumChunkedAttempts = 3;

        template <typename Response>
        [[nodiscard]] QCoro::Task<std::variant<Response, OperationError>>
        callSingle(javelin::jmap::api::MethodCaller& methodCaller,
                   const javelin::jmap::api::ApiRequestContext& apiRequestContext,
                   const std::optional<javelin::jmap::api::MethodRequest<Response>>& request,
                   const char* callId)
        {
            if (!request.has_value())
            {
                co_return OperationError{
                    .code = OperationErrorCode::InvalidRequest,
                    .message =
                        QStringLiteral("Failed to encode the %1 request.")
                            .arg(QString::fromStdString(std::string{
                                javelin::jmap::api::MethodResponseTraits<Response>::methodName})),
                };
            }
            javelin::jmap::api::RequestBuilder builder;
            builder.useCore().useMail();
            const auto handle = builder.call(*request, callId);
            const auto result = co_await methodCaller.call(apiRequestContext, builder);
            if (const auto* error = std::get_if<javelin::jmap::api::TransportError>(&result))
                co_return operationError(*error);
            if (const auto* error = std::get_if<javelin::jmap::api::AuthError>(&result))
                co_return operationError(*error);
            if (const auto* error = std::get_if<javelin::jmap::api::ProtocolError>(&result))
                co_return operationError(*error);
            const javelin::jmap::api::ResponseReader reader{
                std::get<javelin::jmap::api::ResponseEnvelope>(result)};
            auto parsed = reader.require(handle);
            if (const auto* error = std::get_if<javelin::jmap::api::ResponseReaderError>(&parsed))
                co_return operationError(*error);
            co_return std::get<Response>(std::move(parsed));
        }

        [[nodiscard]] QCoro::Task<std::variant<std::vector<std::string>, OperationError>>
        queryAllMailboxIds(javelin::jmap::api::MethodCaller& methodCaller,
                           const javelin::jmap::api::ApiRequestContext& apiRequestContext,
                           const std::string& remoteAccountId, const std::uint64_t pageLimit)
        {
            std::vector<std::string> ids;
            std::optional<std::string> queryState;
            while (true)
            {
                auto page =
                    co_await callSingle(methodCaller, apiRequestContext,
                                        javelin::jmap::api::mailboxQuery({
                                            .accountId = remoteAccountId,
                                            .position = static_cast<std::uint64_t>(ids.size()),
                                            .limit = pageLimit,
                                        }),
                                        "mailbox-ids");
                if (auto* error = std::get_if<OperationError>(&page))
                    co_return std::move(*error);
                auto& response = std::get<javelin::jmap::api::MailboxQueryResponse>(page);
                if (const auto accountError = validateResponseAccountId(
                        remoteAccountId, response.accountId, u"Mailbox/query"))
                    co_return *accountError;
                if (queryState.has_value() && *queryState != response.queryState)
                {
                    // The tree changed while paging; start over from the first page.
                    ids.clear();
                    queryState = std::nullopt;
                    continue;
                }
                queryState = response.queryState;
                if (response.position != ids.size())
                {
                    co_return OperationError{
                        .code = OperationErrorCode::ProtocolViolation,
                        .message =
                            QStringLiteral("Mailbox/query returned position %1 for a request "
                                           "at %2.")
                                .arg(response.position)
                                .arg(ids.size()),
                    };
                }
                const bool emptyPage = response.ids.empty();
                ids.insert(ids.end(), std::make_move_iterator(response.ids.begin()),
                           std::make_move_iterator(response.ids.end()));
                if (emptyPage || (response.total.has_value() && ids.size() >= *response.total))
                    co_return ids;
            }
        }
    } // namespace

    bool isRequestTooLarge(const javelin::jmap::api::ResponseReaderError& error)
    {
        return error.methodError.has_value() && error.methodError->type == "requestTooLarge";
    }

    QCoro::Task<MailboxFetchResult>
    fetchMailboxesInChunks(javelin::jmap::api::MethodCaller& methodCaller,
                           javelin::jmap::api::ApiRequestContext apiRequestContext,
                           std::string remoteAccountId)
    {
        if (!apiRequestContext.requestLimits.has_value() ||
            apiRequestContext.requestLimits->maxObjectsInGet == 0)
        {
            co_return OperationError{
                .code = OperationErrorCode::ProtocolViolation,
                .message =
                    QStringLiteral("The server refused Mailbox/get for every Mailbox without "
                                   "advertising maxObjectsInGet."),
            };
        }
        const auto chunkSize = apiRequestContext.requestLimits->maxObjectsInGet;

        for (int attempt = 0; attempt < maximumChunkedAttempts; ++attempt)
        {
            // The state is read before the ids are enumerated, so a Mailbox created after this
            // point moves every later chunk off this state and the attempt restarts.
            auto stateResult = co_await callSingle(methodCaller, apiRequestContext,
                                                   javelin::jmap::api::mailboxGet({
                                                       .accountId = remoteAccountId,
                                                       .ids = std::vector<std::string>{},
                                                       .idsReference = std::nullopt,
                                                       .properties = std::nullopt,
                                                   }),
                                                   "mailbox-state");
            if (auto* error = std::get_if<OperationError>(&stateResult))
                co_return std::move(*error);
            const auto& stateResponse =
                std::get<javelin::jmap::api::MailboxGetResponse>(stateResult);
            if (const auto accountError = validateResponseAccountId(
                    remoteAccountId, stateResponse.accountId, u"Mailbox/get"))
                co_return *accountError;

            auto idsResult = co_await queryAllMailboxIds(methodCaller, apiRequestContext,
                                                         remoteAccountId, chunkSize);
            if (auto* error = std::get_if<OperationError>(&idsResult))
                co_return std::move(*error);
            const auto& ids = std::get<std::vector<std::string>>(idsResult);

            javelin::jmap::api::MailboxGetResponse combined{.accountId = remoteAccountId,
                                                            .state = stateResponse.state,
                                                            .list = {},
                                                            .notFound = {}};
            combined.list.reserve(ids.size());
            bool stable = true;
            for (std::size_t offset = 0; offset < ids.size() && stable; offset += chunkSize)
            {
                const auto end = std::min<std::size_t>(ids.size(), offset + chunkSize);
                auto chunk =
                    co_await callSingle(methodCaller, apiRequestContext,
                                        javelin::jmap::api::mailboxGet({
                                            .accountId = remoteAccountId,
                                            .ids = std::vector<std::string>(
                                                ids.begin() + static_cast<std::ptrdiff_t>(offset),
                                                ids.begin() + static_cast<std::ptrdiff_t>(end)),
                                            .idsReference = std::nullopt,
                                            .properties = std::nullopt,
                                        }),
                                        "mailbox-chunk");
                if (auto* error = std::get_if<OperationError>(&chunk))
                    co_return std::move(*error);
                auto& response = std::get<javelin::jmap::api::MailboxGetResponse>(chunk);
                if (const auto accountError = validateResponseAccountId(
                        remoteAccountId, response.accountId, u"Mailbox/get"))
                    co_return *accountError;
                stable = response.state == combined.state && response.notFound.empty();
                combined.list.insert(combined.list.end(),
                                     std::make_move_iterator(response.list.begin()),
                                     std::make_move_iterator(response.list.end()));
            }
            if (stable)
                co_return combined;
            qInfo().noquote() << "Mailbox state moved during a chunked Mailbox fetch; retrying"
                              << QString::fromStdString(remoteAccountId) << "attempt"
                              << attempt + 1;
        }
        co_return OperationError{
            .code = OperationErrorCode::Conflict,
            .message = QStringLiteral("The Mailbox list kept changing while it was fetched."),
        };
    }

    QCoro::Task<MailboxFetchResult>
    fetchAllMailboxes(javelin::jmap::api::MethodCaller& methodCaller,
                      javelin::jmap::api::ApiRequestContext apiRequestContext,
                      std::string remoteAccountId)
    {
        const auto request = javelin::jmap::api::mailboxGet({
            .accountId = remoteAccountId,
            .ids = std::nullopt,
            .idsReference = std::nullopt,
            .properties = std::nullopt,
        });
        if (!request.has_value())
        {
            co_return OperationError{
                .code = OperationErrorCode::InvalidRequest,
                .message = QStringLiteral("Failed to encode the Mailbox/get request."),
            };
        }
        javelin::jmap::api::RequestBuilder builder;
        builder.useCore().useMail();
        const auto handle = builder.call(*request, "mailboxes");
        const auto result = co_await methodCaller.call(apiRequestContext, builder);
        if (const auto* error = std::get_if<javelin::jmap::api::TransportError>(&result))
            co_return operationError(*error);
        if (const auto* error = std::get_if<javelin::jmap::api::AuthError>(&result))
            co_return operationError(*error);
        if (const auto* error = std::get_if<javelin::jmap::api::ProtocolError>(&result))
            co_return operationError(*error);
        const javelin::jmap::api::ResponseReader reader{
            std::get<javelin::jmap::api::ResponseEnvelope>(result)};
        auto parsed = reader.require(handle);
        if (const auto* error = std::get_if<javelin::jmap::api::ResponseReaderError>(&parsed))
        {
            if (isRequestTooLarge(*error))
                co_return co_await fetchMailboxesInChunks(
                    methodCaller, std::move(apiRequestContext), std::move(remoteAccountId));
            co_return operationError(*error);
        }
        auto response = std::get<javelin::jmap::api::MailboxGetResponse>(std::move(parsed));
        if (const auto accountError =
                validateResponseAccountId(remoteAccountId, response.accountId, u"Mailbox/get"))
            co_return *accountError;
        co_return response;
    }

} // namespace javelin::jmap::sync
