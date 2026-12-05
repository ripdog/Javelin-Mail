#include "jmap/sync/MailboxMutationJournal.h"

#include "jmap/cache/MailboxRepository.h"
#include "jmap/cache/SyncStateRepository.h"

#include "jmap/sync/TypedMutationRecord.h"

#include <array>
#include <utility>

template <> struct glz::meta<javelin::jmap::sync::MailboxSubscriptionMutationRecord>
{
    using T = javelin::jmap::sync::MailboxSubscriptionMutationRecord;
    static constexpr auto value = glz::object("beforeSubscribed", &T::beforeSubscribed,
                                              "afterSubscribed", &T::afterSubscribed);
};

template <> struct glz::meta<javelin::jmap::sync::MailboxCreateMutationRecord>
{
    using T = javelin::jmap::sync::MailboxCreateMutationRecord;
    static constexpr auto value =
        glz::object("name", &T::name, "parentId", &T::parentId, "sortOrder", &T::sortOrder,
                    "isSubscribed", &T::isSubscribed);
};

template <> struct glz::meta<javelin::jmap::sync::MailboxDestroyMutationRecord>
{
    using T = javelin::jmap::sync::MailboxDestroyMutationRecord;
    static constexpr auto value = glz::object("beforeMailbox", &T::beforeMailbox);
};

template <>
struct javelin::jmap::sync::MutationRecordTraits<
    javelin::jmap::sync::MailboxSubscriptionMutationRecord>
{
    static constexpr std::string_view dataType = "Mailbox";
    static constexpr std::string_view mutationKind = "mailbox_subscription";
    static constexpr auto objectId = &MailboxSubscriptionMutationRecord::mailboxId;
};

template <>
struct javelin::jmap::sync::MutationRecordTraits<javelin::jmap::sync::MailboxCreateMutationRecord>
{
    static constexpr std::string_view dataType = "Mailbox";
    static constexpr std::string_view mutationKind = "mailbox_create";
    static constexpr auto objectId = &MailboxCreateMutationRecord::creationId;

    [[nodiscard]] static bool complete(const MailboxCreateMutationRecord& record)
    {
        return !record.name.empty();
    }
};

template <>
struct javelin::jmap::sync::MutationRecordTraits<javelin::jmap::sync::MailboxDestroyMutationRecord>
{
    static constexpr std::string_view dataType = "Mailbox";
    static constexpr std::string_view mutationKind = "mailbox_destroy";
    static constexpr auto objectId = &MailboxDestroyMutationRecord::mailboxId;

    [[nodiscard]] static bool complete(const MailboxDestroyMutationRecord& record)
    {
        return !record.beforeMailbox.id.empty() && !record.beforeMailbox.name.empty();
    }
};

namespace javelin::jmap::sync
{
    namespace
    {
        constexpr std::string_view dataType{"Mailbox"};

        [[nodiscard]] ConsistencyDomain domain(const std::string_view accountId)
        {
            return {.accountId = std::string{accountId}, .dataType = std::string{dataType}};
        }

        [[nodiscard]] javelin::jmap::cache::SyncStateKey stateKey(const std::string_view accountId)
        {
            return {.accountId = std::string{accountId},
                    .objectType = std::string{dataType},
                    .queryKey = {}};
        }
    } // namespace

    MailboxMutationJournal::MailboxMutationJournal(
        javelin::jmap::cache::DatabaseConnection& connection,
        javelin::jmap::cache::MailboxRepository& repository)
        : m_connection(connection), m_repository(repository)
    {
    }

    std::optional<javelin::jmap::cache::DatabaseError>
    MailboxMutationJournal::queue(const MailboxSubscriptionMutationRecord& record)
    {
        auto transactionResult = MutationProjectionTransaction::begin(
            m_connection, QStringLiteral("Queue Mailbox subscription mutation"));
        if (const auto* error =
                std::get_if<javelin::jmap::cache::DatabaseError>(&transactionResult))
            return *error;
        auto transaction = std::get<MutationProjectionTransaction>(std::move(transactionResult));
        if (const auto error = appendRecords(transaction, std::span{&record, 1}))
            return error;
        if (const auto error =
                m_repository.setSubscribed(transaction.cacheTransaction(), record.accountId,
                                           record.mailboxId, record.afterSubscribed))
            return error;
        const std::array domains{domain(record.accountId)};
        if (const auto error = transaction.advance(domains))
            return error;
        return transaction.commit();
    }

    std::optional<javelin::jmap::cache::DatabaseError>
    MailboxMutationJournal::queue(const MailboxCreateMutationRecord& record)
    {
        auto transactionResult = MutationProjectionTransaction::begin(
            m_connection, QStringLiteral("Queue Mailbox create mutation"));
        if (const auto* error =
                std::get_if<javelin::jmap::cache::DatabaseError>(&transactionResult))
            return *error;
        auto transaction = std::get<MutationProjectionTransaction>(std::move(transactionResult));
        if (const auto error = appendRecords(transaction, std::span{&record, 1}))
            return error;
        const auto parentId = record.parentId.has_value()
                                  ? std::optional<std::string_view>{*record.parentId}
                                  : std::nullopt;
        if (const auto error = m_repository.projectPendingCreate(
                transaction.cacheTransaction(), record.accountId, record.creationId,
                record.mutationId, record.name, parentId, record.sortOrder, record.isSubscribed))
            return error;
        const std::array domains{domain(record.accountId)};
        if (const auto error = transaction.advance(domains))
            return error;
        return transaction.commit();
    }

    std::optional<javelin::jmap::cache::DatabaseError>
    MailboxMutationJournal::queue(const MailboxDestroyMutationRecord& record)
    {
        auto transactionResult = MutationProjectionTransaction::begin(
            m_connection, QStringLiteral("Queue Mailbox destroy mutation"));
        if (const auto* error =
                std::get_if<javelin::jmap::cache::DatabaseError>(&transactionResult))
            return *error;
        auto transaction = std::get<MutationProjectionTransaction>(std::move(transactionResult));
        if (const auto error = appendRecords(transaction, std::span{&record, 1}))
            return error;
        const std::array mailboxIds{record.mailboxId};
        if (const auto error = m_repository.removeMany(transaction.cacheTransaction(),
                                                       record.accountId, mailboxIds))
            return error;
        const std::array domains{domain(record.accountId)};
        if (const auto error = transaction.advance(domains))
            return error;
        return transaction.commit();
    }

    std::optional<javelin::jmap::cache::DatabaseError>
    MailboxMutationJournal::transition(const MailboxSubscriptionMutationRecord& record,
                                       const MutationStatus status,
                                       const std::optional<std::string_view> acceptedState,
                                       const std::optional<std::string_view> errorJson)
    {
        MutationJournalRepository journal{m_connection};
        return journal.transition(record.mutationId, status, acceptedState, errorJson);
    }

    std::optional<javelin::jmap::cache::DatabaseError>
    MailboxMutationJournal::transition(const MailboxCreateMutationRecord& record,
                                       const MutationStatus status,
                                       const std::optional<std::string_view> acceptedState,
                                       const std::optional<std::string_view> errorJson)
    {
        MutationJournalRepository journal{m_connection};
        return journal.transition(record.mutationId, status, acceptedState, errorJson);
    }

    std::optional<javelin::jmap::cache::DatabaseError>
    MailboxMutationJournal::transition(const MailboxDestroyMutationRecord& record,
                                       const MutationStatus status,
                                       const std::optional<std::string_view> acceptedState,
                                       const std::optional<std::string_view> errorJson)
    {
        MutationJournalRepository journal{m_connection};
        return journal.transition(record.mutationId, status, acceptedState, errorJson);
    }

    std::optional<javelin::jmap::cache::DatabaseError>
    MailboxMutationJournal::reject(const MailboxSubscriptionMutationRecord& record,
                                   const std::optional<std::string_view> acceptedState,
                                   const std::optional<std::string_view> errorJson)
    {
        auto transactionResult = MutationProjectionTransaction::begin(
            m_connection, QStringLiteral("Reject Mailbox subscription mutation"));
        if (const auto* error =
                std::get_if<javelin::jmap::cache::DatabaseError>(&transactionResult))
            return *error;
        auto transaction = std::get<MutationProjectionTransaction>(std::move(transactionResult));
        if (const auto error = transaction.transition(record.mutationId, MutationStatus::Rejected,
                                                      acceptedState, errorJson))
            return error;
        if (const auto error =
                m_repository.setSubscribed(transaction.cacheTransaction(), record.accountId,
                                           record.mailboxId, record.beforeSubscribed))
            return error;
        const std::array domains{domain(record.accountId)};
        if (const auto error = transaction.advance(domains))
            return error;
        return transaction.commit();
    }

    std::optional<javelin::jmap::cache::DatabaseError>
    MailboxMutationJournal::accept(const MailboxSubscriptionMutationRecord& record,
                                   const std::string_view state)
    {
        auto transactionResult = MutationProjectionTransaction::begin(
            m_connection, QStringLiteral("Accept Mailbox subscription mutation"));
        if (const auto* error =
                std::get_if<javelin::jmap::cache::DatabaseError>(&transactionResult))
            return *error;
        auto transaction = std::get<MutationProjectionTransaction>(std::move(transactionResult));
        if (const auto error =
                transaction.transition(record.mutationId, MutationStatus::Accepted, state))
            return error;
        if (const auto error =
                m_repository.setSubscribed(transaction.cacheTransaction(), record.accountId,
                                           record.mailboxId, record.afterSubscribed))
            return error;
        javelin::jmap::cache::SyncStateRepository states{m_connection};
        const auto expected = record.baseState.has_value()
                                  ? std::optional<std::string_view>{*record.baseState}
                                  : std::nullopt;
        const auto advanced = states.replaceIfCurrent(transaction.cacheTransaction(),
                                                      stateKey(record.accountId), expected, state);
        if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&advanced))
            return *error;
        if (!std::get<bool>(advanced))
        {
            return javelin::jmap::cache::DatabaseError{
                .code = javelin::jmap::cache::DatabaseErrorCode::QueryFailed,
                .message = QStringLiteral("Mailbox state changed before mutation acceptance."),
            };
        }
        const std::array domains{domain(record.accountId)};
        if (const auto error = transaction.advance(domains))
            return error;
        if (const auto error = transaction.remove(record.mutationId))
            return error;
        return transaction.commit();
    }

    std::optional<javelin::jmap::cache::DatabaseError>
    MailboxMutationJournal::reject(const MailboxCreateMutationRecord& record,
                                   const std::optional<std::string_view> acceptedState,
                                   const std::optional<std::string_view> errorJson)
    {
        auto transactionResult = MutationProjectionTransaction::begin(
            m_connection, QStringLiteral("Reject Mailbox create mutation"));
        if (const auto* error =
                std::get_if<javelin::jmap::cache::DatabaseError>(&transactionResult))
            return *error;
        auto transaction = std::get<MutationProjectionTransaction>(std::move(transactionResult));
        if (const auto error = transaction.transition(record.mutationId, MutationStatus::Rejected,
                                                      acceptedState, errorJson))
            return error;
        if (const auto error = m_repository.removePendingCreate(
                transaction.cacheTransaction(), record.accountId, record.creationId))
            return error;
        const std::array domains{domain(record.accountId)};
        if (const auto error = transaction.advance(domains))
            return error;
        return transaction.commit();
    }

    std::optional<javelin::jmap::cache::DatabaseError>
    MailboxMutationJournal::accept(const MailboxCreateMutationRecord& record,
                                   const javelin::jmap::domain::Mailbox& mailbox,
                                   const std::string_view state)
    {
        auto transactionResult = MutationProjectionTransaction::begin(
            m_connection, QStringLiteral("Accept Mailbox create mutation"));
        if (const auto* error =
                std::get_if<javelin::jmap::cache::DatabaseError>(&transactionResult))
            return *error;
        auto transaction = std::get<MutationProjectionTransaction>(std::move(transactionResult));
        if (const auto error =
                transaction.transition(record.mutationId, MutationStatus::Accepted, state))
            return error;
        if (const auto error = m_repository.removePendingCreate(
                transaction.cacheTransaction(), record.accountId, record.creationId))
            return error;
        if (const auto error = m_repository.upsertMany(transaction.cacheTransaction(),
                                                       record.accountId, {mailbox}))
            return error;
        javelin::jmap::cache::SyncStateRepository states{m_connection};
        const auto expected = record.baseState.has_value()
                                  ? std::optional<std::string_view>{*record.baseState}
                                  : std::nullopt;
        const auto advanced = states.replaceIfCurrent(transaction.cacheTransaction(),
                                                      stateKey(record.accountId), expected, state);
        if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&advanced))
            return *error;
        if (!std::get<bool>(advanced))
        {
            return javelin::jmap::cache::DatabaseError{
                .code = javelin::jmap::cache::DatabaseErrorCode::QueryFailed,
                .message = QStringLiteral("Mailbox state changed before create acceptance."),
            };
        }
        const std::array domains{domain(record.accountId)};
        if (const auto error = transaction.advance(domains))
            return error;
        if (const auto error = transaction.remove(record.mutationId))
            return error;
        return transaction.commit();
    }

    std::optional<javelin::jmap::cache::DatabaseError> MailboxMutationJournal::reconcileCreated(
        const MailboxCreateMutationRecord& record,
        const std::vector<javelin::jmap::domain::Mailbox>& mailboxes, const std::string_view state)
    {
        auto transactionResult = MutationProjectionTransaction::begin(
            m_connection, QStringLiteral("Reconcile created Mailbox mutation"));
        if (const auto* error =
                std::get_if<javelin::jmap::cache::DatabaseError>(&transactionResult))
            return *error;
        auto transaction = std::get<MutationProjectionTransaction>(std::move(transactionResult));
        if (const auto error =
                transaction.transition(record.mutationId, MutationStatus::Accepted, state))
            return error;
        if (const auto error = m_repository.removePendingCreate(
                transaction.cacheTransaction(), record.accountId, record.creationId))
            return error;
        if (const auto error = m_repository.replaceAll(transaction.cacheTransaction(),
                                                       record.accountId, mailboxes))
            return error;
        javelin::jmap::cache::SyncStateRepository states{m_connection};
        if (const auto error =
                states.upsert(transaction.cacheTransaction(), stateKey(record.accountId), state))
            return error;
        const std::array domains{domain(record.accountId)};
        if (const auto error = transaction.advance(domains))
            return error;
        if (const auto error = transaction.remove(record.mutationId))
            return error;
        return transaction.commit();
    }

    std::optional<javelin::jmap::cache::DatabaseError> MailboxMutationJournal::retryCreateAtState(
        const MailboxCreateMutationRecord& record,
        const std::vector<javelin::jmap::domain::Mailbox>& mailboxes, const std::string_view state)
    {
        auto transactionResult = MutationProjectionTransaction::begin(
            m_connection, QStringLiteral("Rebase Mailbox create mutation"));
        if (const auto* error =
                std::get_if<javelin::jmap::cache::DatabaseError>(&transactionResult))
            return *error;
        auto transaction = std::get<MutationProjectionTransaction>(std::move(transactionResult));
        if (const auto error = transaction.resetPending(record.mutationId, state))
            return error;
        if (const auto error = m_repository.replaceAll(transaction.cacheTransaction(),
                                                       record.accountId, mailboxes))
            return error;
        javelin::jmap::cache::SyncStateRepository states{m_connection};
        if (const auto error =
                states.upsert(transaction.cacheTransaction(), stateKey(record.accountId), state))
            return error;
        const std::array domains{domain(record.accountId)};
        if (const auto error = transaction.advance(domains))
            return error;
        return transaction.commit();
    }

    std::optional<javelin::jmap::cache::DatabaseError>
    MailboxMutationJournal::reject(const MailboxDestroyMutationRecord& record,
                                   const std::optional<std::string_view> acceptedState,
                                   const std::optional<std::string_view> errorJson,
                                   std::optional<javelin::jmap::domain::Mailbox> confirmedMailbox)
    {
        auto transactionResult = MutationProjectionTransaction::begin(
            m_connection, QStringLiteral("Reject Mailbox destroy mutation"));
        if (const auto* error =
                std::get_if<javelin::jmap::cache::DatabaseError>(&transactionResult))
            return *error;
        auto transaction = std::get<MutationProjectionTransaction>(std::move(transactionResult));
        if (const auto error = transaction.transition(record.mutationId, MutationStatus::Rejected,
                                                      acceptedState, errorJson))
            return error;
        const auto& mailbox =
            confirmedMailbox.has_value() ? *confirmedMailbox : record.beforeMailbox;
        if (const auto error = m_repository.upsertMany(transaction.cacheTransaction(),
                                                       record.accountId, {mailbox}))
            return error;
        const std::array domains{domain(record.accountId)};
        if (const auto error = transaction.advance(domains))
            return error;
        return transaction.commit();
    }

    std::optional<javelin::jmap::cache::DatabaseError>
    MailboxMutationJournal::accept(const MailboxDestroyMutationRecord& record,
                                   const std::string_view state)
    {
        auto transactionResult = MutationProjectionTransaction::begin(
            m_connection, QStringLiteral("Accept Mailbox destroy mutation"));
        if (const auto* error =
                std::get_if<javelin::jmap::cache::DatabaseError>(&transactionResult))
            return *error;
        auto transaction = std::get<MutationProjectionTransaction>(std::move(transactionResult));
        if (const auto error =
                transaction.transition(record.mutationId, MutationStatus::Accepted, state))
            return error;
        const std::array mailboxIds{record.mailboxId};
        if (const auto error = m_repository.removeMany(transaction.cacheTransaction(),
                                                       record.accountId, mailboxIds))
            return error;
        javelin::jmap::cache::SyncStateRepository states{m_connection};
        const auto expected = record.baseState.has_value()
                                  ? std::optional<std::string_view>{*record.baseState}
                                  : std::nullopt;
        const auto advanced = states.replaceIfCurrent(transaction.cacheTransaction(),
                                                      stateKey(record.accountId), expected, state);
        if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&advanced))
            return *error;
        if (!std::get<bool>(advanced))
        {
            return javelin::jmap::cache::DatabaseError{
                .code = javelin::jmap::cache::DatabaseErrorCode::QueryFailed,
                .message = QStringLiteral("Mailbox state changed before destroy acceptance."),
            };
        }
        const std::array domains{domain(record.accountId)};
        if (const auto error = transaction.advance(domains))
            return error;
        if (const auto error = transaction.remove(record.mutationId))
            return error;
        return transaction.commit();
    }

    std::optional<javelin::jmap::cache::DatabaseError>
    MailboxMutationJournal::reconcileDestroyed(const MailboxDestroyMutationRecord& record,
                                               const std::string_view state)
    {
        auto transactionResult = MutationProjectionTransaction::begin(
            m_connection, QStringLiteral("Reconcile destroyed Mailbox mutation"));
        if (const auto* error =
                std::get_if<javelin::jmap::cache::DatabaseError>(&transactionResult))
            return *error;
        auto transaction = std::get<MutationProjectionTransaction>(std::move(transactionResult));
        if (const auto error =
                transaction.transition(record.mutationId, MutationStatus::Accepted, state))
            return error;
        const std::array mailboxIds{record.mailboxId};
        if (const auto error = m_repository.removeMany(transaction.cacheTransaction(),
                                                       record.accountId, mailboxIds))
            return error;
        javelin::jmap::cache::SyncStateRepository states{m_connection};
        if (const auto error =
                states.upsert(transaction.cacheTransaction(), stateKey(record.accountId), state))
            return error;
        const std::array domains{domain(record.accountId)};
        if (const auto error = transaction.advance(domains))
            return error;
        if (const auto error = transaction.remove(record.mutationId))
            return error;
        return transaction.commit();
    }

    std::optional<javelin::jmap::cache::DatabaseError>
    MailboxMutationJournal::reconcilePresent(const MailboxDestroyMutationRecord& record,
                                             const javelin::jmap::domain::Mailbox& mailbox,
                                             const std::string_view state)
    {
        auto transactionResult = MutationProjectionTransaction::begin(
            m_connection, QStringLiteral("Reconcile rejected Mailbox destroy mutation"));
        if (const auto* error =
                std::get_if<javelin::jmap::cache::DatabaseError>(&transactionResult))
            return *error;
        auto transaction = std::get<MutationProjectionTransaction>(std::move(transactionResult));
        if (const auto error =
                transaction.transition(record.mutationId, MutationStatus::Rejected, state))
            return error;
        if (const auto error = m_repository.upsertMany(transaction.cacheTransaction(),
                                                       record.accountId, {mailbox}))
            return error;
        javelin::jmap::cache::SyncStateRepository states{m_connection};
        if (const auto error =
                states.upsert(transaction.cacheTransaction(), stateKey(record.accountId), state))
            return error;
        const std::array domains{domain(record.accountId)};
        if (const auto error = transaction.advance(domains))
            return error;
        if (const auto error = transaction.remove(record.mutationId))
            return error;
        return transaction.commit();
    }

    std::optional<javelin::jmap::cache::DatabaseError>
    MailboxMutationJournal::reconcile(const MailboxSubscriptionMutationRecord& record,
                                      const bool serverSubscribed, const std::string_view state)
    {
        auto transactionResult = MutationProjectionTransaction::begin(
            m_connection, QStringLiteral("Reconcile Mailbox subscription mutation"));
        if (const auto* error =
                std::get_if<javelin::jmap::cache::DatabaseError>(&transactionResult))
            return *error;
        auto transaction = std::get<MutationProjectionTransaction>(std::move(transactionResult));
        const auto status = serverSubscribed == record.afterSubscribed ? MutationStatus::Accepted
                                                                       : MutationStatus::Rejected;
        if (const auto error = transaction.transition(record.mutationId, status, state))
            return error;
        if (const auto error =
                m_repository.setSubscribed(transaction.cacheTransaction(), record.accountId,
                                           record.mailboxId, serverSubscribed))
            return error;
        javelin::jmap::cache::SyncStateRepository states{m_connection};
        if (const auto error =
                states.upsert(transaction.cacheTransaction(), stateKey(record.accountId), state))
            return error;
        const std::array domains{domain(record.accountId)};
        if (const auto error = transaction.advance(domains))
            return error;
        if (const auto error = transaction.remove(record.mutationId))
            return error;
        return transaction.commit();
    }

    std::variant<std::vector<MailboxSubscriptionMutationRecord>,
                 javelin::jmap::cache::DatabaseError>
    MailboxMutationJournal::listActive(const std::string_view accountId) const
    {
        return fromJournalRecords<MailboxSubscriptionMutationRecord, OtherKinds::Skip>(
            MutationJournalRepository{m_connection}.listActive(domain(accountId)));
    }

    std::variant<std::vector<MailboxCreateMutationRecord>, javelin::jmap::cache::DatabaseError>
    MailboxMutationJournal::listActiveCreates(const std::string_view accountId) const
    {
        return fromJournalRecords<MailboxCreateMutationRecord, OtherKinds::Skip>(
            MutationJournalRepository{m_connection}.listActive(domain(accountId)));
    }

    std::variant<std::vector<MailboxDestroyMutationRecord>, javelin::jmap::cache::DatabaseError>
    MailboxMutationJournal::listActiveDestroys(const std::string_view accountId) const
    {
        return fromJournalRecords<MailboxDestroyMutationRecord, OtherKinds::Skip>(
            MutationJournalRepository{m_connection}.listActive(domain(accountId)));
    }

    std::variant<bool, javelin::jmap::cache::DatabaseError>
    MailboxMutationJournal::hasActive(const std::string_view accountId) const
    {
        MutationJournalRepository journal{m_connection};
        auto result = journal.listActive(domain(accountId));
        if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&result))
            return *error;
        return !std::get<std::vector<MutationRecord>>(result).empty();
    }

    std::optional<javelin::jmap::cache::DatabaseError>
    MailboxMutationJournal::rebase(javelin::jmap::cache::DatabaseTransaction& transaction,
                                   const std::string_view accountId) const
    {
        MutationJournalRepository journal{m_connection};
        auto activeResult = journal.listActive(domain(accountId));
        if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&activeResult))
            return *error;
        for (auto& generic : std::get<std::vector<MutationRecord>>(activeResult))
        {
            if (!projectsOptimistically(generic.status))
                continue;
            if (generic.mutationKind ==
                MutationRecordTraits<MailboxSubscriptionMutationRecord>::mutationKind)
            {
                auto typed =
                    fromJournalRecord<MailboxSubscriptionMutationRecord>(std::move(generic));
                if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&typed))
                    return *error;
                const auto& record = std::get<MailboxSubscriptionMutationRecord>(typed);
                const auto mailbox = m_repository.find(record.accountId, record.mailboxId);
                if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&mailbox))
                    return *error;
                if (!std::get<std::optional<javelin::jmap::domain::Mailbox>>(mailbox).has_value())
                    continue;
                if (const auto error = m_repository.setSubscribed(
                        transaction, record.accountId, record.mailboxId, record.afterSubscribed))
                    return error;
            }
            else if (generic.mutationKind ==
                     MutationRecordTraits<MailboxDestroyMutationRecord>::mutationKind)
            {
                auto typed = fromJournalRecord<MailboxDestroyMutationRecord>(std::move(generic));
                if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&typed))
                    return *error;
                const auto& record = std::get<MailboxDestroyMutationRecord>(typed);
                const std::array mailboxIds{record.mailboxId};
                if (const auto error =
                        m_repository.removeMany(transaction, record.accountId, mailboxIds))
                    return error;
            }
        }
        return std::nullopt;
    }
} // namespace javelin::jmap::sync
