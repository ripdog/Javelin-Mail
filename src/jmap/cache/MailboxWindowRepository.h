#pragma once

#include "jmap/cache/QueryWindowCoverage.h"
#include "storage/sqlite/DatabaseConnection.h"

#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace javelin::jmap::cache
{

    struct MailboxWindowRecord
    {
        std::string accountId;
        std::string mailboxId;
        std::string queryKey;
        std::size_t requestedOffset = 0;
        std::size_t requestedLimit = 0;
        std::size_t position = 0;
        std::size_t returnedLimit = 0;
        std::optional<std::size_t> total;
        std::string queryState;
        QueryWindowCoverage coverage = QueryWindowCoverage::Server;
        QueryWindowMaterialization materialization = QueryWindowMaterialization::Complete;
        QueryWindowOrigin origin = QueryWindowOrigin::ServerQuery;
        std::vector<std::string> emailIds;
    };

    struct MailboxWindowAddition
    {
        std::string emailId;
        std::size_t index = 0;
    };

    struct MailboxQueryPrefixWindow
    {
        std::size_t offset = 0;
        std::size_t limit = 0;
    };

    // The contiguous run of server query windows that one query state covers from offset 0. A
    // server query window keeps the server-ordered ids of its query state whatever its coverage,
    // so emailIds are exact for result positions [0, emailIds.size()). Only the last window may
    // hold fewer ids than its limit.
    struct MailboxQueryPrefix
    {
        std::vector<MailboxQueryPrefixWindow> windows;
        std::vector<std::string> emailIds;
    };

    struct RebasedMailboxWindow
    {
        std::size_t offset = 0;
        std::size_t limit = 0;
        std::vector<std::string> emailIds;
        // The window holds every result its range covers in the new query state.
        bool authoritative = false;
    };

    struct RebasedMailboxPrefix
    {
        std::vector<RebasedMailboxWindow> windows;
        // Additions that landed inside the rebased prefix.
        std::vector<std::string> insertedEmailIds;
    };

    // Applies an Email/queryChanges result (RFC 8620 section 5.6) to a cached prefix: removals
    // first, then additions in ascending index order. Positions past the known prefix stay
    // unknown, so an addition beyond it is dropped rather than guessed into place.
    [[nodiscard]] RebasedMailboxPrefix rebaseMailboxQueryPrefix(
        const MailboxQueryPrefix& prefix, std::vector<MailboxWindowAddition> additions,
        std::span<const std::string> removals, std::optional<std::size_t> total);

    using MailboxWindowResult = std::variant<std::optional<MailboxWindowRecord>, DatabaseError>;

    class MailboxWindowRepository
    {
      public:
        explicit MailboxWindowRepository(DatabaseConnection& connection);

        [[nodiscard]] std::optional<DatabaseError> replace(const MailboxWindowRecord& window);
        [[nodiscard]] std::optional<DatabaseError> replace(DatabaseTransaction& transaction,
                                                           const MailboxWindowRecord& window);
        [[nodiscard]] MailboxWindowResult find(std::string_view accountId,
                                               std::string_view queryKey,
                                               std::size_t requestedOffset,
                                               std::size_t requestedLimit) const;
        [[nodiscard]] std::variant<std::vector<std::string>, DatabaseError>
        mailboxIdsContainingEmail(std::string_view accountId, std::string_view emailId) const;
        [[nodiscard]] std::optional<DatabaseError> invalidateMailbox(std::string_view accountId,
                                                                     std::string_view mailboxId);
        [[nodiscard]] std::optional<DatabaseError>
        invalidateMailbox(DatabaseTransaction& transaction, std::string_view accountId,
                          std::string_view mailboxId,
                          QueryWindowCoverage coverage = QueryWindowCoverage::Stale);
        [[nodiscard]] std::variant<MailboxQueryPrefix, DatabaseError>
        contiguousPrefix(std::string_view accountId, std::string_view mailboxId,
                         std::string_view queryKey, std::string_view queryState) const;
        // Advances every prefix window from sinceQueryState to newQueryState and marks the
        // remaining windows of sinceQueryState stale. Returns false, writing nothing, when the
        // prefix no longer belongs to sinceQueryState.
        [[nodiscard]] std::variant<bool, DatabaseError>
        writeRebasedPrefix(DatabaseTransaction& transaction, std::string_view accountId,
                           std::string_view mailboxId, std::string_view queryKey,
                           std::string_view sinceQueryState, std::string_view newQueryState,
                           const RebasedMailboxPrefix& prefix, std::optional<std::size_t> total);

      private:
        DatabaseConnection& m_connection;
    };

} // namespace javelin::jmap::cache
