#include "jmap/AccountBootstrapClient.h"
#include "jmap/api/SessionRefreshClient.h"
#include "jmap/query/MailQueryClient.h"
#include "jmap/query/MailQueryMaterializer.h"
#include "jmap/sync/EmailMutationEngine.h"
#include "jmap/sync/MailDeltaRefreshExecutor.h"
#include "jmap/sync/MailboxQueryDescriptor.h"
#include "jmap/sync/MutationJournal.h"
#include <algorithm>

#include "FixtureReader.h"
#include "jmap/api/JmapMethodTransport.h"
#include "jmap/api/MethodEnvelope.h"
#include "jmap/api/Transport.h"
#include "jmap/cache/EmailRepository.h"
#include "jmap/cache/MailboxWindowRepository.h"
#include "jmap/cache/SessionRepository.h"
#include "jmap/cache/SyncStateRepository.h"

#include <QCoroTask>

#include <QCoreApplication>
#include <QSqlQuery>
#include <QTemporaryDir>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <functional>
#include <memory>
#include <utility>
#include <variant>
#include <vector>

namespace
{
    void ensureApplication()
    {
        if (QCoreApplication::instance() != nullptr)
        {
            return;
        }

        static int argc = 1;
        static char appName[] = "javelin-tests";
        static char* argv[] = {appName, nullptr};
        static QCoreApplication application(argc, argv);
        Q_UNUSED(application);
    }

    class FakeTransport final : public javelin::jmap::api::AbstractTransport
    {
      public:
        std::vector<javelin::jmap::api::TransportResult> queuedResults;
        std::vector<javelin::jmap::api::HttpRequest> requests;
        std::function<void(std::size_t)> onSend;

        [[nodiscard]] QCoro::Task<javelin::jmap::api::TransportResult>
        send(javelin::jmap::api::HttpRequest request) override
        {
            requests.push_back(std::move(request));
            if (onSend)
                onSend(requests.size());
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
        return QStringLiteral("javelin-core-session-refresh-%1").arg(counter);
    }

    [[nodiscard]] std::string
    serializeResponseEnvelope(const javelin::jmap::api::ResponseEnvelope& envelope)
    {
        const auto serialized = javelin::jmap::api::serializeResponseEnvelope(envelope);
        REQUIRE(serialized.has_value());
        return *serialized;
    }

    [[nodiscard]] std::string emailGetArguments(std::string_view accountId, std::string_view state,
                                                std::string_view emailJson)
    {
        return std::string{R"({"accountId":")"} + std::string{accountId} + R"(","state":")" +
               std::string{state} + R"(","list":[)" + std::string{emailJson} +
               R"(],"notFound":[]})";
    }

    [[nodiscard]] std::string emailFixtureWithIdentity(std::string_view emailId,
                                                       std::string_view threadId)
    {
        auto email = javelin::tests::loadFixture("jmap/entities/email.json");
        const auto idPosition = email.find(R"("id": "eml-1")");
        REQUIRE(idPosition != std::string::npos);
        email.replace(idPosition, std::string{R"("id": "eml-1")"}.size(),
                      R"("id": ")" + std::string{emailId} + '"');

        const auto threadPosition = email.find(R"("threadId": "thr-123")");
        REQUIRE(threadPosition != std::string::npos);
        email.replace(threadPosition, std::string{R"("threadId": "thr-123")"}.size(),
                      R"("threadId": ")" + std::string{threadId} + '"');
        return email;
    }

    [[nodiscard]] std::string unreadEmailFixture()
    {
        auto email = emailFixtureWithIdentity("eml-1", "thr-123");
        const auto seenPosition = email.find(R"("$seen": true)");
        REQUIRE(seenPosition != std::string::npos);
        email.replace(seenPosition, std::string{R"("$seen": true)"}.size(), R"("$seen": false)");
        return email;
    }

    [[nodiscard]] std::string emailFixtureWithSubject(std::string subject)
    {
        auto email = emailFixtureWithIdentity("eml-1", "thr-123");
        const auto subjectPosition = email.find(R"("subject": "Quarterly update")");
        REQUIRE(subjectPosition != std::string::npos);
        email.replace(subjectPosition, std::string{R"("subject": "Quarterly update")"}.size(),
                      R"("subject": ")" + std::move(subject) + '"');
        return email;
    }
} // namespace

TEST_CASE("SessionRefreshClient discovers and caches websocket capability",
          "[jmap][core][session][websocket]")
{
    ensureApplication();
    QTemporaryDir temporaryDir;
    REQUIRE(temporaryDir.isValid());

    auto opened = javelin::jmap::cache::DatabaseConnection::open({
        .connectionName = makeConnectionName(),
        .databasePath = temporaryDir.filePath(QStringLiteral("cache.sqlite3")),
    });
    if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&opened))
    {
        FAIL(error->message.toStdString());
    }
    auto database = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));

    FakeTransport transport;
    transport.queuedResults.push_back(javelin::jmap::api::HttpResponse{
        .statusCode = 200,
        .body = QByteArray::fromStdString(
            javelin::tests::loadFixture("jmap/session/websocket_session.json")),
    });
    javelin::jmap::api::HttpJmapMethodTransport methodTransport{transport};
    javelin::jmap::SessionRefreshClient sessionRefresh{database, transport};

    const auto result = QCoro::waitFor(sessionRefresh.refresh(
        {
            .sessionUrl = "https://mail.example.com/.well-known/jmap",
            .loginEmail = "alice@example.com",
            .apiKey = "access-token",
        },
        "connection-1", "u1", "u1"));

    REQUIRE(std::holds_alternative<javelin::jmap::SessionRefreshSummary>(result));
    const auto& summary = std::get<javelin::jmap::SessionRefreshSummary>(result);
    CHECK(summary.ownerAccountId == "u1");
    CHECK(summary.websocketAdvertised);
    CHECK(summary.websocketPushSupported);
    CHECK(summary.resolvedSessionUrl == "https://mail.example.com/.well-known/jmap");
    REQUIRE(transport.requests.size() == 1);
    CHECK(transport.requests.front().url ==
          QUrl{QStringLiteral("https://mail.example.com/.well-known/jmap")});

    javelin::jmap::cache::SessionRepository sessions{database};
    const auto loaded = sessions.load("u1");
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::api::Session>>(loaded));
    REQUIRE(std::get<std::optional<javelin::jmap::api::Session>>(loaded).has_value());
    const auto& session = *std::get<std::optional<javelin::jmap::api::Session>>(loaded);
    REQUIRE(session.capabilities.websocket.has_value());
    CHECK(session.capabilities.websocket->url == "wss://mail.example.com/jmap/ws");
    CHECK(session.capabilities.websocket->supportsPush);
}

TEST_CASE("AccountBootstrapClient does not invent an initial mailbox when none is configured",
          "[jmap][core][settings]")
{
    ensureApplication();
    QTemporaryDir temporaryDir;
    REQUIRE(temporaryDir.isValid());

    auto opened = javelin::jmap::cache::DatabaseConnection::open({
        .connectionName = makeConnectionName(),
        .databasePath = temporaryDir.filePath(QStringLiteral("cache.sqlite3")),
    });
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(opened));
    auto database = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));

    FakeTransport transport;
    transport.queuedResults.push_back(javelin::jmap::api::HttpResponse{
        .statusCode = 200,
        .body = QByteArray::fromStdString(
            javelin::tests::loadFixture("jmap/session/websocket_session.json")),
    });
    transport.queuedResults.push_back(javelin::jmap::api::HttpResponse{
        .statusCode = 200,
        .body = QByteArray::fromStdString(serializeResponseEnvelope({
            .methodResponses =
                {
                    {
                        .name = "Mailbox/get",
                        .arguments =
                            javelin::tests::loadFixture("jmap/method/mailbox_get_arguments.json"),
                        .callId = "mailboxes",
                    },
                    {
                        .name = "Email/get",
                        .arguments =
                            R"({"accountId":"u1","state":"email-state-1","list":[],"notFound":[]})",
                        .callId = "initial-email-state",
                    },
                },
            .createdIds = std::nullopt,
            .sessionState = "session-state-2",
        })),
    });
    javelin::jmap::api::HttpJmapMethodTransport methodTransport{transport};
    javelin::jmap::AccountBootstrapClient bootstrap{database, transport, methodTransport};

    const auto result = QCoro::waitFor(bootstrap.bootstrap(
        {
            .sessionUrl = "https://mail.example.com/.well-known/jmap",
            .loginEmail = "alice@example.com",
            .apiKey = "access-token",
        },
        "connection-1"));

    REQUIRE(std::holds_alternative<javelin::jmap::LiveRefreshSummary>(result));
    const auto& summary = std::get<javelin::jmap::LiveRefreshSummary>(result);
    CHECK_FALSE(summary.selectedMailboxId.has_value());
    CHECK(summary.emailCount == 0);
    REQUIRE(transport.requests.size() == 2);
    CHECK(transport.requests.back().body.contains("\"Mailbox/get\""));
    CHECK(transport.requests.back().body.contains("\"Email/get\""));
    CHECK(transport.requests.back().body.contains("\"ids\":[]"));
    CHECK_FALSE(transport.requests.back().body.contains("\"Email/query\""));

    javelin::jmap::cache::SyncStateRepository syncStates{database};
    const auto emailState =
        syncStates.find({.accountId = summary.accountId, .objectType = "Email", .queryKey = {}});
    REQUIRE(
        std::holds_alternative<std::optional<javelin::jmap::cache::SyncStateRecord>>(emailState));
    REQUIRE(std::get<std::optional<javelin::jmap::cache::SyncStateRecord>>(emailState).has_value());
    CHECK(std::get<std::optional<javelin::jmap::cache::SyncStateRecord>>(emailState)->stateToken ==
          "email-state-1");

    transport.queuedResults.push_back(javelin::jmap::api::HttpResponse{
        .statusCode = 200,
        .body = QByteArray::fromStdString(
            javelin::tests::loadFixture("jmap/session/websocket_session.json")),
    });
    transport.queuedResults.push_back(javelin::jmap::api::HttpResponse{
        .statusCode = 200,
        .body = QByteArray::fromStdString(serializeResponseEnvelope({
            .methodResponses =
                {
                    {
                        .name = "Mailbox/get",
                        .arguments =
                            javelin::tests::loadFixture("jmap/method/mailbox_get_arguments.json"),
                        .callId = "mailboxes",
                    },
                },
            .createdIds = std::nullopt,
            .sessionState = "session-state-3",
        })),
    });

    const auto repeatedResult = QCoro::waitFor(bootstrap.bootstrap(
        {
            .sessionUrl = "https://mail.example.com/.well-known/jmap",
            .loginEmail = "alice@example.com",
            .apiKey = "access-token",
        },
        "connection-1"));
    REQUIRE(std::holds_alternative<javelin::jmap::LiveRefreshSummary>(repeatedResult));
    REQUIRE(transport.requests.size() == 4);
    CHECK(transport.requests.back().body.contains("\"Mailbox/get\""));
    CHECK_FALSE(transport.requests.back().body.contains("\"Email/get\""));

    const auto repeatedEmailState =
        syncStates.find({.accountId = summary.accountId, .objectType = "Email", .queryKey = {}});
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::cache::SyncStateRecord>>(
        repeatedEmailState));
    REQUIRE(std::get<std::optional<javelin::jmap::cache::SyncStateRecord>>(repeatedEmailState)
                .has_value());
    CHECK(std::get<std::optional<javelin::jmap::cache::SyncStateRecord>>(repeatedEmailState)
              ->stateToken == "email-state-1");
}

TEST_CASE("AccountBootstrapClient baselines historical unread mail before configured window "
          "materialization",
          "[jmap][core][bootstrap][notification]")
{
    ensureApplication();
    QTemporaryDir temporaryDir;
    REQUIRE(temporaryDir.isValid());

    auto opened = javelin::jmap::cache::DatabaseConnection::open({
        .connectionName = makeConnectionName(),
        .databasePath = temporaryDir.filePath(QStringLiteral("cache.sqlite3")),
    });
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(opened));
    auto database = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));

    const auto unreadEmail = unreadEmailFixture();
    FakeTransport transport;
    transport.queuedResults.push_back(javelin::jmap::api::HttpResponse{
        .statusCode = 200,
        .body = QByteArray::fromStdString(
            javelin::tests::loadFixture("jmap/session/websocket_session.json")),
    });
    transport.queuedResults.push_back(javelin::jmap::api::HttpResponse{
        .statusCode = 200,
        .body = QByteArray::fromStdString(serializeResponseEnvelope({
            .methodResponses =
                {
                    {
                        .name = "Mailbox/get",
                        .arguments =
                            javelin::tests::loadFixture("jmap/method/mailbox_get_arguments.json"),
                        .callId = "mailboxes",
                    },
                    {
                        .name = "Email/get",
                        .arguments =
                            R"({"accountId":"u1","state":"email-state-1","list":[],"notFound":[]})",
                        .callId = "initial-email-state",
                    },
                },
            .createdIds = std::nullopt,
            .sessionState = "session-state-2",
        })),
    });
    transport.queuedResults
        .push_back(
            javelin::jmap::api::HttpResponse{
                .statusCode = 200,
                .body =
                    QByteArray::fromStdString(
                        serializeResponseEnvelope(
                            {
                                .methodResponses =
                                    {
                                        {
                                            .name = "Email/query",
                                            .arguments =
                                                R"({"accountId":"u1","queryState":"query-state-1","canCalculateChanges":true,"position":0,"ids":["eml-1"],"total":1})",
                                            .callId = "mailbox-query:mbx-inbox",
                                        },
                                        {
                                            .name = "Email/get",
                                            .arguments = emailGetArguments("u1", "email-state-1",
                                                                           unreadEmail),
                                            .callId = "thread-ids-get:mbx-inbox",
                                        },
                                        {
                                            .name = "Thread/get",
                                            .arguments =
                                                R"({"accountId":"u1","state":"thread-state-1","list":[{"id":"thr-123","emailIds":["eml-1"]}],"notFound":[]})",
                                            .callId = "threads-get",
                                        },
                                        {
                                            .name = "Email/get",
                                            .arguments =
                                                emailGetArguments("u1",
                                                                  "email-state-1", unreadEmail),
                                            .callId = "mailbox-emails-get",
                                        },
                                    },
                                .createdIds = std::nullopt,
                                .sessionState = "session-state-3",
                            })),
            });

    javelin::jmap::api::HttpJmapMethodTransport methodTransport{transport};
    javelin::jmap::AccountBootstrapClient bootstrap{database, transport, methodTransport};
    const auto result = QCoro::waitFor(bootstrap.bootstrap(
        {
            .sessionUrl = "https://mail.example.com/.well-known/jmap",
            .loginEmail = "alice@example.com",
            .apiKey = "access-token",
        },
        "connection-1", {}, {"mbx-inbox"}));

    REQUIRE(std::holds_alternative<javelin::jmap::LiveRefreshSummary>(result));
    const auto& summary = std::get<javelin::jmap::LiveRefreshSummary>(result);
    CHECK(summary.accountId == "u1");
    CHECK(summary.selectedMailboxId == std::optional<std::string>{"mbx-inbox"});
    CHECK(summary.emailCount == 1);
    REQUIRE(transport.requests.size() == 3);
    CHECK(transport.requests[1].body.contains("\"initial-email-state\""));
    CHECK(transport.requests[1].body.contains("\"ids\":[]"));
    CHECK_FALSE(transport.requests[1].body.contains("\"Email/query\""));
    CHECK(transport.requests[2].body.contains("\"Email/query\""));
    CHECK(transport.requests[2].body.contains("mbx-inbox"));

    javelin::jmap::cache::SyncStateRepository syncStates{database};
    const auto emailState =
        syncStates.find({.accountId = "u1", .objectType = "Email", .queryKey = {}});
    REQUIRE(
        std::holds_alternative<std::optional<javelin::jmap::cache::SyncStateRecord>>(emailState));
    REQUIRE(std::get<std::optional<javelin::jmap::cache::SyncStateRecord>>(emailState).has_value());
    CHECK(std::get<std::optional<javelin::jmap::cache::SyncStateRecord>>(emailState)->stateToken ==
          "email-state-1");

    const auto inboxQueryKey = javelin::jmap::sync::mailboxQueryKey({
        .mailboxId = "mbx-inbox",
        .sortProperty = "receivedAt",
        .isAscending = false,
        .collapseThreads = true,
    });
    javelin::jmap::cache::MailboxWindowRepository windows{database};
    const auto windowResult = windows.find("u1", inboxQueryKey, 0, 100);
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::cache::MailboxWindowRecord>>(
        windowResult));
    const auto& window =
        std::get<std::optional<javelin::jmap::cache::MailboxWindowRecord>>(windowResult);
    REQUIRE(window.has_value());
    CHECK(window->queryState == "query-state-1");
    CHECK(window->emailIds == std::vector<std::string>{"eml-1"});

    QSqlQuery notifications{database.database()};
    REQUIRE(notifications.exec(QStringLiteral(
        "SELECT (SELECT COUNT(*) FROM mail_notification_state WHERE account_id='u1'),"
        "(SELECT COUNT(*) FROM mail_notification_event_outbox WHERE account_id='u1')")));
    REQUIRE(notifications.next());
    CHECK(notifications.value(0).toInt() == 0);
    CHECK(notifications.value(1).toInt() == 0);
}

TEST_CASE("AccountBootstrapClient isolates identical remote account ids across connections",
          "[jmap][core][account-identity]")
{
    ensureApplication();
    QTemporaryDir temporaryDir;
    REQUIRE(temporaryDir.isValid());

    auto opened = javelin::jmap::cache::DatabaseConnection::open({
        .connectionName = makeConnectionName(),
        .databasePath = temporaryDir.filePath(QStringLiteral("cache.sqlite3")),
    });
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(opened));
    auto database = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));

    const auto queueBootstrapResponses = [](FakeTransport& transport)
    {
        transport.queuedResults.push_back(javelin::jmap::api::HttpResponse{
            .statusCode = 200,
            .body = QByteArray::fromStdString(
                javelin::tests::loadFixture("jmap/session/websocket_session.json")),
        });
        transport.queuedResults
            .push_back(
                javelin::jmap::api::HttpResponse{
                    .statusCode = 200,
                    .body =
                        QByteArray::fromStdString(
                            serializeResponseEnvelope(
                                {
                                    .methodResponses =
                                        {
                                            {
                                                .name = "Mailbox/get",
                                                .arguments = javelin::tests::loadFixture(
                                                    "jmap/method/mailbox_get_arguments.json"),
                                                .callId = "mailboxes",
                                            },
                                            {
                                                .name = "Email/get",
                                                .arguments =
                                                    R"({"accountId":"u1","state":"email-state-1","list":[],"notFound":[]})",
                                                .callId = "initial-email-state",
                                            },
                                        },
                                    .createdIds = std::nullopt,
                                    .sessionState = "session-state-2",
                                })),
                });
    };

    const javelin::jmap::LiveConnectionSettings settings{
        .sessionUrl = "https://mail.example.com/.well-known/jmap",
        .loginEmail = "alice@example.com",
        .apiKey = "access-token",
    };

    FakeTransport firstTransport;
    queueBootstrapResponses(firstTransport);
    javelin::jmap::api::HttpJmapMethodTransport firstMethodTransport{firstTransport};
    javelin::jmap::AccountBootstrapClient firstBootstrap{database, firstTransport,
                                                         firstMethodTransport};
    const auto firstResult = QCoro::waitFor(firstBootstrap.bootstrap(settings, "connection-a"));
    REQUIRE(std::holds_alternative<javelin::jmap::LiveRefreshSummary>(firstResult));
    const auto& firstSummary = std::get<javelin::jmap::LiveRefreshSummary>(firstResult);
    CHECK(firstSummary.accountId == "u1");

    FakeTransport secondTransport;
    queueBootstrapResponses(secondTransport);
    javelin::jmap::api::HttpJmapMethodTransport secondMethodTransport{secondTransport};
    javelin::jmap::AccountBootstrapClient secondBootstrap{database, secondTransport,
                                                          secondMethodTransport};
    const auto secondResult = QCoro::waitFor(secondBootstrap.bootstrap(settings, "connection-b"));
    REQUIRE(std::holds_alternative<javelin::jmap::LiveRefreshSummary>(secondResult));
    const auto& secondSummary = std::get<javelin::jmap::LiveRefreshSummary>(secondResult);
    CHECK(secondSummary.accountId != "u1");
    CHECK(secondSummary.accountId != firstSummary.accountId);

    REQUIRE(secondTransport.requests.size() == 2);
    CHECK(secondTransport.requests.back().body.contains("\"Mailbox/get\""));
    CHECK(secondTransport.requests.back().body.contains("\"accountId\":\"u1\""));
    CHECK_FALSE(secondTransport.requests.back().body.contains(
        QByteArray::fromStdString("\"accountId\":\"" + secondSummary.accountId + "\"")));
    REQUIRE(secondTransport.requests.front().authentication.has_value());
    CHECK(secondTransport.requests.front().authentication->accountId == "connection-b");

    QSqlQuery accounts{database.database()};
    REQUIRE(accounts.exec(
        QStringLiteral("SELECT account_id,connection_id,remote_account_id FROM accounts WHERE "
                       "remote_account_id='u1' ORDER BY connection_id")));
    REQUIRE(accounts.next());
    CHECK(accounts.value(0).toString() == QStringLiteral("u1"));
    CHECK(accounts.value(1).toString() == QStringLiteral("connection-a"));
    CHECK(accounts.value(2).toString() == QStringLiteral("u1"));
    REQUIRE(accounts.next());
    CHECK(accounts.value(0).toString() == QString::fromStdString(secondSummary.accountId));
    CHECK(accounts.value(1).toString() == QStringLiteral("connection-b"));
    CHECK(accounts.value(2).toString() == QStringLiteral("u1"));
    CHECK_FALSE(accounts.next());

    QSqlQuery secondMailboxes{database.database()};
    secondMailboxes.prepare(
        QStringLiteral("SELECT COUNT(*) FROM mailboxes WHERE account_id=:account_id"));
    secondMailboxes.bindValue(QStringLiteral(":account_id"),
                              QString::fromStdString(secondSummary.accountId));
    REQUIRE(secondMailboxes.exec());
    REQUIRE(secondMailboxes.next());
    CHECK(secondMailboxes.value(0).toInt() > 0);
}

TEST_CASE("MailQueryMaterializer mailbox pages use one requested-page envelope",
          "[jmap][query][pagination]")
{
    ensureApplication();
    QTemporaryDir temporaryDir;
    REQUIRE(temporaryDir.isValid());

    auto opened = javelin::jmap::cache::DatabaseConnection::open({
        .connectionName = makeConnectionName(),
        .databasePath = temporaryDir.filePath(QStringLiteral("cache.sqlite3")),
    });
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(opened));
    auto database = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));

    FakeTransport transport;
    transport.queuedResults.push_back(javelin::jmap::api::HttpResponse{
        .statusCode = 200,
        .body = QByteArray::fromStdString(
            javelin::tests::loadFixture("jmap/session/websocket_session.json")),
    });
    javelin::jmap::api::HttpJmapMethodTransport methodTransport{transport};
    javelin::jmap::SessionRefreshClient sessionRefresh{database, transport};
    javelin::jmap::MailQueryClient queryClient{database, methodTransport};
    javelin::jmap::MailQueryMaterializer queryMaterializer{database, queryClient};
    const javelin::jmap::LiveConnectionSettings settings{
        .sessionUrl = "https://mail.example.com/.well-known/jmap",
        .loginEmail = "alice@example.com",
        .apiKey = "access-token",
    };
    REQUIRE(std::holds_alternative<javelin::jmap::SessionRefreshSummary>(
        QCoro::waitFor(sessionRefresh.refresh(settings, "connection-1", "u1", "u1"))));

    const auto email = javelin::tests::loadFixture("jmap/entities/email.json");
    const auto emailGetArguments =
        std::string{R"({"accountId":"u1","state":"email-state-1","list":[)"} + email +
        R"(],"notFound":[]})";
    transport.queuedResults.push_back(javelin::jmap::api::HttpResponse{
        .statusCode = 200,
        .body = QByteArray::fromStdString(serializeResponseEnvelope({
            .methodResponses =
                {
                    {
                        .name = "Email/query",
                        .arguments =
                            R"({"accountId":"u1","queryState":"query-state-1","canCalculateChanges":true,"position":100,"ids":["eml-1"],"total":101,"limit":100})",
                        .callId = "page-query",
                    },
                    {
                        .name = "Email/get",
                        .arguments = emailGetArguments,
                        .callId = "page-representatives-get",
                    },
                    {
                        .name = "Thread/get",
                        .arguments =
                            R"({"accountId":"u1","state":"thread-state-1","list":[{"id":"thr-123","emailIds":["eml-1"]}],"notFound":[]})",
                        .callId = "page-threads-get",
                    },
                    {
                        .name = "Email/get",
                        .arguments = emailGetArguments,
                        .callId = "page-emails-get",
                    },
                },
            .createdIds = std::nullopt,
            .sessionState = "session-state-2",
        })),
    });

    const auto result =
        QCoro::waitFor(queryMaterializer.queryMailboxPage(settings, "u1", "mbx-inbox", 100));
    REQUIRE(std::holds_alternative<javelin::jmap::MailboxPageSummary>(result));
    const auto& page = std::get<javelin::jmap::MailboxPageSummary>(result);
    CHECK(page.offset == 100);
    CHECK(page.position == 100);
    CHECK(page.representativeCount == 1);
    CHECK(page.total == std::optional<std::size_t>{101});
    REQUIRE(page.results.size() == 1);
    CHECK(page.results.front().emailId == "eml-1");
    REQUIRE(transport.requests.size() == 2);
    CHECK(transport.requests.back().url ==
          QUrl{QStringLiteral("https://mail.example.com/jmap/api")});
}

TEST_CASE("MailQueryMaterializer rejects a delayed page after a newer Email delta commits",
          "[jmap][query][ordering][mail-cache-revision]")
{
    ensureApplication();
    QTemporaryDir temporaryDir;
    REQUIRE(temporaryDir.isValid());

    auto opened = javelin::jmap::cache::DatabaseConnection::open({
        .connectionName = makeConnectionName(),
        .databasePath = temporaryDir.filePath(QStringLiteral("cache.sqlite3")),
    });
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(opened));
    auto database = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));

    FakeTransport transport;
    transport.queuedResults.push_back(javelin::jmap::api::HttpResponse{
        .statusCode = 200,
        .body = QByteArray::fromStdString(
            javelin::tests::loadFixture("jmap/session/websocket_session.json")),
    });
    javelin::jmap::api::HttpJmapMethodTransport methodTransport{transport};
    javelin::jmap::SessionRefreshClient sessionRefresh{database, transport};
    javelin::jmap::MailQueryClient queryClient{database, methodTransport};
    javelin::jmap::MailQueryMaterializer queryMaterializer{database, queryClient};
    const javelin::jmap::LiveConnectionSettings settings{
        .sessionUrl = "https://mail.example.com/.well-known/jmap",
        .loginEmail = "alice@example.com",
        .apiKey = "access-token",
    };
    REQUIRE(std::holds_alternative<javelin::jmap::SessionRefreshSummary>(
        QCoro::waitFor(sessionRefresh.refresh(settings, "connection-1", "u1", "u1"))));

    javelin::jmap::domain::Email cached;
    cached.id = "eml-1";
    cached.blobId = "blob-old";
    cached.threadId = "thr-123";
    cached.mailboxIds = {"mbx-inbox"};
    cached.keywords = {"$seen"};
    cached.size = 1;
    cached.receivedAt = "2026-04-05T11:22:33Z";
    cached.subject = "Before delta";
    cached.preview = "Before delta";
    javelin::jmap::cache::EmailRepository emails{database};
    REQUIRE_FALSE(emails.upsertMany("u1", {cached}).has_value());
    javelin::jmap::cache::SyncStateRepository states{database};
    REQUIRE_FALSE(
        states.upsert({.accountId = "u1", .objectType = "Email", .queryKey = {}}, "email-state-1")
            .has_value());

    const auto staleEmail = emailFixtureWithSubject("Stale page");
    transport.queuedResults
        .push_back(
            javelin::jmap::api::HttpResponse{
                .statusCode = 200,
                .body =
                    QByteArray::fromStdString(
                        serializeResponseEnvelope(
                            {
                                .methodResponses =
                                    {
                                        {.name = "Email/query",
                                         .arguments =
                                             R"({"accountId":"u1","queryState":"query-stale","canCalculateChanges":true,"position":0,"ids":["eml-1"],"total":1,"limit":100})",
                                         .callId = "page-query"},
                                        {.name = "Email/get",
                                         .arguments =
                                             emailGetArguments("u1", "email-state-1", staleEmail),
                                         .callId = "page-representatives-get"},
                                        {.name = "Thread/get",
                                         .arguments =
                                             R"({"accountId":"u1","state":"thread-state-1","list":[{"id":"thr-123","emailIds":["eml-1"]}],"notFound":[]})",
                                         .callId = "page-threads-get"},
                                        {.name = "Email/get",
                                         .arguments =
                                             emailGetArguments("u1", "email-state-1", staleEmail),
                                         .callId = "page-emails-get"},
                                    },
                                .createdIds = std::nullopt,
                                .sessionState = "session-state-2",
                            })),
            });

    transport.onSend = [&database](const std::size_t requestNumber)
    {
        if (requestNumber != 2)
            return;

        FakeTransport deltaTransport;
        deltaTransport.queuedResults.push_back(javelin::jmap::api::HttpResponse{
            .statusCode = 200,
            .body = QByteArray::fromStdString(serializeResponseEnvelope({
                .methodResponses =
                    {
                        {.name = "Email/changes",
                         .arguments =
                             R"({"accountId":"u1","oldState":"email-state-1","newState":"email-state-2","hasMoreChanges":false,"created":[],"updated":["eml-1"],"destroyed":[]})",
                         .callId = "email-changes"},
                        {.name = "Email/get",
                         .arguments =
                             R"({"accountId":"u1","state":"email-state-2","list":[],"notFound":[]})",
                         .callId = "created-emails"},
                    },
                .createdIds = std::nullopt,
                .sessionState = "session-state-2",
            })),
        });
        const auto newerEmail = emailFixtureWithSubject("Newer delta");
        deltaTransport.queuedResults.push_back(javelin::jmap::api::HttpResponse{
            .statusCode = 200,
            .body = QByteArray::fromStdString(serializeResponseEnvelope({
                .methodResponses =
                    {
                        {.name = "Email/get",
                         .arguments = emailGetArguments("u1", "email-state-2", newerEmail),
                         .callId = "relevant-updated-emails"},
                    },
                .createdIds = std::nullopt,
                .sessionState = "session-state-2",
            })),
        });
        javelin::jmap::api::HttpJmapMethodTransport deltaMethodTransport{deltaTransport};
        javelin::jmap::api::MethodCaller caller{deltaMethodTransport};
        javelin::jmap::sync::MailDeltaRefreshExecutor deltaExecutor{
            database,
            caller,
            {.credentials = {.accountId = "u1",
                             .emailAddress = "alice@example.com",
                             .sessionUrl = "https://mail.example.com/.well-known/jmap",
                             .token = {.accessToken = "access-token",
                                       .refreshToken = std::nullopt,
                                       .expiry = std::nullopt}},
             .apiUrl = "https://mail.example.com/jmap/api",
             .requestLimits = std::nullopt}};
        const auto delta = QCoro::waitFor(deltaExecutor.refresh("u1", {.email = true}, "u1"));
        REQUIRE(std::holds_alternative<javelin::jmap::sync::MailDeltaRefreshSummary>(delta));
        CHECK(std::get<javelin::jmap::sync::MailDeltaRefreshSummary>(delta).emailChanged);
    };

    const auto result =
        QCoro::waitFor(queryMaterializer.queryMailboxPage(settings, "u1", "mbx-inbox", 0, 100));
    REQUIRE(std::holds_alternative<javelin::jmap::MailQueryMaterializationSuperseded>(result));

    const auto retained = emails.find("u1", "eml-1");
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::domain::Email>>(retained));
    REQUIRE(std::get<std::optional<javelin::jmap::domain::Email>>(retained).has_value());
    CHECK(std::get<std::optional<javelin::jmap::domain::Email>>(retained)->subject ==
          "Newer delta");
}

TEST_CASE("MailQueryMaterializer rejects a delayed page after Email mutation settlement",
          "[jmap][query][ordering][mail-cache-revision][mutation]")
{
    ensureApplication();
    QTemporaryDir temporaryDir;
    REQUIRE(temporaryDir.isValid());

    auto opened = javelin::jmap::cache::DatabaseConnection::open({
        .connectionName = makeConnectionName(),
        .databasePath = temporaryDir.filePath(QStringLiteral("cache.sqlite3")),
    });
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(opened));
    auto database = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));

    FakeTransport queryTransport;
    queryTransport.queuedResults.push_back(javelin::jmap::api::HttpResponse{
        .statusCode = 200,
        .body = QByteArray::fromStdString(
            javelin::tests::loadFixture("jmap/session/websocket_session.json")),
    });
    javelin::jmap::api::HttpJmapMethodTransport queryMethodTransport{queryTransport};
    javelin::jmap::SessionRefreshClient sessionRefresh{database, queryTransport};
    javelin::jmap::MailQueryClient queryClient{database, queryMethodTransport};
    javelin::jmap::MailQueryMaterializer queryMaterializer{database, queryClient};
    const javelin::jmap::LiveConnectionSettings settings{
        .sessionUrl = "https://mail.example.com/.well-known/jmap",
        .loginEmail = "alice@example.com",
        .apiKey = "access-token",
    };
    REQUIRE(std::holds_alternative<javelin::jmap::SessionRefreshSummary>(
        QCoro::waitFor(sessionRefresh.refresh(settings, "connection-1", "u1", "u1"))));

    javelin::jmap::domain::Email cached;
    cached.id = "eml-1";
    cached.blobId = "blob-1";
    cached.threadId = "thr-123";
    cached.mailboxIds = {"mbx-inbox"};
    cached.keywords = {"$seen"};
    cached.size = 1;
    cached.receivedAt = "2026-04-05T11:22:33Z";
    cached.subject = "Before mutation";
    cached.preview = "Before mutation";
    javelin::jmap::cache::EmailRepository emails{database};
    REQUIRE_FALSE(emails.upsertMany("u1", {cached}).has_value());
    javelin::jmap::cache::SyncStateRepository states{database};
    REQUIRE_FALSE(
        states.upsert({.accountId = "u1", .objectType = "Email", .queryKey = {}}, "email-state-1")
            .has_value());

    FakeTransport mutationTransport;
    mutationTransport.queuedResults.push_back(javelin::jmap::api::HttpResponse{
        .statusCode = 200,
        .body = QByteArray::fromStdString(serializeResponseEnvelope({
            .methodResponses =
                {
                    {.name = "Email/set",
                     .arguments =
                         R"({"accountId":"u1","oldState":"email-state-1","newState":"email-state-2","updated":{"eml-1":null},"notUpdated":{}})",
                     .callId = "queued-email-set"},
                },
            .createdIds = std::nullopt,
            .sessionState = "session-state-2",
        })),
    });
    javelin::jmap::api::HttpJmapMethodTransport mutationMethodTransport{mutationTransport};
    javelin::jmap::EmailMutationEngine mutationEngine{database, mutationMethodTransport};
    const auto queued =
        mutationEngine.queue("u1", {.emailId = "eml-1", .addKeywords = {"project-test"}});
    REQUIRE(std::holds_alternative<javelin::jmap::QueuedEmailMutation>(queued));

    const auto staleEmail = emailFixtureWithIdentity("eml-1", "thr-123");
    queryTransport.queuedResults
        .push_back(
            javelin::jmap::api::HttpResponse{
                .statusCode = 200,
                .body =
                    QByteArray::fromStdString(
                        serializeResponseEnvelope(
                            {
                                .methodResponses =
                                    {
                                        {.name = "Email/query",
                                         .arguments =
                                             R"({"accountId":"u1","queryState":"query-stale","canCalculateChanges":true,"position":0,"ids":["eml-1"],"total":1,"limit":100})",
                                         .callId = "page-query"},
                                        {.name = "Email/get",
                                         .arguments =
                                             emailGetArguments("u1", "email-state-1", staleEmail),
                                         .callId = "page-representatives-get"},
                                        {.name = "Thread/get",
                                         .arguments =
                                             R"({"accountId":"u1","state":"thread-state-1","list":[{"id":"thr-123","emailIds":["eml-1"]}],"notFound":[]})",
                                         .callId = "page-threads-get"},
                                        {.name = "Email/get",
                                         .arguments =
                                             emailGetArguments("u1", "email-state-1", staleEmail),
                                         .callId = "page-emails-get"},
                                    },
                                .createdIds = std::nullopt,
                                .sessionState = "session-state-2",
                            })),
            });

    queryTransport.onSend = [&](const std::size_t requestNumber)
    {
        if (requestNumber != 2)
            return;
        const auto settled = QCoro::waitFor(mutationEngine.submitPending(settings, "u1"));
        REQUIRE(std::holds_alternative<javelin::jmap::SubmittedEmailMutations>(settled));
        CHECK(std::get<javelin::jmap::SubmittedEmailMutations>(settled).updatedEmailCount == 1);
    };

    const auto result =
        QCoro::waitFor(queryMaterializer.queryMailboxPage(settings, "u1", "mbx-inbox", 0, 100));
    REQUIRE(std::holds_alternative<javelin::jmap::MailQueryMaterializationSuperseded>(result));

    const auto retained = emails.find("u1", "eml-1");
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::domain::Email>>(retained));
    REQUIRE(std::get<std::optional<javelin::jmap::domain::Email>>(retained).has_value());
    CHECK(std::ranges::contains(
        std::get<std::optional<javelin::jmap::domain::Email>>(retained)->keywords,
        std::string{"project-test"}));
}

TEST_CASE("MailQueryMaterializer collapsed page materializes representatives within get limits",
          "[jmap][core][pagination][thread-materialization]")
{
    ensureApplication();
    QTemporaryDir temporaryDir;
    REQUIRE(temporaryDir.isValid());

    auto opened = javelin::jmap::cache::DatabaseConnection::open({
        .connectionName = makeConnectionName(),
        .databasePath = temporaryDir.filePath(QStringLiteral("cache.sqlite3")),
    });
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(opened));
    auto database = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));

    auto tinySession = javelin::tests::loadFixture("jmap/session/websocket_session.json");
    const auto getLimitPosition = tinySession.find(R"("maxObjectsInGet": 500)");
    REQUIRE(getLimitPosition != std::string::npos);
    tinySession.replace(getLimitPosition, std::string{R"("maxObjectsInGet": 500)"}.size(),
                        R"("maxObjectsInGet": 2)");
    const auto setLimitPosition = tinySession.find(R"("maxObjectsInSet": 500)");
    REQUIRE(setLimitPosition != std::string::npos);
    tinySession.replace(setLimitPosition, std::string{R"("maxObjectsInSet": 500)"}.size(),
                        R"("maxObjectsInSet": 2)");

    FakeTransport transport;
    transport.queuedResults.push_back(javelin::jmap::api::HttpResponse{
        .statusCode = 200,
        .body = QByteArray::fromStdString(tinySession),
    });
    javelin::jmap::api::HttpJmapMethodTransport methodTransport{transport};
    javelin::jmap::SessionRefreshClient sessionRefresh{database, transport};
    javelin::jmap::MailQueryClient queryClient{database, methodTransport};
    javelin::jmap::MailQueryMaterializer queryMaterializer{database, queryClient};
    const javelin::jmap::LiveConnectionSettings settings{
        .sessionUrl = "https://mail.example.com/.well-known/jmap",
        .loginEmail = "alice@example.com",
        .apiKey = "access-token",
    };
    REQUIRE(std::holds_alternative<javelin::jmap::SessionRefreshSummary>(
        QCoro::waitFor(sessionRefresh.refresh(settings, "connection-1", "u1", "u1"))));

    const auto firstRepresentative = emailFixtureWithIdentity("eml-1", "thr-1");
    const auto secondRepresentative = emailFixtureWithIdentity("eml-4", "thr-2");
    transport.queuedResults.push_back(javelin::jmap::api::HttpResponse{
        .statusCode = 200,
        .body = QByteArray::fromStdString(serializeResponseEnvelope({
            .methodResponses =
                {
                    {
                        .name = "Email/query",
                        .arguments =
                            R"({"accountId":"u1","queryState":"query-state-1","canCalculateChanges":true,"position":100,"ids":["eml-1","eml-4"],"total":102,"limit":2})",
                        .callId = "page-query",
                    },
                    {
                        .name = "Email/get",
                        .arguments =
                            std::string{R"({"accountId":"u1","state":"email-state-1","list":[)"} +
                            firstRepresentative + ',' + secondRepresentative +
                            R"(],"notFound":[]})",
                        .callId = "page-representatives-get",
                    },
                },
            .createdIds = std::nullopt,
            .sessionState = "session-state-2",
        })),
    });

    const auto result =
        QCoro::waitFor(queryMaterializer.queryMailboxPage(settings, "u1", "mbx-inbox", 100));
    REQUIRE(std::holds_alternative<javelin::jmap::MailboxPageSummary>(result));
    const auto& page = std::get<javelin::jmap::MailboxPageSummary>(result);
    CHECK(page.position == 100);
    CHECK(page.returnedLimit == 2);
    CHECK(page.representativeCount == 2);
    CHECK(page.total == std::optional<std::size_t>{102});
    REQUIRE(page.results.size() == 2);
    CHECK(page.results[0].emailId == "eml-1");
    CHECK(page.results[1].emailId == "eml-4");
    CHECK_FALSE(page.results[0].globalThreadMessageCount.has_value());
    REQUIRE(transport.requests.size() == 2);

    const auto requestEnvelope =
        javelin::jmap::api::parseRequestEnvelope(transport.requests.back().body.toStdString());
    REQUIRE(requestEnvelope.ok());
    REQUIRE(requestEnvelope.value.has_value());
    REQUIRE(requestEnvelope.value->methodCalls.size() == 2);
    CHECK(requestEnvelope.value->methodCalls[0].arguments.find(R"("limit":2)") !=
          std::string::npos);
    CHECK(requestEnvelope.value->methodCalls[1].name == "Email/get");
    CHECK(requestEnvelope.value->methodCalls[1].arguments.find(
              R"("#ids":{"resultOf":"page-query","name":"Email/query","path":"/ids"})") !=
          std::string::npos);
}

TEST_CASE("Email/set method errors keep retryable and partially applied mutations",
          "[jmap][core][mutation][consistency]")
{
    ensureApplication();
    const auto [errorType, expectedStatus] = GENERATE(
        std::pair{std::string{"serverUnavailable"}, javelin::jmap::sync::MutationStatus::Pending},
        std::pair{std::string{"serverPartialFail"}, javelin::jmap::sync::MutationStatus::Unknown});
    QTemporaryDir temporaryDir;
    REQUIRE(temporaryDir.isValid());
    auto opened = javelin::jmap::cache::DatabaseConnection::open({
        .connectionName = makeConnectionName(),
        .databasePath = temporaryDir.filePath(QStringLiteral("cache.sqlite3")),
    });
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(opened));
    auto database = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));

    FakeTransport sessionTransport;
    sessionTransport.queuedResults.push_back(javelin::jmap::api::HttpResponse{
        .statusCode = 200,
        .body = QByteArray::fromStdString(
            javelin::tests::loadFixture("jmap/session/websocket_session.json")),
    });
    javelin::jmap::SessionRefreshClient sessionRefresh{database, sessionTransport};
    const javelin::jmap::LiveConnectionSettings settings{
        .sessionUrl = "https://mail.example.com/.well-known/jmap",
        .loginEmail = "alice@example.com",
        .apiKey = "access-token",
    };
    REQUIRE(std::holds_alternative<javelin::jmap::SessionRefreshSummary>(
        QCoro::waitFor(sessionRefresh.refresh(settings, "connection-1", "u1", "u1"))));

    javelin::jmap::domain::Email cached;
    cached.id = "eml-1";
    cached.blobId = "blob-1";
    cached.threadId = "thr-1";
    cached.mailboxIds = {"mbx-inbox"};
    cached.size = 1;
    cached.receivedAt = "2026-04-05T11:22:33Z";
    javelin::jmap::cache::EmailRepository emails{database};
    REQUIRE_FALSE(emails.upsertMany("u1", {cached}).has_value());

    FakeTransport mutationTransport;
    mutationTransport.queuedResults.push_back(javelin::jmap::api::HttpResponse{
        .statusCode = 200,
        .body = QByteArray::fromStdString(serializeResponseEnvelope({
            .methodResponses = {{.name = "error",
                                 .arguments = R"({"type":")" + errorType + R"("})",
                                 .callId = "queued-email-set"}},
            .createdIds = std::nullopt,
            .sessionState = "session-state-1",
        })),
    });
    javelin::jmap::api::HttpJmapMethodTransport mutationMethodTransport{mutationTransport};
    javelin::jmap::EmailMutationEngine mutationEngine{database, mutationMethodTransport};
    REQUIRE(std::holds_alternative<javelin::jmap::QueuedEmailMutation>(
        mutationEngine.queue("u1", {.emailId = "eml-1", .addKeywords = {"$flagged"}})));

    const auto submitted = QCoro::waitFor(mutationEngine.submitPending(settings, "u1"));
    CAPTURE(errorType);
    REQUIRE(std::holds_alternative<javelin::jmap::OperationError>(submitted));
    javelin::jmap::sync::MutationJournalRepository journal{database};
    const auto records =
        journal.listByStatus({.accountId = "u1", .dataType = "Email"}, expectedStatus, 10);
    REQUIRE(std::holds_alternative<std::vector<javelin::jmap::sync::MutationRecord>>(records));
    CHECK(std::get<std::vector<javelin::jmap::sync::MutationRecord>>(records).size() == 1);
    const auto projected = emails.find("u1", "eml-1");
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::domain::Email>>(projected));
    REQUIRE(std::get<std::optional<javelin::jmap::domain::Email>>(projected).has_value());
    CHECK(std::ranges::contains(
        std::get<std::optional<javelin::jmap::domain::Email>>(projected)->keywords,
        std::string{"$flagged"}));
}

TEST_CASE("Email/set server-set changes keep the Email state for the next refresh",
          "[jmap][core][mutation][consistency]")
{
    ensureApplication();
    const auto [updatedValue, expectedState] =
        GENERATE(std::pair{std::string{"null"}, std::string{"email-state-2"}},
                 std::pair{std::string{"{}"}, std::string{"email-state-2"}},
                 std::pair{std::string{R"({"keywords":{"project-test":true,"$seen":true}})"},
                           std::string{"email-state-1"}});
    CAPTURE(updatedValue);
    QTemporaryDir temporaryDir;
    REQUIRE(temporaryDir.isValid());
    auto opened = javelin::jmap::cache::DatabaseConnection::open({
        .connectionName = makeConnectionName(),
        .databasePath = temporaryDir.filePath(QStringLiteral("cache.sqlite3")),
    });
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(opened));
    auto database = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));

    FakeTransport sessionTransport;
    sessionTransport.queuedResults.push_back(javelin::jmap::api::HttpResponse{
        .statusCode = 200,
        .body = QByteArray::fromStdString(
            javelin::tests::loadFixture("jmap/session/websocket_session.json")),
    });
    javelin::jmap::SessionRefreshClient sessionRefresh{database, sessionTransport};
    const javelin::jmap::LiveConnectionSettings settings{
        .sessionUrl = "https://mail.example.com/.well-known/jmap",
        .loginEmail = "alice@example.com",
        .apiKey = "access-token",
    };
    REQUIRE(std::holds_alternative<javelin::jmap::SessionRefreshSummary>(
        QCoro::waitFor(sessionRefresh.refresh(settings, "connection-1", "u1", "u1"))));

    javelin::jmap::domain::Email cached;
    cached.id = "eml-1";
    cached.blobId = "blob-1";
    cached.threadId = "thr-1";
    cached.mailboxIds = {"mbx-inbox"};
    cached.size = 1;
    cached.receivedAt = "2026-04-05T11:22:33Z";
    javelin::jmap::cache::EmailRepository emails{database};
    REQUIRE_FALSE(emails.upsertMany("u1", {cached}).has_value());
    javelin::jmap::cache::SyncStateRepository states{database};
    REQUIRE_FALSE(
        states.upsert({.accountId = "u1", .objectType = "Email", .queryKey = {}}, "email-state-1")
            .has_value());

    FakeTransport mutationTransport;
    mutationTransport.queuedResults.push_back(javelin::jmap::api::HttpResponse{
        .statusCode = 200,
        .body = QByteArray::fromStdString(serializeResponseEnvelope({
            .methodResponses =
                {{.name = "Email/set",
                  .arguments =
                      R"({"accountId":"u1","oldState":"email-state-1","newState":"email-state-2","updated":{"eml-1":)" +
                      updatedValue + "}}",
                  .callId = "queued-email-set"}},
            .createdIds = std::nullopt,
            .sessionState = "session-state-1",
        })),
    });
    javelin::jmap::api::HttpJmapMethodTransport mutationMethodTransport{mutationTransport};
    javelin::jmap::EmailMutationEngine mutationEngine{database, mutationMethodTransport};
    REQUIRE(std::holds_alternative<javelin::jmap::QueuedEmailMutation>(
        mutationEngine.queue("u1", {.emailId = "eml-1", .addKeywords = {"project-test"}})));

    const auto submitted = QCoro::waitFor(mutationEngine.submitPending(settings, "u1"));
    REQUIRE(std::holds_alternative<javelin::jmap::SubmittedEmailMutations>(submitted));
    CHECK(std::get<javelin::jmap::SubmittedEmailMutations>(submitted).updatedEmailCount == 1);

    const auto state = states.find({.accountId = "u1", .objectType = "Email", .queryKey = {}});
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::cache::SyncStateRecord>>(state));
    REQUIRE(std::get<std::optional<javelin::jmap::cache::SyncStateRecord>>(state).has_value());
    CHECK(std::get<std::optional<javelin::jmap::cache::SyncStateRecord>>(state)->stateToken ==
          expectedState);
    const auto stored = emails.find("u1", "eml-1");
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::domain::Email>>(stored));
    REQUIRE(std::get<std::optional<javelin::jmap::domain::Email>>(stored).has_value());
    CHECK(std::ranges::contains(
        std::get<std::optional<javelin::jmap::domain::Email>>(stored)->keywords,
        std::string{"project-test"}));
}

TEST_CASE("Email/set notFound removes the Email and keeps the server reason",
          "[jmap][core][mutation][consistency]")
{
    ensureApplication();
    QTemporaryDir temporaryDir;
    REQUIRE(temporaryDir.isValid());
    auto opened = javelin::jmap::cache::DatabaseConnection::open({
        .connectionName = makeConnectionName(),
        .databasePath = temporaryDir.filePath(QStringLiteral("cache.sqlite3")),
    });
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(opened));
    auto database = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));

    FakeTransport sessionTransport;
    sessionTransport.queuedResults.push_back(javelin::jmap::api::HttpResponse{
        .statusCode = 200,
        .body = QByteArray::fromStdString(
            javelin::tests::loadFixture("jmap/session/websocket_session.json")),
    });
    javelin::jmap::SessionRefreshClient sessionRefresh{database, sessionTransport};
    const javelin::jmap::LiveConnectionSettings settings{
        .sessionUrl = "https://mail.example.com/.well-known/jmap",
        .loginEmail = "alice@example.com",
        .apiKey = "access-token",
    };
    REQUIRE(std::holds_alternative<javelin::jmap::SessionRefreshSummary>(
        QCoro::waitFor(sessionRefresh.refresh(settings, "connection-1", "u1", "u1"))));

    javelin::jmap::cache::EmailRepository emails{database};
    for (const auto* emailId : {"eml-gone", "eml-locked"})
    {
        javelin::jmap::domain::Email cached;
        cached.id = emailId;
        cached.blobId = std::string{"blob-"} + emailId;
        cached.threadId = std::string{"thr-"} + emailId;
        cached.mailboxIds = {"mbx-inbox"};
        cached.size = 1;
        cached.receivedAt = "2026-04-05T11:22:33Z";
        REQUIRE_FALSE(emails.upsertMany("u1", {cached}).has_value());
    }

    FakeTransport mutationTransport;
    mutationTransport.queuedResults.push_back(javelin::jmap::api::HttpResponse{
        .statusCode = 200,
        .body = QByteArray::fromStdString(serializeResponseEnvelope({
            .methodResponses =
                {{.name = "Email/set",
                  .arguments =
                      R"({"accountId":"u1","oldState":"email-state-1","newState":"email-state-1","notUpdated":{"eml-gone":{"type":"notFound"},"eml-locked":{"type":"forbidden","description":"read-only folder"}}})",
                  .callId = "queued-email-set"}},
            .createdIds = std::nullopt,
            .sessionState = "session-state-1",
        })),
    });
    javelin::jmap::api::HttpJmapMethodTransport mutationMethodTransport{mutationTransport};
    javelin::jmap::EmailMutationEngine mutationEngine{database, mutationMethodTransport};
    REQUIRE(std::holds_alternative<javelin::jmap::QueuedEmailMutation>(
        mutationEngine.queue("u1", {.emailId = "eml-gone", .addKeywords = {"$flagged"}})));
    REQUIRE(std::holds_alternative<javelin::jmap::QueuedEmailMutation>(
        mutationEngine.queue("u1", {.emailId = "eml-locked", .addKeywords = {"$flagged"}})));

    const auto submitted = QCoro::waitFor(mutationEngine.submitPending(settings, "u1"));
    REQUIRE(std::holds_alternative<javelin::jmap::SubmittedEmailMutations>(submitted));
    const auto& summary = std::get<javelin::jmap::SubmittedEmailMutations>(submitted);
    CHECK(summary.failedEmailCount == 2);
    CHECK(summary.settlementEffects.sourceIdentityChanged);
    const auto item = [&](std::string_view emailId)
    {
        const auto found = std::ranges::find(
            summary.items, emailId, &javelin::jmap::SubmittedEmailMutations::Item::emailId);
        REQUIRE(found != summary.items.end());
        return *found;
    };
    CHECK_FALSE(item("eml-gone").accepted);
    CHECK(item("eml-gone").error ==
          std::optional<std::string>{"Email/set rejected the object (notFound)."});
    CHECK(
        item("eml-locked").error ==
        std::optional<std::string>{"Email/set rejected the object (forbidden): read-only folder"});

    const auto gone = emails.find("u1", "eml-gone");
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::domain::Email>>(gone));
    CHECK_FALSE(std::get<std::optional<javelin::jmap::domain::Email>>(gone).has_value());
    const auto locked = emails.find("u1", "eml-locked");
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::domain::Email>>(locked));
    REQUIRE(std::get<std::optional<javelin::jmap::domain::Email>>(locked).has_value());
    CHECK_FALSE(std::ranges::contains(
        std::get<std::optional<javelin::jmap::domain::Email>>(locked)->keywords,
        std::string{"$flagged"}));

    javelin::jmap::sync::MutationJournalRepository journal{database};
    const auto rejected = journal.listByStatus({.accountId = "u1", .dataType = "Email"},
                                               javelin::jmap::sync::MutationStatus::Rejected, 10);
    REQUIRE(std::holds_alternative<std::vector<javelin::jmap::sync::MutationRecord>>(rejected));
    const auto active = journal.listByStatus({.accountId = "u1", .dataType = "Email"},
                                             javelin::jmap::sync::MutationStatus::Pending, 10);
    REQUIRE(std::holds_alternative<std::vector<javelin::jmap::sync::MutationRecord>>(active));
    CHECK(std::get<std::vector<javelin::jmap::sync::MutationRecord>>(active).empty());
}
