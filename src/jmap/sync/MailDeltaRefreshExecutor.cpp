#include "jmap/sync/MailDeltaRefreshExecutor.h"

#include "jmap/sync/MailCacheRevision.h"

#include "jmap/api/MailMethods.h"
#include "jmap/api/ResponseReader.h"
#include "jmap/cache/EmailRepository.h"
#include "jmap/cache/MailboxRepository.h"
#include "jmap/cache/MailboxWindowRepository.h"
#include "jmap/cache/NotificationRepository.h"
#include "jmap/cache/SearchWindowRepository.h"
#include "jmap/cache/SyncStateRepository.h"
#include "jmap/cache/ThreadRepository.h"
#include "jmap/sync/ConsistencyDomain.h"
#include "jmap/sync/EmailMutationJournal.h"
#include "jmap/sync/MailNotificationEligibility.h"
#include "jmap/sync/MailboxMutationJournal.h"
#include "jmap/sync/MailboxRefreshExecutor.h"
#include "jmap/sync/MutationJournal.h"

#include <QSqlError>
#include <QSqlQuery>

#include <algorithm>
#include <cstddef>
#include <optional>
#include <unordered_map>
#include <unordered_set>

namespace javelin::jmap::sync
{

    namespace
    {
        using javelin::jmap::api::CallHandle;
        using javelin::jmap::api::EmailChangesResponse;
        using javelin::jmap::api::EmailGetResponse;
        using javelin::jmap::api::MailboxChangesResponse;
        using javelin::jmap::api::MailboxGetResponse;

        constexpr std::uint64_t notificationBodyPartBytes = 64 * 1024;
        constexpr std::uint64_t notificationBodyPageSize = 32;
        constexpr std::size_t notificationBodyTotalBytes = 128 * 1024;

        [[nodiscard]] std::optional<javelin::jmap::api::EmailGetBodyOptions>
        incomingBodyOptions(bool fetchBodies)
        {
            if (!fetchBodies)
                return std::nullopt;
            return javelin::jmap::api::EmailGetBodyOptions{
                .bodyProperties = {"partId", "type"},
                .fetchTextBodyValues = true,
                .fetchHTMLBodyValues = false,
                .fetchAllBodyValues = false,
                .maxBodyValueBytes = notificationBodyPartBytes,
            };
        }

        [[nodiscard]] std::optional<javelin::jmap::cache::MailNotificationBody>
        notificationBody(const std::vector<javelin::jmap::api::EmailContent>& contents,
                         std::string_view emailId)
        {
            const auto content =
                std::ranges::find(contents, emailId, &javelin::jmap::api::EmailContent::id);
            if (content == contents.end())
                return std::nullopt;
            javelin::jmap::cache::MailNotificationBody body;
            for (const auto& part : content->textBody)
            {
                if (!part.partId)
                    continue;
                const auto value = content->bodyValues.find(*part.partId);
                if (value == content->bodyValues.end() || value->second.isEncodingProblem ||
                    value->second.isTruncated)
                    continue;
                const auto type = QString::fromStdString(part.type);
                auto* text = type.compare(QStringLiteral("text/plain"), Qt::CaseInsensitive) == 0
                                 ? &body.plainText
                             : type.compare(QStringLiteral("text/html"), Qt::CaseInsensitive) == 0
                                 ? &body.html
                                 : nullptr;
                if (text == nullptr || value->second.value.empty())
                    continue;
                if (value->second.value.size() + body.plainText.size() + body.html.size() + 1 >
                    notificationBodyTotalBytes)
                    break;
                *text += value->second.value;
                *text += '\n';
            }
            if (body.plainText.empty() && body.html.empty())
                return std::nullopt;
            return body;
        }

        struct DeltaHandles
        {
            std::optional<CallHandle<MailboxChangesResponse>> mailboxChanges;
            std::optional<CallHandle<MailboxGetResponse>> createdMailboxes;
            std::optional<CallHandle<MailboxGetResponse>> updatedMailboxes;
            std::optional<CallHandle<EmailChangesResponse>> emailChanges;
            std::optional<CallHandle<EmailGetResponse>> createdEmails;
        };

        struct ParsedDelta
        {
            std::optional<MailboxChangesResponse> mailboxChanges;
            std::vector<javelin::jmap::domain::Mailbox> mailboxes;
            std::vector<std::string> lateDestroyedMailboxes;
            bool mailboxNeedsContinuation = false;
            bool mailboxNeedsFullRefresh = false;
            std::optional<EmailChangesResponse> emailChanges;
            std::vector<javelin::jmap::domain::Email> emails;
            std::vector<javelin::jmap::api::EmailContent> bodyContents;
            std::vector<std::string> lateDestroyedEmails;
            bool emailNeedsContinuation = false;
            bool emailNeedsFullRefresh = false;
        };

        struct MaterializationAssessment
        {
            bool complete = true;
            bool needsContinuation = false;
            std::vector<std::string> lateDestroyed;
        };

        struct EmailRebaselineSnapshot
        {
            std::string state;
            std::vector<javelin::jmap::domain::Email> emails;
            std::vector<std::string> notFound;
        };

        using EmailWorkingSetResult =
            std::variant<std::vector<std::string>, javelin::jmap::cache::DatabaseError>;
        using EmailRebaselineFetchResult = std::variant<EmailRebaselineSnapshot, OperationError>;

        [[nodiscard]] javelin::jmap::cache::SyncStateKey syncKey(const std::string_view accountId,
                                                                 const std::string_view type)
        {
            return {
                .accountId = std::string{accountId},
                .objectType = std::string{type},
                .queryKey = {},
            };
        }

        template <typename T> void appendUnique(std::vector<T>& destination, const T& value)
        {
            if (std::ranges::find(destination, value) == destination.end())
                destination.push_back(value);
        }

        template <typename T>
        void appendUnique(std::vector<T>& destination, const std::vector<T>& values)
        {
            for (const auto& value : values)
                appendUnique(destination, value);
        }

        template <typename Object>
        [[nodiscard]] MaterializationAssessment
        assessMaterialization(const std::vector<std::string>& requestedIds,
                              const std::vector<Object>& returned,
                              const std::vector<std::string>& notFound,
                              const std::string_view changesState, const std::string_view getState)
        {
            MaterializationAssessment assessment{
                .complete = true,
                .needsContinuation = getState != changesState,
                .lateDestroyed = notFound,
            };
            std::unordered_set<std::string> requested(requestedIds.begin(), requestedIds.end());
            std::unordered_set<std::string> accounted(notFound.begin(), notFound.end());
            for (const auto& object : returned)
            {
                if (!requested.contains(object.id) || !accounted.insert(object.id).second)
                {
                    assessment.complete = false;
                    continue;
                }
            }
            for (const auto& id : notFound)
            {
                if (!requested.contains(id))
                    assessment.complete = false;
            }
            for (const auto& id : requestedIds)
            {
                if (!accounted.contains(id))
                    assessment.complete = false;
            }
            if (!notFound.empty())
                assessment.needsContinuation = true;
            return assessment;
        }

        [[nodiscard]] bool sameSet(std::vector<std::string> left, std::vector<std::string> right)
        {
            std::ranges::sort(left);
            std::ranges::sort(right);
            return left == right;
        }

        using NotificationMailboxSelectionResult =
            std::variant<std::string, javelin::jmap::cache::DatabaseError>;
        using NotificationMailboxIdsResult =
            std::variant<std::vector<std::string>, javelin::jmap::cache::DatabaseError>;

        [[nodiscard]] NotificationMailboxIdsResult notificationMailboxIdsForTransition(
            javelin::jmap::cache::NotificationRepository& notifications,
            const std::string_view accountId,
            const std::optional<std::vector<std::string>>& notificationBaselineMailboxIds)
        {
            auto activeResult = notifications.activeMailboxIds(accountId);
            if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&activeResult))
                return *error;
            auto activeMailboxIds = std::get<std::vector<std::string>>(std::move(activeResult));
            if (!notificationBaselineMailboxIds.has_value())
                return activeMailboxIds;

            const std::unordered_set<std::string> desired{notificationBaselineMailboxIds->begin(),
                                                          notificationBaselineMailboxIds->end()};
            std::erase_if(activeMailboxIds, [&desired](const auto& mailboxId)
                          { return !desired.contains(mailboxId); });
            return activeMailboxIds;
        }

        [[nodiscard]] NotificationMailboxSelectionResult
        chooseNotificationMailbox(javelin::jmap::cache::MailboxRepository& mailboxes,
                                  const std::string_view accountId,
                                  std::vector<std::string> qualifyingMailboxIds)
        {
            std::ranges::sort(qualifyingMailboxIds);
            for (const auto& mailboxId : qualifyingMailboxIds)
            {
                const auto mailboxResult = mailboxes.find(accountId, mailboxId);
                if (const auto* error =
                        std::get_if<javelin::jmap::cache::DatabaseError>(&mailboxResult))
                    return *error;
                const auto& mailbox =
                    std::get<std::optional<javelin::jmap::domain::Mailbox>>(mailboxResult);
                if (mailbox.has_value() && mailbox->role == std::optional<std::string>{"inbox"})
                    return mailboxId;
            }
            return qualifyingMailboxIds.front();
        }

        [[nodiscard]] EmailWorkingSetResult
        localEmailWorkingSet(javelin::jmap::cache::DatabaseConnection& connection,
                             const std::string_view accountId)
        {
            QSqlQuery query{connection.database()};
            query.prepare(QStringLiteral(
                "WITH local_email_ids(email_id) AS ("
                " SELECT email_id FROM emails WHERE account_id=:account_id"
                " UNION SELECT email_id FROM offline_mailbox_membership WHERE "
                "account_id=:account_id"
                " UNION SELECT email_id FROM mailbox_query_window_items WHERE "
                "account_id=:account_id"
                " UNION SELECT email_id FROM search_window_items WHERE account_id=:account_id"
                " UNION SELECT email_id FROM thread_email_members WHERE account_id=:account_id"
                " UNION SELECT email_id FROM raw_message_sources WHERE account_id=:account_id"
                ") SELECT email_id FROM local_email_ids ORDER BY email_id"));
            query.bindValue(QStringLiteral(":account_id"), QString::fromUtf8(accountId));
            if (!query.exec())
            {
                return javelin::jmap::cache::databaseError(
                    QStringLiteral("Collect Email rebaseline working set"), query.lastError());
            }

            std::vector<std::string> ids;
            while (query.next())
                ids.push_back(query.value(0).toString().toStdString());

            EmailMutationJournal mutations{connection};
            const auto activeResult = mutations.listActive(accountId);
            if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&activeResult))
                return *error;
            for (const auto& mutation : std::get<std::vector<EmailMutationRecord>>(activeResult))
                appendUnique(ids, mutation.patch.emailId);

            std::ranges::sort(ids);
            ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
            return ids;
        }

        [[nodiscard]] std::optional<OperationError>
        validateRebaselineResponse(const std::string_view remoteAccountId,
                                   const std::vector<std::string>& requestedIds,
                                   const EmailGetResponse& response)
        {
            if (const auto accountError = validateResponseAccountId(
                    remoteAccountId, response.accountId, u"Email/get rebaseline"))
                return *accountError;
            if (response.state.empty())
            {
                return OperationError{
                    .code = OperationErrorCode::ProtocolViolation,
                    .message = QStringLiteral("Email/get rebaseline returned an empty state."),
                };
            }

            std::unordered_set<std::string> requested(requestedIds.begin(), requestedIds.end());
            std::unordered_set<std::string> accounted;
            accounted.reserve(requestedIds.size());
            for (const auto& email : response.list)
            {
                if (!requested.contains(email.id) || !accounted.insert(email.id).second)
                {
                    return OperationError{
                        .code = OperationErrorCode::ProtocolViolation,
                        .message = QStringLiteral(
                            "Email/get rebaseline returned an unexpected or duplicate Email."),
                    };
                }
            }
            for (const auto& emailId : response.notFound)
            {
                if (!requested.contains(emailId) || !accounted.insert(emailId).second)
                {
                    return OperationError{
                        .code = OperationErrorCode::ProtocolViolation,
                        .message = QStringLiteral("Email/get rebaseline returned an unexpected or "
                                                  "duplicate notFound id."),
                    };
                }
            }
            if (accounted.size() != requested.size())
            {
                return OperationError{
                    .code = OperationErrorCode::ProtocolViolation,
                    .message = QStringLiteral(
                        "Email/get rebaseline did not account for every requested Email."),
                };
            }
            return std::nullopt;
        }

        [[nodiscard]] QCoro::Task<EmailRebaselineFetchResult>
        fetchStableEmailRebaseline(javelin::jmap::api::MethodCaller& methodCaller,
                                   const javelin::jmap::api::ApiRequestContext& apiRequestContext,
                                   const std::string& remoteAccountId,
                                   const std::vector<std::string>& workingSet)
        {
            constexpr std::size_t defaultObjectsPerGet = 100;
            constexpr std::size_t defaultCallsPerRequest = 16;
            constexpr std::size_t maxStableStateAttempts = 3;
            const auto objectsPerGet =
                apiRequestContext.requestLimits.has_value()
                    ? static_cast<std::size_t>(apiRequestContext.requestLimits->maxObjectsInGet)
                    : defaultObjectsPerGet;
            const auto callsPerRequest =
                apiRequestContext.requestLimits.has_value()
                    ? static_cast<std::size_t>(apiRequestContext.requestLimits->maxCallsInRequest)
                    : defaultCallsPerRequest;
            if (objectsPerGet == 0 || callsPerRequest == 0)
            {
                co_return OperationError{
                    .code = OperationErrorCode::ProtocolViolation,
                    .message = QStringLiteral("The server advertises invalid JMAP request limits."),
                };
            }

            const auto chunkCount = workingSet.empty()
                                        ? std::size_t{1}
                                        : (workingSet.size() + objectsPerGet - 1) / objectsPerGet;
            for (std::size_t attempt = 0; attempt < maxStableStateAttempts; ++attempt)
            {
                EmailRebaselineSnapshot snapshot;
                std::optional<std::string> stableState;
                bool stateChangedDuringPass = false;
                std::size_t chunkIndex = 0;
                while (chunkIndex < chunkCount)
                {
                    struct PendingGet
                    {
                        CallHandle<EmailGetResponse> handle;
                        std::vector<std::string> ids;
                    };
                    std::vector<PendingGet> pending;
                    pending.reserve(std::min(callsPerRequest, chunkCount - chunkIndex));
                    javelin::jmap::api::RequestBuilder builder;
                    builder.useCore().useMail();
                    for (std::size_t call = 0; call < callsPerRequest && chunkIndex < chunkCount;
                         ++call, ++chunkIndex)
                    {
                        std::vector<std::string> ids;
                        if (!workingSet.empty())
                        {
                            const auto begin = chunkIndex * objectsPerGet;
                            const auto end = std::min(begin + objectsPerGet, workingSet.size());
                            ids.assign(workingSet.begin() + static_cast<std::ptrdiff_t>(begin),
                                       workingSet.begin() + static_cast<std::ptrdiff_t>(end));
                        }
                        const auto request = javelin::jmap::api::emailGet({
                            .accountId = remoteAccountId,
                            .ids = ids,
                            .idsReference = std::nullopt,
                            .properties = std::nullopt,
                        });
                        if (!request.has_value())
                        {
                            co_return OperationError{
                                .code = OperationErrorCode::InvalidRequest,
                                .message = QStringLiteral(
                                    "Failed to encode Email/get rebaseline request."),
                            };
                        }
                        const auto callId =
                            std::string{"email-rebaseline-"} + std::to_string(chunkIndex);
                        pending.push_back(PendingGet{
                            .handle = builder.call(*request, callId),
                            .ids = std::move(ids),
                        });
                    }

                    const auto envelopeResult =
                        co_await methodCaller.call(apiRequestContext, builder);
                    if (const auto* error =
                            std::get_if<javelin::jmap::api::TransportError>(&envelopeResult))
                        co_return operationError(*error);
                    if (const auto* error =
                            std::get_if<javelin::jmap::api::AuthError>(&envelopeResult))
                        co_return operationError(*error);
                    if (const auto* error =
                            std::get_if<javelin::jmap::api::ProtocolError>(&envelopeResult))
                        co_return operationError(*error);

                    const javelin::jmap::api::ResponseReader reader{
                        std::get<javelin::jmap::api::ResponseEnvelope>(envelopeResult)};
                    for (const auto& requested : pending)
                    {
                        const auto result = reader.require(requested.handle);
                        if (const auto* error =
                                std::get_if<javelin::jmap::api::ResponseReaderError>(&result))
                            co_return operationError(*error);
                        const auto& response = std::get<EmailGetResponse>(result);
                        if (const auto error = validateRebaselineResponse(remoteAccountId,
                                                                          requested.ids, response))
                            co_return *error;

                        if (!stableState.has_value())
                            stableState = response.state;
                        else if (*stableState != response.state)
                        {
                            stateChangedDuringPass = true;
                            break;
                        }
                        snapshot.emails.insert(snapshot.emails.end(), response.list.begin(),
                                               response.list.end());
                        snapshot.notFound.insert(snapshot.notFound.end(), response.notFound.begin(),
                                                 response.notFound.end());
                    }
                    if (stateChangedDuringPass)
                        break;
                }
                if (!stateChangedDuringPass && stableState.has_value())
                {
                    snapshot.state = std::move(*stableState);
                    co_return snapshot;
                }
            }

            co_return OperationError{
                .code = OperationErrorCode::ServerFailure,
                .message = QStringLiteral(
                    "Email state kept changing while rebuilding the local Email baseline."),
            };
        }

        [[nodiscard]] bool
        isRecoverableChangesError(const javelin::jmap::api::ResponseReaderError& error)
        {
            return error.code == javelin::jmap::api::ResponseReaderErrorCode::MethodError &&
                   error.methodError.has_value() &&
                   (error.methodError->type == "cannotCalculateChanges" ||
                    error.methodError->type == "tooManyChanges");
        }

        template <typename Response>
        [[nodiscard]] std::optional<OperationError>
        readRequired(const javelin::jmap::api::ResponseReader& reader,
                     const CallHandle<Response>& handle, Response& response)
        {
            const auto result = reader.require(handle);
            if (const auto* error = std::get_if<javelin::jmap::api::ResponseReaderError>(&result))
                return operationError(*error);
            response = std::get<Response>(result);
            return std::nullopt;
        }

        [[nodiscard]] std::optional<OperationError>
        addMailboxDeltaCalls(javelin::jmap::api::RequestBuilder& builder,
                             const std::string_view accountId, const std::string_view sinceState,
                             const std::optional<std::uint64_t> maxChanges, DeltaHandles& handles)
        {
            const auto changes = javelin::jmap::api::mailboxChanges({
                .accountId = std::string{accountId},
                .sinceState = std::string{sinceState},
                .maxChanges = maxChanges,
            });
            if (!changes.has_value())
                return OperationError{
                    .message = QStringLiteral("Failed to encode Mailbox/changes."),
                };
            handles.mailboxChanges = builder.call(*changes, "mailbox-changes");

            const auto created = javelin::jmap::api::mailboxGet(javelin::jmap::api::getRequestFrom(
                std::string{accountId}, *handles.mailboxChanges, "/created"));
            const auto updated = javelin::jmap::api::mailboxGet(javelin::jmap::api::getRequestFrom(
                std::string{accountId}, *handles.mailboxChanges, "/updated"));
            if (!created.has_value() || !updated.has_value())
                return OperationError{
                    .message = QStringLiteral("Failed to encode delta Mailbox/get."),
                };
            handles.createdMailboxes = builder.call(*created, "created-mailboxes");
            handles.updatedMailboxes = builder.call(*updated, "updated-mailboxes");
            return std::nullopt;
        }

        [[nodiscard]] std::optional<OperationError>
        addEmailDeltaCalls(javelin::jmap::api::RequestBuilder& builder,
                           const std::string_view accountId, const std::string_view sinceState,
                           const std::optional<std::uint64_t> maxChanges, DeltaHandles& handles)
        {
            const auto changes = javelin::jmap::api::emailChanges({
                .accountId = std::string{accountId},
                .sinceState = std::string{sinceState},
                .maxChanges = maxChanges,
            });
            if (!changes.has_value())
                return OperationError{
                    .message = QStringLiteral("Failed to encode Email/changes."),
                };
            handles.emailChanges = builder.call(*changes, "email-changes");

            const auto created = javelin::jmap::api::emailGet(
                javelin::jmap::api::getRequestFrom(std::string{accountId}, *handles.emailChanges,
                                                   "/created"),
                std::nullopt);
            if (!created.has_value())
                return OperationError{
                    .message = QStringLiteral("Failed to encode delta Email/get."),
                };
            handles.createdEmails = builder.call(*created, "created-emails");
            return std::nullopt;
        }

        [[nodiscard]] std::variant<ParsedDelta, OperationError>
        parseDelta(const javelin::jmap::api::ResponseEnvelope& envelope,
                   const DeltaHandles& handles)
        {
            const javelin::jmap::api::ResponseReader reader{envelope};
            ParsedDelta parsed;
            if (handles.mailboxChanges.has_value())
            {
                const auto changesResult = reader.require(*handles.mailboxChanges);
                if (const auto* error =
                        std::get_if<javelin::jmap::api::ResponseReaderError>(&changesResult))
                {
                    if (isRecoverableChangesError(*error))
                    {
                        parsed.mailboxNeedsFullRefresh = true;
                    }
                    else
                    {
                        return operationError(*error);
                    }
                }
                else
                {
                    parsed.mailboxChanges = std::get<MailboxChangesResponse>(changesResult);
                    MailboxGetResponse created;
                    MailboxGetResponse updated;
                    if (const auto readError =
                            readRequired(reader, *handles.createdMailboxes, created))
                        return *readError;
                    if (const auto readError =
                            readRequired(reader, *handles.updatedMailboxes, updated))
                        return *readError;
                    const auto createdAssessment = assessMaterialization(
                        parsed.mailboxChanges->created, created.list, created.notFound,
                        parsed.mailboxChanges->newState, created.state);
                    const auto updatedAssessment = assessMaterialization(
                        parsed.mailboxChanges->updated, updated.list, updated.notFound,
                        parsed.mailboxChanges->newState, updated.state);
                    if (!createdAssessment.complete || !updatedAssessment.complete ||
                        created.accountId != parsed.mailboxChanges->accountId ||
                        updated.accountId != parsed.mailboxChanges->accountId)
                    {
                        parsed.mailboxChanges.reset();
                        parsed.mailboxNeedsFullRefresh = true;
                    }
                    else
                    {
                        parsed.mailboxNeedsContinuation = createdAssessment.needsContinuation ||
                                                          updatedAssessment.needsContinuation;
                        parsed.lateDestroyedMailboxes = createdAssessment.lateDestroyed;
                        appendUnique(parsed.lateDestroyedMailboxes,
                                     updatedAssessment.lateDestroyed);
                        parsed.mailboxes = std::move(created.list);
                        parsed.mailboxes.insert(parsed.mailboxes.end(),
                                                std::make_move_iterator(updated.list.begin()),
                                                std::make_move_iterator(updated.list.end()));
                    }
                }
            }
            if (handles.emailChanges.has_value())
            {
                const auto changesResult = reader.require(*handles.emailChanges);
                if (const auto* error =
                        std::get_if<javelin::jmap::api::ResponseReaderError>(&changesResult))
                {
                    if (isRecoverableChangesError(*error))
                    {
                        parsed.emailNeedsFullRefresh = true;
                    }
                    else
                    {
                        return operationError(*error);
                    }
                }
                else
                {
                    parsed.emailChanges = std::get<EmailChangesResponse>(changesResult);
                    EmailGetResponse created;
                    if (const auto readError =
                            readRequired(reader, *handles.createdEmails, created))
                        return *readError;
                    const auto createdAssessment = assessMaterialization(
                        parsed.emailChanges->created, created.list, created.notFound,
                        parsed.emailChanges->newState, created.state);
                    if (!createdAssessment.complete ||
                        created.accountId != parsed.emailChanges->accountId)
                    {
                        parsed.emailChanges.reset();
                        parsed.emailNeedsFullRefresh = true;
                    }
                    else
                    {
                        parsed.emailNeedsContinuation = createdAssessment.needsContinuation;
                        parsed.lateDestroyedEmails = createdAssessment.lateDestroyed;
                        parsed.emails = std::move(created.list);
                        parsed.bodyContents = std::move(created.bodyContents);
                    }
                }
            }
            return parsed;
        }

        void mergeSummary(MailDeltaRefreshSummary& destination,
                          const MailDeltaRefreshSummary& source)
        {
            destination.mailboxChanged = destination.mailboxChanged || source.mailboxChanged;
            destination.emailChanged = destination.emailChanged || source.emailChanged;
            destination.mailboxNeedsFullRefresh =
                destination.mailboxNeedsFullRefresh || source.mailboxNeedsFullRefresh;
            destination.emailNeedsFullRefresh =
                destination.emailNeedsFullRefresh || source.emailNeedsFullRefresh;
            destination.mailboxQueriesNeedReconciliation =
                destination.mailboxQueriesNeedReconciliation ||
                source.mailboxQueriesNeedReconciliation;
            destination.notificationEventsCreated =
                destination.notificationEventsCreated || source.notificationEventsCreated;
            destination.notificationBaselineEstablished =
                destination.notificationBaselineEstablished ||
                source.notificationBaselineEstablished;
            destination.superseded = destination.superseded || source.superseded;
            destination.backgroundRecoveryAccountWide =
                destination.backgroundRecoveryAccountWide || source.backgroundRecoveryAccountWide;
            mergeMailCommitEffects(destination.effects, source.effects);
            appendUnique(destination.changedMailboxIds, source.changedMailboxIds);
            appendUnique(destination.queryAffectedMailboxIds, source.queryAffectedMailboxIds);
            appendUnique(destination.insertedEmailIds, source.insertedEmailIds);
            std::ranges::sort(destination.changedMailboxIds);
            std::ranges::sort(destination.queryAffectedMailboxIds);
        }

        [[nodiscard]] QCoro::Task<MailDeltaRefreshResult> rebaselineAccountEmails(
            javelin::jmap::cache::DatabaseConnection& databaseConnection,
            javelin::jmap::api::MethodCaller& methodCaller,
            const javelin::jmap::api::ApiRequestContext& apiRequestContext,
            const std::string& accountId, const std::string& remoteAccountId,
            const std::optional<std::string>& expectedState,
            const std::optional<std::vector<std::string>>& notificationBaselineMailboxIds)
        {
            ConsistencyDomainRepository consistency{databaseConnection};
            MailCacheRevisionRepository cacheRevisions{databaseConnection};
            const auto revisionResult = cacheRevisions.capture(accountId);
            if (const auto* error =
                    std::get_if<javelin::jmap::cache::DatabaseError>(&revisionResult))
                co_return operationError(*error);
            const auto revisionFence = std::get<MailCacheRevisionFence>(revisionResult);
            const auto fenceResult =
                consistency.captureRefresh({.accountId = accountId, .dataType = "Email"});
            if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&fenceResult))
                co_return operationError(*error);
            const auto fence = std::get<RefreshFence>(fenceResult);

            const auto workingSetResult = localEmailWorkingSet(databaseConnection, accountId);
            if (const auto* error =
                    std::get_if<javelin::jmap::cache::DatabaseError>(&workingSetResult))
                co_return operationError(*error);
            const auto& workingSet = std::get<std::vector<std::string>>(workingSetResult);

            const auto fetched = co_await fetchStableEmailRebaseline(
                methodCaller, apiRequestContext, remoteAccountId, workingSet);
            if (const auto* error = std::get_if<OperationError>(&fetched))
                co_return *error;
            const auto& snapshot = std::get<EmailRebaselineSnapshot>(fetched);

            const auto canCommit = consistency.isCurrent(fence);
            if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&canCommit))
                co_return operationError(*error);
            if (!std::get<bool>(canCommit))
            {
                MailDeltaRefreshSummary superseded;
                superseded.superseded = true;
                co_return superseded;
            }

            MailDeltaRefreshSummary summary;
            javelin::jmap::cache::EmailRepository emails{databaseConnection};
            javelin::jmap::cache::MailboxRepository mailboxes{databaseConnection};
            javelin::jmap::cache::MailboxWindowRepository mailboxWindows{databaseConnection};
            javelin::jmap::cache::NotificationRepository notifications{databaseConnection};
            javelin::jmap::cache::SearchWindowRepository searchWindows{databaseConnection};
            javelin::jmap::cache::ThreadRepository threads{databaseConnection};
            javelin::jmap::sync::EmailMutationJournal emailMutations{databaseConnection};
            bool searchWindowsAffected = false;
            std::vector<std::string> staleThreadIds;
            std::vector<std::string> changedEmailIds;
            std::vector<javelin::jmap::cache::MailNotificationEventInput> notificationEvents;
            const auto notificationMailboxResult = notificationMailboxIdsForTransition(
                notifications, accountId, notificationBaselineMailboxIds);
            if (const auto* error =
                    std::get_if<javelin::jmap::cache::DatabaseError>(&notificationMailboxResult))
                co_return operationError(*error);
            const auto& notificationMailboxIds =
                std::get<std::vector<std::string>>(notificationMailboxResult);
            changedEmailIds.reserve(snapshot.emails.size());

            for (const auto& email : snapshot.emails)
            {
                changedEmailIds.push_back(email.id);
                const auto previousResult = emails.find(accountId, email.id);
                if (const auto* error =
                        std::get_if<javelin::jmap::cache::DatabaseError>(&previousResult))
                    co_return operationError(*error);
                const auto& previous =
                    std::get<std::optional<javelin::jmap::domain::Email>>(previousResult);
                accumulateMailCommitEffects(summary.effects, previous, email);
                appendUnique(summary.changedMailboxIds, email.mailboxIds);
                if (previous.has_value())
                    appendUnique(summary.changedMailboxIds, previous->mailboxIds);

                const auto trackedMailboxResult =
                    mailboxWindows.mailboxIdsContainingEmail(accountId, email.id);
                if (const auto* error =
                        std::get_if<javelin::jmap::cache::DatabaseError>(&trackedMailboxResult))
                    co_return operationError(*error);
                const auto& trackedMailboxIds =
                    std::get<std::vector<std::string>>(trackedMailboxResult);

                const bool queryChanged = !previous.has_value() ||
                                          !sameSet(previous->mailboxIds, email.mailboxIds) ||
                                          previous->threadId != email.threadId ||
                                          previous->receivedAt != email.receivedAt;
                if (queryChanged)
                {
                    appendUnique(summary.queryAffectedMailboxIds, email.mailboxIds);
                    appendUnique(summary.queryAffectedMailboxIds, trackedMailboxIds);
                    if (previous.has_value())
                        appendUnique(summary.queryAffectedMailboxIds, previous->mailboxIds);
                }

                if (!notificationMailboxIds.empty())
                {
                    const auto mutationResult = emailMutations.listForEmail(accountId, email.id);
                    if (const auto* error =
                            std::get_if<javelin::jmap::cache::DatabaseError>(&mutationResult))
                        co_return operationError(*error);
                    auto effectiveCurrent = projectEmailMutations(
                        email, std::get<std::vector<EmailMutationRecord>>(mutationResult));
                    const auto eligibility = evaluateMailNotificationTransition({
                        .previous = previous.has_value() ? &*previous : nullptr,
                        .current = &effectiveCurrent,
                        .notificationMailboxIds = notificationMailboxIds,
                        .serverCreated = false,
                        .suppressedByLocalOperation = false,
                    });
                    if (eligibility.eligible())
                    {
                        const auto mailboxResult = chooseNotificationMailbox(
                            mailboxes, accountId, eligibility.qualifyingMailboxIds);
                        if (const auto* error =
                                std::get_if<javelin::jmap::cache::DatabaseError>(&mailboxResult))
                            co_return operationError(*error);
                        notificationEvents.push_back({
                            .mailboxId = std::get<std::string>(mailboxResult),
                            .emailId = effectiveCurrent.id,
                            .threadId = effectiveCurrent.threadId,
                            .subject = effectiveCurrent.subject,
                            .receivedAt = effectiveCurrent.receivedAt,
                        });
                    }
                }

                const auto searchResult = searchWindows.containsEmail(accountId, email.id);
                if (const auto* error =
                        std::get_if<javelin::jmap::cache::DatabaseError>(&searchResult))
                    co_return operationError(*error);
                searchWindowsAffected = searchWindowsAffected || std::get<bool>(searchResult);

                if (previous.has_value() && previous->threadId != email.threadId)
                {
                    appendUnique(staleThreadIds, previous->threadId);
                    appendUnique(staleThreadIds, email.threadId);
                }
                else if (!previous.has_value())
                {
                    const auto trackedThreadResult =
                        threads.findThreadIdByEmailId(accountId, email.id);
                    if (const auto* error =
                            std::get_if<javelin::jmap::cache::DatabaseError>(&trackedThreadResult))
                        co_return operationError(*error);
                    const auto& trackedThreadId =
                        std::get<std::optional<std::string>>(trackedThreadResult);
                    if (trackedThreadId.has_value() && *trackedThreadId != email.threadId)
                    {
                        appendUnique(staleThreadIds, *trackedThreadId);
                        appendUnique(staleThreadIds, email.threadId);
                    }
                }
            }

            for (const auto& emailId : snapshot.notFound)
            {
                const auto trackedMailboxResult =
                    mailboxWindows.mailboxIdsContainingEmail(accountId, emailId);
                if (const auto* error =
                        std::get_if<javelin::jmap::cache::DatabaseError>(&trackedMailboxResult))
                    co_return operationError(*error);
                appendUnique(summary.queryAffectedMailboxIds,
                             std::get<std::vector<std::string>>(trackedMailboxResult));

                const auto searchResult = searchWindows.containsEmail(accountId, emailId);
                if (const auto* error =
                        std::get_if<javelin::jmap::cache::DatabaseError>(&searchResult))
                    co_return operationError(*error);
                searchWindowsAffected = searchWindowsAffected || std::get<bool>(searchResult);

                const auto threadResult = threads.findThreadIdByEmailId(accountId, emailId);
                if (const auto* error =
                        std::get_if<javelin::jmap::cache::DatabaseError>(&threadResult))
                    co_return operationError(*error);
                const auto& threadId = std::get<std::optional<std::string>>(threadResult);
                if (threadId.has_value())
                    appendUnique(staleThreadIds, *threadId);

                const auto previousResult = emails.find(accountId, emailId);
                if (const auto* error =
                        std::get_if<javelin::jmap::cache::DatabaseError>(&previousResult))
                    co_return operationError(*error);
                const auto& previous =
                    std::get<std::optional<javelin::jmap::domain::Email>>(previousResult);
                accumulateMailRemovalEffects(summary.effects, previous);
                if (previous.has_value())
                {
                    appendUnique(summary.changedMailboxIds, previous->mailboxIds);
                    appendUnique(summary.queryAffectedMailboxIds, previous->mailboxIds);
                }
            }

            summary.emailChanged = !snapshot.emails.empty() || !snapshot.notFound.empty();
            std::ranges::sort(summary.changedMailboxIds);
            std::ranges::sort(summary.queryAffectedMailboxIds);

            auto transactionResult = MutationProjectionTransaction::begin(
                databaseConnection, QStringLiteral("Rebaseline account Email state"));
            if (const auto* error =
                    std::get_if<javelin::jmap::cache::DatabaseError>(&transactionResult))
                co_return operationError(*error);
            auto transaction =
                std::get<MutationProjectionTransaction>(std::move(transactionResult));

            const auto fenceCurrent = consistency.isCurrent(fence);
            if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&fenceCurrent))
                co_return operationError(*error);
            if (!std::get<bool>(fenceCurrent))
            {
                MailDeltaRefreshSummary superseded;
                superseded.superseded = true;
                co_return superseded;
            }
            const auto revisionAdvanced =
                cacheRevisions.advanceIfCurrent(transaction.cacheTransaction(), revisionFence);
            if (const auto* error =
                    std::get_if<javelin::jmap::cache::DatabaseError>(&revisionAdvanced))
                co_return operationError(*error);
            if (!std::get<bool>(revisionAdvanced))
            {
                MailDeltaRefreshSummary superseded;
                superseded.superseded = true;
                co_return superseded;
            }

            javelin::jmap::cache::SyncStateRepository states{databaseConnection};
            const auto expected = expectedState.has_value()
                                      ? std::optional<std::string_view>{*expectedState}
                                      : std::nullopt;
            const auto installed =
                states.replaceIfCurrent(transaction.cacheTransaction(), syncKey(accountId, "Email"),
                                        expected, snapshot.state);
            if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&installed))
                co_return operationError(*error);
            if (!std::get<bool>(installed))
            {
                MailDeltaRefreshSummary superseded;
                superseded.superseded = true;
                co_return superseded;
            }
            if (notificationBaselineMailboxIds.has_value())
            {
                if (const auto error = notifications.replaceActiveMailboxes(
                        transaction.cacheTransaction(), accountId, *notificationBaselineMailboxIds))
                    co_return operationError(*error);
                summary.notificationBaselineEstablished = true;
            }

            for (const auto& mailboxId : summary.queryAffectedMailboxIds)
            {
                if (const auto error = mailboxWindows.invalidateMailbox(
                        transaction.cacheTransaction(), accountId, mailboxId,
                        javelin::jmap::cache::QueryWindowCoverage::Stale))
                    co_return operationError(*error);
            }
            if (const auto error =
                    emails.upsertMany(transaction.cacheTransaction(), accountId, snapshot.emails))
                co_return operationError(*error);
            if (const auto error =
                    emails.removeMany(transaction.cacheTransaction(), accountId, snapshot.notFound))
                co_return operationError(*error);
            for (const auto& event : notificationEvents)
            {
                const auto created = notifications.createEventIfUnconsumed(
                    transaction.cacheTransaction(), accountId, event);
                if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&created))
                    co_return operationError(*error);
                summary.notificationEventsCreated =
                    summary.notificationEventsCreated || std::get<bool>(created);
            }
            if (const auto error =
                    threads.markStale(transaction.cacheTransaction(), accountId, staleThreadIds))
                co_return operationError(*error);
            if (searchWindowsAffected)
            {
                if (const auto error =
                        searchWindows.invalidateAccount(transaction.cacheTransaction(), accountId))
                    co_return operationError(*error);
            }
            if (const auto error = rebaseActiveEmailProjections(
                    transaction, databaseConnection, accountId, std::move(changedEmailIds),
                    snapshot.state, &summary.effects))
                co_return *error;
            if (const auto error = transaction.commit())
                co_return operationError(*error);

            summary.backgroundRecoveryAccountWide = true;
            co_return summary;
        }

    } // namespace

    MailDeltaRefreshExecutor::MailDeltaRefreshExecutor(
        javelin::jmap::cache::DatabaseConnection& databaseConnection,
        javelin::jmap::api::MethodCaller& methodCaller,
        javelin::jmap::api::ApiRequestContext apiRequestContext)
        : m_databaseConnection(databaseConnection), m_methodCaller(methodCaller),
          m_apiRequestContext(std::move(apiRequestContext))
    {
    }

    QCoro::Task<MailDeltaRefreshResult> MailDeltaRefreshExecutor::refresh(
        std::string accountId, const MailDeltaRefreshRequest request, std::string remoteAccountId,
        std::optional<std::vector<std::string>> notificationBaselineMailboxIds) const
    {
        if (remoteAccountId.empty())
            remoteAccountId = accountId;

        MailDeltaRefreshSummary summary;
        javelin::jmap::cache::SyncStateRepository states{m_databaseConnection};
        std::optional<std::string> mailboxState;
        std::optional<std::string> emailState;
        if (request.mailbox)
        {
            const auto result = states.find(syncKey(accountId, "Mailbox"));
            if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&result))
                co_return operationError(*error);
            const auto& record =
                std::get<std::optional<javelin::jmap::cache::SyncStateRecord>>(result);
            if (!record.has_value())
                summary.mailboxNeedsFullRefresh = true;
            else
                mailboxState = record->stateToken;
        }
        if (request.email)
        {
            const auto result = states.find(syncKey(accountId, "Email"));
            if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&result))
                co_return operationError(*error);
            const auto& record =
                std::get<std::optional<javelin::jmap::cache::SyncStateRecord>>(result);
            if (record.has_value())
            {
                emailState = record->stateToken;
            }
            else
            {
                const auto rebaseline = co_await rebaselineAccountEmails(
                    m_databaseConnection, m_methodCaller, m_apiRequestContext, accountId,
                    remoteAccountId, std::nullopt, notificationBaselineMailboxIds);
                if (const auto* error = std::get_if<OperationError>(&rebaseline))
                    co_return *error;
                mergeSummary(summary, std::get<MailDeltaRefreshSummary>(rebaseline));
                if (summary.superseded)
                    co_return summary;

                // Rebaseline is itself a durable Email transition. Return it before any mailbox
                // delta network await so the coordinator can publish the commit immediately.
                summary.continuation = MailDeltaRefreshRequest{
                    .mailbox = mailboxState.has_value(),
                    .email = false,
                };
                co_return summary;
            }
        }
        if (!mailboxState.has_value() && !emailState.has_value())
            co_return summary;

        ConsistencyDomainRepository consistency{m_databaseConnection};
        MailCacheRevisionRepository cacheRevisions{m_databaseConnection};
        const auto revisionResult = cacheRevisions.capture(accountId);
        if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&revisionResult))
            co_return operationError(*error);
        const auto revisionFence = std::get<MailCacheRevisionFence>(revisionResult);
        std::optional<RefreshFence> mailboxFence;
        if (mailboxState.has_value())
        {
            const auto fence =
                consistency.captureRefresh({.accountId = accountId, .dataType = "Mailbox"});
            if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&fence))
                co_return operationError(*error);
            mailboxFence = std::get<RefreshFence>(fence);
        }
        std::optional<RefreshFence> emailFence;
        if (emailState.has_value())
        {
            const auto fence =
                consistency.captureRefresh({.accountId = accountId, .dataType = "Email"});
            if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&fence))
                co_return operationError(*error);
            emailFence = std::get<RefreshFence>(fence);
        }

        javelin::jmap::cache::NotificationRepository notifications{m_databaseConnection};
        const auto activeNotificationMailboxes = notificationMailboxIdsForTransition(
            notifications, accountId, notificationBaselineMailboxIds);
        if (const auto* error =
                std::get_if<javelin::jmap::cache::DatabaseError>(&activeNotificationMailboxes))
            co_return operationError(*error);
        const bool fetchBodies =
            emailState.has_value() &&
            !std::get<std::vector<std::string>>(activeNotificationMailboxes).empty();

        javelin::jmap::api::RequestBuilder builder;
        builder.useCore().useMail();
        DeltaHandles handles;
        const auto maxChanges =
            m_apiRequestContext.requestLimits.has_value()
                ? std::optional{m_apiRequestContext.requestLimits->maxObjectsInGet}
                : std::nullopt;
        if (mailboxState.has_value())
        {
            if (const auto error = addMailboxDeltaCalls(builder, remoteAccountId, *mailboxState,
                                                        maxChanges, handles))
                co_return *error;
        }
        if (emailState.has_value())
        {
            if (const auto error =
                    addEmailDeltaCalls(builder, remoteAccountId, *emailState, maxChanges, handles))
                co_return *error;
        }

        const auto envelopeResult = co_await m_methodCaller.call(m_apiRequestContext, builder);
        if (const auto* error = std::get_if<javelin::jmap::api::TransportError>(&envelopeResult))
            co_return operationError(*error);
        if (const auto* error = std::get_if<javelin::jmap::api::AuthError>(&envelopeResult))
            co_return operationError(*error);
        if (const auto* error = std::get_if<javelin::jmap::api::ProtocolError>(&envelopeResult))
            co_return operationError(*error);

        auto parsedResult =
            parseDelta(std::get<javelin::jmap::api::ResponseEnvelope>(envelopeResult), handles);
        if (const auto* error = std::get_if<OperationError>(&parsedResult))
            co_return *error;
        auto parsed = std::get<ParsedDelta>(std::move(parsedResult));
        summary.mailboxNeedsFullRefresh =
            summary.mailboxNeedsFullRefresh || parsed.mailboxNeedsFullRefresh;
        summary.emailNeedsFullRefresh =
            summary.emailNeedsFullRefresh || parsed.emailNeedsFullRefresh;
        if ((parsed.mailboxChanges.has_value() &&
             (parsed.mailboxChanges->accountId != remoteAccountId ||
              parsed.mailboxChanges->oldState != *mailboxState)) ||
            (parsed.emailChanges.has_value() &&
             (parsed.emailChanges->accountId != remoteAccountId ||
              parsed.emailChanges->oldState != *emailState)))
        {
            co_return OperationError{
                .code = OperationErrorCode::ServerFailure,
                .message = QStringLiteral("The mail delta response did not match the requested "
                                          "account and state."),
            };
        }
        if (parsed.mailboxChanges.has_value() && mailboxFence.has_value())
        {
            const auto canCommit = consistency.isCurrent(*mailboxFence);
            if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&canCommit))
                co_return operationError(*error);
            if (!std::get<bool>(canCommit))
            {
                summary.superseded = true;
                co_return summary;
            }
        }
        if (parsed.emailChanges.has_value() && emailFence.has_value())
        {
            const auto canCommit = consistency.isCurrent(*emailFence);
            if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&canCommit))
                co_return operationError(*error);
            if (!std::get<bool>(canCommit))
            {
                summary.superseded = true;
                co_return summary;
            }
        }

        javelin::jmap::cache::EmailRepository emails{m_databaseConnection};
        javelin::jmap::cache::MailboxRepository mailboxes{m_databaseConnection};
        javelin::jmap::cache::MailboxWindowRepository mailboxWindows{m_databaseConnection};
        javelin::jmap::cache::SearchWindowRepository searchWindows{m_databaseConnection};
        javelin::jmap::sync::EmailMutationJournal emailMutations{m_databaseConnection};
        std::unordered_map<std::string, std::vector<std::string>> trackedMailboxIds;
        bool searchWindowsAffected =
            parsed.emailChanges.has_value() && !parsed.emailChanges->created.empty();
        // Updated Emails that were outside every notifying mailbox and may now notify.
        std::vector<std::string> updatedBodyIds;
        if (parsed.emailChanges.has_value() && !parsed.emailChanges->updated.empty())
        {
            std::vector<std::string> relevantUpdatedIds;
            for (const auto& emailId : parsed.emailChanges->updated)
            {
                const auto cachedResult = emails.find(accountId, emailId);
                if (const auto* error =
                        std::get_if<javelin::jmap::cache::DatabaseError>(&cachedResult))
                    co_return operationError(*error);
                const bool cached =
                    std::get<std::optional<javelin::jmap::domain::Email>>(cachedResult).has_value();

                const auto mailboxResult =
                    mailboxWindows.mailboxIdsContainingEmail(accountId, emailId);
                if (const auto* error =
                        std::get_if<javelin::jmap::cache::DatabaseError>(&mailboxResult))
                    co_return operationError(*error);
                auto mailboxIds = std::get<std::vector<std::string>>(mailboxResult);
                const bool trackedByMailbox = !mailboxIds.empty();
                if (trackedByMailbox)
                    trackedMailboxIds.emplace(emailId, std::move(mailboxIds));

                const auto searchResult = searchWindows.containsEmail(accountId, emailId);
                if (const auto* error =
                        std::get_if<javelin::jmap::cache::DatabaseError>(&searchResult))
                    co_return operationError(*error);
                const bool trackedBySearch = std::get<bool>(searchResult);
                searchWindowsAffected = searchWindowsAffected || trackedBySearch;

                const auto mutationResult = emailMutations.listForEmail(accountId, emailId);
                if (const auto* error =
                        std::get_if<javelin::jmap::cache::DatabaseError>(&mutationResult))
                    co_return operationError(*error);
                const bool mutationActive = std::ranges::any_of(
                    std::get<std::vector<javelin::jmap::sync::EmailMutationRecord>>(mutationResult),
                    [](const auto& mutation) { return projectsOptimistically(mutation.status); });
                if (cached || trackedByMailbox || trackedBySearch || mutationActive)
                    relevantUpdatedIds.push_back(emailId);
                const auto& previous =
                    std::get<std::optional<javelin::jmap::domain::Email>>(cachedResult);
                if (fetchBodies && previous &&
                    notificationMailboxIntersection(
                        *previous, std::get<std::vector<std::string>>(activeNotificationMailboxes))
                        .empty())
                    updatedBodyIds.push_back(emailId);
            }

            if (!relevantUpdatedIds.empty())
            {
                struct UpdatedFetch
                {
                    std::vector<std::string> ids;
                    CallHandle<EmailGetResponse> handle;
                };
                std::vector<UpdatedFetch> updatedFetches;
                javelin::jmap::api::RequestBuilder updatedBuilder;
                updatedBuilder.useCore().useMail();
                const auto updatedRequest = javelin::jmap::api::emailGet(
                    {
                        .accountId = remoteAccountId,
                        .ids = relevantUpdatedIds,
                        .idsReference = std::nullopt,
                        .properties = std::nullopt,
                    },
                    std::nullopt);
                if (!updatedRequest)
                    co_return OperationError{
                        .message = QStringLiteral("Failed to encode relevant delta Email/get."),
                    };
                updatedFetches.push_back(
                    {relevantUpdatedIds,
                     updatedBuilder.call(*updatedRequest, "relevant-updated-emails")});
                const auto updatedEnvelope =
                    co_await m_methodCaller.call(m_apiRequestContext, updatedBuilder);
                if (const auto* error =
                        std::get_if<javelin::jmap::api::TransportError>(&updatedEnvelope))
                    co_return operationError(*error);
                if (const auto* error =
                        std::get_if<javelin::jmap::api::AuthError>(&updatedEnvelope))
                    co_return operationError(*error);
                if (const auto* error =
                        std::get_if<javelin::jmap::api::ProtocolError>(&updatedEnvelope))
                    co_return operationError(*error);
                const javelin::jmap::api::ResponseReader updatedReader{
                    std::get<javelin::jmap::api::ResponseEnvelope>(updatedEnvelope)};
                for (const auto& fetch : updatedFetches)
                {
                    const auto updatedResult = updatedReader.require(fetch.handle);
                    if (const auto* error =
                            std::get_if<javelin::jmap::api::ResponseReaderError>(&updatedResult))
                        co_return operationError(*error);
                    auto updated = std::get<EmailGetResponse>(updatedResult);
                    const auto assessment =
                        assessMaterialization(fetch.ids, updated.list, updated.notFound,
                                              parsed.emailChanges->newState, updated.state);
                    if (!assessment.complete || updated.accountId != remoteAccountId)
                    {
                        summary.emailNeedsFullRefresh = true;
                        parsed.emailChanges.reset();
                        parsed.emails.clear();
                        parsed.bodyContents.clear();
                        parsed.lateDestroyedEmails.clear();
                        parsed.emailNeedsContinuation = false;
                        trackedMailboxIds.clear();
                        searchWindowsAffected = false;
                        break;
                    }
                    else
                    {
                        parsed.emailNeedsContinuation =
                            parsed.emailNeedsContinuation || assessment.needsContinuation;
                        appendUnique(parsed.lateDestroyedEmails, assessment.lateDestroyed);
                        parsed.bodyContents.insert(
                            parsed.bodyContents.end(),
                            std::make_move_iterator(updated.bodyContents.begin()),
                            std::make_move_iterator(updated.bodyContents.end()));
                        parsed.emails.insert(parsed.emails.end(),
                                             std::make_move_iterator(updated.list.begin()),
                                             std::make_move_iterator(updated.list.end()));
                    }
                }
            }
        }

        // Notification bodies can be large, so they are fetched in small pages and only for new or
        // newly filed Emails in a notifying mailbox; the change page itself stays full size.
        if (fetchBodies && parsed.emailChanges.has_value())
        {
            const auto& notifyingMailboxIds =
                std::get<std::vector<std::string>>(activeNotificationMailboxes);
            std::vector<std::string> bodyIds;
            for (const auto& email : parsed.emails)
            {
                const bool candidate =
                    std::ranges::contains(parsed.emailChanges->created, email.id) ||
                    std::ranges::contains(updatedBodyIds, email.id);
                if (candidate &&
                    !notificationMailboxIntersection(email, notifyingMailboxIds).empty())
                    appendUnique(bodyIds, email.id);
            }
            constexpr auto pageSize = static_cast<std::size_t>(notificationBodyPageSize);
            for (std::size_t begin = 0; begin < bodyIds.size(); begin += pageSize)
            {
                const auto end = std::min(bodyIds.size(), begin + pageSize);
                const auto bodyRequest = javelin::jmap::api::emailGet(
                    {
                        .accountId = remoteAccountId,
                        .ids =
                            std::vector<std::string>{
                                bodyIds.begin() + static_cast<std::ptrdiff_t>(begin),
                                bodyIds.begin() + static_cast<std::ptrdiff_t>(end)},
                        .idsReference = std::nullopt,
                        .properties = std::nullopt,
                    },
                    incomingBodyOptions(true));
                if (!bodyRequest)
                    co_return OperationError{
                        .message = QStringLiteral("Failed to encode notification body Email/get."),
                    };
                javelin::jmap::api::RequestBuilder bodyBuilder;
                bodyBuilder.useCore().useMail();
                const auto bodyHandle = bodyBuilder.call(*bodyRequest, "notification-bodies");
                const auto bodyEnvelope =
                    co_await m_methodCaller.call(m_apiRequestContext, bodyBuilder);
                if (const auto* error =
                        std::get_if<javelin::jmap::api::TransportError>(&bodyEnvelope))
                    co_return operationError(*error);
                if (const auto* error = std::get_if<javelin::jmap::api::AuthError>(&bodyEnvelope))
                    co_return operationError(*error);
                if (const auto* error =
                        std::get_if<javelin::jmap::api::ProtocolError>(&bodyEnvelope))
                    co_return operationError(*error);
                const javelin::jmap::api::ResponseReader bodyReader{
                    std::get<javelin::jmap::api::ResponseEnvelope>(bodyEnvelope)};
                auto bodyResult = bodyReader.require(bodyHandle);
                if (const auto* error =
                        std::get_if<javelin::jmap::api::ResponseReaderError>(&bodyResult))
                    co_return operationError(*error);
                auto bodies = std::get<EmailGetResponse>(std::move(bodyResult));
                if (bodies.accountId != remoteAccountId)
                    co_return OperationError{
                        .code = OperationErrorCode::ServerFailure,
                        .message = QStringLiteral(
                            "The notification body response did not match the requested account."),
                    };
                // Email content is immutable, so bodies fetched after the change page still belong
                // to the Emails it materialized; a destroyed Email simply has no body.
                parsed.bodyContents.insert(parsed.bodyContents.end(),
                                           std::make_move_iterator(bodies.bodyContents.begin()),
                                           std::make_move_iterator(bodies.bodyContents.end()));
            }
        }

        std::vector<std::string> notificationMailboxIds;
        if (parsed.emailChanges.has_value())
        {
            const auto activeMailboxResult = notificationMailboxIdsForTransition(
                notifications, accountId, notificationBaselineMailboxIds);
            if (const auto* error =
                    std::get_if<javelin::jmap::cache::DatabaseError>(&activeMailboxResult))
                co_return operationError(*error);
            notificationMailboxIds = std::get<std::vector<std::string>>(activeMailboxResult);
        }

        std::unordered_set<std::string> createdIds;
        std::vector<std::string> staleThreadIds;
        std::vector<javelin::jmap::cache::MailNotificationEventInput> notificationEvents;
        if (parsed.emailChanges.has_value())
            createdIds.insert(parsed.emailChanges->created.begin(),
                              parsed.emailChanges->created.end());
        for (const auto& email : parsed.emails)
        {
            const auto previousResult = emails.find(accountId, email.id);
            if (const auto* error =
                    std::get_if<javelin::jmap::cache::DatabaseError>(&previousResult))
                co_return operationError(*error);
            const auto& previous =
                std::get<std::optional<javelin::jmap::domain::Email>>(previousResult);
            accumulateMailCommitEffects(summary.effects, previous, email);
            appendUnique(summary.changedMailboxIds, email.mailboxIds);
            if (previous.has_value())
                appendUnique(summary.changedMailboxIds, previous->mailboxIds);
            if (createdIds.contains(email.id))
                appendUnique(staleThreadIds, email.threadId);
            else if (previous.has_value() && previous->threadId != email.threadId)
            {
                appendUnique(staleThreadIds, previous->threadId);
                appendUnique(staleThreadIds, email.threadId);
            }

            const bool queryChanged = createdIds.contains(email.id) || !previous.has_value() ||
                                      !sameSet(previous->mailboxIds, email.mailboxIds) ||
                                      previous->threadId != email.threadId ||
                                      previous->receivedAt != email.receivedAt;
            if (queryChanged)
            {
                appendUnique(summary.queryAffectedMailboxIds, email.mailboxIds);
                if (previous.has_value())
                    appendUnique(summary.queryAffectedMailboxIds, previous->mailboxIds);
                if (const auto tracked = trackedMailboxIds.find(email.id);
                    tracked != trackedMailboxIds.end())
                    appendUnique(summary.queryAffectedMailboxIds, tracked->second);
            }

            if (!notificationMailboxIds.empty())
            {
                const auto mutationResult = emailMutations.listForEmail(accountId, email.id);
                if (const auto* error =
                        std::get_if<javelin::jmap::cache::DatabaseError>(&mutationResult))
                    co_return operationError(*error);
                auto effectiveCurrent = projectEmailMutations(
                    email, std::get<std::vector<javelin::jmap::sync::EmailMutationRecord>>(
                               mutationResult));
                bool imported = false;
                if (createdIds.contains(email.id))
                {
                    const auto importedResult =
                        notifications.wasCreatedByMailImport(accountId, email.id);
                    if (const auto* error =
                            std::get_if<javelin::jmap::cache::DatabaseError>(&importedResult))
                        co_return operationError(*error);
                    imported = std::get<bool>(importedResult);
                }
                const auto eligibility = evaluateMailNotificationTransition({
                    .previous = previous.has_value() ? &*previous : nullptr,
                    .current = &effectiveCurrent,
                    .notificationMailboxIds = notificationMailboxIds,
                    .serverCreated = createdIds.contains(email.id),
                    .suppressedByLocalOperation = imported,
                });
                if (eligibility.eligible())
                {
                    const auto mailboxResult = chooseNotificationMailbox(
                        mailboxes, accountId, eligibility.qualifyingMailboxIds);
                    if (const auto* error =
                            std::get_if<javelin::jmap::cache::DatabaseError>(&mailboxResult))
                        co_return operationError(*error);
                    notificationEvents.push_back({
                        .mailboxId = std::get<std::string>(mailboxResult),
                        .emailId = effectiveCurrent.id,
                        .threadId = effectiveCurrent.threadId,
                        .subject = effectiveCurrent.subject,
                        .receivedAt = effectiveCurrent.receivedAt,
                        .body = notificationBody(parsed.bodyContents, effectiveCurrent.id),
                    });
                }
            }
        }
        if (parsed.emailChanges.has_value())
        {
            summary.insertedEmailIds = parsed.emailChanges->created;
            std::erase_if(summary.insertedEmailIds,
                          [&parsed](const auto& id)
                          {
                              return std::ranges::find(parsed.lateDestroyedEmails, id) !=
                                     parsed.lateDestroyedEmails.end();
                          });
            auto destroyedIds = parsed.emailChanges->destroyed;
            appendUnique(destroyedIds, parsed.lateDestroyedEmails);
            javelin::jmap::cache::ThreadRepository threads{m_databaseConnection};
            for (const auto& destroyedId : destroyedIds)
            {
                const auto mailboxResult =
                    mailboxWindows.mailboxIdsContainingEmail(accountId, destroyedId);
                if (const auto* error =
                        std::get_if<javelin::jmap::cache::DatabaseError>(&mailboxResult))
                    co_return operationError(*error);
                appendUnique(summary.queryAffectedMailboxIds,
                             std::get<std::vector<std::string>>(mailboxResult));
                const auto searchResult = searchWindows.containsEmail(accountId, destroyedId);
                if (const auto* error =
                        std::get_if<javelin::jmap::cache::DatabaseError>(&searchResult))
                    co_return operationError(*error);
                searchWindowsAffected = searchWindowsAffected || std::get<bool>(searchResult);
                const auto threadResult = threads.findThreadIdByEmailId(accountId, destroyedId);
                if (const auto* error =
                        std::get_if<javelin::jmap::cache::DatabaseError>(&threadResult))
                    co_return operationError(*error);
                const auto& threadId = std::get<std::optional<std::string>>(threadResult);
                if (threadId.has_value())
                    appendUnique(staleThreadIds, *threadId);

                const auto previousResult = emails.find(accountId, destroyedId);
                if (const auto* error =
                        std::get_if<javelin::jmap::cache::DatabaseError>(&previousResult))
                    co_return operationError(*error);
                const auto& previous =
                    std::get<std::optional<javelin::jmap::domain::Email>>(previousResult);
                accumulateMailRemovalEffects(summary.effects, previous);
                if (!previous.has_value())
                    continue;
                appendUnique(summary.changedMailboxIds, previous->mailboxIds);
                appendUnique(summary.queryAffectedMailboxIds, previous->mailboxIds);
            }
        }

        auto transactionResult = MutationProjectionTransaction::begin(
            m_databaseConnection, QStringLiteral("Apply account mail delta"));
        if (const auto* error =
                std::get_if<javelin::jmap::cache::DatabaseError>(&transactionResult))
            co_return operationError(*error);
        auto transaction = std::get<MutationProjectionTransaction>(std::move(transactionResult));
        if (parsed.mailboxChanges.has_value() && mailboxFence.has_value())
        {
            const auto fenceCurrent = consistency.isCurrent(*mailboxFence);
            if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&fenceCurrent))
                co_return operationError(*error);
            if (!std::get<bool>(fenceCurrent))
            {
                summary.superseded = true;
                co_return summary;
            }
        }
        if (parsed.emailChanges.has_value() && emailFence.has_value())
        {
            const auto fenceCurrent = consistency.isCurrent(*emailFence);
            if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&fenceCurrent))
                co_return operationError(*error);
            if (!std::get<bool>(fenceCurrent))
            {
                summary.superseded = true;
                co_return summary;
            }
        }
        const auto revisionAdvanced =
            cacheRevisions.advanceIfCurrent(transaction.cacheTransaction(), revisionFence);
        if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&revisionAdvanced))
            co_return operationError(*error);
        if (!std::get<bool>(revisionAdvanced))
        {
            summary.superseded = true;
            co_return summary;
        }
        if (parsed.mailboxChanges.has_value())
        {
            const auto advanced = states.advanceIfCurrent(
                transaction.cacheTransaction(), syncKey(accountId, "Mailbox"),
                parsed.mailboxChanges->oldState, parsed.mailboxChanges->newState);
            if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&advanced))
                co_return operationError(*error);
            if (!std::get<bool>(advanced))
            {
                summary.superseded = true;
                co_return summary;
            }
        }
        if (parsed.emailChanges.has_value())
        {
            const auto advanced = states.advanceIfCurrent(
                transaction.cacheTransaction(), syncKey(accountId, "Email"),
                parsed.emailChanges->oldState, parsed.emailChanges->newState);
            if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&advanced))
                co_return operationError(*error);
            if (!std::get<bool>(advanced))
            {
                summary.superseded = true;
                co_return summary;
            }
            const bool finalEmailTransition =
                !parsed.emailChanges->hasMoreChanges && !parsed.emailNeedsContinuation;
            if (finalEmailTransition && notificationBaselineMailboxIds.has_value())
            {
                if (const auto error = notifications.replaceActiveMailboxes(
                        transaction.cacheTransaction(), accountId, *notificationBaselineMailboxIds))
                    co_return operationError(*error);
                summary.notificationBaselineEstablished = true;
            }
        }

        if (parsed.mailboxChanges.has_value())
        {
            if (const auto error = mailboxes.upsertMany(transaction.cacheTransaction(), accountId,
                                                        parsed.mailboxes))
                co_return operationError(*error);
            if (const auto error = mailboxes.removeMany(transaction.cacheTransaction(), accountId,
                                                        parsed.mailboxChanges->destroyed))
                co_return operationError(*error);
            if (const auto error = mailboxes.removeMany(transaction.cacheTransaction(), accountId,
                                                        parsed.lateDestroyedMailboxes))
                co_return operationError(*error);
            MailboxMutationJournal mailboxMutations{m_databaseConnection, mailboxes};
            if (const auto error =
                    mailboxMutations.rebase(transaction.cacheTransaction(), accountId))
                co_return operationError(*error);
            summary.mailboxChanged = !parsed.mailboxChanges->created.empty() ||
                                     !parsed.mailboxChanges->updated.empty() ||
                                     !parsed.mailboxChanges->destroyed.empty() ||
                                     !parsed.lateDestroyedMailboxes.empty();
        }
        if (parsed.emailChanges.has_value())
        {
            for (const auto& mailboxId : summary.queryAffectedMailboxIds)
            {
                if (const auto error = mailboxWindows.invalidateMailbox(
                        transaction.cacheTransaction(), accountId, mailboxId,
                        javelin::jmap::cache::QueryWindowCoverage::Stale))
                    co_return operationError(*error);
            }
            if (const auto error =
                    emails.upsertMany(transaction.cacheTransaction(), accountId, parsed.emails))
                co_return operationError(*error);
            if (const auto error = emails.removeMany(transaction.cacheTransaction(), accountId,
                                                     parsed.emailChanges->destroyed))
                co_return operationError(*error);
            if (const auto error = emails.removeMany(transaction.cacheTransaction(), accountId,
                                                     parsed.lateDestroyedEmails))
                co_return operationError(*error);
            javelin::jmap::cache::ThreadRepository threads{m_databaseConnection};
            if (const auto error =
                    threads.markStale(transaction.cacheTransaction(), accountId, staleThreadIds))
                co_return operationError(*error);
            if (!parsed.emailChanges->created.empty() || !parsed.emailChanges->updated.empty() ||
                !parsed.emailChanges->destroyed.empty() || !parsed.lateDestroyedEmails.empty())
            {
                if (searchWindowsAffected)
                {
                    if (const auto error = searchWindows.invalidateAccount(
                            transaction.cacheTransaction(), accountId))
                        co_return operationError(*error);
                }
                summary.emailChanged = true;
            }
            std::vector<std::string> changedIds;
            changedIds.reserve(parsed.emails.size());
            for (const auto& email : parsed.emails)
                changedIds.push_back(email.id);
            if (const auto error = rebaseActiveEmailProjections(
                    transaction, m_databaseConnection, accountId, std::move(changedIds),
                    parsed.emailChanges->newState, &summary.effects))
                co_return *error;
            for (const auto& event : notificationEvents)
            {
                const auto created = notifications.createEventIfUnconsumed(
                    transaction.cacheTransaction(), accountId, event);
                if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&created))
                    co_return operationError(*error);
                summary.notificationEventsCreated =
                    summary.notificationEventsCreated || std::get<bool>(created);
            }
        }
        if (const auto error = transaction.commit())
            co_return operationError(*error);

        std::ranges::sort(summary.changedMailboxIds);
        std::ranges::sort(summary.queryAffectedMailboxIds);
        const bool continueEmail =
            parsed.emailChanges.has_value() &&
            (parsed.emailChanges->hasMoreChanges || parsed.emailNeedsContinuation);
        summary.continuation = MailDeltaRefreshRequest{
            .mailbox = parsed.mailboxChanges.has_value() &&
                       (parsed.mailboxChanges->hasMoreChanges || parsed.mailboxNeedsContinuation),
            .email = continueEmail,
        };
        if (summary.emailNeedsFullRefresh && request.email)
            summary.emailRebaselineExpectedState = emailState;
        co_return summary;
    }

    QCoro::Task<MailDeltaRefreshResult> MailDeltaRefreshExecutor::rebaselineEmail(
        std::string accountId, std::optional<std::string> expectedState,
        std::string remoteAccountId,
        std::optional<std::vector<std::string>> notificationBaselineMailboxIds) const
    {
        if (remoteAccountId.empty())
            remoteAccountId = accountId;
        co_return co_await rebaselineAccountEmails(m_databaseConnection, m_methodCaller,
                                                   m_apiRequestContext, accountId, remoteAccountId,
                                                   expectedState, notificationBaselineMailboxIds);
    }

} // namespace javelin::jmap::sync
