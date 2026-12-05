#include "jmap/sync/MutationJournal.h"
#include "jmap/sync/EmailMutationJournal.h"
#include "jmap/sync/EmailMutationQueue.h"
#include "jmap/sync/MailboxMutationJournal.h"

#include "FixtureReader.h"
#include "jmap/cache/EmailRepository.h"
#include "jmap/cache/MailboxRepository.h"
#include "jmap/cache/SyncStateRepository.h"
#include "jmap/domain/MailEntityParsers.h"
#include "storage/migrations/DefaultMigrationSteps.h"

#include <QCoreApplication>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QTemporaryDir>

#include <catch2/catch_test_macros.hpp>

#include <memory>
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
        return QStringLiteral("javelin-pending-%1").arg(counter);
    }

    struct TestDatabaseContext
    {
        QTemporaryDir temporaryDir;
        javelin::jmap::cache::DatabaseConnection connection;
    };

    [[nodiscard]] TestDatabaseContext makeDatabaseContext()
    {
        TestDatabaseContext context;
        REQUIRE(context.temporaryDir.isValid());

        auto result = javelin::jmap::cache::DatabaseConnection::open({
            .connectionName = makeConnectionName(),
            .databasePath = context.temporaryDir.filePath(QStringLiteral("cache.sqlite3")),
        });
        if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&result))
        {
            FAIL(error->message.toStdString());
        }

        context.connection = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(result));
        return context;
    }

    void seedAccount(javelin::jmap::cache::DatabaseConnection& connection)
    {
        QSqlQuery query{connection.database()};
        query.prepare(QStringLiteral(
            "INSERT INTO accounts (account_id, email_address, session_url, is_primary) "
            "VALUES (:account_id, :email_address, :session_url, :is_primary)"));
        query.bindValue(QStringLiteral(":account_id"), QStringLiteral("account-1"));
        query.bindValue(QStringLiteral(":email_address"), QStringLiteral("alice@example.com"));
        query.bindValue(QStringLiteral(":session_url"),
                        QStringLiteral("https://mail.example.com/.well-known/jmap"));
        query.bindValue(QStringLiteral(":is_primary"), 1);
        REQUIRE(query.exec());
    }

    [[nodiscard]] javelin::jmap::domain::Email loadEmailFixture()
    {
        const auto parsed = javelin::jmap::domain::parseEmail(
            javelin::tests::loadFixture("jmap/entities/email.json"));
        REQUIRE(parsed.ok());
        REQUIRE(parsed.value.has_value());
        return *parsed.value;
    }

    [[nodiscard]] javelin::jmap::domain::Mailbox loadMailboxFixture()
    {
        const auto parsed = javelin::jmap::domain::parseMailbox(
            javelin::tests::loadFixture("jmap/entities/mailbox.json"));
        REQUIRE(parsed.ok());
        REQUIRE(parsed.value.has_value());
        return *parsed.value;
    }

    void seedMailboxState(javelin::jmap::cache::DatabaseConnection& connection)
    {
        javelin::jmap::cache::MailboxRepository mailboxes{connection};
        REQUIRE_FALSE(mailboxes.replaceAll("account-1", {loadMailboxFixture()}).has_value());
        javelin::jmap::cache::SyncStateRepository states{connection};
        REQUIRE_FALSE(
            states
                .upsert({.accountId = "account-1", .objectType = "Mailbox", .queryKey = {}},
                        "mailbox-state-1")
                .has_value());
    }

} // namespace

TEST_CASE("mutation journal round-trips typed Email patch mutations", "[jmap][sync]")
{
    ApplicationGuard application;
    Q_UNUSED(application);

    auto databaseContext = makeDatabaseContext();
    seedAccount(databaseContext.connection);

    javelin::jmap::sync::EmailMutationJournal repository{databaseContext.connection};
    const javelin::jmap::sync::EmailMutationRecord record{
        .mutationId = "action-1",
        .operationGroupId = std::nullopt,
        .accountId = "account-1",
        .status = javelin::jmap::sync::MutationStatus::Pending,
        .patch =
            {
                .emailId = "eml-1",
                .addMailboxIds = {"mbx-archive"},
                .removeMailboxIds = {"mbx-inbox"},
                .addKeywords = {"$seen"},
                .removeKeywords = {"$flagged"},
                .destroy = true,
            },
        .baseMailboxIds = std::vector<std::string>{"mbx-inbox"},
        .baseKeywords = std::vector<std::string>{"$flagged"},
        .baseState = std::nullopt,
        .acceptedState = std::nullopt,
        .errorJson = std::nullopt,
    };

    REQUIRE_FALSE(repository.put(record).has_value());

    const auto result = repository.listForEmail("account-1", "eml-1");
    REQUIRE(std::holds_alternative<std::vector<javelin::jmap::sync::EmailMutationRecord>>(result));
    const auto& records = std::get<std::vector<javelin::jmap::sync::EmailMutationRecord>>(result);
    REQUIRE(records.size() == 1);
    CHECK(records.front().mutationId == "action-1");
    CHECK(records.front().status == javelin::jmap::sync::MutationStatus::Pending);
    CHECK(records.front().patch.addMailboxIds == std::vector<std::string>{"mbx-archive"});
    CHECK(records.front().patch.removeKeywords == std::vector<std::string>{"$flagged"});
    CHECK(records.front().patch.destroy);
    CHECK(records.front().baseMailboxIds == std::vector<std::string>{"mbx-inbox"});
    CHECK(records.front().baseKeywords == std::vector<std::string>{"$flagged"});
}

TEST_CASE("mutation journal refuses transitions out of terminal or already dispatched states",
          "[jmap][sync]")
{
    ApplicationGuard application;
    Q_UNUSED(application);

    auto databaseContext = makeDatabaseContext();
    seedAccount(databaseContext.connection);

    javelin::jmap::sync::EmailMutationJournal repository{databaseContext.connection};
    REQUIRE_FALSE(repository
                      .put({
                          .mutationId = "action-1",
                          .operationGroupId = std::nullopt,
                          .accountId = "account-1",
                          .status = javelin::jmap::sync::MutationStatus::Pending,
                          .patch = {.emailId = "eml-1",
                                    .addMailboxIds = {},
                                    .removeMailboxIds = {},
                                    .addKeywords = {"$seen"},
                                    .removeKeywords = {},
                                    .destroy = false},
                          .baseMailboxIds = std::nullopt,
                          .baseKeywords = std::nullopt,
                          .baseState = std::nullopt,
                          .acceptedState = std::nullopt,
                          .errorJson = std::nullopt,
                      })
                      .has_value());
    const auto status = [&repository]()
    {
        const auto result = repository.listForEmail("account-1", "eml-1");
        REQUIRE(
            std::holds_alternative<std::vector<javelin::jmap::sync::EmailMutationRecord>>(result));
        const auto& records =
            std::get<std::vector<javelin::jmap::sync::EmailMutationRecord>>(result);
        REQUIRE(records.size() == 1);
        return records.front().status;
    };

    REQUIRE_FALSE(repository.transition("action-1", javelin::jmap::sync::MutationStatus::InFlight)
                      .has_value());
    const auto secondDispatch =
        repository.transition("action-1", javelin::jmap::sync::MutationStatus::InFlight);
    REQUIRE(secondDispatch.has_value());
    CHECK(secondDispatch->message.contains(QStringLiteral("in_flight cannot become in_flight")));

    REQUIRE_FALSE(
        repository.transition("action-1", javelin::jmap::sync::MutationStatus::Accepted, "state-2")
            .has_value());
    const auto lateAmbiguity =
        repository.transition("action-1", javelin::jmap::sync::MutationStatus::Unknown);
    REQUIRE(lateAmbiguity.has_value());
    CHECK(lateAmbiguity->message.contains(QStringLiteral("accepted cannot become unknown")));
    CHECK(status() == javelin::jmap::sync::MutationStatus::Accepted);

    const auto missing =
        repository.transition("action-missing", javelin::jmap::sync::MutationStatus::Accepted);
    REQUIRE(missing.has_value());
    CHECK(missing->message.contains(QStringLiteral("does not exist")));
}

TEST_CASE("mailbox subscription mutations project and reject atomically",
          "[jmap][sync][mailbox][consistency]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    auto databaseContext = makeDatabaseContext();
    seedAccount(databaseContext.connection);
    seedMailboxState(databaseContext.connection);

    javelin::jmap::cache::MailboxRepository mailboxes{databaseContext.connection};
    javelin::jmap::sync::MailboxMutationJournal journal{databaseContext.connection, mailboxes};
    const javelin::jmap::sync::MailboxSubscriptionMutationRecord mutation{
        .mutationId = "hide-1",
        .operationGroupId = std::nullopt,
        .accountId = "account-1",
        .mailboxId = "mbx-inbox",
        .status = javelin::jmap::sync::MutationStatus::Pending,
        .beforeSubscribed = true,
        .afterSubscribed = false,
        .baseState = "mailbox-state-1",
        .acceptedState = std::nullopt,
        .errorJson = std::nullopt,
    };

    REQUIRE_FALSE(journal.queue(mutation).has_value());
    auto projected = mailboxes.find("account-1", "mbx-inbox");
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::domain::Mailbox>>(projected));
    REQUIRE(std::get<std::optional<javelin::jmap::domain::Mailbox>>(projected).has_value());
    CHECK_FALSE(std::get<std::optional<javelin::jmap::domain::Mailbox>>(projected)->isSubscribed);

    REQUIRE_FALSE(journal.reject(mutation).has_value());
    auto restored = mailboxes.find("account-1", "mbx-inbox");
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::domain::Mailbox>>(restored));
    REQUIRE(std::get<std::optional<javelin::jmap::domain::Mailbox>>(restored).has_value());
    CHECK(std::get<std::optional<javelin::jmap::domain::Mailbox>>(restored)->isSubscribed);
}

TEST_CASE("accepted mailbox subscription mutation advances state and clears journal",
          "[jmap][sync][mailbox][consistency]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    auto databaseContext = makeDatabaseContext();
    seedAccount(databaseContext.connection);
    seedMailboxState(databaseContext.connection);

    javelin::jmap::cache::MailboxRepository mailboxes{databaseContext.connection};
    javelin::jmap::sync::MailboxMutationJournal journal{databaseContext.connection, mailboxes};
    const javelin::jmap::sync::MailboxSubscriptionMutationRecord mutation{
        .mutationId = "hide-accepted",
        .operationGroupId = std::nullopt,
        .accountId = "account-1",
        .mailboxId = "mbx-inbox",
        .status = javelin::jmap::sync::MutationStatus::Pending,
        .beforeSubscribed = true,
        .afterSubscribed = false,
        .baseState = "mailbox-state-1",
        .acceptedState = std::nullopt,
        .errorJson = std::nullopt,
    };
    REQUIRE_FALSE(journal.queue(mutation).has_value());
    REQUIRE_FALSE(journal.accept(mutation, "mailbox-state-2").has_value());

    const auto active = journal.listActive("account-1");
    REQUIRE(
        std::holds_alternative<std::vector<javelin::jmap::sync::MailboxSubscriptionMutationRecord>>(
            active));
    CHECK(std::get<std::vector<javelin::jmap::sync::MailboxSubscriptionMutationRecord>>(active)
              .empty());
    javelin::jmap::cache::SyncStateRepository states{databaseContext.connection};
    const auto state =
        states.find({.accountId = "account-1", .objectType = "Mailbox", .queryKey = {}});
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::cache::SyncStateRecord>>(state));
    REQUIRE(std::get<std::optional<javelin::jmap::cache::SyncStateRecord>>(state).has_value());
    CHECK(std::get<std::optional<javelin::jmap::cache::SyncStateRecord>>(state)->stateToken ==
          "mailbox-state-2");
}

TEST_CASE("mailbox mutation rebase preserves Hide over a stale server refresh",
          "[jmap][sync][mailbox][rebase]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    auto databaseContext = makeDatabaseContext();
    seedAccount(databaseContext.connection);
    seedMailboxState(databaseContext.connection);

    javelin::jmap::cache::MailboxRepository mailboxes{databaseContext.connection};
    javelin::jmap::sync::MailboxMutationJournal journal{databaseContext.connection, mailboxes};
    const javelin::jmap::sync::MailboxSubscriptionMutationRecord mutation{
        .mutationId = "hide-rebase",
        .operationGroupId = std::nullopt,
        .accountId = "account-1",
        .mailboxId = "mbx-inbox",
        .status = javelin::jmap::sync::MutationStatus::Pending,
        .beforeSubscribed = true,
        .afterSubscribed = false,
        .baseState = "mailbox-state-1",
        .acceptedState = std::nullopt,
        .errorJson = std::nullopt,
    };
    REQUIRE_FALSE(journal.queue(mutation).has_value());

    auto staleMailbox = loadMailboxFixture();
    staleMailbox.isSubscribed = true;
    auto transactionResult = javelin::jmap::cache::DatabaseTransaction::begin(
        databaseContext.connection, QStringLiteral("Apply stale mailbox refresh"));
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseTransaction>(transactionResult));
    auto transaction =
        std::get<javelin::jmap::cache::DatabaseTransaction>(std::move(transactionResult));
    REQUIRE_FALSE(mailboxes.replaceAll(transaction, "account-1", {staleMailbox}).has_value());
    REQUIRE_FALSE(journal.rebase(transaction, "account-1").has_value());
    REQUIRE_FALSE(transaction.commit().has_value());

    const auto projected = mailboxes.find("account-1", "mbx-inbox");
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::domain::Mailbox>>(projected));
    REQUIRE(std::get<std::optional<javelin::jmap::domain::Mailbox>>(projected).has_value());
    CHECK_FALSE(std::get<std::optional<javelin::jmap::domain::Mailbox>>(projected)->isSubscribed);
}

TEST_CASE("mailbox mutation recovery preserves ambiguous projection for reconciliation",
          "[jmap][sync][mailbox][recovery]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    auto databaseContext = makeDatabaseContext();
    seedAccount(databaseContext.connection);
    seedMailboxState(databaseContext.connection);

    javelin::jmap::cache::MailboxRepository mailboxes{databaseContext.connection};
    javelin::jmap::sync::MailboxMutationJournal journal{databaseContext.connection, mailboxes};
    const javelin::jmap::sync::MailboxSubscriptionMutationRecord mutation{
        .mutationId = "hide-recover",
        .operationGroupId = std::nullopt,
        .accountId = "account-1",
        .mailboxId = "mbx-inbox",
        .status = javelin::jmap::sync::MutationStatus::Pending,
        .beforeSubscribed = true,
        .afterSubscribed = false,
        .baseState = "mailbox-state-1",
        .acceptedState = std::nullopt,
        .errorJson = std::nullopt,
    };
    REQUIRE_FALSE(journal.queue(mutation).has_value());
    REQUIRE_FALSE(
        journal.transition(mutation, javelin::jmap::sync::MutationStatus::InFlight).has_value());

    javelin::jmap::sync::MutationJournalRepository generic{databaseContext.connection};
    const auto recovered = generic.recoverInFlight();
    REQUIRE(std::holds_alternative<std::size_t>(recovered));
    CHECK(std::get<std::size_t>(recovered) == 1);

    const auto active = journal.listActive("account-1");
    REQUIRE(
        std::holds_alternative<std::vector<javelin::jmap::sync::MailboxSubscriptionMutationRecord>>(
            active));
    const auto& records =
        std::get<std::vector<javelin::jmap::sync::MailboxSubscriptionMutationRecord>>(active);
    REQUIRE(records.size() == 1);
    CHECK(records.front().status == javelin::jmap::sync::MutationStatus::Unknown);
    const auto projected = mailboxes.find("account-1", "mbx-inbox");
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::domain::Mailbox>>(projected));
    REQUIRE(std::get<std::optional<javelin::jmap::domain::Mailbox>>(projected).has_value());
    CHECK_FALSE(std::get<std::optional<javelin::jmap::domain::Mailbox>>(projected)->isSubscribed);
}

TEST_CASE("mailbox create mutations project and reject atomically",
          "[jmap][sync][mailbox][create][consistency]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    auto databaseContext = makeDatabaseContext();
    seedAccount(databaseContext.connection);
    seedMailboxState(databaseContext.connection);

    javelin::jmap::cache::MailboxRepository mailboxes{databaseContext.connection};
    javelin::jmap::sync::MailboxMutationJournal journal{databaseContext.connection, mailboxes};
    const javelin::jmap::sync::MailboxCreateMutationRecord mutation{
        .mutationId = "create-1",
        .operationGroupId = std::nullopt,
        .accountId = "account-1",
        .creationId = "new-mailbox",
        .name = "Projects",
        .parentId = std::nullopt,
        .sortOrder = 0,
        .isSubscribed = true,
        .status = javelin::jmap::sync::MutationStatus::Pending,
        .baseState = "mailbox-state-1",
        .acceptedState = std::nullopt,
        .errorJson = std::nullopt,
    };

    REQUIRE_FALSE(journal.queue(mutation).has_value());
    QSqlQuery projected{databaseContext.connection.database()};
    REQUIRE(projected.exec(QStringLiteral(
        "SELECT name,is_subscribed FROM mailbox_create_projections WHERE mutation_id='create-1'")));
    REQUIRE(projected.next());
    CHECK(projected.value(0).toString() == QStringLiteral("Projects"));
    CHECK(projected.value(1).toBool());

    REQUIRE_FALSE(journal.reject(mutation).has_value());
    QSqlQuery removed{databaseContext.connection.database()};
    REQUIRE(removed.exec(QStringLiteral(
        "SELECT COUNT(*) FROM mailbox_create_projections WHERE mutation_id='create-1'")));
    REQUIRE(removed.next());
    CHECK(removed.value(0).toInt() == 0);
}

TEST_CASE("accepted mailbox create mutation replaces its pending projection",
          "[jmap][sync][mailbox][create][consistency]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    auto databaseContext = makeDatabaseContext();
    seedAccount(databaseContext.connection);
    seedMailboxState(databaseContext.connection);

    javelin::jmap::cache::MailboxRepository mailboxes{databaseContext.connection};
    javelin::jmap::sync::MailboxMutationJournal journal{databaseContext.connection, mailboxes};
    const javelin::jmap::sync::MailboxCreateMutationRecord mutation{
        .mutationId = "create-accepted",
        .operationGroupId = std::nullopt,
        .accountId = "account-1",
        .creationId = "new-mailbox",
        .name = "Projects",
        .parentId = std::nullopt,
        .sortOrder = 0,
        .isSubscribed = true,
        .status = javelin::jmap::sync::MutationStatus::Pending,
        .baseState = "mailbox-state-1",
        .acceptedState = std::nullopt,
        .errorJson = std::nullopt,
    };
    REQUIRE_FALSE(journal.queue(mutation).has_value());
    auto created = loadMailboxFixture();
    created.id = "mbx-projects";
    created.name = "Projects";
    created.role = std::nullopt;
    created.totalEmails = 0;
    created.unreadEmails = 0;
    created.totalThreads = 0;
    created.unreadThreads = 0;
    REQUIRE_FALSE(journal.accept(mutation, created, "mailbox-state-2").has_value());

    const auto stored = mailboxes.find("account-1", "mbx-projects");
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::domain::Mailbox>>(stored));
    REQUIRE(std::get<std::optional<javelin::jmap::domain::Mailbox>>(stored).has_value());
    CHECK(std::get<std::optional<javelin::jmap::domain::Mailbox>>(stored)->name == "Projects");
    const auto active = journal.listActiveCreates("account-1");
    REQUIRE(std::holds_alternative<std::vector<javelin::jmap::sync::MailboxCreateMutationRecord>>(
        active));
    CHECK(std::get<std::vector<javelin::jmap::sync::MailboxCreateMutationRecord>>(active).empty());
    javelin::jmap::cache::SyncStateRepository states{databaseContext.connection};
    const auto state =
        states.find({.accountId = "account-1", .objectType = "Mailbox", .queryKey = {}});
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::cache::SyncStateRecord>>(state));
    REQUIRE(std::get<std::optional<javelin::jmap::cache::SyncStateRecord>>(state).has_value());
    CHECK(std::get<std::optional<javelin::jmap::cache::SyncStateRecord>>(state)->stateToken ==
          "mailbox-state-2");
}

TEST_CASE("mailbox create projection survives stale refresh and crash recovery",
          "[jmap][sync][mailbox][create][rebase][recovery]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    auto databaseContext = makeDatabaseContext();
    seedAccount(databaseContext.connection);
    seedMailboxState(databaseContext.connection);

    javelin::jmap::cache::MailboxRepository mailboxes{databaseContext.connection};
    javelin::jmap::sync::MailboxMutationJournal journal{databaseContext.connection, mailboxes};
    const javelin::jmap::sync::MailboxCreateMutationRecord mutation{
        .mutationId = "create-recover",
        .operationGroupId = std::nullopt,
        .accountId = "account-1",
        .creationId = "new-mailbox",
        .name = "Projects",
        .parentId = std::nullopt,
        .sortOrder = 0,
        .isSubscribed = true,
        .status = javelin::jmap::sync::MutationStatus::Pending,
        .baseState = "mailbox-state-1",
        .acceptedState = std::nullopt,
        .errorJson = std::nullopt,
    };
    REQUIRE_FALSE(journal.queue(mutation).has_value());

    auto transactionResult = javelin::jmap::cache::DatabaseTransaction::begin(
        databaseContext.connection, QStringLiteral("Apply stale mailbox refresh"));
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseTransaction>(transactionResult));
    auto transaction =
        std::get<javelin::jmap::cache::DatabaseTransaction>(std::move(transactionResult));
    REQUIRE_FALSE(
        mailboxes.replaceAll(transaction, "account-1", {loadMailboxFixture()}).has_value());
    REQUIRE_FALSE(journal.rebase(transaction, "account-1").has_value());
    REQUIRE_FALSE(transaction.commit().has_value());

    REQUIRE_FALSE(
        journal.transition(mutation, javelin::jmap::sync::MutationStatus::InFlight).has_value());
    javelin::jmap::sync::MutationJournalRepository generic{databaseContext.connection};
    const auto recovered = generic.recoverInFlight();
    REQUIRE(std::holds_alternative<std::size_t>(recovered));
    CHECK(std::get<std::size_t>(recovered) == 1);

    const auto active = journal.listActiveCreates("account-1");
    REQUIRE(std::holds_alternative<std::vector<javelin::jmap::sync::MailboxCreateMutationRecord>>(
        active));
    const auto& records =
        std::get<std::vector<javelin::jmap::sync::MailboxCreateMutationRecord>>(active);
    REQUIRE(records.size() == 1);
    CHECK(records.front().status == javelin::jmap::sync::MutationStatus::Unknown);
    QSqlQuery projection{databaseContext.connection.database()};
    REQUIRE(projection.exec(QStringLiteral(
        "SELECT COUNT(*) FROM mailbox_create_projections WHERE mutation_id='create-recover'")));
    REQUIRE(projection.next());
    CHECK(projection.value(0).toInt() == 1);

    REQUIRE_FALSE(
        journal.retryCreateAtState(records.front(), {loadMailboxFixture()}, "mailbox-state-2")
            .has_value());
    const auto retried = journal.listActiveCreates("account-1");
    REQUIRE(std::holds_alternative<std::vector<javelin::jmap::sync::MailboxCreateMutationRecord>>(
        retried));
    const auto& retriedRecords =
        std::get<std::vector<javelin::jmap::sync::MailboxCreateMutationRecord>>(retried);
    REQUIRE(retriedRecords.size() == 1);
    CHECK(retriedRecords.front().status == javelin::jmap::sync::MutationStatus::Pending);
    CHECK(retriedRecords.front().baseState == std::optional<std::string>{"mailbox-state-2"});
}

TEST_CASE("mailbox journal payloads stored with quoted numbers read back after migration",
          "[jmap][sync][mailbox][migration]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    QTemporaryDir temporaryDir;
    REQUIRE(temporaryDir.isValid());
    const auto databasePath = temporaryDir.filePath(QStringLiteral("cache.sqlite3"));
    const auto fixtureConnection = makeConnectionName();
    {
        auto database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), fixtureConnection);
        database.setDatabaseName(databasePath);
        REQUIRE(database.open());
        const javelin::jmap::cache::MigrationRunner baseline{
            {javelin::jmap::cache::migrations::baselineStep()}};
        REQUIRE_FALSE(baseline.migrate(database).has_value());
        QSqlQuery query{database};
        REQUIRE(query.exec(QStringLiteral(
            "INSERT INTO accounts(account_id,email_address,session_url) VALUES"
            "('account-1','alice@example.com','https://mail.example.com/.well-known/jmap')")));
        REQUIRE(query.exec(QStringLiteral(
            "INSERT INTO mutation_journal(mutation_id,account_id,data_type,object_id,"
            "mutation_kind,status,payload_json,sequence) VALUES"
            "('create-1','account-1','Mailbox','new-1','mailbox_create','pending',"
            "'{\"name\":\"Projects\",\"parentId\":null,\"sortOrder\":\"7\",\"isSubscribed\":true}',"
            "1),"
            "('destroy-1','account-1','Mailbox','mailbox-1','mailbox_destroy','pending',"
            "'{\"beforeMailbox\":{\"id\":\"mailbox-1\",\"name\":\"Archive\",\"parentId\":null,"
            "\"role\":\"archive\",\"sortOrder\":\"3\",\"totalEmails\":\"12\","
            "\"unreadEmails\":\"2\",\"totalThreads\":\"9\",\"unreadThreads\":\"1\","
            "\"isSubscribed\":true,\"myRights\":{\"mayReadItems\":true,\"mayAddItems\":true,"
            "\"mayRemoveItems\":true,\"maySetSeen\":true,\"maySetKeywords\":true,"
            "\"mayCreateChild\":true,\"mayRename\":true,\"mayDelete\":true,"
            "\"maySubmit\":false}}}',2)")));
        query.finish();
        database.close();
    }
    QSqlDatabase::removeDatabase(fixtureConnection);

    auto opened = javelin::jmap::cache::DatabaseConnection::open({
        .connectionName = makeConnectionName(),
        .databasePath = databasePath,
    });
    if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&opened))
        FAIL(error->message.toStdString());
    auto connection = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));
    javelin::jmap::cache::MailboxRepository mailboxes{connection};
    const javelin::jmap::sync::MailboxMutationJournal journal{connection, mailboxes};

    const auto creates = journal.listActiveCreates("account-1");
    REQUIRE(std::holds_alternative<std::vector<javelin::jmap::sync::MailboxCreateMutationRecord>>(
        creates));
    const auto& create =
        std::get<std::vector<javelin::jmap::sync::MailboxCreateMutationRecord>>(creates);
    REQUIRE(create.size() == 1);
    CHECK(create.front().creationId == "new-1");
    CHECK(create.front().name == "Projects");
    CHECK_FALSE(create.front().parentId.has_value());
    CHECK(create.front().sortOrder == 7);

    const auto destroys = journal.listActiveDestroys("account-1");
    REQUIRE(std::holds_alternative<std::vector<javelin::jmap::sync::MailboxDestroyMutationRecord>>(
        destroys));
    const auto& destroy =
        std::get<std::vector<javelin::jmap::sync::MailboxDestroyMutationRecord>>(destroys);
    REQUIRE(destroy.size() == 1);
    CHECK(destroy.front().mailboxId == "mailbox-1");
    CHECK(destroy.front().beforeMailbox.role == std::optional<std::string>{"archive"});
    CHECK(destroy.front().beforeMailbox.sortOrder == 3);
    CHECK(destroy.front().beforeMailbox.totalEmails == 12);
    CHECK(destroy.front().beforeMailbox.unreadThreads == 1);
    CHECK_FALSE(destroy.front().beforeMailbox.myRights.maySubmit);
    CHECK(destroy.front().beforeMailbox.myRights.mayDelete);
}

TEST_CASE("mailbox destroy mutations project and reject atomically",
          "[jmap][sync][mailbox][destroy][consistency]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    auto databaseContext = makeDatabaseContext();
    seedAccount(databaseContext.connection);
    seedMailboxState(databaseContext.connection);

    auto before = loadMailboxFixture();
    javelin::jmap::cache::MailboxRepository mailboxes{databaseContext.connection};
    javelin::jmap::sync::MailboxMutationJournal journal{databaseContext.connection, mailboxes};
    const javelin::jmap::sync::MailboxDestroyMutationRecord mutation{
        .mutationId = "destroy-1",
        .operationGroupId = std::nullopt,
        .accountId = "account-1",
        .mailboxId = before.id,
        .status = javelin::jmap::sync::MutationStatus::Pending,
        .beforeMailbox = before,
        .baseState = "mailbox-state-1",
        .acceptedState = std::nullopt,
        .errorJson = std::nullopt,
    };

    REQUIRE_FALSE(journal.queue(mutation).has_value());
    const auto projected = mailboxes.find("account-1", before.id);
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::domain::Mailbox>>(projected));
    CHECK_FALSE(std::get<std::optional<javelin::jmap::domain::Mailbox>>(projected).has_value());

    REQUIRE_FALSE(journal.reject(mutation).has_value());
    const auto restored = mailboxes.find("account-1", before.id);
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::domain::Mailbox>>(restored));
    REQUIRE(std::get<std::optional<javelin::jmap::domain::Mailbox>>(restored).has_value());
    const auto& value = *std::get<std::optional<javelin::jmap::domain::Mailbox>>(restored);
    CHECK(value.name == before.name);
    CHECK(value.totalEmails == before.totalEmails);
    CHECK(value.myRights.mayReadItems == before.myRights.mayReadItems);
}

TEST_CASE("accepted mailbox destroy mutation advances state and clears journal",
          "[jmap][sync][mailbox][destroy][consistency]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    auto databaseContext = makeDatabaseContext();
    seedAccount(databaseContext.connection);
    seedMailboxState(databaseContext.connection);

    auto before = loadMailboxFixture();
    javelin::jmap::cache::MailboxRepository mailboxes{databaseContext.connection};
    javelin::jmap::sync::MailboxMutationJournal journal{databaseContext.connection, mailboxes};
    const javelin::jmap::sync::MailboxDestroyMutationRecord mutation{
        .mutationId = "destroy-accepted",
        .operationGroupId = std::nullopt,
        .accountId = "account-1",
        .mailboxId = before.id,
        .status = javelin::jmap::sync::MutationStatus::Pending,
        .beforeMailbox = before,
        .baseState = "mailbox-state-1",
        .acceptedState = std::nullopt,
        .errorJson = std::nullopt,
    };
    REQUIRE_FALSE(journal.queue(mutation).has_value());
    REQUIRE_FALSE(journal.accept(mutation, "mailbox-state-2").has_value());

    const auto active = journal.listActiveDestroys("account-1");
    REQUIRE(std::holds_alternative<std::vector<javelin::jmap::sync::MailboxDestroyMutationRecord>>(
        active));
    CHECK(std::get<std::vector<javelin::jmap::sync::MailboxDestroyMutationRecord>>(active).empty());
    const auto projected = mailboxes.find("account-1", before.id);
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::domain::Mailbox>>(projected));
    CHECK_FALSE(std::get<std::optional<javelin::jmap::domain::Mailbox>>(projected).has_value());

    javelin::jmap::cache::SyncStateRepository states{databaseContext.connection};
    const auto state =
        states.find({.accountId = "account-1", .objectType = "Mailbox", .queryKey = {}});
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::cache::SyncStateRecord>>(state));
    REQUIRE(std::get<std::optional<javelin::jmap::cache::SyncStateRecord>>(state).has_value());
    CHECK(std::get<std::optional<javelin::jmap::cache::SyncStateRecord>>(state)->stateToken ==
          "mailbox-state-2");
}

TEST_CASE("mailbox mutation rebase preserves destroy over a stale server refresh",
          "[jmap][sync][mailbox][destroy][rebase]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    auto databaseContext = makeDatabaseContext();
    seedAccount(databaseContext.connection);
    seedMailboxState(databaseContext.connection);

    auto before = loadMailboxFixture();
    javelin::jmap::cache::MailboxRepository mailboxes{databaseContext.connection};
    javelin::jmap::sync::MailboxMutationJournal journal{databaseContext.connection, mailboxes};
    const javelin::jmap::sync::MailboxDestroyMutationRecord mutation{
        .mutationId = "destroy-rebase",
        .operationGroupId = std::nullopt,
        .accountId = "account-1",
        .mailboxId = before.id,
        .status = javelin::jmap::sync::MutationStatus::Pending,
        .beforeMailbox = before,
        .baseState = "mailbox-state-1",
        .acceptedState = std::nullopt,
        .errorJson = std::nullopt,
    };
    REQUIRE_FALSE(journal.queue(mutation).has_value());

    auto transactionResult = javelin::jmap::cache::DatabaseTransaction::begin(
        databaseContext.connection, QStringLiteral("Apply stale mailbox refresh"));
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseTransaction>(transactionResult));
    auto transaction =
        std::get<javelin::jmap::cache::DatabaseTransaction>(std::move(transactionResult));
    REQUIRE_FALSE(mailboxes.replaceAll(transaction, "account-1", {before}).has_value());
    REQUIRE_FALSE(journal.rebase(transaction, "account-1").has_value());
    REQUIRE_FALSE(transaction.commit().has_value());

    const auto projected = mailboxes.find("account-1", before.id);
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::domain::Mailbox>>(projected));
    CHECK_FALSE(std::get<std::optional<javelin::jmap::domain::Mailbox>>(projected).has_value());
}

TEST_CASE("mailbox destroy recovery preserves ambiguous projection for reconciliation",
          "[jmap][sync][mailbox][destroy][recovery]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    auto databaseContext = makeDatabaseContext();
    seedAccount(databaseContext.connection);
    seedMailboxState(databaseContext.connection);

    auto before = loadMailboxFixture();
    javelin::jmap::cache::MailboxRepository mailboxes{databaseContext.connection};
    javelin::jmap::sync::MailboxMutationJournal journal{databaseContext.connection, mailboxes};
    const javelin::jmap::sync::MailboxDestroyMutationRecord mutation{
        .mutationId = "destroy-recover",
        .operationGroupId = std::nullopt,
        .accountId = "account-1",
        .mailboxId = before.id,
        .status = javelin::jmap::sync::MutationStatus::Pending,
        .beforeMailbox = before,
        .baseState = "mailbox-state-1",
        .acceptedState = std::nullopt,
        .errorJson = std::nullopt,
    };
    REQUIRE_FALSE(journal.queue(mutation).has_value());
    REQUIRE_FALSE(
        journal.transition(mutation, javelin::jmap::sync::MutationStatus::InFlight).has_value());

    javelin::jmap::sync::MutationJournalRepository generic{databaseContext.connection};
    const auto recovered = generic.recoverInFlight();
    REQUIRE(std::holds_alternative<std::size_t>(recovered));
    CHECK(std::get<std::size_t>(recovered) == 1);

    const auto active = journal.listActiveDestroys("account-1");
    REQUIRE(std::holds_alternative<std::vector<javelin::jmap::sync::MailboxDestroyMutationRecord>>(
        active));
    const auto& records =
        std::get<std::vector<javelin::jmap::sync::MailboxDestroyMutationRecord>>(active);
    REQUIRE(records.size() == 1);
    CHECK(records.front().status == javelin::jmap::sync::MutationStatus::Unknown);
    const auto projected = mailboxes.find("account-1", before.id);
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::domain::Mailbox>>(projected));
    CHECK_FALSE(std::get<std::optional<javelin::jmap::domain::Mailbox>>(projected).has_value());
}

TEST_CASE("authoritative email mutation queues for an uncached server message without fabricating "
          "cache data",
          "[jmap][sync][consistency]")
{
    ApplicationGuard application;
    Q_UNUSED(application);

    auto databaseContext = makeDatabaseContext();
    seedAccount(databaseContext.connection);

    const auto queued = javelin::jmap::sync::queueEmailMutation(
        databaseContext.connection, "account-1",
        javelin::jmap::EmailMailboxMutation{
            .emailId = "server-only",
            .addMailboxIds = {},
            .removeMailboxIds = {},
            .addKeywords = {},
            .removeKeywords = {"project-x"},
            .operationGroupId = "tag-delete:test",
            .ifInState = std::nullopt,
            .authoritativeMailboxIds = std::vector<std::string>{"mbx-inbox"},
            .authoritativeKeywords = std::vector<std::string>{"$seen", "project-x"},
        });
    REQUIRE(std::holds_alternative<javelin::jmap::QueuedEmailMutation>(queued));

    javelin::jmap::cache::EmailRepository emails{databaseContext.connection};
    const auto cached = emails.find("account-1", "server-only");
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::domain::Email>>(cached));
    CHECK_FALSE(std::get<std::optional<javelin::jmap::domain::Email>>(cached).has_value());

    javelin::jmap::sync::EmailMutationJournal journal{databaseContext.connection};
    const auto records = journal.listForOperationGroup("account-1", "tag-delete:test");
    REQUIRE(std::holds_alternative<std::vector<javelin::jmap::sync::EmailMutationRecord>>(records));
    const auto& mutations =
        std::get<std::vector<javelin::jmap::sync::EmailMutationRecord>>(records);
    REQUIRE(mutations.size() == 1);
    CHECK(mutations.front().patch.removeKeywords == std::vector<std::string>{"project-x"});
    CHECK(mutations.front().baseMailboxIds == std::vector<std::string>{"mbx-inbox"});
    CHECK(mutations.front().baseKeywords == std::vector<std::string>{"$seen", "project-x"});
}

TEST_CASE("pending email patch merge reapplies local mailbox and keyword deltas", "[jmap][sync]")
{
    auto email = loadEmailFixture();
    const std::vector pendingActions{
        javelin::jmap::sync::EmailMutationRecord{
            .mutationId = "action-1",
            .operationGroupId = std::nullopt,
            .accountId = "account-1",
            .status = javelin::jmap::sync::MutationStatus::Pending,
            .patch =
                {
                    .emailId = "eml-1",
                    .addMailboxIds = {"mbx-projects"},
                    .removeMailboxIds = {"mbx-inbox"},
                    .addKeywords = {"$draft"},
                    .removeKeywords = {"$flagged"},
                },
            .baseMailboxIds = std::nullopt,
            .baseKeywords = std::nullopt,
            .baseState = std::nullopt,
            .acceptedState = std::nullopt,
            .errorJson = std::nullopt,
        },
        javelin::jmap::sync::EmailMutationRecord{
            .mutationId = "action-2",
            .operationGroupId = std::nullopt,
            .accountId = "account-1",
            .status = javelin::jmap::sync::MutationStatus::InFlight,
            .patch =
                {
                    .emailId = "eml-1",
                    .addMailboxIds = {"mbx-archive"},
                    .removeMailboxIds = {},
                    .addKeywords = {"$seen"},
                    .removeKeywords = {},
                },
            .baseMailboxIds = std::nullopt,
            .baseKeywords = std::nullopt,
            .baseState = std::nullopt,
            .acceptedState = std::nullopt,
            .errorJson = std::nullopt,
        },
    };

    const auto merged = javelin::jmap::sync::projectEmailMutations(email, pendingActions);
    CHECK(merged.mailboxIds == std::vector<std::string>{"mbx-archive", "mbx-projects"});
    CHECK(merged.keywords == std::vector<std::string>{"$draft", "$seen"});
}

TEST_CASE("generic mutation journal scopes lifecycle records by data type", "[jmap][sync]")
{
    ApplicationGuard application;
    Q_UNUSED(application);

    auto databaseContext = makeDatabaseContext();
    seedAccount(databaseContext.connection);

    javelin::jmap::sync::MutationJournalRepository repository{databaseContext.connection};
    REQUIRE_FALSE(repository
                      .put({
                          .mutationId = "contact-1",
                          .operationGroupId = "group-1",
                          .domain = {.accountId = "account-1", .dataType = "ContactCard"},
                          .objectId = "card-1",
                          .mutationKind = "contact_patch",
                          .status = javelin::jmap::sync::MutationStatus::Pending,
                          .payloadJson = R"({"name":"Alice"})",
                          .baseState = "state-1",
                          .acceptedState = std::nullopt,
                          .errorJson = std::nullopt,
                      })
                      .has_value());
    REQUIRE_FALSE(repository
                      .put({
                          .mutationId = "event-1",
                          .operationGroupId = std::nullopt,
                          .domain = {.accountId = "account-1", .dataType = "CalendarEvent"},
                          .objectId = "event-1",
                          .mutationKind = "calendar_patch",
                          .status = javelin::jmap::sync::MutationStatus::Pending,
                          .payloadJson = R"({"title":"Review"})",
                          .baseState = "state-2",
                          .acceptedState = std::nullopt,
                          .errorJson = std::nullopt,
                      })
                      .has_value());

    const auto contacts =
        repository.listByStatus({.accountId = "account-1", .dataType = "ContactCard"},
                                javelin::jmap::sync::MutationStatus::Pending, 10);
    REQUIRE(std::holds_alternative<std::vector<javelin::jmap::sync::MutationRecord>>(contacts));
    const auto& records = std::get<std::vector<javelin::jmap::sync::MutationRecord>>(contacts);
    REQUIRE(records.size() == 1);
    CHECK(records.front().mutationId == "contact-1");
    CHECK(records.front().operationGroupId == std::optional<std::string>{"group-1"});
    CHECK(records.front().baseState == std::optional<std::string>{"state-1"});

    const auto grouped = repository.listForOperationGroup(
        {.accountId = "account-1", .dataType = "ContactCard"}, "group-1");
    REQUIRE(std::holds_alternative<std::vector<javelin::jmap::sync::MutationRecord>>(grouped));
    const auto& groupedRecords =
        std::get<std::vector<javelin::jmap::sync::MutationRecord>>(grouped);
    REQUIRE(groupedRecords.size() == 1);
    CHECK(groupedRecords.front().mutationId == "contact-1");

    const auto wrongDomain = repository.listForOperationGroup(
        {.accountId = "account-1", .dataType = "CalendarEvent"}, "group-1");
    REQUIRE(std::holds_alternative<std::vector<javelin::jmap::sync::MutationRecord>>(wrongDomain));
    CHECK(std::get<std::vector<javelin::jmap::sync::MutationRecord>>(wrongDomain).empty());
}

TEST_CASE("generic mutation journal preserves ambiguous outcomes across recovery", "[jmap][sync]")
{
    ApplicationGuard application;
    Q_UNUSED(application);

    auto databaseContext = makeDatabaseContext();
    seedAccount(databaseContext.connection);

    javelin::jmap::sync::MutationJournalRepository repository{databaseContext.connection};
    REQUIRE_FALSE(repository
                      .put({
                          .mutationId = "email-1",
                          .operationGroupId = std::nullopt,
                          .domain = {.accountId = "account-1", .dataType = "Email"},
                          .objectId = "eml-1",
                          .mutationKind = "email_patch",
                          .status = javelin::jmap::sync::MutationStatus::InFlight,
                          .payloadJson = R"({"emailId":"eml-1"})",
                          .baseState = std::nullopt,
                          .acceptedState = std::nullopt,
                          .errorJson = std::nullopt,
                      })
                      .has_value());

    const auto recovered = repository.recoverInFlight();
    REQUIRE(std::holds_alternative<std::size_t>(recovered));
    CHECK(std::get<std::size_t>(recovered) == 1);

    const auto found = repository.find("email-1");
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::sync::MutationRecord>>(found));
    const auto& record = std::get<std::optional<javelin::jmap::sync::MutationRecord>>(found);
    REQUIRE(record.has_value());
    CHECK(record->status == javelin::jmap::sync::MutationStatus::Unknown);
    CHECK(javelin::jmap::sync::projectsOptimistically(record->status));

    REQUIRE_FALSE(
        repository.transition("email-1", javelin::jmap::sync::MutationStatus::Accepted, "state-3")
            .has_value());
    const auto accepted = repository.find("email-1");
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::sync::MutationRecord>>(accepted));
    REQUIRE(std::get<std::optional<javelin::jmap::sync::MutationRecord>>(accepted).has_value());
    CHECK(std::get<std::optional<javelin::jmap::sync::MutationRecord>>(accepted)->acceptedState ==
          std::optional<std::string>{"state-3"});
}

TEST_CASE("mutation journal preserves append order independently of mutation ids", "[jmap][sync]")
{
    ApplicationGuard application;
    Q_UNUSED(application);

    auto databaseContext = makeDatabaseContext();
    seedAccount(databaseContext.connection);
    javelin::jmap::sync::MutationJournalRepository repository{databaseContext.connection};
    const auto record = [](std::string mutationId, std::string payload)
    {
        return javelin::jmap::sync::MutationRecord{
            .mutationId = std::move(mutationId),
            .operationGroupId = std::nullopt,
            .domain = {.accountId = "account-1", .dataType = "Email"},
            .objectId = "eml-1",
            .mutationKind = "email_patch",
            .status = javelin::jmap::sync::MutationStatus::Pending,
            .payloadJson = std::move(payload),
            .baseState = std::nullopt,
            .acceptedState = std::nullopt,
            .errorJson = std::nullopt,
        };
    };

    REQUIRE_FALSE(repository.put(record("z-first", R"({"order":1})")).has_value());
    REQUIRE_FALSE(repository.put(record("a-second", R"({"order":2})")).has_value());

    const auto result =
        repository.listForObject({.accountId = "account-1", .dataType = "Email"}, "eml-1");
    REQUIRE(std::holds_alternative<std::vector<javelin::jmap::sync::MutationRecord>>(result));
    const auto& records = std::get<std::vector<javelin::jmap::sync::MutationRecord>>(result);
    REQUIRE(records.size() == 2);
    CHECK(records[0].mutationId == "z-first");
    CHECK(records[1].mutationId == "a-second");
    CHECK(records[0].sequence < records[1].sequence);
}

TEST_CASE("mutation journal append rejects duplicate ids and missing transitions", "[jmap][sync]")
{
    ApplicationGuard application;
    Q_UNUSED(application);

    auto databaseContext = makeDatabaseContext();
    seedAccount(databaseContext.connection);
    javelin::jmap::sync::MutationJournalRepository repository{databaseContext.connection};
    const javelin::jmap::sync::MutationRecord record{
        .mutationId = "immutable-1",
        .operationGroupId = std::nullopt,
        .domain = {.accountId = "account-1", .dataType = "Email"},
        .objectId = "eml-1",
        .mutationKind = "email_patch",
        .status = javelin::jmap::sync::MutationStatus::Pending,
        .payloadJson = R"({"value":1})",
        .baseState = std::nullopt,
        .acceptedState = std::nullopt,
        .errorJson = std::nullopt,
    };
    REQUIRE_FALSE(repository.put(record).has_value());
    auto duplicate = record;
    duplicate.payloadJson = R"({"value":2})";
    CHECK(repository.put(duplicate).has_value());
    CHECK(repository.transition("missing", javelin::jmap::sync::MutationStatus::Accepted)
              .has_value());

    const auto found = repository.find("immutable-1");
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::sync::MutationRecord>>(found));
    REQUIRE(std::get<std::optional<javelin::jmap::sync::MutationRecord>>(found).has_value());
    CHECK(std::get<std::optional<javelin::jmap::sync::MutationRecord>>(found)->payloadJson ==
          R"({"value":1})");
}

TEST_CASE(
    "Email mutation projection rolls back its journal record when cache materialization fails",
    "[jmap][sync][consistency]")
{
    ApplicationGuard application;
    Q_UNUSED(application);

    auto databaseContext = makeDatabaseContext();
    seedAccount(databaseContext.connection);
    QSqlQuery trigger{databaseContext.connection.database()};
    REQUIRE(trigger.exec(
        QStringLiteral("CREATE TRIGGER reject_email_projection BEFORE INSERT ON emails BEGIN "
                       "SELECT RAISE(ABORT,'projection rejected'); END")));

    auto projected = loadEmailFixture();
    projected.id = "eml-atomic";
    projected.mailboxIds = {"mbx-archive"};
    const javelin::jmap::sync::EmailMutationRecord record{
        .mutationId = "atomic-1",
        .operationGroupId = std::nullopt,
        .accountId = "account-1",
        .status = javelin::jmap::sync::MutationStatus::Pending,
        .patch =
            {
                .emailId = "eml-atomic",
                .addMailboxIds = {"mbx-archive"},
                .removeMailboxIds = {"mbx-inbox"},
                .addKeywords = {},
                .removeKeywords = {},
                .destroy = false,
            },
        .baseMailboxIds = std::vector<std::string>{"mbx-inbox"},
        .baseKeywords = std::vector<std::string>{},
        .baseState = std::nullopt,
        .acceptedState = std::nullopt,
        .errorJson = std::nullopt,
    };

    javelin::jmap::sync::EmailMutationJournal emailJournal{databaseContext.connection};
    REQUIRE(emailJournal.queue(record, projected).has_value());

    javelin::jmap::sync::MutationJournalRepository journal{databaseContext.connection};
    const auto found = journal.find("atomic-1");
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::sync::MutationRecord>>(found));
    CHECK_FALSE(std::get<std::optional<javelin::jmap::sync::MutationRecord>>(found).has_value());

    javelin::jmap::cache::EmailRepository emails{databaseContext.connection};
    const auto cached = emails.find("account-1", "eml-atomic");
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::domain::Email>>(cached));
    CHECK_FALSE(std::get<std::optional<javelin::jmap::domain::Email>>(cached).has_value());
}
