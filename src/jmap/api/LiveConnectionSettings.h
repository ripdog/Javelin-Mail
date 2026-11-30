#pragma once

#include "jmap/api/TransportSecurity.h"

#include <string>

namespace javelin::jmap
{

    struct LiveConnectionSettings
    {
        std::string sessionUrl;
        std::string loginEmail;
        std::string apiKey;
        api::TransportSecurity transportSecurity = api::TransportSecurity::RequireTls;
    };

} // namespace javelin::jmap
