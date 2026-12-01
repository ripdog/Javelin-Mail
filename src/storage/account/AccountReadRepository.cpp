#include "jmap/cache/AccountReadRepository.h"

#include "jmap/api/Session.h"

#include <QSqlError>
#include <QSqlQuery>

#include <optional>

namespace javelin::jmap::cache
{

    namespace
    {

        [[nodiscard]] DatabaseError makeQueryError(const QString& operation, const QSqlQuery& query)
        {
            return DatabaseError{
                .code = DatabaseErrorCode::QueryFailed,
                .message = operation + QStringLiteral(": ") + query.lastError().text(),
            };
        }

        [[nodiscard]] std::optional<std::uint64_t>
        scheduledSendWindowSeconds(const bool hasSubmissionCapability,
                                   const std::uint64_t maxDelayedSend,
                                   const std::string_view submissionExtensionsJson)
        {
            if (!hasSubmissionCapability)
                return std::nullopt;
            const auto extensions =
                javelin::jmap::api::parseSubmissionExtensions(submissionExtensionsJson);
            if (!extensions.has_value())
                return std::nullopt;
            const auto limits = javelin::jmap::api::scheduledSendLimits({
                .maxDelayedSend = maxDelayedSend,
                .submissionExtensions = *extensions,
            });
            if (!limits.has_value())
                return std::nullopt;
            return static_cast<std::uint64_t>(limits->maxDelay.count());
        }

        [[nodiscard]] std::variant<std::vector<CachedAccount>, DatabaseError>
        readAccounts(const QSqlDatabase& database, const QString& operation,
                     const std::optional<QString>& ownerAccountId)
        {
            QSqlQuery query{database};
            if (ownerAccountId.has_value())
            {
                query.prepare(QStringLiteral(
                    "SELECT account_id, owner_account_id, "
                    "COALESCE(connection_id,owner_account_id,account_id), "
                    "COALESCE(remote_account_id,account_id), name, is_personal, is_read_only, "
                    "is_primary, cap_mail, mail_may_create_top_level_mailbox, cap_submission, "
                    "submission_max_delayed_send, submission_extensions_json, "
                    "mail_capabilities_json FROM accounts WHERE owner_account_id = "
                    ":owner_account_id ORDER BY is_primary DESC, name, account_id"));
                query.bindValue(QStringLiteral(":owner_account_id"), *ownerAccountId);
            }
            else
            {
                query.prepare(QStringLiteral(
                    "SELECT account_id, owner_account_id, "
                    "COALESCE(connection_id,owner_account_id,account_id), "
                    "COALESCE(remote_account_id,account_id), name, is_personal, is_read_only, "
                    "is_primary, cap_mail, mail_may_create_top_level_mailbox, cap_submission, "
                    "submission_max_delayed_send, submission_extensions_json, "
                    "mail_capabilities_json FROM accounts ORDER BY is_primary DESC, name, "
                    "account_id"));
            }
            if (!query.exec())
                return makeQueryError(operation, query);

            std::vector<CachedAccount> accounts;
            while (query.next())
                accounts.push_back(readCachedAccountRow(query));
            return accounts;
        }

    } // namespace

    CachedAccount readCachedAccountRow(const QSqlQuery& query)
    {
        const bool hasMailCapability = query.value(8).toInt() != 0;
        const bool mayCreateTopLevelMailbox = query.value(9).toInt() != 0;
        const auto mailCapability =
            hasMailCapability
                ? javelin::jmap::api::parseMailCapabilityDetails(
                      query.value(13).toString().toStdString(), mayCreateTopLevelMailbox)
                : std::nullopt;
        return CachedAccount{
            .accountId = query.value(0).toString().toStdString(),
            .connectionId = query.value(2).toString().toStdString(),
            .remoteAccountId = query.value(3).toString().toStdString(),
            .name = query.value(4).toString().toStdString(),
            .isPersonal = query.value(5).toInt() != 0,
            .isReadOnly = query.value(6).toInt() != 0,
            .isPrimary = query.value(7).toInt() != 0,
            .hasMailCapability = hasMailCapability,
            .mayCreateTopLevelMailbox = mayCreateTopLevelMailbox,
            .emailQuerySortOptions = mailCapability.has_value()
                                         ? mailCapability->emailQuerySortOptions
                                         : std::vector<std::string>{},
            .maxMailboxesPerEmail =
                mailCapability.has_value() ? mailCapability->maxMailboxesPerEmail : std::nullopt,
            .ownerAccountId = query.value(1).toString().toStdString(),
            .hasSubmissionCapability = query.value(10).toInt() != 0,
            .scheduledSendWindowSeconds = scheduledSendWindowSeconds(
                query.value(10).toInt() != 0, query.value(11).toULongLong(),
                query.value(12).toString().toStdString()),
        };
    }

    AccountReadRepository::AccountReadRepository(ReadOnlyDatabaseConnection& connection)
        : m_connection(connection)
    {
    }

    std::variant<std::vector<CachedAccount>, DatabaseError> AccountReadRepository::listAll() const
    {
        if (const auto error = m_connection.validate())
            return *error;
        return readAccounts(m_connection.database(), QStringLiteral("Read cached accounts"),
                            std::nullopt);
    }

    std::variant<std::vector<CachedAccount>, DatabaseError>
    AccountReadRepository::listOwnedBy(const std::string_view ownerAccountId) const
    {
        if (const auto error = m_connection.validate())
            return *error;
        return readAccounts(m_connection.database(), QStringLiteral("Read session-owned accounts"),
                            QString::fromStdString(std::string{ownerAccountId}));
    }

    std::variant<std::optional<CachedAccount>, DatabaseError>
    AccountReadRepository::findById(const std::string_view accountId) const
    {
        if (const auto error = m_connection.validate())
            return *error;

        QSqlQuery query{m_connection.database()};
        query.prepare(QStringLiteral(
            "SELECT account_id, owner_account_id, "
            "COALESCE(connection_id,owner_account_id,account_id), "
            "COALESCE(remote_account_id,account_id), name, is_personal, is_read_only, is_primary, "
            "cap_mail, mail_may_create_top_level_mailbox, cap_submission, "
            "submission_max_delayed_send, submission_extensions_json, mail_capabilities_json FROM "
            "accounts WHERE account_id = :account_id"));
        query.bindValue(QStringLiteral(":account_id"),
                        QString::fromStdString(std::string{accountId}));
        if (!query.exec())
            return makeQueryError(QStringLiteral("Read cached account"), query);
        if (!query.next())
            return std::optional<CachedAccount>{};
        return std::optional{readCachedAccountRow(query)};
    }

    std::variant<std::optional<CachedAccount>, DatabaseError>
    AccountReader::findByLocator(const MailAccountLocator& locator) const
    {
        const auto accountsResult = listAll();
        if (const auto* error = std::get_if<DatabaseError>(&accountsResult))
            return *error;
        for (const auto& account : std::get<std::vector<CachedAccount>>(accountsResult))
        {
            if (account.connectionId == locator.connectionId &&
                account.remoteAccountId == locator.remoteAccountId)
            {
                return std::optional{account};
            }
        }
        return std::optional<CachedAccount>{};
    }

} // namespace javelin::jmap::cache
