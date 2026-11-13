#pragma once

#include "jmap/api/MethodEnvelope.h"

#include <QByteArray>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QString>

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace javelin::test
{
    // JMAP Calendars forbids requesting "recurrenceOverrides" together with "utcStart" or
    // "utcEnd", so base-event reads pair each CalendarEvent/get with a timing get under the
    // call id "<callId>-timing". This answers that timing get as a server would: the same
    // objects reduced to their id and UTC timing.
    [[nodiscard]] inline std::string calendarEventTimingArguments(std::string_view eventGet)
    {
        auto object = QJsonDocument::fromJson(
                          QByteArray{eventGet.data(), static_cast<qsizetype>(eventGet.size())})
                          .object();
        QJsonArray timings;
        for (const auto& value : object.value(QStringLiteral("list")).toArray())
        {
            const auto event = value.toObject();
            QJsonObject timing{{QStringLiteral("id"), event.value(QStringLiteral("id"))}};
            for (const auto& key : {QStringLiteral("utcStart"), QStringLiteral("utcEnd")})
                if (event.contains(key))
                    timing.insert(key, event.value(key));
            timings.push_back(timing);
        }
        object.insert(QStringLiteral("list"), timings);
        return QJsonDocument{object}.toJson(QJsonDocument::Compact).toStdString();
    }

    // Appends the matching timing response after every CalendarEvent/get response.
    [[nodiscard]] inline jmap::api::ResponseEnvelope
    withCalendarEventTimings(jmap::api::ResponseEnvelope envelope)
    {
        std::vector<jmap::api::MethodInvocation> responses;
        responses.reserve(envelope.methodResponses.size() * 2);
        for (auto& response : envelope.methodResponses)
        {
            const bool eventGet = response.name == "CalendarEvent/get";
            auto timing = eventGet
                              ? std::optional{jmap::api::MethodInvocation{
                                    .name = response.name,
                                    .arguments = calendarEventTimingArguments(response.arguments),
                                    .callId = response.callId + "-timing",
                                }}
                              : std::nullopt;
            responses.push_back(std::move(response));
            if (timing)
                responses.push_back(std::move(*timing));
        }
        envelope.methodResponses = std::move(responses);
        return envelope;
    }
} // namespace javelin::test
