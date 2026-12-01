#pragma once

#include "jmap/api/TransportSecurity.h"

#include <QString>
#include <QStringList>

#include <cstdint>

namespace javelin::gui::settings
{
    struct ConnectionSettings
    {
        QString id;
        std::uint64_t revision = 0;
        QString displayName;
        QString sessionUrl;
        QString loginEmail;
        QString tokenEndpoint;
        QString oauthClientId;
        QString oauthIssuer = {};
        QString oauthResource = {};
        QString oauthScope = {};
        QString revocationEndpoint = {};
        QString registrationClientUri = {};
        javelin::jmap::api::TransportSecurity transportSecurity =
            javelin::jmap::api::TransportSecurity::RequireTls;
        bool hasCredentials = false;
        QString credentialHandle = {};
        qint64 tokenExpiresAtEpochSeconds = 0;
        bool reauthenticationRequired = false;
        QStringList cachedAccountIds;
    };
} // namespace javelin::gui::settings
