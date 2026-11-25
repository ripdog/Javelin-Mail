#include "jmap/sync/MailboxStateRefreshExecutor.h"
#include "FixtureReader.h"
#include "jmap/api/JmapMethodTransport.h"
#include "jmap/api/MethodCaller.h"
#include "jmap/api/MethodEnvelope.h"
#include "jmap/api/Transport.h"
#include "jmap/cache/MailboxReadRepository.h"
#include "jmap/cache/MailboxRepository.h"
#include "jmap/cache/SyncStateRepository.h"
#include "jmap/domain/MailEntityParsers.h"

#include <QCoroTask>

#include <QCoreApplication>
#include <QSqlQuery>
#include <QTemporaryDir>

#include <catch2/catch_test_macros.hpp>

#include <memory>
#include <optional>
#include <variant>
#include <vector>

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

    class FakeTransport final : public javelin::jmap::api::AbstractTransport
    {
      public:
        FakeTransport() : methodTransport(*this)
        {
        }

        [[nodiscard]] operator javelin::jmap::api::JmapMethodTransport&()
        {
            return methodTransport;
        }

        javelin::jmap::api::HttpJmapMethodTransport methodTransport;
        std::vector<javelin::jmap::api::HttpRequest> requests;
        std::vector<javelin::jmap::api::TransportResult> queuedResults;

        [[nodiscard]] QCoro::Task<javelin::jmap::api::TransportResult>
        send(javelin::jmap::api::HttpRequest request) override
        {
            requests.push_back(request);
            REQUIRE_FALSE(queuedResults.empty());

            auto result = std::move(queuedResults.front());
            queuedResults.erase(queuedResults.begin());
            co_return result;
        }
    };

    [[nodiscard]] QString makeConnectionName()
    {
        static int counter = 0;
        ++counter;
        return QStringLiteral("javelin-mailbox-state-refresh-%1").arg(counter);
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

    void seedAccount(javelin::jmap::cache::DatabaseConnection& connection,
                     const QString& accountId = QStringLiteral("account-1"))
    {
        QSqlQuery query{connection.database()};
        query.prepare(QStringLiteral(
            "INSERT INTO accounts (account_id, email_address, session_url, is_primary) "
            "VALUES (:account_id, :email_address, :session_url, :is_primary)"));
        query.bindValue(QStringLiteral(":account_id"), accountId);
        query.bindValue(QStringLiteral(":email_address"), QStringLiteral("alice@example.com"));
        query.bindValue(QStringLiteral(":session_url"),
                        QStringLiteral("https://mail.example.com/.well-known/jmap"));
        query.bindValue(QStringLiteral(":is_primary"), 1);
        REQUIRE(query.exec());
    }

    [[nodiscard]] javelin::jmap::api::ApiRequestContext makeRequestContext()
    {
        return javelin::jmap::api::ApiRequestContext{
            .credentials =
                {
                    .accountId = "account-1",
                    .emailAddress = "alice@example.com",
                    .sessionUrl = "https://mail.example.com/.well-known/jmap",
                    .token =
                        {
                            .accessToken = "access-token",
                            .refreshToken = std::nullopt,
                            .expiry = std::nullopt,
                        },
                },
            .apiUrl = "https://mail.example.com/jmap/api",
            .requestLimits = std::nullopt,
        };
    }

    [[nodiscard]] std::string
    serializeResponseEnvelope(const javelin::jmap::api::ResponseEnvelope& envelope)
    {
        const auto serialized = javelin::jmap::api::serializeResponseEnvelope(envelope);
        REQUIRE(serialized.has_value());
        return *serialized;
    }

    [[nodiscard]] std::string mailboxGetArguments(std::string state, std::string mailboxJson,
                                                  std::string accountId = "account-1")
    {
        return std::string{R"({"accountId":")"} + std::move(accountId) + R"(","state":")" +
               std::move(state) + R"(","list":[)" + std::move(mailboxJson) + R"(],"notFound":[]})";
    }

    [[nodiscard]] std::string updatedMailboxFixture()
    {
        auto updated = javelin::tests::loadFixture("jmap/entities/mailbox.json");
        const auto unreadPosition = updated.find("\"unreadEmails\": 7");
        REQUIRE(unreadPosition != std::string::npos);
        updated.replace(unreadPosition, std::string{"\"unreadEmails\": 7"}.size(),
                        "\"unreadEmails\": 8");

        const auto unreadThreadsPosition = updated.find("\"unreadThreads\": 5");
        REQUIRE(unreadThreadsPosition != std::string::npos);
        updated.replace(unreadThreadsPosition, std::string{"\"unreadThreads\": 5"}.size(),
                        "\"unreadThreads\": 6");
        return updated;
    }

} // namespace

TEST_CASE("mailbox state refresh executor bootstraps mailbox metadata",
          "[jmap][sync][mailbox-state]")
{
    ApplicationGuard application;
    Q_UNUSED(application);

    auto databaseContext = makeDatabaseContext();
    seedAccount(databaseContext.connection);

    FakeTransport transport;
    transport.queuedResults.push_back(javelin::jmap::api::HttpResponse{
        .statusCode = 200,
        .body = QByteArray::fromStdString(serializeResponseEnvelope({
            .methodResponses =
                {
                    javelin::jmap::api::MethodInvocation{
                        .name = "Mailbox/get",
                        .arguments = mailboxGetArguments(
                            "mailbox-state-1",
                            javelin::tests::loadFixture("jmap/entities/mailbox.json")),
                        .callId = "mailboxes",
                    },
                },
            .createdIds = std::nullopt,
            .sessionState = "session-state-1",
        })),
    });

    javelin::jmap::api::MethodCaller methodCaller{transport};
    javelin::jmap::sync::MailboxStateRefreshExecutor executor{databaseContext.connection,
                                                              methodCaller, makeRequestContext()};
    const auto result = QCoro::waitFor(executor.refresh("account-1"));

    REQUIRE(std::holds_alternative<javelin::jmap::sync::MailboxStateRefreshSummary>(result));
    const auto& summary = std::get<javelin::jmap::sync::MailboxStateRefreshSummary>(result);
    CHECK(summary.mailboxCount == 1);
    CHECK_FALSE(summary.usedIncrementalRefresh);
    CHECK(summary.changed);

    javelin::jmap::cache::MailboxReadRepository mailboxReader{databaseContext.connection};
    const auto mailboxTreeResult = mailboxReader.listMailboxTree("account-1");
    REQUIRE(std::holds_alternative<std::vector<javelin::jmap::cache::MailboxTreeItem>>(
        mailboxTreeResult));
    const auto& mailboxTree =
        std::get<std::vector<javelin::jmap::cache::MailboxTreeItem>>(mailboxTreeResult);
    REQUIRE(mailboxTree.size() == 1);
    CHECK(mailboxTree.front().id == "mbx-inbox");
    CHECK(mailboxTree.front().unreadEmails == 7);
}

TEST_CASE("mailbox state refresh uses remote account id while caching under local key",
          "[jmap][sync][mailbox-state][account-identity]")
{
    ApplicationGuard application;
    Q_UNUSED(application);

    auto databaseContext = makeDatabaseContext();
    seedAccount(databaseContext.connection, QStringLiteral("local-account"));

    FakeTransport transport;
    transport.queuedResults.push_back(javelin::jmap::api::HttpResponse{
        .statusCode = 200,
        .body = QByteArray::fromStdString(serializeResponseEnvelope({
            .methodResponses =
                {
                    javelin::jmap::api::MethodInvocation{
                        .name = "Mailbox/get",
                        .arguments = mailboxGetArguments(
                            "mailbox-state-1",
                            javelin::tests::loadFixture("jmap/entities/mailbox.json"), "u1"),
                        .callId = "mailboxes",
                    },
                },
            .createdIds = std::nullopt,
            .sessionState = "session-state-1",
        })),
    });

    javelin::jmap::api::MethodCaller methodCaller{transport};
    javelin::jmap::sync::MailboxStateRefreshExecutor executor{databaseContext.connection,
                                                              methodCaller, makeRequestContext()};
    const auto result = QCoro::waitFor(executor.refresh("local-account", "u1"));

    REQUIRE(std::holds_alternative<javelin::jmap::sync::MailboxStateRefreshSummary>(result));
    REQUIRE(transport.requests.size() == 1);
    CHECK(transport.requests.front().body.contains("\"accountId\":\"u1\""));
    CHECK_FALSE(transport.requests.front().body.contains("\"accountId\":\"local-account\""));

    javelin::jmap::cache::MailboxReadRepository mailboxReader{databaseContext.connection};
    const auto localMailboxes = mailboxReader.listMailboxTree("local-account");
    REQUIRE(
        std::holds_alternative<std::vector<javelin::jmap::cache::MailboxTreeItem>>(localMailboxes));
    CHECK(std::get<std::vector<javelin::jmap::cache::MailboxTreeItem>>(localMailboxes).size() == 1);
    const auto remoteNamedCache = mailboxReader.listMailboxTree("u1");
    REQUIRE(std::holds_alternative<std::vector<javelin::jmap::cache::MailboxTreeItem>>(
        remoteNamedCache));
    CHECK(std::get<std::vector<javelin::jmap::cache::MailboxTreeItem>>(remoteNamedCache).empty());
}

TEST_CASE("mailbox state refresh executor applies mailbox changes", "[jmap][sync][mailbox-state]")
{
    ApplicationGuard application;
    Q_UNUSED(application);

    auto databaseContext = makeDatabaseContext();
    seedAccount(databaseContext.connection);

    javelin::jmap::cache::MailboxRepository mailboxRepository{databaseContext.connection};
    const auto parsedMailbox = javelin::jmap::domain::parseMailbox(
        javelin::tests::loadFixture("jmap/entities/mailbox.json"));
    REQUIRE(parsedMailbox.ok());
    REQUIRE(parsedMailbox.value.has_value());
    REQUIRE_FALSE(mailboxRepository.replaceAll("account-1", {*parsedMailbox.value}).has_value());

    javelin::jmap::cache::SyncStateRepository syncStateRepository{databaseContext.connection};
    REQUIRE_FALSE(syncStateRepository
                      .upsert({.accountId = "account-1", .objectType = "Mailbox", .queryKey = {}},
                              "mailbox-state-1")
                      .has_value());

    FakeTransport transport;
    transport.queuedResults
        .push_back(javelin::jmap::api::
                       HttpResponse{
                           .statusCode = 200,
                           .body =
                               QByteArray::fromStdString(
                                   serializeResponseEnvelope(
                                       {
                                           .methodResponses =
                                               {
                                                   javelin::jmap::api::MethodInvocation{
                                                       .name = "Mailbox/changes",
                                                       .arguments =
                                                           R"({"accountId":"account-1","oldState":"mailbox-state-1","newState":"mailbox-state-2","hasMoreChanges":false,"created":[],"updated":["mbx-inbox"],"destroyed":[]})",
                                                       .callId = "mailbox-changes",
                                                   },
                                                   javelin::
                                                       jmap::api::MethodInvocation{
                                                           .name = "Mailbox/get",
                                                           .arguments =
                                                               mailboxGetArguments(
                                                                   "mailbox-state-2", ""),
                                                           .callId = "created-mailboxes",
                                                       },
                                                   javelin::
                                                       jmap::
                                                           api::MethodInvocation{
                                                               .name = "Mailbox/get",
                                                               .arguments =
                                                                   mailboxGetArguments(
                                                                       "mailbox-state-2", updatedMailboxFixture()),
                                                               .callId = "updated-mailboxes",
                                                           },
                                               },
                                           .createdIds = std::nullopt,
                                           .sessionState = "session-state-2",
                                       })),
                       });

    javelin::jmap::api::MethodCaller methodCaller{transport};
    javelin::jmap::sync::MailboxStateRefreshExecutor executor{databaseContext.connection,
                                                              methodCaller, makeRequestContext()};
    const auto result = QCoro::waitFor(executor.refresh("account-1"));

    REQUIRE(std::holds_alternative<javelin::jmap::sync::MailboxStateRefreshSummary>(result));
    const auto& summary = std::get<javelin::jmap::sync::MailboxStateRefreshSummary>(result);
    CHECK(summary.mailboxCount == 1);
    CHECK(summary.usedIncrementalRefresh);
    CHECK(summary.changed);
    REQUIRE(transport.requests.size() == 1);
    const auto requestEnvelope =
        javelin::jmap::api::parseRequestEnvelope(transport.requests.front().body.toStdString());
    REQUIRE(requestEnvelope.ok());
    REQUIRE(requestEnvelope.value.has_value());
    REQUIRE(requestEnvelope.value->methodCalls.size() == 3);
    CHECK(requestEnvelope.value->methodCalls[0].name == "Mailbox/changes");
    CHECK(requestEnvelope.value->methodCalls[0].callId == "mailbox-changes");
    CHECK(requestEnvelope.value->methodCalls[1].name == "Mailbox/get");
    CHECK(requestEnvelope.value->methodCalls[1].callId == "created-mailboxes");
    CHECK(requestEnvelope.value->methodCalls[1].arguments.find(R"("#ids")") != std::string::npos);
    CHECK(requestEnvelope.value->methodCalls[1].arguments.find(R"("/created")") !=
          std::string::npos);
    CHECK(requestEnvelope.value->methodCalls[2].name == "Mailbox/get");
    CHECK(requestEnvelope.value->methodCalls[2].callId == "updated-mailboxes");
    CHECK(requestEnvelope.value->methodCalls[2].arguments.find(R"("#ids")") != std::string::npos);
    CHECK(requestEnvelope.value->methodCalls[2].arguments.find(R"("/updated")") !=
          std::string::npos);

    javelin::jmap::cache::MailboxReadRepository mailboxReader{databaseContext.connection};
    const auto mailboxTreeResult = mailboxReader.listMailboxTree("account-1");
    REQUIRE(std::holds_alternative<std::vector<javelin::jmap::cache::MailboxTreeItem>>(
        mailboxTreeResult));
    const auto& mailboxTree =
        std::get<std::vector<javelin::jmap::cache::MailboxTreeItem>>(mailboxTreeResult);
    REQUIRE(mailboxTree.size() == 1);
    CHECK(mailboxTree.front().unreadEmails == 8);
    CHECK(mailboxTree.front().unreadThreads == 6);
}

TEST_CASE("mailbox state refresh fetches a tree larger than maxObjectsInGet in chunks",
          "[jmap][sync][mailbox-state][limits]")
{
    ApplicationGuard application;
    Q_UNUSED(application);

    auto databaseContext = makeDatabaseContext();
    seedAccount(databaseContext.connection);

    const auto mailbox = [](const std::string& id, const std::string& name)
    {
        return std::string{R"({"id":")"} + id + R"(","name":")" + name +
               R"(","parentId":null,"role":null,"sortOrder":10,"totalEmails":0,"unreadEmails":0,"totalThreads":0,"unreadThreads":0,"isSubscribed":true,"myRights":{"mayReadItems":true,"mayAddItems":true,"mayRemoveItems":true,"maySetSeen":true,"maySetKeywords":true,"mayCreateChild":true,"mayRename":true,"mayDelete":true,"maySubmit":true}})";
    };
    const auto respond = [](std::string name, std::string arguments, std::string callId)
    {
        return javelin::jmap::api::HttpResponse{
            .statusCode = 200,
            .body = QByteArray::fromStdString(serializeResponseEnvelope({
                .methodResponses = {javelin::jmap::api::MethodInvocation{
                    .name = std::move(name),
                    .arguments = std::move(arguments),
                    .callId = std::move(callId),
                }},
                .createdIds = std::nullopt,
                .sessionState = "session-state-1",
            })),
        };
    };
    const auto query = [&](std::uint64_t position, std::string ids)
    {
        return respond(
            "Mailbox/query",
            R"({"accountId":"account-1","queryState":"q1","canCalculateChanges":false,"position":)" +
                std::to_string(position) + R"(,"ids":[)" + std::move(ids) + R"(],"total":3})",
            "mailbox-ids");
    };

    FakeTransport transport;
    transport.queuedResults.push_back(
        respond("error", R"({"type":"requestTooLarge"})", "mailboxes"));
    // First attempt: a Mailbox is created between the state read and the last chunk.
    transport.queuedResults.push_back(
        respond("Mailbox/get", mailboxGetArguments("ms-1", ""), "mailbox-state"));
    transport.queuedResults.push_back(query(0, R"("mbx-a","mbx-b")"));
    transport.queuedResults.push_back(query(2, R"("mbx-c")"));
    transport.queuedResults.push_back(
        respond("Mailbox/get",
                mailboxGetArguments("ms-1", mailbox("mbx-a", "A") + "," + mailbox("mbx-b", "B")),
                "mailbox-chunk"));
    transport.queuedResults.push_back(respond(
        "Mailbox/get", mailboxGetArguments("ms-2", mailbox("mbx-c", "C")), "mailbox-chunk"));
    // Second attempt is stable.
    transport.queuedResults.push_back(
        respond("Mailbox/get", mailboxGetArguments("ms-2", ""), "mailbox-state"));
    transport.queuedResults.push_back(query(0, R"("mbx-a","mbx-b")"));
    transport.queuedResults.push_back(query(2, R"("mbx-c")"));
    transport.queuedResults.push_back(
        respond("Mailbox/get",
                mailboxGetArguments("ms-2", mailbox("mbx-a", "A") + "," + mailbox("mbx-b", "B")),
                "mailbox-chunk"));
    transport.queuedResults.push_back(respond(
        "Mailbox/get", mailboxGetArguments("ms-2", mailbox("mbx-c", "C")), "mailbox-chunk"));

    auto context = makeRequestContext();
    context.requestLimits = javelin::jmap::api::CoreRequestLimits{
        .maxSizeRequest = 10'000'000,
        .maxConcurrentRequests = 4,
        .maxCallsInRequest = 16,
        .maxObjectsInGet = 2,
        .maxObjectsInSet = 2,
    };
    javelin::jmap::api::MethodCaller methodCaller{transport};
    javelin::jmap::sync::MailboxStateRefreshExecutor executor{databaseContext.connection,
                                                              methodCaller, context};
    const auto result = QCoro::waitFor(executor.refresh("account-1"));

    REQUIRE(std::holds_alternative<javelin::jmap::sync::MailboxStateRefreshSummary>(result));
    CHECK(std::get<javelin::jmap::sync::MailboxStateRefreshSummary>(result).mailboxCount == 3);
    CHECK(transport.queuedResults.empty());
    for (std::size_t index = 1; index < transport.requests.size(); ++index)
    {
        const auto body = transport.requests[index].body.toStdString();
        CAPTURE(index, body);
        CHECK(body.find(R"("ids":null)") == std::string::npos);
        CHECK(body.find(R"("mbx-a","mbx-b","mbx-c")") == std::string::npos);
    }

    javelin::jmap::cache::SyncStateRepository states{databaseContext.connection};
    const auto state =
        states.find({.accountId = "account-1", .objectType = "Mailbox", .queryKey = {}});
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::cache::SyncStateRecord>>(state));
    REQUIRE(std::get<std::optional<javelin::jmap::cache::SyncStateRecord>>(state).has_value());
    CHECK(std::get<std::optional<javelin::jmap::cache::SyncStateRecord>>(state)->stateToken ==
          "ms-2");
}

TEST_CASE("incremental mailbox refresh bounds Mailbox/changes by maxObjectsInGet",
          "[jmap][sync][mailbox-state][limits]")
{
    ApplicationGuard application;
    Q_UNUSED(application);

    auto databaseContext = makeDatabaseContext();
    seedAccount(databaseContext.connection);
    javelin::jmap::cache::SyncStateRepository states{databaseContext.connection};
    REQUIRE_FALSE(
        states.upsert({.accountId = "account-1", .objectType = "Mailbox", .queryKey = {}}, "ms-1")
            .has_value());

    FakeTransport transport;
    transport.queuedResults.push_back(javelin::jmap::api::HttpResponse{
        .statusCode = 200,
        .body = QByteArray::fromStdString(serializeResponseEnvelope({
            .methodResponses =
                {
                    {.name = "Mailbox/changes",
                     .arguments =
                         R"({"accountId":"account-1","oldState":"ms-1","newState":"ms-1","hasMoreChanges":false,"created":[],"updated":[],"destroyed":[]})",
                     .callId = "mailbox-changes"},
                    {.name = "Mailbox/get",
                     .arguments = mailboxGetArguments("ms-1", ""),
                     .callId = "created-mailboxes"},
                    {.name = "Mailbox/get",
                     .arguments = mailboxGetArguments("ms-1", ""),
                     .callId = "updated-mailboxes"},
                },
            .createdIds = std::nullopt,
            .sessionState = "session-state-1",
        })),
    });
    auto context = makeRequestContext();
    context.requestLimits = javelin::jmap::api::CoreRequestLimits{
        .maxSizeRequest = 10'000'000,
        .maxConcurrentRequests = 4,
        .maxCallsInRequest = 16,
        .maxObjectsInGet = 7,
        .maxObjectsInSet = 7,
    };
    javelin::jmap::api::MethodCaller methodCaller{transport};
    javelin::jmap::sync::MailboxStateRefreshExecutor executor{databaseContext.connection,
                                                              methodCaller, context};
    const auto result = QCoro::waitFor(executor.refresh("account-1"));
    REQUIRE(std::holds_alternative<javelin::jmap::sync::MailboxStateRefreshSummary>(result));
    CHECK(std::get<javelin::jmap::sync::MailboxStateRefreshSummary>(result).usedIncrementalRefresh);
    REQUIRE(transport.requests.size() == 1);
    CHECK(transport.requests.front().body.toStdString().find(R"("maxChanges":7)") !=
          std::string::npos);
}
