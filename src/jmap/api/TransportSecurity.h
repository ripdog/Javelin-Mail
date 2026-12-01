#pragma once

#include <QLatin1String>
#include <QUrl>

#include <cstdint>

namespace javelin::jmap::api
{
    // Whether a connection may reach its JMAP server without TLS. Unencrypted transport exposes the
    // access token and all account data to anyone on the network path, so it is only ever an
    // explicit per-account choice; everything else requires TLS.
    enum class TransportSecurity : std::uint8_t
    {
        RequireTls,
        AllowUnencrypted,
    };

    inline constexpr auto maximumTransportSecurity = TransportSecurity::AllowUnencrypted;

    // An HTTP endpoint is usable when it is `https`, or `http` for a connection that allows
    // unencrypted transport.
    [[nodiscard]] inline bool permitsHttpEndpoint(const TransportSecurity security, const QUrl& url)
    {
        if (!url.isValid() || url.host().isEmpty())
            return false;
        if (url.scheme().compare(QLatin1String("https"), Qt::CaseInsensitive) == 0)
            return true;
        return security == TransportSecurity::AllowUnencrypted &&
               url.scheme().compare(QLatin1String("http"), Qt::CaseInsensitive) == 0;
    }

    // A WebSocket endpoint (RFC 8887) is usable when it is `wss`, or `ws` for a connection that
    // allows unencrypted transport.
    [[nodiscard]] inline bool permitsWebSocketEndpoint(const TransportSecurity security,
                                                       const QUrl& url)
    {
        if (!url.isValid() || url.host().isEmpty())
            return false;
        if (url.scheme().compare(QLatin1String("wss"), Qt::CaseInsensitive) == 0)
            return true;
        return security == TransportSecurity::AllowUnencrypted &&
               url.scheme().compare(QLatin1String("ws"), Qt::CaseInsensitive) == 0;
    }
} // namespace javelin::jmap::api
