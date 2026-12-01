#include "jmap/sync/MailboxRefreshExecutor.h"

#include "jmap/sync/MailCacheRevision.h"

#include "jmap/api/MailMethods.h"
#include "jmap/api/ResponseReader.h"
#include "jmap/cache/EmailRepository.h"
#include "jmap/cache/MailboxWindowRepository.h"
#include "jmap/cache/SyncStateRepository.h"
#include "jmap/sync/ConsistencyDomain.h"
#include "jmap/sync/EmailMutationJournal.h"
#include "jmap/sync/MailboxQueryDescriptor.h"

#include <QDebug>
#include <QLoggingCategory>
#include <QSqlError>
#include <QSqlQuery>
#include <QString>
#include <QStringList>
#include <algorithm>
#include <array>
#include <unordered_map>
#include <unordered_set>

namespace javelin::jmap::sync
{
    Q_LOGGING_CATEGORY(logMailboxSync, "jmap.sync.mailbox")

    namespace
    {

        [[nodiscard]] MailboxQueryDescriptor
        collapsedMailboxQueryDescriptor(const std::string_view mailboxId)
        {
            return MailboxQueryDescriptor{
                .mailboxId = std::string{mailboxId},
                .sortProperty = "receivedAt",
                .isAscending = false,
                .collapseThreads = true,
            };
        }

        [[nodiscard]] javelin::jmap::cache::SyncStateKey
        mailboxQuerySyncKey(const std::string_view accountId, const std::string_view mailboxId)
        {
            return javelin::jmap::cache::SyncStateKey{
                .accountId = std::string{accountId},
                .objectType = "EmailQuery",
                .queryKey = mailboxQueryKey(collapsedMailboxQueryDescriptor(mailboxId)),
            };
        }

        [[nodiscard]] bool
        isRecoverableIncrementalError(const javelin::jmap::api::ResponseReaderError& error)
        {
            if (error.code != javelin::jmap::api::ResponseReaderErrorCode::MethodError ||
                !error.methodError.has_value())
            {
                return false;
            }

            return error.methodError->type == "cannotCalculateChanges" ||
                   error.methodError->type == "tooManyChanges";
        }

        [[nodiscard]] MailboxRefreshSummary supersededMailboxRefresh()
        {
            MailboxRefreshSummary summary;
            summary.superseded = true;
            return summary;
        }

        [[nodiscard]] MailboxBatchRefreshSummary supersededBatchRefresh()
        {
            MailboxBatchRefreshSummary summary;
            summary.superseded = true;
            return summary;
        }

        [[nodiscard]] std::vector<std::string> deduplicatedIds(std::vector<std::string> ids)
        {
            std::vector<std::string> deduplicated;
            deduplicated.reserve(ids.size());
            std::unordered_set<std::string> seen;
            seen.reserve(ids.size());

            for (auto& id : ids)
            {
                if (seen.insert(id).second)
                {
                    deduplicated.push_back(std::move(id));
                }
            }

            return deduplicated;
        }

        [[nodiscard]] QString joinIds(const std::vector<std::string>& ids)
        {
            QStringList parts;
            for (const auto& id : ids)
            {
                parts.push_back(QString::fromStdString(id));
            }
            return parts.join(QStringLiteral(","));
        }

        [[nodiscard]] std::variant<std::vector<std::string>, OperationError>
        changedMailboxIds(javelin::jmap::cache::DatabaseConnection& databaseConnection,
                          const std::string_view accountId,
                          const std::vector<javelin::jmap::domain::Email>& emails)
        {
            std::vector<std::string> mailboxIds;
            QSqlQuery previous{databaseConnection.database()};
            previous.prepare(QStringLiteral(
                "SELECT mailbox_id FROM email_mailboxes WHERE account_id=:account_id "
                "AND email_id=:email_id"));
            for (const auto& email : emails)
            {
                std::unordered_set<std::string> previousMailboxIds;
                previous.bindValue(QStringLiteral(":account_id"),
                                   QString::fromStdString(std::string{accountId}));
                previous.bindValue(QStringLiteral(":email_id"), QString::fromStdString(email.id));
                if (!previous.exec())
                {
                    return javelin::jmap::operationError(javelin::jmap::cache::DatabaseError{
                        .code = javelin::jmap::cache::DatabaseErrorCode::QueryFailed,
                        .message = QStringLiteral("Read affected email mailboxes: ") +
                                   previous.lastError().text(),
                    });
                }
                while (previous.next())
                    previousMailboxIds.insert(previous.value(0).toString().toStdString());
                previous.finish();

                const std::unordered_set<std::string> nextMailboxIds(email.mailboxIds.begin(),
                                                                     email.mailboxIds.end());
                for (const auto& mailboxId : previousMailboxIds)
                {
                    if (!nextMailboxIds.contains(mailboxId))
                        mailboxIds.push_back(mailboxId);
                }
                for (const auto& mailboxId : nextMailboxIds)
                {
                    if (!previousMailboxIds.contains(mailboxId))
                        mailboxIds.push_back(mailboxId);
                }
            }
            return deduplicatedIds(std::move(mailboxIds));
        }

        [[nodiscard]] std::optional<OperationError> reapplyPendingEmailPatches(
            javelin::jmap::sync::MutationProjectionTransaction& transaction,
            javelin::jmap::cache::DatabaseConnection& databaseConnection,
            const std::string_view accountId, std::vector<std::string> emailIds,
            const std::string_view serverState, MailCommitEffects* reconciliationEffects)
        {
            const auto ids = deduplicatedIds(std::move(emailIds));
            if (ids.empty())
            {
                return std::nullopt;
            }

            javelin::jmap::cache::EmailRepository emailRepository{databaseConnection};
            javelin::jmap::sync::EmailMutationJournal emailMutationJournal{databaseConnection};
            const auto activeResult = emailMutationJournal.listActive(accountId);
            if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&activeResult))
                return javelin::jmap::operationError(*error);

            const std::unordered_set<std::string> refreshedIds{ids.begin(), ids.end()};
            std::unordered_map<std::string, std::vector<javelin::jmap::sync::EmailMutationRecord>>
                activeByEmail;
            for (auto action :
                 std::get<std::vector<javelin::jmap::sync::EmailMutationRecord>>(activeResult))
            {
                if (!refreshedIds.contains(action.patch.emailId) ||
                    !javelin::jmap::sync::projectsOptimistically(action.status))
                    continue;
                activeByEmail[action.patch.emailId].push_back(std::move(action));
            }
            if (activeByEmail.empty())
                return std::nullopt;

            std::vector<javelin::jmap::domain::Email> reconciledEmails;
            reconciledEmails.reserve(activeByEmail.size());
            std::vector<std::string> acceptedMutationIds;
            std::vector<javelin::jmap::sync::EmailPatchMutation> acceptedPatches;

            const auto patchSatisfied = [](const javelin::jmap::domain::Email& email,
                                           const javelin::jmap::sync::EmailPatchMutation& patch)
            {
                const auto contains =
                    [](const std::vector<std::string>& values, const std::string& value)
                { return std::ranges::find(values, value) != values.end(); };
                return std::ranges::all_of(patch.addMailboxIds, [&email, &contains](const auto& id)
                                           { return contains(email.mailboxIds, id); }) &&
                       std::ranges::none_of(patch.removeMailboxIds,
                                            [&email, &contains](const auto& id)
                                            { return contains(email.mailboxIds, id); }) &&
                       std::ranges::all_of(patch.addKeywords,
                                           [&email, &contains](const auto& keyword)
                                           { return contains(email.keywords, keyword); }) &&
                       std::ranges::none_of(patch.removeKeywords,
                                            [&email, &contains](const auto& keyword)
                                            { return contains(email.keywords, keyword); });
            };

            for (const auto& emailId : ids)
            {
                const auto pending = activeByEmail.find(emailId);
                if (pending == activeByEmail.end())
                    continue;

                const auto emailResult = emailRepository.find(accountId, emailId);
                if (const auto* error =
                        std::get_if<javelin::jmap::cache::DatabaseError>(&emailResult))
                {
                    return javelin::jmap::operationError(*error);
                }

                const auto& email =
                    std::get<std::optional<javelin::jmap::domain::Email>>(emailResult);
                if (!email.has_value())
                {
                    continue;
                }

                auto pendingActions = std::move(pending->second);
                std::erase_if(pendingActions,
                              [&email, &acceptedMutationIds, &acceptedPatches,
                               &patchSatisfied](const auto& action)
                              {
                                  if (action.status !=
                                          javelin::jmap::sync::MutationStatus::Unknown ||
                                      action.patch.destroy || !patchSatisfied(*email, action.patch))
                                      return false;
                                  acceptedMutationIds.push_back(action.mutationId);
                                  acceptedPatches.push_back(action.patch);
                                  return true;
                              });

                reconciledEmails.push_back(
                    javelin::jmap::sync::projectEmailMutations(*email, pendingActions));
            }

            if (!acceptedMutationIds.empty())
            {
                if (reconciliationEffects != nullptr)
                {
                    for (const auto& patch : acceptedPatches)
                    {
                        if (patch.addMailboxIds.empty() && patch.removeMailboxIds.empty())
                            continue;
                        reconciliationEffects->mailboxMembershipChanged = true;
                        for (const auto& mailboxId : patch.addMailboxIds)
                            appendAffectedMailboxId(*reconciliationEffects, mailboxId);
                        for (const auto& mailboxId : patch.removeMailboxIds)
                            appendAffectedMailboxId(*reconciliationEffects, mailboxId);
                    }
                }
                const std::array domains{javelin::jmap::sync::ConsistencyDomain{
                    .accountId = std::string{accountId},
                    .dataType = "Email",
                }};
                if (const auto error = transaction.advance(domains))
                    return javelin::jmap::operationError(*error);
                for (const auto& mutationId : acceptedMutationIds)
                {
                    if (const auto error = transaction.transition(
                            mutationId, javelin::jmap::sync::MutationStatus::Accepted, serverState))
                        return javelin::jmap::operationError(*error);
                    if (const auto error = transaction.remove(mutationId))
                        return javelin::jmap::operationError(*error);
                }
            }
            if (!reconciledEmails.empty())
            {
                if (const auto error = emailRepository.upsertMany(transaction.cacheTransaction(),
                                                                  accountId, reconciledEmails))
                    return javelin::jmap::operationError(*error);
            }

            return std::nullopt;
        }

        constexpr std::size_t canonicalWindowLimit = 100;
        constexpr std::size_t defaultCallsPerRequest = 16;
        constexpr std::size_t defaultObjectsPerGet = 100;

        [[nodiscard]] javelin::jmap::api::EmailQueryFilter
        mailboxFilter(const std::string& mailboxId)
        {
            return javelin::jmap::api::EmailQueryFilter{
                .inMailbox = mailboxId,
                .text = std::nullopt,
            };
        }

        [[nodiscard]] std::vector<javelin::jmap::api::EmailQuerySort> canonicalSort()
        {
            return {
                javelin::jmap::api::EmailQuerySort{
                    .property = "receivedAt",
                    .isAscending = false,
                },
            };
        }

        struct CollapsedMailboxFetch
        {
            std::string queryState;
            std::string emailState;
            std::vector<std::string> representativeIds;
            std::vector<javelin::jmap::domain::Email> emails;
            std::size_t returnedLimit = canonicalWindowLimit;
            std::optional<std::size_t> total;
        };

        enum class MailboxReconciliation
        {
            QueryChanges,
            FullQuery,
        };

        struct MailboxWork
        {
            std::string mailboxId;
            std::string queryKey;
            javelin::jmap::cache::SyncStateKey syncKey;
            std::optional<std::string> expectedQueryState;
            std::optional<std::vector<std::string>> previousRepresentativeIds;
            MailboxReconciliation reconciliation = MailboxReconciliation::FullQuery;
            javelin::jmap::cache::MailboxQueryPrefix prefix;
            std::optional<javelin::jmap::api::EmailQueryChangesResponse> changes;
            javelin::jmap::cache::RebasedMailboxPrefix rebased;
            std::optional<CollapsedMailboxFetch> fetch;
            std::optional<OperationError> failure;
        };

        enum class RefreshCallKind
        {
            QueryChanges,
            FullQuery,
            EmailGet,
        };

        struct RefreshCall
        {
            RefreshCallKind kind = RefreshCallKind::FullQuery;
            std::size_t mailboxIndex = 0;
            std::vector<std::string> emailIds;
        };

        [[nodiscard]] std::size_t methodCallCount(const RefreshCall& call)
        {
            return call.kind == RefreshCallKind::FullQuery ? 2 : 1;
        }

        struct FetchedEmails
        {
            std::string state;
            std::vector<javelin::jmap::domain::Email> emails;
        };

        [[nodiscard]] std::variant<CollapsedMailboxFetch, OperationError>
        parseCollapsedMailboxFetch(
            const javelin::jmap::api::ResponseReader& reader,
            const javelin::jmap::api::CallHandle<javelin::jmap::api::EmailQueryResponse>&
                queryHandle,
            const javelin::jmap::api::CallHandle<javelin::jmap::api::EmailGetResponse>&
                representativeHandle,
            const std::string& remoteAccountId, const std::string& mailboxId,
            const std::size_t representativeLimit)
        {
            const auto queryResult = reader.require(queryHandle);
            if (const auto* error =
                    std::get_if<javelin::jmap::api::ResponseReaderError>(&queryResult))
                return operationError(*error);
            const auto& parsedQuery = std::get<javelin::jmap::api::EmailQueryResponse>(queryResult);
            if (const auto accountError = validateResponseAccountId(
                    remoteAccountId, parsedQuery.accountId, u"Email/query"))
                return *accountError;
            qCDebug(logMailboxSync).noquote()
                << "query result" << QString::fromStdString(remoteAccountId)
                << QString::fromStdString(mailboxId) << "state"
                << QString::fromStdString(parsedQuery.queryState) << "ids"
                << joinIds(parsedQuery.ids) << "total"
                << (parsedQuery.total.has_value() ? QString::number(*parsedQuery.total)
                                                  : QStringLiteral("unknown"));

            const auto representativeResult = reader.require(representativeHandle);
            if (const auto* error =
                    std::get_if<javelin::jmap::api::ResponseReaderError>(&representativeResult))
                return operationError(*error);
            const auto& parsedRepresentatives =
                std::get<javelin::jmap::api::EmailGetResponse>(representativeResult);
            if (const auto accountError = validateResponseAccountId(
                    remoteAccountId, parsedRepresentatives.accountId, u"Email/get"))
                return *accountError;

            std::unordered_map<std::string, const javelin::jmap::domain::Email*>
                representativesById;
            representativesById.reserve(parsedRepresentatives.list.size());
            for (const auto& email : parsedRepresentatives.list)
                representativesById.emplace(email.id, &email);
            std::vector<javelin::jmap::domain::Email> representatives;
            representatives.reserve(parsedQuery.ids.size());
            for (const auto& representativeId : parsedQuery.ids)
            {
                const auto representativeIt = representativesById.find(representativeId);
                if (representativeIt != representativesById.end())
                    representatives.push_back(*representativeIt->second);
            }
            if (representatives.size() != parsedQuery.ids.size())
            {
                return OperationError{
                    .message = QStringLiteral(
                                   "Email/get omitted %1 representatives from the mailbox window.")
                                   .arg(static_cast<qulonglong>(parsedQuery.ids.size() -
                                                                representatives.size())),
                };
            }

            return CollapsedMailboxFetch{
                .queryState = parsedQuery.queryState,
                .emailState = parsedRepresentatives.state,
                .representativeIds = parsedQuery.ids,
                .emails = std::move(representatives),
                .returnedLimit =
                    static_cast<std::size_t>(parsedQuery.limit.value_or(representativeLimit)),
                .total = parsedQuery.total,
            };
        }

        // Sends the calls in as few requests as maxCallsInRequest allows. Mailbox outcomes land in
        // their work item, so one mailbox's method error never discards another mailbox's result.
        // Transport, authentication, and Email/get failures fail the whole batch.
        [[nodiscard]] QCoro::Task<std::variant<std::vector<FetchedEmails>, OperationError>>
        executeRefreshCalls(javelin::jmap::api::MethodCaller& methodCaller,
                            const javelin::jmap::api::ApiRequestContext& apiRequestContext,
                            const std::string& remoteAccountId, std::vector<MailboxWork>& works,
                            const std::vector<RefreshCall>& calls,
                            const std::size_t callsPerRequest,
                            const std::size_t representativeLimit)
        {
            struct Handles
            {
                std::optional<
                    javelin::jmap::api::CallHandle<javelin::jmap::api::EmailQueryChangesResponse>>
                    changes;
                std::optional<
                    javelin::jmap::api::CallHandle<javelin::jmap::api::EmailQueryResponse>>
                    query;
                std::optional<javelin::jmap::api::CallHandle<javelin::jmap::api::EmailGetResponse>>
                    get;
            };

            // Appends one refresh call's methods; the same call always encodes to the same bytes.
            const auto appendCall =
                [&](javelin::jmap::api::RequestBuilder& builder,
                    const std::size_t index) -> std::variant<Handles, OperationError>
            {
                const auto& call = calls[index];
                Handles handle;
                switch (call.kind)
                {
                case RefreshCallKind::QueryChanges:
                {
                    const auto& work = works[call.mailboxIndex];
                    const auto request = javelin::jmap::api::emailQueryChanges({
                        .accountId = remoteAccountId,
                        .sinceQueryState = work.expectedQueryState.value_or(std::string{}),
                        .maxChanges = std::nullopt,
                        .upToId = work.prefix.emailIds.empty()
                                      ? std::optional<std::string>{}
                                      : std::optional<std::string>{work.prefix.emailIds.back()},
                        .filter = mailboxFilter(work.mailboxId),
                        .sort = canonicalSort(),
                        .collapseThreads = true,
                        .calculateTotal = true,
                    });
                    if (!request.has_value())
                        return OperationError{
                            .message =
                                QStringLiteral("Failed to encode the Email/queryChanges request."),
                        };
                    handle.changes =
                        builder.call(*request, "mailbox-query-changes:" + work.mailboxId);
                    break;
                }
                case RefreshCallKind::FullQuery:
                {
                    const auto& work = works[call.mailboxIndex];
                    const auto queryRequest = javelin::jmap::api::emailQuery({
                        .accountId = remoteAccountId,
                        .filter = mailboxFilter(work.mailboxId),
                        .sort = canonicalSort(),
                        .position = 0,
                        .anchor = std::nullopt,
                        .anchorOffset = 0,
                        .limit = static_cast<std::uint64_t>(representativeLimit),
                        .collapseThreads = true,
                        .calculateTotal = true,
                    });
                    if (!queryRequest.has_value())
                        return OperationError{
                            .message =
                                QStringLiteral("Failed to encode the mailbox Email/query request."),
                        };
                    handle.query = builder.call(*queryRequest, "mailbox-query:" + work.mailboxId);
                    const auto representativeRequest = javelin::jmap::api::emailGet(
                        javelin::jmap::api::getRequestFrom(remoteAccountId, *handle.query, "/ids"));
                    if (!representativeRequest.has_value())
                        return OperationError{
                            .message = QStringLiteral(
                                "Failed to encode the representative Email/get request."),
                        };
                    handle.get =
                        builder.call(*representativeRequest, "thread-ids-get:" + work.mailboxId);
                    break;
                }
                case RefreshCallKind::EmailGet:
                {
                    const auto request = javelin::jmap::api::emailGet({
                        .accountId = remoteAccountId,
                        .ids = call.emailIds,
                        .idsReference = std::nullopt,
                        .properties = std::nullopt,
                    });
                    if (!request.has_value())
                        return OperationError{
                            .message =
                                QStringLiteral("Failed to encode the Email/get delta request."),
                        };
                    handle.get =
                        builder.call(*request, "updated-emails-get:" + std::to_string(index));
                    break;
                }
                }
                return handle;
            };
            const auto emptyRequest = []
            {
                javelin::jmap::api::RequestBuilder builder;
                builder.useCore().useMail();
                return builder;
            };
            const auto encodedSize =
                [](const javelin::jmap::api::RequestBuilder& builder) -> std::optional<std::size_t>
            {
                const auto encoded = javelin::jmap::api::serializeRequestEnvelope(builder.build());
                if (!encoded.has_value())
                    return std::nullopt;
                return encoded->size();
            };
            // RFC 8620 §2: a request larger than maxSizeRequest is rejected, so calls are packed by
            // encoded size as well as by count. Each call adds its own encoding plus a separator.
            const auto maxSizeRequest = apiRequestContext.requestLimits.has_value()
                                            ? std::optional{static_cast<std::size_t>(
                                                  apiRequestContext.requestLimits->maxSizeRequest)}
                                            : std::nullopt;
            const auto emptySize = encodedSize(emptyRequest());
            if (!emptySize.has_value())
                co_return OperationError{
                    .message = QStringLiteral("Failed to encode the mailbox refresh request."),
                };

            std::vector<FetchedEmails> fetched;
            std::size_t begin = 0;
            while (begin < calls.size())
            {
                javelin::jmap::api::RequestBuilder builder;
                builder.useCore().useMail();
                std::vector<Handles> handles;
                std::size_t usedCalls = 0;
                auto requestSize = *emptySize;
                auto end = begin;
                while (end < calls.size() &&
                       (end == begin || usedCalls + methodCallCount(calls[end]) <= callsPerRequest))
                {
                    const auto& call = calls[end];
                    if (maxSizeRequest.has_value())
                    {
                        auto probe = emptyRequest();
                        const auto probeHandle = appendCall(probe, end);
                        if (const auto* error = std::get_if<OperationError>(&probeHandle))
                            co_return *error;
                        const auto probeSize = encodedSize(probe);
                        if (!probeSize.has_value())
                            co_return OperationError{
                                .message =
                                    QStringLiteral("Failed to encode the mailbox refresh request."),
                            };
                        const auto callSize = *probeSize - *emptySize + (end == begin ? 0 : 1);
                        if (end != begin && requestSize + callSize > *maxSizeRequest)
                            break;
                        requestSize += callSize;
                    }
                    auto appended = appendCall(builder, end);
                    if (auto* error = std::get_if<OperationError>(&appended))
                        co_return std::move(*error);
                    auto handle = std::get<Handles>(std::move(appended));
                    usedCalls += methodCallCount(call);
                    handles.push_back(std::move(handle));
                    ++end;
                }

                const auto envelopeResult = co_await methodCaller.call(apiRequestContext, builder);
                if (const auto* error =
                        std::get_if<javelin::jmap::api::TransportError>(&envelopeResult))
                    co_return operationError(*error);
                if (const auto* error = std::get_if<javelin::jmap::api::AuthError>(&envelopeResult))
                    co_return operationError(*error);
                if (const auto* error =
                        std::get_if<javelin::jmap::api::ProtocolError>(&envelopeResult))
                    co_return operationError(*error);
                const javelin::jmap::api::ResponseReader reader{
                    std::get<javelin::jmap::api::ResponseEnvelope>(envelopeResult)};

                for (auto index = begin; index < end; ++index)
                {
                    const auto& call = calls[index];
                    const auto& handle = handles[index - begin];
                    switch (call.kind)
                    {
                    case RefreshCallKind::QueryChanges:
                    {
                        auto& work = works[call.mailboxIndex];
                        auto result = reader.require(*handle.changes);
                        if (const auto* error =
                                std::get_if<javelin::jmap::api::ResponseReaderError>(&result))
                        {
                            // The server cannot rebase from this state; a full query replaces it.
                            if (isRecoverableIncrementalError(*error))
                                work.reconciliation = MailboxReconciliation::FullQuery;
                            else
                                work.failure = operationError(*error);
                            break;
                        }
                        auto& changes =
                            std::get<javelin::jmap::api::EmailQueryChangesResponse>(result);
                        if (auto accountError = validateResponseAccountId(
                                remoteAccountId, changes.accountId, u"Email/queryChanges"))
                            work.failure = std::move(*accountError);
                        else
                            work.changes = std::move(changes);
                        break;
                    }
                    case RefreshCallKind::FullQuery:
                    {
                        auto& work = works[call.mailboxIndex];
                        auto result = parseCollapsedMailboxFetch(reader, *handle.query, *handle.get,
                                                                 remoteAccountId, work.mailboxId,
                                                                 representativeLimit);
                        if (auto* error = std::get_if<OperationError>(&result))
                            work.failure = std::move(*error);
                        else
                            work.fetch = std::get<CollapsedMailboxFetch>(std::move(result));
                        break;
                    }
                    case RefreshCallKind::EmailGet:
                    {
                        auto result = reader.require(*handle.get);
                        if (const auto* error =
                                std::get_if<javelin::jmap::api::ResponseReaderError>(&result))
                            co_return operationError(*error);
                        auto& response = std::get<javelin::jmap::api::EmailGetResponse>(result);
                        if (auto accountError = validateResponseAccountId(
                                remoteAccountId, response.accountId, u"Email/get"))
                            co_return std::move(*accountError);
                        fetched.push_back({
                            .state = std::move(response.state),
                            .emails = std::move(response.list),
                        });
                        break;
                    }
                    }
                }
                begin = end;
            }
            co_return fetched;
        }

        [[nodiscard]] std::vector<std::string>
        insertedRepresentativeIds(const std::optional<std::vector<std::string>>& previousIds,
                                  const std::vector<std::string>& currentIds)
        {
            if (!previousIds.has_value())
                return {};
            const std::unordered_set<std::string> previous(previousIds->begin(),
                                                           previousIds->end());
            std::vector<std::string> inserted;
            for (const auto& id : currentIds)
            {
                if (!previous.contains(id))
                    inserted.push_back(id);
            }
            return inserted;
        }

    } // namespace

    std::optional<OperationError> rebaseActiveEmailProjections(
        javelin::jmap::cache::DatabaseConnection& databaseConnection,
        const std::string_view accountId, std::vector<std::string> emailIds,
        const std::string_view serverState, MailCommitEffects* reconciliationEffects)
    {
        auto transactionResult = MutationProjectionTransaction::begin(
            databaseConnection, QStringLiteral("Rebase Email mutations"));
        if (const auto* error =
                std::get_if<javelin::jmap::cache::DatabaseError>(&transactionResult))
            return operationError(*error);
        auto transaction = std::get<MutationProjectionTransaction>(std::move(transactionResult));
        if (const auto error =
                reapplyPendingEmailPatches(transaction, databaseConnection, accountId,
                                           std::move(emailIds), serverState, reconciliationEffects))
            return error;
        if (const auto error = transaction.commit())
            return operationError(*error);
        return std::nullopt;
    }

    std::optional<OperationError> rebaseActiveEmailProjections(
        MutationProjectionTransaction& transaction,
        javelin::jmap::cache::DatabaseConnection& databaseConnection,
        const std::string_view accountId, std::vector<std::string> emailIds,
        const std::string_view serverState, MailCommitEffects* reconciliationEffects)
    {
        return reapplyPendingEmailPatches(transaction, databaseConnection, accountId,
                                          std::move(emailIds), serverState, reconciliationEffects);
    }

    MailboxRefreshExecutor::MailboxRefreshExecutor(
        javelin::jmap::cache::DatabaseConnection& databaseConnection,
        javelin::jmap::api::MethodCaller& methodCaller,
        javelin::jmap::api::ApiRequestContext apiRequestContext)
        : m_databaseConnection(databaseConnection), m_methodCaller(methodCaller),
          m_apiRequestContext(std::move(apiRequestContext))
    {
    }

    QCoro::Task<MailboxRefreshResult> MailboxRefreshExecutor::refreshCollapsedMailbox(
        std::string accountId, std::string mailboxId,
        std::function<void(const QString&)> reportProgress, const bool forceFullRefresh,
        std::string remoteAccountId) const
    {
        auto batchResult = co_await refreshCollapsedMailboxes(
            std::move(accountId),
            {MailboxRefreshTarget{.mailboxId = mailboxId, .forceFullRefresh = forceFullRefresh}},
            std::move(reportProgress), std::move(remoteAccountId));
        if (auto* error = std::get_if<OperationError>(&batchResult))
            co_return std::move(*error);
        auto& batch = std::get<MailboxBatchRefreshSummary>(batchResult);
        if (batch.superseded)
            co_return supersededMailboxRefresh();
        if (!batch.failures.empty())
            co_return std::move(batch.failures.front().error);
        if (batch.mailboxes.size() != 1)
        {
            co_return OperationError{
                .code = OperationErrorCode::LocalStorageFailure,
                .message = QStringLiteral("Mailbox refresh did not report its mailbox outcome."),
            };
        }
        auto& outcome = batch.mailboxes.front();
        co_return MailboxRefreshSummary{
            .representativeCount = outcome.representativeCount,
            .canonicalWindow = outcome.canonicalWindow,
            .usedIncrementalRefresh = outcome.usedIncrementalRefresh,
            .canonicalWindowMaterialized = !outcome.usedIncrementalRefresh,
            .superseded = false,
            .insertedEmailIds = std::move(outcome.insertedEmailIds),
            .removedEmailIds = std::move(outcome.removedEmailIds),
            .effects = std::move(batch.effects),
        };
    }

    QCoro::Task<MailboxBatchRefreshResult> MailboxRefreshExecutor::refreshCollapsedMailboxes(
        std::string accountId, std::vector<MailboxRefreshTarget> targets,
        std::function<void(const QString&)> reportProgress, std::string remoteAccountId) const
    {
        if (remoteAccountId.empty())
            remoteAccountId = accountId;
        const auto emitProgress = [&reportProgress](const QString& message)
        {
            if (reportProgress)
                reportProgress(message);
        };

        std::vector<MailboxRefreshTarget> uniqueTargets;
        for (auto& target : targets)
        {
            const auto existing = std::ranges::find(uniqueTargets, target.mailboxId,
                                                    &MailboxRefreshTarget::mailboxId);
            if (existing == uniqueTargets.end())
                uniqueTargets.push_back(std::move(target));
            else
                existing->forceFullRefresh = existing->forceFullRefresh || target.forceFullRefresh;
        }
        if (uniqueTargets.empty())
            co_return MailboxBatchRefreshSummary{};

        const auto callsPerRequest =
            m_apiRequestContext.requestLimits.has_value()
                ? static_cast<std::size_t>(m_apiRequestContext.requestLimits->maxCallsInRequest)
                : defaultCallsPerRequest;
        const auto objectsPerGet =
            m_apiRequestContext.requestLimits.has_value()
                ? static_cast<std::size_t>(m_apiRequestContext.requestLimits->maxObjectsInGet)
                : defaultObjectsPerGet;
        if (callsPerRequest == 0 || objectsPerGet == 0)
        {
            co_return OperationError{
                .code = OperationErrorCode::ProtocolViolation,
                .message = QStringLiteral("The server advertises invalid JMAP request limits."),
            };
        }
        const auto representativeLimit = std::min(canonicalWindowLimit, objectsPerGet);

        javelin::jmap::cache::SyncStateRepository syncStateRepository{m_databaseConnection};
        javelin::jmap::cache::EmailRepository emailRepository{m_databaseConnection};
        javelin::jmap::cache::MailboxWindowRepository windows{m_databaseConnection};
        javelin::jmap::sync::ConsistencyDomainRepository consistencyRepository{
            m_databaseConnection};
        javelin::jmap::sync::MailCacheRevisionRepository cacheRevisions{m_databaseConnection};
        const auto refreshFenceResult = consistencyRepository.captureRefresh({
            .accountId = accountId,
            .dataType = "Email",
        });
        if (const auto* error =
                std::get_if<javelin::jmap::cache::DatabaseError>(&refreshFenceResult))
            co_return javelin::jmap::operationError(*error);
        const auto refreshFence = std::get<javelin::jmap::sync::RefreshFence>(refreshFenceResult);

        // A server query window keeps the server-ordered ids of its query state whatever its
        // coverage, so one marked stale by an Email delta is still an exact Email/queryChanges
        // base.
        std::vector<MailboxWork> works;
        works.reserve(uniqueTargets.size());
        for (auto& target : uniqueTargets)
        {
            MailboxWork work{
                .mailboxId = std::move(target.mailboxId),
                .queryKey = {},
                .syncKey = {},
                .expectedQueryState = std::nullopt,
                .previousRepresentativeIds = std::nullopt,
                .reconciliation = MailboxReconciliation::FullQuery,
                .prefix = {},
                .changes = std::nullopt,
                .rebased = {},
                .fetch = std::nullopt,
                .failure = std::nullopt,
            };
            work.queryKey = mailboxQueryKey(collapsedMailboxQueryDescriptor(work.mailboxId));
            work.syncKey = mailboxQuerySyncKey(accountId, work.mailboxId);
            const auto recordResult = syncStateRepository.find(work.syncKey);
            if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&recordResult))
                co_return javelin::jmap::operationError(*error);
            const auto& record =
                std::get<std::optional<javelin::jmap::cache::SyncStateRecord>>(recordResult);
            work.expectedQueryState =
                record.transform([](const auto& value) { return value.stateToken; });

            const auto windowResult =
                windows.find(accountId, work.queryKey, 0, canonicalWindowLimit);
            if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&windowResult))
                co_return javelin::jmap::operationError(*error);
            const auto& window =
                std::get<std::optional<javelin::jmap::cache::MailboxWindowRecord>>(windowResult);
            if (window.has_value())
                work.previousRepresentativeIds = window->emailIds;

            if (!target.forceFullRefresh && record.has_value() && window.has_value() &&
                window->queryState == record->stateToken)
            {
                auto prefixResult = windows.contiguousPrefix(accountId, work.mailboxId,
                                                             work.queryKey, record->stateToken);
                if (const auto* error =
                        std::get_if<javelin::jmap::cache::DatabaseError>(&prefixResult))
                    co_return javelin::jmap::operationError(*error);
                auto& prefix = std::get<javelin::jmap::cache::MailboxQueryPrefix>(prefixResult);
                if (!prefix.windows.empty() && prefix.windows.front().offset == 0 &&
                    prefix.windows.front().limit == canonicalWindowLimit)
                {
                    work.reconciliation = MailboxReconciliation::QueryChanges;
                    work.prefix = std::move(prefix);
                }
            }
            works.push_back(std::move(work));
        }

        const auto revisionResult = cacheRevisions.capture(accountId);
        if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&revisionResult))
            co_return javelin::jmap::operationError(*error);
        const auto revisionFence =
            std::get<javelin::jmap::sync::MailCacheRevisionFence>(revisionResult);

        emitProgress(QStringLiteral("Reconciling %1 mailbox windows with the server...")
                         .arg(static_cast<qulonglong>(works.size())));
        std::vector<RefreshCall> calls;
        calls.reserve(works.size());
        for (std::size_t index = 0; index < works.size(); ++index)
        {
            calls.push_back({
                .kind = works[index].reconciliation == MailboxReconciliation::QueryChanges
                            ? RefreshCallKind::QueryChanges
                            : RefreshCallKind::FullQuery,
                .mailboxIndex = index,
                .emailIds = {},
            });
        }
        auto firstRound =
            co_await executeRefreshCalls(m_methodCaller, m_apiRequestContext, remoteAccountId,
                                         works, calls, callsPerRequest, representativeLimit);
        if (auto* error = std::get_if<OperationError>(&firstRound))
            co_return std::move(*error);
        // Groups are merged in round order so a later server copy of an Email replaces an earlier
        // one. Each work item's full query result is tagged with the round that fetched it.
        std::vector<std::size_t> fetchRounds(works.size(), 0);
        const auto tagFetchRound = [&works, &fetchRounds](const std::size_t round)
        {
            for (std::size_t index = 0; index < works.size(); ++index)
            {
                if (fetchRounds[index] == 0 && works[index].fetch.has_value())
                    fetchRounds[index] = round;
            }
        };
        tagFetchRound(1);
        static_cast<void>(std::get<std::vector<FetchedEmails>>(std::move(firstRound)));
        std::unordered_set<std::string> firstRoundEmailIds;
        for (const auto& work : works)
        {
            if (work.fetch.has_value() && !work.failure.has_value())
                for (const auto& email : work.fetch->emails)
                    firstRoundEmailIds.insert(email.id);
        }

        std::vector<std::string> insertedIds;
        for (auto& work : works)
        {
            if (work.reconciliation != MailboxReconciliation::QueryChanges ||
                work.failure.has_value())
                continue;
            if (!work.changes.has_value())
            {
                work.reconciliation = MailboxReconciliation::FullQuery;
                continue;
            }
            const auto& changes = *work.changes;
            if (changes.hasMoreChanges || !changes.total.has_value())
            {
                work.reconciliation = MailboxReconciliation::FullQuery;
                continue;
            }
            std::vector<javelin::jmap::cache::MailboxWindowAddition> additions;
            additions.reserve(changes.added.size());
            for (const auto& added : changes.added)
                additions.push_back({
                    .emailId = added.id,
                    .index = static_cast<std::size_t>(added.index),
                });
            work.rebased = javelin::jmap::cache::rebaseMailboxQueryPrefix(
                work.prefix, std::move(additions), changes.removed,
                static_cast<std::size_t>(*changes.total));
            // Removals can leave the canonical window short of its range; only a full query
            // proves the positions that slid into it.
            if (work.rebased.windows.empty() || !work.rebased.windows.front().authoritative)
            {
                work.reconciliation = MailboxReconciliation::FullQuery;
                continue;
            }
            insertedIds.insert(insertedIds.end(), work.rebased.insertedEmailIds.begin(),
                               work.rebased.insertedEmailIds.end());
        }
        insertedIds = deduplicatedIds(std::move(insertedIds));
        const auto cachedInsertedResult = emailRepository.existingIds(accountId, insertedIds);
        if (const auto* error =
                std::get_if<javelin::jmap::cache::DatabaseError>(&cachedInsertedResult))
            co_return javelin::jmap::operationError(*error);
        const auto& cachedInsertedIds = std::get<std::vector<std::string>>(cachedInsertedResult);
        const std::unordered_set<std::string> cachedInserted(cachedInsertedIds.begin(),
                                                             cachedInsertedIds.end());
        std::vector<std::string> missingIds;
        for (auto& id : insertedIds)
        {
            if (!cachedInserted.contains(id) && !firstRoundEmailIds.contains(id))
                missingIds.push_back(std::move(id));
        }

        calls.clear();
        for (std::size_t index = 0; index < works.size(); ++index)
        {
            const auto& work = works[index];
            if (work.reconciliation == MailboxReconciliation::FullQuery &&
                !work.fetch.has_value() && !work.failure.has_value())
                calls.push_back({
                    .kind = RefreshCallKind::FullQuery,
                    .mailboxIndex = index,
                    .emailIds = {},
                });
        }
        for (std::size_t offset = 0; offset < missingIds.size(); offset += objectsPerGet)
        {
            const auto end = std::min(missingIds.size(), offset + objectsPerGet);
            calls.push_back({
                .kind = RefreshCallKind::EmailGet,
                .mailboxIndex = 0,
                .emailIds = {missingIds.begin() + static_cast<std::ptrdiff_t>(offset),
                             missingIds.begin() + static_cast<std::ptrdiff_t>(end)},
            });
        }
        std::vector<FetchedEmails> secondRoundGets;
        if (!calls.empty())
        {
            auto secondRound =
                co_await executeRefreshCalls(m_methodCaller, m_apiRequestContext, remoteAccountId,
                                             works, calls, callsPerRequest, representativeLimit);
            if (auto* error = std::get_if<OperationError>(&secondRound))
                co_return std::move(*error);
            secondRoundGets = std::get<std::vector<FetchedEmails>>(std::move(secondRound));
        }
        tagFetchRound(2);

        // An addition can be destroyed or moved between Email/queryChanges and Email/get, so
        // Email/get reports it notFound. That is an ordinary race: re-query those mailboxes in
        // full rather than failing them.
        std::unordered_set<std::string> fetchedEmailIds = firstRoundEmailIds;
        for (const auto& group : secondRoundGets)
            for (const auto& email : group.emails)
                fetchedEmailIds.insert(email.id);
        for (std::size_t index = 0; index < works.size(); ++index)
        {
            if (fetchRounds[index] == 2 && !works[index].failure.has_value())
                for (const auto& email : works[index].fetch->emails)
                    fetchedEmailIds.insert(email.id);
        }
        calls.clear();
        for (std::size_t index = 0; index < works.size(); ++index)
        {
            auto& work = works[index];
            if (work.reconciliation != MailboxReconciliation::QueryChanges ||
                work.failure.has_value())
                continue;
            const auto omitted = std::ranges::any_of(
                work.rebased.insertedEmailIds, [&cachedInserted, &fetchedEmailIds](const auto& id)
                { return !cachedInserted.contains(id) && !fetchedEmailIds.contains(id); });
            if (!omitted)
                continue;
            work.reconciliation = MailboxReconciliation::FullQuery;
            calls.push_back({
                .kind = RefreshCallKind::FullQuery,
                .mailboxIndex = index,
                .emailIds = {},
            });
        }
        if (!calls.empty())
        {
            qInfo().noquote() << "Email/get omitted additions to"
                              << static_cast<qulonglong>(calls.size())
                              << "mailbox windows; re-querying them in full";
            auto thirdRound =
                co_await executeRefreshCalls(m_methodCaller, m_apiRequestContext, remoteAccountId,
                                             works, calls, callsPerRequest, representativeLimit);
            if (auto* error = std::get_if<OperationError>(&thirdRound))
                co_return std::move(*error);
            tagFetchRound(3);
        }

        const auto refreshCurrent = consistencyRepository.isCurrent(refreshFence);
        if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&refreshCurrent))
            co_return javelin::jmap::operationError(*error);
        if (!std::get<bool>(refreshCurrent))
            co_return supersededBatchRefresh();

        std::vector<FetchedEmails> fetchedEmails;
        const auto appendFetchGroups =
            [&works, &fetchRounds, &fetchedEmails](const std::size_t round)
        {
            for (std::size_t index = 0; index < works.size(); ++index)
            {
                const auto& work = works[index];
                if (fetchRounds[index] == round && !work.failure.has_value())
                    fetchedEmails.push_back({
                        .state = work.fetch->emailState,
                        .emails = work.fetch->emails,
                    });
            }
        };
        appendFetchGroups(1);
        appendFetchGroups(2);
        for (auto& group : secondRoundGets)
            fetchedEmails.push_back(std::move(group));
        appendFetchGroups(3);
        // One server copy per Email: the last group that returned it wins, and pending patches are
        // reconciled once against that copy at the state of the group that returned it.
        // Reconciling again would compare a patch against its own projection and accept it.
        std::vector<javelin::jmap::domain::Email> emails;
        std::vector<std::size_t> emailGroups;
        std::unordered_map<std::string, std::size_t> emailIndexes;
        for (std::size_t groupIndex = 0; groupIndex < fetchedEmails.size(); ++groupIndex)
        {
            for (const auto& email : fetchedEmails[groupIndex].emails)
            {
                const auto [existing, inserted] = emailIndexes.emplace(email.id, emails.size());
                if (inserted)
                {
                    emails.push_back(email);
                    emailGroups.push_back(groupIndex);
                }
                else
                {
                    emails[existing->second] = email;
                    emailGroups[existing->second] = groupIndex;
                }
            }
        }

        // Email/get must return every addition the rebased window references; as with a full
        // query, a mailbox whose window would reference an Email the cache lacks fails instead.
        for (auto& work : works)
        {
            if (work.reconciliation != MailboxReconciliation::QueryChanges ||
                work.failure.has_value())
                continue;
            const auto omitted = std::ranges::count_if(
                work.rebased.insertedEmailIds, [&cachedInserted, &emailIndexes](const auto& id)
                { return !cachedInserted.contains(id) && !emailIndexes.contains(id); });
            if (omitted > 0)
                work.failure = OperationError{
                    .message =
                        QStringLiteral("Email/get omitted %1 Emails added to the mailbox window.")
                            .arg(static_cast<qulonglong>(omitted)),
                };
        }

        MailboxBatchRefreshSummary summary;
        for (const auto& email : emails)
        {
            const auto previousResult = emailRepository.find(accountId, email.id);
            if (const auto* error =
                    std::get_if<javelin::jmap::cache::DatabaseError>(&previousResult))
                co_return javelin::jmap::operationError(*error);
            accumulateMailCommitEffects(
                summary.effects,
                std::get<std::optional<javelin::jmap::domain::Email>>(previousResult), email);
        }
        const auto affectedMailboxIdsResult =
            changedMailboxIds(m_databaseConnection, accountId, emails);
        if (const auto* error = std::get_if<OperationError>(&affectedMailboxIdsResult))
            co_return *error;
        const auto& affectedMailboxIds =
            std::get<std::vector<std::string>>(affectedMailboxIdsResult);

        auto transactionResult = javelin::jmap::sync::MutationProjectionTransaction::begin(
            m_databaseConnection, QStringLiteral("Reconcile mailbox query windows"));
        if (const auto* error =
                std::get_if<javelin::jmap::cache::DatabaseError>(&transactionResult))
            co_return javelin::jmap::operationError(*error);
        auto transaction = std::get<javelin::jmap::sync::MutationProjectionTransaction>(
            std::move(transactionResult));
        auto& cacheTransaction = transaction.cacheTransaction();
        const auto fenceCurrent = consistencyRepository.isCurrent(refreshFence);
        if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&fenceCurrent))
            co_return javelin::jmap::operationError(*error);
        if (!std::get<bool>(fenceCurrent))
            co_return supersededBatchRefresh();
        const auto revisionAdvanced =
            cacheRevisions.advanceIfCurrent(cacheTransaction, revisionFence);
        if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&revisionAdvanced))
            co_return javelin::jmap::operationError(*error);
        if (!std::get<bool>(revisionAdvanced))
            co_return supersededBatchRefresh();

        for (const auto& work : works)
        {
            if (work.failure.has_value())
                continue;
            const auto advanced =
                work.reconciliation == MailboxReconciliation::QueryChanges
                    ? syncStateRepository.advanceIfCurrent(cacheTransaction, work.syncKey,
                                                           *work.expectedQueryState,
                                                           work.changes->newQueryState)
                    : syncStateRepository.replaceIfCurrent(
                          cacheTransaction, work.syncKey,
                          work.expectedQueryState.has_value()
                              ? std::optional<std::string_view>{*work.expectedQueryState}
                              : std::nullopt,
                          work.fetch->queryState);
            if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&advanced))
                co_return javelin::jmap::operationError(*error);
            if (!std::get<bool>(advanced))
                co_return supersededBatchRefresh();
        }

        if (!emails.empty())
        {
            if (const auto error = emailRepository.upsertMany(cacheTransaction, accountId, emails))
                co_return javelin::jmap::operationError(*error);
        }
        // Mailboxes whose membership the fetched objects changed lose their query proof. The
        // reconciled windows written below replace that mark for the mailboxes in this batch.
        for (const auto& mailboxId : affectedMailboxIds)
        {
            if (const auto error =
                    windows.invalidateMailbox(cacheTransaction, accountId, mailboxId))
                co_return javelin::jmap::operationError(*error);
        }
        std::vector<std::vector<std::string>> reconciledIdsByGroup(fetchedEmails.size());
        for (std::size_t index = 0; index < emails.size(); ++index)
            reconciledIdsByGroup[emailGroups[index]].push_back(emails[index].id);
        for (std::size_t groupIndex = 0; groupIndex < fetchedEmails.size(); ++groupIndex)
        {
            if (const auto error =
                    reapplyPendingEmailPatches(transaction, m_databaseConnection, accountId,
                                               std::move(reconciledIdsByGroup[groupIndex]),
                                               fetchedEmails[groupIndex].state, &summary.effects))
                co_return *error;
        }

        for (auto& work : works)
        {
            if (work.failure.has_value())
            {
                summary.failures.push_back({
                    .mailboxId = work.mailboxId,
                    .error = std::move(*work.failure),
                });
                continue;
            }
            MailboxRefreshOutcome outcome{
                .mailboxId = work.mailboxId,
                .canonicalWindow = {},
                .representativeCount = 0,
                .usedIncrementalRefresh =
                    work.reconciliation == MailboxReconciliation::QueryChanges,
                .insertedEmailIds = {},
                .removedEmailIds = {},
            };
            if (outcome.usedIncrementalRefresh)
            {
                const auto written = windows.writeRebasedPrefix(
                    cacheTransaction, accountId, work.mailboxId, work.queryKey,
                    *work.expectedQueryState, work.changes->newQueryState, work.rebased,
                    static_cast<std::size_t>(*work.changes->total));
                if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&written))
                    co_return javelin::jmap::operationError(*error);
                if (!std::get<bool>(written))
                    co_return supersededBatchRefresh();
                outcome.representativeCount = static_cast<std::size_t>(*work.changes->total);
                outcome.insertedEmailIds = std::move(work.rebased.insertedEmailIds);
                outcome.removedEmailIds = work.changes->removed;
            }
            else
            {
                if (const auto error = windows.replace(
                        cacheTransaction,
                        {
                            .accountId = accountId,
                            .mailboxId = work.mailboxId,
                            .queryKey = work.queryKey,
                            .requestedOffset = 0,
                            .requestedLimit = canonicalWindowLimit,
                            .position = 0,
                            .returnedLimit = work.fetch->returnedLimit,
                            .total = work.fetch->total,
                            .queryState = work.fetch->queryState,
                            .coverage = javelin::jmap::cache::QueryWindowCoverage::Server,
                            .origin = javelin::jmap::cache::QueryWindowOrigin::ServerQuery,
                            .emailIds = work.fetch->representativeIds,
                        }))
                    co_return javelin::jmap::operationError(*error);
                outcome.representativeCount = work.fetch->representativeIds.size();
                outcome.insertedEmailIds = insertedRepresentativeIds(work.previousRepresentativeIds,
                                                                     work.fetch->representativeIds);
            }

            const auto windowResult =
                windows.find(accountId, work.queryKey, 0, canonicalWindowLimit);
            if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&windowResult))
                co_return javelin::jmap::operationError(*error);
            const auto& window =
                std::get<std::optional<javelin::jmap::cache::MailboxWindowRecord>>(windowResult);
            if (!window.has_value())
            {
                co_return OperationError{
                    .code = OperationErrorCode::LocalStorageFailure,
                    .message = QStringLiteral(
                        "Mailbox refresh did not materialize its canonical query window."),
                };
            }
            outcome.canonicalWindow = MailboxRefreshWindowSummary{
                .position = window->position,
                .returnedLimit = window->returnedLimit,
                .total = window->total,
                .queryState = window->queryState,
                .representativeCount = window->emailIds.size(),
            };
            summary.mailboxes.push_back(std::move(outcome));
        }

        if (const auto error = transaction.commit())
            co_return javelin::jmap::operationError(*error);
        emitProgress(QStringLiteral("Reconciled %1 mailbox windows.")
                         .arg(static_cast<qulonglong>(summary.mailboxes.size())));
        co_return summary;
    }

} // namespace javelin::jmap::sync
