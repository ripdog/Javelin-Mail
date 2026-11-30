#pragma once

#include "jmap/api/TransportSecurity.h"
#include "jmap/sync/StateChangeSource.h"

#include <optional>

class QWebSocket;

namespace javelin::jmap::sync
{
    [[nodiscard]] std::optional<std::string>
    encodeWebSocketPushEnable(const StateChangeSubscription& subscription);

    // RFC 8887 §4.2 requires a TLS (`wss`) endpoint; a `ws` endpoint is used only by a connection
    // that explicitly allows unencrypted transport.
    class WebSocketStateChangeSource final : public StateChangeSource
    {
      public:
        WebSocketStateChangeSource(std::string url, std::string accessToken,
                                   javelin::jmap::api::TransportSecurity transportSecurity,
                                   StateChangeStatusCallback statusCallback = {});
        ~WebSocketStateChangeSource() override;

        [[nodiscard]] QCoro::Task<StateChangeSourceResult>
        consume(StateChangeSubscription subscription, StateChangeConsumer& consumer,
                StateChangeCancellation& cancellation) override;
        void cancel() override;

      private:
        std::string m_url;
        std::string m_accessToken;
        StateChangeStatusCallback m_statusCallback;
        javelin::jmap::api::TransportSecurity m_transportSecurity;
        QWebSocket* m_activeSocket = nullptr;
    };
} // namespace javelin::jmap::sync
