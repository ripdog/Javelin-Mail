#pragma once

#include "storage/sqlite/DatabaseConnection.h"

#include "jmap/cache/AccountIdentity.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

class QSqlQuery;

namespace javelin::jmap::cache
{

    struct CachedAccount
    {
        // Transitional name: accountId is the stable local/cache key, not necessarily the remote
        // JMAP account id. Consumers that need the wire id must use remoteAccountId/locator().
        std::string accountId;
        std::string connectionId;
        std::string remoteAccountId;
        std::string name;
        bool isPersonal = false;
        bool isReadOnly = false;
        bool isPrimary = false;
        bool hasMailCapability = false;
        bool mayCreateTopLevelMailbox = false;
        // RFC 8621 §1.3.1 sorts beyond receivedAt and the per-Email mailbox limit.
        std::vector<std::string> emailQuerySortOptions = {};
        std::optional<std::uint64_t> maxMailboxesPerEmail = std::nullopt;
        std::string ownerAccountId;
        bool hasSubmissionCapability = false;
        // Longest delay a scheduled send may use, absent when the account cannot schedule sends.
        std::optional<std::uint64_t> scheduledSendWindowSeconds = std::nullopt;

        [[nodiscard]] MailAccountKey key() const
        {
            return {.value = accountId};
        }

        [[nodiscard]] MailAccountLocator locator() const
        {
            return {.connectionId = connectionId, .remoteAccountId = remoteAccountId};
        }
    };

    // Reads an accounts row selecting account_id, owner_account_id, connection id, remote account
    // id, name, is_personal, is_read_only, is_primary, cap_mail,
    // mail_may_create_top_level_mailbox, cap_submission, submission_max_delayed_send,
    // submission_extensions_json and mail_capabilities_json, in that order.
    [[nodiscard]] CachedAccount readCachedAccountRow(const QSqlQuery& query);

    class AccountReader
    {
      public:
        virtual ~AccountReader() = default;

        [[nodiscard]] virtual std::variant<std::vector<CachedAccount>, DatabaseError>
        listAll() const = 0;
        [[nodiscard]] virtual std::variant<std::vector<CachedAccount>, DatabaseError>
        listOwnedBy(std::string_view ownerAccountId) const = 0;
        [[nodiscard]] virtual std::variant<std::optional<CachedAccount>, DatabaseError>
        findById(std::string_view accountId) const = 0;
        [[nodiscard]] virtual std::variant<std::optional<CachedAccount>, DatabaseError>
        findByLocator(const MailAccountLocator& locator) const;
    };

    class AccountReadRepository final : public AccountReader
    {
      public:
        explicit AccountReadRepository(ReadOnlyDatabaseConnection& connection);

        [[nodiscard]] std::variant<std::vector<CachedAccount>, DatabaseError>
        listAll() const override;
        [[nodiscard]] std::variant<std::vector<CachedAccount>, DatabaseError>
        listOwnedBy(std::string_view ownerAccountId) const override;
        [[nodiscard]] std::variant<std::optional<CachedAccount>, DatabaseError>
        findById(std::string_view accountId) const override;

      private:
        ReadOnlyDatabaseConnection& m_connection;
    };

} // namespace javelin::jmap::cache
