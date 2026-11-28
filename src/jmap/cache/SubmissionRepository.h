#pragma once

#include "storage/sqlite/DatabaseConnection.h"

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>

namespace javelin::jmap::cache
{

    // RFC 8621 §7 EmailSubmission.undoStatus.
    enum class SubmissionUndoStatus
    {
        Pending,
        Final,
        Canceled,
    };

    struct SubmissionRecord
    {
        std::string accountId;
        std::string submissionId;
        std::string emailId;
        std::optional<std::string> threadId;
        std::optional<std::string> identityId = std::nullopt;
        // UTCDate at which the server releases, or released, the message for delivery.
        std::optional<std::string> sendAt = std::nullopt;
        std::optional<SubmissionUndoStatus> undoStatus;
        std::optional<QString> deliveryStatusJson;

        bool operator==(const SubmissionRecord&) const = default;
    };

    class SubmissionRepository
    {
      public:
        explicit SubmissionRepository(DatabaseConnection& connection);

        [[nodiscard]] std::optional<DatabaseError> upsert(DatabaseTransaction& transaction,
                                                          const SubmissionRecord& record);
        // Replaces every cached pending submission of the account with the server's complete
        // pending set. Submissions that are no longer pending leave the scheduled list.
        [[nodiscard]] std::optional<DatabaseError>
        replacePending(DatabaseTransaction& transaction, std::string_view accountId,
                       std::span<const SubmissionRecord> pending);
        [[nodiscard]] std::optional<DatabaseError> setUndoStatus(DatabaseTransaction& transaction,
                                                                 std::string_view accountId,
                                                                 std::string_view submissionId,
                                                                 SubmissionUndoStatus undoStatus);
        [[nodiscard]] std::variant<std::optional<SubmissionRecord>, DatabaseError>
        find(std::string_view accountId, std::string_view submissionId) const;

      private:
        [[nodiscard]] std::optional<DatabaseError>
        validateTransaction(const DatabaseTransaction& transaction) const;

        DatabaseConnection& m_connection;
    };

} // namespace javelin::jmap::cache
