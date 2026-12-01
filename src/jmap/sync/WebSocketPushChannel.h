#pragma once

#include "jmap/sync/StateChangeSource.h"

#include <optional>

class QWebSocket;

namespace javelin::jmap::sync
{
    [[nodiscard]] std::optional<std::string>
    encodeWebSocketPushEnable(const StateChangeSubscription& subscription);

    // RFC 8887 §4.2 requires a TLS (`wss`) endpoint. Cleartext loopback endpoints exist only for
    // tests that run a local WebSocket server.
    enum class WebSocketEndpointSecurity
    {
        RequireTls,
        AllowCleartextLoopbackForTesting,
    };

    class WebSocketStateChangeSource final : public StateChangeSource
    {
      public:
        WebSocketStateChangeSource(
            std::string url, std::string accessToken, StateChangeStatusCallback statusCallback = {},
            WebSocketEndpointSecurity security = WebSocketEndpointSecurity::RequireTls);
        ~WebSocketStateChangeSource() override;

        [[nodiscard]] QCoro::Task<StateChangeSourceResult>
        consume(StateChangeSubscription subscription, StateChangeConsumer& consumer,
                StateChangeCancellation& cancellation) override;
        void cancel() override;

      private:
        std::string m_url;
        std::string m_accessToken;
        StateChangeStatusCallback m_statusCallback;
        WebSocketEndpointSecurity m_security;
        QWebSocket* m_activeSocket = nullptr;
    };
} // namespace javelin::jmap::sync
