#include "app/CalendarInvitationService.h"

#include "jmap/api/CalendarMethods.h"
#include "jmap/api/MethodCaller.h"
#include "jmap/api/RequestBuilder.h"
#include "jmap/api/ResponseReader.h"
#include "jmap/cache/CalendarRepository.h"
#include "jmap/cache/SessionRepository.h"
#include "jmap/calendar/CalendarEventEditing.h"
#include "jmap/calendar/CalendarProtocolClient.h"
#include "jmap/calendar/CalendarReader.h"

#include <QCoroTask>

#include <KLocalizedString>

#include <QDate>
#include <QDateTime>
#include <QDebug>
#include <QLocale>
#include <QRegularExpression>
#include <QTimeZone>

#include <algorithm>
#include <limits>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>

namespace javelin::app
{
    namespace
    {
        struct CallFailure
        {
            QString message;
            bool cannotCalculateChanges = false;
        };

        template <typename Response> using CallResult = std::variant<Response, CallFailure>;

        [[nodiscard]] javelin::jmap::LiveConnectionSettings
        liveSettings(const AccountConnectionSettings& settings)
        {
            return {.sessionUrl = settings.sessionUrl,
                    .loginEmail = settings.loginEmail,
                    .apiKey = settings.apiKey};
        }

        [[nodiscard]] javelin::jmap::api::ApiRequestContext
        context(const javelin::jmap::LiveConnectionSettings& settings,
                const javelin::jmap::api::Session& session, std::string accountId)
        {
            return {.credentials = {.accountId = std::move(accountId),
                                    .emailAddress = settings.loginEmail,
                                    .sessionUrl = settings.sessionUrl,
                                    .token = {.accessToken = settings.apiKey,
                                              .refreshToken = std::nullopt,
                                              .expiry = std::nullopt}},
                    .apiUrl = session.apiUrl,
                    .requestLimits = javelin::jmap::api::coreRequestLimits(session)};
        }

        template <typename Response>
        QCoro::Task<CallResult<Response>>
        call(javelin::jmap::calendar::CalendarProtocolClient& protocolClient,
             const javelin::jmap::LiveConnectionSettings& settings,
             const javelin::jmap::api::Session& session, const std::string& accountId,
             const javelin::jmap::api::MethodRequest<Response>& request, std::string callId)
        {
            javelin::jmap::api::RequestBuilder builder;
            builder.useCore().useCapability(
                std::string{javelin::jmap::api::calendarsCapabilityUri});
            const auto handle = builder.call(request, std::move(callId));
            const auto result = co_await protocolClient.call(context(settings, session, accountId),
                                                             std::move(builder));
            const auto* envelope = std::get_if<javelin::jmap::api::ResponseEnvelope>(&result);
            if (envelope == nullptr)
            {
                co_return CallFailure{.message = QStringLiteral("JMAP calendar request failed")};
            }
            const auto read = javelin::jmap::api::ResponseReader{*envelope}.require(handle);
            if (const auto* error = std::get_if<javelin::jmap::api::ResponseReaderError>(&read))
            {
                co_return CallFailure{
                    .message = QString::fromStdString(error->message),
                    .cannotCalculateChanges = error->methodError.has_value() &&
                                              error->methodError->type == "cannotCalculateChanges",
                };
            }
            co_return std::get<Response>(read);
        }

        // JMAP Calendars forbids requesting "recurrenceOverrides" together with "utcStart" or
        // "utcEnd"; getEvents reads UTC timing with a separate timing get in the same request.
        [[nodiscard]] const std::vector<std::string>& eventProperties()
        {
            static const std::vector<std::string> properties{"id",
                                                             "baseEventId",
                                                             "recurrenceId",
                                                             "uid",
                                                             "calendarIds",
                                                             "title",
                                                             "description",
                                                             "locations",
                                                             "start",
                                                             "duration",
                                                             "timeZone",
                                                             "showWithoutTime",
                                                             "isDraft",
                                                             "isOrigin",
                                                             "status",
                                                             "organizerCalendarAddress",
                                                             "useDefaultAlerts",
                                                             "alerts",
                                                             "recurrenceRule",
                                                             "recurrenceOverrides",
                                                             "participants"};
            return properties;
        }

        [[nodiscard]] const std::vector<std::string>& notificationProperties()
        {
            static const std::vector<std::string> properties{
                "id",      "created", "changedBy", "comment", "type", "calendarEventId",
                "isDraft", "event",   "eventPatch"};
            return properties;
        }

        [[nodiscard]] const std::vector<std::string>& participantIdentityProperties()
        {
            static const std::vector<std::string> properties{"id", "name", "calendarAddress",
                                                             "isDefault"};
            return properties;
        }

        [[nodiscard]] std::size_t getBatchLimit(const javelin::jmap::api::Session& session)
        {
            if (session.capabilities.coreDetails &&
                session.capabilities.coreDetails->maxObjectsInGet)
                return static_cast<std::size_t>(*session.capabilities.coreDetails->maxObjectsInGet);
            return 256;
        }

        QCoro::Task<CallResult<javelin::jmap::api::CalendarEventGetResponse>>
        getEvents(javelin::jmap::calendar::CalendarProtocolClient& protocolClient,
                  const javelin::jmap::LiveConnectionSettings& settings,
                  const javelin::jmap::api::Session& session, const std::string& accountId,
                  const std::vector<std::string>& ids,
                  const javelin::jmap::calendar::TimeZoneId& zone)
        {
            const auto limit = getBatchLimit(session);
            if (limit == 0)
                co_return CallFailure{
                    .message = QStringLiteral("Server advertises maxObjectsInGet as zero")};
            javelin::jmap::api::CalendarEventGetResponse combined{
                .accountId = accountId, .state = {}, .list = {}, .notFound = {}};
            std::size_t offset = 0;
            bool first = true;
            do
            {
                const auto count = std::min(limit, ids.size() - offset);
                std::vector<std::string> batch{ids.begin() + static_cast<std::ptrdiff_t>(offset),
                                               ids.begin() +
                                                   static_cast<std::ptrdiff_t>(offset + count)};
                const auto method =
                    javelin::jmap::api::calendarEventGet({.accountId = accountId,
                                                          .ids = batch,
                                                          .idsReference = std::nullopt,
                                                          .properties = eventProperties(),
                                                          .recurrenceOverridesBefore = std::nullopt,
                                                          .recurrenceOverridesAfter = std::nullopt,
                                                          .reduceParticipants = false,
                                                          .timeZone = zone});
                const auto timingMethod =
                    javelin::jmap::api::calendarEventTimingGet({.accountId = accountId,
                                                                .ids = std::move(batch),
                                                                .idsReference = std::nullopt,
                                                                .timeZone = zone});
                if (!method || !timingMethod)
                    co_return CallFailure{
                        .message = QStringLiteral("Unable to serialize CalendarEvent/get")};
                javelin::jmap::api::RequestBuilder builder;
                builder.useCore().useCapability(
                    std::string{javelin::jmap::api::calendarsCapabilityUri});
                const auto handle = builder.call(*method, "calendar-invitation-event-get");
                const auto timingHandle =
                    builder.call(*timingMethod, "calendar-invitation-event-get-timing");
                const auto result = co_await protocolClient.call(
                    context(settings, session, accountId), std::move(builder));
                const auto* envelope = std::get_if<javelin::jmap::api::ResponseEnvelope>(&result);
                if (envelope == nullptr)
                    co_return CallFailure{.message =
                                              QStringLiteral("JMAP calendar request failed")};
                const javelin::jmap::api::ResponseReader reader{*envelope};
                const auto read = reader.require(handle);
                if (const auto* error = std::get_if<javelin::jmap::api::ResponseReaderError>(&read))
                    co_return CallFailure{.message = QString::fromStdString(error->message)};
                const auto timingRead = reader.require(timingHandle);
                if (const auto* error =
                        std::get_if<javelin::jmap::api::ResponseReaderError>(&timingRead))
                    co_return CallFailure{.message = QString::fromStdString(error->message)};
                auto page = std::get<javelin::jmap::api::CalendarEventGetResponse>(read);
                if (const auto mergeError = javelin::jmap::api::mergeCalendarEventTimings(
                        page,
                        std::get<javelin::jmap::api::CalendarEventTimingGetResponse>(timingRead)))
                    co_return CallFailure{.message = QString::fromStdString(*mergeError)};
                if (first)
                {
                    combined.state = page.state;
                    first = false;
                }
                else if (combined.state != page.state)
                {
                    co_return CallFailure{
                        .message = QStringLiteral("CalendarEvent/get batches changed state")};
                }
                combined.list.insert(combined.list.end(),
                                     std::make_move_iterator(page.list.begin()),
                                     std::make_move_iterator(page.list.end()));
                combined.notFound.insert(combined.notFound.end(),
                                         std::make_move_iterator(page.notFound.begin()),
                                         std::make_move_iterator(page.notFound.end()));
                offset += count;
            } while (offset < ids.size());
            co_return combined;
        }

        QCoro::Task<CallResult<javelin::jmap::api::CalendarEventNotificationGetResponse>>
        getNotifications(javelin::jmap::calendar::CalendarProtocolClient& protocolClient,
                         const javelin::jmap::LiveConnectionSettings& settings,
                         const javelin::jmap::api::Session& session, const std::string& accountId,
                         const std::vector<std::string>& ids)
        {
            const auto limit = getBatchLimit(session);
            if (limit == 0)
                co_return CallFailure{
                    .message = QStringLiteral("Server advertises maxObjectsInGet as zero")};
            javelin::jmap::api::CalendarEventNotificationGetResponse combined{
                .accountId = accountId, .state = {}, .list = {}, .notFound = {}};
            std::size_t offset = 0;
            bool first = true;
            do
            {
                const auto count = std::min(limit, ids.size() - offset);
                std::vector<std::string> batch{ids.begin() + static_cast<std::ptrdiff_t>(offset),
                                               ids.begin() +
                                                   static_cast<std::ptrdiff_t>(offset + count)};
                const auto method = javelin::jmap::api::calendarEventNotificationGet(
                    {.accountId = accountId,
                     .ids = std::move(batch),
                     .idsReference = std::nullopt,
                     .properties = notificationProperties()});
                if (!method)
                    co_return CallFailure{.message = QStringLiteral(
                                              "Unable to serialize CalendarEventNotification/get")};
                auto response = co_await call(protocolClient, settings, session, accountId, *method,
                                              "calendar-invitation-notification-get");
                if (const auto* failure = std::get_if<CallFailure>(&response))
                    co_return *failure;
                auto page = std::get<javelin::jmap::api::CalendarEventNotificationGetResponse>(
                    std::move(response));
                if (first)
                {
                    combined.state = page.state;
                    first = false;
                }
                else if (combined.state != page.state)
                {
                    co_return CallFailure{
                        .message =
                            QStringLiteral("CalendarEventNotification/get batches changed state")};
                }
                combined.list.insert(combined.list.end(),
                                     std::make_move_iterator(page.list.begin()),
                                     std::make_move_iterator(page.list.end()));
                combined.notFound.insert(combined.notFound.end(),
                                         std::make_move_iterator(page.notFound.begin()),
                                         std::make_move_iterator(page.notFound.end()));
                offset += count;
            } while (offset < ids.size());
            co_return combined;
        }

        template <typename Response, typename MakeRequest>
        QCoro::Task<CallResult<std::vector<std::string>>>
        queryIds(javelin::jmap::calendar::CalendarProtocolClient& protocolClient,
                 const javelin::jmap::LiveConnectionSettings& settings,
                 const javelin::jmap::api::Session& session, const std::string& accountId,
                 MakeRequest makeRequest)
        {
            constexpr std::uint64_t pageLimit = 256;
            std::vector<std::string> ids;
            std::optional<std::string> queryState;
            std::optional<std::uint64_t> total;
            for (;;)
            {
                const auto method = makeRequest(static_cast<std::uint64_t>(ids.size()), pageLimit,
                                                !total.has_value());
                if (!method)
                    co_return CallFailure{.message = QStringLiteral("Unable to serialize query")};
                auto response = co_await call(protocolClient, settings, session, accountId, *method,
                                              "calendar-invitation-query");
                if (const auto* failure = std::get_if<CallFailure>(&response))
                    co_return *failure;
                auto page = std::get<Response>(std::move(response));
                if (!queryState)
                    queryState = page.queryState;
                else if (*queryState != page.queryState)
                    co_return CallFailure{.message =
                                              QStringLiteral("Query state changed while paging")};
                if (!total)
                    total = page.total;
                const auto pageSize = page.ids.size();
                ids.insert(ids.end(), std::make_move_iterator(page.ids.begin()),
                           std::make_move_iterator(page.ids.end()));
                if (total && ids.size() >= *total)
                    break;
                if (pageSize == 0)
                    co_return CallFailure{.message =
                                              QStringLiteral("Query pagination stopped early")};
                if (pageSize < pageLimit)
                    break;
            }
            co_return ids;
        }

        [[nodiscard]] QDateTime expandedWindowEnd(QDateTime start, const std::string_view duration)
        {
            static const QRegularExpression pattern{QStringLiteral(
                R"(^P(?:(\d+)Y)?(?:(\d+)M)?(?:(\d+)W)?(?:(\d+)D)?(?:T(?:(\d+)H)?(?:(\d+)M)?(?:(\d+)S)?)?$)")};
            const auto match = pattern.match(QString::fromStdString(std::string{duration}));
            if (!match.hasMatch())
                return start.addYears(1);
            auto end = start;
            end = end.addYears(match.captured(1).toInt());
            end = end.addMonths(match.captured(2).toInt());
            end = end.addDays(match.captured(3).toInt() * 7 + match.captured(4).toInt());
            end = end.addSecs(match.captured(5).toLongLong() * 3600 +
                              match.captured(6).toLongLong() * 60 + match.captured(7).toLongLong());
            return end > start ? end : start.addYears(1);
        }

        QCoro::Task<CallResult<std::optional<javelin::jmap::calendar::CalendarEvent>>>
        nextExpandedOccurrence(javelin::jmap::calendar::CalendarProtocolClient& protocolClient,
                               const javelin::jmap::LiveConnectionSettings& settings,
                               const javelin::jmap::api::Session& session,
                               const std::string& accountId,
                               const javelin::jmap::calendar::CalendarEvent& event,
                               const javelin::jmap::calendar::TimeZoneId& zone,
                               const std::string_view windowDuration)
        {
            auto cursor = QDateTime::currentDateTime();
            const auto maxDate = [&]() -> QDateTime
            {
                const auto account = session.accounts.find(accountId);
                if (account == session.accounts.end() ||
                    !account->second.accountCapabilities.calendars)
                    return cursor.addYears(128);
                const auto value = QString::fromStdString(
                    account->second.accountCapabilities.calendars->maxDateTime);
                const auto parsed = QDateTime::fromString(value, Qt::ISODate);
                return parsed.isValid() ? parsed.toLocalTime() : cursor.addYears(128);
            }();

            for (int window = 0; window < 128 && cursor < maxDate; ++window)
            {
                auto end = expandedWindowEnd(cursor, windowDuration);
                if (end > maxDate)
                    end = maxDate;
                const javelin::jmap::calendar::LocalDateTime after{
                    .value =
                        cursor.toString(QStringLiteral("yyyy-MM-dd'T'HH:mm:ss")).toStdString()};
                const javelin::jmap::calendar::LocalDateTime before{
                    .value = end.toString(QStringLiteral("yyyy-MM-dd'T'HH:mm:ss")).toStdString()};
                const javelin::jmap::api::CalendarEventQueryRequest queryRequest{
                    .accountId = accountId,
                    .filter = {.inCalendar = std::nullopt,
                               .after = after,
                               .before = before,
                               .text = std::nullopt,
                               .uid = event.uid},
                    .expandRecurrences = true,
                    .timeZone = zone,
                    .position = 0,
                    .limit = 1,
                    .calculateTotal = false};
                const auto method = javelin::jmap::api::calendarEventQuery(queryRequest);
                if (!method)
                    co_return CallFailure{
                        .message = QStringLiteral("Unable to serialize next occurrence query")};
                auto queried = co_await call(protocolClient, settings, session, accountId, *method,
                                             "calendar-invitation-next-occurrence");
                if (const auto* failure = std::get_if<CallFailure>(&queried))
                    co_return *failure;
                auto query =
                    std::get<javelin::jmap::api::CalendarEventQueryResponse>(std::move(queried));
                if (!query.ids.empty())
                {
                    const std::vector<std::string> occurrenceIds{query.ids.front()};
                    auto loaded = co_await getEvents(protocolClient, settings, session, accountId,
                                                     occurrenceIds, zone);
                    if (const auto* failure = std::get_if<CallFailure>(&loaded))
                        co_return *failure;
                    auto response =
                        std::get<javelin::jmap::api::CalendarEventGetResponse>(std::move(loaded));
                    if (!response.list.empty())
                        co_return std::make_optional(response.list.front());
                }
                if (end <= cursor)
                    break;
                cursor = end;
            }
            co_return std::optional<javelin::jmap::calendar::CalendarEvent>{};
        }

        [[nodiscard]] std::string invitationScopeKey(
            const std::string_view eventId,
            const std::optional<javelin::jmap::calendar::LocalDateTime>& recurrenceId)
        {
            std::string key{eventId};
            key.push_back('\0');
            if (recurrenceId)
                key += recurrenceId->value;
            return key;
        }

        [[nodiscard]] const javelin::jmap::calendar::Attendee*
        selfParticipant(const javelin::jmap::calendar::CalendarEvent& event,
                        const std::vector<javelin::jmap::calendar::ParticipantIdentity>& identities)
        {
            const auto match = [&event](const auto& identity) -> std::optional<std::size_t>
            {
                return javelin::jmap::calendar::participantIndexForAddress(
                    event, identity.calendarAddress);
            };
            for (const auto& identity : identities)
            {
                if (!identity.isDefault)
                    continue;
                if (const auto index = match(identity))
                    return &event.attendees[*index];
            }
            for (const auto& identity : identities)
                if (const auto index = match(identity))
                    return &event.attendees[*index];
            return nullptr;
        }

        [[nodiscard]] bool rsvpAllowed(
            const javelin::jmap::calendar::CalendarEvent& event,
            const std::unordered_map<std::string, javelin::jmap::calendar::Calendar>& calendars)
        {
            bool hasMembership = false;
            for (const auto& [calendarId, present] : event.calendarIds)
            {
                if (!present)
                    continue;
                hasMembership = true;
                const auto calendar = calendars.find(calendarId);
                if (calendar == calendars.end() || !calendar->second.myRights.mayRSVP)
                    return false;
            }
            return hasMembership;
        }

        [[nodiscard]] bool
        hasCurrentOrFutureOccurrence(const javelin::jmap::calendar::CalendarEvent& event)
        {
            const auto nowUtc = QDateTime::currentDateTimeUtc();
            if (event.utcEnd)
            {
                const auto end =
                    QDateTime::fromString(QString::fromStdString(event.utcEnd->value), Qt::ISODate);
                if (end.isValid() && end >= nowUtc)
                    return true;
                if (!event.recurrenceRule)
                    return false;
            }
            if (event.recurrenceRule)
            {
                if (!event.recurrenceRule->until)
                    return true;
                const auto until = QString::fromStdString(event.recurrenceRule->until->value);
                return until.left(10) >= QDate::currentDate().toString(Qt::ISODate);
            }
            return QString::fromStdString(event.start.value).left(10) >=
                   QDate::currentDate().toString(Qt::ISODate);
        }

        [[nodiscard]] std::optional<javelin::jmap::cache::CalendarInvitationProjection>
        pendingProjection(
            const javelin::jmap::calendar::CalendarEvent& baseEvent,
            const javelin::jmap::calendar::CalendarEvent& effectiveEvent,
            std::optional<javelin::jmap::calendar::LocalDateTime> recurrenceId,
            const std::vector<javelin::jmap::calendar::ParticipantIdentity>& identities,
            const std::unordered_map<std::string, javelin::jmap::calendar::Calendar>& calendars,
            std::optional<std::string> sourceNotificationId, bool enqueueDesktopNotification,
            bool knownFutureFromQuery)
        {
            if (baseEvent.id.empty() || baseEvent.isDraft || baseEvent.isOrigin ||
                baseEvent.status == std::optional<std::string>{"cancelled"})
                return std::nullopt;
            const auto* participant = selfParticipant(effectiveEvent, identities);
            if (participant == nullptr || participant->isOwner ||
                participant->participationStatus != "needs-action")
                return std::nullopt;
            if (!rsvpAllowed(baseEvent, calendars))
                return std::nullopt;
            if (!knownFutureFromQuery && !hasCurrentOrFutureOccurrence(effectiveEvent))
                return std::nullopt;
            return javelin::jmap::cache::CalendarInvitationProjection{
                .event = baseEvent,
                .eventId = baseEvent.id,
                .recurrenceId = recurrenceId,
                .selfParticipantId = participant->id,
                .sourceNotificationId = std::move(sourceNotificationId),
                .displayRecurrenceId = recurrenceId,
                .displayStart =
                    recurrenceId
                        ? std::optional<javelin::jmap::calendar::LocalDateTime>{effectiveEvent
                                                                                    .start}
                        : std::nullopt,
                .displayUtcStart = recurrenceId ? effectiveEvent.utcStart : std::nullopt,
                .enqueueDesktopNotification = enqueueDesktopNotification,
            };
        }

        [[nodiscard]] bool
        occurrenceOverridesParticipant(const javelin::jmap::calendar::CalendarEvent& baseEvent,
                                       const javelin::jmap::calendar::LocalDateTime& recurrenceId,
                                       const javelin::jmap::calendar::Attendee& participant)
        {
            const auto occurrence = baseEvent.recurrenceOverrides.find(recurrenceId.value);
            if (occurrence == baseEvent.recurrenceOverrides.end())
                return false;
            return occurrence->second.participantOverrides.contains(participant.id) ||
                   occurrence->second.participantParticipationStatus.contains(participant.id);
        }

        [[nodiscard]] QString notificationBody(
            const javelin::jmap::cache::CalendarInvitationDispatchCandidate& invitation)
        {
            const auto display =
                invitation.utcStart
                    ? QDateTime::fromString(QString::fromStdString(invitation.utcStart->value),
                                            Qt::ISODate)
                          .toLocalTime()
                    : QDateTime::fromString(QString::fromStdString(invitation.start.value),
                                            Qt::ISODate);
            QStringList lines;
            if (!invitation.organizer.empty())
                lines.push_back(i18n("From %1", QString::fromStdString(invitation.organizer)));
            if (display.isValid())
                lines.push_back(QLocale{}.toString(display, QLocale::ShortFormat));
            if (invitation.location && invitation.location->size() <= 120)
                lines.push_back(QString::fromStdString(*invitation.location));
            return lines.join(QLatin1Char('\n'));
        }
    } // namespace

    CalendarInvitationService::CalendarInvitationService(
        javelin::jmap::cache::DatabaseConnection& connection,
        javelin::jmap::calendar::CalendarProtocolClient& protocolClient,
        javelin::jmap::calendar::CalendarReader& reader,
        CalendarInvitationAccountSource& accountSource, QObject* parent)
        : QObject(parent), m_connection(connection), m_protocolClient(protocolClient),
          m_reader(reader), m_accountSource(accountSource), m_repository(connection)
    {
        m_syncTimer.setSingleShot(true);
        m_syncTimer.setInterval(150);
        connect(&m_syncTimer, &QTimer::timeout, this,
                &CalendarInvitationService::synchronizeQueuedOwners);
        m_dispatchTimer.setSingleShot(true);
        m_dispatchTimer.setInterval(0);
        connect(&m_dispatchTimer, &QTimer::timeout, this,
                &CalendarInvitationService::dispatchPending);
        m_dispatchRetryTimer.setSingleShot(true);
        m_dispatchRetryTimer.setInterval(60000);
        connect(&m_dispatchRetryTimer, &QTimer::timeout, this,
                &CalendarInvitationService::dispatchPending);
    }

    void CalendarInvitationService::start()
    {
        if (m_started)
            return;
        m_started = true;
        if (const auto error = m_repository.recoverDispatches())
            qWarning().noquote() << "Recover calendar invitation dispatches:" << error->message;
        dispatchPending();
        refreshPresentationState();
    }

    void CalendarInvitationService::scheduleOwner(std::string ownerAccountId,
                                                  const bool refreshParticipantIdentities)
    {
        if (!m_started || ownerAccountId.empty())
            return;
        auto [pending, inserted] =
            m_pendingOwners.try_emplace(std::move(ownerAccountId), refreshParticipantIdentities);
        if (!inserted)
            pending->second = pending->second || refreshParticipantIdentities;
        if (!m_syncTimer.isActive())
            m_syncTimer.start();
    }

    void CalendarInvitationService::synchronizeQueuedOwners()
    {
        auto owners = std::exchange(m_pendingOwners, {});
        for (auto& [ownerAccountId, refreshParticipantIdentities] : owners)
        {
            if (!m_runningOwners.insert(ownerAccountId).second)
            {
                auto [pending, inserted] =
                    m_pendingOwners.try_emplace(ownerAccountId, refreshParticipantIdentities);
                if (!inserted)
                    pending->second = pending->second || refreshParticipantIdentities;
                continue;
            }
            const auto key = ownerAccountId;
            auto task = synchronizeOwner(ownerAccountId, refreshParticipantIdentities);
            QCoro::connect(std::move(task), this,
                           [this, key]
                           {
                               m_runningOwners.erase(key);
                               if (m_pendingOwners.contains(key) && !m_syncTimer.isActive())
                                   m_syncTimer.start();
                           });
        }
    }

    QCoro::Task<void>
    CalendarInvitationService::synchronizeOwner(std::string ownerAccountId,
                                                const bool refreshParticipantIdentities)
    {
        const auto connectionSettings = m_accountSource.connectionSettingsFor(ownerAccountId);
        if (!connectionSettings)
            co_return;
        javelin::jmap::cache::SessionRepository sessions{m_connection};
        const auto loadedSession = sessions.load(ownerAccountId);
        if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&loadedSession))
        {
            qWarning().noquote() << "Load calendar invitation session:" << error->message;
            co_return;
        }
        const auto& session = std::get<std::optional<javelin::jmap::api::Session>>(loadedSession);
        if (!session || !session->capabilities.calendars)
            co_return;
        const auto settings = liveSettings(*connectionSettings);
        const javelin::jmap::calendar::TimeZoneId zone{
            .value = QTimeZone::systemTimeZoneId().toStdString()};
        const javelin::jmap::calendar::LocalDateTime nowLocal{
            .value = QDateTime::currentDateTime()
                         .toString(QStringLiteral("yyyy-MM-dd'T'HH:mm:ss"))
                         .toStdString()};

        for (const auto& [accountId, account] : session->accounts)
        {
            if (!account.accountCapabilities.calendars)
                continue;

            const auto calendarListResult = m_reader.calendars(accountId);
            if (const auto* readError =
                    std::get_if<javelin::jmap::OperationError>(&calendarListResult))
            {
                qWarning().noquote() << "Read invitation calendar metadata:" << readError->message;
                continue;
            }
            const auto& calendarList =
                std::get<std::vector<javelin::jmap::calendar::Calendar>>(calendarListResult);

            javelin::jmap::cache::CalendarRepository calendarRepository{m_connection};
            const auto calendarStateResult = calendarRepository.stateToken(accountId, "Calendar");
            if (const auto* error =
                    std::get_if<javelin::jmap::cache::DatabaseError>(&calendarStateResult))
            {
                qWarning().noquote() << "Read invitation calendar state:" << error->message;
                continue;
            }
            if (!std::get<std::optional<std::string>>(calendarStateResult).has_value())
            {
                qDebug().noquote() << "defer invitation sync until calendar metadata is ready"
                                   << QString::fromStdString(accountId);
                continue;
            }
            const auto identityStateResult =
                calendarRepository.stateToken(accountId, "ParticipantIdentity");
            if (const auto* error =
                    std::get_if<javelin::jmap::cache::DatabaseError>(&identityStateResult))
            {
                qWarning().noquote() << "Read participant identity state:" << error->message;
                continue;
            }
            const auto& identityState = std::get<std::optional<std::string>>(identityStateResult);
            const bool shouldRefreshIdentities = refreshParticipantIdentities ||
                                                 !identityState.has_value() ||
                                                 identityState->empty();
            std::vector<javelin::jmap::calendar::ParticipantIdentity> identities;
            if (shouldRefreshIdentities)
            {
                const auto identityMethod = javelin::jmap::api::participantIdentityGet(
                    {.accountId = accountId,
                     .ids = std::nullopt,
                     .idsReference = std::nullopt,
                     .properties = participantIdentityProperties()});
                if (!identityMethod)
                {
                    qWarning() << "Unable to serialize participant identity request";
                    continue;
                }
                auto identitiesResponse =
                    co_await call(m_protocolClient, settings, *session, accountId, *identityMethod,
                                  "calendar-invitation-identities");
                if (const auto* failure = std::get_if<CallFailure>(&identitiesResponse))
                {
                    qWarning().noquote() << "Refresh participant identities:" << failure->message;
                    continue;
                }
                auto identityGet = std::get<javelin::jmap::api::ParticipantIdentityGetResponse>(
                    std::move(identitiesResponse));
                if (const auto error = m_repository.replaceParticipantIdentities(
                        accountId, identityGet.state, identityGet.list))
                {
                    qWarning().noquote() << "Store participant identities:" << error->message;
                    continue;
                }
                identities = std::move(identityGet.list);
            }
            else
            {
                const auto identitiesResult = m_reader.participantIdentities(accountId);
                if (const auto* readError =
                        std::get_if<javelin::jmap::OperationError>(&identitiesResult))
                {
                    qWarning().noquote()
                        << "Read cached participant identities:" << readError->message;
                    continue;
                }
                identities = std::get<std::vector<javelin::jmap::calendar::ParticipantIdentity>>(
                    identitiesResult);
            }

            std::unordered_map<std::string, javelin::jmap::calendar::Calendar> calendars;
            for (const auto& calendar : calendarList)
                calendars.insert_or_assign(calendar.id, calendar);

            const auto stateResult =
                calendarRepository.stateToken(accountId, "CalendarEventNotification");
            if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&stateResult))
            {
                qWarning().noquote() << "Read invitation notification state:" << error->message;
                continue;
            }
            const auto previousNotificationState =
                std::get<std::optional<std::string>>(stateResult);
            const bool baseline =
                !previousNotificationState.has_value() || previousNotificationState->empty();

            std::vector<std::string> notificationIds;
            std::vector<std::string> deletedNotificationIds;
            std::unordered_set<std::string> newlyCreatedNotificationIds;
            std::unordered_set<std::string> knownNotificationIds;
            std::string notificationState;
            bool fullNotificationReconciliation = baseline;
            if (!baseline)
            {
                auto sinceState = *previousNotificationState;
                std::size_t changesPageCount = 0;
                for (;;)
                {
                    if (changesPageCount >= calendarInvitationChangesPageLimit)
                    {
                        qWarning() << "CalendarEventNotification/changes exceeded the bounded page "
                                      "limit; falling back to full reconciliation";
                        fullNotificationReconciliation = true;
                        break;
                    }
                    ++changesPageCount;
                    const auto changesMethod = javelin::jmap::api::calendarEventNotificationChanges(
                        {.accountId = accountId, .sinceState = sinceState, .maxChanges = 256});
                    if (!changesMethod)
                    {
                        fullNotificationReconciliation = true;
                        break;
                    }
                    auto changesResponse =
                        co_await call(m_protocolClient, settings, *session, accountId,
                                      *changesMethod, "calendar-invitation-notification-changes");
                    if (const auto* failure = std::get_if<CallFailure>(&changesResponse))
                    {
                        if (failure->cannotCalculateChanges)
                        {
                            fullNotificationReconciliation = true;
                            break;
                        }
                        qWarning().noquote()
                            << "Synchronize invitation notification changes:" << failure->message;
                        notificationState.clear();
                        break;
                    }
                    auto changes =
                        std::get<javelin::jmap::api::CalendarEventNotificationChangesResponse>(
                            std::move(changesResponse));
                    notificationIds.insert(notificationIds.end(), changes.created.begin(),
                                           changes.created.end());
                    newlyCreatedNotificationIds.insert(changes.created.begin(),
                                                       changes.created.end());
                    notificationIds.insert(notificationIds.end(), changes.updated.begin(),
                                           changes.updated.end());
                    deletedNotificationIds.insert(deletedNotificationIds.end(),
                                                  changes.destroyed.begin(),
                                                  changes.destroyed.end());
                    notificationState = changes.newState;
                    if (!changes.hasMoreChanges)
                        break;
                    if (changes.newState == sinceState)
                    {
                        qWarning()
                            << "CalendarEventNotification/changes did not advance state while "
                               "more changes were advertised; falling back to full "
                               "reconciliation";
                        fullNotificationReconciliation = true;
                        break;
                    }
                    sinceState = changes.newState;
                }
                if (!fullNotificationReconciliation && notificationState.empty())
                    continue;
            }

            if (fullNotificationReconciliation)
            {
                if (!baseline)
                {
                    const auto known = m_repository.notificationIds(accountId);
                    if (const auto* error =
                            std::get_if<javelin::jmap::cache::DatabaseError>(&known))
                    {
                        qWarning().noquote()
                            << "Read known calendar event notifications:" << error->message;
                        continue;
                    }
                    const auto& values = std::get<std::vector<std::string>>(known);
                    knownNotificationIds.insert(values.begin(), values.end());
                }
                auto queried =
                    co_await queryIds<javelin::jmap::api::CalendarEventNotificationQueryResponse>(
                        m_protocolClient, settings, *session, accountId,
                        [accountId](const std::uint64_t position, const std::uint64_t limit,
                                    const bool calculateTotal)
                        {
                            return javelin::jmap::api::calendarEventNotificationQuery(
                                {.accountId = accountId,
                                 .filter = {},
                                 .position = position,
                                 .limit = limit,
                                 .calculateTotal = calculateTotal});
                        });
                if (const auto* failure = std::get_if<CallFailure>(&queried))
                {
                    qWarning().noquote()
                        << "Query calendar event notifications:" << failure->message;
                    continue;
                }
                notificationIds = std::get<std::vector<std::string>>(std::move(queried));
                deletedNotificationIds.clear();
            }
            std::ranges::sort(notificationIds);
            notificationIds.erase(std::unique(notificationIds.begin(), notificationIds.end()),
                                  notificationIds.end());
            auto notificationsResponse = co_await getNotifications(
                m_protocolClient, settings, *session, accountId, notificationIds);
            if (const auto* failure = std::get_if<CallFailure>(&notificationsResponse))
            {
                qWarning().noquote() << "Fetch calendar event notifications:" << failure->message;
                continue;
            }
            auto notifications = std::get<javelin::jmap::api::CalendarEventNotificationGetResponse>(
                std::move(notificationsResponse));
            if (fullNotificationReconciliation && !baseline)
            {
                for (const auto& notification : notifications.list)
                {
                    if (notification.type ==
                            javelin::jmap::calendar::CalendarEventNotificationType::Created &&
                        !knownNotificationIds.contains(notification.id))
                        newlyCreatedNotificationIds.insert(notification.id);
                }
            }
            const bool notificationStateMoved =
                !fullNotificationReconciliation && notifications.state != notificationState;
            if (notificationStateMoved)
            {
                qWarning() << "CalendarEventNotification state moved during reconciliation; "
                              "scheduling a follow-up after committing progress";
            }
            else
            {
                notificationState = notifications.state;
            }

            std::vector<std::string> eventIds;
            std::unordered_map<std::string, std::string> createdSourceByScope;
            std::unordered_map<std::string, javelin::jmap::calendar::CalendarEvent>
                createdSnapshotByScope;
            std::unordered_set<std::string> createdEventIds;
            for (const auto& notification : notifications.list)
            {
                if (notification.calendarEventId.empty())
                {
                    qWarning().noquote() << "CalendarEventNotification has no calendarEventId"
                                         << QString::fromStdString(notification.id);
                    continue;
                }
                eventIds.push_back(notification.calendarEventId);
                if (notification.type ==
                    javelin::jmap::calendar::CalendarEventNotificationType::Created)
                {
                    const auto key = invitationScopeKey(notification.calendarEventId,
                                                        notification.event.recurrenceId);
                    createdSourceByScope.insert_or_assign(key, notification.id);
                    createdSnapshotByScope.insert_or_assign(key, notification.event);
                    createdEventIds.insert(notification.calendarEventId);
                }
            }
            const auto anchored = m_repository.pendingEventIds(accountId);
            if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&anchored))
            {
                qWarning().noquote() << "Read anchored invitations:" << error->message;
                continue;
            }
            const auto& anchoredIds = std::get<std::vector<std::string>>(anchored);
            eventIds.insert(eventIds.end(), anchoredIds.begin(), anchoredIds.end());

            std::unordered_set<std::string> knownFutureIds;
            if (baseline)
            {
                auto futureIds = co_await queryIds<javelin::jmap::api::CalendarEventQueryResponse>(
                    m_protocolClient, settings, *session, accountId,
                    [accountId, nowLocal, zone](const std::uint64_t position,
                                                const std::uint64_t limit,
                                                const bool calculateTotal)
                    {
                        return javelin::jmap::api::calendarEventQuery(
                            {.accountId = accountId,
                             .filter = {.after = nowLocal},
                             .expandRecurrences = false,
                             .timeZone = zone,
                             .position = position,
                             .limit = limit,
                             .calculateTotal = calculateTotal});
                    });
                if (const auto* failure = std::get_if<CallFailure>(&futureIds))
                {
                    qWarning().noquote() << "Query pending invitation events:" << failure->message;
                    continue;
                }
                const auto baselineEventIds =
                    std::get<std::vector<std::string>>(std::move(futureIds));
                knownFutureIds.insert(baselineEventIds.begin(), baselineEventIds.end());
                eventIds.insert(eventIds.end(), baselineEventIds.begin(), baselineEventIds.end());
            }
            std::ranges::sort(eventIds);
            eventIds.erase(std::unique(eventIds.begin(), eventIds.end()), eventIds.end());

            auto eventsResponse =
                co_await getEvents(m_protocolClient, settings, *session, accountId, eventIds, zone);
            if (const auto* failure = std::get_if<CallFailure>(&eventsResponse))
            {
                qWarning().noquote() << "Fetch current invitation events:" << failure->message;
                continue;
            }
            auto events =
                std::get<javelin::jmap::api::CalendarEventGetResponse>(std::move(eventsResponse));
            std::vector<javelin::jmap::cache::CalendarInvitationProjection> pending;
            for (const auto& event : events.list)
            {
                const auto seriesKey = invitationScopeKey(event.id, std::nullopt);
                const auto seriesSource = createdSourceByScope.find(seriesKey);
                const auto seriesIsNew = seriesSource != createdSourceByScope.end() &&
                                         newlyCreatedNotificationIds.contains(seriesSource->second);
                auto seriesProjection =
                    pendingProjection(event, event, std::nullopt, identities, calendars,
                                      seriesSource == createdSourceByScope.end()
                                          ? std::nullopt
                                          : std::optional<std::string>{seriesSource->second},
                                      baseline || seriesIsNew, knownFutureIds.contains(event.id));
                if (seriesProjection)
                {
                    seriesProjection->displayStart = event.start;
                    seriesProjection->displayUtcStart = event.utcStart;
                    if (event.recurrenceRule)
                    {
                        seriesProjection->displayRecurrenceId = event.start;
                        const auto expanded = co_await nextExpandedOccurrence(
                            m_protocolClient, settings, *session, accountId, event, zone,
                            account.accountCapabilities.calendars->maxExpandedQueryDuration);
                        if (const auto* failure = std::get_if<CallFailure>(&expanded))
                        {
                            qWarning().noquote()
                                << "Resolve next invitation occurrence:" << failure->message;
                        }
                        else if (const auto& occurrence = std::get<
                                     std::optional<javelin::jmap::calendar::CalendarEvent>>(
                                     expanded))
                        {
                            seriesProjection->displayStart = occurrence->start;
                            seriesProjection->displayUtcStart = occurrence->utcStart;
                            seriesProjection->displayRecurrenceId =
                                occurrence->recurrenceId
                                    ? occurrence->recurrenceId
                                    : std::optional<javelin::jmap::calendar::LocalDateTime>{
                                          occurrence->start};
                        }
                    }
                    pending.push_back(std::move(*seriesProjection));
                    continue;
                }

                for (const auto& [recurrenceValue, occurrenceOverride] : event.recurrenceOverrides)
                {
                    Q_UNUSED(occurrenceOverride);
                    const javelin::jmap::calendar::LocalDateTime recurrenceId{.value =
                                                                                  recurrenceValue};
                    const auto effective =
                        javelin::jmap::calendar::effectiveOccurrenceEvent(event, recurrenceId);
                    if (!effective)
                        continue;
                    const auto* participant = selfParticipant(*effective, identities);
                    if (participant == nullptr ||
                        !occurrenceOverridesParticipant(event, recurrenceId, *participant))
                        continue;
                    const auto scopeKey = invitationScopeKey(event.id, recurrenceId);
                    const auto source = createdSourceByScope.find(scopeKey);
                    const auto isNew = source != createdSourceByScope.end() &&
                                       newlyCreatedNotificationIds.contains(source->second);
                    auto projection =
                        pendingProjection(event, *effective, recurrenceId, identities, calendars,
                                          source == createdSourceByScope.end()
                                              ? std::nullopt
                                              : std::optional<std::string>{source->second},
                                          baseline || isNew, false);
                    if (!projection)
                        continue;
                    if (const auto snapshot = createdSnapshotByScope.find(scopeKey);
                        snapshot != createdSnapshotByScope.end())
                    {
                        projection->displayStart = snapshot->second.start;
                        projection->displayUtcStart = snapshot->second.utcStart;
                    }
                    pending.push_back(std::move(*projection));
                }
            }
            std::vector<std::string> destroyedEventIds;
            for (const auto& eventId : events.notFound)
                destroyedEventIds.push_back(eventId);

            std::vector<std::string> consideredEventIds = eventIds;
            if (baseline)
            {
                for (const auto& event : events.list)
                {
                    if (!knownFutureIds.contains(event.id) && !createdEventIds.contains(event.id) &&
                        std::ranges::find(anchoredIds, event.id) == anchoredIds.end())
                    {
                        std::erase(consideredEventIds, event.id);
                    }
                }
            }
            if (const auto error =
                    m_repository.reconcile({.accountId = accountId,
                                            .notificationState = notificationState,
                                            .replaceNotifications = fullNotificationReconciliation,
                                            .notifications = notifications.list,
                                            .deletedNotificationIds = deletedNotificationIds,
                                            .destroyedEventIds = destroyedEventIds,
                                            .consideredEventIds = consideredEventIds,
                                            .pendingInvitations = pending}))
            {
                qWarning().noquote() << "Reconcile calendar invitations:" << error->message;
                continue;
            }
            Q_EMIT pendingInvitationCacheChanged();
            if (notificationStateMoved)
                scheduleOwner(ownerAccountId, false);
        }
        refreshPresentationState();
        dispatchPending();
    }

    void CalendarInvitationService::calendarCacheCommitted()
    {
        refreshPresentationState();
    }

    void CalendarInvitationService::accountChanged(const QString& ownerAccountId)
    {
        auto key = ownerAccountId.toStdString();
        bool refreshParticipantIdentities = false;
        if (const auto waiting = m_waitingForCalendarMetadata.find(key);
            waiting != m_waitingForCalendarMetadata.end())
        {
            refreshParticipantIdentities = waiting->second;
            m_waitingForCalendarMetadata.erase(waiting);
        }
        scheduleOwner(std::move(key), refreshParticipantIdentities);
    }

    void CalendarInvitationService::calendarStateChanged(
        const QString& ownerAccountId,
        const javelin::jmap::sync::AccountTypeStateMap& changedStates)
    {
        bool calendarMetadataChanged = false;
        bool relevant = false;
        bool refreshParticipantIdentities = false;
        for (const auto& [accountId, states] : changedStates)
        {
            static_cast<void>(accountId);
            calendarMetadataChanged = calendarMetadataChanged || states.contains("Calendar");
            relevant = relevant || states.contains("CalendarEvent") ||
                       states.contains("CalendarEventNotification") ||
                       states.contains("ParticipantIdentity");
            refreshParticipantIdentities =
                refreshParticipantIdentities || states.contains("ParticipantIdentity");
        }
        auto key = ownerAccountId.toStdString();
        if (calendarMetadataChanged)
        {
            auto [waiting, inserted] = m_waitingForCalendarMetadata.try_emplace(
                std::move(key), refreshParticipantIdentities);
            if (!inserted)
                waiting->second = waiting->second || refreshParticipantIdentities;
            return;
        }
        if (relevant)
            scheduleOwner(std::move(key), refreshParticipantIdentities);
    }

    void CalendarInvitationService::dispatchPending()
    {
        const auto claimed = m_repository.claimPendingDispatches();
        if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&claimed))
        {
            qWarning().noquote() << "Claim calendar invitation delivery:" << error->message;
            m_dispatchRetryTimer.start();
            return;
        }
        for (const auto& invitation :
             std::get<std::vector<javelin::jmap::cache::CalendarInvitationDispatchCandidate>>(
                 claimed))
        {
            const auto key = QString::fromStdString(invitation.invitationKey);
            m_liveInvitations.insert_or_assign(
                invitation.invitationKey, LiveInvitation{.accountId = invitation.accountId,
                                                         .eventId = invitation.eventId,
                                                         .recurrenceId = invitation.recurrenceId});
            const auto start = QString::fromStdString(invitation.start.value);
            auto navigationDate =
                start.size() >= 10 ? QDate::fromString(start.left(10), Qt::ISODate) : QDate{};
            if (!navigationDate.isValid() ||
                (invitation.recurring && navigationDate < QDate::currentDate()))
                navigationDate = QDate::currentDate();
            const auto navigationDateText = navigationDate.toString(Qt::ISODate);
            Q_EMIT invitationReady(
                key, QString::fromStdString(invitation.accountId),
                QString::fromStdString(invitation.eventId),
                invitation.displayRecurrenceId
                    ? QString::fromStdString(invitation.displayRecurrenceId->value)
                    : QString{},
                navigationDateText, QString::fromStdString(invitation.title),
                notificationBody(invitation));
        }
    }

    void CalendarInvitationService::deliveryAccepted(const QString& invitationKey)
    {
        if (const auto error = m_repository.markDelivered(invitationKey.toStdString(),
                                                          QDateTime::currentDateTimeUtc()))
            qWarning().noquote() << "Record calendar invitation delivery:" << error->message;
    }

    void CalendarInvitationService::deliveryFailed(const QString& invitationKey)
    {
        if (const auto error = m_repository.releaseDispatch(invitationKey.toStdString()))
            qWarning().noquote() << "Release calendar invitation delivery:" << error->message;
        m_liveInvitations.erase(invitationKey.toStdString());
        m_dispatchRetryTimer.start();
    }

    void CalendarInvitationService::refreshPresentationState()
    {
        const auto pending = m_reader.pendingInvitations();
        if (const auto* error = std::get_if<javelin::jmap::OperationError>(&pending))
        {
            qWarning().noquote() << "Refresh pending invitation presentation:" << error->message;
            return;
        }
        std::unordered_set<std::string> pendingScopes;
        for (const auto& invitation :
             std::get<std::vector<javelin::jmap::calendar::PendingCalendarInvitation>>(pending))
            pendingScopes.insert(invitationScopeKey(
                invitation.accountId + '\0' + invitation.eventId, invitation.recurrenceId));
        for (auto it = m_liveInvitations.begin(); it != m_liveInvitations.end();)
        {
            if (pendingScopes.contains(invitationScopeKey(
                    it->second.accountId + '\0' + it->second.eventId, it->second.recurrenceId)))
            {
                ++it;
                continue;
            }
            Q_EMIT invitationResolved(QString::fromStdString(it->first));
            it = m_liveInvitations.erase(it);
        }
        Q_EMIT pendingInvitationCacheChanged();
    }
} // namespace javelin::app
