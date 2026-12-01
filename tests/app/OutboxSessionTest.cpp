#include "app/OutboxSession.h"
#include "app/MailApplicationEventsPorts.h"
#include "jmap/cache/EmailRepository.h"
#include "jmap/cache/MailboxRepository.h"
#include "jmap/cache/SubmissionRepository.h"
#include "storage/sqlite/DatabaseConnection.h"

#include <QCoroFuture>

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QPromise>
#include <QSqlQuery>
#include <QTemporaryDir>
#include <QThread>

#include <catch2/catch_test_macros.hpp>

#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace
{
    class ApplicationGuard
    {
      public:
        ApplicationGuard()
        {
            if (QCoreApplication::instance() != nullptr)
                return;
            static int argc = 1;
            static char applicationName[] = "javelin-outbox-session-tests";
            static char* argv[] = {applicationName, nullptr};
            m_application = std::make_unique<QCoreApplication>(argc, argv);
        }

      private:
        std::unique_ptr<QCoreApplication> m_application;
    };

    class FakeMailEvents final : public javelin::app::MailApplicationEventsPort
    {
      public:
        using MailApplicationEventsPort::MailApplicationEventsPort;

        [[nodiscard]] std::unordered_map<std::string, javelin::app::MailAccountStatus>
        accountStatuses() const override
        {
            return {};
        }

        void publish(javelin::app::MailCacheInvalidation invalidation)
        {
            Q_EMIT cacheInvalidated(std::move(invalidation));
        }
    };

    // Holds each refresh open until the test completes it.
    class PendingRefreshPort final : public javelin::app::ScheduledSendRefreshPort
    {
      public:
        ~PendingRefreshPort() override
        {
            for (auto& promise : m_promises)
            {
                if (promise->future().isFinished())
                    continue;
                promise->addResult(std::nullopt);
                promise->finish();
            }
        }

        [[nodiscard]] QCoro::Task<std::optional<javelin::jmap::OperationError>>
        refreshScheduledSends(std::string accountId) override
        {
            requestedAccountIds.push_back(std::move(accountId));
            auto& promise = *m_promises.emplace_back(
                std::make_unique<QPromise<std::optional<javelin::jmap::OperationError>>>());
            promise.start();
            auto result = co_await qCoro(promise.future()).takeResult();
            co_return result;
        }

        void complete(std::optional<javelin::jmap::OperationError> result)
        {
            REQUIRE_FALSE(m_promises.empty());
            auto& promise = *m_promises.back();
            REQUIRE_FALSE(promise.future().isFinished());
            promise.addResult(std::move(result));
            promise.finish();
        }

        std::vector<std::string> requestedAccountIds;

      private:
        std::vector<std::unique_ptr<QPromise<std::optional<javelin::jmap::OperationError>>>>
            m_promises;
    };

    struct OutboxContext
    {
        QTemporaryDir directory;
        javelin::jmap::cache::DatabaseConnection connection;
    };

    [[nodiscard]] std::unique_ptr<OutboxContext> makeContext(const QString& connectionName)
    {
        QTemporaryDir directory;
        REQUIRE(directory.isValid());
        auto opened = javelin::jmap::cache::DatabaseConnection::open({
            .connectionName = connectionName,
            .databasePath = directory.filePath(QStringLiteral("cache.sqlite3")),
        });
        REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(opened));
        return std::make_unique<OutboxContext>(OutboxContext{
            .directory = std::move(directory),
            .connection = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened)),
        });
    }

    [[nodiscard]] QString databasePath(const OutboxContext& context)
    {
        return context.directory.filePath(QStringLiteral("cache.sqlite3"));
    }

    template <typename Predicate> void waitFor(Predicate predicate)
    {
        QElapsedTimer timer;
        timer.start();
        while (!predicate() && timer.elapsed() < 2000)
        {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
            QThread::msleep(1);
        }
        REQUIRE(predicate());
    }

    [[nodiscard]] javelin::jmap::domain::Email email(std::string id)
    {
        const auto threadId = "thread-" + id;
        return {
            .id = std::move(id),
            .blobId = {},
            .threadId = threadId,
            .mailboxIds = {"sent"},
            .keywords = {},
            .size = 0,
            .receivedAt = "2026-11-28T09:00:00Z",
            .sentAt = std::nullopt,
            .messageId = {},
            .inReplyTo = {},
            .references = {},
            .hasAttachment = false,
            .subject = std::nullopt,
            .from = {},
            .to = {},
            .cc = {},
            .bcc = {},
            .replyTo = {},
            .preview = std::nullopt,
        };
    }

    void upsertSubmission(javelin::jmap::cache::DatabaseConnection& connection,
                          const javelin::jmap::cache::SubmissionRecord& record)
    {
        auto begun = javelin::jmap::cache::DatabaseTransaction::begin(
            connection, QStringLiteral("Seed test submission"));
        REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseTransaction>(begun));
        auto transaction = std::get<javelin::jmap::cache::DatabaseTransaction>(std::move(begun));
        javelin::jmap::cache::SubmissionRepository submissions{connection};
        REQUIRE_FALSE(submissions.upsert(transaction, record).has_value());
        REQUIRE_FALSE(transaction.commit().has_value());
    }

    void seed(javelin::jmap::cache::DatabaseConnection& connection)
    {
        QSqlQuery account{connection.database()};
        account.prepare(QStringLiteral(
            "INSERT INTO accounts (account_id, email_address, session_url, is_primary) "
            "VALUES (:account_id, :email_address, :session_url, :is_primary)"));
        account.bindValue(QStringLiteral(":account_id"), QStringLiteral("account-1"));
        account.bindValue(QStringLiteral(":email_address"), QStringLiteral("alice@example.com"));
        account.bindValue(QStringLiteral(":session_url"),
                          QStringLiteral("https://example.test/jmap"));
        account.bindValue(QStringLiteral(":is_primary"), 1);
        REQUIRE(account.exec());

        javelin::jmap::cache::MailboxRepository mailboxes{connection};
        REQUIRE_FALSE(mailboxes
                          .replaceAll("account-1", {{.id = "sent",
                                                     .name = "Sent",
                                                     .parentId = std::nullopt,
                                                     .role = "sent",
                                                     .sortOrder = 0,
                                                     .totalEmails = 3,
                                                     .unreadEmails = 0,
                                                     .totalThreads = 3,
                                                     .unreadThreads = 0,
                                                     .isSubscribed = true,
                                                     .myRights = {}}})
                          .has_value());
        javelin::jmap::cache::EmailRepository emails{connection};
        REQUIRE_FALSE(
            emails.replaceAll("account-1", {email("email-1"), email("email-2"), email("email-3")})
                .has_value());

        // email-2 releases first, so it leads the Outbox; email-3 has already been sent.
        upsertSubmission(connection,
                         {.accountId = "account-1",
                          .submissionId = "submission-1",
                          .emailId = "email-1",
                          .threadId = "thread-email-1",
                          .sendAt = "2026-11-29T10:00:00Z",
                          .undoStatus = javelin::jmap::cache::SubmissionUndoStatus::Pending,
                          .deliveryStatusJson = std::nullopt});
        upsertSubmission(connection,
                         {.accountId = "account-1",
                          .submissionId = "submission-2",
                          .emailId = "email-2",
                          .threadId = "thread-email-2",
                          .sendAt = "2026-11-29T08:00:00Z",
                          .undoStatus = javelin::jmap::cache::SubmissionUndoStatus::Pending,
                          .deliveryStatusJson = std::nullopt});
        upsertSubmission(connection,
                         {.accountId = "account-1",
                          .submissionId = "submission-3",
                          .emailId = "email-3",
                          .threadId = "thread-email-3",
                          .sendAt = "2026-11-28T08:00:00Z",
                          .undoStatus = javelin::jmap::cache::SubmissionUndoStatus::Final,
                          .deliveryStatusJson = std::nullopt});
    }

    [[nodiscard]] javelin::app::MailCacheInvalidation emailInvalidation(QString accountId)
    {
        return {
            .epoch = 1,
            .changedDomains = {javelin::protocol::ChangedDomain::MessageMetadata},
            .affectedKeys = {},
            .change =
                {
                    .accountId = std::move(accountId),
                    .mailboxIds = {},
                    .queryWindows = {},
                    .searchWindows = {},
                    .mailboxTreeChanged = false,
                    .emailObjectsChanged = true,
                    .optimisticProjection = false,
                    .contactsChanged = false,
                },
        };
    }

    [[nodiscard]] std::vector<std::string>
    emailIds(const std::vector<javelin::jmap::cache::MessageListItem>& items)
    {
        std::vector<std::string> ids;
        for (const auto& item : items)
            ids.push_back(item.emailId);
        return ids;
    }
} // namespace

TEST_CASE("outbox session lists pending scheduled sends in release order")
{
    ApplicationGuard application;
    const auto context = makeContext(QStringLiteral("outbox-list-test"));
    seed(context->connection);
    FakeMailEvents events;
    PendingRefreshPort refresh;
    javelin::app::OutboxSession session{"account-1", QStringLiteral("Outbox"),
                                        databasePath(*context), refresh, events};

    session.loadCachedState();
    waitFor([&session] { return session.state().cacheLoaded; });

    const auto& state = session.state();
    CHECK(emailIds(state.items) == std::vector<std::string>{"email-2", "email-1"});
    CHECK(state.total == 2);
    REQUIRE(state.items.front().scheduledSend.has_value());
    CHECK(state.items.front().scheduledSend->submissionId == "submission-2");
    CHECK(state.items.front().scheduledSend->sendAt == "2026-11-29T08:00:00Z");
    CHECK_FALSE(state.items.front().mailboxThreadMessageCount.has_value());
    CHECK_FALSE(state.items.front().globalThreadMessageCount.has_value());
    CHECK(refresh.requestedAccountIds.empty());
}

TEST_CASE("outbox session reloads when the account's Email rows change")
{
    ApplicationGuard application;
    const auto context = makeContext(QStringLiteral("outbox-reload-test"));
    seed(context->connection);
    FakeMailEvents events;
    PendingRefreshPort refresh;
    javelin::app::OutboxSession session{"account-1", QStringLiteral("Outbox"),
                                        databasePath(*context), refresh, events};
    session.loadCachedState();
    waitFor([&session] { return session.state().cacheLoaded; });
    const auto loadedRevision = session.state().itemsRevision;

    {
        auto begun = javelin::jmap::cache::DatabaseTransaction::begin(
            context->connection, QStringLiteral("Cancel test submission"));
        REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseTransaction>(begun));
        auto transaction = std::get<javelin::jmap::cache::DatabaseTransaction>(std::move(begun));
        javelin::jmap::cache::SubmissionRepository submissions{context->connection};
        REQUIRE_FALSE(submissions
                          .setUndoStatus(transaction, "account-1", "submission-2",
                                         javelin::jmap::cache::SubmissionUndoStatus::Canceled)
                          .has_value());
        REQUIRE_FALSE(transaction.commit().has_value());
    }

    // Another account's change leaves this Outbox alone.
    events.publish(emailInvalidation(QStringLiteral("account-2")));
    QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
    CHECK(session.state().itemsRevision == loadedRevision);

    events.publish(emailInvalidation(QStringLiteral("account-1")));
    waitFor([&session, loadedRevision] { return session.state().itemsRevision > loadedRevision; });
    CHECK(emailIds(session.state().items) == std::vector<std::string>{"email-1"});
    CHECK(session.state().total == 1);
}

TEST_CASE("outbox refresh asks the server once and reports its failure in place")
{
    ApplicationGuard application;
    const auto context = makeContext(QStringLiteral("outbox-refresh-test"));
    seed(context->connection);
    FakeMailEvents events;
    PendingRefreshPort refresh;
    javelin::app::OutboxSession session{"account-1", QStringLiteral("Outbox"),
                                        databasePath(*context), refresh, events};
    int failures = 0;
    QObject::connect(&session, &javelin::app::MessageListSession::refreshFailed, &session,
                     [&failures](const javelin::jmap::OperationError&) { ++failures; });
    session.markStale();
    REQUIRE(session.state().stale);

    session.refresh();
    session.refresh();
    CHECK(session.state().refreshInFlight);
    CHECK(refresh.requestedAccountIds == std::vector<std::string>{"account-1"});

    refresh.complete(javelin::jmap::OperationError{
        .code = javelin::jmap::OperationErrorCode::NetworkUnavailable,
        .message = QStringLiteral("Offline."),
    });
    waitFor([&session] { return session.state().cacheLoaded; });
    CHECK_FALSE(session.state().refreshInFlight);
    CHECK_FALSE(session.state().stale);
    CHECK(session.state().refreshError == QStringLiteral("Offline."));
    CHECK(failures == 1);
    // The cached Outbox still draws while the server is unreachable.
    CHECK(emailIds(session.state().items) == std::vector<std::string>{"email-2", "email-1"});

    session.refresh();
    REQUIRE(refresh.requestedAccountIds.size() == 2);
    refresh.complete(std::nullopt);
    waitFor([&session] { return !session.state().refreshInFlight; });
    CHECK(session.state().refreshError.isEmpty());
    CHECK(failures == 1);
}
