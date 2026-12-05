#include "jmap/sieve/SieveMutationJournal.h"

#include "jmap/sync/TypedMutationRecord.h"

#include <algorithm>
#include <array>

template <> struct glz::meta<javelin::jmap::sieve::SieveMutationKind>
{
    using enum javelin::jmap::sieve::SieveMutationKind;
    static constexpr auto value = glz::enumerate("create", Create, "update", Update, "destroy",
                                                 Destroy, "activate", Activate);
};

template <> struct glz::meta<javelin::jmap::sieve::SieveMutationRecord>
{
    using T = javelin::jmap::sieve::SieveMutationRecord;
    static constexpr auto value = glz::object("kind", &T::kind, "baseScripts", &T::baseScripts,
                                              "projectedScripts", &T::projectedScripts);
};

template <>
struct javelin::jmap::sync::MutationRecordTraits<javelin::jmap::sieve::SieveMutationRecord>
{
    static constexpr std::string_view dataType = "SieveScript";
    static constexpr std::string_view mutationKind = "sieve_script_set";
};

namespace javelin::jmap::sieve
{
    std::vector<SieveScript> applySieveMutation(std::vector<SieveScript> scripts,
                                                const SieveMutationRecord& record)
    {
        const auto projected =
            std::ranges::find(record.projectedScripts, record.objectId, &SieveScript::id);
        const auto target = std::ranges::find(scripts, record.objectId, &SieveScript::id);
        switch (record.kind)
        {
        case SieveMutationKind::Create:
            if (projected == record.projectedScripts.end() || target != scripts.end())
                break;
            // Script names are unique within an account, so a server script with the created name
            // is the created script once the server has applied the creation. An unnamed creation
            // takes a server-chosen name and so matches no server script.
            if (!projected->name.has_value() ||
                std::ranges::find(scripts, projected->name, &SieveScript::name) == scripts.end())
                scripts.push_back(*projected);
            break;
        case SieveMutationKind::Update:
            if (projected == record.projectedScripts.end() || target == scripts.end())
                break;
            target->name = projected->name;
            target->blobId = projected->blobId;
            break;
        case SieveMutationKind::Destroy:
            if (target != scripts.end())
                scripts.erase(target);
            break;
        case SieveMutationKind::Activate:
            if (projected == record.projectedScripts.end() || target == scripts.end())
                break;
            if (projected->isActive)
            {
                for (auto& script : scripts)
                    script.isActive = script.id == record.objectId;
            }
            else
                target->isActive = false;
            break;
        }
        return scripts;
    }

    SieveMutationEvidence sieveMutationEvidence(const std::vector<SieveScript>& serverScripts,
                                                const SieveMutationRecord& record)
    {
        const auto projected =
            std::ranges::find(record.projectedScripts, record.objectId, &SieveScript::id);
        const auto target = std::ranges::find(serverScripts, record.objectId, &SieveScript::id);
        switch (record.kind)
        {
        case SieveMutationKind::Create:
        {
            if (projected == record.projectedScripts.end())
                return SieveMutationEvidence::Unresolved;
            // Script names are unique within an account (RFC 9661 §2.4). The server may store the
            // content under its own blob id, so the name is the correlation key. A null name lets
            // the server choose one, which leaves nothing to correlate the creation by.
            if (!projected->name.has_value())
                return SieveMutationEvidence::Unresolved;
            return std::ranges::contains(serverScripts, projected->name, &SieveScript::name)
                       ? SieveMutationEvidence::Reflected
                       : SieveMutationEvidence::Unresolved;
        }
        case SieveMutationKind::Update:
            if (projected == record.projectedScripts.end())
                return SieveMutationEvidence::Unresolved;
            if (target == serverScripts.end())
                return SieveMutationEvidence::Contradicted;
            return target->name == projected->name && target->blobId == projected->blobId
                       ? SieveMutationEvidence::Reflected
                       : SieveMutationEvidence::Unresolved;
        case SieveMutationKind::Destroy:
            return target == serverScripts.end() ? SieveMutationEvidence::Reflected
                                                 : SieveMutationEvidence::Unresolved;
        case SieveMutationKind::Activate:
            if (projected == record.projectedScripts.end())
                return SieveMutationEvidence::Unresolved;
            if (target == serverScripts.end())
                return SieveMutationEvidence::Contradicted;
            return target->isActive == projected->isActive ? SieveMutationEvidence::Reflected
                                                           : SieveMutationEvidence::Unresolved;
        }
        return SieveMutationEvidence::Unresolved;
    }

    SieveMutationJournal::SieveMutationJournal(cache::DatabaseConnection& connection,
                                               cache::SieveRepository& repository)
        : m_connection(connection), m_repository(repository)
    {
    }

    std::optional<cache::DatabaseError>
    SieveMutationJournal::queue(const SieveMutationRecord& record)
    {
        auto transactionResult = sync::MutationProjectionTransaction::begin(
            m_connection, QStringLiteral("Project Sieve mutation"));
        if (const auto* error = std::get_if<cache::DatabaseError>(&transactionResult))
            return *error;
        auto transaction =
            std::get<sync::MutationProjectionTransaction>(std::move(transactionResult));
        if (const auto error =
                sync::appendRecords<SieveMutationRecord>(transaction, std::span{&record, 1}))
            return error;
        if (const auto error = m_repository.project(transaction.cacheTransaction(),
                                                    record.accountId, record.projectedScripts))
            return error;
        return transaction.commit();
    }

    std::optional<cache::DatabaseError>
    SieveMutationJournal::transition(const SieveMutationRecord& record,
                                     const sync::MutationStatus status,
                                     const std::optional<std::string_view> acceptedState,
                                     const std::optional<std::string_view> errorJson)
    {
        sync::MutationJournalRepository journal{m_connection};
        return journal.transition(record.mutationId, status, acceptedState, errorJson);
    }

    std::optional<cache::DatabaseError>
    SieveMutationJournal::restoreRejected(const SieveMutationRecord& record,
                                          const std::optional<std::string_view> errorJson)
    {
        auto transactionResult = sync::MutationProjectionTransaction::begin(
            m_connection, QStringLiteral("Reject Sieve mutation"));
        if (const auto* error = std::get_if<cache::DatabaseError>(&transactionResult))
            return *error;
        auto transaction =
            std::get<sync::MutationProjectionTransaction>(std::move(transactionResult));
        if (const auto error = transaction.transition(
                record.mutationId, sync::MutationStatus::Rejected, std::nullopt, errorJson))
            return error;
        // The rejected change leaves the confirmed scripts as they are; every other active
        // mutation stays projected over them.
        if (const auto error = rebuildEffective(transaction.cacheTransaction(), record.accountId))
            return error;
        const std::array domains{sync::journalDomain<SieveMutationRecord>(record.accountId)};
        if (const auto error = transaction.advance(domains))
            return error;
        if (const auto error = transaction.retireTerminal())
            return error;
        return transaction.commit();
    }

    std::optional<cache::DatabaseError>
    SieveMutationJournal::confirmDeactivation(const std::string_view accountId,
                                              const std::string_view newState)
    {
        auto transactionResult = sync::MutationProjectionTransaction::begin(
            m_connection, QStringLiteral("Confirm Sieve deactivation"));
        if (const auto* error = std::get_if<cache::DatabaseError>(&transactionResult))
            return *error;
        auto transaction =
            std::get<sync::MutationProjectionTransaction>(std::move(transactionResult));
        const auto confirmedResult = m_repository.confirmed(accountId);
        if (const auto* error = std::get_if<cache::DatabaseError>(&confirmedResult))
            return *error;
        auto confirmed = std::get<std::vector<SieveScript>>(confirmedResult);
        for (auto& script : confirmed)
            script.isActive = false;
        if (const auto error = m_repository.replaceConfirmed(transaction.cacheTransaction(),
                                                             accountId, confirmed, newState))
            return error;
        if (const auto error = rebuildEffective(transaction.cacheTransaction(), accountId))
            return error;
        const std::array domains{sync::journalDomain<SieveMutationRecord>(accountId)};
        if (const auto error = transaction.advance(domains))
            return error;
        return transaction.commit();
    }

    std::optional<cache::DatabaseError>
    SieveMutationJournal::rebuildEffective(cache::DatabaseTransaction& transaction,
                                           const std::string_view accountId)
    {
        const auto confirmedResult = m_repository.confirmed(accountId);
        if (const auto* error = std::get_if<cache::DatabaseError>(&confirmedResult))
            return *error;
        const auto activeResult = listActive(accountId);
        if (const auto* error = std::get_if<cache::DatabaseError>(&activeResult))
            return *error;
        auto effective = std::get<std::vector<SieveScript>>(confirmedResult);
        for (const auto& mutation : std::get<std::vector<SieveMutationRecord>>(activeResult))
            effective = applySieveMutation(std::move(effective), mutation);
        return m_repository.project(transaction, accountId, effective);
    }

    std::variant<std::vector<SieveMutationRecord>, cache::DatabaseError>
    SieveMutationJournal::listActive(const std::string_view accountId) const
    {
        sync::MutationJournalRepository journal{m_connection};
        return sync::fromJournalRecords<SieveMutationRecord>(
            journal.listActive(sync::journalDomain<SieveMutationRecord>(accountId)));
    }
} // namespace javelin::jmap::sieve
