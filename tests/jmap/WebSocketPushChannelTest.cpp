#include "jmap/sync/WebSocketPushChannel.h"

#include "jmap/sync/PushProtocol.h"

#include <QCoroTask>

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QHostAddress>
#include <QTcpServer>
#include <QTimer>
#include <QWebSocket>
#include <QWebSocketServer>

#include <catch2/catch_test_macros.hpp>

#include <array>

namespace
{
    [[nodiscard]] javelin::jmap::sync::PushResumeToken webSocketToken(std::string value)
    {
        return {.mechanism = javelin::jmap::sync::PushMechanism::WebSocket,
                .value = std::move(value)};
    }
} // namespace

namespace
{
    void ensureApplication()
    {
        if (QCoreApplication::instance() != nullptr)
            return;

        static int argc = 1;
        static char appName[] = "javelin-tests";
        static char* argv[] = {appName, nullptr};
        static QCoreApplication application(argc, argv);
        Q_UNUSED(application);
    }

    class RecordingStateChangeConsumer final : public javelin::jmap::sync::StateChangeConsumer
    {
      public:
        [[nodiscard]] QCoro::Task<void>
        onStateChange(javelin::jmap::sync::StateChangeEvent event) override
        {
            events.push_back(std::move(event));
            co_return;
        }

        std::vector<javelin::jmap::sync::StateChangeEvent> events;
    };

    class NoopStateChangeConsumer final : public javelin::jmap::sync::StateChangeConsumer
    {
      public:
        [[nodiscard]] QCoro::Task<void>
        onStateChange(javelin::jmap::sync::StateChangeEvent) override
        {
            co_return;
        }
    };
} // namespace

TEST_CASE("WebSocket push enable uses the requested data types", "[jmap][push][websocket]")
{
    const auto encoded = javelin::jmap::sync::encodeWebSocketPushEnable({
        .accountId = "account-1",
        .resumeToken = webSocketToken("push-state-1"),
        .types = {"Email", "Mailbox", "Calendar", "CalendarEvent"},
        .groupwareAccountIds = {},
    });

    REQUIRE(encoded.has_value());
    CHECK(encoded->find(R"("@type":"WebSocketPushEnable")") != std::string::npos);
    CHECK(encoded->find(R"("dataTypes":["Email","Mailbox","Calendar","CalendarEvent"])") !=
          std::string::npos);
    CHECK(encoded->find(R"("pushState":"push-state-1")") != std::string::npos);
}

TEST_CASE("WebSocket push cancellation interrupts an in-flight handshake",
          "[jmap][push][websocket]")
{
    ensureApplication();

    QTcpServer server;
    REQUIRE(server.listen(QHostAddress::LocalHost, 0));
    const auto endpoint = QStringLiteral("ws://127.0.0.1:%1/jmap").arg(server.serverPort());

    javelin::jmap::sync::WebSocketStateChangeSource source{
        endpoint.toStdString(),
        "token",
        {},
        javelin::jmap::sync::WebSocketEndpointSecurity::AllowCleartextLoopbackForTesting};
    javelin::jmap::sync::StateChangeCancellation cancellation;
    NoopStateChangeConsumer consumer;
    QElapsedTimer elapsed;
    elapsed.start();
    QTimer::singleShot(25,
                       [&cancellation, &source]
                       {
                           cancellation.cancel();
                           source.cancel();
                       });

    const auto result = QCoro::waitFor(source.consume({.accountId = "account-1",
                                                       .resumeToken = {},
                                                       .types = {"Email"},
                                                       .groupwareAccountIds = {}},
                                                      consumer, cancellation));

    REQUIRE(std::holds_alternative<javelin::jmap::api::TransportError>(result));
    CHECK(std::get<javelin::jmap::api::TransportError>(result).code ==
          javelin::jmap::api::TransportErrorCode::Cancelled);
    CHECK(elapsed.elapsed() < 1000);
}

TEST_CASE("state-change routing includes groupware changes from secondary accounts", "[jmap][push]")
{
    const javelin::jmap::sync::StateChangeSubscription subscription{
        .accountId = "mail-account",
        .resumeToken = webSocketToken("push-state-1"),
        .types = {"Email", "Mailbox", "AddressBook", "ContactCard"},
        .groupwareAccountIds = {"mail-account", "contacts-account"},
    };
    const javelin::jmap::sync::AccountTypeStateMap changed{
        {"mail-account", {{"Email", "mail-2"}, {"Mailbox", "boxes-2"}}},
        {"contacts-account", {{"ContactCard", "contacts-2"}}},
        {"unrelated-account", {{"ContactCard", "unrelated-2"}, {"Email", "other-mail-2"}}},
    };

    CHECK(javelin::jmap::sync::subscribedStateChanges(subscription, changed) ==
          javelin::jmap::sync::AccountTypeStateMap{
              {"mail-account", {{"Email", "mail-2"}, {"Mailbox", "boxes-2"}}},
              {"contacts-account", {{"ContactCard", "contacts-2"}}}});
}

TEST_CASE("WebSocket push messages parse calendar alerts without advancing push state",
          "[jmap][push][websocket][calendar]")
{
    const javelin::jmap::sync::StateChangeSubscription subscription{
        .accountId = "mail-account",
        .resumeToken = webSocketToken("push-state-1"),
        .types = {"CalendarAlert"},
        .groupwareAccountIds = {"calendar-account"},
    };
    const auto parsed = javelin::jmap::sync::parseWebSocketPushMessage(
        subscription,
        R"({"@type":"CalendarAlert","accountId":"calendar-account","calendarEventId":"event-1","uid":"uid-1","recurrenceId":null,"alertId":"alert-1"})");

    REQUIRE(std::holds_alternative<javelin::jmap::sync::CalendarAlertEvent>(parsed));
    const auto& alert = std::get<javelin::jmap::sync::CalendarAlertEvent>(parsed);
    CHECK(alert.accountId == "calendar-account");
    CHECK(alert.calendarEventId == "event-1");
    CHECK_FALSE(alert.recurrenceId.has_value());
    CHECK(alert.alertId == "alert-1");
}

TEST_CASE("calendar alert recurrence ids must be canonical local date-times",
          "[jmap][push][websocket][calendar]")
{
    const javelin::jmap::sync::StateChangeSubscription subscription{
        .accountId = "mail-account",
        .resumeToken = webSocketToken("push-state-1"),
        .types = {"CalendarAlert"},
        .groupwareAccountIds = {"calendar-account"},
    };
    const std::array invalidPayloads{
        R"({"@type":"CalendarAlert","accountId":"calendar-account","calendarEventId":"event-1","uid":"uid-1","recurrenceId":"","alertId":"alert-1"})",
        R"({"@type":"CalendarAlert","accountId":"calendar-account","calendarEventId":"event-1","uid":"uid-1","recurrenceId":"2026-09-03T09:00:00Z","alertId":"alert-1"})",
        R"({"@type":"CalendarAlert","accountId":"calendar-account","calendarEventId":"event-1","uid":"uid-1","recurrenceId":"2026-02-30T09:00:00","alertId":"alert-1"})",
        R"({"@type":"CalendarAlert","accountId":"calendar-account","calendarEventId":"event-1","uid":"uid-1","recurrenceId":"2026-09-03T09:00:00.010","alertId":"alert-1"})",
    };
    for (const auto payload : invalidPayloads)
    {
        const auto parsed = javelin::jmap::sync::parseWebSocketPushMessage(subscription, payload);
        CHECK(std::holds_alternative<javelin::jmap::sync::PushProtocolError>(parsed));
    }

    const auto valid = javelin::jmap::sync::parseWebSocketPushMessage(
        subscription,
        R"({"@type":"CalendarAlert","accountId":"calendar-account","calendarEventId":"event-1","uid":"uid-1","recurrenceId":"2026-09-03T09:00:00.003","alertId":"alert-1"})");
    CHECK(std::holds_alternative<javelin::jmap::sync::CalendarAlertEvent>(valid));
}

TEST_CASE("WebSocket push messages use the shared protocol parser", "[jmap][push][websocket]")
{
    const javelin::jmap::sync::StateChangeSubscription subscription{
        .accountId = "account-1",
        .resumeToken = webSocketToken("push-state-1"),
        .types = {"Email", "Mailbox"},
        .groupwareAccountIds = {},
    };
    auto parsed = javelin::jmap::sync::parseWebSocketPushMessage(
        subscription,
        R"({"@type":"StateChange","changed":{"account-1":{"Email":"email-2"}},"pushState":"push-state-2"})");

    REQUIRE(std::holds_alternative<javelin::jmap::sync::StateChangeEvent>(parsed));
    const auto& event = std::get<javelin::jmap::sync::StateChangeEvent>(parsed);
    CHECK(event.resumeToken == webSocketToken("push-state-2"));
    CHECK(event.changedTypes == std::vector<std::string>{"Email"});
    CHECK(event.changedStates ==
          javelin::jmap::sync::AccountTypeStateMap{{"account-1", {{"Email", "email-2"}}}});
}

TEST_CASE("WebSocket push cancellation alone interrupts an in-flight handshake",
          "[jmap][push][websocket]")
{
    ensureApplication();

    QTcpServer server;
    REQUIRE(server.listen(QHostAddress::LocalHost, 0));
    const auto endpoint = QStringLiteral("ws://127.0.0.1:%1/jmap").arg(server.serverPort());

    javelin::jmap::sync::WebSocketStateChangeSource source{
        endpoint.toStdString(),
        "token",
        {},
        javelin::jmap::sync::WebSocketEndpointSecurity::AllowCleartextLoopbackForTesting};
    javelin::jmap::sync::StateChangeCancellation cancellation;
    NoopStateChangeConsumer consumer;
    QElapsedTimer elapsed;
    elapsed.start();
    QTimer::singleShot(25, [&cancellation] { cancellation.cancel(); });

    const auto result = QCoro::waitFor(source.consume({.accountId = "account-1",
                                                       .resumeToken = {},
                                                       .types = {"Email"},
                                                       .groupwareAccountIds = {}},
                                                      consumer, cancellation));

    REQUIRE(std::holds_alternative<javelin::jmap::api::TransportError>(result));
    CHECK(std::get<javelin::jmap::api::TransportError>(result).code ==
          javelin::jmap::api::TransportErrorCode::Cancelled);
    CHECK(elapsed.elapsed() < 1000);
}

TEST_CASE("WebSocket push delivers state changes and ends promptly when cancelled",
          "[jmap][push][websocket]")
{
    ensureApplication();

    QWebSocketServer server{QStringLiteral("jmap-test"), QWebSocketServer::NonSecureMode};
    server.setSupportedSubprotocols({QStringLiteral("jmap")});
    REQUIRE(server.listen(QHostAddress::LocalHost, 0));
    std::unique_ptr<QWebSocket> peer;
    QObject::connect(&server, &QWebSocketServer::newConnection, &server,
                     [&server, &peer]
                     {
                         peer.reset(server.nextPendingConnection());
                         QObject::connect(peer.get(), &QWebSocket::textMessageReceived, peer.get(),
                                          [&peer](const QString&)
                                          {
                                              peer->sendTextMessage(QStringLiteral(
                                                  R"({"@type":"StateChange","changed":)"
                                                  R"({"account-1":{"Email":"email-state-2"}},)"
                                                  R"("pushState":"push-state-2"})"));
                                          });
                     });
    const auto endpoint = QStringLiteral("ws://127.0.0.1:%1/jmap").arg(server.serverPort());

    javelin::jmap::sync::WebSocketStateChangeSource source{
        endpoint.toStdString(),
        "token",
        {},
        javelin::jmap::sync::WebSocketEndpointSecurity::AllowCleartextLoopbackForTesting};
    javelin::jmap::sync::StateChangeCancellation cancellation;
    RecordingStateChangeConsumer consumer;
    QElapsedTimer sinceDelivery;
    QTimer deliveryWatch;
    deliveryWatch.setInterval(1);
    QObject::connect(&deliveryWatch, &QTimer::timeout, &deliveryWatch,
                     [&consumer, &cancellation, &sinceDelivery, &deliveryWatch]
                     {
                         if (consumer.events.empty())
                             return;
                         deliveryWatch.stop();
                         sinceDelivery.start();
                         cancellation.cancel();
                     });
    deliveryWatch.start();

    const auto result = QCoro::waitFor(source.consume({.accountId = "account-1",
                                                       .resumeToken = {},
                                                       .types = {"Email"},
                                                       .groupwareAccountIds = {}},
                                                      consumer, cancellation));

    REQUIRE(std::holds_alternative<javelin::jmap::sync::StateChangeStreamSummary>(result));
    REQUIRE(consumer.events.size() == 1);
    CHECK(consumer.events.front().resumeToken == webSocketToken("push-state-2"));
    REQUIRE(sinceDelivery.isValid());
    CHECK(sinceDelivery.elapsed() < 1000);
}

TEST_CASE("WebSocket push enable never sends an EventSource resume token",
          "[jmap][push][websocket]")
{
    const auto encoded = javelin::jmap::sync::encodeWebSocketPushEnable({
        .accountId = "account-1",
        .resumeToken =
            javelin::jmap::sync::PushResumeToken{
                .mechanism = javelin::jmap::sync::PushMechanism::EventSource,
                .value = "event-source-id",
            },
        .types = {"Email"},
        .groupwareAccountIds = {},
    });

    REQUIRE(encoded.has_value());
    CHECK(encoded->find("pushState") == std::string::npos);
    CHECK(encoded->find("event-source-id") == std::string::npos);
}

TEST_CASE("WebSocket push request errors parse as typed rejections", "[jmap][push][websocket]")
{
    const javelin::jmap::sync::StateChangeSubscription subscription{
        .accountId = "account-1",
        .resumeToken = webSocketToken("push-state-1"),
        .types = {"Email"},
        .groupwareAccountIds = {},
    };
    const auto parsed = javelin::jmap::sync::parseWebSocketPushMessage(
        subscription,
        R"({"@type":"RequestError","type":"urn:ietf:params:jmap:error:notRequest","status":400,"detail":"Unknown pushState"})");

    REQUIRE(std::holds_alternative<javelin::jmap::sync::PushRequestRejected>(parsed));
    const auto& rejected = std::get<javelin::jmap::sync::PushRequestRejected>(parsed);
    CHECK(rejected.message.find("urn:ietf:params:jmap:error:notRequest") != std::string::npos);
    CHECK(rejected.message.find("Unknown pushState") != std::string::npos);
}

TEST_CASE("WebSocket push refuses a cleartext endpoint before connecting",
          "[jmap][push][websocket][security]")
{
    ensureApplication();

    QTcpServer server;
    REQUIRE(server.listen(QHostAddress::LocalHost, 0));
    bool connected = false;
    QObject::connect(&server, &QTcpServer::newConnection, &server,
                     [&connected] { connected = true; });
    const auto endpoint = QStringLiteral("ws://127.0.0.1:%1/jmap").arg(server.serverPort());

    javelin::jmap::sync::WebSocketStateChangeSource source{endpoint.toStdString(), "token"};
    javelin::jmap::sync::StateChangeCancellation cancellation;
    NoopStateChangeConsumer consumer;
    const auto result = QCoro::waitFor(source.consume({.accountId = "account-1",
                                                       .resumeToken = {},
                                                       .types = {"Email"},
                                                       .groupwareAccountIds = {}},
                                                      consumer, cancellation));

    REQUIRE(std::holds_alternative<javelin::jmap::api::TransportError>(result));
    CHECK(std::get<javelin::jmap::api::TransportError>(result).code ==
          javelin::jmap::api::TransportErrorCode::ResponseDecodingFailed);
    QCoreApplication::processEvents();
    CHECK_FALSE(connected);
}

TEST_CASE("WebSocket push re-enables without a resume token after a request error",
          "[jmap][push][websocket]")
{
    ensureApplication();

    QWebSocketServer server{QStringLiteral("jmap-test"), QWebSocketServer::NonSecureMode};
    server.setSupportedSubprotocols({QStringLiteral("jmap")});
    REQUIRE(server.listen(QHostAddress::LocalHost, 0));
    std::unique_ptr<QWebSocket> peer;
    std::vector<QString> enables;
    QObject::connect(
        &server, &QWebSocketServer::newConnection, &server,
        [&server, &peer, &enables]
        {
            peer.reset(server.nextPendingConnection());
            QObject::connect(
                peer.get(), &QWebSocket::textMessageReceived, peer.get(),
                [&peer, &enables](const QString& message)
                {
                    enables.push_back(message);
                    if (enables.size() == 1)
                    {
                        peer->sendTextMessage(QStringLiteral(
                            R"({"@type":"RequestError","type":"urn:ietf:params:jmap:error:notRequest",)"
                            R"("status":400,"detail":"Unknown pushState"})"));
                        return;
                    }
                    peer->sendTextMessage(QStringLiteral(
                        R"({"@type":"StateChange","changed":{"account-1":{"Email":"email-state-2"}},)"
                        R"("pushState":"push-state-2"})"));
                });
        });
    const auto endpoint = QStringLiteral("ws://127.0.0.1:%1/jmap").arg(server.serverPort());

    javelin::jmap::sync::WebSocketStateChangeSource source{
        endpoint.toStdString(),
        "token",
        {},
        javelin::jmap::sync::WebSocketEndpointSecurity::AllowCleartextLoopbackForTesting};
    javelin::jmap::sync::StateChangeCancellation cancellation;
    RecordingStateChangeConsumer consumer;
    QTimer deliveryWatch;
    deliveryWatch.setInterval(1);
    QObject::connect(&deliveryWatch, &QTimer::timeout, &deliveryWatch,
                     [&consumer, &cancellation, &deliveryWatch]
                     {
                         if (consumer.events.empty())
                             return;
                         deliveryWatch.stop();
                         cancellation.cancel();
                     });
    deliveryWatch.start();

    const auto result = QCoro::waitFor(source.consume({.accountId = "account-1",
                                                       .resumeToken = webSocketToken("stale"),
                                                       .types = {"Email"},
                                                       .groupwareAccountIds = {}},
                                                      consumer, cancellation));

    REQUIRE(std::holds_alternative<javelin::jmap::sync::StateChangeStreamSummary>(result));
    REQUIRE(enables.size() == 2);
    CHECK(enables.front().contains(QStringLiteral("\"pushState\":\"stale\"")));
    CHECK_FALSE(enables.back().contains(QStringLiteral("pushState")));
    REQUIRE(consumer.events.size() == 1);
    CHECK(std::get<javelin::jmap::sync::StateChangeStreamSummary>(result).resumeToken ==
          webSocketToken("push-state-2"));
}
