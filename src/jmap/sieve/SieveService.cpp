#include "jmap/api/BlobUpload.h"
#include "jmap/sieve/SieveMutationEngine.h"
#include "jmap/sieve/SieveProtocolClient.h"

#include "jmap/api/MethodCaller.h"
#include "jmap/api/RequestBuilder.h"
#include "jmap/api/SessionClient.h"
#include "jmap/api/Transport.h"
#include "jmap/cache/SieveRepository.h"
#include "jmap/sieve/SieveMutationJournal.h"
#include "jmap/sync/ConsistencyDomain.h"

#include <glaze/glaze.hpp>

#include <QUrl>
#include <QUuid>

#include <algorithm>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace javelin::jmap::sieve::detail
{
    struct GetRequest
    {
        std::string accountId;
        std::optional<std::vector<std::string>> ids;
    };

    struct GetResponse
    {
        std::string accountId;
        std::string state;
        std::vector<SieveScript> list;
        std::vector<std::string> notFound;
    };

    struct ValidateRequest
    {
        std::string accountId;
        std::string blobId;
    };

    struct SetError
    {
        std::string type;
        std::optional<std::string> description;
    };

    struct ValidateResponse
    {
        std::string accountId;
        std::optional<SetError> error;
    };

    struct ScriptUpdate
    {
        std::string blobId;
    };

    struct ScriptCreate
    {
        std::optional<std::string> name;
        std::string blobId;
    };

    struct SetRequest
    {
        std::string accountId;
        std::optional<std::string> ifInState;
        std::optional<std::unordered_map<std::string, ScriptCreate>> create;
        std::optional<std::unordered_map<std::string, ScriptUpdate>> update;
        std::optional<std::vector<std::string>> destroy;
        std::optional<std::string> onSuccessActivateScript;
        std::optional<bool> onSuccessDeactivateScript;
    };

    struct SetResponse
    {
        std::string accountId;
        // RFC 8620 §5.3: null when the server does not know the previous state.
        std::optional<std::string> oldState;
        std::string newState;
        std::optional<std::unordered_map<std::string, SetError>> notUpdated;
        std::optional<std::unordered_map<std::string, SieveScript>> created;
        std::optional<std::unordered_map<std::string, std::optional<SieveScript>>> updated;
        std::optional<std::vector<std::string>> destroyed;
        std::optional<std::unordered_map<std::string, SetError>> notCreated;
        std::optional<std::unordered_map<std::string, SetError>> notDestroyed;
    };

    struct ResolvedContext
    {
        api::Session session;
        auth::AccountCredentials credentials;
        std::string sieveAccountId;
    };

    using ContextResult = std::variant<ResolvedContext, OperationError>;
    using UploadResult = std::variant<std::string, OperationError>;
} // namespace javelin::jmap::sieve::detail

template <> struct glz::meta<javelin::jmap::sieve::SieveScript>
{
    using T = javelin::jmap::sieve::SieveScript;
    static constexpr auto value =
        glz::object("id", &T::id, "name", &T::name, "blobId", &T::blobId, "isActive", &T::isActive);
};

template <> struct glz::meta<javelin::jmap::sieve::detail::GetRequest>
{
    using T = javelin::jmap::sieve::detail::GetRequest;
    static constexpr auto value = glz::object("accountId", &T::accountId, "ids", &T::ids);
};

template <> struct glz::meta<javelin::jmap::sieve::detail::GetResponse>
{
    using T = javelin::jmap::sieve::detail::GetResponse;
    static constexpr auto value = glz::object("accountId", &T::accountId, "state", &T::state,
                                              "list", &T::list, "notFound", &T::notFound);
};

template <> struct glz::meta<javelin::jmap::sieve::detail::ValidateRequest>
{
    using T = javelin::jmap::sieve::detail::ValidateRequest;
    static constexpr auto value = glz::object("accountId", &T::accountId, "blobId", &T::blobId);
};

template <> struct glz::meta<javelin::jmap::sieve::detail::SetError>
{
    using T = javelin::jmap::sieve::detail::SetError;
    static constexpr auto value = glz::object("type", &T::type, "description", &T::description);
};

template <> struct glz::meta<javelin::jmap::sieve::detail::ValidateResponse>
{
    using T = javelin::jmap::sieve::detail::ValidateResponse;
    static constexpr auto value = glz::object("accountId", &T::accountId, "error", &T::error);
};

template <> struct glz::meta<javelin::jmap::sieve::detail::ScriptUpdate>
{
    using T = javelin::jmap::sieve::detail::ScriptUpdate;
    static constexpr auto value = glz::object("blobId", &T::blobId);
};

template <> struct glz::meta<javelin::jmap::sieve::detail::ScriptCreate>
{
    using T = javelin::jmap::sieve::detail::ScriptCreate;
    static constexpr auto value = glz::object("name", &T::name, "blobId", &T::blobId);
};

template <> struct glz::meta<javelin::jmap::sieve::detail::SetRequest>
{
    using T = javelin::jmap::sieve::detail::SetRequest;
    static constexpr auto value = glz::object(
        "accountId", &T::accountId, "create", &T::create, "update", &T::update, "ifInState",
        &T::ifInState, "destroy", &T::destroy, "onSuccessActivateScript",
        &T::onSuccessActivateScript, "onSuccessDeactivateScript", &T::onSuccessDeactivateScript);
};

template <> struct glz::meta<javelin::jmap::sieve::detail::SetResponse>
{
    using T = javelin::jmap::sieve::detail::SetResponse;
    static constexpr auto value = glz::object(
        "accountId", &T::accountId, "oldState", &T::oldState, "newState", &T::newState,
        "notUpdated", &T::notUpdated, "created", &T::created, "notCreated", &T::notCreated,
        "updated", &T::updated, "destroyed", &T::destroyed, "notDestroyed", &T::notDestroyed);
};

namespace javelin::jmap::sieve
{
    namespace
    {
        constexpr std::string_view sieveGetMethod = "SieveScript/get";
        constexpr std::string_view sieveValidateMethod = "SieveScript/validate";
        constexpr std::string_view sieveSetMethod = "SieveScript/set";

        [[nodiscard]] OperationError error(OperationErrorCode code, QString message)
        {
            return {.code = code, .message = std::move(message)};
        }

        template <typename Value> [[nodiscard]] std::optional<std::string> serialize(Value value)
        {
            std::string json;
            if (glz::write_json(value, json))
                return std::nullopt;
            return json;
        }

        template <typename Value>
        [[nodiscard]] std::variant<Value, OperationError>
        parseMethodResponse(const api::ResponseEnvelope& envelope, const std::string_view callId,
                            const std::string_view methodName)
        {
            for (const auto& response : envelope.methodResponses)
            {
                if (response.callId != callId)
                    continue;
                if (response.name == "error")
                {
                    const auto parsed = api::parseMethodError(response.arguments);
                    if (parsed.value.has_value())
                        return operationError(*parsed.value);
                    return error(OperationErrorCode::ProtocolViolation,
                                 QStringLiteral("The server returned an invalid method error."));
                }
                if (response.name != methodName)
                    continue;
                Value value;
                auto json = response.arguments;
                if (glz::read<glz::opts{.error_on_unknown_keys = false}>(value, json))
                    return error(OperationErrorCode::ProtocolViolation,
                                 QStringLiteral("The server returned an invalid Sieve response."));
                return value;
            }
            return error(OperationErrorCode::ProtocolViolation,
                         QStringLiteral("The server omitted the Sieve response."));
        }

        [[nodiscard]] auth::AccountCredentials credentials(const LiveConnectionSettings& settings,
                                                           const std::string& ownerAccountId)
        {
            return {.accountId = ownerAccountId,
                    .emailAddress = settings.loginEmail,
                    .sessionUrl = settings.sessionUrl,
                    .token = {.accessToken = settings.apiKey,
                              .refreshToken = std::nullopt,
                              .expiry = std::nullopt}};
        }

        [[nodiscard]] QCoro::Task<detail::ContextResult>
        resolveContext(api::AbstractTransport& transport, LiveConnectionSettings settings,
                       std::string ownerAccountId)
        {
            api::SessionClient client{transport};
            auto accountCredentials = credentials(settings, ownerAccountId);
            auto result = co_await client.discover(
                {.credentials = accountCredentials, .requiredCapabilities = {.sieve = true}});
            if (const auto* value = std::get_if<api::Session>(&result))
            {
                co_return detail::ResolvedContext{.session = *value,
                                                  .credentials = std::move(accountCredentials),
                                                  .sieveAccountId =
                                                      *value->primaryAccounts.sieveAccountId};
            }
            if (const auto* authError = std::get_if<api::AuthError>(&result))
                co_return operationError(*authError);
            if (const auto* protocolError = std::get_if<api::ProtocolError>(&result))
                co_return operationError(*protocolError);
            co_return operationError(std::get<api::TransportError>(result));
        }

        [[nodiscard]] api::ApiRequestContext apiContext(const detail::ResolvedContext& context)
        {
            return {.credentials = context.credentials,
                    .apiUrl = context.session.apiUrl,
                    .requestLimits = api::coreRequestLimits(context.session)};
        }

        [[nodiscard]] QCoro::Task<std::variant<api::ResponseEnvelope, OperationError>>
        call(api::JmapMethodTransport& transport, const detail::ResolvedContext& context,
             std::string methodName, std::string arguments, std::string callId)
        {
            api::RequestBuilder builder;
            builder.useCore().useCapability(std::string{api::sieveCapabilityUri});
            static_cast<void>(builder.call(
                api::MethodRequest<detail::GetResponse>{.name = std::move(methodName),
                                                        .arguments = std::move(arguments)},
                std::move(callId)));
            api::MethodCaller caller{transport};
            auto result = co_await caller.call(apiContext(context), builder);
            if (const auto* envelope = std::get_if<api::ResponseEnvelope>(&result))
                co_return *envelope;
            if (const auto* authError = std::get_if<api::AuthError>(&result))
                co_return operationError(*authError);
            if (const auto* transportError = std::get_if<api::TransportError>(&result))
                co_return operationError(*transportError);
            co_return operationError(std::get<api::ProtocolError>(result));
        }

        [[nodiscard]] QString expandUrl(std::string urlTemplate, const std::string& accountId,
                                        const SieveScript& script)
        {
            QString url = QString::fromStdString(std::move(urlTemplate));
            const auto encoded = [](const std::string& value)
            { return QString::fromUtf8(QUrl::toPercentEncoding(QString::fromStdString(value))); };
            url.replace(QStringLiteral("{accountId}"), encoded(accountId));
            url.replace(QStringLiteral("{blobId}"), encoded(script.blobId));
            // An unnamed script still needs a filename; its id is stable and unique.
            url.replace(QStringLiteral("{name}"),
                        encoded(script.name.value_or(script.id) + ".siv"));
            url.replace(QStringLiteral("{type}"), QStringLiteral("application%2Fsieve"));
            return url;
        }

        [[nodiscard]] QCoro::Task<detail::UploadResult>
        upload(api::AbstractTransport& transport, const detail::ResolvedContext& context,
               QByteArray content)
        {
            auto uploadContext = api::blobUploadContext(context.session, context.sieveAccountId);
            if (const auto* contextError = std::get_if<api::ProtocolError>(&uploadContext))
                co_return operationError(*contextError);
            auto result = co_await api::uploadBlobFromMemory(
                transport, std::get<api::BlobUploadContext>(std::move(uploadContext)),
                context.sieveAccountId, context.sieveAccountId,
                context.credentials.token.accessToken, std::move(content), "application/sieve");
            if (const auto* transportError = std::get_if<api::TransportError>(&result))
                co_return operationError(*transportError);
            if (const auto* protocolError = std::get_if<api::ProtocolError>(&result))
                co_return operationError(*protocolError);
            co_return std::move(std::get<api::BlobUploadResponse>(result).blobId);
        }

        [[nodiscard]] QCoro::Task<SieveValidationResult>
        validateBlob(api::JmapMethodTransport& transport, const detail::ResolvedContext& context,
                     const std::string& blobId)
        {
            const auto arguments = serialize(
                detail::ValidateRequest{.accountId = context.sieveAccountId, .blobId = blobId});
            if (!arguments)
                co_return error(OperationErrorCode::ProtocolViolation,
                                QStringLiteral("Failed to encode the validation request."));
            auto called = co_await call(transport, context, std::string{sieveValidateMethod},
                                        *arguments, "sieve-validate");
            if (const auto* callError = std::get_if<OperationError>(&called))
                co_return *callError;
            auto parsed = parseMethodResponse<detail::ValidateResponse>(
                std::get<api::ResponseEnvelope>(called), "sieve-validate", sieveValidateMethod);
            if (const auto* parseError = std::get_if<OperationError>(&parsed))
                co_return *parseError;
            const auto& response = std::get<detail::ValidateResponse>(parsed);
            if (!response.error)
                co_return SieveValidation{.valid = true,
                                          .message = QStringLiteral("The script is valid.")};
            co_return SieveValidation{
                .valid = false,
                .message = response.error->description
                               ? QString::fromStdString(*response.error->description)
                               : QStringLiteral("The server rejected the Sieve script.")};
        }

        // RFC 9661 §2.4 and §6.3.2 and RFC 8620 §5.3 SetErrors are expected, user-correctable
        // outcomes rather than protocol faults.
        [[nodiscard]] OperationError setError(const detail::SetError& rejected,
                                              const QString& fallback)
        {
            const auto code = [&rejected]
            {
                const std::string_view type = rejected.type;
                if (type == "invalidSieve" || type == "tooLarge" || type == "overQuota" ||
                    type == "invalidProperties")
                    return OperationErrorCode::InvalidUserInput;
                if (type == "alreadyExists")
                    return OperationErrorCode::Conflict;
                if (type == "forbidden")
                    return OperationErrorCode::PermissionDenied;
                if (type == "sieveIsActive")
                    return OperationErrorCode::PreconditionFailed;
                if (type == "notFound")
                    return OperationErrorCode::NotFound;
                if (type == "stateMismatch")
                    return OperationErrorCode::Conflict;
                return OperationErrorCode::ProtocolViolation;
            }();
            return error(code, rejected.description ? QString::fromStdString(*rejected.description)
                                                    : fallback);
        }

        [[nodiscard]] std::variant<std::vector<SieveScript>, OperationError>
        cachedScripts(cache::SieveRepository& repository, const std::string& accountId)
        {
            const auto listed = repository.list(accountId);
            if (const auto* cacheError = std::get_if<cache::DatabaseError>(&listed))
                return operationError(*cacheError);
            return std::get<std::vector<SieveScript>>(listed);
        }

        [[nodiscard]] SieveMutationRecord mutationRecord(
            const std::string& accountId, std::string objectId, const SieveMutationKind kind,
            std::vector<SieveScript> baseScripts, std::vector<SieveScript> projectedScripts,
            std::optional<std::string> baseState, std::optional<std::string> operationGroupId)
        {
            return {
                .mutationId = QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString(),
                .operationGroupId = std::move(operationGroupId),
                .accountId = accountId,
                .objectId = std::move(objectId),
                .kind = kind,
                .status = sync::MutationStatus::Pending,
                .baseScripts = std::move(baseScripts),
                .projectedScripts = std::move(projectedScripts),
                .baseState = std::move(baseState),
                .acceptedState = std::nullopt,
                .errorJson = std::nullopt,
            };
        }

        [[nodiscard]] std::optional<OperationError>
        acceptMutation(cache::DatabaseConnection& connection, cache::SieveRepository& repository,
                       const SieveMutationRecord& record, std::vector<SieveScript> acceptedScripts,
                       const std::string& acceptedState,
                       std::optional<std::string> createdScriptId = std::nullopt)
        {
            auto transactionResult = sync::MutationProjectionTransaction::begin(
                connection, QStringLiteral("Accept Sieve mutation"));
            if (const auto* cacheError = std::get_if<cache::DatabaseError>(&transactionResult))
                return operationError(*cacheError);
            auto transaction =
                std::get<sync::MutationProjectionTransaction>(std::move(transactionResult));
            if (const auto cacheError = transaction.transition(
                    record.mutationId, sync::MutationStatus::Accepted, acceptedState))
                return operationError(*cacheError);
            const std::array domains{sync::ConsistencyDomain{
                .accountId = record.accountId,
                .dataType = "SieveScript",
            }};
            if (const auto cacheError = transaction.advance(domains))
                return operationError(*cacheError);
            // Apply only this mutation's confirmed change to the confirmed scripts, then project
            // the other active mutations over the result.
            const auto confirmedResult = repository.confirmed(record.accountId);
            if (const auto* cacheError = std::get_if<cache::DatabaseError>(&confirmedResult))
                return operationError(*cacheError);
            auto confirmed = std::get<std::vector<SieveScript>>(confirmedResult);
            auto accepted = record;
            accepted.projectedScripts = std::move(acceptedScripts);
            if (createdScriptId.has_value())
                accepted.objectId = std::move(*createdScriptId);
            confirmed = applySieveMutation(std::move(confirmed), accepted);
            if (const auto cacheError = repository.replaceConfirmed(
                    transaction.cacheTransaction(), record.accountId, confirmed, acceptedState))
                return operationError(*cacheError);
            if (const auto cacheError = transaction.remove(record.mutationId))
                return operationError(*cacheError);
            SieveMutationJournal journal{connection, repository};
            if (const auto cacheError =
                    journal.rebuildEffective(transaction.cacheTransaction(), record.accountId))
                return operationError(*cacheError);
            if (const auto cacheError = transaction.commit())
                return operationError(*cacheError);
            return std::nullopt;
        }
    } // namespace

    SieveProtocolClient::SieveProtocolClient(cache::DatabaseConnection& connection,
                                             api::AbstractTransport& resourceTransport,
                                             api::JmapMethodTransport& methodTransport)
        : m_connection(connection), m_resourceTransport(resourceTransport),
          m_methodTransport(methodTransport)
    {
    }

    SieveMutationEngine::SieveMutationEngine(cache::DatabaseConnection& connection,
                                             SieveProtocolClient& protocolClient)
        : m_connection(connection), m_protocolClient(protocolClient),
          m_resourceTransport(protocolClient.m_resourceTransport),
          m_methodTransport(protocolClient.m_methodTransport)
    {
    }

    QCoro::Task<SieveListResult> SieveProtocolClient::list(LiveConnectionSettings settings,
                                                           std::string ownerAccountId) const
    {
        auto contextResult = co_await resolveContext(m_resourceTransport, std::move(settings),
                                                     std::move(ownerAccountId));
        if (const auto* contextError = std::get_if<OperationError>(&contextResult))
            co_return *contextError;
        const auto& context = std::get<detail::ResolvedContext>(contextResult);
        sync::ConsistencyDomainRepository consistency{m_connection};
        const auto fenceResult = consistency.captureRefresh(
            {.accountId = context.sieveAccountId, .dataType = "SieveScript"});
        if (const auto* cacheError = std::get_if<cache::DatabaseError>(&fenceResult))
            co_return operationError(*cacheError);
        const auto fence = std::get<sync::RefreshFence>(fenceResult);
        const auto arguments =
            serialize(detail::GetRequest{.accountId = context.sieveAccountId, .ids = std::nullopt});
        if (!arguments)
            co_return error(OperationErrorCode::ProtocolViolation,
                            QStringLiteral("Failed to encode the script list request."));
        auto called = co_await call(m_methodTransport, context, std::string{sieveGetMethod},
                                    *arguments, "sieve-list");
        if (const auto* callError = std::get_if<OperationError>(&called))
            co_return *callError;
        auto parsed = parseMethodResponse<detail::GetResponse>(
            std::get<api::ResponseEnvelope>(called), "sieve-list", sieveGetMethod);
        if (const auto* parseError = std::get_if<OperationError>(&parsed))
            co_return *parseError;
        const auto& responseValue = std::get<detail::GetResponse>(parsed);
        std::unordered_set<std::string> scriptIds;
        if (responseValue.accountId != context.sieveAccountId ||
            std::ranges::any_of(responseValue.list, [&scriptIds](const SieveScript& script)
                                { return !scriptIds.insert(script.id).second; }) ||
            !responseValue.notFound.empty())
        {
            co_return error(OperationErrorCode::ProtocolViolation,
                            QStringLiteral("The server returned an invalid script snapshot."));
        }
        const auto isCurrent = consistency.isCurrent(fence);
        if (const auto* cacheError = std::get_if<cache::DatabaseError>(&isCurrent))
            co_return operationError(*cacheError);
        cache::SieveRepository repository{m_connection};
        if (!std::get<bool>(isCurrent))
        {
            const auto cached = repository.list(context.sieveAccountId);
            if (const auto* cacheError = std::get_if<cache::DatabaseError>(&cached))
                co_return operationError(*cacheError);
            co_return std::get<std::vector<SieveScript>>(cached);
        }
        SieveMutationJournal mutationJournal{m_connection, repository};
        const auto activeResult = mutationJournal.listActive(context.sieveAccountId);
        if (const auto* cacheError = std::get_if<cache::DatabaseError>(&activeResult))
            co_return operationError(*cacheError);
        const auto& active = std::get<std::vector<SieveMutationRecord>>(activeResult);
        auto visibleScripts = responseValue.list;
        std::vector<const SieveMutationRecord*> acceptedUnknown;
        std::vector<const SieveMutationRecord*> supersededUnknown;
        for (const auto& mutation : active)
        {
            if (mutation.status == sync::MutationStatus::Unknown)
            {
                const auto evidence = sieveMutationEvidence(responseValue.list, mutation);
                if (evidence == SieveMutationEvidence::Reflected)
                {
                    acceptedUnknown.push_back(&mutation);
                    continue;
                }
                // The original request may still complete while the server reports its base
                // state, so only a later state can supersede the projection.
                if (evidence == SieveMutationEvidence::Contradicted &&
                    mutation.baseState != std::optional{responseValue.state})
                {
                    supersededUnknown.push_back(&mutation);
                    continue;
                }
            }
            visibleScripts = applySieveMutation(std::move(visibleScripts), mutation);
        }
        auto transactionResult = sync::MutationProjectionTransaction::begin(
            m_connection, QStringLiteral("Rebase Sieve refresh"));
        if (const auto* cacheError = std::get_if<cache::DatabaseError>(&transactionResult))
            co_return operationError(*cacheError);
        auto transaction =
            std::get<sync::MutationProjectionTransaction>(std::move(transactionResult));
        if (!acceptedUnknown.empty() || !supersededUnknown.empty())
        {
            const std::array domains{sync::ConsistencyDomain{
                .accountId = context.sieveAccountId,
                .dataType = "SieveScript",
            }};
            if (const auto cacheError = transaction.advance(domains))
                co_return operationError(*cacheError);
            for (const auto* mutation : acceptedUnknown)
            {
                if (const auto cacheError = transaction.transition(
                        mutation->mutationId, sync::MutationStatus::Accepted, responseValue.state))
                    co_return operationError(*cacheError);
                if (const auto cacheError = transaction.remove(mutation->mutationId))
                    co_return operationError(*cacheError);
            }
            for (const auto* mutation : supersededUnknown)
            {
                if (const auto cacheError =
                        transaction.transition(mutation->mutationId, sync::MutationStatus::Rejected,
                                               std::nullopt, std::string_view{"superseded"}))
                    co_return operationError(*cacheError);
            }
            if (const auto cacheError = transaction.retireTerminal())
                co_return operationError(*cacheError);
        }
        if (const auto cacheError =
                repository.replaceConfirmed(transaction.cacheTransaction(), context.sieveAccountId,
                                            responseValue.list, responseValue.state))
            co_return operationError(*cacheError);
        if (const auto cacheError = repository.project(transaction.cacheTransaction(),
                                                       context.sieveAccountId, visibleScripts))
            co_return operationError(*cacheError);
        if (const auto cacheError = transaction.commit())
            co_return operationError(*cacheError);
        co_return visibleScripts;
    }

    QCoro::Task<SieveContentResult> SieveProtocolClient::load(LiveConnectionSettings settings,
                                                              std::string ownerAccountId,
                                                              SieveScript script) const
    {
        auto contextResult = co_await resolveContext(m_resourceTransport, std::move(settings),
                                                     std::move(ownerAccountId));
        if (const auto* contextError = std::get_if<OperationError>(&contextResult))
            co_return *contextError;
        const auto& context = std::get<detail::ResolvedContext>(contextResult);
        auto result = co_await m_resourceTransport.send({
            .method = api::HttpMethod::Get,
            .url = QUrl{expandUrl(context.session.downloadUrl, context.sieveAccountId, script)},
            .headers = {{.name = "Authorization",
                         .value = QByteArray{"Bearer "} +
                                  QByteArray::fromStdString(context.credentials.token.accessToken)},
                        {.name = "Accept", .value = "application/sieve"}},
            .body = {},
            .authentication =
                api::BearerAuthentication{
                    .accountId = context.sieveAccountId,
                    .accessToken = context.credentials.token.accessToken,
                },
            .cancellation = {},
            .dispatched = {},
        });
        if (const auto* transportError = std::get_if<api::TransportError>(&result))
            co_return operationError(*transportError);
        co_return std::get<api::HttpResponse>(std::move(result)).body;
    }

    QCoro::Task<SieveValidationResult>
    SieveProtocolClient::validate(LiveConnectionSettings settings, std::string ownerAccountId,
                                  QByteArray content) const
    {
        auto contextResult = co_await resolveContext(m_resourceTransport, std::move(settings),
                                                     std::move(ownerAccountId));
        if (const auto* contextError = std::get_if<OperationError>(&contextResult))
            co_return *contextError;
        const auto& context = std::get<detail::ResolvedContext>(contextResult);
        auto uploaded = co_await upload(m_resourceTransport, context, std::move(content));
        if (const auto* uploadError = std::get_if<OperationError>(&uploaded))
            co_return *uploadError;
        co_return co_await validateBlob(m_methodTransport, context,
                                        std::get<std::string>(uploaded));
    }

    QCoro::Task<SieveSaveResult>
    SieveMutationEngine::save(LiveConnectionSettings settings, std::string ownerAccountId,
                              SieveScript script, QByteArray content,
                              std::optional<std::string> operationGroupId) const
    {
        auto contextResult = co_await resolveContext(m_resourceTransport, std::move(settings),
                                                     std::move(ownerAccountId));
        if (const auto* contextError = std::get_if<OperationError>(&contextResult))
            co_return *contextError;
        const auto& context = std::get<detail::ResolvedContext>(contextResult);
        auto uploaded = co_await upload(m_resourceTransport, context, std::move(content));
        if (const auto* uploadError = std::get_if<OperationError>(&uploaded))
            co_return *uploadError;
        const auto& blobId = std::get<std::string>(uploaded);
        auto validation = co_await validateBlob(m_methodTransport, context, blobId);
        if (const auto* validationError = std::get_if<OperationError>(&validation))
            co_return *validationError;
        const auto& validationValue = std::get<SieveValidation>(validation);
        if (!validationValue.valid)
            co_return error(OperationErrorCode::InvalidUserInput, validationValue.message);

        cache::SieveRepository repository{m_connection};
        const auto baseResult = cachedScripts(repository, context.sieveAccountId);
        if (const auto* cacheError = std::get_if<OperationError>(&baseResult))
            co_return *cacheError;
        auto baseScripts = std::get<std::vector<SieveScript>>(baseResult);
        auto projectedScripts = baseScripts;
        const bool creating = script.id.empty();
        const auto serverScriptId = script.id;
        const auto temporaryId =
            creating ? std::string{"local-"} +
                           QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString()
                     : script.id;
        if (creating)
        {
            script.id = temporaryId;
            script.blobId = blobId;
            projectedScripts.push_back(script);
        }
        else
        {
            const auto found = std::ranges::find(projectedScripts, script.id, &SieveScript::id);
            if (found == projectedScripts.end())
                co_return error(OperationErrorCode::LocalStorageFailure,
                                QStringLiteral("The cached Sieve script is unavailable."));
            found->blobId = blobId;
        }
        const auto stateResult = repository.state(context.sieveAccountId);
        if (const auto* cacheError = std::get_if<cache::DatabaseError>(&stateResult))
            co_return operationError(*cacheError);
        auto mutation = mutationRecord(
            context.sieveAccountId, temporaryId,
            creating ? SieveMutationKind::Create : SieveMutationKind::Update,
            std::move(baseScripts), projectedScripts,
            std::get<std::optional<std::string>>(stateResult), std::move(operationGroupId));
        SieveMutationJournal journal{m_connection, repository};
        if (const auto cacheError = journal.queue(mutation))
            co_return operationError(*cacheError);
        if (const auto cacheError = journal.transition(mutation, sync::MutationStatus::InFlight))
            co_return operationError(*cacheError);

        constexpr std::string_view creationId = "new-script";
        const auto arguments = serialize(detail::SetRequest{
            .accountId = context.sieveAccountId,
            .ifInState = mutation.baseState,
            .create = creating ? std::optional<std::unordered_map<
                                     std::string, detail::ScriptCreate>>{{{std::string{creationId},
                                                                           {.name = script.name,
                                                                            .blobId = blobId}}}}
                               : std::nullopt,
            .update = creating ? std::nullopt
                               : std::optional<std::unordered_map<
                                     std::string, detail::ScriptUpdate>>{{{serverScriptId,
                                                                           {.blobId = blobId}}}},
            .destroy = std::nullopt,
            .onSuccessActivateScript = std::nullopt,
            .onSuccessDeactivateScript = std::nullopt,
        });
        if (!arguments)
            co_return error(OperationErrorCode::ProtocolViolation,
                            QStringLiteral("Failed to encode the script update request."));
        auto called = co_await call(m_methodTransport, context, std::string{sieveSetMethod},
                                    *arguments, "sieve-save");
        if (const auto* callError = std::get_if<OperationError>(&called))
        {
            if (const auto cacheError = journal.transition(mutation, sync::MutationStatus::Unknown))
                co_return operationError(*cacheError);
            co_return *callError;
        }
        auto parsed = parseMethodResponse<detail::SetResponse>(
            std::get<api::ResponseEnvelope>(called), "sieve-save", sieveSetMethod);
        if (const auto* parseError = std::get_if<OperationError>(&parsed))
        {
            if (parseError->protocolType.has_value() &&
                api::methodErrorLeftStateUnchanged(*parseError->protocolType))
            {
                if (const auto cacheError =
                        journal.restoreRejected(mutation, *parseError->protocolType))
                    co_return operationError(*cacheError);
            }
            else if (const auto cacheError =
                         journal.transition(mutation, sync::MutationStatus::Unknown))
                co_return operationError(*cacheError);
            co_return *parseError;
        }
        const auto& response = std::get<detail::SetResponse>(parsed);
        if (creating)
        {
            if (response.notCreated)
            {
                const auto rejected = response.notCreated->find(std::string{creationId});
                if (rejected != response.notCreated->end())
                {
                    if (const auto cacheError =
                            journal.restoreRejected(mutation, rejected->second.type))
                        co_return operationError(*cacheError);
                    co_return setError(rejected->second,
                                       QStringLiteral("The server rejected the new script."));
                }
            }
            if (!response.created)
            {
                if (const auto cacheError =
                        journal.transition(mutation, sync::MutationStatus::Unknown))
                    co_return operationError(*cacheError);
                co_return error(OperationErrorCode::ProtocolViolation,
                                QStringLiteral("The server did not return the new script."));
            }
            const auto created = response.created->find(std::string{creationId});
            if (created == response.created->end())
            {
                if (const auto cacheError =
                        journal.transition(mutation, sync::MutationStatus::Unknown))
                    co_return operationError(*cacheError);
                co_return error(OperationErrorCode::ProtocolViolation,
                                QStringLiteral("The server did not return the new script."));
            }
            auto createdScript = created->second;
            if (createdScript.id.empty())
            {
                if (const auto cacheError =
                        journal.transition(mutation, sync::MutationStatus::Unknown))
                    co_return operationError(*cacheError);
                co_return error(OperationErrorCode::ProtocolViolation,
                                QStringLiteral("The server omitted the new script id."));
            }
            // A partial created object omits server-unchanged properties.
            if (!createdScript.name.has_value())
                createdScript.name = script.name;
            if (createdScript.blobId.empty())
                createdScript.blobId = blobId;
            auto acceptedScripts = projectedScripts;
            std::erase_if(acceptedScripts, [&temporaryId](const SieveScript& value)
                          { return value.id == temporaryId; });
            acceptedScripts.push_back(createdScript);
            if (const auto acceptedError =
                    acceptMutation(m_connection, repository, mutation, std::move(acceptedScripts),
                                   response.newState, createdScript.id))
                co_return *acceptedError;
            co_return createdScript;
        }
        if (response.notUpdated)
        {
            const auto rejected = response.notUpdated->find(serverScriptId);
            if (rejected != response.notUpdated->end())
            {
                if (const auto cacheError =
                        journal.restoreRejected(mutation, rejected->second.type))
                    co_return operationError(*cacheError);
                co_return setError(rejected->second,
                                   QStringLiteral("The server rejected the script update."));
            }
        }
        if (!response.updated || !response.updated->contains(serverScriptId))
        {
            if (const auto cacheError = journal.transition(mutation, sync::MutationStatus::Unknown))
                co_return operationError(*cacheError);
            co_return error(OperationErrorCode::ProtocolViolation,
                            QStringLiteral("The server did not confirm the script update."));
        }
        script.blobId = blobId;
        auto acceptedScripts = projectedScripts;
        if (response.updated)
        {
            const auto updated = response.updated->find(serverScriptId);
            if (updated != response.updated->end() && updated->second.has_value())
            {
                const auto found =
                    std::ranges::find(acceptedScripts, serverScriptId, &SieveScript::id);
                if (found != acceptedScripts.end())
                {
                    if (updated->second->name.has_value())
                        found->name = updated->second->name;
                    if (!updated->second->blobId.empty())
                        found->blobId = updated->second->blobId;
                    script = *found;
                }
            }
        }
        if (const auto acceptedError = acceptMutation(m_connection, repository, mutation,
                                                      acceptedScripts, response.newState))
            co_return *acceptedError;
        co_return script;
    }

    QCoro::Task<SieveDeleteResult>
    SieveMutationEngine::remove(LiveConnectionSettings settings, std::string ownerAccountId,
                                SieveScript script,
                                std::optional<std::string> operationGroupId) const
    {
        if (script.id.empty())
            co_return std::monostate{};
        auto contextResult = co_await resolveContext(m_resourceTransport, std::move(settings),
                                                     std::move(ownerAccountId));
        if (const auto* contextError = std::get_if<OperationError>(&contextResult))
            co_return *contextError;
        const auto& context = std::get<detail::ResolvedContext>(contextResult);
        cache::SieveRepository repository{m_connection};
        const auto baseResult = cachedScripts(repository, context.sieveAccountId);
        if (const auto* cacheError = std::get_if<OperationError>(&baseResult))
            co_return *cacheError;
        auto baseScripts = std::get<std::vector<SieveScript>>(baseResult);
        if (std::ranges::find(baseScripts, script.id, &SieveScript::id) == baseScripts.end())
            co_return error(OperationErrorCode::LocalStorageFailure,
                            QStringLiteral("The cached Sieve script is unavailable."));
        auto projectedScripts = baseScripts;
        std::erase_if(projectedScripts,
                      [&script](const SieveScript& value) { return value.id == script.id; });
        const auto stateResult = repository.state(context.sieveAccountId);
        if (const auto* cacheError = std::get_if<cache::DatabaseError>(&stateResult))
            co_return operationError(*cacheError);
        auto mutation = mutationRecord(context.sieveAccountId, script.id,
                                       SieveMutationKind::Destroy, baseScripts, projectedScripts,
                                       std::get<std::optional<std::string>>(stateResult),
                                       std::move(operationGroupId));
        SieveMutationJournal journal{m_connection, repository};
        if (const auto cacheError = journal.queue(mutation))
            co_return operationError(*cacheError);
        if (const auto cacheError = journal.transition(mutation, sync::MutationStatus::InFlight))
            co_return operationError(*cacheError);

        if (script.isActive)
        {
            const auto deactivateArguments = serialize(detail::SetRequest{
                .accountId = context.sieveAccountId,
                .ifInState = mutation.baseState,
                .create = std::nullopt,
                .update = std::nullopt,
                .destroy = std::nullopt,
                .onSuccessActivateScript = std::nullopt,
                .onSuccessDeactivateScript = true,
            });
            if (!deactivateArguments)
                co_return error(
                    OperationErrorCode::ProtocolViolation,
                    QStringLiteral("Failed to encode the script deactivation request."));
            auto deactivated =
                co_await call(m_methodTransport, context, std::string{sieveSetMethod},
                              *deactivateArguments, "sieve-deactivate");
            if (const auto* callError = std::get_if<OperationError>(&deactivated))
            {
                if (const auto cacheError =
                        journal.transition(mutation, sync::MutationStatus::Unknown))
                    co_return operationError(*cacheError);
                co_return *callError;
            }
            auto parsed = parseMethodResponse<detail::SetResponse>(
                std::get<api::ResponseEnvelope>(deactivated), "sieve-deactivate", sieveSetMethod);
            if (const auto* parseError = std::get_if<OperationError>(&parsed))
            {
                if (parseError->protocolType.has_value() &&
                    api::methodErrorLeftStateUnchanged(*parseError->protocolType))
                {
                    if (const auto cacheError =
                            journal.restoreRejected(mutation, *parseError->protocolType))
                        co_return operationError(*cacheError);
                }
                else if (const auto cacheError =
                             journal.transition(mutation, sync::MutationStatus::Unknown))
                    co_return operationError(*cacheError);
                co_return *parseError;
            }
            const auto& response = std::get<detail::SetResponse>(parsed);
            // The deactivation is confirmed even if the destruction that follows is rejected.
            if (const auto cacheError =
                    journal.confirmDeactivation(context.sieveAccountId, response.newState))
                co_return operationError(*cacheError);
            mutation.baseState = response.newState;
        }

        const auto destroyArguments = serialize(detail::SetRequest{
            .accountId = context.sieveAccountId,
            .ifInState = mutation.baseState,
            .create = std::nullopt,
            .update = std::nullopt,
            .destroy = std::vector<std::string>{script.id},
            .onSuccessActivateScript = std::nullopt,
            .onSuccessDeactivateScript = std::nullopt,
        });
        if (!destroyArguments)
            co_return error(OperationErrorCode::ProtocolViolation,
                            QStringLiteral("Failed to encode the script deletion request."));
        auto destroyed = co_await call(m_methodTransport, context, std::string{sieveSetMethod},
                                       *destroyArguments, "sieve-delete");
        if (const auto* callError = std::get_if<OperationError>(&destroyed))
        {
            if (const auto cacheError = journal.transition(mutation, sync::MutationStatus::Unknown))
                co_return operationError(*cacheError);
            co_return *callError;
        }
        auto parsed = parseMethodResponse<detail::SetResponse>(
            std::get<api::ResponseEnvelope>(destroyed), "sieve-delete", sieveSetMethod);
        if (const auto* parseError = std::get_if<OperationError>(&parsed))
        {
            if (parseError->protocolType.has_value() &&
                api::methodErrorLeftStateUnchanged(*parseError->protocolType))
            {
                if (const auto cacheError =
                        journal.restoreRejected(mutation, *parseError->protocolType))
                    co_return operationError(*cacheError);
            }
            else if (const auto cacheError =
                         journal.transition(mutation, sync::MutationStatus::Unknown))
                co_return operationError(*cacheError);
            co_return *parseError;
        }
        const auto& response = std::get<detail::SetResponse>(parsed);
        if (response.notDestroyed)
        {
            const auto rejected = response.notDestroyed->find(script.id);
            if (rejected != response.notDestroyed->end())
            {
                if (const auto cacheError =
                        journal.restoreRejected(mutation, rejected->second.type))
                    co_return operationError(*cacheError);
                co_return setError(rejected->second,
                                   QStringLiteral("The server rejected the script deletion."));
            }
        }
        if (!response.destroyed ||
            std::ranges::find(*response.destroyed, script.id) == response.destroyed->end())
        {
            if (const auto cacheError = journal.transition(mutation, sync::MutationStatus::Unknown))
                co_return operationError(*cacheError);
            co_return error(OperationErrorCode::ProtocolViolation,
                            QStringLiteral("The server did not confirm the script deletion."));
        }
        if (const auto acceptedError = acceptMutation(m_connection, repository, mutation,
                                                      projectedScripts, response.newState))
            co_return *acceptedError;
        co_return std::monostate{};
    }

    QCoro::Task<SieveActivationResult>
    SieveMutationEngine::setActive(LiveConnectionSettings settings, std::string ownerAccountId,
                                   SieveScript script, const bool active,
                                   std::optional<std::string> operationGroupId) const
    {
        if (script.id.empty())
            co_return error(OperationErrorCode::ProtocolViolation,
                            QStringLiteral("Save the script before activating it."));
        auto contextResult = co_await resolveContext(m_resourceTransport, std::move(settings),
                                                     std::move(ownerAccountId));
        if (const auto* contextError = std::get_if<OperationError>(&contextResult))
            co_return *contextError;
        const auto& context = std::get<detail::ResolvedContext>(contextResult);
        cache::SieveRepository repository{m_connection};
        const auto baseResult = cachedScripts(repository, context.sieveAccountId);
        if (const auto* cacheError = std::get_if<OperationError>(&baseResult))
            co_return *cacheError;
        auto baseScripts = std::get<std::vector<SieveScript>>(baseResult);
        auto projectedScripts = baseScripts;
        const auto target = std::ranges::find(projectedScripts, script.id, &SieveScript::id);
        if (target == projectedScripts.end())
            co_return error(OperationErrorCode::LocalStorageFailure,
                            QStringLiteral("The cached Sieve script is unavailable."));
        if (active)
        {
            for (auto& value : projectedScripts)
                value.isActive = value.id == script.id;
        }
        else
            target->isActive = false;
        const auto stateResult = repository.state(context.sieveAccountId);
        if (const auto* cacheError = std::get_if<cache::DatabaseError>(&stateResult))
            co_return operationError(*cacheError);
        auto mutation = mutationRecord(
            context.sieveAccountId, script.id, SieveMutationKind::Activate, std::move(baseScripts),
            projectedScripts, std::get<std::optional<std::string>>(stateResult),
            std::move(operationGroupId));
        SieveMutationJournal journal{m_connection, repository};
        if (const auto cacheError = journal.queue(mutation))
            co_return operationError(*cacheError);
        if (const auto cacheError = journal.transition(mutation, sync::MutationStatus::InFlight))
            co_return operationError(*cacheError);
        const auto arguments = serialize(detail::SetRequest{
            .accountId = context.sieveAccountId,
            .ifInState = mutation.baseState,
            .create = std::nullopt,
            .update = std::nullopt,
            .destroy = std::nullopt,
            .onSuccessActivateScript = active ? std::optional{script.id} : std::nullopt,
            .onSuccessDeactivateScript = active ? std::nullopt : std::optional{true},
        });
        if (!arguments)
            co_return error(OperationErrorCode::ProtocolViolation,
                            QStringLiteral("Failed to encode the script activation request."));
        auto called = co_await call(m_methodTransport, context, std::string{sieveSetMethod},
                                    *arguments, "sieve-active");
        if (const auto* callError = std::get_if<OperationError>(&called))
        {
            if (const auto cacheError = journal.transition(mutation, sync::MutationStatus::Unknown))
                co_return operationError(*cacheError);
            co_return *callError;
        }
        auto parsed = parseMethodResponse<detail::SetResponse>(
            std::get<api::ResponseEnvelope>(called), "sieve-active", sieveSetMethod);
        if (const auto* parseError = std::get_if<OperationError>(&parsed))
        {
            if (parseError->protocolType.has_value() &&
                api::methodErrorLeftStateUnchanged(*parseError->protocolType))
            {
                if (const auto cacheError =
                        journal.restoreRejected(mutation, *parseError->protocolType))
                    co_return operationError(*cacheError);
            }
            else if (const auto cacheError =
                         journal.transition(mutation, sync::MutationStatus::Unknown))
                co_return operationError(*cacheError);
            co_return *parseError;
        }
        const auto& response = std::get<detail::SetResponse>(parsed);
        auto acceptedScripts = projectedScripts;
        if (!response.updated || !response.updated->contains(script.id))
        {
            if (const auto cacheError = journal.transition(mutation, sync::MutationStatus::Unknown))
                co_return operationError(*cacheError);
            co_return error(OperationErrorCode::ProtocolViolation,
                            QStringLiteral("The server did not confirm the script state change."));
        }
        if (response.updated)
        {
            for (const auto& [id, patch] : *response.updated)
            {
                const auto found = std::ranges::find(acceptedScripts, id, &SieveScript::id);
                if (found != acceptedScripts.end() && patch.has_value())
                    found->isActive = patch->isActive;
            }
        }
        const auto changed = std::ranges::find(acceptedScripts, script.id, &SieveScript::id);
        if (changed == acceptedScripts.cend() || changed->isActive != active)
        {
            if (const auto cacheError = journal.transition(mutation, sync::MutationStatus::Unknown))
                co_return operationError(*cacheError);
            co_return error(OperationErrorCode::ProtocolViolation,
                            active ? QStringLiteral("The server did not activate the script.")
                                   : QStringLiteral("The server did not deactivate the script."));
        }
        if (const auto acceptedError = acceptMutation(m_connection, repository, mutation,
                                                      acceptedScripts, response.newState))
            co_return *acceptedError;
        co_return std::monostate{};
    }
} // namespace javelin::jmap::sieve
