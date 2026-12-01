#pragma once

#include "jmap/cache/MessageListReadTypes.h"
#include "storage/sqlite/DatabaseConnection.h"

#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <variant>
#include <vector>

namespace javelin::jmap::cache
{
    // Reads the account's pending (scheduled) EmailSubmissions. A submission whose cancellation
    // is pending, in flight, accepted, or unknown is projected as no longer scheduled.
    class ScheduledSendReadRepository final
    {
      public:
        explicit ScheduledSendReadRepository(DatabaseReadView connection);

        [[nodiscard]]
        std::variant<std::unordered_map<std::string, ScheduledSend>, DatabaseError>
        findForEmails(std::string_view accountId, const std::vector<std::string>& emailIds) const;
        [[nodiscard]] std::variant<std::optional<ScheduledSend>, DatabaseError>
        findForEmail(std::string_view accountId, std::string_view emailId) const;
        // The Emails with a scheduled send, earliest release first.
        [[nodiscard]] std::variant<std::vector<std::string>, DatabaseError>
        listScheduledEmailIds(std::string_view accountId) const;

      private:
        DatabaseReadView m_connection;
    };
} // namespace javelin::jmap::cache
