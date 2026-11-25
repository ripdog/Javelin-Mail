#pragma once

#include <QNetworkInformation>

namespace javelin::app
{
    // Only a definite Disconnected report pauses network work. Site, Local, and Unknown are
    // common on firewalled connectivity checks, LAN-hosted JMAP servers, and backends that cannot
    // classify the link; the JMAP server may still be reachable, so real transport outcomes decide
    // backoff instead.
    [[nodiscard]] constexpr bool
    reachabilityPermitsNetworkWork(const QNetworkInformation::Reachability reachability) noexcept
    {
        return reachability != QNetworkInformation::Reachability::Disconnected;
    }
} // namespace javelin::app
