#include "jmap/calendar/CalendarCacheReader.h"
#include "jmap/calendar/CalendarMutationEngine.h"
#include "jmap/calendar/CalendarProtocolClient.h"
#include "jmap/calendar/CalendarSyncEngine.h"

#include "jmap/api/JmapMethodTransport.h"
#include "jmap/cache/CalendarInvitationRepository.h"
#include "jmap/cache/SessionRepository.h"
#include "jmap/calendar/CalendarMutationJournal.h"
#include "jmap/sync/ConsistencyDomain.h"
#include "jmap/sync/MutationJournal.h"

#include "CalendarEventTimingFixture.h"
#include "CalendarWindowFixture.h"

#include <QCoroTask>

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSqlQuery>
#include <QTemporaryDir>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace
{
    class FakeMethodTransport final : public javelin::jmap::api::JmapMethodTransport
    {
      public:
        std::optional<javelin::jmap::api::JmapMethodRequest> request;
        std::vector<javelin::jmap::api::JmapMethodRequest> requests;
        std::vector<javelin::jmap::api::JmapMethodTransportResult> results;
        std::function<void()> beforeReturn;
        // Answers every request instead of the scripted results when set.
        std::function<javelin::jmap::api::JmapMethodTransportResult(
            const javelin::jmap::api::JmapMethodRequest&)>
            respond;

        QCoro::Task<javelin::jmap::api::JmapMethodTransportResult>
        call(javelin::jmap::api::JmapMethodRequest value) override
        {
            requests.push_back(value);
            request = std::move(value);
            if (respond)
                co_return respond(*request);
            REQUIRE_FALSE(results.empty());
            auto result = std::move(results.front());
            results.erase(results.begin());
            if (auto callback = std::exchange(beforeReturn, {}))
                callback();
            co_return result;
        }
    };

    void ensureApplication()
    {
        if (QCoreApplication::instance() != nullptr)
            return;
        static int argc = 1;
        static char name[] = "calendar-service-test";
        static char* argv[] = {name, nullptr};
        static QCoreApplication application(argc, argv);
        Q_UNUSED(application);
    }

    javelin::jmap::api::Session session()
    {
        javelin::jmap::api::Session value;
        value.username = "alice@example.test";
        value.apiUrl = "https://example.test/jmap";
        value.downloadUrl = "https://example.test/download/{accountId}/{blobId}/{name}";
        value.uploadUrl = "https://example.test/upload/{accountId}";
        value.state = "session-1";
        value.capabilities.core = true;
        value.capabilities.coreDetails = javelin::jmap::api::CoreCapability{};
        value.capabilities.coreDetails->maxObjectsInGet = 1;
        value.capabilities.calendars = true;
        value.primaryAccounts.calendarsAccountId = "a1";
        value.accounts.emplace(
            "a1", javelin::jmap::api::Account{
                      .id = "a1",
                      .name = "Calendar",
                      .isPersonal = true,
                      .isReadOnly = false,
                      .accountCapabilities = {.mail = false,
                                              .submission = std::nullopt,
                                              .contacts = std::nullopt,
                                              .calendars = javelin::jmap::api::CalendarsCapability{
                                                  .maxCalendarsPerEvent = 4,
                                                  .minDateTime = "1900-01-01T00:00:00Z",
                                                  .maxDateTime = "2100-01-01T00:00:00Z",
                                                  .maxExpandedQueryDuration = "P1Y",
                                                  .maxParticipantsPerEvent = 100,
                                                  .mayCreateCalendar = true}}});
        return value;
    }

    javelin::jmap::calendar::CalendarEvent event()
    {
        javelin::jmap::calendar::CalendarEvent value;
        value.accountId = "a1";
        value.id = "event-1";
        value.uid = "uid-1";
        value.calendarIds = {{"work", true}};
        value.title = "Updated";
        value.start = {.value = "2026-07-13T09:00:00"};
        value.duration = {.value = "PT1H"};
        value.timeZone = javelin::jmap::calendar::TimeZoneId{.value = "Pacific/Auckland"};
        value.isOrigin = true;
        return value;
    }

    void projectAuthoritativeEventsForTest(
        javelin::jmap::cache::CalendarRepository& repository,
        javelin::jmap::cache::DatabaseConnection& connection, const std::string_view eventState,
        const std::vector<javelin::jmap::calendar::CalendarEvent>& events,
        const std::vector<javelin::jmap::calendar::Occurrence>& occurrences)
    {
        auto transactionResult = javelin::jmap::cache::DatabaseTransaction::begin(
            connection, QStringLiteral("Project authoritative calendar test data"));
        REQUIRE(
            std::holds_alternative<javelin::jmap::cache::DatabaseTransaction>(transactionResult));
        auto transaction =
            std::get<javelin::jmap::cache::DatabaseTransaction>(std::move(transactionResult));
        REQUIRE_FALSE(
            repository.projectEvents(transaction, "a1", eventState, events, occurrences, {})
                .has_value());
        REQUIRE_FALSE(transaction.commit().has_value());
    }

    // The editor's base snapshot: the cached event the edit was derived from, or the edited event
    // itself when the cache no longer holds it.
    [[nodiscard]] javelin::jmap::calendar::CalendarEvent
    cachedBase(javelin::jmap::cache::DatabaseConnection& connection, const std::string& accountId,
               const javelin::jmap::calendar::CalendarEvent& edited)
    {
        javelin::jmap::cache::CalendarRepository repository{connection};
        auto cached = repository.findEvent(accountId, edited.id);
        REQUIRE(
            std::holds_alternative<std::optional<javelin::jmap::calendar::CalendarEvent>>(cached));
        auto& event = std::get<std::optional<javelin::jmap::calendar::CalendarEvent>>(cached);
        return event ? std::move(*event) : edited;
    }
} // namespace

TEST_CASE("calendar metadata mutations project and reconcile server outcomes",
          "[jmap][calendar][subscriptions][color][notifications]")
{
    ensureApplication();
    QTemporaryDir directory;
    REQUIRE(directory.isValid());
    auto opened = javelin::jmap::cache::DatabaseConnection::open(
        {.connectionName = QStringLiteral("calendar-subscription-mutation"),
         .databasePath = directory.filePath(QStringLiteral("cache.sqlite3"))});
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(opened));
    auto connection = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));
    javelin::jmap::cache::SessionRepository sessions{connection};
    REQUIRE_FALSE(sessions.replace("a1", session()).has_value());
    javelin::jmap::cache::CalendarRepository calendars{connection};
    const javelin::jmap::calendar::Calendar work{
        .accountId = "a1",
        .id = "work",
        .name = "Work",
        .description = std::nullopt,
        .color = "#2457a6",
        .sortOrder = 0,
        .isSubscribed = true,
        .isVisible = true,
        .isDefault = true,
        .timeZone = std::nullopt,
        .defaultAlertsWithTime = {},
        .defaultAlertsWithoutTime = {},
        .myRights = {.mayReadFreeBusy = true,
                     .mayReadItems = true,
                     .mayWriteAll = true,
                     .mayWriteOwn = true,
                     .mayUpdatePrivate = true,
                     .mayRSVP = true,
                     .mayShare = false,
                     .mayDelete = false},
    };
    REQUIRE_FALSE(calendars.replaceCalendars("a1", "c1", {work}).has_value());
    FakeMethodTransport transport;
    javelin::jmap::calendar::CalendarCacheReader reader{connection};
    javelin::jmap::calendar::CalendarProtocolClient protocol{connection, transport};
    javelin::jmap::calendar::CalendarSyncEngine sync{connection, protocol};
    javelin::jmap::calendar::CalendarMutationEngine mutation{connection, protocol, sync, reader};
    const javelin::jmap::LiveConnectionSettings settings{
        .sessionUrl = "https://example.test/.well-known/jmap",
        .loginEmail = "alice@example.test",
        .apiKey = "secret"};

    const auto subscribed = [&calendars]
    {
        const auto listed = calendars.listCalendars("a1");
        REQUIRE(std::holds_alternative<std::vector<javelin::jmap::calendar::Calendar>>(listed));
        const auto& values = std::get<std::vector<javelin::jmap::calendar::Calendar>>(listed);
        REQUIRE(values.size() == 1);
        return values.front().isSubscribed;
    };
    const auto calendarColor = [&calendars]
    {
        const auto listed = calendars.listCalendars("a1");
        REQUIRE(std::holds_alternative<std::vector<javelin::jmap::calendar::Calendar>>(listed));
        const auto& values = std::get<std::vector<javelin::jmap::calendar::Calendar>>(listed);
        REQUIRE(values.size() == 1);
        return values.front().color;
    };
    const auto calendarAlerts = [&calendars]
    {
        const auto listed = calendars.listCalendars("a1");
        REQUIRE(std::holds_alternative<std::vector<javelin::jmap::calendar::Calendar>>(listed));
        const auto& values = std::get<std::vector<javelin::jmap::calendar::Calendar>>(listed);
        REQUIRE(values.size() == 1);
        return std::pair{values.front().defaultAlertsWithTime,
                         values.front().defaultAlertsWithoutTime};
    };

    SECTION("accepted update commits the projected subscription")
    {
        transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
            .methodResponses =
                {{.name = "Calendar/set",
                  .arguments =
                      R"({"accountId":"a1","oldState":"c1","newState":"c2","created":{},"updated":{"work":{}},"destroyed":[],"notCreated":{},"notUpdated":{},"notDestroyed":{}})",
                  .callId = "calendar-set-subscription"}},
            .createdIds = std::nullopt,
            .sessionState = "s2"});
        transport.beforeReturn = [&subscribed] { CHECK_FALSE(subscribed()); };

        const auto result =
            QCoro::waitFor(mutation.setCalendarSubscribed(settings, "a1", "a1", "work", false));

        REQUIRE(std::holds_alternative<javelin::jmap::calendar::CommittedMutation>(result));
        CHECK_FALSE(subscribed());
        REQUIRE(transport.request.has_value());
        CHECK(transport.request->envelope.methodCalls.front().arguments.find(
                  R"("update":{"work":{"isSubscribed":false}})") != std::string::npos);
    }

    SECTION("accepted color update commits the projected server color")
    {
        transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
            .methodResponses =
                {{.name = "Calendar/set",
                  .arguments =
                      R"({"accountId":"a1","oldState":"c1","newState":"c2","created":{},"updated":{"work":{}},"destroyed":[],"notCreated":{},"notUpdated":{},"notDestroyed":{}})",
                  .callId = "calendar-set-color"}},
            .createdIds = std::nullopt,
            .sessionState = "s2"});
        transport.beforeReturn = [&calendarColor]
        { CHECK(calendarColor() == std::optional<std::string>{"#336699"}); };

        const auto result =
            QCoro::waitFor(mutation.setCalendarColor(settings, "a1", "a1", "work", "#336699"));

        REQUIRE(std::holds_alternative<javelin::jmap::calendar::CommittedMutation>(result));
        CHECK(calendarColor() == std::optional<std::string>{"#336699"});
        REQUIRE(transport.request.has_value());
        CHECK(transport.request->envelope.methodCalls.front().arguments.find(
                  R"("update":{"work":{"color":"#336699"}})") != std::string::npos);
    }

    SECTION("subscribed read-only calendar may update its per-user color")
    {
        auto shared = work;
        shared.myRights.mayWriteAll = false;
        shared.myRights.mayWriteOwn = false;
        REQUIRE_FALSE(calendars.replaceCalendars("a1", "c1", {shared}).has_value());
        transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
            .methodResponses =
                {{.name = "Calendar/set",
                  .arguments =
                      R"({"accountId":"a1","oldState":"c1","newState":"c2","created":{},"updated":{"work":{}},"destroyed":[],"notCreated":{},"notUpdated":{},"notDestroyed":{}})",
                  .callId = "calendar-set-color"}},
            .createdIds = std::nullopt,
            .sessionState = "s2"});

        const auto result =
            QCoro::waitFor(mutation.setCalendarColor(settings, "a1", "a1", "work", "#336699"));

        REQUIRE(std::holds_alternative<javelin::jmap::calendar::CommittedMutation>(result));
        CHECK(calendarColor() == std::optional<std::string>{"#336699"});
    }

    SECTION("clearing a color stores a server null rather than a local fallback")
    {
        transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
            .methodResponses =
                {{.name = "Calendar/set",
                  .arguments =
                      R"({"accountId":"a1","oldState":"c1","newState":"c2","created":{},"updated":{"work":{}},"destroyed":[],"notCreated":{},"notUpdated":{},"notDestroyed":{}})",
                  .callId = "calendar-set-color"}},
            .createdIds = std::nullopt,
            .sessionState = "s2"});
        transport.beforeReturn = [&calendarColor] { CHECK_FALSE(calendarColor().has_value()); };

        const auto result =
            QCoro::waitFor(mutation.setCalendarColor(settings, "a1", "a1", "work", std::nullopt));

        REQUIRE(std::holds_alternative<javelin::jmap::calendar::CommittedMutation>(result));
        CHECK_FALSE(calendarColor().has_value());
        REQUIRE(transport.request.has_value());
        CHECK(transport.request->envelope.methodCalls.front().arguments.find(
                  R"("update":{"work":{"color":null}})") != std::string::npos);
    }

    SECTION("definitive color rejection restores the confirmed server color")
    {
        transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
            .methodResponses =
                {{.name = "Calendar/set",
                  .arguments =
                      R"({"accountId":"a1","oldState":"c1","newState":"c1","created":{},"updated":{},"destroyed":[],"notCreated":{},"notUpdated":{"work":{"type":"forbidden","description":"protected"}},"notDestroyed":{}})",
                  .callId = "calendar-set-color"}},
            .createdIds = std::nullopt,
            .sessionState = "s2"});
        transport.beforeReturn = [&calendarColor]
        { CHECK(calendarColor() == std::optional<std::string>{"#336699"}); };

        const auto result =
            QCoro::waitFor(mutation.setCalendarColor(settings, "a1", "a1", "work", "#336699"));

        REQUIRE(std::holds_alternative<javelin::jmap::OperationError>(result));
        CHECK(calendarColor() == std::optional<std::string>{"#2457a6"});
    }

    SECTION("ambiguous color update reconciles against the server")
    {
        transport.results.push_back(javelin::jmap::api::TransportError{
            .code = javelin::jmap::api::TransportErrorCode::NetworkFailure,
            .message = "Connection closed after Calendar/set dispatch",
        });

        const auto result =
            QCoro::waitFor(mutation.setCalendarColor(settings, "a1", "a1", "work", "#336699"));

        REQUIRE(std::holds_alternative<javelin::jmap::OperationError>(result));
        CHECK(calendarColor() == std::optional<std::string>{"#336699"});
        javelin::jmap::sync::MutationJournalRepository journal{connection};
        const auto active = journal.listActive({.accountId = "a1", .dataType = "Calendar"});
        REQUIRE(std::holds_alternative<std::vector<javelin::jmap::sync::MutationRecord>>(active));
        REQUIRE(std::get<std::vector<javelin::jmap::sync::MutationRecord>>(active).size() == 1);
        CHECK(std::get<std::vector<javelin::jmap::sync::MutationRecord>>(active).front().status ==
              javelin::jmap::sync::MutationStatus::Unknown);

        transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
            .methodResponses =
                {{.name = "Calendar/get",
                  .arguments =
                      R"({"accountId":"a1","state":"c2","list":[{"id":"work","name":"Work","color":"#2457a6","sortOrder":0,"isSubscribed":true,"isVisible":true,"isDefault":true,"myRights":{"mayReadFreeBusy":true,"mayReadItems":true,"mayWriteAll":true,"mayWriteOwn":true,"mayUpdatePrivate":true,"mayRSVP":true,"mayShare":false,"mayDelete":false}}],"notFound":[]})",
                  .callId = "calendar-get"},
                 {.name = "CalendarEvent/query",
                  .arguments =
                      R"({"accountId":"a1","queryState":"q2","canCalculateChanges":false,"position":0,"ids":[],"total":0,"limit":100})",
                  .callId = "calendar-event-query"},
                 {.name = "CalendarEvent/query",
                  .arguments =
                      R"({"accountId":"a1","queryState":"qb2","canCalculateChanges":false,"position":0,"ids":[],"total":0,"limit":100})",
                  .callId = "calendar-base-event-query"}},
            .createdIds = std::nullopt,
            .sessionState = "s3"});
        const auto refreshed = QCoro::waitFor(sync.refresh(
            settings, "a1",
            {.start = {.value = "2026-08-01T00:00:00"}, .end = {.value = "2026-09-01T00:00:00"}},
            {.value = "Pacific/Auckland"}));
        REQUIRE(std::holds_alternative<javelin::jmap::calendar::RefreshedRange>(refreshed));
        const auto resolved = journal.listActive({.accountId = "a1", .dataType = "Calendar"});
        REQUIRE(std::holds_alternative<std::vector<javelin::jmap::sync::MutationRecord>>(resolved));
        CHECK(std::get<std::vector<javelin::jmap::sync::MutationRecord>>(resolved).empty());
        CHECK(calendarColor() == std::optional<std::string>{"#2457a6"});
    }

    SECTION("accepted default notification update commits the projected alerts")
    {
        const std::unordered_map<std::string, javelin::jmap::calendar::Alert> timed{
            {"reminder",
             {.id = "reminder",
              .action = "display",
              .triggerKind = javelin::jmap::calendar::AlertTriggerKind::Offset,
              .relativeTo = "start",
              .offset = javelin::jmap::calendar::Duration{.value = "-PT15M"},
              .when = std::nullopt,
              .acknowledged = std::nullopt}},
        };
        transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
            .methodResponses =
                {{.name = "Calendar/set",
                  .arguments =
                      R"({"accountId":"a1","oldState":"c1","newState":"c2","created":{},"updated":{"work":{}},"destroyed":[],"notCreated":{},"notUpdated":{},"notDestroyed":{}})",
                  .callId = "calendar-set-default-alerts"}},
            .createdIds = std::nullopt,
            .sessionState = "s2"});
        transport.beforeReturn = [&calendarAlerts]
        {
            const auto [withTime, withoutTime] = calendarAlerts();
            REQUIRE(withTime.contains("reminder"));
            CHECK(withTime.at("reminder").offset->value == "-PT15M");
            CHECK(withoutTime.empty());
        };

        const auto result = QCoro::waitFor(
            mutation.setCalendarDefaultAlerts(settings, "a1", "a1", "work", timed, {}));

        REQUIRE(std::holds_alternative<javelin::jmap::calendar::CommittedMutation>(result));
        const auto [withTime, withoutTime] = calendarAlerts();
        REQUIRE(withTime.contains("reminder"));
        CHECK(withTime.at("reminder").offset->value == "-PT15M");
        CHECK(withoutTime.empty());
        REQUIRE(transport.request.has_value());
        CHECK(transport.request->envelope.methodCalls.front().arguments.find(
                  R"("defaultAlertsWithTime":{"reminder")") != std::string::npos);
        // The unchanged all-day defaults are not part of the patch.
        CHECK(transport.request->envelope.methodCalls.front().arguments.find(
                  R"("defaultAlertsWithoutTime)") == std::string::npos);
    }

    SECTION("default notification edits leave unrepresentable defaults untouched")
    {
        javelin::jmap::calendar::Alert legacy{
            .id = "legacy",
            .action = "display",
            .triggerKind = javelin::jmap::calendar::AlertTriggerKind::Unknown,
            .relativeTo = "start",
            .offset = std::nullopt,
            .when = std::nullopt,
            .acknowledged = std::nullopt};
        auto withLegacy = work;
        withLegacy.defaultAlertsWithTime = {{"legacy", legacy}};
        REQUIRE_FALSE(calendars.replaceCalendars("a1", "c1", {withLegacy}).has_value());

        auto changedLegacy = legacy;
        changedLegacy.action = "email";
        const auto rejected = QCoro::waitFor(mutation.setCalendarDefaultAlerts(
            settings, "a1", "a1", "work", {{"legacy", changedLegacy}}, {}));
        REQUIRE(std::holds_alternative<javelin::jmap::OperationError>(rejected));
        CHECK(std::get<javelin::jmap::OperationError>(rejected).code ==
              javelin::jmap::OperationErrorCode::InvalidUserInput);
        CHECK_FALSE(transport.request.has_value());

        const std::unordered_map<std::string, javelin::jmap::calendar::Alert> desired{
            {"legacy", legacy},
            {"reminder",
             {.id = "reminder",
              .action = "display",
              .triggerKind = javelin::jmap::calendar::AlertTriggerKind::Offset,
              .relativeTo = "start",
              .offset = javelin::jmap::calendar::Duration{.value = "-PT15M"},
              .when = std::nullopt,
              .acknowledged = std::nullopt}},
        };
        transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
            .methodResponses =
                {{.name = "Calendar/set",
                  .arguments =
                      R"({"accountId":"a1","oldState":"c1","newState":"c2","created":{},"updated":{"work":{}},"destroyed":[],"notCreated":{},"notUpdated":{},"notDestroyed":{}})",
                  .callId = "calendar-set-default-alerts"}},
            .createdIds = std::nullopt,
            .sessionState = "s2"});
        const auto result = QCoro::waitFor(
            mutation.setCalendarDefaultAlerts(settings, "a1", "a1", "work", desired, {}));
        REQUIRE(std::holds_alternative<javelin::jmap::calendar::CommittedMutation>(result));
        REQUIRE(transport.request.has_value());
        const auto& arguments = transport.request->envelope.methodCalls.front().arguments;
        INFO(arguments);
        CHECK(arguments.find(R"("defaultAlertsWithTime/reminder":{)") != std::string::npos);
        CHECK(arguments.find("legacy") == std::string::npos);
        CHECK(calendarAlerts().first == desired);
    }

    SECTION("definitive default notification rejection restores confirmed alerts")
    {
        const std::unordered_map<std::string, javelin::jmap::calendar::Alert> timed{
            {"reminder",
             {.id = "reminder",
              .action = "display",
              .triggerKind = javelin::jmap::calendar::AlertTriggerKind::Offset,
              .relativeTo = "start",
              .offset = javelin::jmap::calendar::Duration{.value = "-PT15M"},
              .when = std::nullopt,
              .acknowledged = std::nullopt}},
        };
        transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
            .methodResponses =
                {{.name = "Calendar/set",
                  .arguments =
                      R"({"accountId":"a1","oldState":"c1","newState":"c1","created":{},"updated":{},"destroyed":[],"notCreated":{},"notUpdated":{"work":{"type":"forbidden","description":"protected"}},"notDestroyed":{}})",
                  .callId = "calendar-set-default-alerts"}},
            .createdIds = std::nullopt,
            .sessionState = "s2"});
        transport.beforeReturn = [&calendarAlerts]
        { CHECK(calendarAlerts().first.contains("reminder")); };

        const auto result = QCoro::waitFor(
            mutation.setCalendarDefaultAlerts(settings, "a1", "a1", "work", timed, {}));

        REQUIRE(std::holds_alternative<javelin::jmap::OperationError>(result));
        CHECK_FALSE(std::get<javelin::jmap::OperationError>(result).outcomeUnknown);
        const auto [withTime, withoutTime] = calendarAlerts();
        CHECK(withTime.empty());
        CHECK(withoutTime.empty());
    }

    SECTION("ambiguous default notification update reconciles from authoritative metadata")
    {
        const std::unordered_map<std::string, javelin::jmap::calendar::Alert> timed{
            {"reminder",
             {.id = "reminder",
              .action = "display",
              .triggerKind = javelin::jmap::calendar::AlertTriggerKind::Offset,
              .relativeTo = "start",
              .offset = javelin::jmap::calendar::Duration{.value = "-PT15M"},
              .when = std::nullopt,
              .acknowledged = std::nullopt}},
        };
        transport.results.push_back(javelin::jmap::api::TransportError{
            .code = javelin::jmap::api::TransportErrorCode::NetworkFailure,
            .message = "Connection closed after Calendar/set dispatch",
        });

        const auto result = QCoro::waitFor(
            mutation.setCalendarDefaultAlerts(settings, "a1", "a1", "work", timed, {}));

        REQUIRE(std::holds_alternative<javelin::jmap::OperationError>(result));
        CHECK(std::get<javelin::jmap::OperationError>(result).outcomeUnknown);
        CHECK(calendarAlerts().first.contains("reminder"));
        javelin::jmap::sync::MutationJournalRepository journal{connection};
        const auto active = journal.listActive({.accountId = "a1", .dataType = "Calendar"});
        REQUIRE(std::holds_alternative<std::vector<javelin::jmap::sync::MutationRecord>>(active));
        REQUIRE(std::get<std::vector<javelin::jmap::sync::MutationRecord>>(active).size() == 1);
        CHECK(std::get<std::vector<javelin::jmap::sync::MutationRecord>>(active).front().status ==
              javelin::jmap::sync::MutationStatus::Unknown);

        transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
            .methodResponses =
                {{.name = "Calendar/get",
                  .arguments =
                      R"({"accountId":"a1","state":"c2","list":[{"id":"work","name":"Work","color":"#2457a6","sortOrder":0,"isSubscribed":true,"isVisible":true,"isDefault":true,"defaultAlertsWithTime":{"reminder":{"@type":"Alert","action":"display","trigger":{"@type":"OffsetTrigger","relativeTo":"start","offset":"-PT15M"}}},"defaultAlertsWithoutTime":{},"myRights":{"mayReadFreeBusy":true,"mayReadItems":true,"mayWriteAll":true,"mayWriteOwn":true,"mayUpdatePrivate":true,"mayRSVP":true,"mayShare":false,"mayDelete":false}}],"notFound":[]})",
                  .callId = "calendar-get"},
                 {.name = "CalendarEvent/query",
                  .arguments =
                      R"({"accountId":"a1","queryState":"q2","canCalculateChanges":false,"position":0,"ids":[],"total":0,"limit":100})",
                  .callId = "calendar-event-query"},
                 {.name = "CalendarEvent/query",
                  .arguments =
                      R"({"accountId":"a1","queryState":"qb2","canCalculateChanges":false,"position":0,"ids":[],"total":0,"limit":100})",
                  .callId = "calendar-base-event-query"}},
            .createdIds = std::nullopt,
            .sessionState = "s3"});
        const auto refreshed = QCoro::waitFor(sync.refresh(
            settings, "a1",
            {.start = {.value = "2026-08-01T00:00:00"}, .end = {.value = "2026-09-01T00:00:00"}},
            {.value = "Pacific/Auckland"}));
        REQUIRE(std::holds_alternative<javelin::jmap::calendar::RefreshedRange>(refreshed));
        const auto resolved = journal.listActive({.accountId = "a1", .dataType = "Calendar"});
        REQUIRE(std::holds_alternative<std::vector<javelin::jmap::sync::MutationRecord>>(resolved));
        CHECK(std::get<std::vector<javelin::jmap::sync::MutationRecord>>(resolved).empty());
        const auto [withTime, withoutTime] = calendarAlerts();
        REQUIRE(withTime.contains("reminder"));
        CHECK(withTime.at("reminder").offset->value == "-PT15M");
        CHECK(withoutTime.empty());
    }

    SECTION("definitive rejection restores the confirmed subscription")
    {
        transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
            .methodResponses =
                {{.name = "Calendar/set",
                  .arguments =
                      R"({"accountId":"a1","oldState":"c1","newState":"c1","created":{},"updated":{},"destroyed":[],"notCreated":{},"notUpdated":{"work":{"type":"forbidden","description":"protected"}},"notDestroyed":{}})",
                  .callId = "calendar-set-subscription"}},
            .createdIds = std::nullopt,
            .sessionState = "s2"});
        transport.beforeReturn = [&subscribed] { CHECK_FALSE(subscribed()); };

        const auto result =
            QCoro::waitFor(mutation.setCalendarSubscribed(settings, "a1", "a1", "work", false));

        REQUIRE(std::holds_alternative<javelin::jmap::OperationError>(result));
        CHECK(subscribed());
    }

    SECTION("ambiguous transport preserves the projected subscription as unknown")
    {
        transport.results.push_back(javelin::jmap::api::TransportError{
            .code = javelin::jmap::api::TransportErrorCode::NetworkFailure,
            .message = "Connection closed after Calendar/set dispatch",
        });

        const auto result =
            QCoro::waitFor(mutation.setCalendarSubscribed(settings, "a1", "a1", "work", false));

        REQUIRE(std::holds_alternative<javelin::jmap::OperationError>(result));
        CHECK_FALSE(subscribed());
        javelin::jmap::sync::MutationJournalRepository journal{connection};
        const auto active = journal.listActive({.accountId = "a1", .dataType = "Calendar"});
        REQUIRE(std::holds_alternative<std::vector<javelin::jmap::sync::MutationRecord>>(active));
        REQUIRE(std::get<std::vector<javelin::jmap::sync::MutationRecord>>(active).size() == 1);
        CHECK(std::get<std::vector<javelin::jmap::sync::MutationRecord>>(active).front().status ==
              javelin::jmap::sync::MutationStatus::Unknown);

        transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
            .methodResponses =
                {{.name = "Calendar/get",
                  .arguments =
                      R"({"accountId":"a1","state":"c2","list":[{"id":"work","name":"Work","color":"#2457a6","sortOrder":0,"isSubscribed":false,"isVisible":true,"isDefault":true,"myRights":{"mayReadFreeBusy":true,"mayReadItems":true,"mayWriteAll":true,"mayWriteOwn":true,"mayUpdatePrivate":true,"mayRSVP":true,"mayShare":false,"mayDelete":false}}],"notFound":[]})",
                  .callId = "calendar-metadata-get"}},
            .createdIds = std::nullopt,
            .sessionState = "s3"});
        const auto metadata = QCoro::waitFor(sync.refreshMetadata(settings, "a1"));
        REQUIRE(std::holds_alternative<bool>(metadata));
        CHECK_FALSE(std::get<bool>(metadata));
        const auto stillActive = journal.listActive({.accountId = "a1", .dataType = "Calendar"});
        REQUIRE(
            std::holds_alternative<std::vector<javelin::jmap::sync::MutationRecord>>(stillActive));
        CHECK(std::get<std::vector<javelin::jmap::sync::MutationRecord>>(stillActive).size() == 1);
        CHECK_FALSE(subscribed());

        transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
            .methodResponses =
                {{.name = "Calendar/get",
                  .arguments =
                      R"({"accountId":"a1","state":"c2","list":[{"id":"work","name":"Work","color":"#2457a6","sortOrder":0,"isSubscribed":false,"isVisible":true,"isDefault":true,"myRights":{"mayReadFreeBusy":true,"mayReadItems":true,"mayWriteAll":true,"mayWriteOwn":true,"mayUpdatePrivate":true,"mayRSVP":true,"mayShare":false,"mayDelete":false}}],"notFound":[]})",
                  .callId = "calendar-get"},
                 {.name = "CalendarEvent/query",
                  .arguments =
                      R"({"accountId":"a1","queryState":"q2","canCalculateChanges":false,"position":0,"ids":[],"total":0,"limit":100})",
                  .callId = "calendar-event-query"},
                 {.name = "CalendarEvent/query",
                  .arguments =
                      R"({"accountId":"a1","queryState":"qb2","canCalculateChanges":false,"position":0,"ids":[],"total":0,"limit":100})",
                  .callId = "calendar-base-event-query"}},
            .createdIds = std::nullopt,
            .sessionState = "s3"});
        const auto refreshed = QCoro::waitFor(sync.refresh(
            settings, "a1",
            {.start = {.value = "2026-08-01T00:00:00"}, .end = {.value = "2026-09-01T00:00:00"}},
            {.value = "Pacific/Auckland"}));
        REQUIRE(std::holds_alternative<javelin::jmap::calendar::RefreshedRange>(refreshed));
        const auto resolved = journal.listActive({.accountId = "a1", .dataType = "Calendar"});
        REQUIRE(std::holds_alternative<std::vector<javelin::jmap::sync::MutationRecord>>(resolved));
        CHECK(std::get<std::vector<javelin::jmap::sync::MutationRecord>>(resolved).empty());
        CHECK_FALSE(subscribed());
    }
}

TEST_CASE("calendar metadata refresh is independent from visible range materialization",
          "[jmap][calendar][sync][metadata]")
{
    ensureApplication();
    QTemporaryDir directory;
    REQUIRE(directory.isValid());
    auto opened = javelin::jmap::cache::DatabaseConnection::open(
        {.connectionName = QStringLiteral("calendar-metadata-range-separation"),
         .databasePath = directory.filePath(QStringLiteral("cache.sqlite3"))});
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(opened));
    auto connection = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));
    javelin::jmap::cache::SessionRepository sessions{connection};
    REQUIRE_FALSE(sessions.replace("a1", session()).has_value());

    FakeMethodTransport transport;
    transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
        .methodResponses =
            {{.name = "Calendar/get",
              .arguments =
                  R"({"accountId":"a1","state":"c1","list":[{"id":"work","name":"Work","sortOrder":0,"isSubscribed":true,"isVisible":true,"isDefault":true,"myRights":{"mayReadItems":true}}],"notFound":[]})",
              .callId = "calendar-metadata-get"}},
        .createdIds = std::nullopt,
        .sessionState = "s2"});
    javelin::jmap::calendar::CalendarProtocolClient protocol{connection, transport};
    javelin::jmap::calendar::CalendarSyncEngine sync{connection, protocol};
    const javelin::jmap::LiveConnectionSettings settings{
        .sessionUrl = "https://example.test/.well-known/jmap",
        .loginEmail = "alice@example.test",
        .apiKey = "secret"};

    const auto metadata = QCoro::waitFor(sync.refreshMetadata(settings, "a1"));
    REQUIRE(std::holds_alternative<bool>(metadata));
    CHECK(std::get<bool>(metadata));
    REQUIRE(transport.requests.size() == 1);
    REQUIRE(transport.requests.front().envelope.methodCalls.size() == 1);
    CHECK(transport.requests.front().envelope.methodCalls.front().name == "Calendar/get");

    transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
        .methodResponses =
            {{.name = "CalendarEvent/query",
              .arguments =
                  R"({"accountId":"a1","queryState":"q1","canCalculateChanges":false,"position":0,"ids":[],"total":0,"limit":100})",
              .callId = "calendar-event-query"},
             {.name = "CalendarEvent/query",
              .arguments =
                  R"({"accountId":"a1","queryState":"qb1","canCalculateChanges":false,"position":0,"ids":[],"total":0,"limit":100})",
              .callId = "calendar-base-event-query"}},
        .createdIds = std::nullopt,
        .sessionState = "s3"});
    transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
        .methodResponses = {{.name = "CalendarEvent/get",
                             .arguments =
                                 R"({"accountId":"a1","state":"e1","list":[],"notFound":[]})",
                             .callId = "calendar-event-get"}},
        .createdIds = std::nullopt,
        .sessionState = "s3"});
    transport.results.push_back(
        javelin::test::withCalendarEventTimings(javelin::jmap::api::ResponseEnvelope{
            .methodResponses = {{.name = "CalendarEvent/get",
                                 .arguments =
                                     R"({"accountId":"a1","state":"e1","list":[],"notFound":[]})",
                                 .callId = "calendar-base-event-get"}},
            .createdIds = std::nullopt,
            .sessionState = "s3"}));

    const auto range = QCoro::waitFor(sync.refresh(
        settings, "a1",
        {.start = {.value = "2026-08-01T00:00:00"}, .end = {.value = "2026-09-01T00:00:00"}},
        {.value = "Pacific/Auckland"}, false));
    REQUIRE(std::holds_alternative<javelin::jmap::calendar::RefreshedRange>(range));
    REQUIRE(transport.requests.size() == 4);
    REQUIRE(transport.requests.at(1).envelope.methodCalls.size() == 2);
    CHECK(std::ranges::none_of(transport.requests.at(1).envelope.methodCalls,
                               [](const auto& call) { return call.name == "Calendar/get"; }));
}

TEST_CASE("authoritative calendar range refresh replaces stale metadata at the same state",
          "[jmap][calendar][sync][metadata]")
{
    ensureApplication();
    QTemporaryDir directory;
    REQUIRE(directory.isValid());
    auto opened = javelin::jmap::cache::DatabaseConnection::open(
        {.connectionName = QStringLiteral("calendar-forced-metadata-refresh"),
         .databasePath = directory.filePath(QStringLiteral("cache.sqlite3"))});
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(opened));
    auto connection = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));
    javelin::jmap::cache::SessionRepository sessions{connection};
    REQUIRE_FALSE(sessions.replace("a1", session()).has_value());

    javelin::jmap::cache::CalendarRepository calendars{connection};
    const javelin::jmap::calendar::Calendar stale{
        .accountId = "a1",
        .id = "work",
        .name = "Work",
        .description = std::nullopt,
        .color = std::nullopt,
        .sortOrder = 0,
        .isSubscribed = true,
        .isVisible = true,
        .isDefault = true,
        .timeZone = javelin::jmap::calendar::TimeZoneId{.value = "Pacific/Auckland"},
        .defaultAlertsWithTime = {},
        .defaultAlertsWithoutTime = {},
        .myRights = {.mayReadItems = true},
    };
    REQUIRE_FALSE(calendars.replaceCalendars("a1", "c1", {stale}).has_value());

    FakeMethodTransport transport;
    transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
        .methodResponses =
            {{.name = "Calendar/get",
              .arguments =
                  R"({"accountId":"a1","state":"c1","list":[{"id":"work","name":"Work","sortOrder":0,"isSubscribed":true,"isVisible":true,"isDefault":true,"timeZone":"Pacific/Auckland","defaultAlertsWithTime":{"default-10m":{"@type":"Alert","action":"display","trigger":{"@type":"OffsetTrigger","relativeTo":"start","offset":"-PT10M"}}},"defaultAlertsWithoutTime":{},"myRights":{"mayReadItems":true}}],"notFound":[]})",
              .callId = "calendar-get"},
             {.name = "CalendarEvent/query",
              .arguments =
                  R"({"accountId":"a1","queryState":"q1","canCalculateChanges":false,"position":0,"ids":[],"total":0,"limit":100})",
              .callId = "calendar-event-query"},
             {.name = "CalendarEvent/query",
              .arguments =
                  R"({"accountId":"a1","queryState":"qb1","canCalculateChanges":false,"position":0,"ids":[],"total":0,"limit":100})",
              .callId = "calendar-base-event-query"}},
        .createdIds = std::nullopt,
        .sessionState = "s2"});
    transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
        .methodResponses = {{.name = "CalendarEvent/get",
                             .arguments =
                                 R"({"accountId":"a1","state":"e1","list":[],"notFound":[]})",
                             .callId = "calendar-event-get"}},
        .createdIds = std::nullopt,
        .sessionState = "s2"});
    transport.results.push_back(
        javelin::test::withCalendarEventTimings(javelin::jmap::api::ResponseEnvelope{
            .methodResponses = {{.name = "CalendarEvent/get",
                                 .arguments =
                                     R"({"accountId":"a1","state":"e1","list":[],"notFound":[]})",
                                 .callId = "calendar-base-event-get"}},
            .createdIds = std::nullopt,
            .sessionState = "s2"}));

    javelin::jmap::calendar::CalendarProtocolClient protocol{connection, transport};
    javelin::jmap::calendar::CalendarSyncEngine sync{connection, protocol};
    const javelin::jmap::LiveConnectionSettings settings{
        .sessionUrl = "https://example.test/.well-known/jmap",
        .loginEmail = "alice@example.test",
        .apiKey = "secret"};

    const auto refreshed = QCoro::waitFor(sync.refresh(
        settings, "a1",
        {.start = {.value = "2026-09-01T00:00:00"}, .end = {.value = "2026-10-01T00:00:00"}},
        {.value = "Pacific/Auckland"}, true));
    REQUIRE(std::holds_alternative<javelin::jmap::calendar::RefreshedRange>(refreshed));
    CHECK(
        std::get<javelin::jmap::calendar::RefreshedRange>(refreshed).calendarMetadataAuthoritative);
    REQUIRE_FALSE(transport.requests.empty());
    CHECK(std::ranges::any_of(transport.requests.front().envelope.methodCalls,
                              [](const auto& call) { return call.name == "Calendar/get"; }));

    const auto listed = calendars.listCalendars("a1");
    REQUIRE(std::holds_alternative<std::vector<javelin::jmap::calendar::Calendar>>(listed));
    const auto& values = std::get<std::vector<javelin::jmap::calendar::Calendar>>(listed);
    REQUIRE(values.size() == 1);
    REQUIRE(values.front().defaultAlertsWithTime.contains("default-10m"));
    REQUIRE(values.front().defaultAlertsWithTime.at("default-10m").offset.has_value());
    CHECK(values.front().defaultAlertsWithTime.at("default-10m").offset->value == "-PT10M");
}

TEST_CASE("calendar reminder horizon respects the server expansion duration limit",
          "[jmap][calendar][service][notification]")
{
    ensureApplication();
    QTemporaryDir directory;
    REQUIRE(directory.isValid());
    auto opened = javelin::jmap::cache::DatabaseConnection::open(
        {.connectionName = QStringLiteral("calendar-reminder-expansion-limit"),
         .databasePath = directory.filePath(QStringLiteral("cache.sqlite3"))});
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(opened));
    auto connection = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));
    auto limitedSession = session();
    limitedSession.accounts.at("a1").accountCapabilities.calendars->maxExpandedQueryDuration =
        "P1D";
    javelin::jmap::cache::SessionRepository sessions{connection};
    REQUIRE_FALSE(sessions.replace("a1", limitedSession).has_value());

    FakeMethodTransport transport;
    transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
        .methodResponses =
            {{.name = "CalendarEvent/query",
              .arguments =
                  R"({"accountId":"a1","queryState":"q1","canCalculateChanges":false,"position":0,"ids":[],"total":0,"limit":100})",
              .callId = "calendar-event-query"},
             {.name = "CalendarEvent/query",
              .arguments =
                  R"({"accountId":"a1","queryState":"qb1","canCalculateChanges":false,"position":0,"ids":[],"total":0,"limit":100})",
              .callId = "calendar-base-event-query"}},
        .createdIds = std::nullopt,
        .sessionState = "s2"});
    transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
        .methodResponses = {{.name = "CalendarEvent/get",
                             .arguments =
                                 R"({"accountId":"a1","state":"e1","list":[],"notFound":[]})",
                             .callId = "calendar-event-get"}},
        .createdIds = std::nullopt,
        .sessionState = "s2"});
    transport.results.push_back(
        javelin::test::withCalendarEventTimings(javelin::jmap::api::ResponseEnvelope{
            .methodResponses = {{.name = "CalendarEvent/get",
                                 .arguments =
                                     R"({"accountId":"a1","state":"e1","list":[],"notFound":[]})",
                                 .callId = "calendar-base-event-get"}},
            .createdIds = std::nullopt,
            .sessionState = "s2"}));

    javelin::jmap::calendar::CalendarProtocolClient protocol{connection, transport};
    javelin::jmap::calendar::CalendarSyncEngine sync{connection, protocol};
    const auto result = QCoro::waitFor(sync.refreshReminderHorizon(
        {.sessionUrl = "https://example.test/.well-known/jmap",
         .loginEmail = "alice@example.test",
         .apiKey = "secret"},
        "a1", {.start = {.value = "2026-09-01T00:00:00"}, .end = {.value = "2026-12-01T00:00:00"}},
        {.value = "Pacific/Auckland"}));

    REQUIRE(std::holds_alternative<javelin::jmap::calendar::RefreshedRange>(result));
    REQUIRE(transport.requests.size() == 3);
    REQUIRE(transport.requests.front().envelope.methodCalls.size() == 2);
    for (const auto& call : transport.requests.front().envelope.methodCalls)
    {
        CHECK(call.arguments.find(R"("after":"2026-09-01T00:00:00")") != std::string::npos);
        CHECK(call.arguments.find(R"("before":"2026-09-02T00:00:00")") != std::string::npos);
    }
    QSqlQuery horizon{connection.database()};
    REQUIRE(horizon.exec(QStringLiteral(
        "SELECT range_start,range_end FROM calendar_reminder_horizons WHERE account_id='a1'")));
    REQUIRE(horizon.next());
    CHECK(horizon.value(0).toString() == QStringLiteral("2026-09-01T00:00:00"));
    CHECK(horizon.value(1).toString() == QStringLiteral("2026-09-02T00:00:00"));
}

TEST_CASE("calendar manager mutations project, reconcile, and preserve uncertainty",
          "[jmap][calendar][service]")
{
    ensureApplication();
    QTemporaryDir directory;
    REQUIRE(directory.isValid());
    auto opened = javelin::jmap::cache::DatabaseConnection::open(
        {.connectionName = QStringLiteral("calendar-manager-mutations"),
         .databasePath = directory.filePath(QStringLiteral("cache.sqlite3"))});
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(opened));
    auto connection = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));
    javelin::jmap::cache::SessionRepository sessions{connection};
    REQUIRE_FALSE(sessions.replace("a1", session()).has_value());
    javelin::jmap::cache::CalendarRepository calendars{connection};
    const javelin::jmap::calendar::Calendar work{
        .accountId = "a1",
        .id = "work",
        .name = "Work",
        .description = std::nullopt,
        .color = "#2457a6",
        .sortOrder = 0,
        .isSubscribed = true,
        .isVisible = true,
        .isDefault = true,
        .timeZone = std::nullopt,
        .defaultAlertsWithTime = {},
        .defaultAlertsWithoutTime = {},
        .myRights = {.mayReadFreeBusy = true,
                     .mayReadItems = true,
                     .mayWriteAll = true,
                     .mayWriteOwn = true,
                     .mayUpdatePrivate = true,
                     .mayRSVP = true,
                     .mayShare = true,
                     .mayDelete = true},
    };
    REQUIRE_FALSE(calendars.replaceCalendars("a1", "c1", {work}).has_value());
    FakeMethodTransport transport;
    javelin::jmap::calendar::CalendarCacheReader reader{connection};
    javelin::jmap::calendar::CalendarProtocolClient protocol{connection, transport};
    javelin::jmap::calendar::CalendarSyncEngine sync{connection, protocol};
    javelin::jmap::calendar::CalendarMutationEngine mutation{connection, protocol, sync, reader};
    const javelin::jmap::LiveConnectionSettings settings{
        .sessionUrl = "https://example.test/.well-known/jmap",
        .loginEmail = "alice@example.test",
        .apiKey = "secret"};

    transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
        .methodResponses =
            {{.name = "Calendar/set",
              .arguments =
                  R"({"accountId":"a1","oldState":"c1","newState":"c2","created":{"new-calendar":{"id":"projects","isDefault":false}},"updated":{},"destroyed":[],"notCreated":{},"notUpdated":{},"notDestroyed":{}})",
              .callId = "calendar-set-manager"}},
        .createdIds = std::nullopt,
        .sessionState = "s2"});
    transport.beforeReturn = [&calendars]
    {
        const auto listed = calendars.listCalendars("a1");
        const auto& projected = std::get<std::vector<javelin::jmap::calendar::Calendar>>(listed);
        CHECK(std::ranges::find(projected, "Projects", &javelin::jmap::calendar::Calendar::name) !=
              projected.end());
    };
    auto created = QCoro::waitFor(mutation.createCalendar(
        settings, "a1", {.accountId = "a1", .name = "Projects", .color = "#336699"}));
    REQUIRE(std::holds_alternative<javelin::jmap::calendar::CommittedMutation>(created));
    CHECK(std::get<javelin::jmap::calendar::CommittedMutation>(created).createdId ==
          std::optional<std::string>{"projects"});

    transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
        .methodResponses =
            {{.name = "Calendar/set",
              .arguments =
                  R"({"accountId":"a1","oldState":"c2","newState":"c2","created":{},"updated":{},"destroyed":[],"notCreated":{"new-calendar":{"type":"invalidProperties","description":"bad name","properties":["name"]}},"notUpdated":{},"notDestroyed":{}})",
              .callId = "calendar-set-manager"}},
        .createdIds = std::nullopt,
        .sessionState = "s3"});
    const auto rejectedCreate = QCoro::waitFor(mutation.createCalendar(
        settings, "a1", {.accountId = "a1", .name = "Rejected", .color = std::nullopt}));
    REQUIRE(std::holds_alternative<javelin::jmap::OperationError>(rejectedCreate));
    auto listed = calendars.listCalendars("a1");
    CHECK(std::ranges::find(std::get<std::vector<javelin::jmap::calendar::Calendar>>(listed),
                            "Rejected", &javelin::jmap::calendar::Calendar::name) ==
          std::get<std::vector<javelin::jmap::calendar::Calendar>>(listed).end());

    transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
        .methodResponses =
            {{.name = "Calendar/set",
              .arguments =
                  R"({"accountId":"a1","oldState":"c2","newState":"c2","created":{},"updated":{},"destroyed":[],"notCreated":{},"notUpdated":{},"notDestroyed":{"work":{"type":"forbidden","description":"protected"}}})",
              .callId = "calendar-set-manager"}},
        .createdIds = std::nullopt,
        .sessionState = "s4"});
    transport.beforeReturn = [&calendars]
    {
        const auto projected = calendars.listCalendars("a1");
        CHECK(std::ranges::find(std::get<std::vector<javelin::jmap::calendar::Calendar>>(projected),
                                "work", &javelin::jmap::calendar::Calendar::id) ==
              std::get<std::vector<javelin::jmap::calendar::Calendar>>(projected).end());
    };
    const auto rejectedDelete = QCoro::waitFor(mutation.deleteCalendar(
        settings, "a1", {.accountId = "a1", .calendarId = "work", .removeEvents = true}));
    REQUIRE(std::holds_alternative<javelin::jmap::OperationError>(rejectedDelete));
    listed = calendars.listCalendars("a1");
    CHECK(std::ranges::find(std::get<std::vector<javelin::jmap::calendar::Calendar>>(listed),
                            "work", &javelin::jmap::calendar::Calendar::id) !=
          std::get<std::vector<javelin::jmap::calendar::Calendar>>(listed).end());

    transport.results.push_back(javelin::jmap::api::TransportError{
        .code = javelin::jmap::api::TransportErrorCode::NetworkFailure,
        .message = "Connection closed after Calendar/set dispatch",
    });
    const auto uncertainDelete = QCoro::waitFor(mutation.deleteCalendar(
        settings, "a1", {.accountId = "a1", .calendarId = "work", .removeEvents = true}));
    REQUIRE(std::holds_alternative<javelin::jmap::OperationError>(uncertainDelete));
    listed = calendars.listCalendars("a1");
    CHECK(std::ranges::find(std::get<std::vector<javelin::jmap::calendar::Calendar>>(listed),
                            "work", &javelin::jmap::calendar::Calendar::id) ==
          std::get<std::vector<javelin::jmap::calendar::Calendar>>(listed).end());
    javelin::jmap::sync::MutationJournalRepository journal{connection};
    const auto active = journal.listActive({.accountId = "a1", .dataType = "Calendar"});
    REQUIRE(std::holds_alternative<std::vector<javelin::jmap::sync::MutationRecord>>(active));
    REQUIRE(std::get<std::vector<javelin::jmap::sync::MutationRecord>>(active).size() == 1);
    CHECK(std::get<std::vector<javelin::jmap::sync::MutationRecord>>(active).front().status ==
          javelin::jmap::sync::MutationStatus::Unknown);
    const auto duplicate = QCoro::waitFor(mutation.createCalendar(
        settings, "a1", {.accountId = "a1", .name = "Duplicate", .color = std::nullopt}));
    REQUIRE(std::holds_alternative<javelin::jmap::OperationError>(duplicate));
    CHECK(std::get<javelin::jmap::OperationError>(duplicate).code ==
          javelin::jmap::OperationErrorCode::Conflict);
}

TEST_CASE("recurring calendar creates require authoritative range materialization",
          "[jmap][calendar][service][recurrence][materialization]")
{
    ensureApplication();
    QTemporaryDir directory;
    REQUIRE(directory.isValid());
    auto opened = javelin::jmap::cache::DatabaseConnection::open(
        {.connectionName = QStringLiteral("calendar-recurring-create-materialization"),
         .databasePath = directory.filePath(QStringLiteral("cache.sqlite3"))});
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(opened));
    auto connection = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));
    javelin::jmap::cache::SessionRepository sessions{connection};
    REQUIRE_FALSE(sessions.replace("a1", session()).has_value());

    javelin::jmap::cache::CalendarRepository calendars{connection};
    REQUIRE_FALSE(calendars
                      .replaceCalendars(
                          "a1", "calendar-state-1",
                          {javelin::jmap::calendar::Calendar{.accountId = "a1",
                                                             .id = "work",
                                                             .name = "Work",
                                                             .description = std::nullopt,
                                                             .color = std::nullopt,
                                                             .sortOrder = 0,
                                                             .isSubscribed = true,
                                                             .isVisible = true,
                                                             .isDefault = true,
                                                             .timeZone = std::nullopt,
                                                             .defaultAlertsWithTime = {},
                                                             .defaultAlertsWithoutTime = {},
                                                             .myRights = {.mayReadFreeBusy = true,
                                                                          .mayReadItems = true,
                                                                          .mayWriteAll = true,
                                                                          .mayWriteOwn = true,
                                                                          .mayUpdatePrivate = true,
                                                                          .mayRSVP = true,
                                                                          .mayShare = false,
                                                                          .mayDelete = false}}})
                      .has_value());
    const javelin::jmap::calendar::VisibleInterval interval{
        .start = {.value = "2026-07-01T00:00:00"},
        .end = {.value = "2026-08-01T00:00:00"},
    };
    const javelin::jmap::calendar::TimeZoneId zone{.value = "Pacific/Auckland"};
    REQUIRE_FALSE(calendars
                      .reconcileWindow({.accountId = "a1",
                                        .start = interval.start,
                                        .end = interval.end,
                                        .displayTimeZone = zone,
                                        .queryState = "query-state-1",
                                        .eventState = "event-state-1",
                                        .events = {},
                                        .occurrences = {}})
                      .has_value());

    FakeMethodTransport transport;
    transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
        .methodResponses =
            {{.name = "CalendarEvent/set",
              .arguments =
                  R"({"accountId":"a1","oldState":"event-state-1","newState":"event-state-2","created":{"event":{"id":"event-2"}},"updated":{},"destroyed":[],"notCreated":{},"notUpdated":{},"notDestroyed":{}})",
              .callId = "calendar-event-set"}},
        .createdIds = std::nullopt,
        .sessionState = "session-recurring-create"});
    javelin::jmap::calendar::CalendarCacheReader reader{connection};
    javelin::jmap::calendar::CalendarProtocolClient protocol{connection, transport};
    javelin::jmap::calendar::CalendarSyncEngine sync{connection, protocol};
    javelin::jmap::calendar::CalendarMutationEngine mutation{connection, protocol, sync, reader};

    auto recurring = event();
    recurring.id.clear();
    recurring.uid = "uid-recurring-create";
    recurring.recurrenceRule = javelin::jmap::calendar::RecurrenceRule{};
    recurring.recurrenceRule->frequency = javelin::jmap::calendar::RecurrenceFrequency::Daily;
    recurring.recurrenceRule->count = 5;
    const auto created =
        QCoro::waitFor(mutation.create({.sessionUrl = "https://example.test/.well-known/jmap",
                                        .loginEmail = "alice@example.test",
                                        .apiKey = "secret"},
                                       "a1",
                                       {.accountId = "a1",
                                        .event = std::move(recurring),
                                        .operationGroupId = std::nullopt,
                                        .ifInState = std::nullopt,
                                        .materialization = std::nullopt}));

    REQUIRE(std::holds_alternative<javelin::jmap::calendar::CommittedMutation>(created));
    const auto& committed = std::get<javelin::jmap::calendar::CommittedMutation>(created);
    CHECK(committed.createdId == std::optional<std::string>{"event-2"});
    CHECK(committed.receipt.incompleteMaterialization);
    REQUIRE(transport.requests.size() == 1);
    REQUIRE(transport.requests.front().envelope.methodCalls.size() == 1);
    CHECK(transport.requests.front().envelope.methodCalls.front().name == "CalendarEvent/set");

    const auto cached = calendars.findEvent("a1", "event-2");
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::calendar::CalendarEvent>>(cached));
    REQUIRE(std::get<std::optional<javelin::jmap::calendar::CalendarEvent>>(cached).has_value());
    const auto window =
        javelin::test::loadCurrentWindow(calendars, "a1", interval.start, interval.end, zone);
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::cache::CalendarWindow>>(window));
    CHECK_FALSE(std::get<std::optional<javelin::jmap::cache::CalendarWindow>>(window).has_value());
}

TEST_CASE("calendar mutations use the cached event state", "[jmap][calendar][service]")
{
    ensureApplication();
    QTemporaryDir directory;
    REQUIRE(directory.isValid());
    auto opened = javelin::jmap::cache::DatabaseConnection::open(
        {.connectionName = QStringLiteral("calendar-service-state"),
         .databasePath = directory.filePath(QStringLiteral("cache.sqlite3"))});
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(opened));
    auto connection = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));
    javelin::jmap::cache::SessionRepository sessions{connection};
    if (const auto error = sessions.replace("a1", session()))
        FAIL(error->message.toStdString());

    javelin::jmap::cache::CalendarRepository calendars{connection};
    REQUIRE_FALSE(calendars
                      .replaceCalendars(
                          "a1", "calendar-state-1",
                          {javelin::jmap::calendar::Calendar{.accountId = "a1",
                                                             .id = "work",
                                                             .name = "Work",
                                                             .description = std::nullopt,
                                                             .color = std::nullopt,
                                                             .sortOrder = 0,
                                                             .isSubscribed = true,
                                                             .isVisible = true,
                                                             .isDefault = true,
                                                             .timeZone = std::nullopt,
                                                             .defaultAlertsWithTime = {},
                                                             .defaultAlertsWithoutTime = {},
                                                             .myRights = {.mayReadFreeBusy = true,
                                                                          .mayReadItems = true,
                                                                          .mayWriteAll = true,
                                                                          .mayWriteOwn = true,
                                                                          .mayUpdatePrivate = true,
                                                                          .mayRSVP = true,
                                                                          .mayShare = false,
                                                                          .mayDelete = false}}})
                      .has_value());
    auto cachedEvent = event();
    cachedEvent.title = "Original";
    REQUIRE_FALSE(
        calendars
            .reconcileWindow({.accountId = "a1",
                              .start = {.value = "2026-06-29T00:00:00"},
                              .end = {.value = "2026-08-10T00:00:00"},
                              .displayTimeZone = {.value = "Pacific/Auckland"},
                              .queryState = "query-state-1",
                              .eventState = "event-state-7",
                              .events = {cachedEvent},
                              .occurrences = {{.accountId = "a1",
                                               .id = "event-1",
                                               .eventId = "event-1",
                                               .recurrenceId = std::nullopt,
                                               .localStart = {.value = "2026-07-13T09:00:00"},
                                               .localEnd = {.value = "2026-07-13T10:00:00"},
                                               .utcStart = std::nullopt,
                                               .utcEnd = std::nullopt,
                                               .allDay = false}}})
            .has_value());

    FakeMethodTransport transport;
    transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
        .methodResponses =
            {{.name = "CalendarEvent/set",
              .arguments =
                  R"({"accountId":"a1","oldState":"event-state-7","newState":"event-state-8","created":{},"updated":{"event-1":null},"destroyed":[],"notCreated":{},"notUpdated":{},"notDestroyed":{}})",
              .callId = "calendar-event-set"}},
        .createdIds = std::nullopt,
        .sessionState = "session-2"});
    transport.beforeReturn = [&connection, &calendars]
    {
        const auto projected = calendars.findEvent("a1", "event-1");
        REQUIRE(std::holds_alternative<std::optional<javelin::jmap::calendar::CalendarEvent>>(
            projected));
        REQUIRE(
            std::get<std::optional<javelin::jmap::calendar::CalendarEvent>>(projected).has_value());
        CHECK(std::get<std::optional<javelin::jmap::calendar::CalendarEvent>>(projected)->title ==
              "Updated");
        javelin::jmap::calendar::CalendarMutationJournal journal{connection, calendars};
        const auto records = journal.listForEvent("a1", "event-1");
        REQUIRE(
            std::holds_alternative<std::vector<javelin::jmap::calendar::CalendarMutationRecord>>(
                records));
        REQUIRE(std::get<std::vector<javelin::jmap::calendar::CalendarMutationRecord>>(records)
                    .size() == 1);
        CHECK(std::get<std::vector<javelin::jmap::calendar::CalendarMutationRecord>>(records)
                  .front()
                  .status == javelin::jmap::sync::MutationStatus::InFlight);
    };
    javelin::jmap::calendar::CalendarCacheReader reader{connection};
    javelin::jmap::calendar::CalendarProtocolClient protocol{connection, transport};
    javelin::jmap::calendar::CalendarSyncEngine sync{connection, protocol};
    javelin::jmap::calendar::CalendarMutationEngine mutation{connection, protocol, sync, reader};
    std::size_t projectionNotifications = 0;
    const auto result =
        QCoro::waitFor(mutation.update({.sessionUrl = "https://example.test/.well-known/jmap",
                                        .loginEmail = "alice@example.test",
                                        .apiKey = "secret"},
                                       "a1",
                                       {.accountId = "a1",
                                        .event = event(),
                                        .base = cachedBase(connection, "a1", event()),
                                        .operationGroupId = std::nullopt,
                                        .ifInState = std::nullopt,
                                        .materialization = std::nullopt},
                                       [&projectionNotifications] { ++projectionNotifications; }));

    REQUIRE(std::holds_alternative<javelin::jmap::calendar::CommittedMutation>(result));
    CHECK(projectionNotifications == 2);
    REQUIRE(transport.request.has_value());
    REQUIRE(transport.request->envelope.methodCalls.size() == 1);
    CHECK(transport.request->envelope.methodCalls.front().arguments.find(
              R"("ifInState":"event-state-7")") != std::string::npos);
    javelin::jmap::sync::ConsistencyDomainRepository consistency{connection};
    const auto mutationGeneration =
        consistency.mutationGeneration({.accountId = "a1", .dataType = "CalendarEvent"});
    REQUIRE(std::holds_alternative<std::uint64_t>(mutationGeneration));
    CHECK(std::get<std::uint64_t>(mutationGeneration) == 1);
    const auto acceptedEventState = calendars.stateToken("a1", "CalendarEvent");
    REQUIRE(std::holds_alternative<std::optional<std::string>>(acceptedEventState));
    CHECK(std::get<std::optional<std::string>>(acceptedEventState) ==
          std::optional<std::string>{"event-state-8"});
    javelin::jmap::calendar::CalendarMutationJournal journal{connection, calendars};
    const auto records = journal.listForEvent("a1", "event-1");
    REQUIRE(std::holds_alternative<std::vector<javelin::jmap::calendar::CalendarMutationRecord>>(
        records));
    CHECK(std::get<std::vector<javelin::jmap::calendar::CalendarMutationRecord>>(records).empty());

    transport.request.reset();
    const auto noOpUpdate =
        QCoro::waitFor(mutation.update({.sessionUrl = "https://example.test/.well-known/jmap",
                                        .loginEmail = "alice@example.test",
                                        .apiKey = "secret"},
                                       "a1",
                                       {.accountId = "a1",
                                        .event = event(),
                                        .base = cachedBase(connection, "a1", event()),
                                        .operationGroupId = std::nullopt,
                                        .ifInState = std::nullopt,
                                        .materialization = std::nullopt},
                                       [&projectionNotifications] { ++projectionNotifications; }));
    REQUIRE(std::holds_alternative<javelin::jmap::calendar::CommittedMutation>(noOpUpdate));
    CHECK_FALSE(transport.request.has_value());
    CHECK(projectionNotifications == 2);

    transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
        .methodResponses =
            {{.name = "Calendar/changes",
              .arguments =
                  R"({"accountId":"a1","oldState":"calendar-state-1","newState":"calendar-state-2","hasMoreChanges":false,"created":[],"updated":[],"destroyed":[]})",
              .callId = "calendar-changes"},
             {.name = "CalendarEvent/changes",
              .arguments =
                  R"({"accountId":"a1","oldState":"event-state-8","newState":"event-state-8","hasMoreChanges":false,"created":[],"updated":[],"destroyed":[]})",
              .callId = "calendar-event-changes"}},
        .createdIds = std::nullopt,
        .sessionState = "session-3"});
    const auto unchanged = QCoro::waitFor(sync.refreshChanged(
        {.sessionUrl = "https://example.test/.well-known/jmap",
         .loginEmail = "alice@example.test",
         .apiKey = "secret"},
        "a1", {.start = {.value = "2026-06-29T00:00:00"}, .end = {.value = "2026-08-10T00:00:00"}},
        {.value = "Pacific/Auckland"}));

    REQUIRE(std::holds_alternative<javelin::jmap::calendar::RefreshedRange>(unchanged));
    CHECK(std::get<javelin::jmap::calendar::RefreshedRange>(unchanged).accountCount == 0);
    REQUIRE(transport.request.has_value());
    REQUIRE(transport.request->envelope.methodCalls.size() == 2);
    CHECK(transport.request->envelope.methodCalls[0].name == "Calendar/changes");
    CHECK(transport.request->envelope.methodCalls[1].name == "CalendarEvent/changes");
    const auto calendarState = calendars.stateToken("a1", "Calendar");
    REQUIRE(std::holds_alternative<std::optional<std::string>>(calendarState));
    CHECK(std::get<std::optional<std::string>>(calendarState) ==
          std::optional<std::string>{"calendar-state-2"});
    const auto eventState = calendars.stateToken("a1", "CalendarEvent");
    REQUIRE(std::holds_alternative<std::optional<std::string>>(eventState));
    CHECK(std::get<std::optional<std::string>>(eventState) ==
          std::optional<std::string>{"event-state-8"});

    transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
        .methodResponses =
            {{.name = "Calendar/changes",
              .arguments =
                  R"({"accountId":"a1","oldState":"calendar-state-2","newState":"calendar-state-2","hasMoreChanges":false,"created":[],"updated":[],"destroyed":[]})",
              .callId = "calendar-changes"},
             {.name = "CalendarEvent/changes",
              .arguments =
                  R"({"accountId":"a1","oldState":"event-state-8","newState":"event-state-9","hasMoreChanges":false,"created":[],"updated":["event-1"],"destroyed":[]})",
              .callId = "calendar-event-changes"}},
        .createdIds = std::nullopt,
        .sessionState = "session-4"});
    transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
        .methodResponses =
            {{.name = "Calendar/get",
              .arguments =
                  R"({"accountId":"a1","state":"calendar-state-2","list":[{"id":"work","name":"Work","isSubscribed":true,"isVisible":true,"isDefault":true,"myRights":{"mayReadFreeBusy":true,"mayReadItems":true,"mayWriteAll":true,"mayWriteOwn":true,"mayUpdatePrivate":true,"mayRSVP":true,"mayShare":false,"mayDelete":false}}],"notFound":[]})",
              .callId = "calendar-get"},
             {.name = "CalendarEvent/query",
              .arguments =
                  R"({"accountId":"a1","queryState":"query-state-9","canCalculateChanges":false,"position":0,"ids":["event-1"],"total":1})",
              .callId = "calendar-event-query"},
             {.name = "CalendarEvent/query",
              .arguments =
                  R"({"accountId":"a1","queryState":"base-query-state-9","canCalculateChanges":false,"position":0,"ids":["event-1"],"total":1})",
              .callId = "calendar-base-event-query"}},
        .createdIds = std::nullopt,
        .sessionState = "session-5"});
    transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
        .methodResponses =
            {{.name = "CalendarEvent/get",
              .arguments =
                  R"({"accountId":"a1","state":"event-state-9","list":[{"@type":"Event","id":"event-1","uid":"uid-1","calendarIds":{"work":true},"title":"Changed remotely","start":"2026-07-13T10:00:00","duration":"PT1H","timeZone":"Pacific/Auckland","showWithoutTime":false,"isDraft":false,"isOrigin":true}],"notFound":[]})",
              .callId = "calendar-event-get"}},
        .createdIds = std::nullopt,
        .sessionState = "session-6"});
    transport.results.push_back(
        javelin::test::withCalendarEventTimings(javelin::jmap::api::ResponseEnvelope{
            .methodResponses =
                {{.name = "CalendarEvent/get",
                  .arguments =
                      R"({"accountId":"a1","state":"event-state-9","list":[{"@type":"Event","id":"event-1","uid":"uid-1","calendarIds":{"work":true},"title":"Changed remotely","start":"2026-07-13T10:00:00","duration":"PT1H","timeZone":"Pacific/Auckland","showWithoutTime":false,"isDraft":false,"isOrigin":true}],"notFound":[]})",
                  .callId = "calendar-base-event-get"}},
            .createdIds = std::nullopt,
            .sessionState = "session-7"}));
    const auto changed = QCoro::waitFor(sync.refreshChanged(
        {.sessionUrl = "https://example.test/.well-known/jmap",
         .loginEmail = "alice@example.test",
         .apiKey = "secret"},
        "a1", {.start = {.value = "2026-06-29T00:00:00"}, .end = {.value = "2026-08-10T00:00:00"}},
        {.value = "Pacific/Auckland"}));

    REQUIRE(std::holds_alternative<javelin::jmap::calendar::RefreshedRange>(changed));
    CHECK(std::get<javelin::jmap::calendar::RefreshedRange>(changed).accountCount == 1);
    REQUIRE(transport.request.has_value());
    REQUIRE(transport.request->envelope.methodCalls.size() == 2);
    CHECK(transport.request->envelope.methodCalls[0].callId == "calendar-base-event-get");
    CHECK(transport.request->envelope.methodCalls[1].callId == "calendar-base-event-get-timing");
    const auto changedWindow = javelin::test::loadCurrentWindow(
        calendars, "a1", {.value = "2026-06-29T00:00:00"}, {.value = "2026-08-10T00:00:00"},
        {.value = "Pacific/Auckland"});
    REQUIRE(
        std::holds_alternative<std::optional<javelin::jmap::cache::CalendarWindow>>(changedWindow));
    const auto& cached =
        std::get<std::optional<javelin::jmap::cache::CalendarWindow>>(changedWindow);
    REQUIRE(cached.has_value());
    REQUIRE(cached->events.size() == 1);
    CHECK(cached->events.front().title == "Changed remotely");

    transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
        .methodResponses =
            {{.name = "Calendar/changes",
              .arguments =
                  R"({"accountId":"a1","oldState":"calendar-state-2","newState":"calendar-state-old","hasMoreChanges":false,"created":[],"updated":[],"destroyed":[]})",
              .callId = "calendar-changes"},
             {.name = "CalendarEvent/changes",
              .arguments =
                  R"({"accountId":"a1","oldState":"event-state-9","newState":"event-state-old","hasMoreChanges":false,"created":[],"updated":[],"destroyed":[]})",
              .callId = "calendar-event-changes"}},
        .createdIds = std::nullopt,
        .sessionState = "session-old"});
    transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
        .methodResponses =
            {{.name = "Calendar/changes",
              .arguments =
                  R"({"accountId":"a1","oldState":"calendar-state-2","newState":"calendar-state-new","hasMoreChanges":false,"created":[],"updated":[],"destroyed":[]})",
              .callId = "calendar-changes"},
             {.name = "CalendarEvent/changes",
              .arguments =
                  R"({"accountId":"a1","oldState":"event-state-9","newState":"event-state-new","hasMoreChanges":false,"created":[],"updated":[],"destroyed":[]})",
              .callId = "calendar-event-changes"}},
        .createdIds = std::nullopt,
        .sessionState = "session-new"});
    const javelin::jmap::LiveConnectionSettings settings{
        .sessionUrl = "https://example.test/.well-known/jmap",
        .loginEmail = "alice@example.test",
        .apiKey = "secret"};
    const javelin::jmap::calendar::VisibleInterval interval{
        .start = {.value = "2026-06-29T00:00:00"}, .end = {.value = "2026-08-10T00:00:00"}};
    const javelin::jmap::calendar::TimeZoneId zone{.value = "Pacific/Auckland"};
    std::optional<javelin::jmap::calendar::CalendarRefreshResult> newerRefresh;
    transport.beforeReturn = [&]
    { newerRefresh = QCoro::waitFor(sync.refreshChanged(settings, "a1", interval, zone)); };

    const auto superseded = QCoro::waitFor(sync.refreshChanged(settings, "a1", interval, zone));

    REQUIRE(newerRefresh.has_value());
    REQUIRE(std::holds_alternative<javelin::jmap::calendar::RefreshedRange>(*newerRefresh));
    REQUIRE(std::holds_alternative<javelin::jmap::calendar::RefreshedRange>(superseded));
    CHECK(std::get<javelin::jmap::calendar::RefreshedRange>(superseded).accountCount == 0);
    const auto newestCalendarState = calendars.stateToken("a1", "Calendar");
    REQUIRE(std::holds_alternative<std::optional<std::string>>(newestCalendarState));
    CHECK(std::get<std::optional<std::string>>(newestCalendarState) ==
          std::optional<std::string>{"calendar-state-new"});
    const auto newestEventState = calendars.stateToken("a1", "CalendarEvent");
    REQUIRE(std::holds_alternative<std::optional<std::string>>(newestEventState));
    CHECK(std::get<std::optional<std::string>>(newestEventState) ==
          std::optional<std::string>{"event-state-new"});

    const auto requestCount = transport.requests.size();
    transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
        .methodResponses =
            {{.name = "Calendar/get",
              .arguments =
                  R"({"accountId":"a1","state":"calendar-batched","list":[{"id":"work","name":"Work","isSubscribed":true,"isVisible":true,"isDefault":true,"myRights":{"mayReadFreeBusy":true,"mayReadItems":true,"mayWriteAll":true,"mayWriteOwn":true,"mayUpdatePrivate":true,"mayRSVP":true,"mayShare":false,"mayDelete":false}}],"notFound":[]})",
              .callId = "calendar-get"},
             {.name = "CalendarEvent/query",
              .arguments =
                  R"({"accountId":"a1","queryState":"expanded-query","canCalculateChanges":false,"position":0,"ids":["expanded-1","expanded-2"],"total":2,"limit":2})",
              .callId = "calendar-event-query"},
             {.name = "CalendarEvent/query",
              .arguments =
                  R"({"accountId":"a1","queryState":"base-query","canCalculateChanges":false,"position":0,"ids":["base-1","base-2"],"total":2,"limit":2})",
              .callId = "calendar-base-event-query"}},
        .createdIds = std::nullopt,
        .sessionState = "session-batched-query"});
    const auto getResponse = [](const std::string& callId, const std::string& id,
                                const std::string& uid, const std::string& start)
    {
        return javelin::jmap::api::ResponseEnvelope{
            .methodResponses =
                {{.name = "CalendarEvent/get",
                  .arguments =
                      QStringLiteral(
                          R"({"accountId":"a1","state":"event-batched","list":[{"@type":"Event","id":"%1","uid":"%2","calendarIds":{"work":true},"title":"%1","start":"%3","duration":"PT1H","timeZone":"Pacific/Auckland","showWithoutTime":false,"isDraft":false,"isOrigin":true}],"notFound":[]})")
                          .arg(QString::fromStdString(id), QString::fromStdString(uid),
                               QString::fromStdString(start))
                          .toStdString(),
                  .callId = callId}},
            .createdIds = std::nullopt,
            .sessionState = "session-batched-get"};
    };
    transport.results.push_back(
        getResponse("calendar-event-get", "expanded-1", "expanded-uid-1", "2026-07-20T09:00:00"));
    transport.results.push_back(
        getResponse("calendar-event-get", "expanded-2", "expanded-uid-2", "2026-07-21T09:00:00"));
    transport.results.push_back(javelin::test::withCalendarEventTimings(
        getResponse("calendar-base-event-get", "base-1", "base-uid-1", "2026-07-20T09:00:00")));
    transport.results.push_back(javelin::test::withCalendarEventTimings(
        getResponse("calendar-base-event-get", "base-2", "base-uid-2", "2026-07-21T09:00:00")));

    const auto batched = QCoro::waitFor(sync.refresh(settings, "a1", interval, zone));

    REQUIRE(std::holds_alternative<javelin::jmap::calendar::RefreshedRange>(batched));
    CHECK(std::get<javelin::jmap::calendar::RefreshedRange>(batched).eventCount == 2);
    REQUIRE(transport.requests.size() == requestCount + 5);
    for (auto index = requestCount + 1; index < transport.requests.size(); ++index)
    {
        const auto& calls = transport.requests[index].envelope.methodCalls;
        // Base reads pair each batch with a timing get for exactly the same ids.
        REQUIRE(calls.size() == (index < requestCount + 3 ? 1U : 2U));
        for (const auto& call : calls)
        {
            CHECK_FALSE(call.arguments.find(R"("expanded-1","expanded-2")") != std::string::npos);
            CHECK_FALSE(call.arguments.find(R"("base-1","base-2")") != std::string::npos);
        }
        if (calls.size() == 2)
            CHECK(calls[1].arguments.find(index == requestCount + 3
                                              ? R"("ids":["base-1"])"
                                              : R"("ids":["base-2"])") != std::string::npos);
    }

    const auto editable = event();
    projectAuthoritativeEventsForTest(calendars, connection, "event-batched", {editable},
                                      {{.accountId = "a1",
                                        .id = "event-1",
                                        .eventId = "event-1",
                                        .recurrenceId = std::nullopt,
                                        .localStart = {.value = "2026-07-13T09:00:00"},
                                        .localEnd = {.value = "2026-07-13T10:00:00"},
                                        .utcStart = std::nullopt,
                                        .utcEnd = std::nullopt,
                                        .allDay = false}});

    const auto cachedBeforeFailure =
        javelin::test::loadCurrentWindow(calendars, "a1", interval.start, interval.end, zone);
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::cache::CalendarWindow>>(
        cachedBeforeFailure));
    REQUIRE(std::get<std::optional<javelin::jmap::cache::CalendarWindow>>(cachedBeforeFailure)
                .has_value());
    transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
        .methodResponses =
            {{.name = "CalendarEvent/set",
              .arguments =
                  R"({"accountId":"a1","oldState":"event-batched","newState":"event-batched","created":{},"updated":{},"destroyed":[],"notCreated":{},"notUpdated":{"event-1":{"type":"forbidden","description":"read only"}},"notDestroyed":{}})",
              .callId = "calendar-event-set"}},
        .createdIds = std::nullopt,
        .sessionState = "session-forbidden"});

    auto forbiddenEvent = event();
    forbiddenEvent.title = "Forbidden update";
    const auto forbidden =
        QCoro::waitFor(mutation.update(settings, "a1",
                                       {.accountId = "a1",
                                        .event = forbiddenEvent,
                                        .base = cachedBase(connection, "a1", forbiddenEvent),
                                        .operationGroupId = std::nullopt,
                                        .ifInState = std::nullopt,
                                        .materialization = std::nullopt}));

    REQUIRE(std::holds_alternative<javelin::jmap::OperationError>(forbidden));
    CHECK(std::get<javelin::jmap::OperationError>(forbidden).code ==
          javelin::jmap::OperationErrorCode::PermissionDenied);
    transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
        .methodResponses =
            {{.name = "CalendarEvent/set",
              .arguments =
                  R"({"accountId":"a1","oldState":"event-batched","newState":"event-batched","created":{},"updated":{},"destroyed":[],"notCreated":{"event-1":{"type":"noSupportedScheduleMethods","description":"recipient unsupported"}},"notUpdated":{},"notDestroyed":{}})",
              .callId = "calendar-event-set"}},
        .createdIds = std::nullopt,
        .sessionState = "session-scheduling-failure"});
    javelin::jmap::cache::CalendarInvitationRepository invitations{connection};
    REQUIRE_FALSE(
        invitations
            .replaceParticipantIdentities("a1", "p1",
                                          {{.id = "identity-1",
                                            .name = "Alice",
                                            .calendarAddress = "mailto:alice@example.test",
                                            .isDefault = true}})
            .has_value());
    auto scheduledEvent = event();
    scheduledEvent.id.clear();
    scheduledEvent.uid.clear();
    scheduledEvent.attendees.push_back({.id = "attendee-1",
                                        .name = "Bob",
                                        .email = "bob@example.test",
                                        .calendarAddress = "mailto:bob@example.test",
                                        .participationStatus = "needs-action",
                                        .isOwner = false,
                                        .isAttendee = true,
                                        .roles = {},
                                        .expectReply = true,
                                        .scheduleSequence = 0,
                                        .scheduleUpdated = std::nullopt});

    const auto scheduling = QCoro::waitFor(mutation.create(settings, "a1",
                                                           {.accountId = "a1",
                                                            .event = scheduledEvent,
                                                            .operationGroupId = std::nullopt,
                                                            .ifInState = std::nullopt,
                                                            .materialization = std::nullopt}));

    REQUIRE_FALSE(transport.requests.empty());
    REQUIRE(transport.requests.back().envelope.methodCalls.size() == 1);
    const auto& createArguments = transport.requests.back().envelope.methodCalls.front().arguments;
    CHECK(createArguments.find(R"("uid":")") != std::string::npos);
    CHECK(createArguments.find(R"("uid":"")") == std::string::npos);
    CHECK(createArguments.find(R"("calendarAddress":"mailto:alice@example.test")") !=
          std::string::npos);
    CHECK(createArguments.find(R"("roles":{"attendee":true,"owner":true})") != std::string::npos);
    REQUIRE(std::holds_alternative<javelin::jmap::OperationError>(scheduling));
    CHECK(std::get<javelin::jmap::OperationError>(scheduling).code ==
          javelin::jmap::OperationErrorCode::SchedulingUnsupported);
    const auto cachedAfterFailure =
        javelin::test::loadCurrentWindow(calendars, "a1", interval.start, interval.end, zone);
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::cache::CalendarWindow>>(
        cachedAfterFailure));
    const auto& before =
        *std::get<std::optional<javelin::jmap::cache::CalendarWindow>>(cachedBeforeFailure);
    const auto& after =
        *std::get<std::optional<javelin::jmap::cache::CalendarWindow>>(cachedAfterFailure);
    CHECK(after.eventState == before.eventState);
    REQUIRE(after.events.size() == before.events.size());
    CHECK(after.events.front().title == before.events.front().title);

    const auto rejectedRecords =
        javelin::jmap::calendar::CalendarMutationJournal{connection, calendars}.listForEvent(
            "a1", "event-1");
    REQUIRE(std::holds_alternative<std::vector<javelin::jmap::calendar::CalendarMutationRecord>>(
        rejectedRecords));
    CHECK(std::get<std::vector<javelin::jmap::calendar::CalendarMutationRecord>>(rejectedRecords)
              .empty());

    transport.results.push_back(javelin::jmap::api::TransportError{
        .code = javelin::jmap::api::TransportErrorCode::NetworkFailure,
        .message = "Connection closed after dispatch",
    });
    auto uncertainEvent = event();
    uncertainEvent.title = "Uncertain";
    uncertainEvent.recurrenceRule = javelin::jmap::calendar::RecurrenceRule{};
    uncertainEvent.recurrenceRule->count = 3;
    const auto uncertain =
        QCoro::waitFor(mutation.update(settings, "a1",
                                       {.accountId = "a1",
                                        .event = uncertainEvent,
                                        .base = cachedBase(connection, "a1", uncertainEvent),
                                        .operationGroupId = std::nullopt,
                                        .ifInState = std::nullopt,
                                        .materialization = std::nullopt}));
    REQUIRE(std::holds_alternative<javelin::jmap::OperationError>(uncertain));
    const auto uncertainCached = calendars.findEvent("a1", "event-1");
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::calendar::CalendarEvent>>(
        uncertainCached));
    REQUIRE(std::get<std::optional<javelin::jmap::calendar::CalendarEvent>>(uncertainCached)
                .has_value());
    CHECK(std::get<std::optional<javelin::jmap::calendar::CalendarEvent>>(uncertainCached)->title ==
          "Uncertain");
    const auto uncertainRecords =
        javelin::jmap::calendar::CalendarMutationJournal{connection, calendars}.listForEvent(
            "a1", "event-1");
    REQUIRE(std::holds_alternative<std::vector<javelin::jmap::calendar::CalendarMutationRecord>>(
        uncertainRecords));
    CHECK(std::ranges::any_of(
        std::get<std::vector<javelin::jmap::calendar::CalendarMutationRecord>>(uncertainRecords),
        [](const auto& record)
        { return record.status == javelin::jmap::sync::MutationStatus::Unknown; }));

    transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
        .methodResponses =
            {{.name = "Calendar/get",
              .arguments =
                  R"({"accountId":"a1","state":"calendar-batched","list":[{"id":"work","name":"Work","isSubscribed":true,"isVisible":true,"isDefault":true,"myRights":{"mayReadFreeBusy":true,"mayReadItems":true,"mayWriteAll":true,"mayWriteOwn":true,"mayUpdatePrivate":true,"mayRSVP":true,"mayShare":false,"mayDelete":false}}],"notFound":[]})",
              .callId = "calendar-get"},
             {.name = "CalendarEvent/query",
              .arguments =
                  R"({"accountId":"a1","queryState":"expanded-same","canCalculateChanges":false,"position":0,"ids":["event-1"],"total":1,"limit":1})",
              .callId = "calendar-event-query"},
             {.name = "CalendarEvent/query",
              .arguments =
                  R"({"accountId":"a1","queryState":"base-same","canCalculateChanges":false,"position":0,"ids":["event-1"],"total":1,"limit":1})",
              .callId = "calendar-base-event-query"}},
        .createdIds = std::nullopt,
        .sessionState = "session-same-query"});
    const auto sameStateEvent =
        R"({"accountId":"a1","state":"event-batched","list":[{"@type":"Event","id":"event-1","uid":"uid-1","calendarIds":{"work":true},"title":"Original","start":"2026-07-13T09:00:00","duration":"PT1H","timeZone":"Pacific/Auckland","showWithoutTime":false,"isDraft":false,"isOrigin":true}],"notFound":[]})";
    for (const auto* callId :
         {"calendar-event-get", "calendar-base-event-get", "calendar-history-get"})
    {
        javelin::jmap::api::ResponseEnvelope envelope{
            .methodResponses = {{.name = "CalendarEvent/get",
                                 .arguments = sameStateEvent,
                                 .callId = callId}},
            .createdIds = std::nullopt,
            .sessionState = "session-same-get"};
        transport.results.push_back(
            std::string_view{callId} == "calendar-event-get"
                ? std::move(envelope)
                : javelin::test::withCalendarEventTimings(std::move(envelope)));
    }

    const auto sameStateRefresh = QCoro::waitFor(sync.refresh(settings, "a1", interval, zone));
    REQUIRE(std::holds_alternative<javelin::jmap::calendar::RefreshedRange>(sameStateRefresh));
    CHECK(std::get<javelin::jmap::calendar::RefreshedRange>(sameStateRefresh)
              .reconciledMutations.empty());
    const auto sameStateWindow =
        javelin::test::loadCurrentWindow(calendars, "a1", interval.start, interval.end, zone);
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::cache::CalendarWindow>>(
        sameStateWindow));
    const auto& sameStateProjected =
        std::get<std::optional<javelin::jmap::cache::CalendarWindow>>(sameStateWindow);
    REQUIRE(sameStateProjected.has_value());
    REQUIRE(sameStateProjected->events.size() == 1);
    CHECK(sameStateProjected->events.front().title == "Uncertain");
    REQUIRE(sameStateProjected->occurrences.size() == 1);
    CHECK(sameStateProjected->occurrences.front().id == "event-1");
    const auto stillUnknown =
        javelin::jmap::calendar::CalendarMutationJournal{connection, calendars}.listForEvent(
            "a1", "event-1");
    REQUIRE(std::holds_alternative<std::vector<javelin::jmap::calendar::CalendarMutationRecord>>(
        stillUnknown));
    REQUIRE(std::get<std::vector<javelin::jmap::calendar::CalendarMutationRecord>>(stillUnknown)
                .size() == 1);
    CHECK(std::get<std::vector<javelin::jmap::calendar::CalendarMutationRecord>>(stillUnknown)
              .front()
              .status == javelin::jmap::sync::MutationStatus::Unknown);

    transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
        .methodResponses =
            {{.name = "Calendar/get",
              .arguments =
                  R"({"accountId":"a1","state":"calendar-stale","list":[{"id":"work","name":"Work","isSubscribed":true,"isVisible":true,"isDefault":true,"myRights":{"mayReadFreeBusy":true,"mayReadItems":true,"mayWriteAll":true,"mayWriteOwn":true,"mayUpdatePrivate":true,"mayRSVP":true,"mayShare":false,"mayDelete":false}}],"notFound":[]})",
              .callId = "calendar-get"},
             {.name = "CalendarEvent/query",
              .arguments =
                  R"({"accountId":"a1","queryState":"expanded-stale","canCalculateChanges":false,"position":0,"ids":["occurrence-stale"],"total":1,"limit":1})",
              .callId = "calendar-event-query"},
             {.name = "CalendarEvent/query",
              .arguments =
                  R"({"accountId":"a1","queryState":"base-stale","canCalculateChanges":false,"position":0,"ids":["event-1"],"total":1,"limit":1})",
              .callId = "calendar-base-event-query"}},
        .createdIds = std::nullopt,
        .sessionState = "session-stale-query"});
    transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
        .methodResponses =
            {{.name = "CalendarEvent/get",
              .arguments =
                  R"({"accountId":"a1","state":"event-stale","list":[{"@type":"Event","id":"occurrence-stale","baseEventId":"event-1","recurrenceId":"2026-07-13T09:00:00","uid":"uid-1","calendarIds":{"work":true},"title":"Stale","start":"2026-07-13T09:00:00","duration":"PT1H","timeZone":"Pacific/Auckland","showWithoutTime":false,"isDraft":false,"isOrigin":true}],"notFound":[]})",
              .callId = "calendar-event-get"}},
        .createdIds = std::nullopt,
        .sessionState = "session-stale-expanded"});
    transport.results.push_back(
        javelin::test::withCalendarEventTimings(javelin::jmap::api::ResponseEnvelope{
            .methodResponses =
                {{.name = "CalendarEvent/get",
                  .arguments =
                      R"({"accountId":"a1","state":"event-stale","list":[{"@type":"Event","id":"event-1","uid":"uid-1","calendarIds":{"work":true},"title":"Stale","start":"2026-07-13T09:00:00","duration":"PT1H","timeZone":"Pacific/Auckland","showWithoutTime":false,"isDraft":false,"isOrigin":true,"recurrenceRule":{"@type":"RecurrenceRule","frequency":"daily","interval":1,"count":3}}],"notFound":[]})",
                  .callId = "calendar-base-event-get"}},
            .createdIds = std::nullopt,
            .sessionState = "session-stale-base"}));
    transport.results.push_back(
        javelin::test::withCalendarEventTimings(javelin::jmap::api::ResponseEnvelope{
            .methodResponses =
                {{.name = "CalendarEvent/get",
                  .arguments =
                      R"({"accountId":"a1","state":"event-stale","list":[{"@type":"Event","id":"event-1","uid":"uid-1","calendarIds":{"work":true},"title":"Stale","start":"2026-07-13T09:00:00","duration":"PT1H","timeZone":"Pacific/Auckland","showWithoutTime":false,"isDraft":false,"isOrigin":true,"recurrenceRule":{"@type":"RecurrenceRule","frequency":"daily","interval":1,"count":3}}],"notFound":[]})",
                  .callId = "calendar-history-get"}},
            .createdIds = std::nullopt,
            .sessionState = "session-stale-authoritative"}));

    const auto staleRefresh = QCoro::waitFor(sync.refresh(settings, "a1", interval, zone));

    REQUIRE(std::holds_alternative<javelin::jmap::calendar::RefreshedRange>(staleRefresh));
    const auto& staleSummary = std::get<javelin::jmap::calendar::RefreshedRange>(staleRefresh);
    REQUIRE(staleSummary.reconciledMutations.size() == 1);
    CHECK(staleSummary.reconciledMutations.front().disposition ==
          javelin::jmap::sync::MutationReconciliationDisposition::Superseded);
    const auto rebasedWindow =
        javelin::test::loadCurrentWindow(calendars, "a1", interval.start, interval.end, zone);
    REQUIRE(
        std::holds_alternative<std::optional<javelin::jmap::cache::CalendarWindow>>(rebasedWindow));
    const auto& rebased =
        std::get<std::optional<javelin::jmap::cache::CalendarWindow>>(rebasedWindow);
    REQUIRE(rebased.has_value());
    REQUIRE(rebased->events.size() == 1);
    CHECK(rebased->events.front().title == "Stale");
    REQUIRE(rebased->occurrences.size() == 1);
    CHECK(rebased->occurrences.front().id == "occurrence-stale");
    CHECK(rebased->occurrences.front().eventId == "event-1");
    const auto resolvedRecords =
        javelin::jmap::calendar::CalendarMutationJournal{connection, calendars}.listForEvent(
            "a1", "event-1");
    REQUIRE(std::holds_alternative<std::vector<javelin::jmap::calendar::CalendarMutationRecord>>(
        resolvedRecords));
    CHECK(std::get<std::vector<javelin::jmap::calendar::CalendarMutationRecord>>(resolvedRecords)
              .empty());

    auto listedCalendars = calendars.listCalendars("a1");
    REQUIRE(
        std::holds_alternative<std::vector<javelin::jmap::calendar::Calendar>>(listedCalendars));
    auto calendarDocuments =
        std::get<std::vector<javelin::jmap::calendar::Calendar>>(listedCalendars);
    REQUIRE(calendarDocuments.size() == 1);
    auto readOnly = calendarDocuments.front();
    readOnly.id = "read-only";
    readOnly.name = "Read only";
    readOnly.isDefault = false;
    readOnly.myRights.mayWriteAll = false;
    readOnly.myRights.mayWriteOwn = false;
    calendarDocuments.push_back(readOnly);
    auto personal = calendarDocuments.front();
    personal.id = "personal";
    personal.name = "Personal";
    personal.isDefault = false;
    calendarDocuments.push_back(personal);
    REQUIRE_FALSE(
        calendars.replaceCalendars("a1", "calendar-with-read-only", calendarDocuments).has_value());

    const auto readOnlyDefault =
        QCoro::waitFor(mutation.setDefaultCalendar(settings, "a1", "a1", "read-only"));

    REQUIRE(std::holds_alternative<javelin::jmap::OperationError>(readOnlyDefault));
    CHECK(std::get<javelin::jmap::OperationError>(readOnlyDefault).code ==
          javelin::jmap::OperationErrorCode::PermissionDenied);

    transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
        .methodResponses =
            {{.name = "Calendar/set",
              .arguments =
                  R"({"accountId":"a1","oldState":"calendar-with-read-only","newState":"calendar-default-2","updated":{},"notUpdated":{}})",
              .callId = "calendar-set-default"}},
        .createdIds = std::nullopt,
        .sessionState = "session-calendar-default"});
    transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
        .methodResponses =
            {{.name = "Calendar/get",
              .arguments =
                  R"({"accountId":"a1","state":"calendar-default-verified","list":[{"id":"personal","name":"Personal","isSubscribed":true,"isVisible":true,"isDefault":true,"myRights":{"mayReadFreeBusy":true,"mayReadItems":true,"mayWriteAll":true,"mayWriteOwn":true,"mayUpdatePrivate":true,"mayRSVP":true,"mayShare":false,"mayDelete":false}}],"notFound":[]})",
              .callId = "calendar-get-default-verification"}},
        .createdIds = std::nullopt,
        .sessionState = "session-calendar-default-verified"});
    const auto changedDefault =
        QCoro::waitFor(mutation.setDefaultCalendar(settings, "a1", "a1", "personal"));
    REQUIRE(std::holds_alternative<javelin::jmap::calendar::CommittedMutation>(changedDefault));
    REQUIRE(transport.requests.size() >= 2);
    const auto& setDefaultRequest = transport.requests[transport.requests.size() - 2];
    REQUIRE(setDefaultRequest.envelope.methodCalls.size() == 1);
    CHECK(setDefaultRequest.envelope.methodCalls.front().name == "Calendar/set");
    CHECK(setDefaultRequest.envelope.methodCalls.front().arguments.find(
              R"("onSuccessSetIsDefault":"personal")") != std::string::npos);
    REQUIRE(transport.request.has_value());
    REQUIRE(transport.request->envelope.methodCalls.size() == 1);
    CHECK(transport.request->envelope.methodCalls.front().name == "Calendar/get");
    const auto defaultState = calendars.stateToken("a1", "Calendar");
    REQUIRE(std::holds_alternative<std::optional<std::string>>(defaultState));
    CHECK(std::get<std::optional<std::string>>(defaultState) ==
          std::optional<std::string>{"calendar-default-verified"});
    const auto calendarsAfterDefault = calendars.listCalendars("a1");
    REQUIRE(std::holds_alternative<std::vector<javelin::jmap::calendar::Calendar>>(
        calendarsAfterDefault));
    const auto& defaultDocuments =
        std::get<std::vector<javelin::jmap::calendar::Calendar>>(calendarsAfterDefault);
    CHECK(std::ranges::count_if(defaultDocuments,
                                [](const auto& item) { return item.isDefault; }) == 1);
    const auto personalDefault =
        std::ranges::find(defaultDocuments, "personal", &javelin::jmap::calendar::Calendar::id);
    REQUIRE(personalDefault != defaultDocuments.end());
    CHECK(personalDefault->isDefault);

    transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
        .methodResponses =
            {{.name = "Calendar/set",
              .arguments =
                  R"({"accountId":"a1","oldState":"calendar-default-verified","newState":"calendar-default-verified","updated":{},"notUpdated":{}})",
              .callId = "calendar-set-default"}},
        .createdIds = std::nullopt,
        .sessionState = "session-calendar-default-ignored"});
    transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
        .methodResponses =
            {{.name = "Calendar/get",
              .arguments =
                  R"({"accountId":"a1","state":"calendar-default-verified","list":[{"id":"work","name":"Work","isSubscribed":true,"isVisible":true,"isDefault":false,"myRights":{"mayReadFreeBusy":true,"mayReadItems":true,"mayWriteAll":true,"mayWriteOwn":true,"mayUpdatePrivate":true,"mayRSVP":true,"mayShare":false,"mayDelete":false}}],"notFound":[]})",
              .callId = "calendar-get-default-verification"}},
        .createdIds = std::nullopt,
        .sessionState = "session-calendar-default-ignored-verification"});
    const auto ignoredDefault =
        QCoro::waitFor(mutation.setDefaultCalendar(settings, "a1", "a1", "work"));
    REQUIRE(std::holds_alternative<javelin::jmap::OperationError>(ignoredDefault));
    CHECK(std::get<javelin::jmap::OperationError>(ignoredDefault).code ==
          javelin::jmap::OperationErrorCode::PermissionDenied);

    transport.results.push_back(javelin::jmap::api::TransportError{
        .code = javelin::jmap::api::TransportErrorCode::NetworkFailure,
        .message = "Connection closed after Calendar/set dispatch",
    });
    const auto uncertainDefault =
        QCoro::waitFor(mutation.setDefaultCalendar(settings, "a1", "a1", "work"));
    REQUIRE(std::holds_alternative<javelin::jmap::OperationError>(uncertainDefault));
    javelin::jmap::sync::MutationJournalRepository genericJournal{connection};
    const auto activeDefaults =
        genericJournal.listActive({.accountId = "a1", .dataType = "Calendar"});
    REQUIRE(
        std::holds_alternative<std::vector<javelin::jmap::sync::MutationRecord>>(activeDefaults));
    REQUIRE(std::get<std::vector<javelin::jmap::sync::MutationRecord>>(activeDefaults).size() == 1);
    CHECK(
        std::get<std::vector<javelin::jmap::sync::MutationRecord>>(activeDefaults).front().status ==
        javelin::jmap::sync::MutationStatus::Unknown);
    const auto duplicateDefault =
        QCoro::waitFor(mutation.setDefaultCalendar(settings, "a1", "a1", "work"));
    REQUIRE(std::holds_alternative<javelin::jmap::OperationError>(duplicateDefault));
    CHECK(std::get<javelin::jmap::OperationError>(duplicateDefault).code ==
          javelin::jmap::OperationErrorCode::Conflict);

    transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
        .methodResponses =
            {{.name = "Calendar/get",
              .arguments =
                  R"({"accountId":"a1","state":"calendar-default-resolved","list":[{"id":"work","name":"Work","isSubscribed":true,"isVisible":true,"isDefault":true,"myRights":{"mayReadFreeBusy":true,"mayReadItems":true,"mayWriteAll":true,"mayWriteOwn":true,"mayUpdatePrivate":true,"mayRSVP":true,"mayShare":false,"mayDelete":false}},{"id":"read-only","name":"Read only","isSubscribed":true,"isVisible":true,"isDefault":false,"myRights":{"mayReadFreeBusy":true,"mayReadItems":true,"mayWriteAll":false,"mayWriteOwn":false,"mayUpdatePrivate":false,"mayRSVP":false,"mayShare":false,"mayDelete":false}},{"id":"personal","name":"Personal","isSubscribed":true,"isVisible":true,"isDefault":false,"myRights":{"mayReadFreeBusy":true,"mayReadItems":true,"mayWriteAll":true,"mayWriteOwn":true,"mayUpdatePrivate":true,"mayRSVP":true,"mayShare":false,"mayDelete":false}}],"notFound":[]})",
              .callId = "calendar-get"},
             {.name = "CalendarEvent/query",
              .arguments =
                  R"({"accountId":"a1","queryState":"resolved-expanded","canCalculateChanges":false,"position":0,"ids":[],"total":0,"limit":1})",
              .callId = "calendar-event-query"},
             {.name = "CalendarEvent/query",
              .arguments =
                  R"({"accountId":"a1","queryState":"resolved-base","canCalculateChanges":false,"position":0,"ids":[],"total":0,"limit":1})",
              .callId = "calendar-base-event-query"}},
        .createdIds = std::nullopt,
        .sessionState = "session-calendar-default-resolved"});

    const auto resolvedDefault = QCoro::waitFor(sync.refresh(settings, "a1", interval, zone));

    REQUIRE(std::holds_alternative<javelin::jmap::calendar::RefreshedRange>(resolvedDefault));
    const auto activeAfterResolution =
        genericJournal.listActive({.accountId = "a1", .dataType = "Calendar"});
    REQUIRE(std::holds_alternative<std::vector<javelin::jmap::sync::MutationRecord>>(
        activeAfterResolution));
    CHECK(
        std::get<std::vector<javelin::jmap::sync::MutationRecord>>(activeAfterResolution).empty());
    const auto resolvedState = calendars.stateToken("a1", "Calendar");
    REQUIRE(std::holds_alternative<std::optional<std::string>>(resolvedState));
    CHECK(std::get<std::optional<std::string>>(resolvedState) ==
          std::optional<std::string>{"calendar-default-resolved"});
}

TEST_CASE("calendar timing updates replace stale derived UTC before advancing state",
          "[jmap][calendar][service][mutation][timing]")
{
    ensureApplication();
    QTemporaryDir directory;
    REQUIRE(directory.isValid());
    auto opened = javelin::jmap::cache::DatabaseConnection::open(
        {.connectionName = QStringLiteral("calendar-timing-mutation"),
         .databasePath = directory.filePath(QStringLiteral("cache.sqlite3"))});
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(opened));
    auto connection = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));
    javelin::jmap::cache::SessionRepository sessions{connection};
    REQUIRE_FALSE(sessions.replace("a1", session()).has_value());

    javelin::jmap::cache::CalendarRepository calendars{connection};
    REQUIRE_FALSE(calendars
                      .replaceCalendars(
                          "a1", "calendar-state",
                          {javelin::jmap::calendar::Calendar{.accountId = "a1",
                                                             .id = "work",
                                                             .name = "Work",
                                                             .description = std::nullopt,
                                                             .color = std::nullopt,
                                                             .sortOrder = 0,
                                                             .isSubscribed = true,
                                                             .isVisible = true,
                                                             .isDefault = true,
                                                             .timeZone = std::nullopt,
                                                             .defaultAlertsWithTime = {},
                                                             .defaultAlertsWithoutTime = {},
                                                             .myRights = {.mayReadFreeBusy = true,
                                                                          .mayReadItems = true,
                                                                          .mayWriteAll = true,
                                                                          .mayWriteOwn = true,
                                                                          .mayUpdatePrivate = true,
                                                                          .mayRSVP = true,
                                                                          .mayShare = false,
                                                                          .mayDelete = false}}})
                      .has_value());

    auto cachedEvent = event();
    cachedEvent.utcStart = javelin::jmap::calendar::UtcInstant{.value = "2026-07-12T21:00:00Z"};
    cachedEvent.utcEnd = javelin::jmap::calendar::UtcInstant{.value = "2026-07-12T22:00:00Z"};
    const javelin::jmap::calendar::VisibleInterval interval{
        .start = {.value = "2026-06-29T00:00:00"},
        .end = {.value = "2026-08-10T00:00:00"},
    };
    const javelin::jmap::calendar::TimeZoneId zone{.value = "Pacific/Auckland"};
    REQUIRE_FALSE(calendars
                      .reconcileWindow({
                          .accountId = "a1",
                          .start = interval.start,
                          .end = interval.end,
                          .displayTimeZone = zone,
                          .queryState = "query-state",
                          .eventState = "event-state",
                          .events = {cachedEvent},
                          .occurrences = {{.accountId = "a1",
                                           .id = "event-1",
                                           .eventId = "event-1",
                                           .recurrenceId = std::nullopt,
                                           .localStart = cachedEvent.start,
                                           .localEnd = {.value = "2026-07-13T10:00:00"},
                                           .utcStart = cachedEvent.utcStart,
                                           .utcEnd = cachedEvent.utcEnd,
                                           .allDay = false}},
                      })
                      .has_value());

    auto updated = cachedEvent;
    updated.start = {.value = "2026-07-13T10:00:00"};
    FakeMethodTransport transport;
    transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
        .methodResponses =
            {{.name = "CalendarEvent/set",
              .arguments =
                  R"({"accountId":"a1","oldState":"event-state","newState":"event-state-2","created":{},"updated":{"event-1":null},"destroyed":[],"notCreated":{},"notUpdated":{},"notDestroyed":{}})",
              .callId = "calendar-event-set"},
             {.name = "CalendarEvent/get",
              .arguments =
                  R"({"accountId":"a1","state":"event-state-2","list":[{"@type":"Event","id":"event-1","uid":"uid-1","calendarIds":{"work":true},"title":"Updated","start":"2026-07-13T10:00:00","duration":"PT1H","timeZone":"Pacific/Auckland","showWithoutTime":false,"isDraft":false,"isOrigin":true,"utcStart":"2026-07-12T22:00:00Z","utcEnd":"2026-07-12T23:00:00Z"}],"notFound":[]})",
              .callId = "calendar-event-derived-timing-get"}},
        .createdIds = std::nullopt,
        .sessionState = "session-timing",
    });
    transport.beforeReturn = [&connection, &calendars, &interval, &zone]
    {
        const auto projected = calendars.findEvent("a1", "event-1");
        REQUIRE(std::holds_alternative<std::optional<javelin::jmap::calendar::CalendarEvent>>(
            projected));
        const auto& projectedEvent =
            std::get<std::optional<javelin::jmap::calendar::CalendarEvent>>(projected);
        REQUIRE(projectedEvent.has_value());
        CHECK(projectedEvent->start.value == "2026-07-13T10:00:00");
        CHECK_FALSE(projectedEvent->utcStart.has_value());
        CHECK_FALSE(projectedEvent->utcEnd.has_value());

        const auto snapshot = calendars.loadRangeSnapshot("a1", interval.start, interval.end, zone);
        REQUIRE(std::holds_alternative<javelin::jmap::cache::CalendarWindow>(snapshot));
        const auto& window = std::get<javelin::jmap::cache::CalendarWindow>(snapshot);
        REQUIRE(window.occurrences.size() == 1);
        CHECK(window.occurrences.front().localStart.value == "2026-07-13T10:00:00");
        CHECK_FALSE(window.occurrences.front().utcStart.has_value());
        CHECK_FALSE(window.occurrences.front().utcEnd.has_value());

        auto newerProjection = *projectedEvent;
        newerProjection.title = "Newer optimistic title";
        auto transactionResult = javelin::jmap::cache::DatabaseTransaction::begin(
            connection, QStringLiteral("Project newer calendar edit"));
        REQUIRE(
            std::holds_alternative<javelin::jmap::cache::DatabaseTransaction>(transactionResult));
        auto transaction =
            std::get<javelin::jmap::cache::DatabaseTransaction>(std::move(transactionResult));
        REQUIRE_FALSE(
            calendars.projectEvents(transaction, "a1", "event-state", {newerProjection}, {}, {})
                .has_value());
        REQUIRE_FALSE(transaction.commit().has_value());
    };

    javelin::jmap::calendar::CalendarCacheReader reader{connection};
    javelin::jmap::calendar::CalendarProtocolClient protocol{connection, transport};
    javelin::jmap::calendar::CalendarSyncEngine sync{connection, protocol};
    javelin::jmap::calendar::CalendarMutationEngine mutation{connection, protocol, sync, reader};
    const auto result =
        QCoro::waitFor(mutation.update({.sessionUrl = "https://example.test/.well-known/jmap",
                                        .loginEmail = "alice@example.test",
                                        .apiKey = "secret"},
                                       "a1",
                                       {.accountId = "a1",
                                        .event = updated,
                                        .base = cachedBase(connection, "a1", updated),
                                        .operationGroupId = std::nullopt,
                                        .ifInState = std::nullopt,
                                        .materialization = std::nullopt}));

    REQUIRE(std::holds_alternative<javelin::jmap::calendar::CommittedMutation>(result));
    CHECK_FALSE(std::get<javelin::jmap::calendar::CommittedMutation>(result)
                    .receipt.incompleteMaterialization);
    REQUIRE(transport.requests.size() == 1);
    REQUIRE(transport.requests.front().envelope.methodCalls.size() == 2);
    CHECK(transport.requests.front().envelope.methodCalls[0].name == "CalendarEvent/set");
    CHECK(transport.requests.front().envelope.methodCalls[1].name == "CalendarEvent/get");
    CHECK(transport.requests.front().envelope.methodCalls[1].arguments.find(R"("utcStart")") !=
          std::string::npos);
    CHECK(transport.requests.front().envelope.methodCalls[1].arguments.find(R"("utcEnd")") !=
          std::string::npos);

    const auto acceptedEvent = calendars.findEvent("a1", "event-1");
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::calendar::CalendarEvent>>(
        acceptedEvent));
    const auto& storedEvent =
        std::get<std::optional<javelin::jmap::calendar::CalendarEvent>>(acceptedEvent);
    REQUIRE(storedEvent.has_value());
    CHECK(storedEvent->title == "Newer optimistic title");
    REQUIRE(storedEvent->utcStart.has_value());
    REQUIRE(storedEvent->utcEnd.has_value());
    CHECK(storedEvent->utcStart->value == "2026-07-12T22:00:00Z");
    CHECK(storedEvent->utcEnd->value == "2026-07-12T23:00:00Z");

    const auto snapshot = calendars.loadRangeSnapshot("a1", interval.start, interval.end, zone);
    REQUIRE(std::holds_alternative<javelin::jmap::cache::CalendarWindow>(snapshot));
    const auto& window = std::get<javelin::jmap::cache::CalendarWindow>(snapshot);
    REQUIRE(window.occurrences.size() == 1);
    REQUIRE(window.occurrences.front().utcStart.has_value());
    REQUIRE(window.occurrences.front().utcEnd.has_value());
    CHECK(window.occurrences.front().utcStart->value == "2026-07-12T22:00:00Z");
    CHECK(window.occurrences.front().utcEnd->value == "2026-07-12T23:00:00Z");
    const auto state = calendars.stateToken("a1", "CalendarEvent");
    REQUIRE(std::holds_alternative<std::optional<std::string>>(state));
    CHECK(std::get<std::optional<std::string>>(state) ==
          std::optional<std::string>{"event-state-2"});

    auto secondUpdate = *storedEvent;
    secondUpdate.start = {.value = "2026-07-13T11:00:00"};
    transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
        .methodResponses =
            {{.name = "CalendarEvent/set",
              .arguments =
                  R"({"accountId":"a1","oldState":"event-state-2","newState":"event-state-3","created":{},"updated":{"event-1":null},"destroyed":[],"notCreated":{},"notUpdated":{},"notDestroyed":{}})",
              .callId = "calendar-event-set"},
             {.name = "CalendarEvent/get",
              .arguments =
                  R"({"accountId":"a1","state":"event-state-3","list":[{"@type":"Event","id":"event-1","uid":"uid-1","calendarIds":{"work":true},"title":"Newer optimistic title","start":"2026-07-13T11:00:00","duration":"PT1H","timeZone":"Pacific/Auckland","showWithoutTime":false,"isDraft":false,"isOrigin":true}],"notFound":[]})",
              .callId = "calendar-event-derived-timing-get"}},
        .createdIds = std::nullopt,
        .sessionState = "session-timing-missing-derived",
    });
    const auto incomplete =
        QCoro::waitFor(mutation.update({.sessionUrl = "https://example.test/.well-known/jmap",
                                        .loginEmail = "alice@example.test",
                                        .apiKey = "secret"},
                                       "a1",
                                       {.accountId = "a1",
                                        .event = secondUpdate,
                                        .base = cachedBase(connection, "a1", secondUpdate),
                                        .operationGroupId = std::nullopt,
                                        .ifInState = std::nullopt,
                                        .materialization = std::nullopt}));

    REQUIRE(std::holds_alternative<javelin::jmap::calendar::CommittedMutation>(incomplete));
    CHECK(std::get<javelin::jmap::calendar::CommittedMutation>(incomplete)
              .receipt.incompleteMaterialization);
    const auto incompleteEvent = calendars.findEvent("a1", "event-1");
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::calendar::CalendarEvent>>(
        incompleteEvent));
    const auto& storedIncompleteEvent =
        std::get<std::optional<javelin::jmap::calendar::CalendarEvent>>(incompleteEvent);
    REQUIRE(storedIncompleteEvent.has_value());
    CHECK(storedIncompleteEvent->start.value == "2026-07-13T11:00:00");
    CHECK_FALSE(storedIncompleteEvent->utcStart.has_value());
    CHECK_FALSE(storedIncompleteEvent->utcEnd.has_value());
    const auto incompleteSnapshot =
        calendars.loadRangeSnapshot("a1", interval.start, interval.end, zone);
    REQUIRE(std::holds_alternative<javelin::jmap::cache::CalendarWindow>(incompleteSnapshot));
    const auto& incompleteWindow =
        std::get<javelin::jmap::cache::CalendarWindow>(incompleteSnapshot);
    REQUIRE(incompleteWindow.occurrences.size() == 1);
    CHECK(incompleteWindow.occurrences.front().localStart.value == "2026-07-13T11:00:00");
    CHECK_FALSE(incompleteWindow.occurrences.front().utcStart.has_value());
    CHECK_FALSE(incompleteWindow.occurrences.front().utcEnd.has_value());
    const auto incompleteState = calendars.stateToken("a1", "CalendarEvent");
    REQUIRE(std::holds_alternative<std::optional<std::string>>(incompleteState));
    CHECK(std::get<std::optional<std::string>>(incompleteState) ==
          std::optional<std::string>{"event-state-3"});
}

TEST_CASE("moving a single event keeps exact windows readable after acceptance",
          "[jmap][calendar][service][mutation][timing]")
{
    ensureApplication();
    QTemporaryDir directory;
    REQUIRE(directory.isValid());
    auto opened = javelin::jmap::cache::DatabaseConnection::open(
        {.connectionName = QStringLiteral("calendar-move-window-advance"),
         .databasePath = directory.filePath(QStringLiteral("cache.sqlite3"))});
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(opened));
    auto connection = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));
    javelin::jmap::cache::SessionRepository sessions{connection};
    REQUIRE_FALSE(sessions.replace("a1", session()).has_value());

    javelin::jmap::cache::CalendarRepository calendars{connection};
    REQUIRE_FALSE(calendars
                      .replaceCalendars(
                          "a1", "calendar-state",
                          {javelin::jmap::calendar::Calendar{.accountId = "a1",
                                                             .id = "work",
                                                             .name = "Work",
                                                             .description = std::nullopt,
                                                             .color = std::nullopt,
                                                             .sortOrder = 0,
                                                             .isSubscribed = true,
                                                             .isVisible = true,
                                                             .isDefault = true,
                                                             .timeZone = std::nullopt,
                                                             .defaultAlertsWithTime = {},
                                                             .defaultAlertsWithoutTime = {},
                                                             .myRights = {.mayReadFreeBusy = true,
                                                                          .mayReadItems = true,
                                                                          .mayWriteAll = true,
                                                                          .mayWriteOwn = true,
                                                                          .mayUpdatePrivate = true,
                                                                          .mayRSVP = true,
                                                                          .mayShare = false,
                                                                          .mayDelete = false}}})
                      .has_value());

    auto cachedEvent = event();
    cachedEvent.start = {.value = "2026-11-23T09:00:00"};
    const javelin::jmap::calendar::Occurrence cachedOccurrence{
        .accountId = "a1",
        .id = "event-1",
        .eventId = "event-1",
        .recurrenceId = std::nullopt,
        .localStart = cachedEvent.start,
        .localEnd = {.value = "2026-11-23T10:00:00"},
        .utcStart = std::nullopt,
        .utcEnd = std::nullopt,
        .allDay = false};
    const javelin::jmap::calendar::TimeZoneId zone{.value = "Pacific/Auckland"};
    const javelin::jmap::calendar::TimeZoneId otherZone{.value = "Etc/UTC"};
    const javelin::jmap::calendar::VisibleInterval november{
        .start = {.value = "2026-10-26T00:00:00"},
        .end = {.value = "2026-12-07T00:00:00"},
    };
    const javelin::jmap::calendar::VisibleInterval december{
        .start = {.value = "2026-11-30T00:00:00"},
        .end = {.value = "2027-01-11T00:00:00"},
    };
    const auto storeWindow =
        [&calendars](const javelin::jmap::calendar::VisibleInterval& interval,
                     const javelin::jmap::calendar::TimeZoneId& displayZone,
                     std::vector<javelin::jmap::calendar::CalendarEvent> events,
                     std::vector<javelin::jmap::calendar::Occurrence> occurrences)
    {
        REQUIRE_FALSE(calendars
                          .reconcileWindow({
                              .accountId = "a1",
                              .start = interval.start,
                              .end = interval.end,
                              .displayTimeZone = displayZone,
                              .queryState = "query-state",
                              .eventState = "event-state",
                              .events = std::move(events),
                              .occurrences = std::move(occurrences),
                          })
                          .has_value());
    };
    storeWindow(december, zone, {}, {});
    storeWindow(november, otherZone, {cachedEvent}, {cachedOccurrence});
    storeWindow(november, zone, {cachedEvent}, {cachedOccurrence});

    auto moved = cachedEvent;
    moved.start = {.value = "2026-12-23T09:00:00"};
    FakeMethodTransport transport;
    transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
        .methodResponses =
            {{.name = "CalendarEvent/set",
              .arguments =
                  R"({"accountId":"a1","oldState":"event-state","newState":"event-state-2","created":{},"updated":{"event-1":null},"destroyed":[],"notCreated":{},"notUpdated":{},"notDestroyed":{}})",
              .callId = "calendar-event-set"},
             {.name = "CalendarEvent/get",
              .arguments =
                  R"({"accountId":"a1","state":"event-state-2","list":[{"@type":"Event","id":"event-1","uid":"uid-1","calendarIds":{"work":true},"title":"Updated","start":"2026-12-23T09:00:00","duration":"PT1H","timeZone":"Pacific/Auckland","showWithoutTime":false,"isDraft":false,"isOrigin":true,"utcStart":"2026-12-22T20:00:00Z","utcEnd":"2026-12-22T21:00:00Z"}],"notFound":[]})",
              .callId = "calendar-event-derived-timing-get"}},
        .createdIds = std::nullopt,
        .sessionState = "session-move",
    });
    bool checkedInFlightProjection = false;
    transport.beforeReturn = [&calendars, &november, &december, &zone, &checkedInFlightProjection]
    {
        // Before the server answers, the projection has already moved the event out of the
        // visible month and into the target month, and both windows remain readable.
        const auto visible =
            javelin::test::loadCurrentWindow(calendars, "a1", november.start, november.end, zone);
        REQUIRE(
            std::holds_alternative<std::optional<javelin::jmap::cache::CalendarWindow>>(visible));
        const auto& visibleWindow =
            std::get<std::optional<javelin::jmap::cache::CalendarWindow>>(visible);
        REQUIRE(visibleWindow.has_value());
        CHECK(visibleWindow->occurrences.empty());

        const auto target =
            javelin::test::loadCurrentWindow(calendars, "a1", december.start, december.end, zone);
        REQUIRE(
            std::holds_alternative<std::optional<javelin::jmap::cache::CalendarWindow>>(target));
        const auto& targetWindow =
            std::get<std::optional<javelin::jmap::cache::CalendarWindow>>(target);
        REQUIRE(targetWindow.has_value());
        REQUIRE(targetWindow->occurrences.size() == 1);
        CHECK(targetWindow->occurrences.front().localStart.value == "2026-12-23T09:00:00");
        checkedInFlightProjection = true;
    };

    javelin::jmap::calendar::CalendarCacheReader reader{connection};
    javelin::jmap::calendar::CalendarProtocolClient protocol{connection, transport};
    javelin::jmap::calendar::CalendarSyncEngine sync{connection, protocol};
    javelin::jmap::calendar::CalendarMutationEngine mutation{connection, protocol, sync, reader};
    const auto result =
        QCoro::waitFor(mutation.update({.sessionUrl = "https://example.test/.well-known/jmap",
                                        .loginEmail = "alice@example.test",
                                        .apiKey = "secret"},
                                       "a1",
                                       {.accountId = "a1",
                                        .event = moved,
                                        .base = cachedBase(connection, "a1", moved),
                                        .operationGroupId = std::nullopt,
                                        .ifInState = std::nullopt,
                                        .materialization = std::nullopt}));

    REQUIRE(std::holds_alternative<javelin::jmap::calendar::CommittedMutation>(result));
    CHECK_FALSE(std::get<javelin::jmap::calendar::CommittedMutation>(result)
                    .receipt.incompleteMaterialization);
    CHECK(checkedInFlightProjection);
    REQUIRE(transport.requests.size() == 1);
    const auto state = calendars.stateToken("a1", "CalendarEvent");
    REQUIRE(std::holds_alternative<std::optional<std::string>>(state));
    CHECK(std::get<std::optional<std::string>>(state) ==
          std::optional<std::string>{"event-state-2"});

    // The visible month the event left must stay readable rather than presenting as empty.
    const auto visible =
        javelin::test::loadCurrentWindow(calendars, "a1", november.start, november.end, zone);
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::cache::CalendarWindow>>(visible));
    const auto& visibleWindow =
        std::get<std::optional<javelin::jmap::cache::CalendarWindow>>(visible);
    REQUIRE(visibleWindow.has_value());
    CHECK(visibleWindow->eventState == "event-state-2");
    CHECK(visibleWindow->occurrences.empty());

    const auto target =
        javelin::test::loadCurrentWindow(calendars, "a1", december.start, december.end, zone);
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::cache::CalendarWindow>>(target));
    const auto& targetWindow =
        std::get<std::optional<javelin::jmap::cache::CalendarWindow>>(target);
    REQUIRE(targetWindow.has_value());
    REQUIRE(targetWindow->occurrences.size() == 1);
    CHECK(targetWindow->occurrences.front().localStart.value == "2026-12-23T09:00:00");
    REQUIRE(targetWindow->occurrences.front().utcStart.has_value());
    CHECK(targetWindow->occurrences.front().utcStart->value == "2026-12-22T20:00:00Z");

    // A window in another display time zone did not have its membership recomputed, so it must
    // remain stale until an authoritative refresh rather than advancing with old membership. It is
    // still presented as the best cached view while that refresh runs.
    const auto other = calendars.loadCachedWindow("a1", november.start, november.end, otherZone);
    REQUIRE(
        std::holds_alternative<std::optional<javelin::jmap::cache::CachedCalendarWindow>>(other));
    const auto& otherWindow =
        std::get<std::optional<javelin::jmap::cache::CachedCalendarWindow>>(other);
    REQUIRE(otherWindow.has_value());
    CHECK(otherWindow->freshness == javelin::jmap::cache::CalendarWindowFreshness::Stale);
    // Its state is cleared so that no later token can make the old membership look current.
    CHECK(otherWindow->window.eventState.empty());
}

TEST_CASE("creating a single event keeps exact windows readable after acceptance",
          "[jmap][calendar][service][mutation][timing]")
{
    ensureApplication();
    QTemporaryDir directory;
    REQUIRE(directory.isValid());
    auto opened = javelin::jmap::cache::DatabaseConnection::open(
        {.connectionName = QStringLiteral("calendar-create-window-advance"),
         .databasePath = directory.filePath(QStringLiteral("cache.sqlite3"))});
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(opened));
    auto connection = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));
    javelin::jmap::cache::SessionRepository sessions{connection};
    REQUIRE_FALSE(sessions.replace("a1", session()).has_value());

    javelin::jmap::cache::CalendarRepository calendars{connection};
    REQUIRE_FALSE(calendars
                      .replaceCalendars(
                          "a1", "calendar-state",
                          {javelin::jmap::calendar::Calendar{.accountId = "a1",
                                                             .id = "work",
                                                             .name = "Work",
                                                             .description = std::nullopt,
                                                             .color = std::nullopt,
                                                             .sortOrder = 0,
                                                             .isSubscribed = true,
                                                             .isVisible = true,
                                                             .isDefault = true,
                                                             .timeZone = std::nullopt,
                                                             .defaultAlertsWithTime = {},
                                                             .defaultAlertsWithoutTime = {},
                                                             .myRights = {.mayReadFreeBusy = true,
                                                                          .mayReadItems = true,
                                                                          .mayWriteAll = true,
                                                                          .mayWriteOwn = true,
                                                                          .mayUpdatePrivate = true,
                                                                          .mayRSVP = true,
                                                                          .mayShare = false,
                                                                          .mayDelete = false}}})
                      .has_value());

    const javelin::jmap::calendar::TimeZoneId zone{.value = "Pacific/Auckland"};
    const javelin::jmap::calendar::TimeZoneId otherZone{.value = "Etc/UTC"};
    const javelin::jmap::calendar::VisibleInterval november{
        .start = {.value = "2026-10-26T00:00:00"},
        .end = {.value = "2026-12-07T00:00:00"},
    };
    for (const auto& displayZone : {zone, otherZone})
        REQUIRE_FALSE(calendars
                          .reconcileWindow({
                              .accountId = "a1",
                              .start = november.start,
                              .end = november.end,
                              .displayTimeZone = displayZone,
                              .queryState = "query-state",
                              .eventState = "event-state",
                              .events = {},
                              .occurrences = {},
                          })
                          .has_value());

    FakeMethodTransport transport;
    transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
        .methodResponses =
            {{.name = "CalendarEvent/set",
              .arguments =
                  R"({"accountId":"a1","oldState":"event-state","newState":"event-state-2","created":{"event":{"id":"event-2"}},"updated":{},"destroyed":[],"notCreated":{},"notUpdated":{},"notDestroyed":{}})",
              .callId = "calendar-event-set"}},
        .createdIds = std::nullopt,
        .sessionState = "session-create"});
    javelin::jmap::calendar::CalendarCacheReader reader{connection};
    javelin::jmap::calendar::CalendarProtocolClient protocol{connection, transport};
    javelin::jmap::calendar::CalendarSyncEngine sync{connection, protocol};
    javelin::jmap::calendar::CalendarMutationEngine mutation{connection, protocol, sync, reader};

    auto single = event();
    single.id.clear();
    single.uid = "uid-single-create";
    single.start = {.value = "2026-11-23T09:00:00"};
    const auto created =
        QCoro::waitFor(mutation.create({.sessionUrl = "https://example.test/.well-known/jmap",
                                        .loginEmail = "alice@example.test",
                                        .apiKey = "secret"},
                                       "a1",
                                       {.accountId = "a1",
                                        .event = std::move(single),
                                        .operationGroupId = std::nullopt,
                                        .ifInState = std::nullopt,
                                        .materialization = std::nullopt}));

    REQUIRE(std::holds_alternative<javelin::jmap::calendar::CommittedMutation>(created));
    const auto& committed = std::get<javelin::jmap::calendar::CommittedMutation>(created);
    CHECK(committed.createdId == std::optional<std::string>{"event-2"});
    CHECK_FALSE(committed.receipt.incompleteMaterialization);
    CHECK(transport.requests.size() == 1);

    const auto visible =
        javelin::test::loadCurrentWindow(calendars, "a1", november.start, november.end, zone);
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::cache::CalendarWindow>>(visible));
    const auto& visibleWindow =
        std::get<std::optional<javelin::jmap::cache::CalendarWindow>>(visible);
    REQUIRE(visibleWindow.has_value());
    CHECK(visibleWindow->eventState == "event-state-2");
    REQUIRE(visibleWindow->occurrences.size() == 1);
    CHECK(visibleWindow->occurrences.front().eventId == "event-2");

    // Membership in another display time zone was not recomputed, so that window stays stale.
    const auto other = calendars.loadCachedWindow("a1", november.start, november.end, otherZone);
    REQUIRE(
        std::holds_alternative<std::optional<javelin::jmap::cache::CachedCalendarWindow>>(other));
    const auto& otherWindow =
        std::get<std::optional<javelin::jmap::cache::CachedCalendarWindow>>(other);
    REQUIRE(otherWindow.has_value());
    CHECK(otherWindow->freshness == javelin::jmap::cache::CalendarWindowFreshness::Stale);
}

TEST_CASE("calendar event changes rematerialize the visible range in its display timezone",
          "[jmap][calendar][service][requests][timezone]")
{
    ensureApplication();
    QTemporaryDir directory;
    REQUIRE(directory.isValid());
    auto opened = javelin::jmap::cache::DatabaseConnection::open(
        {.connectionName = QStringLiteral("calendar-service-combined-changes"),
         .databasePath = directory.filePath(QStringLiteral("cache.sqlite3"))});
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(opened));
    auto connection = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));
    javelin::jmap::cache::SessionRepository sessions{connection};
    REQUIRE_FALSE(sessions.replace("a1", session()).has_value());

    javelin::jmap::cache::CalendarRepository calendars{connection};
    REQUIRE_FALSE(calendars
                      .replaceCalendars(
                          "a1", "calendar-state-1",
                          {javelin::jmap::calendar::Calendar{.accountId = "a1",
                                                             .id = "work",
                                                             .name = "Work",
                                                             .description = std::nullopt,
                                                             .color = std::nullopt,
                                                             .sortOrder = 0,
                                                             .isSubscribed = true,
                                                             .isVisible = true,
                                                             .isDefault = true,
                                                             .timeZone = std::nullopt,
                                                             .defaultAlertsWithTime = {},
                                                             .defaultAlertsWithoutTime = {},
                                                             .myRights = {.mayReadFreeBusy = true,
                                                                          .mayReadItems = true,
                                                                          .mayWriteAll = true,
                                                                          .mayWriteOwn = true,
                                                                          .mayUpdatePrivate = true,
                                                                          .mayRSVP = true,
                                                                          .mayShare = false,
                                                                          .mayDelete = false}}})
                      .has_value());
    const javelin::jmap::calendar::VisibleInterval interval{
        .start = {.value = "2026-09-02T00:00:00"},
        .end = {.value = "2026-09-03T00:00:00"},
    };
    const javelin::jmap::calendar::TimeZoneId zone{.value = "Pacific/Auckland"};
    auto cachedEvent = event();
    cachedEvent.title = "Before push";
    cachedEvent.start = {.value = "2026-09-02T09:00:00"};
    REQUIRE_FALSE(
        calendars
            .reconcileWindow({.accountId = "a1",
                              .start = interval.start,
                              .end = interval.end,
                              .displayTimeZone = zone,
                              .queryState = "query-state-1",
                              .eventState = "event-state-1",
                              .events = {cachedEvent},
                              .occurrences = {{.accountId = "a1",
                                               .id = "event-1",
                                               .eventId = "event-1",
                                               .recurrenceId = std::nullopt,
                                               .localStart = cachedEvent.start,
                                               .localEnd = {.value = "2026-09-02T10:00:00"},
                                               .utcStart = std::nullopt,
                                               .utcEnd = std::nullopt,
                                               .allDay = false}}})
            .has_value());

    FakeMethodTransport transport;
    transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
        .methodResponses =
            {{.name = "Calendar/changes",
              .arguments =
                  R"({"accountId":"a1","oldState":"calendar-state-1","newState":"calendar-state-2","hasMoreChanges":false,"created":[],"updated":["work"],"destroyed":[]})",
              .callId = "calendar-changes"},
             {.name = "CalendarEvent/changes",
              .arguments =
                  R"({"accountId":"a1","oldState":"event-state-1","newState":"event-state-2","hasMoreChanges":false,"created":[],"updated":["event-1"],"destroyed":[]})",
              .callId = "calendar-event-changes"}},
        .createdIds = std::nullopt,
        .sessionState = "session-2"});
    transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
        .methodResponses =
            {{.name = "Calendar/get",
              .arguments =
                  R"({"accountId":"a1","state":"calendar-state-2","list":[{"id":"work","name":"Renamed remotely","isSubscribed":true,"isVisible":true,"isDefault":true,"myRights":{"mayReadFreeBusy":true,"mayReadItems":true,"mayWriteAll":true,"mayWriteOwn":true,"mayUpdatePrivate":true,"mayRSVP":true,"mayShare":false,"mayDelete":false}}],"notFound":[]})",
              .callId = "calendar-get"},
             {.name = "CalendarEvent/query",
              .arguments =
                  R"({"accountId":"a1","queryState":"query-state-2","canCalculateChanges":false,"position":0,"ids":["event-1"],"total":1})",
              .callId = "calendar-event-query"},
             {.name = "CalendarEvent/query",
              .arguments =
                  R"({"accountId":"a1","queryState":"base-query-state-2","canCalculateChanges":false,"position":0,"ids":["event-1"],"total":1})",
              .callId = "calendar-base-event-query"}},
        .createdIds = std::nullopt,
        .sessionState = "session-3"});
    transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
        .methodResponses =
            {{.name = "CalendarEvent/get",
              .arguments =
                  R"({"accountId":"a1","state":"event-state-2","list":[{"@type":"Event","id":"event-1","uid":"uid-1","calendarIds":{"work":true},"title":"Changed remotely","start":"2026-09-01T08:30:00","duration":"PT1H","timeZone":"America/Los_Angeles","showWithoutTime":false,"isDraft":false,"isOrigin":true,"utcStart":"2026-09-01T15:30:00Z","utcEnd":"2026-09-01T16:30:00Z"}],"notFound":[]})",
              .callId = "calendar-event-get"}},
        .createdIds = std::nullopt,
        .sessionState = "session-4"});
    transport.results.push_back(
        javelin::test::withCalendarEventTimings(javelin::jmap::api::ResponseEnvelope{
            .methodResponses =
                {{.name = "CalendarEvent/get",
                  .arguments =
                      R"({"accountId":"a1","state":"event-state-2","list":[{"@type":"Event","id":"event-1","uid":"uid-1","calendarIds":{"work":true},"title":"Changed remotely","start":"2026-09-01T08:30:00","duration":"PT1H","timeZone":"America/Los_Angeles","showWithoutTime":false,"isDraft":false,"isOrigin":true,"utcStart":"2026-09-01T15:30:00Z","utcEnd":"2026-09-01T16:30:00Z"}],"notFound":[]})",
                  .callId = "calendar-base-event-get"}},
            .createdIds = std::nullopt,
            .sessionState = "session-5"}));

    javelin::jmap::calendar::CalendarProtocolClient protocol{connection, transport};
    javelin::jmap::calendar::CalendarSyncEngine sync{connection, protocol};
    const auto result =
        QCoro::waitFor(sync.refreshChanged({.sessionUrl = "https://example.test/.well-known/jmap",
                                            .loginEmail = "alice@example.test",
                                            .apiKey = "secret"},
                                           "a1", interval, zone));

    REQUIRE(std::holds_alternative<javelin::jmap::calendar::RefreshedRange>(result));
    CHECK(std::get<javelin::jmap::calendar::RefreshedRange>(result).accountCount == 1);
    REQUIRE(transport.requests.size() == 4);
    REQUIRE(transport.requests[0].envelope.methodCalls.size() == 2);
    CHECK(transport.requests[0].envelope.methodCalls[0].name == "Calendar/changes");
    CHECK(transport.requests[0].envelope.methodCalls[1].name == "CalendarEvent/changes");
    REQUIRE(transport.requests[1].envelope.methodCalls.size() == 3);
    CHECK(transport.requests[1].envelope.methodCalls[0].name == "Calendar/get");
    CHECK(transport.requests[1].envelope.methodCalls[1].name == "CalendarEvent/query");
    CHECK(transport.requests[1].envelope.methodCalls[2].name == "CalendarEvent/query");
    // JMAP Calendars forbids requesting recurrenceOverrides together with utcStart/utcEnd.
    const auto requestsProperty =
        [](const javelin::jmap::api::MethodInvocation& call, const std::string_view property)
    { return call.arguments.find("\"" + std::string{property} + "\"") != std::string::npos; };
    REQUIRE(transport.requests[2].envelope.methodCalls.size() == 1);
    const auto& expandedGet = transport.requests[2].envelope.methodCalls.front();
    CHECK(expandedGet.name == "CalendarEvent/get");
    CHECK(requestsProperty(expandedGet, "utcStart"));
    CHECK_FALSE(requestsProperty(expandedGet, "recurrenceOverrides"));
    REQUIRE(transport.requests[3].envelope.methodCalls.size() == 2);
    const auto& baseGet = transport.requests[3].envelope.methodCalls[0];
    CHECK(baseGet.name == "CalendarEvent/get");
    CHECK(baseGet.callId == "calendar-base-event-get");
    // Base events are read with every stored property, which excludes the computed UTC times.
    CHECK_FALSE(requestsProperty(baseGet, "properties"));
    const auto& baseTimingGet = transport.requests[3].envelope.methodCalls[1];
    CHECK(baseTimingGet.name == "CalendarEvent/get");
    CHECK(baseTimingGet.callId == "calendar-base-event-get-timing");
    CHECK(baseTimingGet.arguments.find(R"("properties":["id","utcStart","utcEnd"])") !=
          std::string::npos);
    CHECK(baseTimingGet.arguments.find(R"("ids":["event-1"])") != std::string::npos);

    const auto listed = calendars.listCalendars("a1");
    REQUIRE(std::holds_alternative<std::vector<javelin::jmap::calendar::Calendar>>(listed));
    REQUIRE(std::get<std::vector<javelin::jmap::calendar::Calendar>>(listed).size() == 1);
    CHECK(std::get<std::vector<javelin::jmap::calendar::Calendar>>(listed).front().name ==
          "Renamed remotely");
    const auto window =
        javelin::test::loadCurrentWindow(calendars, "a1", interval.start, interval.end, zone);
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::cache::CalendarWindow>>(window));
    const auto& cached = std::get<std::optional<javelin::jmap::cache::CalendarWindow>>(window);
    REQUIRE(cached.has_value());
    REQUIRE(cached->events.size() == 1);
    CHECK(cached->events.front().title == "Changed remotely");
    REQUIRE(cached->events.front().utcEnd.has_value());
    CHECK(cached->events.front().utcEnd->value == "2026-09-01T16:30:00Z");
    REQUIRE(cached->occurrences.size() == 1);
    CHECK(cached->occurrences.front().localStart.value == "2026-09-01T08:30:00");
    REQUIRE(cached->occurrences.front().utcStart.has_value());
    CHECK(cached->occurrences.front().utcStart->value == "2026-09-01T15:30:00Z");
}

TEST_CASE("calendar event state mismatch refreshes rebases and retries",
          "[jmap][calendar][service][state-mismatch]")
{
    ensureApplication();
    QTemporaryDir directory;
    REQUIRE(directory.isValid());
    auto opened = javelin::jmap::cache::DatabaseConnection::open(
        {.connectionName = QStringLiteral("calendar-state-mismatch-recovery"),
         .databasePath = directory.filePath(QStringLiteral("cache.sqlite3"))});
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(opened));
    auto connection = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));
    javelin::jmap::cache::SessionRepository sessions{connection};
    REQUIRE_FALSE(sessions.replace("a1", session()).has_value());

    javelin::jmap::cache::CalendarRepository calendars{connection};
    const javelin::jmap::calendar::Calendar work{
        .accountId = "a1",
        .id = "work",
        .name = "Work",
        .description = std::nullopt,
        .color = std::nullopt,
        .sortOrder = 0,
        .isSubscribed = true,
        .isVisible = true,
        .isDefault = true,
        .timeZone = std::nullopt,
        .defaultAlertsWithTime = {},
        .defaultAlertsWithoutTime = {},
        .myRights = {.mayReadFreeBusy = true,
                     .mayReadItems = true,
                     .mayWriteAll = true,
                     .mayWriteOwn = true,
                     .mayUpdatePrivate = true,
                     .mayRSVP = true,
                     .mayShare = false,
                     .mayDelete = false},
    };
    REQUIRE_FALSE(calendars.replaceCalendars("a1", "calendar-state-1", {work}).has_value());
    auto original = event();
    original.title = "Original title";
    original.useDefaultAlerts = false;
    REQUIRE_FALSE(
        calendars
            .reconcileWindow({.accountId = "a1",
                              .start = {.value = "2026-06-29T00:00:00"},
                              .end = {.value = "2026-08-10T00:00:00"},
                              .displayTimeZone = {.value = "Pacific/Auckland"},
                              .queryState = "query-state-1",
                              .eventState = "event-state-1",
                              .events = {original},
                              .occurrences = {{.accountId = "a1",
                                               .id = "event-1",
                                               .eventId = "event-1",
                                               .recurrenceId = std::nullopt,
                                               .localStart = original.start,
                                               .localEnd = {.value = "2026-07-13T10:00:00"},
                                               .utcStart = std::nullopt,
                                               .utcEnd = std::nullopt,
                                               .allDay = false}}})
            .has_value());

    FakeMethodTransport transport;
    transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
        .methodResponses =
            {{.name = "error",
              .arguments =
                  R"({"type":"stateMismatch","description":"Calendar events changed on the server."})",
              .callId = "calendar-event-set"}},
        .createdIds = std::nullopt,
        .sessionState = "session-mismatch"});
    // The edit stays projected while it is retried, so the refresh reads the whole visible range
    // rather than trusting CalendarEvent/changes over a cache that shows the projection.
    transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
        .methodResponses =
            {{.name = "Calendar/get",
              .arguments =
                  R"({"accountId":"a1","state":"calendar-state-1","list":[{"id":"work","name":"Work","isSubscribed":true,"isVisible":true,"isDefault":true,"myRights":{"mayReadFreeBusy":true,"mayReadItems":true,"mayWriteAll":true,"mayWriteOwn":true,"mayUpdatePrivate":true,"mayRSVP":true,"mayShare":false,"mayDelete":false}}],"notFound":[]})",
              .callId = "calendar-get"},
             {.name = "CalendarEvent/query",
              .arguments =
                  R"({"accountId":"a1","queryState":"query-state-2","canCalculateChanges":false,"position":0,"ids":["event-1"],"total":1})",
              .callId = "calendar-event-query"},
             {.name = "CalendarEvent/query",
              .arguments =
                  R"({"accountId":"a1","queryState":"base-query-state-2","canCalculateChanges":false,"position":0,"ids":["event-1"],"total":1})",
              .callId = "calendar-base-event-query"}},
        .createdIds = std::nullopt,
        .sessionState = "session-refresh-query"});
    transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
        .methodResponses =
            {{.name = "CalendarEvent/get",
              .arguments =
                  R"({"accountId":"a1","state":"event-state-2","list":[{"@type":"Event","id":"event-1","uid":"uid-1","calendarIds":{"work":true},"title":"Remote title","start":"2026-07-13T09:00:00","duration":"PT1H","timeZone":"Pacific/Auckland","showWithoutTime":false,"isDraft":false,"isOrigin":true,"useDefaultAlerts":false}],"notFound":[]})",
              .callId = "calendar-event-get"}},
        .createdIds = std::nullopt,
        .sessionState = "session-refresh-expanded-get"});
    transport.results.push_back(
        javelin::test::withCalendarEventTimings(javelin::jmap::api::ResponseEnvelope{
            .methodResponses =
                {{.name = "CalendarEvent/get",
                  .arguments =
                      R"({"accountId":"a1","state":"event-state-2","list":[{"@type":"Event","id":"event-1","uid":"uid-1","calendarIds":{"work":true},"title":"Remote title","start":"2026-07-13T09:00:00","duration":"PT1H","timeZone":"Pacific/Auckland","showWithoutTime":false,"isDraft":false,"isOrigin":true,"useDefaultAlerts":false}],"notFound":[]})",
                  .callId = "calendar-base-event-get"}},
            .createdIds = std::nullopt,
            .sessionState = "session-refresh-base-get"}));
    transport.results.push_back(
        javelin::test::withCalendarEventTimings(javelin::jmap::api::ResponseEnvelope{
            .methodResponses =
                {{.name = "CalendarEvent/get",
                  .arguments =
                      R"({"accountId":"a1","state":"event-state-2","list":[{"@type":"Event","id":"event-1","uid":"uid-1","calendarIds":{"work":true},"title":"Remote title","start":"2026-07-13T09:00:00","duration":"PT1H","timeZone":"Pacific/Auckland","showWithoutTime":false,"isDraft":false,"isOrigin":true,"useDefaultAlerts":false}],"notFound":[]})",
                  .callId = "calendar-history-get"}},
            .createdIds = std::nullopt,
            .sessionState = "session-confirmed-base"}));
    transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
        .methodResponses =
            {{.name = "CalendarEvent/set",
              .arguments =
                  R"({"accountId":"a1","oldState":"event-state-2","newState":"event-state-3","created":{},"updated":{"event-1":null},"destroyed":[],"notCreated":{},"notUpdated":{},"notDestroyed":{}})",
              .callId = "calendar-event-set"}},
        .createdIds = std::nullopt,
        .sessionState = "session-retry"});

    javelin::jmap::calendar::CalendarCacheReader reader{connection};
    javelin::jmap::calendar::CalendarProtocolClient protocol{connection, transport};
    javelin::jmap::calendar::CalendarSyncEngine sync{connection, protocol};
    javelin::jmap::calendar::CalendarMutationEngine mutation{connection, protocol, sync, reader};
    auto requested = original;
    requested.useDefaultAlerts = true;
    std::size_t projectionNotifications = 0;
    const auto result =
        QCoro::waitFor(mutation.update({.sessionUrl = "https://example.test/.well-known/jmap",
                                        .loginEmail = "alice@example.test",
                                        .apiKey = "secret"},
                                       "a1",
                                       {.accountId = "a1",
                                        .event = requested,
                                        .base = cachedBase(connection, "a1", requested),
                                        .operationGroupId = std::nullopt,
                                        .ifInState = std::nullopt,
                                        .materialization = std::nullopt},
                                       [&projectionNotifications] { ++projectionNotifications; }));

    REQUIRE(std::holds_alternative<javelin::jmap::calendar::CommittedMutation>(result));
    REQUIRE(transport.requests.size() == 6);
    CHECK(transport.requests[0].envelope.methodCalls.front().arguments.find(
              R"("ifInState":"event-state-1")") != std::string::npos);
    REQUIRE(transport.requests[1].envelope.methodCalls.size() == 3);
    CHECK(transport.requests[1].envelope.methodCalls[0].name == "Calendar/get");
    CHECK(transport.requests[1].envelope.methodCalls[1].name == "CalendarEvent/query");
    CHECK(transport.requests[1].envelope.methodCalls[2].name == "CalendarEvent/query");
    CHECK(transport.requests[2].envelope.methodCalls.front().name == "CalendarEvent/get");
    CHECK(transport.requests[3].envelope.methodCalls.front().name == "CalendarEvent/get");
    CHECK(transport.requests[4].envelope.methodCalls.front().callId == "calendar-history-get");
    const auto& retryArguments = transport.requests[5].envelope.methodCalls.front().arguments;
    CHECK(retryArguments.find(R"("ifInState":"event-state-2")") != std::string::npos);
    CHECK(retryArguments.find(R"("useDefaultAlerts":true)") != std::string::npos);
    CHECK(retryArguments.find("Remote title") == std::string::npos);

    const auto cached = calendars.findEvent("a1", "event-1");
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::calendar::CalendarEvent>>(cached));
    REQUIRE(std::get<std::optional<javelin::jmap::calendar::CalendarEvent>>(cached).has_value());
    CHECK(std::get<std::optional<javelin::jmap::calendar::CalendarEvent>>(cached)->title ==
          "Remote title");
    CHECK(
        std::get<std::optional<javelin::jmap::calendar::CalendarEvent>>(cached)->useDefaultAlerts);
    const auto state = calendars.stateToken("a1", "CalendarEvent");
    REQUIRE(std::holds_alternative<std::optional<std::string>>(state));
    CHECK(std::get<std::optional<std::string>>(state) ==
          std::optional<std::string>{"event-state-3"});
    javelin::jmap::calendar::CalendarMutationJournal journal{connection, calendars};
    const auto active = journal.listActive("a1");
    REQUIRE(std::holds_alternative<std::vector<javelin::jmap::calendar::CalendarMutationRecord>>(
        active));
    CHECK(std::get<std::vector<javelin::jmap::calendar::CalendarMutationRecord>>(active).empty());
    const auto records = journal.listForEvent("a1", "event-1");
    REQUIRE(std::holds_alternative<std::vector<javelin::jmap::calendar::CalendarMutationRecord>>(
        records));
    CHECK(std::ranges::none_of(
        std::get<std::vector<javelin::jmap::calendar::CalendarMutationRecord>>(records),
        [](const auto& record)
        { return record.status == javelin::jmap::sync::MutationStatus::Unknown; }));
    CHECK(projectionNotifications >= 2);
}

TEST_CASE("calendar event edits stay projected across repeated state mismatches",
          "[jmap][calendar][service][state-mismatch]")
{
    ensureApplication();
    QTemporaryDir directory;
    REQUIRE(directory.isValid());
    auto opened = javelin::jmap::cache::DatabaseConnection::open(
        {.connectionName = QStringLiteral("calendar-repeated-state-mismatch"),
         .databasePath = directory.filePath(QStringLiteral("cache.sqlite3"))});
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(opened));
    auto connection = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));
    javelin::jmap::cache::SessionRepository sessions{connection};
    REQUIRE_FALSE(sessions.replace("a1", session()).has_value());

    javelin::jmap::cache::CalendarRepository calendars{connection};
    const javelin::jmap::calendar::Calendar work{
        .accountId = "a1",
        .id = "work",
        .name = "Work",
        .description = std::nullopt,
        .color = std::nullopt,
        .sortOrder = 0,
        .isSubscribed = true,
        .isVisible = true,
        .isDefault = true,
        .timeZone = std::nullopt,
        .defaultAlertsWithTime = {},
        .defaultAlertsWithoutTime = {},
        .myRights = {.mayReadFreeBusy = true,
                     .mayReadItems = true,
                     .mayWriteAll = true,
                     .mayWriteOwn = true,
                     .mayUpdatePrivate = true,
                     .mayRSVP = true,
                     .mayShare = false,
                     .mayDelete = false},
    };
    REQUIRE_FALSE(calendars.replaceCalendars("a1", "calendar-state-1", {work}).has_value());
    auto original = event();
    original.title = "Original title";
    original.useDefaultAlerts = false;
    REQUIRE_FALSE(
        calendars
            .reconcileWindow({.accountId = "a1",
                              .start = {.value = "2026-06-29T00:00:00"},
                              .end = {.value = "2026-08-10T00:00:00"},
                              .displayTimeZone = {.value = "Pacific/Auckland"},
                              .queryState = "query-state-1",
                              .eventState = "event-state-1",
                              .events = {original},
                              .occurrences = {{.accountId = "a1",
                                               .id = "event-1",
                                               .eventId = "event-1",
                                               .recurrenceId = std::nullopt,
                                               .localStart = original.start,
                                               .localEnd = {.value = "2026-07-13T10:00:00"},
                                               .utcStart = std::nullopt,
                                               .utcEnd = std::nullopt,
                                               .allDay = false}}})
            .has_value());

    // A server whose event changes remotely before each of the first two writes.
    int serverVersion = 1;
    int setAttempts = 0;
    std::vector<std::string> ifInStates;
    std::vector<int> observedTokens;
    const auto serverState = [&serverVersion]
    { return QStringLiteral("event-state-%1").arg(serverVersion); };
    const auto serverEvent = [&serverVersion]
    {
        return QJsonObject{
            {QStringLiteral("@type"), QStringLiteral("Event")},
            {QStringLiteral("id"), QStringLiteral("event-1")},
            {QStringLiteral("uid"), QStringLiteral("uid-1")},
            {QStringLiteral("calendarIds"), QJsonObject{{QStringLiteral("work"), true}}},
            {QStringLiteral("title"), QStringLiteral("Remote title %1").arg(serverVersion)},
            {QStringLiteral("start"), QStringLiteral("2026-07-13T09:00:00")},
            {QStringLiteral("duration"), QStringLiteral("PT1H")},
            {QStringLiteral("timeZone"), QStringLiteral("Pacific/Auckland")},
            {QStringLiteral("showWithoutTime"), false},
            {QStringLiteral("isDraft"), false},
            {QStringLiteral("isOrigin"), true},
            {QStringLiteral("useDefaultAlerts"), false},
        };
    };
    const auto json = [](const QJsonObject& object)
    { return QJsonDocument{object}.toJson(QJsonDocument::Compact).toStdString(); };
    const auto argument = [](const std::string& arguments, const QString& key)
    {
        return QJsonDocument::fromJson(QByteArray::fromStdString(arguments))
            .object()
            .value(key)
            .toString();
    };
    const auto tokenNumber = [](const std::optional<std::string>& token)
    {
        constexpr std::string_view prefix = "event-state-";
        return token && token->starts_with(prefix) ? std::stoi(token->substr(prefix.size())) : 0;
    };

    FakeMethodTransport transport;
    transport.respond = [&](const javelin::jmap::api::JmapMethodRequest& request)
        -> javelin::jmap::api::JmapMethodTransportResult
    {
        // Every server round trip happens after the edit was projected; it stays visible.
        const auto cached = calendars.findEvent("a1", "event-1");
        REQUIRE(
            std::holds_alternative<std::optional<javelin::jmap::calendar::CalendarEvent>>(cached));
        const auto& cachedEvent =
            std::get<std::optional<javelin::jmap::calendar::CalendarEvent>>(cached);
        REQUIRE(cachedEvent.has_value());
        CHECK(cachedEvent->useDefaultAlerts);
        const auto token = calendars.stateToken("a1", "CalendarEvent");
        REQUIRE(std::holds_alternative<std::optional<std::string>>(token));
        observedTokens.push_back(tokenNumber(std::get<std::optional<std::string>>(token)));

        javelin::jmap::api::ResponseEnvelope envelope{
            .methodResponses = {}, .createdIds = std::nullopt, .sessionState = "session-1"};
        for (const auto& call : request.envelope.methodCalls)
        {
            QJsonObject response{{QStringLiteral("accountId"), QStringLiteral("a1")}};
            std::string name = call.name;
            if (call.name == "CalendarEvent/set")
            {
                ifInStates.push_back(
                    argument(call.arguments, QStringLiteral("ifInState")).toStdString());
                if (setAttempts++ < 2)
                {
                    ++serverVersion;
                    name = "error";
                    response = {{QStringLiteral("type"), QStringLiteral("stateMismatch")}};
                }
                else
                {
                    response.insert(QStringLiteral("oldState"), serverState());
                    ++serverVersion;
                    response.insert(QStringLiteral("newState"), serverState());
                    response.insert(QStringLiteral("updated"),
                                    QJsonObject{{QStringLiteral("event-1"), QJsonValue{}}});
                    for (const auto* key : {"created", "notCreated", "notUpdated", "notDestroyed"})
                        response.insert(QString::fromLatin1(key), QJsonObject{});
                    response.insert(QStringLiteral("destroyed"), QJsonArray{});
                }
            }
            else if (call.name == "Calendar/changes")
            {
                response.insert(QStringLiteral("oldState"), QStringLiteral("calendar-state-1"));
                response.insert(QStringLiteral("newState"), QStringLiteral("calendar-state-1"));
                response.insert(QStringLiteral("hasMoreChanges"), false);
                for (const auto* key : {"created", "updated", "destroyed"})
                    response.insert(QString::fromLatin1(key), QJsonArray{});
            }
            else if (call.name == "CalendarEvent/changes")
            {
                const auto since = argument(call.arguments, QStringLiteral("sinceState"));
                response.insert(QStringLiteral("oldState"), since);
                response.insert(QStringLiteral("newState"), serverState());
                response.insert(QStringLiteral("hasMoreChanges"), false);
                response.insert(QStringLiteral("created"), QJsonArray{});
                response.insert(QStringLiteral("updated"),
                                since == serverState() ? QJsonArray{}
                                                       : QJsonArray{QStringLiteral("event-1")});
                response.insert(QStringLiteral("destroyed"), QJsonArray{});
            }
            else if (call.name == "Calendar/get")
            {
                response =
                    QJsonDocument::fromJson(
                        R"({"accountId":"a1","state":"calendar-state-1","list":[{"id":"work","name":"Work","isSubscribed":true,"isVisible":true,"isDefault":true,"myRights":{"mayReadFreeBusy":true,"mayReadItems":true,"mayWriteAll":true,"mayWriteOwn":true,"mayUpdatePrivate":true,"mayRSVP":true,"mayShare":false,"mayDelete":false}}],"notFound":[]})")
                        .object();
            }
            else if (call.name == "CalendarEvent/query")
            {
                response.insert(QStringLiteral("queryState"),
                                QString{QStringLiteral("query-") + serverState()});
                response.insert(QStringLiteral("canCalculateChanges"), false);
                response.insert(QStringLiteral("position"), 0);
                response.insert(QStringLiteral("ids"), QJsonArray{QStringLiteral("event-1")});
                response.insert(QStringLiteral("total"), 1);
            }
            else if (call.name == "CalendarEvent/get")
            {
                response.insert(QStringLiteral("state"), serverState());
                const bool timing = call.callId.ends_with("-timing");
                response.insert(QStringLiteral("list"),
                                QJsonArray{timing ? QJsonObject{{QStringLiteral("id"),
                                                                 QStringLiteral("event-1")}}
                                                  : serverEvent()});
                response.insert(QStringLiteral("notFound"), QJsonArray{});
            }
            else
                FAIL("Unexpected method " << call.name);
            envelope.methodResponses.push_back(
                {.name = std::move(name), .arguments = json(response), .callId = call.callId});
        }
        return envelope;
    };

    javelin::jmap::calendar::CalendarCacheReader reader{connection};
    javelin::jmap::calendar::CalendarProtocolClient protocol{connection, transport};
    javelin::jmap::calendar::CalendarSyncEngine sync{connection, protocol};
    javelin::jmap::calendar::CalendarMutationEngine mutation{connection, protocol, sync, reader};
    auto requested = original;
    requested.useDefaultAlerts = true;
    const auto result =
        QCoro::waitFor(mutation.update({.sessionUrl = "https://example.test/.well-known/jmap",
                                        .loginEmail = "alice@example.test",
                                        .apiKey = "secret"},
                                       "a1",
                                       {.accountId = "a1",
                                        .event = requested,
                                        .base = cachedBase(connection, "a1", requested),
                                        .operationGroupId = std::nullopt,
                                        .ifInState = std::nullopt,
                                        .materialization = std::nullopt},
                                       {}));

    REQUIRE(std::holds_alternative<javelin::jmap::calendar::CommittedMutation>(result));
    CHECK(setAttempts == 3);
    CHECK(ifInStates ==
          std::vector<std::string>{"event-state-1", "event-state-2", "event-state-3"});
    // The cached state token only ever moves forward.
    CHECK(std::ranges::is_sorted(observedTokens));

    const auto cached = calendars.findEvent("a1", "event-1");
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::calendar::CalendarEvent>>(cached));
    const auto& cachedEvent =
        std::get<std::optional<javelin::jmap::calendar::CalendarEvent>>(cached);
    REQUIRE(cachedEvent.has_value());
    CHECK(cachedEvent->title == "Remote title 3");
    CHECK(cachedEvent->useDefaultAlerts);
    const auto state = calendars.stateToken("a1", "CalendarEvent");
    REQUIRE(std::holds_alternative<std::optional<std::string>>(state));
    CHECK(std::get<std::optional<std::string>>(state) ==
          std::optional<std::string>{"event-state-4"});
    javelin::jmap::calendar::CalendarMutationJournal journal{connection, calendars};
    const auto active = journal.listActive("a1");
    REQUIRE(std::holds_alternative<std::vector<javelin::jmap::calendar::CalendarMutationRecord>>(
        active));
    CHECK(std::get<std::vector<javelin::jmap::calendar::CalendarMutationRecord>>(active).empty());
}

TEST_CASE("calendar mutation materialization never drops an unmappable cached event",
          "[jmap][calendar][service]")
{
    ensureApplication();
    QTemporaryDir directory;
    REQUIRE(directory.isValid());
    auto opened = javelin::jmap::cache::DatabaseConnection::open(
        {.connectionName = QStringLiteral("calendar-mutation-materialization"),
         .databasePath = directory.filePath(QStringLiteral("cache.sqlite3"))});
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(opened));
    auto connection = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));
    javelin::jmap::cache::SessionRepository sessions{connection};
    REQUIRE_FALSE(sessions.replace("a1", session()).has_value());

    javelin::jmap::cache::CalendarRepository calendars{connection};
    const javelin::jmap::calendar::Calendar work{
        .accountId = "a1",
        .id = "work",
        .name = "Work",
        .description = std::nullopt,
        .color = std::nullopt,
        .sortOrder = 0,
        .isSubscribed = true,
        .isVisible = true,
        .isDefault = true,
        .timeZone = std::nullopt,
        .defaultAlertsWithTime = {},
        .defaultAlertsWithoutTime = {},
        .myRights = {.mayReadFreeBusy = true,
                     .mayReadItems = true,
                     .mayWriteAll = true,
                     .mayWriteOwn = true,
                     .mayUpdatePrivate = true,
                     .mayRSVP = true,
                     .mayShare = false,
                     .mayDelete = false},
    };
    REQUIRE_FALSE(calendars.replaceCalendars("a1", "calendar-state", {work}).has_value());
    auto first = event();
    first.title = "First";
    auto second = event();
    second.id = "event-2";
    second.uid = "uid-2";
    second.title = "Second";
    second.start = {.value = "2026-07-13T11:00:00"};
    const javelin::jmap::calendar::VisibleInterval interval{
        .start = {.value = "2026-06-29T00:00:00"},
        .end = {.value = "2026-08-10T00:00:00"},
    };
    const javelin::jmap::calendar::TimeZoneId zone{.value = "Pacific/Auckland"};
    REQUIRE_FALSE(calendars
                      .reconcileWindow({
                          .accountId = "a1",
                          .start = interval.start,
                          .end = interval.end,
                          .displayTimeZone = zone,
                          .queryState = "query-state",
                          .eventState = "event-state",
                          .events = {first, second},
                          .occurrences =
                              {
                                  {.accountId = "a1",
                                   .id = "event-1",
                                   .eventId = "event-1",
                                   .recurrenceId = std::nullopt,
                                   .localStart = first.start,
                                   .localEnd = {.value = "2026-07-13T10:00:00"},
                                   .utcStart = std::nullopt,
                                   .utcEnd = std::nullopt,
                                   .allDay = false},
                                  {.accountId = "a1",
                                   .id = "event-2",
                                   .eventId = "event-2",
                                   .recurrenceId = std::nullopt,
                                   .localStart = second.start,
                                   .localEnd = {.value = "2026-07-13T12:00:00"},
                                   .utcStart = std::nullopt,
                                   .utcEnd = std::nullopt,
                                   .allDay = false},
                              },
                      })
                      .has_value());

    FakeMethodTransport transport;
    transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
        .methodResponses =
            {{.name = "CalendarEvent/set",
              .arguments =
                  R"({"accountId":"a1","oldState":"event-state","newState":"event-state-2","created":{},"updated":{"event-1":null},"destroyed":[],"notCreated":{},"notUpdated":{},"notDestroyed":{}})",
              .callId = "calendar-event-set"},
             {.name = "CalendarEvent/query",
              .arguments =
                  R"({"accountId":"a1","queryState":"query-state-2","canCalculateChanges":false,"position":0,"ids":["event-1","ghost"],"total":2})",
              .callId = "calendar-event-materialization-query"},
             {.name = "CalendarEvent/get",
              .arguments =
                  R"({"accountId":"a1","state":"event-state-2","list":[{"@type":"Event","id":"event-1","uid":"uid-1","calendarIds":{"work":true},"title":"First updated","start":"2026-07-13T09:00:00","duration":"PT1H","timeZone":"Pacific/Auckland","showWithoutTime":false,"isDraft":false,"isOrigin":true},{"@type":"Event","id":"ghost","uid":"ghost-uid","calendarIds":{"work":true},"title":"Ghost","start":"2026-07-13T13:00:00","duration":"PT1H","timeZone":"Pacific/Auckland","showWithoutTime":false,"isDraft":false,"isOrigin":true}],"notFound":[]})",
              .callId = "calendar-event-materialization-get"}},
        .createdIds = std::nullopt,
        .sessionState = "session-materialized",
    });
    javelin::jmap::calendar::CalendarCacheReader reader{connection};
    javelin::jmap::calendar::CalendarProtocolClient protocol{connection, transport};
    javelin::jmap::calendar::CalendarSyncEngine sync{connection, protocol};
    javelin::jmap::calendar::CalendarMutationEngine mutation{connection, protocol, sync, reader};
    first.title = "First updated";

    const auto result = QCoro::waitFor(
        mutation.update({.sessionUrl = "https://example.test/.well-known/jmap",
                         .loginEmail = "alice@example.test",
                         .apiKey = "secret"},
                        "a1",
                        {.accountId = "a1",
                         .event = first,
                         .base = cachedBase(connection, "a1", first),
                         .operationGroupId = std::nullopt,
                         .ifInState = std::nullopt,
                         .materialization = javelin::jmap::calendar::CalendarRangeMaterialization{
                             .interval = interval, .displayTimeZone = zone}}));

    REQUIRE(std::holds_alternative<javelin::jmap::calendar::CommittedMutation>(result));
    CHECK(std::get<javelin::jmap::calendar::CommittedMutation>(result)
              .receipt.incompleteMaterialization);
    const auto cached =
        javelin::test::loadCurrentWindow(calendars, "a1", interval.start, interval.end, zone);
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::cache::CalendarWindow>>(cached));
    const auto& window = std::get<std::optional<javelin::jmap::cache::CalendarWindow>>(cached);
    REQUIRE(window.has_value());
    CHECK(window->events.size() == 2);
    CHECK(window->occurrences.size() == 2);
    CHECK(std::ranges::find(window->events, "event-2",
                            &javelin::jmap::calendar::CalendarEvent::id) != window->events.end());
}

TEST_CASE("calendar event deletion rematerializes the visible range without dropping siblings",
          "[jmap][calendar][service][mutation]")
{
    ensureApplication();
    QTemporaryDir directory;
    REQUIRE(directory.isValid());
    auto opened = javelin::jmap::cache::DatabaseConnection::open(
        {.connectionName = QStringLiteral("calendar-delete-materialization"),
         .databasePath = directory.filePath(QStringLiteral("cache.sqlite3"))});
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(opened));
    auto connection = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));
    javelin::jmap::cache::SessionRepository sessions{connection};
    REQUIRE_FALSE(sessions.replace("a1", session()).has_value());

    javelin::jmap::cache::CalendarRepository calendars{connection};
    const javelin::jmap::calendar::Calendar work{
        .accountId = "a1",
        .id = "work",
        .name = "Work",
        .description = std::nullopt,
        .color = std::nullopt,
        .sortOrder = 0,
        .isSubscribed = true,
        .isVisible = true,
        .isDefault = true,
        .timeZone = std::nullopt,
        .defaultAlertsWithTime = {},
        .defaultAlertsWithoutTime = {},
        .myRights = {.mayReadFreeBusy = true,
                     .mayReadItems = true,
                     .mayWriteAll = true,
                     .mayWriteOwn = true,
                     .mayUpdatePrivate = true,
                     .mayRSVP = true,
                     .mayShare = false,
                     .mayDelete = false},
    };
    REQUIRE_FALSE(calendars.replaceCalendars("a1", "calendar-state", {work}).has_value());

    auto removed = event();
    removed.title = "Removed";
    auto retained = event();
    retained.id = "event-2";
    retained.uid = "uid-2";
    retained.title = "Retained";
    retained.start = {.value = "2026-07-13T11:00:00"};
    const javelin::jmap::calendar::VisibleInterval interval{
        .start = {.value = "2026-06-29T00:00:00"},
        .end = {.value = "2026-08-10T00:00:00"},
    };
    const javelin::jmap::calendar::TimeZoneId zone{.value = "Pacific/Auckland"};
    REQUIRE_FALSE(calendars
                      .reconcileWindow({
                          .accountId = "a1",
                          .start = interval.start,
                          .end = interval.end,
                          .displayTimeZone = zone,
                          .queryState = "query-state",
                          .eventState = "event-state",
                          .events = {removed, retained},
                          .occurrences =
                              {
                                  {.accountId = "a1",
                                   .id = "event-1",
                                   .eventId = "event-1",
                                   .recurrenceId = std::nullopt,
                                   .localStart = removed.start,
                                   .localEnd = {.value = "2026-07-13T10:00:00"},
                                   .utcStart = std::nullopt,
                                   .utcEnd = std::nullopt,
                                   .allDay = false},
                                  {.accountId = "a1",
                                   .id = "event-2",
                                   .eventId = "event-2",
                                   .recurrenceId = std::nullopt,
                                   .localStart = retained.start,
                                   .localEnd = {.value = "2026-07-13T12:00:00"},
                                   .utcStart = std::nullopt,
                                   .utcEnd = std::nullopt,
                                   .allDay = false},
                              },
                      })
                      .has_value());

    FakeMethodTransport transport;
    transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
        .methodResponses =
            {{.name = "CalendarEvent/set",
              .arguments =
                  R"({"accountId":"a1","oldState":"event-state","newState":"event-state-2","created":{},"updated":{},"destroyed":["event-1"],"notCreated":{},"notUpdated":{},"notDestroyed":{}})",
              .callId = "calendar-event-set"},
             {.name = "CalendarEvent/query",
              .arguments =
                  R"({"accountId":"a1","queryState":"query-state-2","canCalculateChanges":false,"position":0,"ids":["event-2"],"total":1})",
              .callId = "calendar-event-materialization-query"},
             {.name = "CalendarEvent/get",
              .arguments =
                  R"({"accountId":"a1","state":"event-state-2","list":[{"@type":"Event","id":"event-2","uid":"uid-2","calendarIds":{"work":true},"title":"Retained","start":"2026-07-13T11:00:00","duration":"PT1H","timeZone":"Pacific/Auckland","showWithoutTime":false,"isDraft":false,"isOrigin":true}],"notFound":[]})",
              .callId = "calendar-event-materialization-get"}},
        .createdIds = std::nullopt,
        .sessionState = "session-delete-materialized",
    });
    javelin::jmap::calendar::CalendarCacheReader reader{connection};
    javelin::jmap::calendar::CalendarProtocolClient protocol{connection, transport};
    javelin::jmap::calendar::CalendarSyncEngine sync{connection, protocol};
    javelin::jmap::calendar::CalendarMutationEngine mutation{connection, protocol, sync, reader};
    std::size_t projectionNotifications = 0;

    const auto result = QCoro::waitFor(mutation.remove(
        {.sessionUrl = "https://example.test/.well-known/jmap",
         .loginEmail = "alice@example.test",
         .apiKey = "secret"},
        "a1",
        {.accountId = "a1",
         .eventId = "event-1",
         .calendarIds = {"work"},
         .operationGroupId = std::nullopt,
         .ifInState = std::nullopt,
         .materialization =
             javelin::jmap::calendar::CalendarRangeMaterialization{.interval = interval,
                                                                   .displayTimeZone = zone}},
        [&]
        {
            ++projectionNotifications;
            const auto cachedWindow = javelin::test::loadCurrentWindow(
                calendars, "a1", interval.start, interval.end, zone);
            REQUIRE(std::holds_alternative<std::optional<javelin::jmap::cache::CalendarWindow>>(
                cachedWindow));
            const auto& window =
                std::get<std::optional<javelin::jmap::cache::CalendarWindow>>(cachedWindow);
            REQUIRE(window.has_value());
            CHECK(std::ranges::none_of(window->events,
                                       [](const auto& value) { return value.id == "event-1"; }));
            CHECK(std::ranges::any_of(window->events,
                                      [](const auto& value) { return value.id == "event-2"; }));
            CHECK(window->occurrences.size() == 1);
            CHECK(window->occurrences.front().eventId == "event-2");
        }));

    REQUIRE(std::holds_alternative<javelin::jmap::calendar::CommittedMutation>(result));
    CHECK_FALSE(std::get<javelin::jmap::calendar::CommittedMutation>(result)
                    .receipt.incompleteMaterialization);
    CHECK(projectionNotifications == 2);
    REQUIRE(transport.requests.size() == 1);
    REQUIRE(transport.requests.front().envelope.methodCalls.size() == 3);
    CHECK(transport.requests.front().envelope.methodCalls[0].name == "CalendarEvent/set");
    CHECK(transport.requests.front().envelope.methodCalls[1].name == "CalendarEvent/query");
    CHECK(transport.requests.front().envelope.methodCalls[2].name == "CalendarEvent/get");
    CHECK(transport.requests.front().envelope.methodCalls[2].arguments.find(R"("properties":[)") !=
          std::string::npos);
    CHECK(transport.requests.front().envelope.methodCalls[2].arguments.find(R"("utcStart")") !=
          std::string::npos);
    CHECK(transport.requests.front().envelope.methodCalls[2].arguments.find(R"("utcEnd")") !=
          std::string::npos);

    const auto cached = calendars.loadRangeSnapshot("a1", interval.start, interval.end, zone);
    REQUIRE(std::holds_alternative<javelin::jmap::cache::CalendarWindow>(cached));
    const auto& window = std::get<javelin::jmap::cache::CalendarWindow>(cached);
    REQUIRE(window.events.size() == 1);
    REQUIRE(window.occurrences.size() == 1);
    CHECK(window.events.front().id == "event-2");
    CHECK(window.occurrences.front().eventId == "event-2");

    transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
        .methodResponses =
            {{.name = "CalendarEvent/set",
              .arguments =
                  R"({"accountId":"a1","oldState":"event-state-2","newState":"event-state-3","created":{},"updated":{},"destroyed":["event-2"],"notCreated":{},"notUpdated":{},"notDestroyed":{}})",
              .callId = "calendar-event-set"}},
        .createdIds = std::nullopt,
        .sessionState = "session-delete-without-range",
    });
    const auto deletedWithoutRange =
        QCoro::waitFor(mutation.remove({.sessionUrl = "https://example.test/.well-known/jmap",
                                        .loginEmail = "alice@example.test",
                                        .apiKey = "secret"},
                                       "a1",
                                       {.accountId = "a1",
                                        .eventId = "event-2",
                                        .calendarIds = {"work"},
                                        .operationGroupId = std::nullopt,
                                        .ifInState = std::nullopt,
                                        .materialization = std::nullopt}));
    REQUIRE(
        std::holds_alternative<javelin::jmap::calendar::CommittedMutation>(deletedWithoutRange));
    CHECK_FALSE(std::get<javelin::jmap::calendar::CommittedMutation>(deletedWithoutRange)
                    .receipt.incompleteMaterialization);
    const auto cachedWithoutRange =
        javelin::test::loadCurrentWindow(calendars, "a1", interval.start, interval.end, zone);
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::cache::CalendarWindow>>(
        cachedWithoutRange));
    const auto& windowWithoutRange =
        std::get<std::optional<javelin::jmap::cache::CalendarWindow>>(cachedWithoutRange);
    REQUIRE(windowWithoutRange.has_value());
    CHECK(windowWithoutRange->eventState == "event-state-3");
    CHECK(windowWithoutRange->events.empty());
    CHECK(windowWithoutRange->occurrences.empty());
}

TEST_CASE("rejected recurring calendar deletion restores materialized occurrences",
          "[jmap][calendar][service][recurrence][mutation]")
{
    ensureApplication();
    QTemporaryDir directory;
    REQUIRE(directory.isValid());
    auto opened = javelin::jmap::cache::DatabaseConnection::open(
        {.connectionName = QStringLiteral("calendar-delete-recurring-rejection"),
         .databasePath = directory.filePath(QStringLiteral("cache.sqlite3"))});
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(opened));
    auto connection = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));
    javelin::jmap::cache::SessionRepository sessions{connection};
    REQUIRE_FALSE(sessions.replace("a1", session()).has_value());

    javelin::jmap::cache::CalendarRepository calendars{connection};
    REQUIRE_FALSE(calendars
                      .replaceCalendars(
                          "a1", "calendar-state",
                          {javelin::jmap::calendar::Calendar{.accountId = "a1",
                                                             .id = "work",
                                                             .name = "Work",
                                                             .description = std::nullopt,
                                                             .color = std::nullopt,
                                                             .sortOrder = 0,
                                                             .isSubscribed = true,
                                                             .isVisible = true,
                                                             .isDefault = true,
                                                             .timeZone = std::nullopt,
                                                             .defaultAlertsWithTime = {},
                                                             .defaultAlertsWithoutTime = {},
                                                             .myRights = {.mayReadFreeBusy = true,
                                                                          .mayReadItems = true,
                                                                          .mayWriteAll = true,
                                                                          .mayWriteOwn = true,
                                                                          .mayUpdatePrivate = true,
                                                                          .mayRSVP = true,
                                                                          .mayShare = false,
                                                                          .mayDelete = false}}})
                      .has_value());

    auto recurring = event();
    recurring.title = "Recurring";
    recurring.start = {.value = "2026-01-08T02:20:00"};
    recurring.recurrenceRule = javelin::jmap::calendar::RecurrenceRule{};
    recurring.recurrenceRule->frequency = javelin::jmap::calendar::RecurrenceFrequency::Daily;
    recurring.recurrenceRule->interval = 3;
    const javelin::jmap::calendar::VisibleInterval interval{
        .start = {.value = "2026-08-31T00:00:00"},
        .end = {.value = "2026-09-14T00:00:00"},
    };
    const javelin::jmap::calendar::TimeZoneId zone{.value = "Pacific/Auckland"};
    const std::vector<javelin::jmap::calendar::Occurrence> occurrences{
        {.accountId = "a1",
         .id = "occurrence-sep-2",
         .eventId = recurring.id,
         .recurrenceId = javelin::jmap::calendar::LocalDateTime{.value = "2026-09-02T02:20:00"},
         .localStart = {.value = "2026-09-02T02:20:00"},
         .localEnd = {.value = "2026-09-02T03:20:00"},
         .utcStart = std::nullopt,
         .utcEnd = std::nullopt,
         .allDay = false},
        {.accountId = "a1",
         .id = "occurrence-sep-5",
         .eventId = recurring.id,
         .recurrenceId = javelin::jmap::calendar::LocalDateTime{.value = "2026-09-05T02:20:00"},
         .localStart = {.value = "2026-09-05T02:20:00"},
         .localEnd = {.value = "2026-09-05T03:20:00"},
         .utcStart = std::nullopt,
         .utcEnd = std::nullopt,
         .allDay = false},
    };
    REQUIRE_FALSE(calendars
                      .reconcileWindow({.accountId = "a1",
                                        .start = interval.start,
                                        .end = interval.end,
                                        .displayTimeZone = zone,
                                        .queryState = "query-state",
                                        .eventState = "event-state",
                                        .events = {recurring},
                                        .occurrences = occurrences})
                      .has_value());

    FakeMethodTransport transport;
    transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
        .methodResponses =
            {{.name = "CalendarEvent/set",
              .arguments =
                  R"({"accountId":"a1","oldState":"event-state","newState":"event-state","created":{},"updated":{},"destroyed":[],"notCreated":{},"notUpdated":{},"notDestroyed":{"event-1":{"type":"forbidden","description":"read only"}}})",
              .callId = "calendar-event-set"},
             {.name = "CalendarEvent/query",
              .arguments =
                  R"({"accountId":"a1","queryState":"query-state-2","canCalculateChanges":false,"position":0,"ids":["occurrence-sep-2","occurrence-sep-5"],"total":2})",
              .callId = "calendar-event-materialization-query"},
             {.name = "CalendarEvent/get",
              .arguments =
                  R"({"accountId":"a1","state":"event-state","list":[{"@type":"Event","id":"occurrence-sep-2","baseEventId":"event-1","recurrenceId":"2026-09-02T02:20:00","uid":"uid-1","calendarIds":{"work":true},"title":"Recurring","start":"2026-09-02T02:20:00","duration":"PT1H","timeZone":"Pacific/Auckland","showWithoutTime":false,"isDraft":false,"isOrigin":true},{"@type":"Event","id":"occurrence-sep-5","baseEventId":"event-1","recurrenceId":"2026-09-05T02:20:00","uid":"uid-1","calendarIds":{"work":true},"title":"Recurring","start":"2026-09-05T02:20:00","duration":"PT1H","timeZone":"Pacific/Auckland","showWithoutTime":false,"isDraft":false,"isOrigin":true}],"notFound":[]})",
              .callId = "calendar-event-materialization-get"}},
        .createdIds = std::nullopt,
        .sessionState = "session-delete-recurring-rejected",
    });
    transport.beforeReturn = [&]
    {
        const auto projected =
            javelin::test::loadCurrentWindow(calendars, "a1", interval.start, interval.end, zone);
        REQUIRE(
            std::holds_alternative<std::optional<javelin::jmap::cache::CalendarWindow>>(projected));
        const auto& window =
            std::get<std::optional<javelin::jmap::cache::CalendarWindow>>(projected);
        REQUIRE(window.has_value());
        CHECK(window->events.empty());
        CHECK(window->occurrences.empty());
    };

    javelin::jmap::calendar::CalendarCacheReader reader{connection};
    javelin::jmap::calendar::CalendarProtocolClient protocol{connection, transport};
    javelin::jmap::calendar::CalendarSyncEngine sync{connection, protocol};
    javelin::jmap::calendar::CalendarMutationEngine mutation{connection, protocol, sync, reader};
    const auto rejected = QCoro::waitFor(
        mutation.remove({.sessionUrl = "https://example.test/.well-known/jmap",
                         .loginEmail = "alice@example.test",
                         .apiKey = "secret"},
                        "a1",
                        {.accountId = "a1",
                         .eventId = recurring.id,
                         .calendarIds = {"work"},
                         .operationGroupId = std::nullopt,
                         .ifInState = std::nullopt,
                         .materialization = javelin::jmap::calendar::CalendarRangeMaterialization{
                             .interval = interval, .displayTimeZone = zone}}));

    REQUIRE(std::holds_alternative<javelin::jmap::OperationError>(rejected));
    CHECK(std::get<javelin::jmap::OperationError>(rejected).code ==
          javelin::jmap::OperationErrorCode::PermissionDenied);
    const auto restored = calendars.loadRangeSnapshot("a1", interval.start, interval.end, zone);
    REQUIRE(std::holds_alternative<javelin::jmap::cache::CalendarWindow>(restored));
    const auto& window = std::get<javelin::jmap::cache::CalendarWindow>(restored);
    REQUIRE(window.events.size() == 1);
    REQUIRE(window.occurrences.size() == 2);
    CHECK(window.events.front().id == recurring.id);
    CHECK(std::ranges::all_of(window.occurrences,
                              [&](const auto& value) { return value.eventId == recurring.id; }));
    CHECK(std::ranges::all_of(window.occurrences,
                              [](const auto& value) { return value.recurrenceId.has_value(); }));
    const auto restoredWindow =
        javelin::test::loadCurrentWindow(calendars, "a1", interval.start, interval.end, zone);
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::cache::CalendarWindow>>(
        restoredWindow));
    const auto& cachedRestoredWindow =
        std::get<std::optional<javelin::jmap::cache::CalendarWindow>>(restoredWindow);
    REQUIRE(cachedRestoredWindow.has_value());
    CHECK(cachedRestoredWindow->queryState == "query-state-2");
    CHECK(cachedRestoredWindow->occurrences.size() == 2);

    transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
        .methodResponses =
            {{.name = "CalendarEvent/set",
              .arguments =
                  R"({"accountId":"a1","oldState":"event-state","newState":"event-state","created":{},"updated":{},"destroyed":[],"notCreated":{},"notUpdated":{},"notDestroyed":{"event-1":{"type":"forbidden","description":"still read only"}}})",
              .callId = "calendar-event-set"}},
        .createdIds = std::nullopt,
        .sessionState = "session-delete-recurring-rejected-without-range",
    });
    const auto rejectedWithoutRange =
        QCoro::waitFor(mutation.remove({.sessionUrl = "https://example.test/.well-known/jmap",
                                        .loginEmail = "alice@example.test",
                                        .apiKey = "secret"},
                                       "a1",
                                       {.accountId = "a1",
                                        .eventId = recurring.id,
                                        .calendarIds = {"work"},
                                        .operationGroupId = std::nullopt,
                                        .ifInState = std::nullopt,
                                        .materialization = std::nullopt}));

    REQUIRE(std::holds_alternative<javelin::jmap::OperationError>(rejectedWithoutRange));
    const auto restoredWithoutRange =
        calendars.loadRangeSnapshot("a1", interval.start, interval.end, zone);
    REQUIRE(std::holds_alternative<javelin::jmap::cache::CalendarWindow>(restoredWithoutRange));
    const auto& rangeAfterSecondRejection =
        std::get<javelin::jmap::cache::CalendarWindow>(restoredWithoutRange);
    CHECK(rangeAfterSecondRejection.occurrences.size() == 2);
    const auto restoredCachedWindow =
        javelin::test::loadCurrentWindow(calendars, "a1", interval.start, interval.end, zone);
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::cache::CalendarWindow>>(
        restoredCachedWindow));
    const auto& restoredCached =
        std::get<std::optional<javelin::jmap::cache::CalendarWindow>>(restoredCachedWindow);
    REQUIRE(restoredCached.has_value());
    CHECK(restoredCached->occurrences.size() == 2);
}

TEST_CASE("calendar invitation responses use participant identities and RSVP rights",
          "[jmap][calendar][service][scheduling]")
{
    ensureApplication();
    QTemporaryDir directory;
    REQUIRE(directory.isValid());
    auto opened = javelin::jmap::cache::DatabaseConnection::open(
        {.connectionName = QStringLiteral("calendar-service-rsvp"),
         .databasePath = directory.filePath(QStringLiteral("cache.sqlite3"))});
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(opened));
    auto connection = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));
    javelin::jmap::cache::SessionRepository sessions{connection};
    if (const auto error = sessions.replace("a1", session()))
        FAIL(error->message.toStdString());

    javelin::jmap::cache::CalendarRepository calendars{connection};
    const javelin::jmap::calendar::Calendar work{
        .accountId = "a1",
        .id = "work",
        .name = "Work",
        .description = std::nullopt,
        .color = std::nullopt,
        .sortOrder = 0,
        .isSubscribed = true,
        .isVisible = true,
        .isDefault = true,
        .timeZone = std::nullopt,
        .defaultAlertsWithTime = {},
        .defaultAlertsWithoutTime = {},
        .myRights = {.mayReadFreeBusy = true,
                     .mayReadItems = true,
                     .mayWriteAll = false,
                     .mayWriteOwn = false,
                     .mayUpdatePrivate = true,
                     .mayRSVP = true,
                     .mayShare = false,
                     .mayDelete = false},
    };
    REQUIRE_FALSE(calendars.replaceCalendars("a1", "calendar-state-1", {work}).has_value());

    auto invitation = event();
    invitation.title = "Invitation";
    invitation.isOrigin = false;
    invitation.organizerCalendarAddress = "mailto:organizer@example.test";
    invitation.attendees = {
        {.id = "organizer",
         .name = "Organizer",
         .email = "organizer@example.test",
         .calendarAddress = "mailto:organizer@example.test",
         .participationStatus = "accepted",
         .isOwner = true,
         .isAttendee = true,
         .roles = {},
         .expectReply = false,
         .scheduleSequence = 0,
         .scheduleUpdated = std::nullopt},
        {.id = "me",
         .name = "Alice",
         .email = "alice@example.test",
         .calendarAddress = "mailto:alice@example.test",
         .participationStatus = "needs-action",
         .isOwner = false,
         .isAttendee = true,
         .roles = {},
         .expectReply = true,
         .scheduleSequence = 0,
         .scheduleUpdated = std::nullopt},
    };
    REQUIRE_FALSE(
        calendars
            .reconcileWindow({.accountId = "a1",
                              .start = {.value = "2026-06-29T00:00:00"},
                              .end = {.value = "2026-08-10T00:00:00"},
                              .displayTimeZone = {.value = "Pacific/Auckland"},
                              .queryState = "query-rsvp",
                              .eventState = "event-rsvp-1",
                              .events = {invitation},
                              .occurrences = {{.accountId = "a1",
                                               .id = "event-1",
                                               .eventId = "event-1",
                                               .recurrenceId = std::nullopt,
                                               .localStart = invitation.start,
                                               .localEnd = {.value = "2026-07-13T10:00:00"},
                                               .utcStart = std::nullopt,
                                               .utcEnd = std::nullopt,
                                               .allDay = false}}})
            .has_value());

    FakeMethodTransport transport;
    javelin::jmap::calendar::CalendarCacheReader reader{connection};
    javelin::jmap::calendar::CalendarProtocolClient protocol{connection, transport};
    javelin::jmap::calendar::CalendarSyncEngine sync{connection, protocol};
    javelin::jmap::calendar::CalendarMutationEngine mutation{connection, protocol, sync, reader};
    const javelin::jmap::LiveConnectionSettings settings{
        .sessionUrl = "https://example.test/.well-known/jmap",
        .loginEmail = "alice@example.test",
        .apiKey = "secret",
    };
    const auto identityResponse = [](const std::string& address)
    {
        return javelin::jmap::api::ResponseEnvelope{
            .methodResponses =
                {{.name = "ParticipantIdentity/get",
                  .arguments =
                      QStringLiteral(
                          R"({"accountId":"a1","state":"participant-1","list":[{"id":"default","name":"Alice","calendarAddress":"%1","isDefault":true}],"notFound":[]})")
                          .arg(QString::fromStdString(address))
                          .toStdString(),
                  .callId = "participant-identities"}},
            .createdIds = std::nullopt,
            .sessionState = "session-participants",
        };
    };

    SECTION("accepted response projects and commits without ordinary write rights")
    {
        transport.results.push_back(identityResponse("mailto:alice@example.test"));
        transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
            .methodResponses =
                {{.name = "CalendarEvent/set",
                  .arguments =
                      R"({"accountId":"a1","oldState":"event-rsvp-1","newState":"event-rsvp-2","created":{},"updated":{"event-1":null},"destroyed":[],"notCreated":{},"notUpdated":{},"notDestroyed":{}})",
                  .callId = "calendar-event-set"}},
            .createdIds = std::nullopt,
            .sessionState = "session-rsvp-accepted",
        });
        std::size_t projectionNotifications = 0;

        const auto result = QCoro::waitFor(mutation.respond(settings, "a1",
                                                            {.accountId = "a1",
                                                             .eventId = "event-1",
                                                             .participationStatus = "accepted",
                                                             .ifInState = std::nullopt,
                                                             .materialization = std::nullopt},
                                                            [&projectionNotifications]
                                                            { ++projectionNotifications; }));

        REQUIRE(std::holds_alternative<javelin::jmap::calendar::CommittedMutation>(result));
        CHECK(projectionNotifications == 2);
        REQUIRE(transport.requests.size() == 2);
        CHECK(transport.requests[0].envelope.methodCalls.front().name == "ParticipantIdentity/get");
        CHECK(transport.requests[1].envelope.methodCalls.front().name == "CalendarEvent/set");
        const auto& arguments = transport.requests[1].envelope.methodCalls.front().arguments;
        CHECK(arguments.find(R"("participants/me/participationStatus":"accepted")") !=
              std::string::npos);
        CHECK(arguments.find(R"("sendSchedulingMessages":true)") != std::string::npos);
        const auto cached = calendars.findEvent("a1", "event-1");
        REQUIRE(
            std::holds_alternative<std::optional<javelin::jmap::calendar::CalendarEvent>>(cached));
        const auto& accepted =
            std::get<std::optional<javelin::jmap::calendar::CalendarEvent>>(cached);
        REQUIRE(accepted.has_value());
        CHECK(accepted->attendees[1].participationStatus == "accepted");
    }

    SECTION("occurrence RSVP changes only the recurring instance")
    {
        auto recurring = invitation;
        recurring.recurrenceRule = javelin::jmap::calendar::RecurrenceRule{};
        recurring.attendees[1].participationStatus = "accepted";
        recurring.recurrenceOverrides["2026-07-20T09:00:00"]
            .participantParticipationStatus.insert_or_assign("me", "needs-action");
        projectAuthoritativeEventsForTest(
            calendars, connection, "event-rsvp-recurring", {recurring},
            {{.accountId = "a1",
              .id = "event-1::2026-07-20T09:00:00",
              .eventId = "event-1",
              .recurrenceId =
                  javelin::jmap::calendar::LocalDateTime{.value = "2026-07-20T09:00:00"},
              .localStart = {.value = "2026-07-20T09:00:00"},
              .localEnd = {.value = "2026-07-20T10:00:00"},
              .utcStart = std::nullopt,
              .utcEnd = std::nullopt,
              .allDay = false}});
        transport.results.push_back(identityResponse("mailto:alice@example.test"));
        transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
            .methodResponses =
                {{.name = "CalendarEvent/set",
                  .arguments =
                      R"({"accountId":"a1","oldState":"event-rsvp-recurring","newState":"event-rsvp-recurring-2","created":{},"updated":{"event-1":null},"destroyed":[],"notCreated":{},"notUpdated":{},"notDestroyed":{}})",
                  .callId = "calendar-event-set"}},
            .createdIds = std::nullopt,
            .sessionState = "session-rsvp-occurrence",
        });

        const auto result = QCoro::waitFor(mutation.respond(
            settings, "a1",
            {.accountId = "a1",
             .eventId = "event-1",
             .recurrenceId = javelin::jmap::calendar::LocalDateTime{.value = "2026-07-20T09:00:00"},
             .participationStatus = "declined",
             .ifInState = std::nullopt,
             .materialization = std::nullopt}));

        REQUIRE(std::holds_alternative<javelin::jmap::calendar::CommittedMutation>(result));
        REQUIRE(transport.requests.size() == 2);
        const auto& arguments = transport.requests[1].envelope.methodCalls.front().arguments;
        CHECK(arguments.find("recurrenceOverrides/2026-07-20T09:00:00/") != std::string::npos);
        CHECK(arguments.find("participants~1me~1participationStatus") != std::string::npos);
        CHECK(arguments.find(R"(:"declined")") != std::string::npos);
        const auto cached = calendars.findEvent("a1", "event-1");
        REQUIRE(
            std::holds_alternative<std::optional<javelin::jmap::calendar::CalendarEvent>>(cached));
        REQUIRE(
            std::get<std::optional<javelin::jmap::calendar::CalendarEvent>>(cached).has_value());
        const auto& updated =
            *std::get<std::optional<javelin::jmap::calendar::CalendarEvent>>(cached);
        CHECK(updated.attendees[1].participationStatus == "accepted");
        CHECK(updated.recurrenceOverrides.at("2026-07-20T09:00:00")
                  .participantParticipationStatus.at("me") == "declined");
    }

    SECTION("definitive RSVP rejection restores the invitation")
    {
        transport.results.push_back(identityResponse("mailto:alice@example.test"));
        transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
            .methodResponses =
                {{.name = "CalendarEvent/set",
                  .arguments =
                      R"({"accountId":"a1","oldState":"event-rsvp-1","newState":"event-rsvp-1","created":{},"updated":{},"destroyed":[],"notCreated":{},"notUpdated":{"event-1":{"type":"forbidden","description":"RSVP disabled"}},"notDestroyed":{}})",
                  .callId = "calendar-event-set"}},
            .createdIds = std::nullopt,
            .sessionState = "session-rsvp-rejected",
        });

        const auto result = QCoro::waitFor(mutation.respond(settings, "a1",
                                                            {.accountId = "a1",
                                                             .eventId = "event-1",
                                                             .participationStatus = "declined",
                                                             .ifInState = std::nullopt,
                                                             .materialization = std::nullopt}));

        REQUIRE(std::holds_alternative<javelin::jmap::OperationError>(result));
        CHECK(std::get<javelin::jmap::OperationError>(result).code ==
              javelin::jmap::OperationErrorCode::PermissionDenied);
        const auto cached = calendars.findEvent("a1", "event-1");
        REQUIRE(
            std::holds_alternative<std::optional<javelin::jmap::calendar::CalendarEvent>>(cached));
        REQUIRE(
            std::get<std::optional<javelin::jmap::calendar::CalendarEvent>>(cached).has_value());
        CHECK(std::get<std::optional<javelin::jmap::calendar::CalendarEvent>>(cached)
                  ->attendees[1]
                  .participationStatus == "needs-action");
    }

    SECTION("ambiguous RSVP keeps the optimistic response as unknown")
    {
        transport.results.push_back(identityResponse("mailto:alice@example.test"));
        transport.results.push_back(javelin::jmap::api::TransportError{
            .code = javelin::jmap::api::TransportErrorCode::NetworkFailure,
            .message = "Connection closed after dispatch",
        });

        const auto result = QCoro::waitFor(mutation.respond(settings, "a1",
                                                            {.accountId = "a1",
                                                             .eventId = "event-1",
                                                             .participationStatus = "tentative",
                                                             .ifInState = std::nullopt,
                                                             .materialization = std::nullopt}));

        REQUIRE(std::holds_alternative<javelin::jmap::OperationError>(result));
        const auto cached = calendars.findEvent("a1", "event-1");
        REQUIRE(
            std::holds_alternative<std::optional<javelin::jmap::calendar::CalendarEvent>>(cached));
        REQUIRE(
            std::get<std::optional<javelin::jmap::calendar::CalendarEvent>>(cached).has_value());
        CHECK(std::get<std::optional<javelin::jmap::calendar::CalendarEvent>>(cached)
                  ->attendees[1]
                  .participationStatus == "tentative");
        const auto records =
            javelin::jmap::calendar::CalendarMutationJournal{connection, calendars}.listForEvent(
                "a1", "event-1");
        REQUIRE(
            std::holds_alternative<std::vector<javelin::jmap::calendar::CalendarMutationRecord>>(
                records));
        REQUIRE(std::get<std::vector<javelin::jmap::calendar::CalendarMutationRecord>>(records)
                    .size() == 1);
        CHECK(std::get<std::vector<javelin::jmap::calendar::CalendarMutationRecord>>(records)
                  .front()
                  .status == javelin::jmap::sync::MutationStatus::Unknown);
    }

    SECTION("an organizer update during identity lookup is preserved in the RSVP projection")
    {
        transport.results.push_back(identityResponse("mailto:alice@example.test"));
        transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
            .methodResponses =
                {{.name = "CalendarEvent/set",
                  .arguments =
                      R"({"accountId":"a1","oldState":"event-rsvp-remote","newState":"event-rsvp-2","created":{},"updated":{"event-1":null},"destroyed":[],"notCreated":{},"notUpdated":{},"notDestroyed":{}})",
                  .callId = "calendar-event-set"}},
            .createdIds = std::nullopt,
            .sessionState = "session-rsvp-after-remote-update",
        });
        transport.beforeReturn = [&calendars, &connection, invitation]
        {
            auto remotelyUpdated = invitation;
            remotelyUpdated.title = "Organizer changed the title";
            projectAuthoritativeEventsForTest(calendars, connection, "event-rsvp-remote",
                                              {remotelyUpdated},
                                              {{.accountId = "a1",
                                                .id = "event-1",
                                                .eventId = "event-1",
                                                .recurrenceId = std::nullopt,
                                                .localStart = remotelyUpdated.start,
                                                .localEnd = {.value = "2026-07-13T10:00:00"},
                                                .utcStart = std::nullopt,
                                                .utcEnd = std::nullopt,
                                                .allDay = false}});
        };

        const auto result = QCoro::waitFor(mutation.respond(settings, "a1",
                                                            {.accountId = "a1",
                                                             .eventId = "event-1",
                                                             .participationStatus = "accepted",
                                                             .ifInState = std::nullopt,
                                                             .materialization = std::nullopt}));

        REQUIRE(std::holds_alternative<javelin::jmap::calendar::CommittedMutation>(result));
        REQUIRE(transport.requests.size() == 2);
        const auto& arguments = transport.requests[1].envelope.methodCalls.front().arguments;
        CHECK(arguments.find(R"("ifInState":"event-rsvp-remote")") != std::string::npos);
        CHECK(arguments.find(R"("participants/me/participationStatus":"accepted")") !=
              std::string::npos);
        CHECK(arguments.find("Organizer changed the title") == std::string::npos);
        const auto cached = calendars.findEvent("a1", "event-1");
        REQUIRE(
            std::holds_alternative<std::optional<javelin::jmap::calendar::CalendarEvent>>(cached));
        REQUIRE(
            std::get<std::optional<javelin::jmap::calendar::CalendarEvent>>(cached).has_value());
        CHECK(std::get<std::optional<javelin::jmap::calendar::CalendarEvent>>(cached)->title ==
              "Organizer changed the title");
    }

    SECTION("a participant identity must match the invitation")
    {
        transport.results.push_back(identityResponse("mailto:other@example.test"));

        const auto result = QCoro::waitFor(mutation.respond(settings, "a1",
                                                            {.accountId = "a1",
                                                             .eventId = "event-1",
                                                             .participationStatus = "accepted",
                                                             .ifInState = std::nullopt,
                                                             .materialization = std::nullopt}));

        REQUIRE(std::holds_alternative<javelin::jmap::OperationError>(result));
        CHECK(std::get<javelin::jmap::OperationError>(result).code ==
              javelin::jmap::OperationErrorCode::InvalidRequest);
        REQUIRE(transport.requests.size() == 1);
    }

    SECTION("mayRSVP is required before querying participant identities")
    {
        auto noRsvp = work;
        noRsvp.myRights.mayRSVP = false;
        REQUIRE_FALSE(calendars.replaceCalendars("a1", "calendar-state-2", {noRsvp}).has_value());

        const auto result = QCoro::waitFor(mutation.respond(settings, "a1",
                                                            {.accountId = "a1",
                                                             .eventId = "event-1",
                                                             .participationStatus = "accepted",
                                                             .ifInState = std::nullopt,
                                                             .materialization = std::nullopt}));

        REQUIRE(std::holds_alternative<javelin::jmap::OperationError>(result));
        CHECK(std::get<javelin::jmap::OperationError>(result).code ==
              javelin::jmap::OperationErrorCode::PermissionDenied);
        CHECK(transport.requests.empty());
    }

    SECTION("non-origin fields cannot be edited but private settings use mayUpdatePrivate")
    {
        auto renamed = invitation;
        renamed.title = "Not my meeting";
        const auto forbidden =
            QCoro::waitFor(mutation.update(settings, "a1",
                                           {.accountId = "a1",
                                            .event = renamed,
                                            .base = cachedBase(connection, "a1", renamed),
                                            .operationGroupId = std::nullopt,
                                            .ifInState = std::nullopt,
                                            .materialization = std::nullopt}));
        REQUIRE(std::holds_alternative<javelin::jmap::OperationError>(forbidden));
        CHECK(std::get<javelin::jmap::OperationError>(forbidden).code ==
              javelin::jmap::OperationErrorCode::PermissionDenied);
        CHECK(transport.requests.empty());

        transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
            .methodResponses =
                {{.name = "CalendarEvent/set",
                  .arguments =
                      R"({"accountId":"a1","oldState":"event-rsvp-1","newState":"event-rsvp-2","created":{},"updated":{"event-1":null},"destroyed":[],"notCreated":{},"notUpdated":{},"notDestroyed":{}})",
                  .callId = "calendar-event-set"}},
            .createdIds = std::nullopt,
            .sessionState = "session-private-update",
        });
        auto privateUpdate = invitation;
        privateUpdate.useDefaultAlerts = true;
        const auto allowed =
            QCoro::waitFor(mutation.update(settings, "a1",
                                           {.accountId = "a1",
                                            .event = privateUpdate,
                                            .base = cachedBase(connection, "a1", privateUpdate),
                                            .operationGroupId = std::nullopt,
                                            .ifInState = std::nullopt,
                                            .materialization = std::nullopt}));
        REQUIRE(std::holds_alternative<javelin::jmap::calendar::CommittedMutation>(allowed));
        REQUIRE(transport.requests.size() == 1);
        CHECK(transport.requests.front().envelope.methodCalls.front().arguments.find(
                  R"("useDefaultAlerts":true)") != std::string::npos);
    }

    SECTION("a non-origin event owned by the configured identity permits only per-user edits")
    {
        auto owned = invitation;
        owned.attendees.front().email = "alice@example.test";
        owned.attendees.front().calendarAddress = "mailto:alice@example.test";
        owned.attendees[1].email = "guest@example.test";
        owned.attendees[1].calendarAddress = "mailto:guest@example.test";
        REQUIRE_FALSE(
            calendars
                .reconcileWindow({.accountId = "a1",
                                  .start = {.value = "2026-06-29T00:00:00"},
                                  .end = {.value = "2026-08-10T00:00:00"},
                                  .displayTimeZone = {.value = "Pacific/Auckland"},
                                  .queryState = "query-owned",
                                  .eventState = "event-rsvp-1",
                                  .events = {owned},
                                  .occurrences = {{.accountId = "a1",
                                                   .id = "event-1",
                                                   .eventId = "event-1",
                                                   .recurrenceId = std::nullopt,
                                                   .localStart = owned.start,
                                                   .localEnd = {.value = "2026-07-13T10:00:00"},
                                                   .utcStart = std::nullopt,
                                                   .utcEnd = std::nullopt,
                                                   .allDay = false}}})
                .has_value());
        auto writable = work;
        writable.myRights.mayWriteOwn = true;
        REQUIRE_FALSE(
            calendars.replaceCalendars("a1", "calendar-state-owned", {writable}).has_value());
        transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
            .methodResponses =
                {{.name = "CalendarEvent/set",
                  .arguments =
                      R"({"accountId":"a1","oldState":"event-rsvp-1","newState":"event-owned-2","created":{},"updated":{"event-1":null},"destroyed":[],"notCreated":{},"notUpdated":{},"notDestroyed":{}})",
                  .callId = "calendar-event-set"}},
            .createdIds = std::nullopt,
            .sessionState = "session-owned-update",
        });
        owned.title = "My renamed meeting";

        const auto result =
            QCoro::waitFor(mutation.update(settings, "a1",
                                           {.accountId = "a1",
                                            .event = owned,
                                            .base = cachedBase(connection, "a1", owned),
                                            .operationGroupId = std::nullopt,
                                            .ifInState = std::nullopt,
                                            .materialization = std::nullopt}));

        // draft-ietf-jmap-calendars-26 §5.9: the server does not route the organizer's
        // scheduling messages to this account, so only per-user properties may change.
        REQUIRE(std::holds_alternative<javelin::jmap::OperationError>(result));
        CHECK(std::get<javelin::jmap::OperationError>(result).code ==
              javelin::jmap::OperationErrorCode::PermissionDenied);
        CHECK(transport.requests.empty());
    }

    SECTION("a non-origin ownerless event permits only per-user edits")
    {
        auto ownerless = invitation;
        ownerless.attendees.clear();
        ownerless.organizerCalendarAddress.reset();
        REQUIRE_FALSE(
            calendars
                .reconcileWindow({.accountId = "a1",
                                  .start = {.value = "2026-06-29T00:00:00"},
                                  .end = {.value = "2026-08-10T00:00:00"},
                                  .displayTimeZone = {.value = "Pacific/Auckland"},
                                  .queryState = "query-ownerless",
                                  .eventState = "event-rsvp-1",
                                  .events = {ownerless},
                                  .occurrences = {{.accountId = "a1",
                                                   .id = "event-1",
                                                   .eventId = "event-1",
                                                   .recurrenceId = std::nullopt,
                                                   .localStart = ownerless.start,
                                                   .localEnd = {.value = "2026-07-13T10:00:00"},
                                                   .utcStart = std::nullopt,
                                                   .utcEnd = std::nullopt,
                                                   .allDay = false}}})
                .has_value());
        auto writable = work;
        writable.myRights.mayWriteOwn = true;
        REQUIRE_FALSE(
            calendars.replaceCalendars("a1", "calendar-state-ownerless", {writable}).has_value());
        transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
            .methodResponses =
                {{.name = "CalendarEvent/set",
                  .arguments =
                      R"({"accountId":"a1","oldState":"event-rsvp-1","newState":"event-ownerless-2","created":{},"updated":{"event-1":null},"destroyed":[],"notCreated":{},"notUpdated":{},"notDestroyed":{}})",
                  .callId = "calendar-event-set"}},
            .createdIds = std::nullopt,
            .sessionState = "session-ownerless-update",
        });
        ownerless.title = "Renamed ownerless event";

        const auto result =
            QCoro::waitFor(mutation.update(settings, "a1",
                                           {.accountId = "a1",
                                            .event = ownerless,
                                            .base = cachedBase(connection, "a1", ownerless),
                                            .operationGroupId = std::nullopt,
                                            .ifInState = std::nullopt,
                                            .materialization = std::nullopt}));

        REQUIRE(std::holds_alternative<javelin::jmap::OperationError>(result));
        CHECK(std::get<javelin::jmap::OperationError>(result).code ==
              javelin::jmap::OperationErrorCode::PermissionDenied);
        CHECK(transport.requests.empty());
    }
}

TEST_CASE("recurring calendar updates preserve materialized occurrences without rematerialization",
          "[jmap][calendar][service][recurrence][mutation]")
{
    ensureApplication();
    QTemporaryDir directory;
    REQUIRE(directory.isValid());
    auto opened = javelin::jmap::cache::DatabaseConnection::open(
        {.connectionName = QStringLiteral("calendar-recurring-projection"),
         .databasePath = directory.filePath(QStringLiteral("cache.sqlite3"))});
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(opened));
    auto connection = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));
    javelin::jmap::cache::SessionRepository sessions{connection};
    REQUIRE_FALSE(sessions.replace("a1", session()).has_value());

    javelin::jmap::cache::CalendarRepository calendars{connection};
    const javelin::jmap::calendar::Calendar work{
        .accountId = "a1",
        .id = "work",
        .name = "Work",
        .description = std::nullopt,
        .color = std::nullopt,
        .sortOrder = 0,
        .isSubscribed = true,
        .isVisible = true,
        .isDefault = true,
        .timeZone = std::nullopt,
        .defaultAlertsWithTime = {},
        .defaultAlertsWithoutTime = {},
        .myRights = {.mayReadFreeBusy = true,
                     .mayReadItems = true,
                     .mayWriteAll = true,
                     .mayWriteOwn = true,
                     .mayUpdatePrivate = true,
                     .mayRSVP = true,
                     .mayShare = false,
                     .mayDelete = false},
    };
    REQUIRE_FALSE(calendars.replaceCalendars("a1", "calendar-1", {work}).has_value());

    auto recurring = event();
    recurring.title = "Water Softener Running";
    recurring.start = {.value = "2026-01-08T02:20:00"};
    recurring.duration = {.value = "PT2H10M"};
    recurring.recurrenceRule = javelin::jmap::calendar::RecurrenceRule{};
    recurring.recurrenceRule->frequency = javelin::jmap::calendar::RecurrenceFrequency::Daily;
    recurring.recurrenceRule->interval = 3;
    javelin::jmap::calendar::Alert reminder;
    reminder.id = "reminder";
    reminder.action = "display";
    reminder.offset = javelin::jmap::calendar::Duration{.value = "-PT30M"};
    recurring.alerts.emplace("reminder", std::move(reminder));

    const javelin::jmap::calendar::TimeZoneId zone{.value = "Pacific/Auckland"};
    const javelin::jmap::calendar::LocalDateTime rangeStart{.value = "2026-08-31T00:00:00"};
    const javelin::jmap::calendar::LocalDateTime rangeEnd{.value = "2026-09-14T00:00:00"};
    const std::vector<javelin::jmap::calendar::Occurrence> occurrences{
        {.accountId = "a1",
         .id = "occurrence-sep-2",
         .eventId = recurring.id,
         .recurrenceId = javelin::jmap::calendar::LocalDateTime{.value = "2026-09-02T02:20:00"},
         .localStart = {.value = "2026-09-02T02:20:00"},
         .localEnd = {.value = "2026-09-02T04:30:00"},
         .utcStart = std::nullopt,
         .utcEnd = std::nullopt,
         .allDay = false},
        {.accountId = "a1",
         .id = "occurrence-sep-5",
         .eventId = recurring.id,
         .recurrenceId = javelin::jmap::calendar::LocalDateTime{.value = "2026-09-05T02:20:00"},
         .localStart = {.value = "2026-09-05T02:20:00"},
         .localEnd = {.value = "2026-09-05T04:30:00"},
         .utcStart = std::nullopt,
         .utcEnd = std::nullopt,
         .allDay = false},
    };
    REQUIRE_FALSE(calendars
                      .reconcileWindow({.accountId = "a1",
                                        .start = rangeStart,
                                        .end = rangeEnd,
                                        .displayTimeZone = zone,
                                        .queryState = "query-1",
                                        .eventState = "event-1-state",
                                        .events = {recurring},
                                        .occurrences = occurrences})
                      .has_value());

    FakeMethodTransport transport;
    transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
        .methodResponses =
            {{.name = "CalendarEvent/set",
              .arguments =
                  R"({"accountId":"a1","oldState":"event-1-state","newState":"event-2-state","created":{},"updated":{"event-1":null},"destroyed":[],"notCreated":{},"notUpdated":{},"notDestroyed":{}})",
              .callId = "calendar-event-set"}},
        .createdIds = std::nullopt,
        .sessionState = "session-recurring-update",
    });

    const auto assertOccurrenceRowsPreserved = [&]
    {
        const auto loaded = calendars.listEventOccurrences("a1", recurring.id);
        REQUIRE(std::holds_alternative<std::vector<javelin::jmap::calendar::Occurrence>>(loaded));
        const auto& cachedOccurrences =
            std::get<std::vector<javelin::jmap::calendar::Occurrence>>(loaded);
        REQUIRE(cachedOccurrences.size() == 2);
        CHECK(cachedOccurrences[0].eventId == recurring.id);
        CHECK(cachedOccurrences[0].recurrenceId.has_value());
        CHECK(cachedOccurrences[1].eventId == recurring.id);
        CHECK(cachedOccurrences[1].recurrenceId.has_value());
    };
    const auto assertOccurrencesPreserved = [&]
    {
        assertOccurrenceRowsPreserved();
        const auto loaded =
            javelin::test::loadCurrentWindow(calendars, "a1", rangeStart, rangeEnd, zone);
        REQUIRE(
            std::holds_alternative<std::optional<javelin::jmap::cache::CalendarWindow>>(loaded));
        const auto& window = std::get<std::optional<javelin::jmap::cache::CalendarWindow>>(loaded);
        REQUIRE(window.has_value());
        REQUIRE(window->occurrences.size() == 2);
    };
    const auto assertWindowStale = [&]
    {
        const auto loaded =
            javelin::test::loadCurrentWindow(calendars, "a1", rangeStart, rangeEnd, zone);
        REQUIRE(
            std::holds_alternative<std::optional<javelin::jmap::cache::CalendarWindow>>(loaded));
        CHECK_FALSE(
            std::get<std::optional<javelin::jmap::cache::CalendarWindow>>(loaded).has_value());
    };
    transport.beforeReturn = assertOccurrencesPreserved;

    auto acknowledged = recurring;
    acknowledged.alerts.at("reminder").acknowledged =
        javelin::jmap::calendar::UtcInstant{.value = "2026-09-01T13:50:00Z"};
    javelin::jmap::calendar::CalendarCacheReader reader{connection};
    javelin::jmap::calendar::CalendarProtocolClient protocol{connection, transport};
    javelin::jmap::calendar::CalendarSyncEngine sync{connection, protocol};
    javelin::jmap::calendar::CalendarMutationEngine mutation{connection, protocol, sync, reader};
    const javelin::jmap::LiveConnectionSettings settings{
        .sessionUrl = "https://example.test/.well-known/jmap",
        .loginEmail = "alice@example.test",
        .apiKey = "secret"};
    const auto result =
        QCoro::waitFor(mutation.update(settings, "a1",
                                       {.accountId = "a1",
                                        .event = acknowledged,
                                        .base = cachedBase(connection, "a1", acknowledged),
                                        .operationGroupId = std::nullopt,
                                        .ifInState = std::nullopt,
                                        .materialization = std::nullopt}));

    REQUIRE(std::holds_alternative<javelin::jmap::calendar::CommittedMutation>(result));
    assertOccurrencesPreserved();
    const auto cached = calendars.findEvent("a1", recurring.id);
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::calendar::CalendarEvent>>(cached));
    const auto& cachedEvent =
        std::get<std::optional<javelin::jmap::calendar::CalendarEvent>>(cached);
    REQUIRE(cachedEvent.has_value());
    REQUIRE(cachedEvent->alerts.at("reminder").acknowledged.has_value());
    CHECK(cachedEvent->alerts.at("reminder").acknowledged->value == "2026-09-01T13:50:00Z");

    transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
        .methodResponses =
            {{.name = "CalendarEvent/set",
              .arguments =
                  R"({"accountId":"a1","oldState":"event-2-state","newState":"event-2-state","created":{},"updated":{},"destroyed":[],"notCreated":{},"notUpdated":{"event-1":{"type":"forbidden","description":"read only"}},"notDestroyed":{}})",
              .callId = "calendar-event-set"}},
        .createdIds = std::nullopt,
        .sessionState = "session-recurring-rejected",
    });
    transport.beforeReturn = assertOccurrencesPreserved;
    auto rejectedAcknowledgement = acknowledged;
    rejectedAcknowledgement.alerts.at("reminder").acknowledged =
        javelin::jmap::calendar::UtcInstant{.value = "2026-09-01T14:00:00Z"};
    const auto rejected = QCoro::waitFor(
        mutation.update(settings, "a1",
                        {.accountId = "a1",
                         .event = rejectedAcknowledgement,
                         .base = cachedBase(connection, "a1", rejectedAcknowledgement),
                         .operationGroupId = std::nullopt,
                         .ifInState = std::nullopt,
                         .materialization = std::nullopt}));

    REQUIRE(std::holds_alternative<javelin::jmap::OperationError>(rejected));
    CHECK(std::get<javelin::jmap::OperationError>(rejected).code ==
          javelin::jmap::OperationErrorCode::PermissionDenied);
    assertOccurrencesPreserved();
    const auto restored = calendars.findEvent("a1", recurring.id);
    REQUIRE(
        std::holds_alternative<std::optional<javelin::jmap::calendar::CalendarEvent>>(restored));
    const auto& restoredEvent =
        std::get<std::optional<javelin::jmap::calendar::CalendarEvent>>(restored);
    REQUIRE(restoredEvent.has_value());
    REQUIRE(restoredEvent->alerts.at("reminder").acknowledged.has_value());
    CHECK(restoredEvent->alerts.at("reminder").acknowledged->value == "2026-09-01T13:50:00Z");

    transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
        .methodResponses =
            {{.name = "CalendarEvent/set",
              .arguments =
                  R"({"accountId":"a1","oldState":"event-2-state","newState":"event-2-state","created":{},"updated":{},"destroyed":[],"notCreated":{},"notUpdated":{"event-1":{"type":"forbidden","description":"read only"}},"notDestroyed":{}})",
              .callId = "calendar-event-set"}},
        .createdIds = std::nullopt,
        .sessionState = "session-recurrence-removal-rejected",
    });
    transport.beforeReturn = assertOccurrencesPreserved;
    auto rejectedRecurrenceRemoval = *restoredEvent;
    rejectedRecurrenceRemoval.recurrenceRule.reset();
    const auto recurrenceRejected = QCoro::waitFor(
        mutation.update(settings, "a1",
                        {.accountId = "a1",
                         .event = rejectedRecurrenceRemoval,
                         .base = cachedBase(connection, "a1", rejectedRecurrenceRemoval),
                         .operationGroupId = std::nullopt,
                         .ifInState = std::nullopt,
                         .materialization = std::nullopt}));

    REQUIRE(std::holds_alternative<javelin::jmap::OperationError>(recurrenceRejected));
    CHECK(std::get<javelin::jmap::OperationError>(recurrenceRejected).code ==
          javelin::jmap::OperationErrorCode::PermissionDenied);
    assertOccurrencesPreserved();
    const auto recurrenceRestored = calendars.findEvent("a1", recurring.id);
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::calendar::CalendarEvent>>(
        recurrenceRestored));
    const auto& recurrenceRestoredEvent =
        std::get<std::optional<javelin::jmap::calendar::CalendarEvent>>(recurrenceRestored);
    REQUIRE(recurrenceRestoredEvent.has_value());
    REQUIRE(recurrenceRestoredEvent->recurrenceRule.has_value());
    CHECK(recurrenceRestoredEvent->recurrenceRule->interval == 3);

    transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
        .methodResponses =
            {{.name = "CalendarEvent/set",
              .arguments =
                  R"({"accountId":"a1","oldState":"event-2-state","newState":"event-3-state","created":{},"updated":{"event-1":null},"destroyed":[],"notCreated":{},"notUpdated":{},"notDestroyed":{}})",
              .callId = "calendar-event-set"},
             {.name = "CalendarEvent/get",
              .arguments =
                  R"({"accountId":"a1","state":"event-3-state","list":[{"@type":"Event","id":"event-1","uid":"uid-1","calendarIds":{"work":true},"title":"Water Softener Running","start":"2026-01-08T03:20:00","duration":"PT2H10M","timeZone":"Pacific/Auckland","showWithoutTime":false,"isDraft":false,"isOrigin":true,"recurrenceRule":{"@type":"RecurrenceRule","frequency":"daily","interval":3},"utcStart":"2026-01-07T14:20:00Z","utcEnd":"2026-01-07T16:30:00Z"}],"notFound":[]})",
              .callId = "calendar-event-derived-timing-get"}},
        .createdIds = std::nullopt,
        .sessionState = "session-recurring-timing-update",
    });
    transport.beforeReturn = assertOccurrencesPreserved;
    auto shiftedRecurring = *recurrenceRestoredEvent;
    shiftedRecurring.start = {.value = "2026-01-08T03:20:00"};
    const auto shifted =
        QCoro::waitFor(mutation.update(settings, "a1",
                                       {.accountId = "a1",
                                        .event = shiftedRecurring,
                                        .base = cachedBase(connection, "a1", shiftedRecurring),
                                        .operationGroupId = std::nullopt,
                                        .ifInState = std::nullopt,
                                        .materialization = std::nullopt}));

    REQUIRE(std::holds_alternative<javelin::jmap::calendar::CommittedMutation>(shifted));
    CHECK(std::get<javelin::jmap::calendar::CommittedMutation>(shifted)
              .receipt.incompleteMaterialization);
    assertOccurrenceRowsPreserved();
    assertWindowStale();
    const auto shiftedBase = calendars.findEvent("a1", recurring.id);
    REQUIRE(
        std::holds_alternative<std::optional<javelin::jmap::calendar::CalendarEvent>>(shiftedBase));
    const auto& shiftedBaseEvent =
        std::get<std::optional<javelin::jmap::calendar::CalendarEvent>>(shiftedBase);
    REQUIRE(shiftedBaseEvent.has_value());
    REQUIRE(shiftedBaseEvent->utcStart.has_value());
    REQUIRE(shiftedBaseEvent->utcEnd.has_value());
    CHECK(shiftedBaseEvent->utcStart->value == "2026-01-07T14:20:00Z");
    CHECK(shiftedBaseEvent->utcEnd->value == "2026-01-07T16:30:00Z");

    transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
        .methodResponses =
            {{.name = "CalendarEvent/set",
              .arguments =
                  R"({"accountId":"a1","oldState":"event-3-state","newState":"event-4-state","created":{},"updated":{"event-1":null},"destroyed":[],"notCreated":{},"notUpdated":{},"notDestroyed":{}})",
              .callId = "calendar-event-set"}},
        .createdIds = std::nullopt,
        .sessionState = "session-recurrence-removal-accepted",
    });
    transport.beforeReturn = [&]
    {
        assertOccurrenceRowsPreserved();
        assertWindowStale();
    };
    auto stoppedRecurring = *shiftedBaseEvent;
    stoppedRecurring.recurrenceRule.reset();
    const auto stopped =
        QCoro::waitFor(mutation.update(settings, "a1",
                                       {.accountId = "a1",
                                        .event = stoppedRecurring,
                                        .base = cachedBase(connection, "a1", stoppedRecurring),
                                        .operationGroupId = std::nullopt,
                                        .ifInState = std::nullopt,
                                        .materialization = std::nullopt}));

    REQUIRE(std::holds_alternative<javelin::jmap::calendar::CommittedMutation>(stopped));
    CHECK_FALSE(std::get<javelin::jmap::calendar::CommittedMutation>(stopped)
                    .receipt.incompleteMaterialization);
    REQUIRE(transport.requests.back().envelope.methodCalls.size() == 1);
    CHECK(transport.requests.back().envelope.methodCalls.front().name == "CalendarEvent/set");
    const auto stoppedBase = calendars.findEvent("a1", recurring.id);
    REQUIRE(
        std::holds_alternative<std::optional<javelin::jmap::calendar::CalendarEvent>>(stoppedBase));
    const auto& stoppedBaseEvent =
        std::get<std::optional<javelin::jmap::calendar::CalendarEvent>>(stoppedBase);
    REQUIRE(stoppedBaseEvent.has_value());
    CHECK_FALSE(stoppedBaseEvent->recurrenceRule.has_value());

    assertWindowStale();

    const auto baseSnapshot = calendars.loadRangeSnapshot("a1", {.value = "2026-01-08T00:00:00"},
                                                          {.value = "2026-01-09T00:00:00"}, zone);
    REQUIRE(std::holds_alternative<javelin::jmap::cache::CalendarWindow>(baseSnapshot));
    const auto& stoppedBaseWindow = std::get<javelin::jmap::cache::CalendarWindow>(baseSnapshot);
    REQUIRE(stoppedBaseWindow.occurrences.size() == 1);
    CHECK(stoppedBaseWindow.occurrences.front().eventId == recurring.id);
    CHECK_FALSE(stoppedBaseWindow.occurrences.front().recurrenceId.has_value());
    CHECK(stoppedBaseWindow.occurrences.front().localStart.value == "2026-01-08T03:20:00");

    REQUIRE_FALSE(calendars
                      .reconcileWindow({.accountId = "a1",
                                        .start = rangeStart,
                                        .end = rangeEnd,
                                        .displayTimeZone = zone,
                                        .queryState = "query-2",
                                        .eventState = "event-5-state",
                                        .events = {recurring},
                                        .occurrences = occurrences})
                      .has_value());
    transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
        .methodResponses =
            {{.name = "CalendarEvent/set",
              .arguments =
                  R"({"accountId":"a1","oldState":"event-5-state","newState":"event-6-state","created":{},"updated":{"event-1":null},"destroyed":[],"notCreated":{},"notUpdated":{},"notDestroyed":{}})",
              .callId = "calendar-event-set"}},
        .createdIds = std::nullopt,
        .sessionState = "session-recurrence-removal-superseded",
    });
    transport.beforeReturn = [&]
    {
        assertOccurrencesPreserved();
        auto newerRecurring = recurring;
        newerRecurring.title = "Newer recurring projection";
        auto transactionResult = javelin::jmap::cache::DatabaseTransaction::begin(
            connection, QStringLiteral("Project newer recurring calendar edit"));
        REQUIRE(
            std::holds_alternative<javelin::jmap::cache::DatabaseTransaction>(transactionResult));
        auto transaction =
            std::get<javelin::jmap::cache::DatabaseTransaction>(std::move(transactionResult));
        REQUIRE_FALSE(
            calendars.projectEvents(transaction, "a1", "event-5-state", {newerRecurring}, {}, {})
                .has_value());
        REQUIRE_FALSE(transaction.commit().has_value());
    };
    auto supersededRemoval = recurring;
    supersededRemoval.recurrenceRule.reset();
    const auto superseded =
        QCoro::waitFor(mutation.update(settings, "a1",
                                       {.accountId = "a1",
                                        .event = supersededRemoval,
                                        .base = cachedBase(connection, "a1", supersededRemoval),
                                        .operationGroupId = std::nullopt,
                                        .ifInState = std::nullopt,
                                        .materialization = std::nullopt}));

    REQUIRE(std::holds_alternative<javelin::jmap::calendar::CommittedMutation>(superseded));
    assertOccurrencesPreserved();
    const auto newerBase = calendars.findEvent("a1", recurring.id);
    REQUIRE(
        std::holds_alternative<std::optional<javelin::jmap::calendar::CalendarEvent>>(newerBase));
    const auto& newerBaseEvent =
        std::get<std::optional<javelin::jmap::calendar::CalendarEvent>>(newerBase);
    REQUIRE(newerBaseEvent.has_value());
    CHECK(newerBaseEvent->title == "Newer recurring projection");
    REQUIRE(newerBaseEvent->recurrenceRule.has_value());
}

TEST_CASE("calendar refresh recovers a recurring base omitted by the bounded base query",
          "[jmap][calendar][service][recurrence]")
{
    ensureApplication();
    QTemporaryDir directory;
    REQUIRE(directory.isValid());
    auto opened = javelin::jmap::cache::DatabaseConnection::open(
        {.connectionName = QStringLiteral("calendar-service-recover-base"),
         .databasePath = directory.filePath(QStringLiteral("cache.sqlite3"))});
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(opened));
    auto connection = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));
    javelin::jmap::cache::SessionRepository sessions{connection};
    if (const auto error = sessions.replace("a1", session()))
        FAIL(error->message.toStdString());

    const javelin::jmap::calendar::VisibleInterval interval{
        .start = {.value = "2026-06-29T00:00:00"}, .end = {.value = "2026-08-10T00:00:00"}};
    const javelin::jmap::calendar::TimeZoneId zone{.value = "Pacific/Auckland"};
    javelin::jmap::cache::CalendarRepository calendars{connection};
    const javelin::jmap::calendar::Calendar work{
        .accountId = "a1",
        .id = "work",
        .name = "Work",
        .description = std::nullopt,
        .color = std::nullopt,
        .sortOrder = 0,
        .isSubscribed = true,
        .isVisible = true,
        .isDefault = true,
        .timeZone = std::nullopt,
        .defaultAlertsWithTime = {},
        .defaultAlertsWithoutTime = {},
        .myRights = {.mayReadFreeBusy = true,
                     .mayReadItems = true,
                     .mayWriteAll = true,
                     .mayWriteOwn = true,
                     .mayUpdatePrivate = true,
                     .mayRSVP = true,
                     .mayShare = false,
                     .mayDelete = false},
    };
    REQUIRE_FALSE(calendars.replaceCalendars("a1", "calendar-water", {work}).has_value());
    auto corrupted = event();
    corrupted.id = "base-water";
    corrupted.uid = "water-series-uid";
    corrupted.title = "Water Softener Running";
    corrupted.start = {.value = "2026-01-08T02:20:00"};
    corrupted.duration = {.value = "PT2H10M"};
    corrupted.recurrenceRule = javelin::jmap::calendar::RecurrenceRule{};
    corrupted.recurrenceRule->frequency = javelin::jmap::calendar::RecurrenceFrequency::Daily;
    corrupted.recurrenceRule->interval = 3;
    REQUIRE_FALSE(calendars
                      .reconcileWindow({
                          .accountId = "a1",
                          .start = interval.start,
                          .end = interval.end,
                          .displayTimeZone = zone,
                          .queryState = "corrupt-water-window",
                          .eventState = "event-water",
                          .events = {corrupted},
                          .occurrences = {{.accountId = "a1",
                                           .id = "base-water",
                                           .eventId = "base-water",
                                           .recurrenceId = std::nullopt,
                                           .localStart = {.value = "2026-07-01T02:20:00"},
                                           .localEnd = {.value = "2026-07-01T04:30:00"},
                                           .utcStart = std::nullopt,
                                           .utcEnd = std::nullopt,
                                           .allDay = false}},
                      })
                      .has_value());
    const auto beforeRepair =
        javelin::test::loadCurrentWindow(calendars, "a1", interval.start, interval.end, zone);
    REQUIRE(
        std::holds_alternative<std::optional<javelin::jmap::cache::CalendarWindow>>(beforeRepair));
    const auto& corruptWindow =
        std::get<std::optional<javelin::jmap::cache::CalendarWindow>>(beforeRepair);
    REQUIRE(corruptWindow.has_value());
    REQUIRE(corruptWindow->occurrences.size() == 1);
    CHECK_FALSE(corruptWindow->occurrences.front().recurrenceId.has_value());
    CHECK(corruptWindow->eventState == "event-water");

    FakeMethodTransport transport;
    transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
        .methodResponses =
            {{.name = "Calendar/get",
              .arguments =
                  R"({"accountId":"a1","state":"calendar-water","list":[{"id":"work","name":"Work","isSubscribed":true,"isVisible":true,"isDefault":true,"myRights":{"mayReadFreeBusy":true,"mayReadItems":true,"mayWriteAll":true,"mayWriteOwn":true,"mayUpdatePrivate":true,"mayRSVP":true,"mayShare":false,"mayDelete":false}}],"notFound":[]})",
              .callId = "calendar-get"},
             {.name = "CalendarEvent/query",
              .arguments =
                  R"({"accountId":"a1","queryState":"expanded-water","canCalculateChanges":false,"position":0,"ids":["synthetic-water"],"total":1})",
              .callId = "calendar-event-query"},
             {.name = "CalendarEvent/query",
              .arguments =
                  R"({"accountId":"a1","queryState":"base-water-missing","canCalculateChanges":false,"position":0,"ids":[],"total":0})",
              .callId = "calendar-base-event-query"}},
        .createdIds = std::nullopt,
        .sessionState = "session-water-query"});
    transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
        .methodResponses =
            {{.name = "CalendarEvent/get",
              .arguments =
                  R"({"accountId":"a1","state":"event-water","list":[{"@type":"Event","id":"synthetic-water","recurrenceId":"2026-07-01T02:20:00","uid":"water-series-uid","calendarIds":{"work":true},"title":"Water Softener Running","start":"2026-07-01T02:20:00","duration":"PT2H10M","timeZone":"Pacific/Auckland","showWithoutTime":false,"isDraft":false,"isOrigin":true}],"notFound":[]})",
              .callId = "calendar-event-get"}},
        .createdIds = std::nullopt,
        .sessionState = "session-water-expanded-get"});
    transport.results.push_back(
        javelin::test::withCalendarEventTimings(javelin::jmap::api::ResponseEnvelope{
            .methodResponses =
                {{.name = "CalendarEvent/get",
                  .arguments =
                      R"({"accountId":"a1","state":"event-water","list":[],"notFound":[]})",
                  .callId = "calendar-base-event-get"}},
            .createdIds = std::nullopt,
            .sessionState = "session-water-empty-base-get"}));
    transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
        .methodResponses =
            {{.name = "CalendarEvent/query",
              .arguments =
                  R"({"accountId":"a1","queryState":"base-water-recovered","canCalculateChanges":false,"position":0,"ids":["base-water"],"total":1})",
              .callId = "calendar-base-event-recovery-query"}},
        .createdIds = std::nullopt,
        .sessionState = "session-water-recovery-query"});
    transport.results.push_back(
        javelin::test::withCalendarEventTimings(javelin::jmap::api::ResponseEnvelope{
            .methodResponses =
                {{.name = "CalendarEvent/get",
                  .arguments =
                      R"({"accountId":"a1","state":"event-water","list":[{"@type":"Event","id":"base-water","uid":"water-series-uid","calendarIds":{"work":true},"title":"Water Softener Running","start":"2026-01-08T02:20:00","duration":"PT2H10M","timeZone":"Pacific/Auckland","showWithoutTime":false,"isDraft":false,"isOrigin":true,"recurrenceRule":{"@type":"RecurrenceRule","frequency":"daily","interval":3}}],"notFound":[]})",
                  .callId = "calendar-base-event-recovery-get"}},
            .createdIds = std::nullopt,
            .sessionState = "session-water-recovery-get"}));

    javelin::jmap::calendar::CalendarCacheReader reader{connection};
    javelin::jmap::calendar::CalendarProtocolClient protocol{connection, transport};
    javelin::jmap::calendar::CalendarSyncEngine sync{connection, protocol};
    javelin::jmap::calendar::CalendarMutationEngine mutation{connection, protocol, sync, reader};
    const auto refreshed =
        QCoro::waitFor(sync.refresh({.sessionUrl = "https://example.test/.well-known/jmap",
                                     .loginEmail = "alice@example.test",
                                     .apiKey = "secret"},
                                    "a1", interval, zone));

    REQUIRE(std::holds_alternative<javelin::jmap::calendar::RefreshedRange>(refreshed));
    const auto loaded =
        javelin::test::loadCurrentWindow(calendars, "a1", interval.start, interval.end, zone);
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::cache::CalendarWindow>>(loaded));
    const auto& window = std::get<std::optional<javelin::jmap::cache::CalendarWindow>>(loaded);
    REQUIRE(window.has_value());
    REQUIRE(window->events.size() == 1);
    CHECK(window->events.front().id == "base-water");
    CHECK(window->events.front().title == "Water Softener Running");
    REQUIRE(window->occurrences.size() == 1);
    CHECK(window->occurrences.front().eventId == "base-water");
    REQUIRE(window->occurrences.front().recurrenceId.has_value());
    CHECK(window->occurrences.front().recurrenceId->value == "2026-07-01T02:20:00");
    CHECK(window->occurrences.front().localStart.value == "2026-07-01T02:20:00");
    CHECK(window->eventState == "event-water");
    REQUIRE(transport.requests.size() == 5);
    REQUIRE(transport.requests[1].envelope.methodCalls.size() == 1);
    CHECK(transport.requests[1].envelope.methodCalls.front().arguments.find(R"("properties":[)") !=
          std::string::npos);
    CHECK(transport.requests[1].envelope.methodCalls.front().arguments.find(R"("baseEventId")") !=
          std::string::npos);
    CHECK(transport.requests[3].envelope.methodCalls.front().arguments.find(
              R"("uid":"water-series-uid")") != std::string::npos);
    CHECK(transport.requests[3].envelope.methodCalls.front().arguments.find(R"("after")") ==
          std::string::npos);
    CHECK(transport.requests[3].envelope.methodCalls.front().arguments.find(R"("before")") ==
          std::string::npos);
}

TEST_CASE("calendar edits send only the editor's changes over a concurrent refresh",
          "[jmap][calendar][service]")
{
    ensureApplication();
    QTemporaryDir directory;
    REQUIRE(directory.isValid());
    auto opened = javelin::jmap::cache::DatabaseConnection::open(
        {.connectionName = QStringLiteral("calendar-service-edit-base"),
         .databasePath = directory.filePath(QStringLiteral("cache.sqlite3"))});
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(opened));
    auto connection = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));
    javelin::jmap::cache::SessionRepository sessions{connection};
    if (const auto error = sessions.replace("a1", session()))
        FAIL(error->message.toStdString());

    javelin::jmap::cache::CalendarRepository calendars{connection};
    REQUIRE_FALSE(calendars
                      .replaceCalendars(
                          "a1", "calendar-state-1",
                          {javelin::jmap::calendar::Calendar{.accountId = "a1",
                                                             .id = "work",
                                                             .name = "Work",
                                                             .description = std::nullopt,
                                                             .color = std::nullopt,
                                                             .sortOrder = 0,
                                                             .isSubscribed = true,
                                                             .isVisible = true,
                                                             .isDefault = true,
                                                             .timeZone = std::nullopt,
                                                             .defaultAlertsWithTime = {},
                                                             .defaultAlertsWithoutTime = {},
                                                             .myRights = {.mayReadFreeBusy = true,
                                                                          .mayReadItems = true,
                                                                          .mayWriteAll = true,
                                                                          .mayWriteOwn = true,
                                                                          .mayUpdatePrivate = true,
                                                                          .mayRSVP = true,
                                                                          .mayShare = false,
                                                                          .mayDelete = false}}})
                      .has_value());

    // The editor opened on "Old"; a refresh then cached the organiser's rename to "Remote".
    auto base = event();
    base.title = "Old";
    base.description = "d";
    auto refreshed = base;
    refreshed.title = "Remote";
    REQUIRE_FALSE(
        calendars
            .reconcileWindow({.accountId = "a1",
                              .start = {.value = "2026-06-29T00:00:00"},
                              .end = {.value = "2026-08-10T00:00:00"},
                              .displayTimeZone = {.value = "Pacific/Auckland"},
                              .queryState = "query-state-1",
                              .eventState = "event-state-2",
                              .events = {refreshed},
                              .occurrences = {{.accountId = "a1",
                                               .id = "event-1",
                                               .eventId = "event-1",
                                               .recurrenceId = std::nullopt,
                                               .localStart = {.value = "2026-07-13T09:00:00"},
                                               .localEnd = {.value = "2026-07-13T10:00:00"},
                                               .utcStart = std::nullopt,
                                               .utcEnd = std::nullopt,
                                               .allDay = false}}})
            .has_value());

    FakeMethodTransport transport;
    transport.results.push_back(javelin::jmap::api::ResponseEnvelope{
        .methodResponses =
            {{.name = "CalendarEvent/set",
              .arguments =
                  R"({"accountId":"a1","oldState":"event-state-2","newState":"event-state-3","created":{},"updated":{"event-1":null},"destroyed":[],"notCreated":{},"notUpdated":{},"notDestroyed":{}})",
              .callId = "calendar-event-set"}},
        .createdIds = std::nullopt,
        .sessionState = "session-2"});
    javelin::jmap::calendar::CalendarCacheReader reader{connection};
    javelin::jmap::calendar::CalendarProtocolClient protocol{connection, transport};
    javelin::jmap::calendar::CalendarSyncEngine sync{connection, protocol};
    javelin::jmap::calendar::CalendarMutationEngine mutation{connection, protocol, sync, reader};

    auto edited = base;
    edited.description = "edited";
    const auto result =
        QCoro::waitFor(mutation.update({.sessionUrl = "https://example.test/.well-known/jmap",
                                        .loginEmail = "alice@example.test",
                                        .apiKey = "secret"},
                                       "a1",
                                       {.accountId = "a1",
                                        .event = edited,
                                        .base = base,
                                        .operationGroupId = std::nullopt,
                                        .ifInState = std::nullopt,
                                        .materialization = std::nullopt}));

    REQUIRE(std::holds_alternative<javelin::jmap::calendar::CommittedMutation>(result));
    REQUIRE(transport.request.has_value());
    REQUIRE(transport.request->envelope.methodCalls.size() == 1);
    const auto& arguments = transport.request->envelope.methodCalls.front().arguments;
    CHECK(arguments.find(R"("update":{"event-1":{"description":"edited"}})") != std::string::npos);
    const auto accepted = calendars.findEvent("a1", "event-1");
    REQUIRE(
        std::holds_alternative<std::optional<javelin::jmap::calendar::CalendarEvent>>(accepted));
    const auto& acceptedEvent =
        std::get<std::optional<javelin::jmap::calendar::CalendarEvent>>(accepted);
    REQUIRE(acceptedEvent.has_value());
    CHECK(acceptedEvent->title == "Remote");
    CHECK(acceptedEvent->description == std::optional<std::string>{"edited"});
}
