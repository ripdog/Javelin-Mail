#pragma once

#include "jmap/api/TransportSecurity.h"

#include <QCoroTask>

#include <QUrl>

#include <optional>
#include <string>

namespace javelin::jmap::api
{
    // A configured server is used as given, subject to `security`; a server found from the email
    // address's domain is always reached over HTTPS.
    [[nodiscard]] QCoro::Task<std::optional<QUrl>> discoverSessionUrl(std::string configuredServer,
                                                                      std::string loginEmail,
                                                                      TransportSecurity security);
} // namespace javelin::jmap::api
