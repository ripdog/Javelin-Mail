#include "jmap/cache/MailboxWindowRepository.h"

#include "jmap/cache/MailboxWindowReadRepository.h"

#include <QSqlError>
#include <QSqlQuery>
#include <QVariant>

#include <algorithm>
#include <iterator>
#include <unordered_set>

namespace javelin::jmap::cache
{
    namespace
    {
        [[nodiscard]] DatabaseError queryError(const QString& operation, const QSqlQuery& query)
        {
            return DatabaseError{
                .code = DatabaseErrorCode::QueryFailed,
                .message = operation + QStringLiteral(": ") + query.lastError().text(),
            };
        }

        void bindKey(QSqlQuery& query, const std::string_view accountId,
                     const std::string_view queryKey, const std::size_t requestedOffset,
                     const std::size_t requestedLimit)
        {
            query.bindValue(QStringLiteral(":account_id"),
                            QString::fromStdString(std::string{accountId}));
            query.bindValue(QStringLiteral(":query_key"),
                            QString::fromStdString(std::string{queryKey}));
            query.bindValue(QStringLiteral(":requested_offset"),
                            static_cast<qulonglong>(requestedOffset));
            query.bindValue(QStringLiteral(":requested_limit"),
                            static_cast<qulonglong>(requestedLimit));
        }

        [[nodiscard]] QString coverageValue(const QueryWindowCoverage coverage)
        {
            switch (coverage)
            {
            case QueryWindowCoverage::Server:
                return QStringLiteral("server");
            case QueryWindowCoverage::LocallyProjected:
                return QStringLiteral("locally_projected");
            case QueryWindowCoverage::Stale:
                return QStringLiteral("stale");
            }
            Q_UNREACHABLE();
        }

        [[nodiscard]] QString originValue(const QueryWindowOrigin origin)
        {
            switch (origin)
            {
            case QueryWindowOrigin::ServerQuery:
                return QStringLiteral("server_query");
            case QueryWindowOrigin::OfflineMirror:
                return QStringLiteral("offline_mirror");
            }
            Q_UNREACHABLE();
        }
    } // namespace

    MailboxWindowRepository::MailboxWindowRepository(DatabaseConnection& connection)
        : m_connection(connection)
    {
    }

    std::optional<DatabaseError> MailboxWindowRepository::replace(const MailboxWindowRecord& window)
    {
        auto transactionResult = DatabaseTransaction::begin(
            m_connection, QStringLiteral("Begin mailbox-window transaction"));
        if (const auto* error = std::get_if<DatabaseError>(&transactionResult))
            return *error;
        auto transaction = std::get<DatabaseTransaction>(std::move(transactionResult));
        if (const auto error = replace(transaction, window))
            return error;
        return transaction.commit();
    }

    std::optional<DatabaseError> MailboxWindowRepository::replace(DatabaseTransaction& transaction,
                                                                  const MailboxWindowRecord& window)
    {
        if (const auto error = m_connection.validate())
            return error;
        if (!transaction.isActive() || &transaction.connection() != &m_connection)
        {
            return DatabaseError{
                .code = DatabaseErrorCode::QueryFailed,
                .message =
                    QStringLiteral("Mailbox-window replacement requires a matching transaction"),
            };
        }
        auto& database = m_connection.database();

        auto effectiveTotal = window.total;
        if (!effectiveTotal.has_value())
        {
            QSqlQuery knownTotal{database};
            knownTotal.prepare(QStringLiteral(
                "SELECT total FROM mailbox_query_windows WHERE account_id=:account_id AND "
                "mailbox_id=:mailbox_id AND query_key=:query_key AND query_state=:query_state "
                "AND coverage='server' AND materialization='complete' AND total IS NOT NULL "
                "ORDER BY requested_offset LIMIT 1"));
            knownTotal.bindValue(QStringLiteral(":account_id"),
                                 QString::fromStdString(window.accountId));
            knownTotal.bindValue(QStringLiteral(":mailbox_id"),
                                 QString::fromStdString(window.mailboxId));
            knownTotal.bindValue(QStringLiteral(":query_key"),
                                 QString::fromStdString(window.queryKey));
            knownTotal.bindValue(QStringLiteral(":query_state"),
                                 QString::fromStdString(window.queryState));
            if (!knownTotal.exec())
            {
                const auto error =
                    queryError(QStringLiteral("Read known mailbox query total"), knownTotal);
                database.rollback();
                return error;
            }
            if (knownTotal.next())
                effectiveTotal = static_cast<std::size_t>(knownTotal.value(0).toULongLong());
        }

        QSqlQuery offlineScope{database};
        offlineScope.prepare(
            QStringLiteral("SELECT 1 FROM offline_mailbox_scopes WHERE account_id=:account_id AND "
                           "mailbox_id=:mailbox_id AND desired=1"));
        offlineScope.bindValue(QStringLiteral(":account_id"),
                               QString::fromStdString(window.accountId));
        offlineScope.bindValue(QStringLiteral(":mailbox_id"),
                               QString::fromStdString(window.mailboxId));
        if (!offlineScope.exec())
        {
            const auto error =
                queryError(QStringLiteral("Inspect offline mailbox scope"), offlineScope);
            database.rollback();
            return error;
        }
        const bool retainAllWindows = offlineScope.next();
        offlineScope.finish();

        QSqlQuery staleWindows{database};
        staleWindows.prepare(
            QStringLiteral(
                "%1 mailbox_query_windows %2 WHERE account_id=:account_id AND "
                "mailbox_id=:mailbox_id AND query_key=:query_key AND query_state<>:query_state")
                .arg(retainAllWindows ? QStringLiteral("UPDATE") : QStringLiteral("DELETE FROM"),
                     retainAllWindows
                         ? QStringLiteral("SET coverage='stale',materialization='partial'")
                         : QString{}));
        staleWindows.bindValue(QStringLiteral(":account_id"),
                               QString::fromStdString(window.accountId));
        staleWindows.bindValue(QStringLiteral(":mailbox_id"),
                               QString::fromStdString(window.mailboxId));
        staleWindows.bindValue(QStringLiteral(":query_key"),
                               QString::fromStdString(window.queryKey));
        staleWindows.bindValue(QStringLiteral(":query_state"),
                               QString::fromStdString(window.queryState));
        if (!staleWindows.exec())
        {
            const auto error =
                queryError(QStringLiteral("Invalidate stale mailbox windows"), staleWindows);
            database.rollback();
            return error;
        }

        QSqlQuery replaceWindow{database};
        replaceWindow.prepare(QStringLiteral(
            "INSERT INTO mailbox_query_windows "
            "(account_id,mailbox_id,query_key,requested_offset,requested_limit,position,"
            "returned_limit,total,query_state,coverage,materialization,origin,updated_at) VALUES "
            "(:account_id,:mailbox_id,:query_key,:requested_offset,:requested_limit,:position,"
            ":returned_limit,:total,:query_state,'server','complete',:origin,CURRENT_TIMESTAMP) "
            "ON CONFLICT(account_id,query_key,requested_offset,requested_limit) DO UPDATE SET "
            "mailbox_id=excluded.mailbox_id,position=excluded.position,"
            "returned_limit=excluded.returned_limit,total=excluded.total,"
            "query_state=excluded.query_state,coverage='server',materialization='complete',"
            "origin=excluded.origin,updated_at=CURRENT_TIMESTAMP"));
        bindKey(replaceWindow, window.accountId, window.queryKey, window.requestedOffset,
                window.requestedLimit);
        replaceWindow.bindValue(QStringLiteral(":mailbox_id"),
                                QString::fromStdString(window.mailboxId));
        replaceWindow.bindValue(QStringLiteral(":position"),
                                static_cast<qulonglong>(window.position));
        replaceWindow.bindValue(QStringLiteral(":returned_limit"),
                                static_cast<qulonglong>(window.returnedLimit));
        replaceWindow.bindValue(QStringLiteral(":total"),
                                effectiveTotal.has_value()
                                    ? QVariant{static_cast<qulonglong>(*effectiveTotal)}
                                    : QVariant{});
        replaceWindow.bindValue(QStringLiteral(":query_state"),
                                QString::fromStdString(window.queryState));
        replaceWindow.bindValue(QStringLiteral(":origin"), originValue(window.origin));
        if (!replaceWindow.exec())
        {
            const auto error = queryError(QStringLiteral("Replace mailbox window"), replaceWindow);
            database.rollback();
            return error;
        }

        QSqlQuery deleteItems{database};
        deleteItems.prepare(QStringLiteral(
            "DELETE FROM mailbox_query_window_items WHERE account_id=:account_id AND "
            "query_key=:query_key AND requested_offset=:requested_offset AND "
            "requested_limit=:requested_limit"));
        bindKey(deleteItems, window.accountId, window.queryKey, window.requestedOffset,
                window.requestedLimit);
        if (!deleteItems.exec())
        {
            const auto error =
                queryError(QStringLiteral("Delete mailbox-window items"), deleteItems);
            database.rollback();
            return error;
        }

        QSqlQuery insertItem{database};
        insertItem.prepare(QStringLiteral(
            "INSERT INTO mailbox_query_window_items "
            "(account_id,query_key,requested_offset,requested_limit,position,email_id) VALUES "
            "(:account_id,:query_key,:requested_offset,:requested_limit,:position,:email_id)"));
        for (std::size_t position = 0; position < window.emailIds.size(); ++position)
        {
            bindKey(insertItem, window.accountId, window.queryKey, window.requestedOffset,
                    window.requestedLimit);
            insertItem.bindValue(QStringLiteral(":position"), static_cast<qulonglong>(position));
            insertItem.bindValue(QStringLiteral(":email_id"),
                                 QString::fromStdString(window.emailIds[position]));
            if (!insertItem.exec())
            {
                const auto error =
                    queryError(QStringLiteral("Insert mailbox-window item"), insertItem);
                database.rollback();
                return error;
            }
        }

        if (!retainAllWindows)
        {
            QSqlQuery evictWindows{database};
            evictWindows.prepare(QStringLiteral(
                "DELETE FROM mailbox_query_windows WHERE (account_id,query_key,requested_offset,"
                "requested_limit) IN (SELECT account_id,query_key,requested_offset,"
                "requested_limit FROM mailbox_query_windows WHERE account_id=:account_id AND "
                "query_key=:query_key ORDER BY updated_at DESC,requested_offset DESC LIMIT -1 "
                "OFFSET 12)"));
            evictWindows.bindValue(QStringLiteral(":account_id"),
                                   QString::fromStdString(window.accountId));
            evictWindows.bindValue(QStringLiteral(":query_key"),
                                   QString::fromStdString(window.queryKey));
            if (!evictWindows.exec())
            {
                const auto error =
                    queryError(QStringLiteral("Evict old mailbox windows"), evictWindows);
                database.rollback();
                return error;
            }
        }

        return std::nullopt;
    }

    MailboxWindowResult MailboxWindowRepository::find(const std::string_view accountId,
                                                      const std::string_view queryKey,
                                                      const std::size_t requestedOffset,
                                                      const std::size_t requestedLimit) const
    {
        return MailboxWindowReadRepository{m_connection}.find(accountId, queryKey, requestedOffset,
                                                              requestedLimit);
    }

    std::variant<std::vector<std::string>, DatabaseError>
    MailboxWindowRepository::mailboxIdsContainingEmail(const std::string_view accountId,
                                                       const std::string_view emailId) const
    {
        if (const auto error = m_connection.validate())
            return *error;
        QSqlQuery query{m_connection.database()};
        query.prepare(QStringLiteral(
            "SELECT DISTINCT w.mailbox_id FROM mailbox_query_window_items i INNER JOIN "
            "mailbox_query_windows w ON w.account_id=i.account_id AND w.query_key=i.query_key "
            "AND w.requested_offset=i.requested_offset AND "
            "w.requested_limit=i.requested_limit WHERE i.account_id=:account_id AND "
            "i.email_id=:email_id ORDER BY w.mailbox_id"));
        query.bindValue(QStringLiteral(":account_id"),
                        QString::fromStdString(std::string{accountId}));
        query.bindValue(QStringLiteral(":email_id"), QString::fromStdString(std::string{emailId}));
        if (!query.exec())
            return queryError(QStringLiteral("Read mailboxes containing window Email"), query);
        std::vector<std::string> mailboxIds;
        while (query.next())
            mailboxIds.push_back(query.value(0).toString().toStdString());
        return mailboxIds;
    }

    std::optional<DatabaseError>
    MailboxWindowRepository::invalidateMailbox(const std::string_view accountId,
                                               const std::string_view mailboxId)
    {
        if (const auto error = m_connection.validate())
            return error;
        auto transactionResult =
            DatabaseTransaction::begin(m_connection, QStringLiteral("Invalidate mailbox windows"));
        if (const auto* error = std::get_if<DatabaseError>(&transactionResult))
            return *error;
        auto transaction = std::get<DatabaseTransaction>(std::move(transactionResult));
        if (const auto error = invalidateMailbox(transaction, accountId, mailboxId))
            return error;
        return transaction.commit();
    }

    std::optional<DatabaseError> MailboxWindowRepository::invalidateMailbox(
        DatabaseTransaction& transaction, const std::string_view accountId,
        const std::string_view mailboxId, const QueryWindowCoverage coverage)
    {
        if (!transaction.isActive() || &transaction.connection() != &m_connection)
        {
            return DatabaseError{
                .code = DatabaseErrorCode::QueryFailed,
                .message = QStringLiteral(
                    "Mailbox-window invalidation requires an active matching transaction"),
            };
        }
        QSqlQuery query{m_connection.database()};
        if (coverage == QueryWindowCoverage::LocallyProjected)
        {
            query.prepare(QStringLiteral(
                "UPDATE mailbox_query_windows SET coverage=CASE WHEN coverage='stale' THEN "
                "'stale' ELSE :coverage END,materialization=CASE WHEN coverage='stale' THEN "
                "'partial' ELSE 'complete' END "
                "WHERE account_id=:account_id "
                "AND mailbox_id=:mailbox_id"));
        }
        else
        {
            query.prepare(QStringLiteral(
                "UPDATE mailbox_query_windows SET coverage=:coverage,materialization='partial' "
                "WHERE account_id=:account_id "
                "AND mailbox_id=:mailbox_id"));
        }
        query.bindValue(QStringLiteral(":coverage"), coverageValue(coverage));
        query.bindValue(QStringLiteral(":account_id"),
                        QString::fromStdString(std::string{accountId}));
        query.bindValue(QStringLiteral(":mailbox_id"),
                        QString::fromStdString(std::string{mailboxId}));
        if (!query.exec())
            return queryError(QStringLiteral("Invalidate mailbox windows"), query);
        return std::nullopt;
    }

    std::variant<MailboxQueryPrefix, DatabaseError> MailboxWindowRepository::contiguousPrefix(
        const std::string_view accountId, const std::string_view mailboxId,
        const std::string_view queryKey, const std::string_view queryState) const
    {
        if (const auto error = m_connection.validate())
            return *error;
        QSqlQuery query{m_connection.database()};
        query.prepare(QStringLiteral(
            "SELECT w.requested_offset,w.requested_limit,i.email_id FROM mailbox_query_windows w "
            "LEFT JOIN mailbox_query_window_items i ON i.account_id=w.account_id AND "
            "i.query_key=w.query_key AND i.requested_offset=w.requested_offset AND "
            "i.requested_limit=w.requested_limit WHERE w.account_id=:account AND "
            "w.mailbox_id=:mailbox AND w.query_key=:query_key AND w.query_state=:query_state "
            "AND w.origin='server_query' "
            "ORDER BY w.requested_offset,w.requested_limit DESC,i.position"));
        query.bindValue(QStringLiteral(":account"), QString::fromStdString(std::string{accountId}));
        query.bindValue(QStringLiteral(":mailbox"), QString::fromStdString(std::string{mailboxId}));
        query.bindValue(QStringLiteral(":query_key"),
                        QString::fromStdString(std::string{queryKey}));
        query.bindValue(QStringLiteral(":query_state"),
                        QString::fromStdString(std::string{queryState}));
        if (!query.exec())
            return queryError(QStringLiteral("Read mailbox query prefix"), query);

        struct StoredWindow
        {
            MailboxQueryPrefixWindow window;
            std::vector<std::string> emailIds;
        };
        std::vector<StoredWindow> stored;
        while (query.next())
        {
            const MailboxQueryPrefixWindow window{
                .offset = static_cast<std::size_t>(query.value(0).toULongLong()),
                .limit = static_cast<std::size_t>(query.value(1).toULongLong()),
            };
            if (stored.empty() || stored.back().window.offset != window.offset ||
                stored.back().window.limit != window.limit)
                stored.push_back({.window = window, .emailIds = {}});
            if (!query.value(2).isNull())
                stored.back().emailIds.push_back(query.value(2).toString().toStdString());
        }

        MailboxQueryPrefix prefix;
        for (auto& candidate : stored)
        {
            const auto coveredEnd = prefix.emailIds.size();
            // A narrower window at an already covered offset is not part of the run.
            if (candidate.window.offset < coveredEnd)
                continue;
            if (candidate.window.offset > coveredEnd || candidate.window.limit == 0 ||
                candidate.emailIds.size() > candidate.window.limit)
                break;
            const bool full = candidate.emailIds.size() == candidate.window.limit;
            prefix.windows.push_back(candidate.window);
            prefix.emailIds.insert(prefix.emailIds.end(),
                                   std::make_move_iterator(candidate.emailIds.begin()),
                                   std::make_move_iterator(candidate.emailIds.end()));
            if (!full)
                break;
        }
        return prefix;
    }

    RebasedMailboxPrefix rebaseMailboxQueryPrefix(const MailboxQueryPrefix& prefix,
                                                  std::vector<MailboxWindowAddition> additions,
                                                  const std::span<const std::string> removals,
                                                  const std::optional<std::size_t> total)
    {
        RebasedMailboxPrefix rebased;
        if (prefix.windows.empty())
            return rebased;
        const auto capacity = prefix.windows.back().offset + prefix.windows.back().limit;

        auto ids = prefix.emailIds;
        const std::unordered_set<std::string> removed(removals.begin(), removals.end());
        std::erase_if(ids, [&removed](const auto& id) { return removed.contains(id); });
        std::ranges::stable_sort(additions, {}, &MailboxWindowAddition::index);
        for (const auto& addition : additions)
        {
            std::erase(ids, addition.emailId);
            if (addition.index <= ids.size() && addition.index < capacity)
                ids.insert(ids.begin() + static_cast<std::ptrdiff_t>(addition.index),
                           addition.emailId);
        }
        if (ids.size() > capacity)
            ids.resize(capacity);
        if (total.has_value() && ids.size() > *total)
            ids.resize(*total);

        const std::unordered_set<std::string> retained(ids.begin(), ids.end());
        for (const auto& addition : additions)
        {
            if (retained.contains(addition.emailId) &&
                std::ranges::find(rebased.insertedEmailIds, addition.emailId) ==
                    rebased.insertedEmailIds.end())
                rebased.insertedEmailIds.push_back(addition.emailId);
        }

        for (const auto& window : prefix.windows)
        {
            const auto begin = std::min(ids.size(), window.offset);
            const auto end = std::min(ids.size(), window.offset + window.limit);
            const auto count = end - begin;
            rebased.windows.push_back({
                .offset = window.offset,
                .limit = window.limit,
                .emailIds = {ids.begin() + static_cast<std::ptrdiff_t>(begin),
                             ids.begin() + static_cast<std::ptrdiff_t>(end)},
                .authoritative =
                    count == window.limit || (total.has_value() && window.offset + count >= *total),
            });
        }
        return rebased;
    }

    std::variant<bool, DatabaseError> MailboxWindowRepository::writeRebasedPrefix(
        DatabaseTransaction& transaction, const std::string_view accountId,
        const std::string_view mailboxId, const std::string_view queryKey,
        const std::string_view sinceQueryState, const std::string_view newQueryState,
        const RebasedMailboxPrefix& prefix, const std::optional<std::size_t> total)
    {
        if (!transaction.isActive() || &transaction.connection() != &m_connection)
        {
            return DatabaseError{
                .code = DatabaseErrorCode::QueryFailed,
                .message = QStringLiteral(
                    "Mailbox-window rebasing requires an active matching transaction"),
            };
        }
        if (prefix.windows.empty())
            return false;

        const auto bindWindow = [&](QSqlQuery& query, const RebasedMailboxWindow& window)
        {
            query.bindValue(QStringLiteral(":account"),
                            QString::fromStdString(std::string{accountId}));
            query.bindValue(QStringLiteral(":query_key"),
                            QString::fromStdString(std::string{queryKey}));
            query.bindValue(QStringLiteral(":offset"), static_cast<qulonglong>(window.offset));
            query.bindValue(QStringLiteral(":limit"), static_cast<qulonglong>(window.limit));
        };

        QSqlQuery current{m_connection.database()};
        current.prepare(QStringLiteral(
            "SELECT 1 FROM mailbox_query_windows WHERE account_id=:account AND "
            "query_key=:query_key AND requested_offset=:offset AND requested_limit=:limit AND "
            "mailbox_id=:mailbox AND query_state=:old_state AND origin='server_query'"));
        for (const auto& window : prefix.windows)
        {
            bindWindow(current, window);
            current.bindValue(QStringLiteral(":mailbox"),
                              QString::fromStdString(std::string{mailboxId}));
            current.bindValue(QStringLiteral(":old_state"),
                              QString::fromStdString(std::string{sinceQueryState}));
            if (!current.exec())
                return queryError(QStringLiteral("Verify mailbox prefix window state"), current);
            const bool belongsToState = current.next();
            current.finish();
            if (!belongsToState)
                return false;
        }

        QSqlQuery updateWindow{m_connection.database()};
        updateWindow.prepare(QStringLiteral(
            "UPDATE mailbox_query_windows SET query_state=:new_state,total=:total,"
            "returned_limit=:returned_limit,coverage=:coverage,"
            "materialization=:materialization,updated_at=CURRENT_TIMESTAMP "
            "WHERE account_id=:account AND query_key=:query_key AND requested_offset=:offset AND "
            "requested_limit=:limit"));
        QSqlQuery deleteItems{m_connection.database()};
        deleteItems.prepare(QStringLiteral(
            "DELETE FROM mailbox_query_window_items WHERE account_id=:account AND "
            "query_key=:query_key AND requested_offset=:offset AND requested_limit=:limit"));
        QSqlQuery insertItem{m_connection.database()};
        insertItem.prepare(QStringLiteral(
            "INSERT INTO mailbox_query_window_items(account_id,query_key,requested_offset,"
            "requested_limit,position,email_id) VALUES(:account,:query_key,:offset,:limit,"
            ":position,:email_id)"));
        for (const auto& window : prefix.windows)
        {
            bindWindow(updateWindow, window);
            updateWindow.bindValue(QStringLiteral(":new_state"),
                                   QString::fromStdString(std::string{newQueryState}));
            updateWindow.bindValue(QStringLiteral(":total"),
                                   total.has_value() ? QVariant{static_cast<qulonglong>(*total)}
                                                     : QVariant{});
            updateWindow.bindValue(QStringLiteral(":returned_limit"),
                                   static_cast<qulonglong>(window.emailIds.size()));
            updateWindow.bindValue(QStringLiteral(":coverage"),
                                   coverageValue(window.authoritative
                                                     ? QueryWindowCoverage::Server
                                                     : QueryWindowCoverage::Stale));
            updateWindow.bindValue(QStringLiteral(":materialization"),
                                   window.authoritative ? QStringLiteral("complete")
                                                        : QStringLiteral("partial"));
            if (!updateWindow.exec())
                return queryError(QStringLiteral("Rebase mailbox prefix window"), updateWindow);
            bindWindow(deleteItems, window);
            if (!deleteItems.exec())
                return queryError(QStringLiteral("Clear rebased mailbox prefix items"),
                                  deleteItems);
            for (std::size_t position = 0; position < window.emailIds.size(); ++position)
            {
                bindWindow(insertItem, window);
                insertItem.bindValue(QStringLiteral(":position"),
                                     static_cast<qulonglong>(position));
                insertItem.bindValue(QStringLiteral(":email_id"),
                                     QString::fromStdString(window.emailIds[position]));
                if (!insertItem.exec())
                    return queryError(QStringLiteral("Write rebased mailbox prefix item"),
                                      insertItem);
            }
        }

        // Windows of the old state outside the contiguous prefix cannot be rebased exactly.
        QSqlQuery invalidateSparse{m_connection.database()};
        invalidateSparse.prepare(QStringLiteral(
            "UPDATE mailbox_query_windows SET coverage='stale',materialization='partial' "
            "WHERE account_id=:account AND mailbox_id=:mailbox AND query_key=:query_key AND "
            "query_state=:old_state"));
        invalidateSparse.bindValue(QStringLiteral(":account"),
                                   QString::fromStdString(std::string{accountId}));
        invalidateSparse.bindValue(QStringLiteral(":mailbox"),
                                   QString::fromStdString(std::string{mailboxId}));
        invalidateSparse.bindValue(QStringLiteral(":query_key"),
                                   QString::fromStdString(std::string{queryKey}));
        invalidateSparse.bindValue(QStringLiteral(":old_state"),
                                   QString::fromStdString(std::string{sinceQueryState}));
        if (!invalidateSparse.exec())
            return queryError(QStringLiteral("Invalidate sparse mailbox windows"),
                              invalidateSparse);
        return true;
    }

} // namespace javelin::jmap::cache
