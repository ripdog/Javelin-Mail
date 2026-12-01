#include "jmap/auth/Auth.h"

#include <utility>

namespace javelin::jmap::auth
{

    bool OAuthToken::hasAccessToken() const
    {
        return !accessToken.empty();
    }

    bool OAuthToken::hasRefreshToken() const
    {
        return refreshToken.has_value() && !refreshToken->empty();
    }

    bool OAuthToken::isExpired(const Clock::time_point now, const std::chrono::seconds skew) const
    {
        if (!expiry.has_value())
        {
            return false;
        }

        return *expiry <= now + skew;
    }

    AccountCredentials connectionCredentials(const javelin::jmap::LiveConnectionSettings& settings,
                                             std::string accountId)
    {
        return {
            .accountId = std::move(accountId),
            .emailAddress = settings.loginEmail,
            .sessionUrl = settings.sessionUrl,
            .token =
                {
                    .accessToken = settings.apiKey,
                    .refreshToken = std::nullopt,
                    .expiry = std::nullopt,
                },
            .transportSecurity = settings.transportSecurity,
        };
    }

} // namespace javelin::jmap::auth
