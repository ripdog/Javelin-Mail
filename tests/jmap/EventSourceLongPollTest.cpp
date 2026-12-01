#include "jmap/sync/EventSourceLongPoll.h"
#include "jmap/sync/PushActivityTracker.h"
#include "jmap/sync/PushProtocol.h"
#include "jmap/sync/PushStreamSession.h"
#include <QDeadlineTimer>

#include <QCoroTask>

#include <QCoreApplication>
#include <QEventLoop>
#include <QHostAddress>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QPointer>
#include <QTcpServer>
#include <QTcpSocket>

#include <catch2/catch_test_macros.hpp>

#include <memory>
#include <optional>
#include <utility>

namespace
{
    [[nodiscard]] javelin::jmap::sync::PushResumeToken eventSourceToken(std::string value)
    {
        return {.mechanism = javelin::jmap::sync::PushMechanism::EventSource,
                .value = std::move(value)};
    }
} // namespace

using namespace std::chrono_literals;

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
            static char appName[] = "event-source-long-poll-test";
            static char* argv[] = {appName, nullptr};
            m_application = std::make_unique<QCoreApplication>(argc, argv);
        }

      private:
        std::unique_ptr<QCoreApplication> m_application;
    };

    class PendingReply final : public QNetworkReply
    {
      public:
        PendingReply(const QNetworkRequest& request, QObject* parent) : QNetworkReply(parent)
        {
            setRequest(request);
            setUrl(request.url());
            open(QIODevice::ReadOnly | QIODevice::Unbuffered);
        }

        void abort() override
        {
            setError(QNetworkReply::OperationCanceledError, QStringLiteral("cancelled"));
            setFinished(true);
            Q_EMIT finished();
        }

        void finishAndDestroy()
        {
            setFinished(true);
            Q_EMIT finished();
            delete this;
        }

      protected:
        [[nodiscard]] qint64 readData(char*, qint64) override
        {
            return -1;
        }
    };

    class DestroyableReplyNetworkAccessManager final : public QNetworkAccessManager
    {
      public:
        QPointer<QNetworkReply> reply;

        void finishAndDestroyReply()
        {
            if (reply != nullptr)
                static_cast<PendingReply*>(reply.data())->finishAndDestroy();
        }

      protected:
        QNetworkReply* createRequest(Operation operation, const QNetworkRequest& request,
                                     QIODevice* outgoingData) override
        {
            Q_UNUSED(operation);
            Q_UNUSED(outgoingData);
            auto* pending = new PendingReply{request, this};
            reply = pending;
            return pending;
        }
    };

    void serveHttpResponseOnce(QTcpServer& server, QByteArray response)
    {
        QObject::connect(&server, &QTcpServer::newConnection, &server,
                         [&server, response = std::move(response)]
                         {
                             auto* socket = server.nextPendingConnection();
                             if (socket == nullptr)
                                 return;

                             QObject::connect(socket, &QTcpSocket::readyRead, socket,
                                              [socket, response]
                                              {
                                                  static_cast<void>(socket->readAll());
                                                  socket->write(response);
                                                  socket->flush();
                                                  socket->disconnectFromHost();
                                              });
                         });
    }

    class RecordingConsumer final : public javelin::jmap::sync::StateChangeConsumer
    {
      public:
        [[nodiscard]] QCoro::Task<void>
        onStateChange(javelin::jmap::sync::StateChangeEvent event) override
        {
            events.push_back(std::move(event));
            co_return;
        }

        [[nodiscard]] QCoro::Task<void>
        onCalendarAlert(javelin::jmap::sync::CalendarAlertEvent event) override
        {
            alerts.push_back(std::move(event));
            co_return;
        }

        void onResumeToken(const javelin::jmap::sync::PushResumeToken& token) override
        {
            tokens.push_back(token);
        }

        std::vector<javelin::jmap::sync::StateChangeEvent> events;
        std::vector<javelin::jmap::sync::CalendarAlertEvent> alerts;
        std::vector<javelin::jmap::sync::PushResumeToken> tokens;
    };

    [[nodiscard]] javelin::jmap::sync::StateChangeSourceResult
    consumeEventStream(const QByteArray& body, RecordingConsumer& consumer)
    {
        QTcpServer server;
        REQUIRE(server.listen(QHostAddress::LocalHost, 0));
        QByteArray response{
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nContent-Length: "};
        response += QByteArray::number(body.size());
        response += "\r\nConnection: close\r\n\r\n";
        response += body;
        serveHttpResponseOnce(server, std::move(response));

        QNetworkAccessManager networkAccessManager;
        const auto endpoint =
            QStringLiteral("http://127.0.0.1:%1/events").arg(server.serverPort()).toStdString();
        javelin::jmap::sync::EventSourceStateChangeSource source{
            networkAccessManager, endpoint, "token",
            [](const javelin::jmap::sync::StateChangeConnectionStatus) {}};
        javelin::jmap::sync::StateChangeCancellation cancellation;
        return QCoro::waitFor(source.consume(
            {
                .accountId = "account-1",
                .resumeToken = {},
                .types = {"Email"},
                .groupwareAccountIds = {},
            },
            consumer, cancellation));
    }
} // namespace

TEST_CASE("event source ping intervals accept numeric and decimal string values",
          "[jmap][push][event-source]")
{
    const auto numeric = javelin::jmap::sync::parsePushPingInterval(R"({"interval":30})");
    REQUIRE(std::holds_alternative<std::optional<std::chrono::seconds>>(numeric));
    CHECK(std::get<std::optional<std::chrono::seconds>>(numeric) == 30s);

    const auto string = javelin::jmap::sync::parsePushPingInterval(R"({"interval":"30"})");
    REQUIRE(std::holds_alternative<std::optional<std::chrono::seconds>>(string));
    CHECK(std::get<std::optional<std::chrono::seconds>>(string) == 30s);

    const auto milliseconds = javelin::jmap::sync::parsePushPingInterval(R"({"interval":"30000"})");
    REQUIRE(std::holds_alternative<std::optional<std::chrono::seconds>>(milliseconds));
    CHECK(std::get<std::optional<std::chrono::seconds>>(milliseconds) == 30s);
}

TEST_CASE("event source ping interval strings remain strict decimal values",
          "[jmap][push][event-source]")
{
    const auto malformed =
        javelin::jmap::sync::parsePushPingInterval(R"({"interval":"30 seconds"})");
    REQUIRE(std::holds_alternative<std::string>(malformed));

    const auto absent = javelin::jmap::sync::parsePushPingInterval(R"({})");
    REQUIRE(std::holds_alternative<std::optional<std::chrono::seconds>>(absent));
    CHECK_FALSE(std::get<std::optional<std::chrono::seconds>>(absent).has_value());
}

TEST_CASE("event source protocol parser returns typed pings", "[jmap][push][http]")
{
    const auto parsed =
        javelin::jmap::sync::parseEventSourcePushMessage({}, "ping", {}, R"({"interval":30})");

    REQUIRE(std::holds_alternative<javelin::jmap::sync::PushPing>(parsed));
    CHECK(std::get<javelin::jmap::sync::PushPing>(parsed).interval == 30s);
    CHECK(javelin::jmap::sync::pushActivityTimeout(30s) == 75s);
}

TEST_CASE("event source protocol parser returns subscribed calendar alerts",
          "[jmap][push][event-source][calendar]")
{
    const javelin::jmap::sync::StateChangeSubscription subscription{
        .accountId = "mail-account",
        .resumeToken = eventSourceToken("push-state-1"),
        .types = {"CalendarAlert"},
        .groupwareAccountIds = {"calendar-account"},
    };
    const auto parsed = javelin::jmap::sync::parseEventSourcePushMessage(
        subscription, "calendarAlert", "push-state-2",
        R"({"@type":"CalendarAlert","accountId":"calendar-account","calendarEventId":"event-1","uid":"uid-1","recurrenceId":"2026-09-03T09:00:00","alertId":"alert-1"})");

    REQUIRE(std::holds_alternative<javelin::jmap::sync::CalendarAlertEvent>(parsed));
    const auto& alert = std::get<javelin::jmap::sync::CalendarAlertEvent>(parsed);
    CHECK(alert.accountId == "calendar-account");
    CHECK(alert.calendarEventId == "event-1");
    REQUIRE(alert.recurrenceId.has_value());
    CHECK(*alert.recurrenceId == "2026-09-03T09:00:00");
    CHECK(alert.alertId == "alert-1");
}

TEST_CASE("push stream sessions own state delivery for every transport", "[jmap][push]")
{
    RecordingConsumer consumer;
    javelin::jmap::sync::PushStreamSession stream{
        {
            .accountId = "account-1",
            .resumeToken = eventSourceToken("state-1"),
            .types = {"Email"},
            .groupwareAccountIds = {},
        },
        consumer,
    };

    auto outcome = QCoro::waitFor(stream.accept(javelin::jmap::sync::PushPing{.interval = 30s}));
    REQUIRE(std::holds_alternative<javelin::jmap::sync::PushStreamPing>(outcome));
    CHECK(std::get<javelin::jmap::sync::PushStreamPing>(outcome).interval == 30s);

    outcome = QCoro::waitFor(
        stream.accept(javelin::jmap::sync::PushProtocolError{.message = "invalid push payload"}));
    REQUIRE(std::holds_alternative<javelin::jmap::sync::PushStreamProtocolFailure>(outcome));
    CHECK(std::get<javelin::jmap::sync::PushStreamProtocolFailure>(outcome).message ==
          "invalid push payload");

    outcome = QCoro::waitFor(stream.accept(javelin::jmap::sync::StateChangeEvent{
        .resumeToken = eventSourceToken("state-2"),
        .changedTypes = {},
        .changedStates = {},
        .notifyConsumer = false,
    }));
    CHECK(std::holds_alternative<javelin::jmap::sync::PushStreamIgnored>(outcome));
    CHECK(stream.subscription().resumeToken == eventSourceToken("state-2"));
    CHECK(stream.summary().resumeToken == eventSourceToken("state-2"));
    CHECK(stream.summary().updateCount == 0);

    outcome = QCoro::waitFor(stream.accept(javelin::jmap::sync::StateChangeEvent{
        .resumeToken = eventSourceToken("state-3"),
        .changedTypes = {"Email"},
        .changedStates = {{"account-1", {{"Email", "email-3"}}}},
        .notifyConsumer = true,
    }));
    CHECK(std::holds_alternative<javelin::jmap::sync::PushStreamIgnored>(outcome));
    CHECK(stream.subscription().resumeToken == eventSourceToken("state-3"));
    CHECK(stream.summary().resumeToken == eventSourceToken("state-3"));
    CHECK(stream.summary().updateCount == 1);
    REQUIRE(consumer.events.size() == 1);
    CHECK(consumer.events.front().resumeToken == eventSourceToken("state-3"));

    outcome = QCoro::waitFor(stream.accept(javelin::jmap::sync::CalendarAlertEvent{
        .accountId = "calendar-account",
        .calendarEventId = "event-1",
        .uid = "uid-1",
        .recurrenceId = std::nullopt,
        .alertId = "alert-1",
    }));
    CHECK(std::holds_alternative<javelin::jmap::sync::PushStreamIgnored>(outcome));
    CHECK(stream.subscription().resumeToken == eventSourceToken("state-3"));
    CHECK(stream.summary().resumeToken == eventSourceToken("state-3"));
    CHECK(stream.summary().updateCount == 2);
    REQUIRE(consumer.alerts.size() == 1);
    CHECK(consumer.alerts.front().calendarEventId == "event-1");
}

TEST_CASE("event source does not report connected before validating response headers",
          "[jmap][push][event-source][status]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    QTcpServer server;
    REQUIRE(server.listen(QHostAddress::LocalHost, 0));
    serveHttpResponseOnce(server,
                          QByteArray{"HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\n"
                                     "Connection: close\r\n\r\n"});
    QNetworkAccessManager networkAccessManager;
    std::size_t connectedReports = 0;
    const auto endpoint =
        QStringLiteral("http://127.0.0.1:%1/events").arg(server.serverPort()).toStdString();
    javelin::jmap::sync::EventSourceStateChangeSource source{
        networkAccessManager, endpoint, "token",
        [&connectedReports](const javelin::jmap::sync::StateChangeConnectionStatus status)
        {
            if (status == javelin::jmap::sync::StateChangeConnectionStatus::Connected)
                ++connectedReports;
        }};
    RecordingConsumer consumer;
    javelin::jmap::sync::StateChangeCancellation cancellation;

    const auto result = QCoro::waitFor(source.consume(
        {
            .accountId = "account-1",
            .resumeToken = {},
            .types = {"Email"},
            .groupwareAccountIds = {},
        },
        consumer, cancellation));

    CHECK(std::holds_alternative<javelin::jmap::api::TransportError>(result));
    CHECK(connectedReports == 0);
}

TEST_CASE("event source reports connected after validating a stream response",
          "[jmap][push][event-source][status]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    QTcpServer server;
    REQUIRE(server.listen(QHostAddress::LocalHost, 0));
    serveHttpResponseOnce(server,
                          QByteArray{"HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                                     "Connection: close\r\n\r\n"});
    QNetworkAccessManager networkAccessManager;
    std::size_t connectedReports = 0;
    const auto endpoint =
        QStringLiteral("http://127.0.0.1:%1/events").arg(server.serverPort()).toStdString();
    javelin::jmap::sync::EventSourceStateChangeSource source{
        networkAccessManager, endpoint, "token",
        [&connectedReports](const javelin::jmap::sync::StateChangeConnectionStatus status)
        {
            if (status == javelin::jmap::sync::StateChangeConnectionStatus::Connected)
                ++connectedReports;
        }};
    RecordingConsumer consumer;
    javelin::jmap::sync::StateChangeCancellation cancellation;

    const auto result = QCoro::waitFor(source.consume(
        {
            .accountId = "account-1",
            .resumeToken = {},
            .types = {"Email"},
            .groupwareAccountIds = {},
        },
        consumer, cancellation));

    const auto* error = std::get_if<javelin::jmap::api::TransportError>(&result);
    REQUIRE(error != nullptr);
    CHECK(error->code == javelin::jmap::api::TransportErrorCode::NetworkFailure);
    CHECK(connectedReports == 1);
}

TEST_CASE("event source treats a pinged stream closure as a normal reconnect boundary",
          "[jmap][push][event-source][recovery]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    QTcpServer server;
    REQUIRE(server.listen(QHostAddress::LocalHost, 0));

    const QByteArray body{"event: ping\ndata: {\"interval\":30}\n\n"};
    QByteArray response{"HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nContent-Length: "};
    response += QByteArray::number(body.size());
    response += "\r\nConnection: close\r\n\r\n";
    response += body;
    serveHttpResponseOnce(server, std::move(response));

    QNetworkAccessManager networkAccessManager;
    std::size_t connectedReports = 0;
    const auto endpoint =
        QStringLiteral("http://127.0.0.1:%1/events").arg(server.serverPort()).toStdString();
    javelin::jmap::sync::EventSourceStateChangeSource source{
        networkAccessManager, endpoint, "token",
        [&connectedReports](const javelin::jmap::sync::StateChangeConnectionStatus status)
        {
            if (status == javelin::jmap::sync::StateChangeConnectionStatus::Connected)
                ++connectedReports;
        }};
    RecordingConsumer consumer;
    javelin::jmap::sync::StateChangeCancellation cancellation;

    const auto result = QCoro::waitFor(source.consume(
        {
            .accountId = "account-1",
            .resumeToken = {},
            .types = {"Email"},
            .groupwareAccountIds = {},
        },
        consumer, cancellation));

    const auto* summary = std::get_if<javelin::jmap::sync::StateChangeStreamSummary>(&result);
    REQUIRE(summary != nullptr);
    CHECK(summary->updateCount == 0);
    CHECK(connectedReports >= 2);
}

TEST_CASE("push activity tracking shares status and timeout state", "[jmap][push]")
{
    std::size_t connectedReports = 0;
    bool indicatorConnected = false;
    javelin::jmap::sync::PushActivityTracker activity{
        [&connectedReports,
         &indicatorConnected](const javelin::jmap::sync::StateChangeConnectionStatus status)
        {
            CHECK(status == javelin::jmap::sync::StateChangeConnectionStatus::Connected);
            ++connectedReports;
            indicatorConnected = true;
            if (connectedReports == 1)
            {
                indicatorConnected = false;
            }
        },
        QUrl{QStringLiteral("https://user:secret@mail.example.com:8443/jmap/events?ping=30")},
        350s,
    };

    activity.recordActivity();
    activity.recordActivity();
    activity.setTimeout(75s);

    CHECK(connectedReports == 2);
    CHECK(indicatorConnected);
    CHECK(activity.serverBaseUrl() == QStringLiteral("https://mail.example.com:8443"));
    CHECK(activity.timeout() == 75s);
    CHECK_FALSE(activity.hasTimedOut());
}

TEST_CASE("event source reply destruction cancels a suspended consume safely",
          "[jmap][push][event-source][lifetime]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    DestroyableReplyNetworkAccessManager networkAccessManager;
    javelin::jmap::sync::EventSourceStateChangeSource source{
        networkAccessManager, "https://example.test/events", "token"};
    RecordingConsumer consumer;
    javelin::jmap::sync::StateChangeCancellation cancellation;
    std::optional<javelin::jmap::sync::StateChangeSourceResult> completed;

    auto task = source.consume(
        {
            .accountId = "account-1",
            .resumeToken = {},
            .types = {"Email"},
            .groupwareAccountIds = {},
        },
        consumer, cancellation);
    QCoro::connect(std::move(task), QCoreApplication::instance(),
                   [&completed](javelin::jmap::sync::StateChangeSourceResult result)
                   { completed = std::move(result); });
    REQUIRE(networkAccessManager.reply != nullptr);

    networkAccessManager.finishAndDestroyReply();
    QDeadlineTimer deadline{2000};
    while (!completed.has_value() && !deadline.hasExpired())
        QCoreApplication::processEvents(QEventLoop::AllEvents);

    REQUIRE(completed.has_value());
    const auto* error = std::get_if<javelin::jmap::api::TransportError>(&*completed);
    REQUIRE(error != nullptr);
    CHECK(error->code == javelin::jmap::api::TransportErrorCode::Cancelled);
}

TEST_CASE("event source accepts CR-only line endings and a leading byte order mark",
          "[jmap][push][event-source]")
{
    const QByteArray payload{R"({"@type":"StateChange","changed":{"account-1":{"Email":"e2"}}})"};
    QByteArray body;
    SECTION("CR line endings")
    {
        body = "event: state\rid: s2\rdata: " + payload + "\r\r";
    }
    SECTION("CRLF line endings")
    {
        body = "event: state\r\nid: s2\r\ndata: " + payload + "\r\n\r\n";
    }
    SECTION("leading byte order mark")
    {
        body = "\xEF\xBB\xBF"
               "event: state\nid: s2\ndata: " +
               payload + "\n\n";
    }

    ApplicationGuard application;
    Q_UNUSED(application);
    QTcpServer server;
    REQUIRE(server.listen(QHostAddress::LocalHost, 0));
    QByteArray response{"HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nContent-Length: "};
    response += QByteArray::number(body.size());
    response += "\r\nConnection: close\r\n\r\n";
    response += body;
    serveHttpResponseOnce(server, std::move(response));

    QNetworkAccessManager networkAccessManager;
    const auto endpoint =
        QStringLiteral("http://127.0.0.1:%1/events").arg(server.serverPort()).toStdString();
    javelin::jmap::sync::EventSourceStateChangeSource source{
        networkAccessManager, endpoint, "token",
        [](const javelin::jmap::sync::StateChangeConnectionStatus) {}};
    RecordingConsumer consumer;
    javelin::jmap::sync::StateChangeCancellation cancellation;

    const auto result = QCoro::waitFor(source.consume(
        {
            .accountId = "account-1",
            .resumeToken = {},
            .types = {"Email"},
            .groupwareAccountIds = {},
        },
        consumer, cancellation));

    const auto* summary = std::get_if<javelin::jmap::sync::StateChangeStreamSummary>(&result);
    REQUIRE(summary != nullptr);
    REQUIRE(consumer.events.size() == 1);
    CHECK(consumer.events.front().resumeToken == eventSourceToken("s2"));
}

TEST_CASE("event source skips an invalid event and keeps the stream open",
          "[jmap][push][event-source][recovery]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    RecordingConsumer consumer;
    const QByteArray body{
        "event: ping\ndata: {}\n\n"
        "event: state\nid: s2\n"
        "data: {\"@type\":\"StateChange\",\"changed\":{\"account-1\":{\"Email\":\"e2\"}}}\n\n"};

    const auto result = consumeEventStream(body, consumer);

    const auto* summary = std::get_if<javelin::jmap::sync::StateChangeStreamSummary>(&result);
    REQUIRE(summary != nullptr);
    CHECK(summary->updateCount == 1);
    CHECK(summary->resumeToken == eventSourceToken("s2"));
    REQUIRE(consumer.events.size() == 1);
}

TEST_CASE("event source records an id-only block as the resume token", "[jmap][push][event-source]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    RecordingConsumer consumer;
    const QByteArray body{"id: s7\n\nevent: ping\ndata: {\"interval\":30}\n\n"};

    const auto result = consumeEventStream(body, consumer);

    const auto* summary = std::get_if<javelin::jmap::sync::StateChangeStreamSummary>(&result);
    REQUIRE(summary != nullptr);
    CHECK(summary->updateCount == 0);
    CHECK(summary->resumeToken == eventSourceToken("s7"));
    CHECK(consumer.tokens == std::vector{eventSourceToken("s7")});
    CHECK(consumer.events.empty());
}

TEST_CASE("event source keeps the last event id across later blocks", "[jmap][push][event-source]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    RecordingConsumer consumer;
    const QByteArray body{
        "id: s3\nevent: state\n"
        "data: {\"@type\":\"StateChange\",\"changed\":{\"account-1\":{\"Email\":\"e3\"}}}\n\n"
        "event: state\n"
        "data: {\"@type\":\"StateChange\",\"changed\":{\"account-1\":{\"Email\":\"e4\"}}}\n\n"};

    const auto result = consumeEventStream(body, consumer);

    const auto* summary = std::get_if<javelin::jmap::sync::StateChangeStreamSummary>(&result);
    REQUIRE(summary != nullptr);
    REQUIRE(consumer.events.size() == 2);
    CHECK(consumer.events.back().resumeToken == eventSourceToken("s3"));
    CHECK(summary->resumeToken == eventSourceToken("s3"));
}

TEST_CASE("event source discards an unterminated event at the end of the stream",
          "[jmap][push][event-source]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    RecordingConsumer consumer;
    const QByteArray body{
        "event: ping\ndata: {\"interval\":30}\n\n"
        "event: state\nid: s9\n"
        "data: {\"@type\":\"StateChange\",\"changed\":{\"account-1\":{\"Email\":\"e9\"}}}\n"};

    const auto result = consumeEventStream(body, consumer);

    const auto* summary = std::get_if<javelin::jmap::sync::StateChangeStreamSummary>(&result);
    REQUIRE(summary != nullptr);
    CHECK(summary->updateCount == 0);
    CHECK_FALSE(summary->resumeToken.has_value());
    CHECK(consumer.events.empty());
    CHECK(consumer.tokens.empty());
}
