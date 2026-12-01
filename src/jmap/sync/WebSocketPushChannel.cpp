#include "jmap/sync/WebSocketPushChannel.h"

#include "jmap/api/Error.h"
#include "jmap/sync/PushActivityTracker.h"
#include "jmap/sync/PushProtocol.h"
#include "jmap/sync/PushStreamSession.h"

#include <QCoroSignal>
#include <QCoroTimer>

#include <QElapsedTimer>
#include <QHostAddress>
#include <QLoggingCategory>
#include <QNetworkRequest>
#include <QScopeGuard>
#include <QStringList>
#include <QTimer>
#include <QWebSocket>
#include <QWebSocketHandshakeOptions>

#include <glaze/glaze.hpp>

#include <algorithm>
#include <chrono>
#include <deque>

namespace javelin::jmap::sync
{
    Q_LOGGING_CATEGORY(logWebSocket, "jmap.push.ws")

    struct PushEnable
    {
        std::string type = "WebSocketPushEnable";
        std::vector<std::string> dataTypes;
        std::optional<std::string> pushState;
    };

    namespace
    {
        constexpr auto connectTimeout = std::chrono::seconds{15};

    } // namespace
} // namespace javelin::jmap::sync

template <> struct glz::meta<javelin::jmap::sync::PushEnable>
{
    using T = javelin::jmap::sync::PushEnable;
    static constexpr auto value =
        glz::object("@type", &T::type, "dataTypes", &T::dataTypes, "pushState", &T::pushState);
};

namespace javelin::jmap::sync
{
    std::optional<std::string>
    encodeWebSocketPushEnable(const StateChangeSubscription& subscription)
    {
        const PushEnable pushEnable{
            .type = "WebSocketPushEnable",
            .dataTypes = subscription.types,
            .pushState = resumeTokenFor(subscription.resumeToken, PushMechanism::WebSocket),
        };
        std::string encoded;
        if (glz::write_json(pushEnable, encoded))
            return std::nullopt;
        return encoded;
    }

    WebSocketStateChangeSource::WebSocketStateChangeSource(std::string url, std::string accessToken,
                                                           StateChangeStatusCallback statusCallback,
                                                           const WebSocketEndpointSecurity security)
        : m_url(std::move(url)), m_accessToken(std::move(accessToken)),
          m_statusCallback(std::move(statusCallback)), m_security(security)
    {
    }

    WebSocketStateChangeSource::~WebSocketStateChangeSource()
    {
        cancel();
    }

    void WebSocketStateChangeSource::cancel()
    {
        if (m_activeSocket != nullptr)
        {
            m_activeSocket->abort();
        }
    }

    QCoro::Task<StateChangeSourceResult>
    WebSocketStateChangeSource::consume(StateChangeSubscription subscription,
                                        StateChangeConsumer& consumer,
                                        StateChangeCancellation& cancellation)
    {
        const QUrl endpoint{QString::fromStdString(m_url)};
        const bool tls = endpoint.scheme().compare(QStringLiteral("wss"), Qt::CaseInsensitive) == 0;
        const bool testLoopback =
            m_security == WebSocketEndpointSecurity::AllowCleartextLoopbackForTesting &&
            endpoint.scheme().compare(QStringLiteral("ws"), Qt::CaseInsensitive) == 0 &&
            QHostAddress{endpoint.host()}.isLoopback();
        if (!endpoint.isValid() || (!tls && !testLoopback))
        {
            // The bearer token must never be sent over a cleartext WebSocket.
            qCWarning(logWebSocket) << "refusing a non-wss push endpoint" << endpoint.scheme();
            co_return javelin::jmap::api::TransportError{
                .code = javelin::jmap::api::TransportErrorCode::ResponseDecodingFailed,
                .message = "The advertised JMAP WebSocket endpoint is not a valid wss URL.",
                .httpStatus = std::nullopt,
            };
        }
        PushActivityTracker activity{m_statusCallback, endpoint,
                                     pushActivityTimeout(requestedPushPingInterval)};
        QWebSocket socket;
        m_activeSocket = &socket;
        const auto clearSocket = qScopeGuard([this]() { m_activeSocket = nullptr; });

        QNetworkRequest handshake{endpoint};
        handshake.setRawHeader("Authorization",
                               QByteArray{"Bearer "} + QByteArray::fromStdString(m_accessToken));
        QWebSocketHandshakeOptions handshakeOptions;
        handshakeOptions.setSubprotocols({QStringLiteral("jmap")});
        socket.open(handshake, handshakeOptions);
        qCInfo(logWebSocket) << "connecting";

        // Cancelling during the handshake aborts the socket, which wakes the state wait below.
        auto connectCancellation = cancellation.registerCallback([&socket]() { socket.abort(); });
        QElapsedTimer elapsed;
        elapsed.start();
        const auto timeoutMs =
            std::chrono::duration_cast<std::chrono::milliseconds>(connectTimeout).count();
        while (socket.state() != QAbstractSocket::ConnectedState && elapsed.elapsed() < timeoutMs)
        {
            if (cancellation.isCancelled())
            {
                socket.abort();
                co_return javelin::jmap::api::TransportError{
                    .code = javelin::jmap::api::TransportErrorCode::Cancelled,
                    .message = "JMAP WebSocket connection cancelled.",
                    .httpStatus = std::nullopt,
                };
            }
            if (socket.state() == QAbstractSocket::UnconnectedState)
            {
                const auto error = socket.errorString();
                co_return javelin::jmap::api::TransportError{
                    .code = javelin::jmap::api::TransportErrorCode::NetworkFailure,
                    .message =
                        error.isEmpty() ? "JMAP WebSocket handshake failed." : error.toStdString(),
                    .httpStatus = std::nullopt,
                };
            }

            const auto remaining =
                std::chrono::milliseconds{std::max<qint64>(1, timeoutMs - elapsed.elapsed())};
            static_cast<void>(co_await qCoro(&socket, &QWebSocket::stateChanged, remaining));
        }
        connectCancellation.reset();
        if (cancellation.isCancelled())
        {
            socket.abort();
            co_return javelin::jmap::api::TransportError{
                .code = javelin::jmap::api::TransportErrorCode::Cancelled,
                .message = "JMAP WebSocket connection cancelled.",
                .httpStatus = std::nullopt,
            };
        }
        if (socket.state() != QAbstractSocket::ConnectedState)
        {
            qCWarning(logWebSocket) << "connection timed out";
            socket.abort();
            co_return javelin::jmap::api::TransportError{
                .code = javelin::jmap::api::TransportErrorCode::NetworkFailure,
                .message = "Timed out establishing JMAP WebSocket.",
                .httpStatus = std::nullopt,
            };
        }
        if (socket.subprotocol() != QStringLiteral("jmap"))
        {
            qCWarning(logWebSocket) << "server rejected jmap subprotocol";
            socket.close();
            co_return javelin::jmap::api::TransportError{
                .code = javelin::jmap::api::TransportErrorCode::ResponseDecodingFailed,
                .message = "Server did not negotiate the jmap WebSocket subprotocol.",
                .httpStatus = std::nullopt,
            };
        }
        activity.recordActivity();
        qCInfo(logWebSocket) << "connected";

        const auto enable = encodeWebSocketPushEnable(subscription);
        if (!enable)
        {
            co_return javelin::jmap::api::TransportError{
                .code = javelin::jmap::api::TransportErrorCode::ResponseDecodingFailed,
                .message = "Failed to encode WebSocketPushEnable.",
                .httpStatus = std::nullopt,
            };
        }
        bool protocolActivityReceived = false;
        std::deque<QString> messages;
        // The receive loop sleeps on this timer until a message, a socket state change, a
        // cancellation, or the activity deadline wakes it.
        QTimer wakeup;
        wakeup.setSingleShot(true);
        const auto wake = [&wakeup]() { wakeup.start(0); };
        QObject::connect(&socket, &QWebSocket::textMessageReceived, &socket,
                         [&messages, &activity, &wake](QString message)
                         {
                             activity.recordActivity();
                             messages.push_back(std::move(message));
                             wake();
                         });
        QObject::connect(&socket, &QWebSocket::stateChanged, &wakeup, wake);
        const auto cancellationRegistration = cancellation.registerCallback(wake);
        QObject::connect(&socket, &QWebSocket::pong, &socket,
                         [&activity, &protocolActivityReceived](quint64, const QByteArray&)
                         {
                             protocolActivityReceived = true;
                             activity.recordActivity();
                             qCDebug(logWebSocket).noquote()
                                 << "server ping interval" << requestedPushPingInterval.count()
                                 << "seconds" << activity.serverBaseUrl();
                         });

        // Install the receive handlers before enabling push. A server may send the initial
        // StateChange immediately in response to WebSocketPushEnable.
        socket.sendTextMessage(QString::fromStdString(*enable));
        QStringList subscribedTypes;
        for (const auto& type : subscription.types)
            subscribedTypes.push_back(QString::fromStdString(type));
        qCDebug(logWebSocket).noquote()
            << "push subscription sent for" << subscribedTypes.join(QStringLiteral(", "))
            << activity.serverBaseUrl();

        QTimer pingTimer;
        pingTimer.setInterval(requestedPushPingInterval);
        QObject::connect(&pingTimer, &QTimer::timeout, &socket,
                         [&socket]()
                         {
                             if (socket.state() == QAbstractSocket::ConnectedState)
                                 socket.ping();
                         });
        pingTimer.start();

        bool pushStateSent =
            resumeTokenFor(subscription.resumeToken, PushMechanism::WebSocket).has_value();
        PushStreamSession stream{std::move(subscription), consumer};
        while (!cancellation.isCancelled())
        {
            if (socket.state() != QAbstractSocket::ConnectedState)
            {
                if (protocolActivityReceived || stream.summary().updateCount > 0)
                {
                    qCInfo(logWebSocket) << "healthy stream disconnected; reconnecting";
                    co_return stream.summary();
                }

                qCWarning(logWebSocket)
                    << "disconnected before protocol activity" << socket.errorString();
                co_return javelin::jmap::api::TransportError{
                    .code = javelin::jmap::api::TransportErrorCode::NetworkFailure,
                    .message = "JMAP WebSocket disconnected before protocol activity.",
                    .httpStatus = std::nullopt,
                };
            }
            if (activity.hasTimedOut())
            {
                qCWarning(logWebSocket) << "activity timeout";
                socket.abort();
                co_return javelin::jmap::api::TransportError{
                    .code = javelin::jmap::api::TransportErrorCode::NetworkFailure,
                    .message = "Timed out waiting for JMAP WebSocket activity.",
                    .httpStatus = std::nullopt,
                };
            }
            if (messages.empty())
            {
                wakeup.start(activity.untilTimeout() + std::chrono::milliseconds{1});
                co_await qCoro(wakeup).waitForTimeout();
                continue;
            }

            std::string buffer = messages.front().toStdString();
            messages.pop_front();
            auto parsed = parseWebSocketPushMessage(stream.subscription(), buffer);
            const bool parsedProtocolActivity = std::holds_alternative<PushPing>(parsed) ||
                                                std::holds_alternative<StateChangeEvent>(parsed) ||
                                                std::holds_alternative<CalendarAlertEvent>(parsed);
            auto outcome = co_await stream.accept(std::move(parsed));
            if (!std::holds_alternative<PushStreamProtocolFailure>(outcome))
                protocolActivityReceived = protocolActivityReceived || parsedProtocolActivity;
            if (const auto* error = std::get_if<PushStreamProtocolFailure>(&outcome))
            {
                qCWarning(logWebSocket).noquote()
                    << "invalid push message received" << QString::fromStdString(error->message);
            }
            if (const auto* rejected = std::get_if<PushStreamRequestRejected>(&outcome))
            {
                qCWarning(logWebSocket).noquote()
                    << "push request rejected" << QString::fromStdString(rejected->message);
                if (pushStateSent)
                {
                    // The server may not recognise a resumed pushState; enable push afresh once.
                    pushStateSent = false;
                    auto fresh = stream.subscription();
                    fresh.resumeToken = std::nullopt;
                    if (const auto retry = encodeWebSocketPushEnable(fresh))
                    {
                        socket.sendTextMessage(QString::fromStdString(*retry));
                        continue;
                    }
                }
                socket.close();
                co_return javelin::jmap::api::TransportError{
                    .code = javelin::jmap::api::TransportErrorCode::ResponseDecodingFailed,
                    .message = rejected->message,
                    .httpStatus = std::nullopt,
                };
            }
        }
        socket.close();
        qCInfo(logWebSocket) << "closed";
        co_return stream.summary();
    }
} // namespace javelin::jmap::sync
