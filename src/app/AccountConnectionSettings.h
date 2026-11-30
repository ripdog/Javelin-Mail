#pragma once

#include "jmap/api/LiveConnectionSettings.h"

#include <cstdint>
#include <string>

namespace javelin::app
{

    struct AccountConnectionSettings
    {
        std::string connectionId;
        std::uint64_t revision = 0;
        std::string displayName = {};
        std::string sessionUrl;
        std::string loginEmail;
        std::string apiKey;
        std::string refreshToken;
        std::string tokenEndpoint;
        std::string oauthClientId;
        std::string oauthIssuer = {};
        std::string oauthResource = {};
        std::string oauthScope = {};
        std::string revocationEndpoint = {};
        std::string registrationClientUri = {};
        std::string registrationAccessToken = {};
        javelin::jmap::api::TransportSecurity transportSecurity =
            javelin::jmap::api::TransportSecurity::RequireTls;

        friend bool operator==(const AccountConnectionSettings&,
                               const AccountConnectionSettings&) = default;
    };

    // The subset of a configured connection that JMAP protocol services use to reach the server.
    [[nodiscard]] inline javelin::jmap::LiveConnectionSettings
    liveConnectionSettings(const AccountConnectionSettings& settings)
    {
        return {
            .sessionUrl = settings.sessionUrl,
            .loginEmail = settings.loginEmail,
            .apiKey = settings.apiKey,
            .transportSecurity = settings.transportSecurity,
        };
    }

} // namespace javelin::app
