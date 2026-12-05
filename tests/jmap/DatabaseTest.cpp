#include "jmap/cache/AccountRepository.h"
#include "jmap/cache/EmailRepository.h"
#include "jmap/cache/MailboxWindowRepository.h"
#include "jmap/cache/NotificationRepository.h"
#include "jmap/cache/SearchWindowRepository.h"
#include "jmap/cache/SyncStateRepository.h"
#include "jmap/sync/MailCacheRevision.h"
#include "storage/migrations/MigrationRunner.h"
#include "storage/sqlite/DatabaseConnection.h"

#include <QCoreApplication>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QTemporaryDir>

#include <catch2/catch_test_macros.hpp>

#include <QString>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <thread>
#include <variant>

namespace
{

    class ApplicationGuard
    {
      public:
        ApplicationGuard()
        {
            if (QCoreApplication::instance() != nullptr)
            {
                return;
            }

            static int argc = 1;
            static char appName[] = "javelin-tests";
            static char* argv[] = {appName, nullptr};
            m_application = std::make_unique<QCoreApplication>(argc, argv);
        }

      private:
        std::unique_ptr<QCoreApplication> m_application;
    };

    [[nodiscard]] QString makeConnectionName()
    {
        static int counter = 0;
        ++counter;
        return QStringLiteral("javelin-test-db-%1").arg(counter);
    }

    [[nodiscard]] QString pragmaValue(const QSqlDatabase& database, const QString& name)
    {
        QSqlQuery query{database};
        REQUIRE(query.exec(QStringLiteral("PRAGMA %1").arg(name)));
        REQUIRE(query.next());
        return query.value(0).toString();
    }

} // namespace

TEST_CASE("database connection creates the initial cache schema", "[jmap][cache][database]")
{
    ApplicationGuard application;
    Q_UNUSED(application);

    QTemporaryDir temporaryDir;
    REQUIRE(temporaryDir.isValid());

    const QString databasePath = temporaryDir.filePath(QStringLiteral("cache.sqlite3"));
    auto result = javelin::jmap::cache::DatabaseConnection::open({
        .connectionName = makeConnectionName(),
        .databasePath = databasePath,
    });

    if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&result))
    {
        FAIL(error->message.toStdString());
    }
    auto connection = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(result));

    REQUIRE_FALSE(connection.validate().has_value());
    CHECK(connection.schemaVersion() ==
          javelin::jmap::cache::createDefaultMigrationRunner().latestVersion());

    const auto migrationsResult = connection.appliedMigrations();
    REQUIRE(std::holds_alternative<std::vector<javelin::jmap::cache::AppliedMigration>>(
        migrationsResult));
    const auto& migrations =
        std::get<std::vector<javelin::jmap::cache::AppliedMigration>>(migrationsResult);
    const auto runner = javelin::jmap::cache::createDefaultMigrationRunner();
    CHECK(std::ranges::equal(
        migrations, runner.steps(), [](const auto& applied, const auto& configured)
        { return applied.version == configured.version && applied.name == configured.name; }));

    CHECK(pragmaValue(connection.database(), QStringLiteral("foreign_keys")) ==
          QStringLiteral("1"));
    CHECK(pragmaValue(connection.database(), QStringLiteral("journal_mode"))
              .compare(QStringLiteral("wal"), Qt::CaseInsensitive) == 0);
    CHECK(pragmaValue(connection.database(), QStringLiteral("busy_timeout")) ==
          QStringLiteral("5000"));

    QSqlQuery mailboxWindowEmailIndex{connection.database()};
    REQUIRE(mailboxWindowEmailIndex.exec(
        QStringLiteral("PRAGMA index_info(idx_mailbox_query_window_items_email)")));
    std::vector<QString> indexedColumns;
    while (mailboxWindowEmailIndex.next())
        indexedColumns.push_back(mailboxWindowEmailIndex.value(2).toString());
    CHECK(indexedColumns ==
          std::vector<QString>{QStringLiteral("account_id"), QStringLiteral("email_id")});
}

TEST_CASE("migrations refuse a database written by a newer schema",
          "[jmap][cache][database][migrations]")
{
    ApplicationGuard application;
    Q_UNUSED(application);

    QTemporaryDir temporaryDir;
    REQUIRE(temporaryDir.isValid());
    const QString databasePath = temporaryDir.filePath(QStringLiteral("newer-schema.sqlite3"));
    const QString fixtureConnectionName = makeConnectionName();
    {
        QSqlDatabase fixture =
            QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), fixtureConnectionName);
        fixture.setDatabaseName(databasePath);
        REQUIRE(fixture.open());

        const auto runner = javelin::jmap::cache::createDefaultMigrationRunner();
        REQUIRE_FALSE(runner.migrate(fixture).has_value());
        QSqlQuery newer{fixture};
        REQUIRE(newer.exec(QStringLiteral("INSERT INTO schema_migrations(version,name) VALUES(") +
                           QString::number(runner.latestVersion() + 1) +
                           QStringLiteral(",'future')")));

        const auto refused = runner.migrate(fixture);
        REQUIRE(refused.has_value());
        CHECK(refused->code == javelin::jmap::cache::DatabaseErrorCode::MigrationFailed);
        fixture.close();
    }
    QSqlDatabase::removeDatabase(fixtureConnectionName);
}

TEST_CASE("migrations refuse a database older than the baseline as too old",
          "[jmap][cache][database][migrations]")
{
    ApplicationGuard application;
    Q_UNUSED(application);

    QTemporaryDir temporaryDir;
    REQUIRE(temporaryDir.isValid());
    const QString databasePath = temporaryDir.filePath(QStringLiteral("older-schema.sqlite3"));
    const QString fixtureConnectionName = makeConnectionName();
    {
        QSqlDatabase fixture =
            QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), fixtureConnectionName);
        fixture.setDatabaseName(databasePath);
        REQUIRE(fixture.open());
        QSqlQuery older{fixture};
        REQUIRE(older.exec(QStringLiteral(
            "CREATE TABLE schema_migrations (version INTEGER PRIMARY KEY,name TEXT NOT NULL,"
            "applied_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP) STRICT")));
        REQUIRE(older.exec(
            QStringLiteral("INSERT INTO schema_migrations(version,name) VALUES(40,'legacy')")));

        const auto refused = javelin::jmap::cache::createDefaultMigrationRunner().migrate(fixture);
        REQUIRE(refused.has_value());
        CHECK(refused->code == javelin::jmap::cache::DatabaseErrorCode::SchemaTooOld);
        fixture.close();
    }
    QSqlDatabase::removeDatabase(fixtureConnectionName);
}

TEST_CASE("mail cache revision triggers do not block account cascade deletion",
          "[jmap][cache][database][mail-cache-revision]")
{
    ApplicationGuard application;
    Q_UNUSED(application);

    QTemporaryDir temporaryDir;
    REQUIRE(temporaryDir.isValid());
    auto opened = javelin::jmap::cache::DatabaseConnection::open({
        .connectionName = makeConnectionName(),
        .databasePath = temporaryDir.filePath(QStringLiteral("cache.sqlite3")),
    });
    if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&opened))
        FAIL(error->message.toStdString());
    auto connection = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));

    QSqlQuery account{connection.database()};
    REQUIRE(account.exec(QStringLiteral(
        "INSERT INTO accounts(account_id,email_address,session_url,is_primary,cap_mail) "
        "VALUES('account-1','alice@example.test','https://example.test/jmap',1,1)")));

    javelin::jmap::domain::Email email;
    email.id = "email-1";
    email.threadId = "thread-1";
    email.mailboxIds = {"inbox"};
    email.subject = "Subject";
    email.preview = "Preview";
    javelin::jmap::cache::EmailRepository emails{connection};
    REQUIRE_FALSE(emails.upsertMany("account-1", {email}).has_value());

    javelin::jmap::cache::MailboxWindowRepository mailboxWindows{connection};
    REQUIRE_FALSE(mailboxWindows
                      .replace({
                          .accountId = "account-1",
                          .mailboxId = "inbox",
                          .queryKey = "mailbox-query",
                          .requestedOffset = 0,
                          .requestedLimit = 100,
                          .position = 0,
                          .returnedLimit = 1,
                          .total = 1,
                          .queryState = "query-state",
                          .emailIds = {"email-1"},
                      })
                      .has_value());
    javelin::jmap::cache::SearchWindowRepository searchWindows{connection};
    REQUIRE_FALSE(searchWindows
                      .replace({
                          .accountId = "account-1",
                          .queryKey = "search-query",
                          .offset = 0,
                          .limit = 100,
                          .position = 0,
                          .returnedLimit = 1,
                          .total = 1,
                          .queryState = "search-state",
                          .emailIds = {"email-1"},
                      })
                      .has_value());

    javelin::jmap::sync::MailCacheRevisionRepository revisions{connection};
    const auto before = revisions.capture("account-1");
    REQUIRE(std::holds_alternative<javelin::jmap::sync::MailCacheRevisionFence>(before));
    CHECK(std::get<javelin::jmap::sync::MailCacheRevisionFence>(before).revision > 0);

    javelin::jmap::cache::AccountRepository accounts{connection};
    REQUIRE_FALSE(accounts.removeMany({QStringLiteral("account-1")}).has_value());

    QSqlQuery remaining{connection.database()};
    REQUIRE(remaining.exec(QStringLiteral(
        "SELECT (SELECT COUNT(*) FROM accounts WHERE account_id='account-1'),"
        "(SELECT COUNT(*) FROM mail_cache_revisions WHERE account_id='account-1')")));
    REQUIRE(remaining.next());
    CHECK(remaining.value(0).toInt() == 0);
    CHECK(remaining.value(1).toInt() == 0);
}

TEST_CASE("database migrations are repeatable when reopening an existing cache",
          "[jmap][cache][database]")
{
    ApplicationGuard application;
    Q_UNUSED(application);

    QTemporaryDir temporaryDir;
    REQUIRE(temporaryDir.isValid());

    const QString databasePath = temporaryDir.filePath(QStringLiteral("cache.sqlite3"));
    {
        auto firstOpen = javelin::jmap::cache::DatabaseConnection::open({
            .connectionName = makeConnectionName(),
            .databasePath = databasePath,
        });
        if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&firstOpen))
        {
            FAIL(error->message.toStdString());
        }
    }

    auto secondOpen = javelin::jmap::cache::DatabaseConnection::open({
        .connectionName = makeConnectionName(),
        .databasePath = databasePath,
    });
    if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&secondOpen))
    {
        FAIL(error->message.toStdString());
    }
    auto connection = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(secondOpen));

    const auto migrationsResult = connection.appliedMigrations();
    REQUIRE(std::holds_alternative<std::vector<javelin::jmap::cache::AppliedMigration>>(
        migrationsResult));
    const auto& migrations =
        std::get<std::vector<javelin::jmap::cache::AppliedMigration>>(migrationsResult);
    const auto runner = javelin::jmap::cache::createDefaultMigrationRunner();
    CHECK(std::ranges::equal(
        migrations, runner.steps(), [](const auto& applied, const auto& configured)
        { return applied.version == configured.version && applied.name == configured.name; }));
    CHECK(connection.schemaVersion() == runner.latestVersion());
}

TEST_CASE("mail cache revision tracks Email and query-window writes only",
          "[jmap][cache][database][mail-cache-revision]")
{
    ApplicationGuard application;
    Q_UNUSED(application);

    QTemporaryDir temporaryDir;
    REQUIRE(temporaryDir.isValid());
    auto opened = javelin::jmap::cache::DatabaseConnection::open({
        .connectionName = makeConnectionName(),
        .databasePath = temporaryDir.filePath(QStringLiteral("cache.sqlite3")),
    });
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(opened));
    auto connection = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));

    QSqlQuery seed{connection.database()};
    REQUIRE(seed.exec(
        QStringLiteral("INSERT INTO accounts(account_id,email_address,session_url,is_primary) "
                       "VALUES('account-1','user@example.test','https://example.test/jmap',1)")));
    REQUIRE(seed.exec(QStringLiteral(
        "INSERT INTO mailboxes(account_id,mailbox_id,name,total_emails,total_threads) "
        "VALUES('account-1','inbox','Inbox',1,1)")));

    javelin::jmap::sync::MailCacheRevisionRepository revisions{connection};
    const auto initial = revisions.capture("account-1");
    REQUIRE(std::holds_alternative<javelin::jmap::sync::MailCacheRevisionFence>(initial));
    CHECK(std::get<javelin::jmap::sync::MailCacheRevisionFence>(initial).revision == 0);

    javelin::jmap::domain::Email email;
    email.id = "email-1";
    email.threadId = "thread-1";
    email.mailboxIds = {"inbox"};
    email.receivedAt = "2026-09-05T00:00:00Z";
    email.subject = "Revision test";
    email.preview = "Preview";
    javelin::jmap::cache::EmailRepository emails{connection};
    REQUIRE_FALSE(emails.upsertMany("account-1", {email}).has_value());
    const auto afterEmail = revisions.capture("account-1");
    REQUIRE(std::holds_alternative<javelin::jmap::sync::MailCacheRevisionFence>(afterEmail));
    const auto emailRevision =
        std::get<javelin::jmap::sync::MailCacheRevisionFence>(afterEmail).revision;
    CHECK(emailRevision > 0);

    javelin::jmap::cache::MailboxWindowRepository mailboxWindows{connection};
    REQUIRE_FALSE(mailboxWindows
                      .replace({
                          .accountId = "account-1",
                          .mailboxId = "inbox",
                          .queryKey = "mailbox-query",
                          .requestedOffset = 0,
                          .requestedLimit = 100,
                          .position = 0,
                          .returnedLimit = 1,
                          .total = 1,
                          .queryState = "query-state-1",
                          .emailIds = {"email-1"},
                      })
                      .has_value());
    const auto afterMailboxWindow = revisions.capture("account-1");
    REQUIRE(
        std::holds_alternative<javelin::jmap::sync::MailCacheRevisionFence>(afterMailboxWindow));
    const auto mailboxRevision =
        std::get<javelin::jmap::sync::MailCacheRevisionFence>(afterMailboxWindow).revision;
    CHECK(mailboxRevision > emailRevision);

    javelin::jmap::cache::SearchWindowRepository searchWindows{connection};
    REQUIRE_FALSE(searchWindows
                      .replace({
                          .accountId = "account-1",
                          .queryKey = "search-query",
                          .offset = 0,
                          .limit = 100,
                          .position = 0,
                          .returnedLimit = 1,
                          .total = 1,
                          .queryState = "search-state-1",
                          .emailIds = {"email-1"},
                      })
                      .has_value());
    const auto afterSearchWindow = revisions.capture("account-1");
    REQUIRE(std::holds_alternative<javelin::jmap::sync::MailCacheRevisionFence>(afterSearchWindow));
    const auto searchRevision =
        std::get<javelin::jmap::sync::MailCacheRevisionFence>(afterSearchWindow).revision;
    CHECK(searchRevision > mailboxRevision);

    REQUIRE(seed.exec(
        QStringLiteral("UPDATE accounts SET name='Renamed' WHERE account_id='account-1'")));
    const auto afterAccountOnly = revisions.capture("account-1");
    REQUIRE(std::holds_alternative<javelin::jmap::sync::MailCacheRevisionFence>(afterAccountOnly));
    CHECK(std::get<javelin::jmap::sync::MailCacheRevisionFence>(afterAccountOnly).revision ==
          searchRevision);
}

TEST_CASE("GUI database factory opens an existing cache read-only", "[jmap][cache][database]")
{
    ApplicationGuard application;
    Q_UNUSED(application);

    QTemporaryDir temporaryDir;
    REQUIRE(temporaryDir.isValid());
    const QString databasePath = temporaryDir.filePath(QStringLiteral("cache.sqlite3"));

    auto daemonResult = javelin::jmap::cache::DaemonDatabaseFactory{
        javelin::jmap::cache::DatabaseConnectionOptions{
            .connectionName = makeConnectionName(),
            .databasePath = databasePath,
        }}.open();
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(daemonResult));
    auto daemon = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(daemonResult));
    const auto expectedSchema =
        javelin::jmap::cache::createDefaultMigrationRunner().latestVersion();
    const auto writerDataVersion = daemon.dataVersion();
    REQUIRE(std::holds_alternative<std::uint64_t>(writerDataVersion));
    daemon = {};

    auto guiResult = javelin::jmap::cache::GuiDatabaseFactory{
        javelin::jmap::cache::ReadOnlyThreadConnectionFactoryOptions{
            .connectionNamePrefix = QStringLiteral("javelin-gui-read"),
            .databasePath = databasePath,
            .busyTimeout = std::chrono::milliseconds{125},
        }}.openForCurrentThread("mail-list");
    REQUIRE(std::holds_alternative<javelin::jmap::cache::ReadOnlyDatabaseConnection>(guiResult));
    auto gui = std::get<javelin::jmap::cache::ReadOnlyDatabaseConnection>(std::move(guiResult));

    CHECK(gui.schemaVersion() == expectedSchema);
    const auto guiDataVersion = gui.dataVersion();
    REQUIRE(std::holds_alternative<std::uint64_t>(guiDataVersion));
    CHECK(std::get<std::uint64_t>(guiDataVersion) == std::get<std::uint64_t>(writerDataVersion));
    CHECK(pragmaValue(gui.database(), QStringLiteral("query_only")) == QStringLiteral("1"));
    CHECK(pragmaValue(gui.database(), QStringLiteral("busy_timeout")) == QStringLiteral("125"));

    QSqlQuery writeQuery{gui.database()};
    CHECK_FALSE(writeQuery.exec(QStringLiteral("CREATE TABLE must_not_be_created(value TEXT)")));
    QSqlQuery schemaQuery{gui.database()};
    REQUIRE(schemaQuery.exec(
        QStringLiteral("SELECT COUNT(*) FROM sqlite_master WHERE name='must_not_be_created'")));
    REQUIRE(schemaQuery.next());
    CHECK(schemaQuery.value(0).toInt() == 0);
}

TEST_CASE("GUI database factory never migrates a legacy SQLite file", "[jmap][cache][database]")
{
    ApplicationGuard application;
    Q_UNUSED(application);

    QTemporaryDir temporaryDir;
    REQUIRE(temporaryDir.isValid());
    const QString databasePath = temporaryDir.filePath(QStringLiteral("legacy.sqlite3"));
    {
        QSqlDatabase fixture =
            QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), makeConnectionName());
        fixture.setDatabaseName(databasePath);
        REQUIRE(fixture.open());
        QSqlQuery create{fixture};
        REQUIRE(create.exec(QStringLiteral("CREATE TABLE legacy_probe(value TEXT)")));
        fixture.close();
        const QString fixtureName = fixture.connectionName();
        fixture = QSqlDatabase{};
        QSqlDatabase::removeDatabase(fixtureName);
    }

    auto guiResult = javelin::jmap::cache::GuiDatabaseFactory{
        javelin::jmap::cache::ReadOnlyThreadConnectionFactoryOptions{
            .connectionNamePrefix = QStringLiteral("javelin-gui-read"),
            .databasePath = databasePath,
        }}.openForCurrentThread("legacy");
    REQUIRE(std::holds_alternative<javelin::jmap::cache::ReadOnlyDatabaseConnection>(guiResult));
    auto gui = std::get<javelin::jmap::cache::ReadOnlyDatabaseConnection>(std::move(guiResult));

    CHECK(gui.schemaVersion() == 0);
    QSqlQuery probe{gui.database()};
    REQUIRE(probe.exec(
        QStringLiteral("SELECT COUNT(*) FROM sqlite_master WHERE name='schema_migrations'")));
    REQUIRE(probe.next());
    CHECK(probe.value(0).toInt() == 0);
}

TEST_CASE("thread connection factory releases its Qt connection when the wrapper is destroyed",
          "[jmap][cache][database]")
{
    ApplicationGuard application;
    Q_UNUSED(application);

    QTemporaryDir temporaryDir;
    REQUIRE(temporaryDir.isValid());

    const QString databasePath = temporaryDir.filePath(QStringLiteral("cache.sqlite3"));
    const javelin::jmap::cache::ThreadConnectionFactory factory{
        javelin::jmap::cache::ThreadConnectionFactoryOptions{
            .connectionNamePrefix = QStringLiteral("javelin-cache"),
            .databasePath = databasePath,
        }};

    auto firstOpen = factory.openForCurrentThread("gui");
    if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&firstOpen))
    {
        FAIL(error->message.toStdString());
    }

    auto firstConnection = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(firstOpen));
    const QString connectionName = firstConnection.connectionName();
    CHECK(QSqlDatabase::contains(connectionName));

    firstConnection = {};
    CHECK_FALSE(QSqlDatabase::contains(connectionName));

    auto secondOpen = factory.openForCurrentThread("gui");
    if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&secondOpen))
    {
        FAIL(error->message.toStdString());
    }

    auto secondConnection =
        std::get<javelin::jmap::cache::DatabaseConnection>(std::move(secondOpen));
    CHECK(QSqlDatabase::contains(secondConnection.connectionName()));
}

TEST_CASE("database write coordination serializes real connections with no SQLite busy timeout",
          "[jmap][cache][database]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    QTemporaryDir temporaryDir;
    REQUIRE(temporaryDir.isValid());
    const QString databasePath = temporaryDir.filePath(QStringLiteral("cache.sqlite3"));
    auto initialOpen = javelin::jmap::cache::DatabaseConnection::open({
        .connectionName = makeConnectionName(),
        .databasePath = databasePath,
    });
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(initialOpen));
    auto initial = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(initialOpen));
    QSqlQuery createProbe{initial.database()};
    REQUIRE(createProbe.exec(QStringLiteral(
        "CREATE TABLE write_coordination_probe(key TEXT PRIMARY KEY,value TEXT NOT NULL) STRICT")));

    std::atomic_int ready = 0;
    std::atomic_bool start = false;
    std::atomic_bool firstHasTransaction = false;
    std::atomic_bool firstSucceeded = false;
    std::atomic_bool secondSucceeded = false;
    const auto openWorkerConnection = [&](const QString& name)
    {
        auto opened = javelin::jmap::cache::DatabaseConnection::open({
            .connectionName = name,
            .databasePath = databasePath,
            .busyTimeout = std::chrono::milliseconds{0},
        });
        if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&opened))
        {
            Q_UNUSED(error);
            return std::optional<javelin::jmap::cache::DatabaseConnection>{};
        }
        return std::optional<javelin::jmap::cache::DatabaseConnection>{
            std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened))};
    };
    std::thread first{
        [&]()
        {
            auto connection = openWorkerConnection(QStringLiteral("coordinated-writer-first"));
            ready.fetch_add(1, std::memory_order_release);
            if (!connection)
            {
                firstHasTransaction.store(true, std::memory_order_release);
                return;
            }
            while (!start.load(std::memory_order_acquire))
                std::this_thread::yield();
            auto transactionResult = javelin::jmap::cache::DatabaseTransaction::begin(
                *connection, QStringLiteral("First coordinated write"));
            if (const auto* error =
                    std::get_if<javelin::jmap::cache::DatabaseError>(&transactionResult))
            {
                Q_UNUSED(error);
                firstHasTransaction.store(true, std::memory_order_release);
                return;
            }
            auto transaction =
                std::get<javelin::jmap::cache::DatabaseTransaction>(std::move(transactionResult));
            firstHasTransaction.store(true, std::memory_order_release);
            std::this_thread::sleep_for(std::chrono::milliseconds{50});
            QSqlQuery query{connection->database()};
            const bool inserted = query.exec(QStringLiteral(
                "INSERT INTO write_coordination_probe(key,value) VALUES('first','one')"));
            firstSucceeded.store(inserted && !transaction.commit().has_value(),
                                 std::memory_order_release);
        }};
    std::thread second{
        [&]()
        {
            auto connection = openWorkerConnection(QStringLiteral("coordinated-writer-second"));
            ready.fetch_add(1, std::memory_order_release);
            if (!connection)
                return;
            while (!start.load(std::memory_order_acquire))
                std::this_thread::yield();
            while (!firstHasTransaction.load(std::memory_order_acquire))
                std::this_thread::yield();
            auto transactionResult = javelin::jmap::cache::DatabaseTransaction::begin(
                *connection, QStringLiteral("Second coordinated write"));
            if (const auto* error =
                    std::get_if<javelin::jmap::cache::DatabaseError>(&transactionResult))
            {
                Q_UNUSED(error);
                return;
            }
            auto transaction =
                std::get<javelin::jmap::cache::DatabaseTransaction>(std::move(transactionResult));
            QSqlQuery query{connection->database()};
            const bool inserted = query.exec(QStringLiteral(
                "INSERT INTO write_coordination_probe(key,value) VALUES('second','two')"));
            secondSucceeded.store(inserted && !transaction.commit().has_value(),
                                  std::memory_order_release);
        }};
    while (ready.load(std::memory_order_acquire) != 2)
        std::this_thread::yield();
    start.store(true, std::memory_order_release);
    first.join();
    second.join();

    CHECK(firstSucceeded.load(std::memory_order_acquire));
    CHECK(secondSucceeded.load(std::memory_order_acquire));
    QSqlQuery count{initial.database()};
    REQUIRE(count.exec(QStringLiteral("SELECT COUNT(*) FROM write_coordination_probe")));
    REQUIRE(count.next());
    CHECK(count.value(0).toInt() == 2);
}

TEST_CASE("external SQLite writer contention is classified as transient", "[jmap][cache][database]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    QTemporaryDir temporaryDir;
    REQUIRE(temporaryDir.isValid());
    const QString databasePath = temporaryDir.filePath(QStringLiteral("cache.sqlite3"));
    auto opened = javelin::jmap::cache::DatabaseConnection::open({
        .connectionName = makeConnectionName(),
        .databasePath = databasePath,
        .busyTimeout = std::chrono::milliseconds{0},
    });
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(opened));
    auto connection = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));

    const QString externalName = QStringLiteral("uncoordinated-external-writer");
    {
        auto external = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), externalName);
        external.setDatabaseName(databasePath);
        REQUIRE(external.open());
        {
            QSqlQuery lock{external};
            REQUIRE(lock.exec(QStringLiteral("BEGIN IMMEDIATE TRANSACTION")));
        }

        auto transactionResult = javelin::jmap::cache::DatabaseTransaction::begin(
            connection, QStringLiteral("Contended coordinated write"));
        REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseError>(transactionResult));
        CHECK(std::get<javelin::jmap::cache::DatabaseError>(transactionResult).code ==
              javelin::jmap::cache::DatabaseErrorCode::TransientContention);
        javelin::jmap::cache::SyncStateRepository states{connection};
        const auto upsertError =
            states.upsert({.accountId = "account", .objectType = "Email", .queryKey = {}}, "state");
        REQUIRE(upsertError.has_value());
        CHECK(upsertError->code == javelin::jmap::cache::DatabaseErrorCode::TransientContention);
        external.rollback();
        external.close();
    }
    QSqlDatabase::removeDatabase(externalName);
}

TEST_CASE("database connections reject cross-thread access", "[jmap][cache][database]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    QTemporaryDir temporaryDir;
    REQUIRE(temporaryDir.isValid());
    auto opened = javelin::jmap::cache::DatabaseConnection::open({
        .connectionName = makeConnectionName(),
        .databasePath = temporaryDir.filePath(QStringLiteral("cache.sqlite3")),
    });
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(opened));
    auto connection = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));
    std::optional<javelin::jmap::cache::DatabaseError> crossThreadError;
    std::thread worker{[&]() { crossThreadError = connection.validate(); }};
    worker.join();

    REQUIRE(crossThreadError.has_value());
    CHECK(crossThreadError->code ==
          javelin::jmap::cache::DatabaseErrorCode::ThreadAffinityViolation);
}

TEST_CASE("transactions and autocommit writes remain safe under mixed connection load",
          "[jmap][cache][database]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    QTemporaryDir temporaryDir;
    REQUIRE(temporaryDir.isValid());
    const QString databasePath = temporaryDir.filePath(QStringLiteral("cache.sqlite3"));
    auto initialOpen = javelin::jmap::cache::DatabaseConnection::open({
        .connectionName = makeConnectionName(),
        .databasePath = databasePath,
    });
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(initialOpen));
    auto initial = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(initialOpen));
    QSqlQuery createProbe{initial.database()};
    REQUIRE(createProbe.exec(QStringLiteral(
        "CREATE TABLE mixed_write_probe(key TEXT PRIMARY KEY,value TEXT NOT NULL) STRICT")));

    constexpr int writerCount = 4;
    constexpr int writesPerWriter = 25;
    std::atomic_bool start = false;
    std::atomic_int failures = 0;
    std::vector<std::thread> writers;
    writers.reserve(writerCount);
    for (int writer = 0; writer < writerCount; ++writer)
    {
        writers.emplace_back(
            [&, writer]()
            {
                auto opened = javelin::jmap::cache::DatabaseConnection::open({
                    .connectionName = QStringLiteral("mixed-writer-%1").arg(writer),
                    .databasePath = databasePath,
                    .busyTimeout = std::chrono::milliseconds{0},
                });
                if (!std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(opened))
                {
                    failures.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
                auto connection =
                    std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));
                while (!start.load(std::memory_order_acquire))
                    std::this_thread::yield();
                for (int item = 0; item < writesPerWriter; ++item)
                {
                    std::optional<javelin::jmap::cache::DatabaseTransaction> transaction;
                    std::optional<javelin::jmap::cache::DatabaseWriteScope> autocommitScope;
                    if (writer % 2 == 0)
                    {
                        auto transactionResult = javelin::jmap::cache::DatabaseTransaction::begin(
                            connection, QStringLiteral("Mixed load transaction"));
                        if (!std::holds_alternative<javelin::jmap::cache::DatabaseTransaction>(
                                transactionResult))
                        {
                            failures.fetch_add(1, std::memory_order_relaxed);
                            continue;
                        }
                        transaction.emplace(std::get<javelin::jmap::cache::DatabaseTransaction>(
                            std::move(transactionResult)));
                    }
                    else
                    {
                        autocommitScope.emplace(connection);
                    }
                    QSqlQuery insert{connection.database()};
                    insert.prepare(QStringLiteral(
                        "INSERT INTO mixed_write_probe(key,value) VALUES(:key,:value)"));
                    const QString key = QStringLiteral("%1-%2").arg(writer).arg(item);
                    insert.bindValue(QStringLiteral(":key"), key);
                    insert.bindValue(QStringLiteral(":value"), key);
                    if (!insert.exec())
                        failures.fetch_add(1, std::memory_order_relaxed);
                    if (transaction && transaction->commit())
                        failures.fetch_add(1, std::memory_order_relaxed);
                }
            });
    }
    start.store(true, std::memory_order_release);
    for (auto& writer : writers)
        writer.join();

    CHECK(failures.load(std::memory_order_acquire) == 0);
    QSqlQuery count{initial.database()};
    REQUIRE(count.exec(QStringLiteral("SELECT COUNT(*) FROM mixed_write_probe")));
    REQUIRE(count.next());
    CHECK(count.value(0).toInt() == writerCount * writesPerWriter);
}
