#include "jmap/identity/IdentityMutationJournal.h"

#include "jmap/sync/TypedMutationRecord.h"

#include <array>
#include <utility>

template <> struct glz::meta<javelin::jmap::identity::IdentityMutationKind>
{
    using enum javelin::jmap::identity::IdentityMutationKind;
    static constexpr auto value =
        glz::enumerate("create", Create, "update", Update, "destroy", Destroy);
};

template <> struct glz::meta<javelin::jmap::identity::IdentityMutationRecord>
{
    using T = javelin::jmap::identity::IdentityMutationRecord;
    static constexpr auto value = glz::object("kind", &T::kind, "creationId", &T::creationId,
                                              "before", &T::before, "after", &T::after);
};

template <>
struct javelin::jmap::sync::MutationRecordTraits<javelin::jmap::identity::IdentityMutationRecord>
{
    using Record = javelin::jmap::identity::IdentityMutationRecord;
    using enum javelin::jmap::identity::IdentityMutationKind;
    static constexpr std::string_view dataType = "Identity";
    static constexpr std::string_view mutationKind = "identity_set";

    [[nodiscard]] static bool complete(const Record& record)
    {
        switch (record.kind)
        {
        case Create:
            return record.creationId.has_value() && record.after.has_value();
        case Update:
            return record.before.has_value() && record.after.has_value();
        case Destroy:
            return record.before.has_value();
        }
        return false;
    }
};

namespace javelin::jmap::identity
{
    namespace
    {
        [[nodiscard]] std::optional<cache::DatabaseError>
        project(cache::IdentityRepository& repository, cache::DatabaseTransaction& transaction,
                const IdentityMutationRecord& record)
        {
            switch (record.kind)
            {
            case IdentityMutationKind::Create:
                return repository.projectPendingCreate(transaction, record.accountId,
                                                       *record.creationId, record.mutationId,
                                                       *record.after);
            case IdentityMutationKind::Update:
                return repository.projectUpsert(transaction, record.accountId, *record.after);
            case IdentityMutationKind::Destroy:
                return repository.projectDestroy(transaction, record.accountId, record.objectId);
            }
            return std::nullopt;
        }

        [[nodiscard]] std::optional<cache::DatabaseError>
        restore(cache::IdentityRepository& repository, cache::DatabaseTransaction& transaction,
                const IdentityMutationRecord& record)
        {
            switch (record.kind)
            {
            case IdentityMutationKind::Create:
                return repository.removePendingCreate(transaction, record.accountId,
                                                      *record.creationId);
            case IdentityMutationKind::Update:
            case IdentityMutationKind::Destroy:
                return repository.projectUpsert(transaction, record.accountId, *record.before);
            }
            return std::nullopt;
        }
    } // namespace

    IdentityMutationJournal::IdentityMutationJournal(cache::DatabaseConnection& connection,
                                                     cache::IdentityRepository& repository)
        : m_connection(connection), m_repository(repository)
    {
    }

    std::optional<cache::DatabaseError>
    IdentityMutationJournal::queue(const IdentityMutationRecord& record)
    {
        auto transactionResult = sync::MutationProjectionTransaction::begin(
            m_connection, QStringLiteral("Queue Identity mutation"));
        if (const auto* error = std::get_if<cache::DatabaseError>(&transactionResult))
            return *error;
        auto transaction =
            std::get<sync::MutationProjectionTransaction>(std::move(transactionResult));
        if (const auto error =
                sync::appendRecords<IdentityMutationRecord>(transaction, std::span{&record, 1}))
            return error;
        if (const auto error = project(m_repository, transaction.cacheTransaction(), record))
            return error;
        const std::array domains{sync::journalDomain<IdentityMutationRecord>(record.accountId)};
        if (const auto error = transaction.advance(domains))
            return error;
        return transaction.commit();
    }

    std::optional<cache::DatabaseError>
    IdentityMutationJournal::transition(const IdentityMutationRecord& record,
                                        const sync::MutationStatus status,
                                        const std::optional<std::string_view> acceptedState,
                                        const std::optional<std::string_view> errorJson)
    {
        sync::MutationJournalRepository journal{m_connection};
        return journal.transition(record.mutationId, status, acceptedState, errorJson);
    }

    std::optional<cache::DatabaseError>
    IdentityMutationJournal::reject(const IdentityMutationRecord& record,
                                    const std::optional<std::string_view> acceptedState,
                                    const std::optional<std::string_view> errorJson)
    {
        auto transactionResult = sync::MutationProjectionTransaction::begin(
            m_connection, QStringLiteral("Reject Identity mutation"));
        if (const auto* error = std::get_if<cache::DatabaseError>(&transactionResult))
            return *error;
        auto transaction =
            std::get<sync::MutationProjectionTransaction>(std::move(transactionResult));
        if (const auto error = transaction.transition(
                record.mutationId, sync::MutationStatus::Rejected, acceptedState, errorJson))
            return error;
        if (const auto error = restore(m_repository, transaction.cacheTransaction(), record))
            return error;
        const std::array domains{sync::journalDomain<IdentityMutationRecord>(record.accountId)};
        if (const auto error = transaction.advance(domains))
            return error;
        if (const auto error = transaction.retireTerminal())
            return error;
        return transaction.commit();
    }

    std::optional<cache::DatabaseError>
    IdentityMutationJournal::accept(const IdentityMutationRecord& record,
                                    const std::vector<javelin::jmap::domain::Identity>& confirmed,
                                    const std::string_view state)
    {
        auto transactionResult = sync::MutationProjectionTransaction::begin(
            m_connection, QStringLiteral("Accept Identity mutation"));
        if (const auto* error = std::get_if<cache::DatabaseError>(&transactionResult))
            return *error;
        auto transaction =
            std::get<sync::MutationProjectionTransaction>(std::move(transactionResult));
        if (const auto error =
                transaction.transition(record.mutationId, sync::MutationStatus::Accepted, state))
            return error;
        if (record.creationId.has_value())
        {
            if (const auto error = m_repository.removePendingCreate(
                    transaction.cacheTransaction(), record.accountId, *record.creationId))
                return error;
        }
        if (const auto error = m_repository.replaceAll(transaction.cacheTransaction(),
                                                       record.accountId, confirmed, state))
            return error;
        const std::array domains{sync::journalDomain<IdentityMutationRecord>(record.accountId)};
        if (const auto error = transaction.advance(domains))
            return error;
        if (const auto error = transaction.retireTerminal())
            return error;
        return transaction.commit();
    }

    std::variant<std::vector<IdentityMutationRecord>, cache::DatabaseError>
    IdentityMutationJournal::listActive(const std::string_view accountId) const
    {
        sync::MutationJournalRepository journal{m_connection};
        return sync::fromJournalRecords<IdentityMutationRecord>(
            journal.listActive(sync::journalDomain<IdentityMutationRecord>(accountId)));
    }
} // namespace javelin::jmap::identity
