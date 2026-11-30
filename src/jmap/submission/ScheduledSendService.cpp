#include "jmap/submission/ScheduledSendService.h"

#include "jmap/api/JmapMethodTransport.h"
#include "jmap/api/MailMethods.h"
#include "jmap/api/MethodCaller.h"
#include "jmap/api/ResponseReader.h"
#include "jmap/api/Session.h"
#include "jmap/cache/AccountRepository.h"
#include "jmap/cache/EmailRepository.h"
#include "jmap/cache/MailboxReadRepository.h"
#include "jmap/cache/SessionRepository.h"
#include "jmap/cache/SubmissionRepository.h"
#include "jmap/cache/SyncStateRepository.h"
#include "jmap/sync/ConsistencyDomain.h"
#include "jmap/sync/EmailMutationJournal.h"
#include "jmap/sync/MutationJournal.h"

#include <QJsonDocument>
#include <QJsonObject>
#include <QUuid>

#include <algorithm>
#include <array>
#include <unordered_map>
#include <unordered_set>

namespace javelin::jmap::submission
{
    namespace
    {
        constexpr std::string_view submissionDataType = "EmailSubmission";
        constexpr std::string_view createMutationKind = "email_submission_create";
        constexpr std::string_view cancelMutationKind = "email_submission_cancel";
        // A refresh superseded by a concurrent submission mutation is repeated from scratch.
        constexpr int maximumRefreshAttempts = 3;
        // Unknown submission mutations settled per refresh; the rest wait for the next one.
        constexpr std::size_t maximumUnknownPerRefresh = 64;

        struct ResolvedContext
        {
            std::string accountId;
            javelin::jmap::api::ApiRequestContext requestContext;
            std::uint64_t maxObjectsInGet = 0;
        };

        [[nodiscard]] javelin::jmap::sync::ConsistencyDomain
        submissionDomain(const std::string_view accountId)
        {
            return {.accountId = std::string{accountId},
                    .dataType = std::string{submissionDataType}};
        }

        [[nodiscard]] javelin::jmap::cache::SyncStateKey
        submissionStateKey(const std::string_view accountId)
        {
            return {.accountId = std::string{accountId},
                    .objectType = std::string{submissionDataType},
                    .queryKey = {}};
        }

        [[nodiscard]] std::variant<ResolvedContext, OperationError>
        resolveContext(javelin::jmap::cache::DatabaseConnection& connection,
                       const LiveConnectionSettings& settings, const std::string_view accountId)
        {
            if (settings.sessionUrl.empty() || settings.loginEmail.empty() ||
                settings.apiKey.empty())
                return OperationError{
                    .code = OperationErrorCode::PreconditionFailed,
                    .message =
                        QStringLiteral("Session URL, login email, and API key are required."),
                };
            javelin::jmap::cache::AccountRepository accounts{connection};
            const auto accountResult = accounts.findById(accountId);
            if (const auto* error =
                    std::get_if<javelin::jmap::cache::DatabaseError>(&accountResult))
                return operationError(*error);
            const auto& account =
                std::get<std::optional<javelin::jmap::cache::CachedAccount>>(accountResult);
            if (!account.has_value())
                return OperationError{
                    .code = OperationErrorCode::NotFound,
                    .message = QStringLiteral("The selected JMAP account is unavailable."),
                };
            const auto ownerAccountId =
                account->ownerAccountId.empty() ? account->accountId : account->ownerAccountId;
            javelin::jmap::cache::SessionRepository sessions{connection};
            const auto sessionResult = sessions.load(ownerAccountId);
            if (const auto* error =
                    std::get_if<javelin::jmap::cache::DatabaseError>(&sessionResult))
                return operationError(*error);
            const auto& session =
                std::get<std::optional<javelin::jmap::api::Session>>(sessionResult);
            if (!session.has_value())
                return OperationError{
                    .message =
                        QStringLiteral("No cached JMAP session is available for this account."),
                };
            const auto sessionAccount = session->accounts.find(std::string{accountId});
            if (sessionAccount == session->accounts.end())
                return OperationError{
                    .code = OperationErrorCode::NotFound,
                    .message =
                        QStringLiteral("The selected account is absent from its JMAP session."),
                };
            if (!session->capabilities.submission ||
                !sessionAccount->second.accountCapabilities.submission.has_value())
                return OperationError{
                    .code = OperationErrorCode::UnsupportedCapability,
                    .message = QStringLiteral("This account does not support sending mail."),
                };
            const auto limits = javelin::jmap::api::coreRequestLimits(*session);
            if (!limits.has_value() || limits->maxObjectsInGet == 0)
                return OperationError{
                    .code = OperationErrorCode::ProtocolViolation,
                    .message =
                        QStringLiteral("The JMAP session does not advertise its request limits."),
                };
            return ResolvedContext{
                .accountId = std::string{accountId},
                .requestContext =
                    {
                        .credentials =
                            {
                                .accountId = ownerAccountId,
                                .emailAddress = settings.loginEmail,
                                .sessionUrl = settings.sessionUrl,
                                .token =
                                    {
                                        .accessToken = settings.apiKey,
                                        .refreshToken = std::nullopt,
                                        .expiry = std::nullopt,
                                    },
                            },
                        .apiUrl = session->apiUrl,
                        .requestLimits = limits,
                    },
                .maxObjectsInGet = limits->maxObjectsInGet,
            };
        }

        [[nodiscard]] javelin::jmap::api::RequestBuilder submissionRequestBuilder()
        {
            javelin::jmap::api::RequestBuilder builder;
            builder.useCore().useMail().useCapability(
                std::string{javelin::jmap::api::submissionCapabilityUri});
            return builder;
        }

        // The ResponseEnvelope, or the OperationError for a transport, authentication, or
        // protocol failure.
        [[nodiscard]] std::variant<javelin::jmap::api::ResponseEnvelope, OperationError>
        envelopeOrError(javelin::jmap::api::MethodCallerResult result)
        {
            if (auto* envelope = std::get_if<javelin::jmap::api::ResponseEnvelope>(&result))
                return std::move(*envelope);
            if (const auto* error = std::get_if<javelin::jmap::api::TransportError>(&result))
                return operationError(*error);
            if (const auto* error = std::get_if<javelin::jmap::api::AuthError>(&result))
                return operationError(*error);
            return operationError(std::get<javelin::jmap::api::ProtocolError>(result));
        }

        [[nodiscard]] javelin::jmap::cache::SubmissionUndoStatus
        cacheUndoStatus(const javelin::jmap::api::EmailSubmissionUndoStatus status)
        {
            switch (status)
            {
            case javelin::jmap::api::EmailSubmissionUndoStatus::Pending:
                return javelin::jmap::cache::SubmissionUndoStatus::Pending;
            case javelin::jmap::api::EmailSubmissionUndoStatus::Final:
                return javelin::jmap::cache::SubmissionUndoStatus::Final;
            case javelin::jmap::api::EmailSubmissionUndoStatus::Canceled:
                return javelin::jmap::cache::SubmissionUndoStatus::Canceled;
            }
            return javelin::jmap::cache::SubmissionUndoStatus::Final;
        }

        [[nodiscard]] javelin::jmap::cache::SubmissionRecord
        submissionRecord(const std::string_view accountId,
                         const javelin::jmap::api::EmailSubmission& submission)
        {
            return {
                .accountId = std::string{accountId},
                .submissionId = submission.id,
                .emailId = submission.emailId,
                .threadId = submission.threadId,
                .identityId = submission.identityId,
                .sendAt = submission.sendAt,
                .undoStatus = cacheUndoStatus(submission.undoStatus),
                .deliveryStatusJson = std::nullopt,
            };
        }

        [[nodiscard]] std::optional<std::string>
        payloadEmailId(const javelin::jmap::sync::MutationRecord& record)
        {
            const auto document =
                QJsonDocument::fromJson(QByteArray::fromStdString(record.payloadJson));
            const auto emailId = document.object().value(QStringLiteral("emailId")).toString();
            if (emailId.isEmpty())
                return std::nullopt;
            return emailId.toStdString();
        }

        struct PendingSnapshot
        {
            std::vector<javelin::jmap::api::EmailSubmission> submissions;
            std::string state;
        };

        // The server's complete pending submission set, read in pages no larger than
        // maxObjectsInGet. A query state change between pages restarts the read.
        [[nodiscard]] QCoro::Task<std::variant<PendingSnapshot, OperationError>>
        fetchPendingSubmissions(javelin::jmap::api::JmapMethodTransport& transport,
                                const ResolvedContext& context)
        {
            for (int attempt = 0; attempt < maximumRefreshAttempts; ++attempt)
            {
                PendingSnapshot snapshot;
                std::optional<std::string> queryState;
                std::uint64_t position = 0;
                bool restarted = false;
                while (true)
                {
                    auto builder = submissionRequestBuilder();
                    const auto queryRequest = javelin::jmap::api::emailSubmissionQuery({
                        .accountId = context.accountId,
                        .undoStatus = javelin::jmap::api::EmailSubmissionUndoStatus::Pending,
                        .emailIds = std::nullopt,
                        .position = position,
                        .limit = context.maxObjectsInGet,
                    });
                    if (!queryRequest.has_value())
                        co_return OperationError{
                            .message = QStringLiteral(
                                "Failed to encode the EmailSubmission/query request."),
                        };
                    const auto queryHandle = builder.call(*queryRequest, "pending-query");
                    const auto getRequest =
                        javelin::jmap::api::emailSubmissionGet(javelin::jmap::api::getRequestFrom(
                            context.accountId, queryHandle, "/ids",
                            javelin::jmap::api::emailSubmissionProperties()));
                    if (!getRequest.has_value())
                        co_return OperationError{
                            .message =
                                QStringLiteral("Failed to encode the EmailSubmission/get request."),
                        };
                    const auto getHandle = builder.call(*getRequest, "pending-get");
                    javelin::jmap::api::MethodCaller caller{transport};
                    auto callResult = co_await caller.call(context.requestContext, builder);
                    auto envelopeResult = envelopeOrError(std::move(callResult));
                    if (auto* error = std::get_if<OperationError>(&envelopeResult))
                        co_return std::move(*error);
                    const javelin::jmap::api::ResponseReader reader{
                        std::get<javelin::jmap::api::ResponseEnvelope>(envelopeResult)};
                    const auto queryResult = reader.require(queryHandle);
                    if (const auto* error =
                            std::get_if<javelin::jmap::api::ResponseReaderError>(&queryResult))
                        co_return operationError(*error);
                    const auto getResult = reader.require(getHandle);
                    if (const auto* error =
                            std::get_if<javelin::jmap::api::ResponseReaderError>(&getResult))
                        co_return operationError(*error);
                    const auto& query =
                        std::get<javelin::jmap::api::EmailSubmissionQueryResponse>(queryResult);
                    auto get = std::get<javelin::jmap::api::EmailSubmissionGetResponse>(getResult);
                    if ((queryState.has_value() && *queryState != query.queryState) ||
                        (!snapshot.state.empty() && snapshot.state != get.state))
                    {
                        restarted = true;
                        break;
                    }
                    queryState = query.queryState;
                    snapshot.state = get.state;
                    // A submission destroyed between the query and the get is reported in
                    // notFound and is no longer pending.
                    for (auto& submission : get.list)
                    {
                        if (submission.undoStatus ==
                            javelin::jmap::api::EmailSubmissionUndoStatus::Pending)
                            snapshot.submissions.push_back(std::move(submission));
                    }
                    position += query.ids.size();
                    if (query.ids.empty() || !query.total.has_value() || position >= *query.total)
                        break;
                }
                if (!restarted)
                    co_return snapshot;
            }
            co_return OperationError{
                .code = OperationErrorCode::Conflict,
                .message = QStringLiteral("Scheduled messages changed repeatedly during refresh."),
            };
        }

        // The submissions the server holds for each Email of an unknown submission create.
        [[nodiscard]] QCoro::Task<std::variant<
            std::unordered_map<std::string, std::vector<javelin::jmap::api::EmailSubmission>>,
            OperationError>>
        fetchSubmissionsForEmails(javelin::jmap::api::JmapMethodTransport& transport,
                                  const ResolvedContext& context, std::vector<std::string> emailIds)
        {
            std::unordered_map<std::string, std::vector<javelin::jmap::api::EmailSubmission>>
                byEmail;
            if (emailIds.empty())
                co_return byEmail;
            auto builder = submissionRequestBuilder();
            const auto queryRequest = javelin::jmap::api::emailSubmissionQuery({
                .accountId = context.accountId,
                .undoStatus = std::nullopt,
                .emailIds = std::move(emailIds),
                .position = 0,
                .limit = context.maxObjectsInGet,
            });
            if (!queryRequest.has_value())
                co_return OperationError{
                    .message =
                        QStringLiteral("Failed to encode the EmailSubmission/query request."),
                };
            const auto queryHandle = builder.call(*queryRequest, "created-query");
            const auto getRequest =
                javelin::jmap::api::emailSubmissionGet(javelin::jmap::api::getRequestFrom(
                    context.accountId, queryHandle, "/ids",
                    javelin::jmap::api::emailSubmissionProperties()));
            if (!getRequest.has_value())
                co_return OperationError{
                    .message = QStringLiteral("Failed to encode the EmailSubmission/get request."),
                };
            const auto getHandle = builder.call(*getRequest, "created-get");
            javelin::jmap::api::MethodCaller caller{transport};
            auto callResult = co_await caller.call(context.requestContext, builder);
            auto envelopeResult = envelopeOrError(std::move(callResult));
            if (auto* error = std::get_if<OperationError>(&envelopeResult))
                co_return std::move(*error);
            const javelin::jmap::api::ResponseReader reader{
                std::get<javelin::jmap::api::ResponseEnvelope>(envelopeResult)};
            const auto getResult = reader.require(getHandle);
            if (const auto* error =
                    std::get_if<javelin::jmap::api::ResponseReaderError>(&getResult))
                co_return operationError(*error);
            for (auto& submission :
                 std::get<javelin::jmap::api::EmailSubmissionGetResponse>(getResult).list)
                byEmail[submission.emailId].push_back(std::move(submission));
            co_return byEmail;
        }

        [[nodiscard]] std::optional<javelin::jmap::cache::MailboxTreeItem>
        findMailboxByRole(javelin::jmap::cache::DatabaseConnection& connection,
                          const std::string_view accountId, const std::string_view role)
        {
            javelin::jmap::cache::MailboxReadRepository mailboxes{connection};
            const auto result = mailboxes.listMailboxTree(accountId);
            const auto* tree =
                std::get_if<std::vector<javelin::jmap::cache::MailboxTreeItem>>(&result);
            if (tree == nullptr)
                return std::nullopt;
            const auto found = std::ranges::find_if(*tree, [role](const auto& mailbox)
                                                    { return mailbox.role == role; });
            if (found == tree->end())
                return std::nullopt;
            return *found;
        }

        // The Email change that returns a cancelled message to Drafts.
        [[nodiscard]] std::variant<javelin::jmap::sync::EmailPatchMutation, OperationError>
        returnToDraftsChange(javelin::jmap::cache::DatabaseConnection& connection,
                             const std::string_view accountId, std::string emailId)
        {
            const auto draftsMailbox = findMailboxByRole(connection, accountId, "drafts");
            if (!draftsMailbox.has_value())
                return OperationError{
                    .code = OperationErrorCode::PreconditionFailed,
                    .message = QStringLiteral(
                        "A Drafts mailbox is required to return a cancelled message to Drafts."),
                };
            const auto sentMailbox = findMailboxByRole(connection, accountId, "sent");
            return javelin::jmap::sync::EmailPatchMutation{
                .emailId = std::move(emailId),
                .addMailboxIds = {draftsMailbox->id},
                .removeMailboxIds = sentMailbox.has_value()
                                        ? std::vector<std::string>{sentMailbox->id}
                                        : std::vector<std::string>{},
                .addKeywords = {"$draft"},
                .removeKeywords = {},
                .destroy = false,
            };
        }

        // RFC 8620 §5.3 PatchObject paths for an Email change, sent as onSuccessUpdateEmail.
        [[nodiscard]] std::unordered_map<std::string, javelin::jmap::api::EmailSubmissionPatchValue>
        emailPatchValues(const javelin::jmap::sync::EmailPatchMutation& change)
        {
            std::unordered_map<std::string, javelin::jmap::api::EmailSubmissionPatchValue> patch;
            for (const auto& mailboxId : change.addMailboxIds)
                patch.emplace(std::string{"mailboxIds/"} + mailboxId, true);
            for (const auto& mailboxId : change.removeMailboxIds)
                patch.emplace(std::string{"mailboxIds/"} + mailboxId, nullptr);
            for (const auto& keyword : change.addKeywords)
                patch.emplace(std::string{"keywords/"} + keyword, true);
            for (const auto& keyword : change.removeKeywords)
                patch.emplace(std::string{"keywords/"} + keyword, nullptr);
            return patch;
        }

        [[nodiscard]] std::vector<std::string>
        changedMailboxIds(const javelin::jmap::sync::EmailPatchMutation& change)
        {
            auto mailboxIds = change.addMailboxIds;
            mailboxIds.insert(mailboxIds.end(), change.removeMailboxIds.begin(),
                              change.removeMailboxIds.end());
            return mailboxIds;
        }

        // Removes a refused Email mutation and undoes only its own change over the current
        // cache row, so server state refreshed and other mutations projected while it was in
        // flight survive. The Email's remaining active mutations are projected again over the
        // result.
        [[nodiscard]] std::optional<OperationError>
        rejectEmailMutation(javelin::jmap::cache::DatabaseConnection& connection,
                            javelin::jmap::sync::MutationProjectionTransaction& transaction,
                            const std::string_view accountId, const std::string_view emailId,
                            const std::string_view emailMutationId)
        {
            javelin::jmap::sync::EmailMutationJournal journal{connection};
            const auto recordsResult = journal.listForEmail(accountId, emailId);
            if (const auto* error =
                    std::get_if<javelin::jmap::cache::DatabaseError>(&recordsResult))
                return operationError(*error);
            auto records = std::get<std::vector<javelin::jmap::sync::EmailMutationRecord>>(
                std::move(recordsResult));
            const auto rejected = std::ranges::find(
                records, emailMutationId, &javelin::jmap::sync::EmailMutationRecord::mutationId);
            if (rejected == records.end())
                return std::nullopt;
            if (!rejected->baseMailboxIds.has_value() || !rejected->baseKeywords.has_value())
                return OperationError{
                    .code = OperationErrorCode::LocalStorageFailure,
                    .message = QStringLiteral(
                        "A refused Email mutation is missing its rollback snapshot."),
                };
            const auto change = rejected->patch;
            const auto baseMailboxIds = *rejected->baseMailboxIds;
            const auto baseKeywords = *rejected->baseKeywords;
            records.erase(rejected);
            if (const auto error = transaction.remove(emailMutationId))
                return operationError(*error);

            javelin::jmap::cache::EmailRepository emails{connection};
            const auto currentResult = emails.find(accountId, emailId);
            if (const auto* error =
                    std::get_if<javelin::jmap::cache::DatabaseError>(&currentResult))
                return operationError(*error);
            const auto& current =
                std::get<std::optional<javelin::jmap::domain::Email>>(currentResult);
            if (!current.has_value())
                return std::nullopt;
            const auto undo =
                [](std::vector<std::string>& values, const std::vector<std::string>& added,
                   const std::vector<std::string>& removed, const std::vector<std::string>& base)
            {
                for (const auto& value : added)
                {
                    if (!std::ranges::contains(base, value))
                        std::erase(values, value);
                }
                for (const auto& value : removed)
                {
                    if (std::ranges::contains(base, value) && !std::ranges::contains(values, value))
                        values.push_back(value);
                }
            };
            auto restored = *current;
            undo(restored.mailboxIds, change.addMailboxIds, change.removeMailboxIds,
                 baseMailboxIds);
            undo(restored.keywords, change.addKeywords, change.removeKeywords, baseKeywords);
            restored = javelin::jmap::sync::projectEmailMutations(restored, records);
            if (const auto error =
                    emails.upsertMany(transaction.cacheTransaction(), accountId, {restored}))
                return operationError(*error);
            return std::nullopt;
        }

        // A cancellation whose mutations the caller has already moved to in_flight.
        struct CancelDispatch
        {
            std::string accountId;
            std::string submissionId;
            std::string cancelMutationId;
            // Absent once the Email side of a lost cancellation has settled on its own.
            std::optional<std::string> emailMutationId;
            // Empty when the message cannot be returned to Drafts; the submission is still
            // cancelled.
            javelin::jmap::sync::EmailPatchMutation emailChange;
        };

        // Sends a claimed cancellation and settles its mutations from the response. An
        // ambiguous outcome leaves them unknown for the next refresh.
        [[nodiscard]] QCoro::Task<std::optional<OperationError>>
        dispatchCancel(javelin::jmap::cache::DatabaseConnection& connection,
                       javelin::jmap::api::JmapMethodTransport& transport,
                       const ResolvedContext context, const CancelDispatch dispatch)
        {
            const auto& accountId = dispatch.accountId;
            const auto& submissionId = dispatch.submissionId;
            const auto& emailId = dispatch.emailChange.emailId;
            std::vector<std::string> mutationIds{dispatch.cancelMutationId};
            if (dispatch.emailMutationId.has_value())
                mutationIds.push_back(*dispatch.emailMutationId);

            const auto transitionGroup =
                [&connection, &mutationIds](const javelin::jmap::sync::MutationStatus status)
                -> std::optional<OperationError>
            {
                auto transactionResult = javelin::jmap::sync::MutationProjectionTransaction::begin(
                    connection, QStringLiteral("Transition scheduled send cancellation"));
                if (const auto* error =
                        std::get_if<javelin::jmap::cache::DatabaseError>(&transactionResult))
                    return operationError(*error);
                auto transaction = std::get<javelin::jmap::sync::MutationProjectionTransaction>(
                    std::move(transactionResult));
                for (const auto& mutationId : mutationIds)
                {
                    if (const auto error = transaction.transition(mutationId, status))
                        return operationError(*error);
                }
                if (const auto error = transaction.commit())
                    return operationError(*error);
                return std::nullopt;
            };
            // A definitive refusal undoes the Email change and keeps the message scheduled. A
            // cannotUnsend refusal also proves the submission has been released, so it leaves
            // the scheduled list.
            const auto rejectGroup = [&connection, &dispatch, &accountId, &submissionId,
                                      &emailId](const bool released =
                                                    false) -> std::optional<OperationError>
            {
                auto transactionResult = javelin::jmap::sync::MutationProjectionTransaction::begin(
                    connection, QStringLiteral("Reject scheduled send cancellation"));
                if (const auto* error =
                        std::get_if<javelin::jmap::cache::DatabaseError>(&transactionResult))
                    return operationError(*error);
                auto transaction = std::get<javelin::jmap::sync::MutationProjectionTransaction>(
                    std::move(transactionResult));
                if (dispatch.emailMutationId.has_value())
                {
                    if (const auto error = rejectEmailMutation(connection, transaction, accountId,
                                                               emailId, *dispatch.emailMutationId))
                        return error;
                }
                if (released)
                {
                    javelin::jmap::cache::SubmissionRepository releasedSubmissions{connection};
                    if (const auto error = releasedSubmissions.setUndoStatus(
                            transaction.cacheTransaction(), accountId, submissionId,
                            javelin::jmap::cache::SubmissionUndoStatus::Final))
                        return operationError(*error);
                }
                if (const auto error = transaction.remove(dispatch.cancelMutationId))
                    return operationError(*error);
                if (const auto error = transaction.commit())
                    return operationError(*error);
                return std::nullopt;
            };

            auto emailPatch = emailPatchValues(dispatch.emailChange);
            const bool updatesEmail = !emailPatch.empty();
            std::unordered_map<
                std::string,
                std::unordered_map<std::string, javelin::jmap::api::EmailSubmissionPatchValue>>
                onSuccessUpdateEmail;
            if (updatesEmail)
                onSuccessUpdateEmail.emplace(submissionId, std::move(emailPatch));
            auto builder = submissionRequestBuilder();
            const auto setRequest = javelin::jmap::api::emailSubmissionSet({
                .accountId = accountId,
                .create = {},
                .cancel = {{submissionId, javelin::jmap::api::EmailSubmissionCancel{}}},
                .onSuccessUpdateEmail = std::move(onSuccessUpdateEmail),
            });
            if (!setRequest.has_value())
            {
                if (const auto rejection = rejectGroup())
                    co_return rejection;
                co_return OperationError{
                    .message = QStringLiteral("Failed to encode the EmailSubmission/set request."),
                };
            }
            const auto handle = builder.call(*setRequest, "cancel-send");
            javelin::jmap::api::MethodCaller caller{transport};
            const auto result = co_await caller.call(context.requestContext, builder);
            if (const auto* error = std::get_if<javelin::jmap::api::AuthError>(&result))
            {
                // Authentication fails before the request is dispatched.
                if (const auto rejection = rejectGroup())
                    co_return rejection;
                co_return operationError(*error);
            }
            if (!std::holds_alternative<javelin::jmap::api::ResponseEnvelope>(result))
            {
                if (const auto transitionError =
                        transitionGroup(javelin::jmap::sync::MutationStatus::Unknown))
                    co_return transitionError;
                if (const auto* error = std::get_if<javelin::jmap::api::TransportError>(&result))
                    co_return operationError(*error);
                co_return operationError(std::get<javelin::jmap::api::ProtocolError>(result));
            }

            const javelin::jmap::api::ResponseReader reader{
                std::get<javelin::jmap::api::ResponseEnvelope>(result)};
            const auto setResult = reader.require(handle);
            if (const auto* error =
                    std::get_if<javelin::jmap::api::ResponseReaderError>(&setResult))
            {
                if (javelin::jmap::api::isDefinitiveMethodError(*error))
                {
                    if (const auto rejection = rejectGroup())
                        co_return rejection;
                }
                else if (const auto transitionError =
                             transitionGroup(javelin::jmap::sync::MutationStatus::Unknown))
                    co_return transitionError;
                co_return operationError(*error);
            }
            const auto& setResponse =
                std::get<javelin::jmap::api::EmailSubmissionSetResponse>(setResult);
            if (const auto refused = setResponse.notUpdated.find(submissionId);
                refused != setResponse.notUpdated.end())
            {
                // RFC 8621 §7.5: cannotUnsend means the message has already been released.
                const bool released = refused->second.type == "cannotUnsend";
                if (const auto rejection = rejectGroup(released))
                    co_return rejection;
                if (released)
                    co_return OperationError{
                        .code = OperationErrorCode::Conflict,
                        .message = QStringLiteral(
                            "The message can no longer be cancelled; it has already been sent."),
                    };
                const auto& setError = refused->second;
                co_return OperationError{
                    .code = OperationErrorCode::Conflict,
                    .message =
                        setError.description.has_value() && !setError.description->empty()
                            ? QStringLiteral("The server refused to cancel the message: %1")
                                  .arg(QString::fromStdString(*setError.description))
                            : QStringLiteral("The server refused to cancel the message (%1).")
                                  .arg(QString::fromStdString(setError.type)),
                };
            }
            if (!std::ranges::contains(setResponse.updated, submissionId))
            {
                // RFC 8620 §5.3 reports every update in updated or notUpdated.
                if (const auto transitionError =
                        transitionGroup(javelin::jmap::sync::MutationStatus::Unknown))
                    co_return transitionError;
                co_return OperationError{
                    .code = OperationErrorCode::ProtocolViolation,
                    .message = QStringLiteral(
                        "The server did not report whether the message was cancelled."),
                };
            }

            // RFC 8621 §7.5: the implicit Email/set response shares the EmailSubmission/set
            // call id.
            bool emailAccepted = false;
            bool emailRejected = false;
            if (updatesEmail)
            {
                const auto implicitEmailResult = reader.require(
                    javelin::jmap::api::CallHandle<javelin::jmap::api::EmailSetResponse>{
                        .callId = handle.callId,
                    });
                const auto* implicitEmail =
                    std::get_if<javelin::jmap::api::EmailSetResponse>(&implicitEmailResult);
                const auto* implicitError =
                    std::get_if<javelin::jmap::api::ResponseReaderError>(&implicitEmailResult);
                emailAccepted = implicitEmail != nullptr &&
                                std::ranges::contains(implicitEmail->updated, emailId);
                emailRejected =
                    (implicitEmail != nullptr && implicitEmail->notUpdated.contains(emailId)) ||
                    (implicitError != nullptr &&
                     javelin::jmap::api::isDefinitiveMethodError(*implicitError));
            }

            auto transactionResult = javelin::jmap::sync::MutationProjectionTransaction::begin(
                connection, QStringLiteral("Accept scheduled send cancellation"));
            if (const auto* error =
                    std::get_if<javelin::jmap::cache::DatabaseError>(&transactionResult))
                co_return operationError(*error);
            auto transaction = std::get<javelin::jmap::sync::MutationProjectionTransaction>(
                std::move(transactionResult));
            javelin::jmap::cache::SubmissionRepository submissions{connection};
            if (const auto error = submissions.setUndoStatus(
                    transaction.cacheTransaction(), accountId, submissionId,
                    javelin::jmap::cache::SubmissionUndoStatus::Canceled))
                co_return operationError(*error);
            javelin::jmap::cache::SyncStateRepository states{connection};
            if (const auto error =
                    states.upsert(transaction.cacheTransaction(), submissionStateKey(accountId),
                                  setResponse.newState))
                co_return operationError(*error);
            if (const auto error = transaction.remove(dispatch.cancelMutationId))
                co_return operationError(*error);
            std::vector<javelin::jmap::sync::ConsistencyDomain> acceptedDomains{
                submissionDomain(accountId)};
            if (emailAccepted)
                acceptedDomains.push_back({.accountId = accountId, .dataType = "Email"});
            if (dispatch.emailMutationId.has_value())
            {
                if (emailAccepted)
                {
                    if (const auto error = transaction.remove(*dispatch.emailMutationId))
                        co_return operationError(*error);
                }
                else if (emailRejected)
                {
                    if (const auto error = rejectEmailMutation(connection, transaction, accountId,
                                                               emailId, *dispatch.emailMutationId))
                        co_return error;
                }
                else if (const auto error =
                             transaction.transition(*dispatch.emailMutationId,
                                                    javelin::jmap::sync::MutationStatus::Unknown))
                    co_return operationError(*error);
            }
            if (const auto error = transaction.advance(acceptedDomains))
                co_return operationError(*error);
            if (const auto error = transaction.commit())
                co_return operationError(*error);
            co_return std::nullopt;
        }

        // Moves an unknown mutation back to in_flight for a resubmission. Returns false when
        // another dispatch has already claimed it.
        [[nodiscard]] std::variant<bool, OperationError>
        reclaimUnknown(javelin::jmap::sync::MutationJournalRepository& journal,
                       javelin::jmap::sync::MutationProjectionTransaction& transaction,
                       const std::string_view mutationId)
        {
            const auto currentResult = journal.find(mutationId);
            if (const auto* error =
                    std::get_if<javelin::jmap::cache::DatabaseError>(&currentResult))
                return operationError(*error);
            const auto& current =
                std::get<std::optional<javelin::jmap::sync::MutationRecord>>(currentResult);
            if (!current.has_value() ||
                current->status != javelin::jmap::sync::MutationStatus::Unknown)
                return false;
            // in_flight is entered only from pending.
            for (const auto status : {javelin::jmap::sync::MutationStatus::Pending,
                                      javelin::jmap::sync::MutationStatus::InFlight})
            {
                if (const auto error = transaction.transition(mutationId, status))
                    return operationError(*error);
            }
            return true;
        }

        // Claims an unknown cancellation of a still-pending submission, with the unknown Email
        // change of its operation group, for resubmission. Returns nullopt when another dispatch
        // already holds it.
        [[nodiscard]] std::variant<std::optional<CancelDispatch>, OperationError>
        claimLostCancel(javelin::jmap::cache::DatabaseConnection& connection,
                        javelin::jmap::sync::MutationJournalRepository& journal,
                        javelin::jmap::sync::EmailMutationJournal& emailJournal,
                        javelin::jmap::sync::MutationProjectionTransaction& transaction,
                        const std::string_view accountId,
                        const javelin::jmap::sync::MutationRecord& record)
        {
            const auto claimed = reclaimUnknown(journal, transaction, record.mutationId);
            if (const auto* error = std::get_if<OperationError>(&claimed))
                return *error;
            if (!std::get<bool>(claimed))
                return std::nullopt;
            CancelDispatch dispatch{
                .accountId = std::string{accountId},
                .submissionId = record.objectId,
                .cancelMutationId = record.mutationId,
                .emailMutationId = std::nullopt,
                .emailChange =
                    {
                        .emailId = payloadEmailId(record).value_or(std::string{}),
                        .addMailboxIds = {},
                        .removeMailboxIds = {},
                        .addKeywords = {},
                        .removeKeywords = {},
                        .destroy = false,
                    },
            };
            const auto emailId = dispatch.emailChange.emailId;
            if (emailId.empty())
                return dispatch;
            if (record.operationGroupId.has_value())
            {
                const auto groupResult =
                    emailJournal.listForOperationGroup(accountId, *record.operationGroupId);
                if (const auto* error =
                        std::get_if<javelin::jmap::cache::DatabaseError>(&groupResult))
                    return operationError(*error);
                const auto& group =
                    std::get<std::vector<javelin::jmap::sync::EmailMutationRecord>>(groupResult);
                const auto email = std::ranges::find_if(
                    group,
                    [&emailId](const auto& candidate)
                    {
                        return candidate.patch.emailId == emailId &&
                               candidate.status == javelin::jmap::sync::MutationStatus::Unknown;
                    });
                if (email != group.end())
                {
                    const auto emailClaimed =
                        reclaimUnknown(journal, transaction, email->mutationId);
                    if (const auto* error = std::get_if<OperationError>(&emailClaimed))
                        return *error;
                    if (std::get<bool>(emailClaimed))
                    {
                        dispatch.emailMutationId = email->mutationId;
                        dispatch.emailChange = email->patch;
                        return dispatch;
                    }
                }
            }
            // The Email side settled on its own; the cancelled message still returns to Drafts
            // when the account has one.
            if (auto change = returnToDraftsChange(connection, accountId, emailId);
                std::holds_alternative<javelin::jmap::sync::EmailPatchMutation>(change))
                dispatch.emailChange =
                    std::get<javelin::jmap::sync::EmailPatchMutation>(std::move(change));
            return dispatch;
        }
    } // namespace

    ScheduledSendService::ScheduledSendService(
        javelin::jmap::cache::DatabaseConnection& connection,
        javelin::jmap::api::JmapMethodTransport& methodTransport)
        : m_connection(connection), m_methodTransport(methodTransport)
    {
    }

    QCoro::Task<std::variant<ScheduledSendRefreshSummary, OperationError>>
    ScheduledSendService::refresh(LiveConnectionSettings settings, std::string accountId)
    {
        auto resolved = resolveContext(m_connection, settings, accountId);
        if (auto* error = std::get_if<OperationError>(&resolved))
            co_return std::move(*error);
        const auto context = std::get<ResolvedContext>(std::move(resolved));
        const auto domain = submissionDomain(accountId);
        javelin::jmap::sync::ConsistencyDomainRepository domains{m_connection};
        javelin::jmap::sync::MutationJournalRepository journal{m_connection};

        for (int attempt = 0; attempt < maximumRefreshAttempts; ++attempt)
        {
            const auto fenceResult = domains.captureRefresh(domain);
            if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&fenceResult))
                co_return operationError(*error);
            const auto fence = std::get<javelin::jmap::sync::RefreshFence>(fenceResult);
            const auto unknownResult = journal.listByStatus(
                domain, javelin::jmap::sync::MutationStatus::Unknown, maximumUnknownPerRefresh);
            if (const auto* error =
                    std::get_if<javelin::jmap::cache::DatabaseError>(&unknownResult))
                co_return operationError(*error);
            const auto& unknown =
                std::get<std::vector<javelin::jmap::sync::MutationRecord>>(unknownResult);
            std::vector<std::string> unknownCreateEmailIds;
            for (const auto& record : unknown)
            {
                if (record.mutationKind != createMutationKind)
                    continue;
                if (const auto emailId = payloadEmailId(record);
                    emailId.has_value() && unknownCreateEmailIds.size() < context.maxObjectsInGet &&
                    std::ranges::find(unknownCreateEmailIds, *emailId) ==
                        unknownCreateEmailIds.end())
                    unknownCreateEmailIds.push_back(*emailId);
            }

            auto pendingResult = co_await fetchPendingSubmissions(m_methodTransport, context);
            if (auto* error = std::get_if<OperationError>(&pendingResult))
                co_return std::move(*error);
            const auto pending = std::get<PendingSnapshot>(std::move(pendingResult));
            const auto createEmailIds = unknownCreateEmailIds;
            auto createdResult = co_await fetchSubmissionsForEmails(
                m_methodTransport, context, std::move(unknownCreateEmailIds));
            if (auto* error = std::get_if<OperationError>(&createdResult))
                co_return std::move(*error);
            const auto& createdByEmail = std::get<
                std::unordered_map<std::string, std::vector<javelin::jmap::api::EmailSubmission>>>(
                createdResult);

            auto transactionResult = javelin::jmap::sync::MutationProjectionTransaction::begin(
                m_connection, QStringLiteral("Refresh scheduled sends"));
            if (const auto* error =
                    std::get_if<javelin::jmap::cache::DatabaseError>(&transactionResult))
                co_return operationError(*error);
            auto transaction = std::get<javelin::jmap::sync::MutationProjectionTransaction>(
                std::move(transactionResult));
            // Submission cancellations project at read time over the confirmed rows, so only
            // a submission mutation accepted after this refresh began makes it obsolete.
            const auto currentResult = domains.isCurrent(fence);
            if (const auto* error =
                    std::get_if<javelin::jmap::cache::DatabaseError>(&currentResult))
                co_return operationError(*error);
            if (!std::get<bool>(currentResult))
                continue;

            std::vector<javelin::jmap::cache::SubmissionRecord> pendingRecords;
            pendingRecords.reserve(pending.submissions.size());
            std::unordered_set<std::string> pendingIds;
            for (const auto& submission : pending.submissions)
            {
                pendingRecords.push_back(submissionRecord(accountId, submission));
                pendingIds.insert(submission.id);
            }
            javelin::jmap::cache::SubmissionRepository submissions{m_connection};
            if (const auto error = submissions.replacePending(transaction.cacheTransaction(),
                                                              accountId, pendingRecords))
                co_return operationError(*error);
            javelin::jmap::cache::SyncStateRepository states{m_connection};
            if (const auto error = states.upsert(transaction.cacheTransaction(),
                                                 submissionStateKey(accountId), pending.state))
                co_return operationError(*error);

            javelin::jmap::sync::EmailMutationJournal emailJournal{m_connection};
            std::size_t settled = 0;
            std::vector<CancelDispatch> resubmissions;
            for (const auto& record : unknown)
            {
                bool settle = false;
                if (record.mutationKind == cancelMutationKind)
                {
                    // A submission that is no longer pending can no longer be cancelled, and
                    // leaves the scheduled list whatever the lost request did; the Email side
                    // of the cancellation reconciles through its own mutation.
                    if (!pendingIds.contains(record.objectId))
                    {
                        settle = true;
                    }
                    else
                    {
                        // Still pending after the lost request, so the server will send the
                        // message the user cancelled. Setting undoStatus to canceled again is
                        // idempotent, so the cancellation is resubmitted.
                        auto claimed = claimLostCancel(m_connection, journal, emailJournal,
                                                       transaction, accountId, record);
                        if (auto* error = std::get_if<OperationError>(&claimed))
                            co_return std::move(*error);
                        if (auto& dispatch = std::get<std::optional<CancelDispatch>>(claimed))
                            resubmissions.push_back(std::move(*dispatch));
                    }
                }
                else if (record.mutationKind == createMutationKind)
                {
                    const auto emailId = payloadEmailId(record);
                    if (!emailId.has_value() || !std::ranges::contains(createEmailIds, *emailId))
                        continue;
                    if (const auto found = createdByEmail.find(*emailId);
                        found != createdByEmail.end())
                    {
                        // The send was created; record the submissions so a scheduled one can
                        // be cancelled.
                        for (const auto& submission : found->second)
                        {
                            if (const auto error =
                                    submissions.upsert(transaction.cacheTransaction(),
                                                       submissionRecord(accountId, submission)))
                                co_return operationError(*error);
                        }
                        settle = true;
                    }
                    else if (record.operationGroupId.has_value())
                    {
                        // Without a submission the outcome is the Email's: once its move to
                        // Sent has been confirmed or superseded by later server state, the
                        // submission create has nothing left to settle.
                        const auto groupResult =
                            emailJournal.listForOperationGroup(accountId, *record.operationGroupId);
                        if (const auto* error =
                                std::get_if<javelin::jmap::cache::DatabaseError>(&groupResult))
                            co_return operationError(*error);
                        const auto& group =
                            std::get<std::vector<javelin::jmap::sync::EmailMutationRecord>>(
                                groupResult);
                        settle = std::ranges::none_of(
                            group, [](const auto& email)
                            { return javelin::jmap::sync::projectsOptimistically(email.status); });
                    }
                }
                if (!settle)
                    continue;
                if (const auto error = transaction.remove(record.mutationId))
                    co_return operationError(*error);
                ++settled;
            }
            if (const auto error = transaction.commit())
                co_return operationError(*error);

            // The refresh is committed; a resubmission that fails or stays ambiguous is left to
            // its mutations and the next refresh.
            std::vector<std::string> affectedMailboxIds;
            std::size_t scheduledCount = pending.submissions.size();
            for (auto& dispatch : resubmissions)
            {
                for (auto& mailboxId : changedMailboxIds(dispatch.emailChange))
                {
                    if (!std::ranges::contains(affectedMailboxIds, mailboxId))
                        affectedMailboxIds.push_back(std::move(mailboxId));
                }
                if (const auto error = co_await dispatchCancel(m_connection, m_methodTransport,
                                                               context, std::move(dispatch)))
                {
                    if (error->code == OperationErrorCode::LocalStorageFailure ||
                        error->code == OperationErrorCode::LocalStorageBusy)
                        co_return *error;
                    continue;
                }
                if (scheduledCount > 0)
                    --scheduledCount;
            }
            co_return ScheduledSendRefreshSummary{
                .accountId = accountId,
                .scheduledCount = scheduledCount,
                .settledUnknownCount = settled,
                .affectedMailboxIds = std::move(affectedMailboxIds),
            };
        }
        co_return OperationError{
            .code = OperationErrorCode::Conflict,
            .message = QStringLiteral("Scheduled messages changed repeatedly during refresh."),
        };
    }

    QCoro::Task<std::variant<CancelScheduledSendSummary, OperationError>>
    ScheduledSendService::cancel(LiveConnectionSettings settings,
                                 CancelScheduledSendRequest request)
    {
        auto resolved = resolveContext(m_connection, settings, request.accountId);
        if (auto* error = std::get_if<OperationError>(&resolved))
            co_return std::move(*error);
        const auto context = std::get<ResolvedContext>(std::move(resolved));
        const auto& accountId = request.accountId;
        const auto& submissionId = request.submissionId;
        const auto domain = submissionDomain(accountId);

        javelin::jmap::cache::SubmissionRepository submissions{m_connection};
        const auto submissionResult = submissions.find(accountId, submissionId);
        if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&submissionResult))
            co_return operationError(*error);
        const auto& submission =
            std::get<std::optional<javelin::jmap::cache::SubmissionRecord>>(submissionResult);
        if (!submission.has_value() ||
            submission->undoStatus != javelin::jmap::cache::SubmissionUndoStatus::Pending)
            co_return OperationError{
                .code = OperationErrorCode::NotFound,
                .message = QStringLiteral("The message is no longer scheduled."),
            };
        javelin::jmap::sync::MutationJournalRepository journal{m_connection};
        const auto activeResult = journal.listForObject(domain, submissionId);
        if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&activeResult))
            co_return operationError(*error);
        if (std::ranges::any_of(
                std::get<std::vector<javelin::jmap::sync::MutationRecord>>(activeResult),
                [](const auto& record)
                {
                    return record.mutationKind == cancelMutationKind &&
                           javelin::jmap::sync::projectsOptimistically(record.status);
                }))
            co_return OperationError{
                .code = OperationErrorCode::Conflict,
                .message = QStringLiteral("The scheduled message is already being cancelled."),
            };

        auto changeResult = returnToDraftsChange(m_connection, accountId, submission->emailId);
        if (auto* error = std::get_if<OperationError>(&changeResult))
            co_return std::move(*error);
        auto emailChange =
            std::get<javelin::jmap::sync::EmailPatchMutation>(std::move(changeResult));
        javelin::jmap::cache::EmailRepository emails{m_connection};
        const auto emailResult = emails.find(accountId, submission->emailId);
        if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&emailResult))
            co_return operationError(*error);
        const auto& cachedEmail =
            std::get<std::optional<javelin::jmap::domain::Email>>(emailResult);
        if (!cachedEmail.has_value())
            co_return OperationError{
                .code = OperationErrorCode::LocalStorageFailure,
                .message = QStringLiteral("The scheduled message is missing from the local cache."),
            };
        javelin::jmap::cache::SyncStateRepository states{m_connection};
        const auto stateResult = states.find(submissionStateKey(accountId));
        if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&stateResult))
            co_return operationError(*error);
        const auto& cachedState =
            std::get<std::optional<javelin::jmap::cache::SyncStateRecord>>(stateResult);
        const auto baseState = cachedState.has_value()
                                   ? std::optional<std::string>{cachedState->stateToken}
                                   : std::nullopt;

        const auto operationGroupId =
            QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString();
        const auto emailMutationId =
            QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString();
        const auto cancelMutationId =
            QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString();
        const javelin::jmap::sync::EmailMutationRecord emailMutation{
            .mutationId = emailMutationId,
            .operationGroupId = operationGroupId,
            .accountId = accountId,
            .status = javelin::jmap::sync::MutationStatus::Pending,
            .patch = emailChange,
            .baseMailboxIds = cachedEmail->mailboxIds,
            .baseKeywords = cachedEmail->keywords,
            .baseState = std::nullopt,
            .acceptedState = std::nullopt,
            .errorJson = std::nullopt,
        };
        const std::array companionRecords{javelin::jmap::sync::MutationRecord{
            .mutationId = cancelMutationId,
            .operationGroupId = operationGroupId,
            .domain = domain,
            .objectId = submissionId,
            .mutationKind = std::string{cancelMutationKind},
            .status = javelin::jmap::sync::MutationStatus::Pending,
            .payloadJson = QJsonDocument{QJsonObject{{QStringLiteral("emailId"),
                                                      QString::fromStdString(submission->emailId)}}}
                               .toJson(QJsonDocument::Compact)
                               .toStdString(),
            .baseState = baseState,
            .acceptedState = std::nullopt,
            .errorJson = std::nullopt,
        }};
        javelin::jmap::sync::EmailMutationJournal emailJournal{m_connection};
        const auto projectedEmail =
            javelin::jmap::sync::projectEmailMutations(*cachedEmail, {emailMutation});
        if (const auto error =
                emailJournal.queueGroup(emailMutation, projectedEmail, companionRecords))
            co_return operationError(*error);

        {
            auto transactionResult = javelin::jmap::sync::MutationProjectionTransaction::begin(
                m_connection, QStringLiteral("Dispatch scheduled send cancellation"));
            if (const auto* error =
                    std::get_if<javelin::jmap::cache::DatabaseError>(&transactionResult))
                co_return operationError(*error);
            auto transaction = std::get<javelin::jmap::sync::MutationProjectionTransaction>(
                std::move(transactionResult));
            for (const auto& mutationId : {emailMutationId, cancelMutationId})
            {
                if (const auto error = transaction.transition(
                        mutationId, javelin::jmap::sync::MutationStatus::InFlight))
                    co_return operationError(*error);
            }
            if (const auto error = transaction.commit())
                co_return operationError(*error);
        }

        auto affectedMailboxIds = changedMailboxIds(emailChange);
        if (const auto error = co_await dispatchCancel(m_connection, m_methodTransport, context,
                                                       {
                                                           .accountId = accountId,
                                                           .submissionId = submissionId,
                                                           .cancelMutationId = cancelMutationId,
                                                           .emailMutationId = emailMutationId,
                                                           .emailChange = std::move(emailChange),
                                                       }))
            co_return *error;
        co_return CancelScheduledSendSummary{
            .accountId = accountId,
            .submissionId = submissionId,
            .emailId = submission->emailId,
            .affectedMailboxIds = std::move(affectedMailboxIds),
        };
    }
} // namespace javelin::jmap::submission
