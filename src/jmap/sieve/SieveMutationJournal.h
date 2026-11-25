#pragma once

#include "storage/sqlite/DatabaseConnection.h"

#include "jmap/cache/SieveRepository.h"
#include "jmap/sync/MutationJournal.h"

#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace javelin::jmap::sieve
{
    enum class SieveMutationKind
    {
        Create,
        Update,
        Destroy,
        Activate,
    };

    struct SieveMutationRecord
    {
        std::string mutationId;
        std::optional<std::string> operationGroupId;
        std::string accountId;
        std::string objectId;
        SieveMutationKind kind = SieveMutationKind::Update;
        sync::MutationStatus status = sync::MutationStatus::Pending;
        std::vector<SieveScript> baseScripts;
        std::vector<SieveScript> projectedScripts;
        std::optional<std::string> baseState;
        std::optional<std::string> acceptedState;
        std::optional<std::string> errorJson;
    };

    // Applies only the change this mutation makes to its own script, leaving every other script in
    // `scripts` as it is. Rebasing a refreshed server list therefore keeps concurrent server
    // changes.
    [[nodiscard]] std::vector<SieveScript> applySieveMutation(std::vector<SieveScript> scripts,
                                                              const SieveMutationRecord& record);

    enum class SieveMutationEvidence
    {
        /// The server list contains the mutation's requested change.
        Reflected,
        /// The server list cannot contain the requested change any more.
        Contradicted,
        /// The server list neither proves nor contradicts the change.
        Unresolved,
    };

    /// Classifies an authoritative server list against a mutation's exact intent.
    [[nodiscard]] SieveMutationEvidence
    sieveMutationEvidence(const std::vector<SieveScript>& serverScripts,
                          const SieveMutationRecord& record);

    class SieveMutationJournal
    {
      public:
        SieveMutationJournal(cache::DatabaseConnection& connection,
                             cache::SieveRepository& repository);

        [[nodiscard]] std::optional<cache::DatabaseError> queue(const SieveMutationRecord& record);
        [[nodiscard]] std::optional<cache::DatabaseError>
        transition(const SieveMutationRecord& record, sync::MutationStatus status,
                   std::optional<std::string_view> acceptedState = std::nullopt,
                   std::optional<std::string_view> errorJson = std::nullopt);
        /// Rejects the mutation and rebuilds the effective list from the confirmed scripts and the
        /// remaining active mutations.
        [[nodiscard]] std::optional<cache::DatabaseError>
        restoreRejected(const SieveMutationRecord& record,
                        std::optional<std::string_view> errorJson = std::nullopt);
        /// Records a server-confirmed deactivation of every script at `newState`.
        [[nodiscard]] std::optional<cache::DatabaseError>
        confirmDeactivation(std::string_view accountId, std::string_view newState);
        /// Rewrites the effective list as the confirmed scripts with active mutations applied.
        [[nodiscard]] std::optional<cache::DatabaseError>
        rebuildEffective(cache::DatabaseTransaction& transaction, std::string_view accountId);
        [[nodiscard]] std::variant<std::vector<SieveMutationRecord>, cache::DatabaseError>
        listActive(std::string_view accountId) const;

      private:
        cache::DatabaseConnection& m_connection;
        cache::SieveRepository& m_repository;
    };
} // namespace javelin::jmap::sieve
