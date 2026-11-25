#include "daemon/NetworkReachabilityPolicy.h"

#include <catch2/catch_test_macros.hpp>

TEST_CASE("only a disconnected network pauses daemon network work", "[daemon][network]")
{
    using Reachability = QNetworkInformation::Reachability;
    using javelin::app::reachabilityPermitsNetworkWork;

    CHECK(reachabilityPermitsNetworkWork(Reachability::Online));
    // A LAN-hosted JMAP server, or a firewalled connectivity check, reports Site or Local while
    // the configured server is still reachable.
    CHECK(reachabilityPermitsNetworkWork(Reachability::Site));
    CHECK(reachabilityPermitsNetworkWork(Reachability::Local));
    CHECK(reachabilityPermitsNetworkWork(Reachability::Unknown));
    CHECK_FALSE(reachabilityPermitsNetworkWork(Reachability::Disconnected));
}
