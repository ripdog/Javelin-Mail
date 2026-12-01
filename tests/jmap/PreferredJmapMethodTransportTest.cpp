#include "FixtureReader.h"
#include "jmap/api/JmapMethodTransport.h"
#include "jmap/api/MethodEnvelope.h"
#include "jmap/api/SessionParser.h"
#include "jmap/api/Transport.h"
#include "jmap/cache/SessionRepository.h"

#include <QCoroTask>

#include <QCoreApplication>
#include <QSqlQuery>
#include <QTemporaryDir>

#include <catch2/catch_test_macros.hpp>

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

    class FakeHttpTransport final : public javelin::jmap::api::AbstractTransport
    {
      public:
        std::size_t calls = 0;
        std::size_t invalidations = 0;
        std::string invalidatedAccountId;
        javelin::jmap::api::TransportResult result;

        void invalidateConnections(const std::string_view accountId) override
        {
            ++invalidations;
            invalidatedAccountId = accountId;
        }

        [[nodiscard]] QCoro::Task<javelin::jmap::api::TransportResult>
        send(javelin::jmap::api::HttpRequest) override
        {
            ++calls;
            co_return result;
        }
    };

    [[nodiscard]] QString makeConnectionName()
    {
        static int counter = 0;
        ++counter;
        return QStringLiteral("javelin-preferred-method-transport-%1").arg(counter);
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
        auto opened = javelin::jmap::cache::DatabaseConnection::open({
            .connectionName = makeConnectionName(),
            .databasePath = context.temporaryDir.filePath(QStringLiteral("cache.sqlite3")),
        });
        if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&opened))
        {
            FAIL(error->message.toStdString());
        }
        context.connection = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));
        return context;
    }

    [[nodiscard]] javelin::jmap::api::Session sessionWithWebSocket(std::string url)
    {
        const auto parsed = javelin::jmap::api::parseSession(
            javelin::tests::loadFixture("jmap/session/basic_session.json"),
            {.mail = true, .submission = true});
        REQUIRE(parsed.ok());
        REQUIRE(parsed.session.has_value());
        auto session = *parsed.session;
        session.capabilities.websocket = javelin::jmap::api::WebSocketCapability{
            .url = std::move(url),
            .supportsPush = true,
        };
        return session;
    }

    [[nodiscard]] javelin::jmap::api::RequestEnvelope requestEnvelope()
    {
        const auto parsed = javelin::jmap::api::parseRequestEnvelope(
            javelin::tests::loadFixture("jmap/method/request.json"));
        REQUIRE(parsed.ok());
        REQUIRE(parsed.value.has_value());
        return *parsed.value;
    }

    [[nodiscard]] javelin::jmap::api::JmapMethodRequest methodRequest()
    {
        return javelin::jmap::api::JmapMethodRequest{
            .accountId = "u1",
            .apiUrl = "https://mail.example.com/jmap/api",
            .accessToken = "access-token",
            .envelope = requestEnvelope(),
            .cancellation = {},
            .transportPolicy = javelin::jmap::api::JmapTransportPolicy::Preferred,
            .dispatched = {},
        };
    }
} // namespace

TEST_CASE("websocket frame diagnostics identify malformed response structure safely",
          "[jmap][method][transport][websocket][logging]")
{
    const auto description = javelin::jmap::api::detail::describeWebSocketFrame(
        R"({"@type":"Response","methodResponses":[["error",{"type":"invalidArguments","description":"invalid JMAP State at line 1 column 236","private":"do-not-log"},"changes"]],"sessionState":"secret-session-state"})");

    CHECK(description.contains(QStringLiteral("type=Response")));
    CHECK(description.contains(QStringLiteral("requestId=<missing>")));
    CHECK(description.contains(QStringLiteral("methods=error(changes)")));
    CHECK(description.contains(QStringLiteral("changes:invalidArguments")));
    CHECK(description.contains(QStringLiteral("invalid JMAP State at line 1 column 236")));
    CHECK(description.contains(QStringLiteral("keys=@type,methodResponses,sessionState")));
    CHECK_FALSE(description.contains(QStringLiteral("do-not-log")));
    CHECK_FALSE(description.contains(QStringLiteral("secret-session-state")));
}

TEST_CASE("websocket frame diagnostics do not echo unparseable payloads",
          "[jmap][method][transport][websocket][logging]")
{
    const auto description =
        javelin::jmap::api::detail::describeWebSocketFrame("not-json-sensitive-content");

    CHECK(description.contains(QStringLiteral("parse=invalid")));
    CHECK(description.contains(QStringLiteral("bytes=26")));
    CHECK_FALSE(description.contains(QStringLiteral("sensitive-content")));
}

TEST_CASE("websocket frame diagnostics bound hostile element counts and fields",
          "[jmap][method][transport][websocket][logging]")
{
    std::string frame = R"({"@type":"Response","methodResponses":[)";
    for (int index = 0; index < 30; ++index)
    {
        if (index != 0)
            frame += ',';
        frame += "[\"" + std::string(200, 'm') + "\",{},\"" + std::string(200, 'c') + "\"]";
    }
    frame += "]}";

    const auto description = javelin::jmap::api::detail::describeWebSocketFrame(frame);

    CHECK(description.contains(QStringLiteral("…(+6)")));
    CHECK(description.size() < 6000);
    CHECK_FALSE(description.contains(QString{100, QLatin1Char('m')}));
    CHECK_FALSE(description.contains(QString{100, QLatin1Char('c')}));
}

TEST_CASE("websocket frame diagnostics skip oversized frames",
          "[jmap][method][transport][websocket][logging]")
{
    const std::string frame = std::string{"{\"title\":\""} + std::string(70 * 1024, 'x') + "\"}";

    const auto description = javelin::jmap::api::detail::describeWebSocketFrame(frame);

    CHECK(description.contains(QStringLiteral("parse=skipped-large")));
    CHECK(description.size() < 100);
    CHECK_FALSE(description.contains(QString{100, QLatin1Char('x')}));
}

TEST_CASE("preferred JMAP transport falls back to HTTP before websocket dispatch",
          "[jmap][method][transport][websocket]")
{
    ensureApplication();
    auto database = makeDatabaseContext();
    javelin::jmap::cache::SessionRepository sessions{database.connection};
    const auto session = sessionWithWebSocket("https://mail.example.com/not-a-websocket");
    REQUIRE_FALSE(sessions.replace("u1", session).has_value());

    FakeHttpTransport resourceTransport;
    resourceTransport.result = javelin::jmap::api::HttpResponse{
        .statusCode = 200,
        .body = QByteArray::fromStdString(javelin::tests::loadFixture("jmap/method/response.json")),
    };
    javelin::jmap::api::HttpJmapMethodTransport httpTransport{resourceTransport};
    javelin::jmap::api::WebSocketFailureCooldowns cooldowns;
    javelin::jmap::api::PreferredJmapMethodTransport preferred{database.connection, httpTransport,
                                                               cooldowns};

    const auto result = QCoro::waitFor(preferred.call(methodRequest()));

    REQUIRE(std::holds_alternative<javelin::jmap::api::ResponseEnvelope>(result));
    CHECK(resourceTransport.calls == 1);

    CHECK(cooldowns.retryDelay(session.capabilities.websocket->url).has_value());
}

TEST_CASE("HTTP JMAP transport rejects malformed method arguments before dispatch",
          "[jmap][method][transport][http]")
{
    ensureApplication();
    FakeHttpTransport resourceTransport;
    javelin::jmap::api::HttpJmapMethodTransport httpTransport{resourceTransport};
    auto request = methodRequest();
    REQUIRE_FALSE(request.envelope.methodCalls.empty());
    request.envelope.methodCalls.front().arguments = "{not json}";

    const auto result = QCoro::waitFor(httpTransport.call(std::move(request)));

    REQUIRE(std::holds_alternative<javelin::jmap::api::ProtocolError>(result));
    CHECK(std::get<javelin::jmap::api::ProtocolError>(result).code ==
          javelin::jmap::api::ProtocolErrorCode::InvalidRequest);
    CHECK(resourceTransport.calls == 0);
}

TEST_CASE("WebSocket JMAP transport rejects malformed method arguments before dispatch",
          "[jmap][method][transport][websocket]")
{
    ensureApplication();
    auto database = makeDatabaseContext();
    javelin::jmap::cache::SessionRepository sessions{database.connection};
    const auto session = sessionWithWebSocket("wss://127.0.0.1:1/jmap");
    REQUIRE_FALSE(sessions.replace("u1", session).has_value());

    FakeHttpTransport resourceTransport;
    javelin::jmap::api::HttpJmapMethodTransport httpTransport{resourceTransport};
    javelin::jmap::api::WebSocketFailureCooldowns cooldowns;
    javelin::jmap::api::PreferredJmapMethodTransport preferred{database.connection, httpTransport,
                                                               cooldowns};
    auto request = methodRequest();
    request.transportPolicy = javelin::jmap::api::JmapTransportPolicy::ForceWebSocket;
    REQUIRE_FALSE(request.envelope.methodCalls.empty());
    request.envelope.methodCalls.front().arguments = "{not json}";

    const auto result = QCoro::waitFor(preferred.call(std::move(request)));

    REQUIRE(std::holds_alternative<javelin::jmap::api::ProtocolError>(result));
    CHECK(std::get<javelin::jmap::api::ProtocolError>(result).code ==
          javelin::jmap::api::ProtocolErrorCode::InvalidRequest);
    CHECK(resourceTransport.calls == 0);
    CHECK_FALSE(cooldowns.retryDelay(session.capabilities.websocket->url).has_value());
}

TEST_CASE("WebSocket JMAP transport uses a cleartext endpoint only when the account allows it",
          "[jmap][method][transport][websocket]")
{
    ensureApplication();
    auto database = makeDatabaseContext();
    javelin::jmap::cache::SessionRepository sessions{database.connection};
    // Nothing listens on port 1, so an attempted connection fails as a network error.
    const auto session = sessionWithWebSocket("ws://127.0.0.1:1/jmap");
    REQUIRE_FALSE(sessions.replace("u1", session).has_value());

    FakeHttpTransport resourceTransport;
    javelin::jmap::api::HttpJmapMethodTransport httpTransport{resourceTransport};
    javelin::jmap::api::WebSocketFailureCooldowns cooldowns;
    javelin::jmap::api::PreferredJmapMethodTransport preferred{database.connection, httpTransport,
                                                               cooldowns};
    const auto callWith = [&](const javelin::jmap::api::TransportSecurity security)
    {
        auto request = methodRequest();
        request.transportPolicy = javelin::jmap::api::JmapTransportPolicy::ForceWebSocket;
        request.transportSecurity = security;
        return QCoro::waitFor(preferred.call(std::move(request)));
    };

    const auto refused = callWith(javelin::jmap::api::TransportSecurity::RequireTls);
    REQUIRE(std::holds_alternative<javelin::jmap::api::TransportError>(refused));
    CHECK(std::get<javelin::jmap::api::TransportError>(refused).code ==
          javelin::jmap::api::TransportErrorCode::ResponseDecodingFailed);

    const auto attempted = callWith(javelin::jmap::api::TransportSecurity::AllowUnencrypted);
    REQUIRE(std::holds_alternative<javelin::jmap::api::TransportError>(attempted));
    CHECK(std::get<javelin::jmap::api::TransportError>(attempted).code ==
          javelin::jmap::api::TransportErrorCode::NetworkFailure);
    CHECK(resourceTransport.calls == 0);
}

TEST_CASE("preferred JMAP transport invalidates HTTP connections when reachability returns",
          "[jmap][method][transport]")
{
    ensureApplication();
    auto database = makeDatabaseContext();
    FakeHttpTransport resourceTransport;
    javelin::jmap::api::HttpJmapMethodTransport httpTransport{resourceTransport};
    javelin::jmap::api::WebSocketFailureCooldowns cooldowns;
    javelin::jmap::api::PreferredJmapMethodTransport preferred{database.connection, httpTransport,
                                                               cooldowns};

    preferred.invalidateConnection("u1");

    CHECK(resourceTransport.invalidations == 1);
    CHECK(resourceTransport.invalidatedAccountId == "u1");
}

TEST_CASE("JMAP request diagnostics resolve methods and human-readable mailbox names",
          "[jmap][method][transport][websocket]")
{
    ensureApplication();
    auto database = makeDatabaseContext();
    javelin::jmap::cache::SessionRepository sessions{database.connection};
    REQUIRE_FALSE(
        sessions.replace("u1", sessionWithWebSocket("wss://mail.example.com/jmap/ws")).has_value());

    QSqlQuery mailbox{database.connection.database()};
    mailbox.prepare(
        QStringLiteral("INSERT INTO mailboxes(account_id,mailbox_id,name) VALUES('u1',:id,:name)"));
    for (const auto& [id, name] : std::vector<std::pair<QString, QString>>{
             {QStringLiteral("mbx-archive"), QStringLiteral("Archive")},
             {QStringLiteral("mbx-inbox"), QStringLiteral("Inbox")},
             {QStringLiteral("mbx-trash"), QStringLiteral("Deleted Items")},
         })
    {
        mailbox.bindValue(QStringLiteral(":id"), id);
        mailbox.bindValue(QStringLiteral(":name"), name);
        REQUIRE(mailbox.exec());
    }

    const javelin::jmap::api::JmapMethodRequest request{
        .accountId = "u1",
        .apiUrl = "https://mail.example.com/jmap/api",
        .accessToken = "access-token",
        .envelope =
            {
                .usingCapabilities = {"urn:ietf:params:jmap:core", "urn:ietf:params:jmap:mail"},
                .methodCalls =
                    {
                        {
                            .name = "Email/query",
                            .arguments =
                                R"({"accountId":"u1","filter":{"operator":"AND","conditions":[{"inMailbox":"mbx-archive"}]}})",
                            .callId = "page-query",
                        },
                        {
                            .name = "Email/set",
                            .arguments =
                                R"({"accountId":"u1","update":{"email-1":{"mailboxIds/mbx-inbox":true,"mailboxIds/mbx-trash":null}}})",
                            .callId = "email-set",
                        },
                    },
                .createdIds = std::nullopt,
            },
        .cancellation = {},
        .transportPolicy = javelin::jmap::api::JmapTransportPolicy::Preferred,
        .dispatched = {},
    };

    const auto context =
        javelin::jmap::api::detail::describeJmapRequest(database.connection, request);
    CHECK(context.methodCalls == QStringLiteral("Email/query(page-query), Email/set(email-set)"));
    CHECK(context.mailboxes ==
          QStringLiteral("Archive [mbx-archive], Inbox [mbx-inbox], Deleted Items "
                         "[mbx-trash]"));
}

TEST_CASE("preferred JMAP transport ignores remembered HTTP fallback after restart",
          "[jmap][method][transport][websocket]")
{
    ensureApplication();
    auto database = makeDatabaseContext();
    javelin::jmap::cache::SessionRepository sessions{database.connection};
    const auto session = sessionWithWebSocket("wss://127.0.0.1:1/jmap");
    REQUIRE_FALSE(sessions.replace("u1", session).has_value());

    QSqlQuery staleFallback{database.connection.database()};
    staleFallback.prepare(QStringLiteral(
        "INSERT INTO jmap_transport_preferences(owner_account_id,websocket_url,mode,retry_after,"
        "last_error) VALUES('u1',:url,'http_fallback','2999-01-01T00:00:00.000Z','old failure')"));
    staleFallback.bindValue(QStringLiteral(":url"),
                            QString::fromStdString(session.capabilities.websocket->url));
    REQUIRE(staleFallback.exec());

    FakeHttpTransport resourceTransport;
    resourceTransport.result = javelin::jmap::api::HttpResponse{
        .statusCode = 200,
        .body = QByteArray::fromStdString(javelin::tests::loadFixture("jmap/method/response.json")),
    };
    javelin::jmap::api::HttpJmapMethodTransport httpTransport{resourceTransport};
    javelin::jmap::api::WebSocketFailureCooldowns cooldowns;
    javelin::jmap::api::PreferredJmapMethodTransport preferred{database.connection, httpTransport,
                                                               cooldowns};

    const auto result = QCoro::waitFor(preferred.call(methodRequest()));

    REQUIRE(std::holds_alternative<javelin::jmap::api::ResponseEnvelope>(result));
    CHECK(resourceTransport.calls == 1);
    CHECK(cooldowns.retryDelay(session.capabilities.websocket->url).has_value());
}

TEST_CASE("preferred JMAP transport reports each response sessionState with its API URL",
          "[jmap][method][transport][session]")
{
    ensureApplication();
    auto database = makeDatabaseContext();
    FakeHttpTransport resourceTransport;
    resourceTransport.result = javelin::jmap::api::HttpResponse{
        .statusCode = 200,
        .body = QByteArray::fromStdString(javelin::tests::loadFixture("jmap/method/response.json")),
    };
    javelin::jmap::api::HttpJmapMethodTransport httpTransport{resourceTransport};
    javelin::jmap::api::WebSocketFailureCooldowns cooldowns;
    javelin::jmap::api::PreferredJmapMethodTransport preferred{database.connection, httpTransport,
                                                               cooldowns};
    std::vector<std::pair<std::string, std::string>> observed;
    preferred.setSessionStateObserver(
        [&observed](const std::string& apiUrl, const std::string& sessionState)
        { observed.emplace_back(apiUrl, sessionState); });

    const auto result = QCoro::waitFor(preferred.call(methodRequest()));

    REQUIRE(std::holds_alternative<javelin::jmap::api::ResponseEnvelope>(result));
    REQUIRE(observed.size() == 1);
    CHECK(observed.front().first == "https://mail.example.com/jmap/api");
    CHECK(observed.front().second == "session-state-2");
}
