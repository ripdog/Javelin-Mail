#include "jmap/cache/ScheduledSendReadRepository.h"

#include <glaze/glaze.hpp>

#include <QSqlError>
#include <QSqlQuery>

#include <algorithm>

namespace javelin::jmap::cache
{
    namespace
    {
        // A pending submission is scheduled unless a cancellation still projects over it.
        constexpr auto scheduledSubmissionCondition =
            "s.undo_status='pending' AND s.send_at IS NOT NULL AND NOT EXISTS(SELECT 1 FROM "
            "mutation_journal m WHERE m.account_id=s.account_id AND "
            "m.data_type='EmailSubmission' AND m.mutation_kind='email_submission_cancel' AND "
            "m.object_id=s.submission_id AND m.status IN "
            "('pending','in_flight','accepted','unknown'))";
    } // namespace

    ScheduledSendReadRepository::ScheduledSendReadRepository(DatabaseReadView connection)
        : m_connection(connection)
    {
    }

    std::variant<std::unordered_map<std::string, ScheduledSend>, DatabaseError>
    ScheduledSendReadRepository::findForEmails(const std::string_view accountId,
                                               const std::vector<std::string>& emailIds) const
    {
        if (const auto error = m_connection.validate())
            return *error;
        std::unordered_map<std::string, ScheduledSend> scheduled;
        if (emailIds.empty())
            return scheduled;

        std::string emailIdsJson;
        if (const auto writeError = glz::write_json(emailIds, emailIdsJson))
        {
            Q_UNUSED(writeError);
            return DatabaseError{
                .code = DatabaseErrorCode::QueryFailed,
                .message =
                    QStringLiteral("Serialize message ids for scheduled send lookup failed."),
            };
        }

        QSqlQuery query{m_connection.database()};
        query.prepare(QStringLiteral("WITH requested AS MATERIALIZED (SELECT value AS email_id "
                                     "FROM json_each(:email_ids)) "
                                     "SELECT s.email_id,s.submission_id,s.send_at FROM requested r "
                                     "JOIN submissions s ON s.account_id=:account_id AND "
                                     "s.email_id=r.email_id WHERE %1 "
                                     "ORDER BY s.send_at,s.submission_id")
                          .arg(QLatin1StringView{scheduledSubmissionCondition}));
        query.bindValue(QStringLiteral(":account_id"),
                        QString::fromStdString(std::string{accountId}));
        query.bindValue(QStringLiteral(":email_ids"), QString::fromStdString(emailIdsJson));
        if (!query.exec())
            return databaseError(QStringLiteral("Load scheduled sends"), query.lastError());
        while (query.next())
        {
            // An Email with several pending submissions is shown with its earliest release.
            scheduled.try_emplace(query.value(0).toString().toStdString(),
                                  ScheduledSend{
                                      .submissionId = query.value(1).toString().toStdString(),
                                      .sendAt = query.value(2).toString().toStdString(),
                                  });
        }
        return scheduled;
    }

    std::variant<std::optional<ScheduledSend>, DatabaseError>
    ScheduledSendReadRepository::findForEmail(const std::string_view accountId,
                                              const std::string_view emailId) const
    {
        auto result = findForEmails(accountId, {std::string{emailId}});
        if (auto* error = std::get_if<DatabaseError>(&result))
            return std::move(*error);
        auto& scheduled = std::get<std::unordered_map<std::string, ScheduledSend>>(result);
        if (scheduled.empty())
            return std::optional<ScheduledSend>{};
        return std::optional<ScheduledSend>{std::move(scheduled.begin()->second)};
    }

    std::variant<std::vector<std::string>, DatabaseError>
    ScheduledSendReadRepository::listScheduledEmailIds(const std::string_view accountId) const
    {
        if (const auto error = m_connection.validate())
            return *error;

        QSqlQuery query{m_connection.database()};
        query.prepare(QStringLiteral("SELECT s.email_id FROM submissions s WHERE "
                                     "s.account_id=:account_id AND %1 GROUP BY s.email_id "
                                     "ORDER BY MIN(s.send_at),s.email_id")
                          .arg(QLatin1StringView{scheduledSubmissionCondition}));
        query.bindValue(QStringLiteral(":account_id"),
                        QString::fromStdString(std::string{accountId}));
        if (!query.exec())
            return databaseError(QStringLiteral("List scheduled sends"), query.lastError());
        std::vector<std::string> emailIds;
        while (query.next())
            emailIds.push_back(query.value(0).toString().toStdString());
        return emailIds;
    }
} // namespace javelin::jmap::cache
