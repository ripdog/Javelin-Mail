#include "jmap/cache/SubmissionRepository.h"

#include <QSqlError>
#include <QSqlQuery>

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

        [[nodiscard]] QString undoStatusValue(const SubmissionUndoStatus status)
        {
            switch (status)
            {
            case SubmissionUndoStatus::Pending:
                return QStringLiteral("pending");
            case SubmissionUndoStatus::Final:
                return QStringLiteral("final");
            case SubmissionUndoStatus::Canceled:
                return QStringLiteral("canceled");
            }
            return {};
        }

        [[nodiscard]] std::optional<SubmissionUndoStatus> undoStatusFromValue(const QString& value)
        {
            if (value == QStringLiteral("pending"))
                return SubmissionUndoStatus::Pending;
            if (value == QStringLiteral("final"))
                return SubmissionUndoStatus::Final;
            if (value == QStringLiteral("canceled"))
                return SubmissionUndoStatus::Canceled;
            return std::nullopt;
        }

        [[nodiscard]] QVariant optionalText(const std::optional<std::string>& value)
        {
            return value.has_value() ? QVariant{QString::fromStdString(*value)} : QVariant{};
        }

        [[nodiscard]] std::optional<std::string> optionalText(const QVariant& value)
        {
            if (value.isNull())
                return std::nullopt;
            return value.toString().toStdString();
        }

    } // namespace

    SubmissionRepository::SubmissionRepository(DatabaseConnection& connection)
        : m_connection(connection)
    {
    }

    std::optional<DatabaseError>
    SubmissionRepository::validateTransaction(const DatabaseTransaction& transaction) const
    {
        if (const auto error = m_connection.validate())
            return error;
        if (!transaction.isActive() || &transaction.connection() != &m_connection)
            return DatabaseError{
                .code = DatabaseErrorCode::QueryFailed,
                .message = QStringLiteral("Submission update requires a matching transaction"),
            };
        return std::nullopt;
    }

    std::optional<DatabaseError> SubmissionRepository::upsert(DatabaseTransaction& transaction,
                                                              const SubmissionRecord& record)
    {
        if (const auto error = validateTransaction(transaction))
            return error;
        QSqlQuery query{m_connection.database()};
        query.prepare(QStringLiteral(
            "INSERT INTO submissions ("
            "account_id, submission_id, email_id, thread_id, identity_id, send_at, envelope_json, "
            "undo_status, delivery_status, state"
            ") VALUES ("
            ":account_id, :submission_id, :email_id, :thread_id, :identity_id, :send_at, '{}', "
            ":undo_status, :delivery_status, NULL"
            ") ON CONFLICT(account_id, submission_id) DO UPDATE SET "
            "email_id = excluded.email_id, "
            "thread_id = excluded.thread_id, "
            "identity_id = excluded.identity_id, "
            "send_at = excluded.send_at, "
            "undo_status = excluded.undo_status, "
            "delivery_status = excluded.delivery_status"));
        query.bindValue(QStringLiteral(":account_id"), QString::fromStdString(record.accountId));
        query.bindValue(QStringLiteral(":submission_id"),
                        QString::fromStdString(record.submissionId));
        query.bindValue(QStringLiteral(":email_id"), QString::fromStdString(record.emailId));
        query.bindValue(QStringLiteral(":thread_id"), optionalText(record.threadId));
        query.bindValue(QStringLiteral(":identity_id"), optionalText(record.identityId));
        query.bindValue(QStringLiteral(":send_at"), optionalText(record.sendAt));
        query.bindValue(QStringLiteral(":undo_status"),
                        record.undoStatus.has_value()
                            ? QVariant{undoStatusValue(*record.undoStatus)}
                            : QVariant{});
        query.bindValue(QStringLiteral(":delivery_status"),
                        record.deliveryStatusJson.has_value() ? QVariant{*record.deliveryStatusJson}
                                                              : QVariant{});
        if (!query.exec())
        {
            return makeQueryError(QStringLiteral("Upsert submission"), query);
        }

        return std::nullopt;
    }

    std::optional<DatabaseError>
    SubmissionRepository::replacePending(DatabaseTransaction& transaction,
                                         const std::string_view accountId,
                                         const std::span<const SubmissionRecord> pending)
    {
        if (const auto error = validateTransaction(transaction))
            return error;
        // A row with no recorded undoStatus was written by a send before its status was known;
        // the authoritative pending set settles it as well.
        QSqlQuery remove{m_connection.database()};
        remove.prepare(QStringLiteral("DELETE FROM submissions WHERE account_id=:account_id AND "
                                      "(undo_status='pending' OR undo_status IS NULL)"));
        remove.bindValue(QStringLiteral(":account_id"),
                         QString::fromStdString(std::string{accountId}));
        if (!remove.exec())
            return makeQueryError(QStringLiteral("Clear pending submissions"), remove);
        for (const auto& record : pending)
        {
            if (record.accountId != accountId ||
                record.undoStatus != std::optional{SubmissionUndoStatus::Pending})
                return DatabaseError{
                    .code = DatabaseErrorCode::QueryFailed,
                    .message = QStringLiteral(
                        "A pending submission snapshot contained a non-pending submission"),
                };
            if (const auto error = upsert(transaction, record))
                return error;
        }
        return std::nullopt;
    }

    std::optional<DatabaseError> SubmissionRepository::setUndoStatus(
        DatabaseTransaction& transaction, const std::string_view accountId,
        const std::string_view submissionId, const SubmissionUndoStatus undoStatus)
    {
        if (const auto error = validateTransaction(transaction))
            return error;
        QSqlQuery query{m_connection.database()};
        query.prepare(QStringLiteral("UPDATE submissions SET undo_status=:undo_status WHERE "
                                     "account_id=:account_id AND submission_id=:submission_id"));
        query.bindValue(QStringLiteral(":undo_status"), undoStatusValue(undoStatus));
        query.bindValue(QStringLiteral(":account_id"),
                        QString::fromStdString(std::string{accountId}));
        query.bindValue(QStringLiteral(":submission_id"),
                        QString::fromStdString(std::string{submissionId}));
        if (!query.exec())
            return makeQueryError(QStringLiteral("Update submission undo status"), query);
        return std::nullopt;
    }

    std::variant<std::optional<SubmissionRecord>, DatabaseError>
    SubmissionRepository::find(const std::string_view accountId,
                               const std::string_view submissionId) const
    {
        if (const auto error = m_connection.validate())
            return *error;
        QSqlQuery query{m_connection.database()};
        query.prepare(QStringLiteral(
            "SELECT email_id,thread_id,identity_id,send_at,undo_status,delivery_status FROM "
            "submissions WHERE account_id=:account_id AND submission_id=:submission_id"));
        query.bindValue(QStringLiteral(":account_id"),
                        QString::fromStdString(std::string{accountId}));
        query.bindValue(QStringLiteral(":submission_id"),
                        QString::fromStdString(std::string{submissionId}));
        if (!query.exec())
            return makeQueryError(QStringLiteral("Read submission"), query);
        if (!query.next())
            return std::optional<SubmissionRecord>{};
        std::optional<SubmissionUndoStatus> undoStatus;
        if (!query.value(4).isNull())
        {
            undoStatus = undoStatusFromValue(query.value(4).toString());
            if (!undoStatus.has_value())
                return DatabaseError{
                    .code = DatabaseErrorCode::QueryFailed,
                    .message = QStringLiteral("Cached submission %1 has an invalid undo status")
                                   .arg(QString::fromStdString(std::string{submissionId})),
                };
        }
        return std::optional<SubmissionRecord>{SubmissionRecord{
            .accountId = std::string{accountId},
            .submissionId = std::string{submissionId},
            .emailId = query.value(0).toString().toStdString(),
            .threadId = optionalText(query.value(1)),
            .identityId = optionalText(query.value(2)),
            .sendAt = optionalText(query.value(3)),
            .undoStatus = undoStatus,
            .deliveryStatusJson = query.value(5).isNull()
                                      ? std::nullopt
                                      : std::optional<QString>{query.value(5).toString()},
        }};
    }

} // namespace javelin::jmap::cache
