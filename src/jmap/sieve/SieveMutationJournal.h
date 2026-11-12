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

    // Reverses only the change this mutation made, restoring its script from the base snapshot.
    [[nodiscard]] std::vector<SieveScript> revertSieveMutation(std::vector<SieveScript> scripts,
                                                               const SieveMutationRecord& record);

    // True when the server list already contains this mutation's change.
    [[nodiscard]] bool sieveMutationReflected(const std::vector<SieveScript>& serverScripts,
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
        [[nodiscard]] std::optional<cache::DatabaseError>
        restoreRejected(const SieveMutationRecord& record,
                        std::optional<std::string_view> acceptedState = std::nullopt,
                        std::optional<std::string_view> errorJson = std::nullopt);
        [[nodiscard]] std::variant<std::vector<SieveMutationRecord>, cache::DatabaseError>
        listActive(std::string_view accountId) const;

      private:
        cache::DatabaseConnection& m_connection;
        cache::SieveRepository& m_repository;
    };
} // namespace javelin::jmap::sieve
