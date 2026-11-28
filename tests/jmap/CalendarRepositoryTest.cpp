#include "jmap/cache/CalendarRepository.h"
#include "jmap/api/CalendarMethods.h"
#include "jmap/cache/CalendarInvitationRepository.h"
#include "jmap/cache/CalendarNotificationRepository.h"
#include "jmap/calendar/CalendarCacheReader.h"
#include "jmap/calendar/CalendarEventEditing.h"
#include "jmap/calendar/CalendarMutationJournal.h"

#include "CalendarWindowFixture.h"

#include <QCoreApplication>
#include <QSqlQuery>
#include <QTemporaryDir>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <memory>

namespace
{
    class ApplicationGuard
    {
      public:
        ApplicationGuard()
        {
            if (QCoreApplication::instance())
                return;
            static int argc = 1;
            static char name[] = "calendar-repository-test";
            static char* argv[] = {name, nullptr};
            m_application = std::make_unique<QCoreApplication>(argc, argv);
        }

      private:
        std::unique_ptr<QCoreApplication> m_application;
    };

    javelin::jmap::calendar::CalendarEvent event(std::string id, std::string start)
    {
        return {.accountId = "a1",
                .id = id,
                .baseEventId = std::nullopt,
                .recurrenceId = std::nullopt,
                .uid = "uid-" + id,
                .calendarIds = {{"work", true}},
                .title = "Event " + id,
                .description = std::nullopt,
                .locations = {},
                .start = {.value = std::move(start)},
                .duration = {.value = "PT1H"},
                .timeZone = javelin::jmap::calendar::TimeZoneId{.value = "Pacific/Auckland"},
                .showWithoutTime = false,
                .isDraft = false,
                .isOrigin = true,
                .useDefaultAlerts = false,
                .alerts = {},
                .utcStart = std::nullopt,
                .utcEnd = std::nullopt,
                .recurrenceRule = std::nullopt,
                .recurrenceOverrides = {},
                .attendees = {}};
    }

    javelin::jmap::calendar::Occurrence occurrence(const std::string& id, const std::string& start)
    {
        return {.accountId = "a1",
                .id = id,
                .eventId = id,
                .recurrenceId = std::nullopt,
                .localStart = {.value = start},
                .localEnd = {.value = start},
                .utcStart = std::nullopt,
                .utcEnd = std::nullopt,
                .allDay = false};
    }

    void retainForReminders(javelin::jmap::cache::DatabaseConnection& connection,
                            const std::vector<std::string>& occurrenceIds)
    {
        QSqlQuery horizon{connection.database()};
        REQUIRE(horizon.exec(QStringLiteral(
            "INSERT OR IGNORE INTO calendar_reminder_horizons(account_id,range_start,range_end,"
            "display_time_zone) VALUES('a1','2000-01-01T00:00:00','2100-01-01T00:00:00',"
            "'Etc/UTC')")));
        QSqlQuery membership{connection.database()};
        membership.prepare(QStringLiteral(
            "INSERT OR REPLACE INTO calendar_reminder_occurrences(account_id,occurrence_id,"
            "start_utc,end_utc) SELECT account_id,occurrence_id,start_utc,end_utc FROM "
            "calendar_occurrences WHERE account_id='a1' AND occurrence_id=:occurrence"));
        for (const auto& occurrenceId : occurrenceIds)
        {
            membership.bindValue(QStringLiteral(":occurrence"),
                                 QString::fromStdString(occurrenceId));
            REQUIRE(membership.exec());
            REQUIRE(membership.numRowsAffected() == 1);
        }
    }
} // namespace

TEST_CASE("calendar create and delete projections render effective state",
          "[jmap][calendar][cache]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    QTemporaryDir directory;
    REQUIRE(directory.isValid());
    auto opened = javelin::jmap::cache::DatabaseConnection::open(
        {.connectionName = QStringLiteral("calendar-object-projections"),
         .databasePath = directory.filePath(QStringLiteral("cache.sqlite3"))});
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(opened));
    auto connection = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));
    QSqlQuery account{connection.database()};
    REQUIRE(account.exec(QStringLiteral(
        "INSERT INTO accounts (account_id,email_address,session_url,is_primary) VALUES "
        "('a1','alice@example.test','https://example.test/jmap',1)")));
    javelin::jmap::cache::CalendarRepository repository{connection};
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
                     .mayDelete = true},
    };
    REQUIRE_FALSE(repository.replaceCalendars("a1", "c1", {work}).has_value());

    auto deleteResult = javelin::jmap::cache::DatabaseTransaction::begin(
        connection, QStringLiteral("Project Calendar deletion"));
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseTransaction>(deleteResult));
    auto deletion = std::get<javelin::jmap::cache::DatabaseTransaction>(std::move(deleteResult));
    REQUIRE_FALSE(
        repository.projectCalendarDeletion(deletion, "a1", "work", "delete-1").has_value());
    REQUIRE_FALSE(deletion.commit().has_value());
    auto listed = repository.listCalendars("a1");
    REQUIRE(std::holds_alternative<std::vector<javelin::jmap::calendar::Calendar>>(listed));
    CHECK(std::get<std::vector<javelin::jmap::calendar::Calendar>>(listed).empty());

    auto rejectResult = javelin::jmap::cache::DatabaseTransaction::begin(
        connection, QStringLiteral("Reject Calendar deletion"));
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseTransaction>(rejectResult));
    auto rejection = std::get<javelin::jmap::cache::DatabaseTransaction>(std::move(rejectResult));
    REQUIRE_FALSE(repository.clearCalendarDeletion(rejection, "delete-1").has_value());
    REQUIRE_FALSE(rejection.commit().has_value());
    listed = repository.listCalendars("a1");
    REQUIRE(std::get<std::vector<javelin::jmap::calendar::Calendar>>(listed).size() == 1);

    auto pending = work;
    pending.id = "pending-create";
    pending.name = "Projects";
    pending.isDefault = false;
    auto createResult = javelin::jmap::cache::DatabaseTransaction::begin(
        connection, QStringLiteral("Project Calendar creation"));
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseTransaction>(createResult));
    auto creation = std::get<javelin::jmap::cache::DatabaseTransaction>(std::move(createResult));
    REQUIRE_FALSE(repository.projectCalendarCreation(creation, "a1", "c1", pending).has_value());
    REQUIRE_FALSE(creation.commit().has_value());
    listed = repository.listCalendars("a1");
    REQUIRE(std::get<std::vector<javelin::jmap::calendar::Calendar>>(listed).size() == 2);

    auto acceptResult = javelin::jmap::cache::DatabaseTransaction::begin(
        connection, QStringLiteral("Accept Calendar creation"));
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseTransaction>(acceptResult));
    auto acceptance = std::get<javelin::jmap::cache::DatabaseTransaction>(std::move(acceptResult));
    REQUIRE_FALSE(
        repository
            .acceptProjectedCalendar(acceptance, "a1", "pending-create", "projects", "c2", false)
            .has_value());
    REQUIRE_FALSE(acceptance.commit().has_value());
    listed = repository.listCalendars("a1");
    const auto& accepted = std::get<std::vector<javelin::jmap::calendar::Calendar>>(listed);
    CHECK(std::ranges::find(accepted, "projects", &javelin::jmap::calendar::Calendar::id) !=
          accepted.end());
    CHECK(std::ranges::find(accepted, "pending-create", &javelin::jmap::calendar::Calendar::id) ==
          accepted.end());
}

TEST_CASE("calendar window freshness advances only from a known materialization state",
          "[jmap][calendar][cache][state]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    QTemporaryDir directory;
    REQUIRE(directory.isValid());
    auto opened = javelin::jmap::cache::DatabaseConnection::open(
        {.connectionName = QStringLiteral("calendar-window-state"),
         .databasePath = directory.filePath(QStringLiteral("cache.sqlite3"))});
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(opened));
    auto connection = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));
    QSqlQuery account{connection.database()};
    REQUIRE(account.exec(QStringLiteral(
        "INSERT INTO accounts (account_id,email_address,session_url,is_primary) VALUES "
        "('a1','alice@example.test','https://example.test/jmap',1)")));

    javelin::jmap::cache::CalendarRepository repository{connection};
    const javelin::jmap::calendar::TimeZoneId zone{.value = "Pacific/Auckland"};
    const javelin::jmap::cache::CalendarWindow known{
        .accountId = "a1",
        .start = {.value = "2026-09-01T00:00:00"},
        .end = {.value = "2026-10-01T00:00:00"},
        .displayTimeZone = zone,
        .queryState = "query-known",
        .eventState = "event-state-1",
        .events = {},
        .occurrences = {},
    };
    REQUIRE_FALSE(repository.reconcileWindow(known).has_value());

    QSqlQuery legacy{connection.database()};
    REQUIRE(legacy.exec(QStringLiteral(
        "INSERT INTO calendar_query_windows(account_id,range_start,range_end,display_time_zone,"
        "query_state,event_state,updated_at) VALUES('a1','2026-10-01T00:00:00',"
        "'2026-11-01T00:00:00','Pacific/Auckland','query-unknown',NULL,"
        "'2000-01-01T00:00:00.000Z')")));

    const auto stateAdvance = repository.advanceUnchangedEventState(
        "a1", "calendar-state-2", "event-state-1", "event-state-2");
    REQUIRE(std::holds_alternative<bool>(stateAdvance));
    CHECK(std::get<bool>(stateAdvance));
    // Advancing state leaves a window of unknown materialization state untouched.
    QSqlQuery retainedUnknown{connection.database()};
    REQUIRE(retainedUnknown.exec(QStringLiteral(
        "SELECT event_state,updated_at FROM calendar_query_windows WHERE account_id='a1' AND "
        "range_start='2026-10-01T00:00:00'")));
    REQUIRE(retainedUnknown.next());
    CHECK(retainedUnknown.value(0).isNull());
    CHECK(retainedUnknown.value(1).toString() == QStringLiteral("2000-01-01T00:00:00.000Z"));

    const auto advanced =
        javelin::test::loadCurrentWindow(repository, "a1", known.start, known.end, zone);
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::cache::CalendarWindow>>(advanced));
    const auto& advancedWindow =
        std::get<std::optional<javelin::jmap::cache::CalendarWindow>>(advanced);
    REQUIRE(advancedWindow.has_value());
    CHECK(advancedWindow->eventState == "event-state-2");

    const javelin::jmap::calendar::LocalDateTime unknownStart{.value = "2026-10-01T00:00:00"};
    const javelin::jmap::calendar::LocalDateTime unknownEnd{.value = "2026-11-01T00:00:00"};
    const auto unknown =
        javelin::test::loadCurrentWindow(repository, "a1", unknownStart, unknownEnd, zone);
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::cache::CalendarWindow>>(unknown));
    CHECK_FALSE(std::get<std::optional<javelin::jmap::cache::CalendarWindow>>(unknown).has_value());
    // The window with an unknown event state is not current, yet remains presentable.
    const auto unknownCached = repository.loadCachedWindow("a1", unknownStart, unknownEnd, zone);
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::cache::CachedCalendarWindow>>(
        unknownCached));
    const auto& unknownWindow =
        std::get<std::optional<javelin::jmap::cache::CachedCalendarWindow>>(unknownCached);
    REQUIRE(unknownWindow.has_value());
    CHECK(unknownWindow->freshness == javelin::jmap::cache::CalendarWindowFreshness::Stale);
}

TEST_CASE("stale calendar windows remain presentable until rematerialized",
          "[jmap][calendar][cache]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    QTemporaryDir directory;
    REQUIRE(directory.isValid());
    auto opened = javelin::jmap::cache::DatabaseConnection::open(
        {.connectionName = QStringLiteral("calendar-stale-window-presentation"),
         .databasePath = directory.filePath(QStringLiteral("cache.sqlite3"))});
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(opened));
    auto connection = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));
    QSqlQuery account{connection.database()};
    REQUIRE(account.exec(QStringLiteral(
        "INSERT INTO accounts (account_id,email_address,session_url,is_primary) VALUES "
        "('a1','alice@example.test','https://example.test/jmap',1)")));

    javelin::jmap::cache::CalendarRepository repository{connection};
    const javelin::jmap::calendar::TimeZoneId zone{.value = "Pacific/Auckland"};
    const javelin::jmap::calendar::LocalDateTime start{.value = "2026-11-01T00:00:00"};
    const javelin::jmap::calendar::LocalDateTime end{.value = "2026-12-01T00:00:00"};
    auto cachedEvent = event("event-1", "2026-11-23T09:00:00");
    cachedEvent.calendarIds.clear();
    REQUIRE_FALSE(repository
                      .reconcileWindow({
                          .accountId = "a1",
                          .start = start,
                          .end = end,
                          .displayTimeZone = zone,
                          .queryState = "query-state",
                          .eventState = "event-state-1",
                          .events = {cachedEvent},
                          .occurrences = {occurrence("event-1", "2026-11-23T09:00:00")},
                      })
                      .has_value());

    const auto current = repository.loadCachedWindow("a1", start, end, zone);
    REQUIRE(
        std::holds_alternative<std::optional<javelin::jmap::cache::CachedCalendarWindow>>(current));
    const auto& currentWindow =
        std::get<std::optional<javelin::jmap::cache::CachedCalendarWindow>>(current);
    REQUIRE(currentWindow.has_value());
    CHECK(currentWindow->freshness == javelin::jmap::cache::CalendarWindowFreshness::Current);

    // The account's CalendarEvent state moves on without rematerializing this window.
    auto transactionResult = javelin::jmap::cache::DatabaseTransaction::begin(
        connection, QStringLiteral("Advance CalendarEvent state past the window"));
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseTransaction>(transactionResult));
    auto transaction =
        std::get<javelin::jmap::cache::DatabaseTransaction>(std::move(transactionResult));
    REQUIRE_FALSE(
        repository.projectEvents(transaction, "a1", "event-state-2", {}, {}, {}).has_value());
    REQUIRE_FALSE(transaction.commit().has_value());

    const auto stale = repository.loadCachedWindow("a1", start, end, zone);
    REQUIRE(
        std::holds_alternative<std::optional<javelin::jmap::cache::CachedCalendarWindow>>(stale));
    const auto& staleWindow =
        std::get<std::optional<javelin::jmap::cache::CachedCalendarWindow>>(stale);
    REQUIRE(staleWindow.has_value());
    CHECK(staleWindow->freshness == javelin::jmap::cache::CalendarWindowFreshness::Stale);
    CHECK(staleWindow->window.eventState == "event-state-1");
    REQUIRE(staleWindow->window.occurrences.size() == 1);
    CHECK(staleWindow->window.occurrences.front().eventId == "event-1");
    REQUIRE(staleWindow->window.events.size() == 1);
    CHECK(staleWindow->window.events.front().title == "Event event-1");

    const auto currentOnly = javelin::test::loadCurrentWindow(repository, "a1", start, end, zone);
    REQUIRE(
        std::holds_alternative<std::optional<javelin::jmap::cache::CalendarWindow>>(currentOnly));
    CHECK_FALSE(
        std::get<std::optional<javelin::jmap::cache::CalendarWindow>>(currentOnly).has_value());

    const javelin::jmap::calendar::LocalDateTime uncachedStart{.value = "2027-01-01T00:00:00"};
    const javelin::jmap::calendar::LocalDateTime uncachedEnd{.value = "2027-02-01T00:00:00"};
    const auto uncached = repository.loadCachedWindow("a1", uncachedStart, uncachedEnd, zone);
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::cache::CachedCalendarWindow>>(
        uncached));
    CHECK_FALSE(
        std::get<std::optional<javelin::jmap::cache::CachedCalendarWindow>>(uncached).has_value());
}

TEST_CASE("calendar event row state mirrors the owned collection cursor",
          "[jmap][calendar][cache][state]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    QTemporaryDir directory;
    REQUIRE(directory.isValid());
    auto opened = javelin::jmap::cache::DatabaseConnection::open(
        {.connectionName = QStringLiteral("calendar-event-row-state"),
         .databasePath = directory.filePath(QStringLiteral("cache.sqlite3"))});
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(opened));
    auto connection = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));
    REQUIRE(QSqlQuery{connection.database()}.exec(QStringLiteral(
        "INSERT INTO accounts (account_id,email_address,session_url,is_primary) VALUES "
        "('a1','alice@example.test','https://example.test/jmap',1)")));

    javelin::jmap::cache::CalendarRepository repository{connection};
    auto reminderOnly = event("reminder-only", "2026-09-03T10:00:00");
    reminderOnly.calendarIds.clear();
    auto reminderOccurrence = occurrence("reminder-only", "2026-09-03T10:00:00");
    reminderOccurrence.localEnd = {.value = "2026-09-03T11:00:00"};
    REQUIRE_FALSE(repository
                      .reconcileReminderHorizon({
                          .accountId = "a1",
                          .start = {.value = "2026-09-01T00:00:00"},
                          .end = {.value = "2026-12-01T00:00:00"},
                          .displayTimeZone = {.value = "Pacific/Auckland"},
                          .eventState = "server-state-before-owned-cursor",
                          .events = {reminderOnly},
                          .occurrences = {reminderOccurrence},
                      })
                      .has_value());

    auto projected = event("e1", "2026-09-03T10:00:00");
    projected.calendarIds.clear();
    auto firstTransaction = javelin::jmap::cache::DatabaseTransaction::begin(
        connection, QStringLiteral("Project first calendar event state"));
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseTransaction>(firstTransaction));
    auto first = std::get<javelin::jmap::cache::DatabaseTransaction>(std::move(firstTransaction));
    REQUIRE_FALSE(
        repository.projectEvents(first, "a1", "cursor-1", {projected}, {}, {}).has_value());
    REQUIRE_FALSE(first.commit().has_value());

    projected.title = "Updated event";
    auto secondTransaction = javelin::jmap::cache::DatabaseTransaction::begin(
        connection, QStringLiteral("Project second calendar event state"));
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseTransaction>(secondTransaction));
    auto second = std::get<javelin::jmap::cache::DatabaseTransaction>(std::move(secondTransaction));
    REQUIRE_FALSE(
        repository.projectEvents(second, "a1", "cursor-2", {projected}, {}, {}).has_value());
    REQUIRE_FALSE(second.commit().has_value());

    const auto advanced =
        repository.advanceUnchangedEventState("a1", "calendar-3", "cursor-2", "cursor-3");
    REQUIRE(std::holds_alternative<bool>(advanced));
    CHECK(std::get<bool>(advanced));
    const auto stale =
        repository.advanceUnchangedEventState("a1", "calendar-4", "cursor-2", "cursor-4");
    REQUIRE(std::holds_alternative<bool>(stale));
    CHECK_FALSE(std::get<bool>(stale));

    QSqlQuery state{connection.database()};
    REQUIRE(state.exec(QStringLiteral(
        "SELECT e.state,s.state FROM calendar_events e JOIN calendar_state_tokens s ON "
        "s.account_id=e.account_id AND s.data_type='CalendarEvent' WHERE e.account_id='a1' AND "
        "e.event_id='e1'")));
    REQUIRE(state.next());
    CHECK(state.value(0).toString() == QStringLiteral("cursor-3"));
    CHECK(state.value(1).toString() == QStringLiteral("cursor-3"));

    QSqlQuery reminderState{connection.database()};
    REQUIRE(reminderState.exec(QStringLiteral(
        "SELECT state FROM calendar_events WHERE account_id='a1' AND event_id='reminder-only'")));
    REQUIRE(reminderState.next());
    CHECK(reminderState.value(0).isNull());

    const auto calendarState = repository.stateToken("a1", "Calendar");
    REQUIRE(std::holds_alternative<std::optional<std::string>>(calendarState));
    CHECK(std::get<std::optional<std::string>>(calendarState) ==
          std::optional<std::string>{"calendar-3"});
}

TEST_CASE("calendar projections attach new zoned occurrences only to comparable windows",
          "[jmap][calendar][cache][timezone]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    QTemporaryDir directory;
    REQUIRE(directory.isValid());
    auto opened = javelin::jmap::cache::DatabaseConnection::open(
        {.connectionName = QStringLiteral("calendar-projection-comparable-timezone"),
         .databasePath = directory.filePath(QStringLiteral("cache.sqlite3"))});
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(opened));
    auto connection = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));
    REQUIRE(QSqlQuery{connection.database()}.exec(QStringLiteral(
        "INSERT INTO accounts (account_id,email_address,session_url,is_primary) VALUES "
        "('a1','alice@example.test','https://example.test/jmap',1)")));

    javelin::jmap::cache::CalendarRepository repository{connection};
    const javelin::jmap::calendar::LocalDateTime start{.value = "2026-09-03T00:00:00"};
    const javelin::jmap::calendar::LocalDateTime end{.value = "2026-09-04T00:00:00"};
    for (const auto& zone : {std::string{"Pacific/Auckland"}, std::string{"America/Los_Angeles"}})
    {
        REQUIRE_FALSE(repository
                          .reconcileWindow({.accountId = "a1",
                                            .start = start,
                                            .end = end,
                                            .displayTimeZone = {.value = zone},
                                            .queryState = "query-" + zone,
                                            .eventState = "event-state-1",
                                            .events = {},
                                            .occurrences = {}})
                          .has_value());
    }

    auto projected = event("new-event", "2026-09-03T10:00:00");
    projected.calendarIds.clear();
    auto projectedOccurrence = occurrence("new-event", "2026-09-03T10:00:00");
    projectedOccurrence.localEnd = {.value = "2026-09-03T11:00:00"};
    auto transactionResult = javelin::jmap::cache::DatabaseTransaction::begin(
        connection, QStringLiteral("Project zoned calendar occurrence"));
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseTransaction>(transactionResult));
    auto transaction =
        std::get<javelin::jmap::cache::DatabaseTransaction>(std::move(transactionResult));
    REQUIRE_FALSE(repository
                      .projectEvents(transaction, "a1", "event-state-1", {projected},
                                     {projectedOccurrence}, {})
                      .has_value());
    REQUIRE_FALSE(transaction.commit().has_value());

    QSqlQuery memberships{connection.database()};
    REQUIRE(memberships.exec(QStringLiteral(
        "SELECT display_time_zone FROM calendar_window_occurrences WHERE account_id='a1' AND "
        "occurrence_id='new-event' ORDER BY display_time_zone")));
    REQUIRE(memberships.next());
    CHECK(memberships.value(0).toString() == QStringLiteral("Pacific/Auckland"));
    CHECK_FALSE(memberships.next());
}

TEST_CASE("calendar projections invalidate overlapping windows in incomparable display zones",
          "[jmap][calendar][cache][timezone]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    QTemporaryDir directory;
    REQUIRE(directory.isValid());
    auto opened = javelin::jmap::cache::DatabaseConnection::open(
        {.connectionName = QStringLiteral("calendar-projection-incomparable-timezone"),
         .databasePath = directory.filePath(QStringLiteral("cache.sqlite3"))});
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(opened));
    auto connection = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));
    REQUIRE(QSqlQuery{connection.database()}.exec(QStringLiteral(
        "INSERT INTO accounts (account_id,email_address,session_url,is_primary) VALUES "
        "('a1','alice@example.test','https://example.test/jmap',1)")));

    javelin::jmap::cache::CalendarRepository repository{connection};
    const javelin::jmap::calendar::LocalDateTime start{.value = "2026-09-03T00:00:00"};
    const javelin::jmap::calendar::LocalDateTime end{.value = "2026-09-04T00:00:00"};
    const javelin::jmap::calendar::LocalDateTime distantStart{.value = "2026-12-01T00:00:00"};
    const javelin::jmap::calendar::LocalDateTime distantEnd{.value = "2026-12-02T00:00:00"};
    const javelin::jmap::calendar::TimeZoneId auckland{.value = "Pacific/Auckland"};
    const javelin::jmap::calendar::TimeZoneId losAngeles{.value = "America/Los_Angeles"};
    const auto seedWindow = [&](const javelin::jmap::calendar::LocalDateTime& windowStart,
                                const javelin::jmap::calendar::LocalDateTime& windowEnd,
                                const javelin::jmap::calendar::TimeZoneId& zone)
    {
        REQUIRE_FALSE(repository
                          .reconcileWindow({.accountId = "a1",
                                            .start = windowStart,
                                            .end = windowEnd,
                                            .displayTimeZone = zone,
                                            .queryState = "query-" + zone.value,
                                            .eventState = "event-state-1",
                                            .events = {},
                                            .occurrences = {}})
                          .has_value());
    };
    seedWindow(start, end, auckland);
    seedWindow(start, end, losAngeles);
    seedWindow(distantStart, distantEnd, losAngeles);

    auto projected = event("new-event", "2026-09-03T10:00:00");
    projected.calendarIds.clear();
    auto projectedOccurrence = occurrence("new-event", "2026-09-03T10:00:00");
    projectedOccurrence.localEnd = {.value = "2026-09-03T11:00:00"};
    projectedOccurrence.utcStart = javelin::jmap::calendar::UtcInstant{"2026-09-02T22:00:00Z"};
    projectedOccurrence.utcEnd = javelin::jmap::calendar::UtcInstant{"2026-09-02T23:00:00Z"};
    auto transactionResult = javelin::jmap::cache::DatabaseTransaction::begin(
        connection, QStringLiteral("Project zoned calendar occurrence"));
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseTransaction>(transactionResult));
    auto transaction =
        std::get<javelin::jmap::cache::DatabaseTransaction>(std::move(transactionResult));
    REQUIRE_FALSE(repository
                      .projectEvents(transaction, "a1", "event-state-1", {projected},
                                     {projectedOccurrence}, {})
                      .has_value());
    REQUIRE_FALSE(transaction.commit().has_value());

    const auto freshness = [&](const javelin::jmap::calendar::LocalDateTime& windowStart,
                               const javelin::jmap::calendar::LocalDateTime& windowEnd,
                               const javelin::jmap::calendar::TimeZoneId& zone)
    {
        const auto loaded = repository.loadCachedWindow("a1", windowStart, windowEnd, zone);
        REQUIRE(std::holds_alternative<std::optional<javelin::jmap::cache::CachedCalendarWindow>>(
            loaded));
        const auto& window =
            std::get<std::optional<javelin::jmap::cache::CachedCalendarWindow>>(loaded);
        REQUIRE(window.has_value());
        return window->freshness;
    };
    // The comparable window gained the occurrence and stays exact.
    CHECK(freshness(start, end, auckland) ==
          javelin::jmap::cache::CalendarWindowFreshness::Current);
    // The overlapping window in another zone could not be updated, so it must revalidate.
    CHECK(freshness(start, end, losAngeles) ==
          javelin::jmap::cache::CalendarWindowFreshness::Stale);
    // A window that cannot overlap the occurrence in any zone is unaffected.
    CHECK(freshness(distantStart, distantEnd, losAngeles) ==
          javelin::jmap::cache::CalendarWindowFreshness::Current);
}

TEST_CASE("calendar projections attach floating occurrences to every overlapping display zone",
          "[jmap][calendar][cache][timezone]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    QTemporaryDir directory;
    REQUIRE(directory.isValid());
    auto opened = javelin::jmap::cache::DatabaseConnection::open(
        {.connectionName = QStringLiteral("calendar-projection-floating-timezone"),
         .databasePath = directory.filePath(QStringLiteral("cache.sqlite3"))});
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(opened));
    auto connection = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));
    REQUIRE(QSqlQuery{connection.database()}.exec(QStringLiteral(
        "INSERT INTO accounts (account_id,email_address,session_url,is_primary) VALUES "
        "('a1','alice@example.test','https://example.test/jmap',1)")));

    javelin::jmap::cache::CalendarRepository repository{connection};
    const javelin::jmap::calendar::LocalDateTime start{.value = "2026-09-03T00:00:00"};
    const javelin::jmap::calendar::LocalDateTime end{.value = "2026-09-04T00:00:00"};
    for (const auto& zone : {std::string{"Pacific/Auckland"}, std::string{"America/Los_Angeles"}})
    {
        REQUIRE_FALSE(repository
                          .reconcileWindow({.accountId = "a1",
                                            .start = start,
                                            .end = end,
                                            .displayTimeZone = {.value = zone},
                                            .queryState = "query-" + zone,
                                            .eventState = "event-state-1",
                                            .events = {},
                                            .occurrences = {}})
                          .has_value());
    }

    auto projected = event("floating-event", "2026-09-03T10:00:00");
    projected.calendarIds.clear();
    projected.timeZone.reset();
    auto projectedOccurrence = occurrence("floating-event", "2026-09-03T10:00:00");
    projectedOccurrence.localEnd = {.value = "2026-09-03T11:00:00"};
    auto transactionResult = javelin::jmap::cache::DatabaseTransaction::begin(
        connection, QStringLiteral("Project floating calendar occurrence"));
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseTransaction>(transactionResult));
    auto transaction =
        std::get<javelin::jmap::cache::DatabaseTransaction>(std::move(transactionResult));
    REQUIRE_FALSE(repository
                      .projectEvents(transaction, "a1", "event-state-1", {projected},
                                     {projectedOccurrence}, {})
                      .has_value());
    REQUIRE_FALSE(transaction.commit().has_value());

    QSqlQuery memberships{connection.database()};
    REQUIRE(memberships.exec(QStringLiteral(
        "SELECT display_time_zone FROM calendar_window_occurrences WHERE account_id='a1' AND "
        "occurrence_id='floating-event' ORDER BY display_time_zone")));
    REQUIRE(memberships.next());
    CHECK(memberships.value(0).toString() == QStringLiteral("America/Los_Angeles"));
    REQUIRE(memberships.next());
    CHECK(memberships.value(0).toString() == QStringLiteral("Pacific/Auckland"));
    CHECK_FALSE(memberships.next());
}

TEST_CASE("calendar projections relocate timed occurrences within a comparable timezone",
          "[jmap][calendar][cache][timezone]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    QTemporaryDir directory;
    REQUIRE(directory.isValid());
    auto opened = javelin::jmap::cache::DatabaseConnection::open(
        {.connectionName = QStringLiteral("calendar-projection-relocate-timezone"),
         .databasePath = directory.filePath(QStringLiteral("cache.sqlite3"))});
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(opened));
    auto connection = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));
    REQUIRE(QSqlQuery{connection.database()}.exec(QStringLiteral(
        "INSERT INTO accounts (account_id,email_address,session_url,is_primary) VALUES "
        "('a1','alice@example.test','https://example.test/jmap',1)")));

    javelin::jmap::cache::CalendarRepository repository{connection};
    auto projected = event("moving-event", "2026-09-03T10:00:00");
    projected.calendarIds.clear();
    auto projectedOccurrence = occurrence("moving-event", "2026-09-03T10:00:00");
    projectedOccurrence.localEnd = {.value = "2026-09-03T11:00:00"};
    REQUIRE_FALSE(repository
                      .reconcileWindow({
                          .accountId = "a1",
                          .start = {.value = "2026-09-03T00:00:00"},
                          .end = {.value = "2026-09-04T00:00:00"},
                          .displayTimeZone = {.value = "Pacific/Auckland"},
                          .queryState = "query-state-1",
                          .eventState = "event-state-1",
                          .events = {projected},
                          .occurrences = {projectedOccurrence},
                      })
                      .has_value());
    REQUIRE_FALSE(repository
                      .reconcileWindow({.accountId = "a1",
                                        .start = {.value = "2026-09-04T00:00:00"},
                                        .end = {.value = "2026-09-05T00:00:00"},
                                        .displayTimeZone = {.value = "Pacific/Auckland"},
                                        .queryState = "query-state-2",
                                        .eventState = "event-state-1",
                                        .events = {},
                                        .occurrences = {}})
                      .has_value());

    projected.start = {.value = "2026-09-04T10:00:00"};
    projectedOccurrence.localStart = projected.start;
    projectedOccurrence.localEnd = {.value = "2026-09-04T11:00:00"};
    auto transactionResult = javelin::jmap::cache::DatabaseTransaction::begin(
        connection, QStringLiteral("Relocate projected calendar occurrence"));
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseTransaction>(transactionResult));
    auto transaction =
        std::get<javelin::jmap::cache::DatabaseTransaction>(std::move(transactionResult));
    REQUIRE_FALSE(repository
                      .projectEvents(transaction, "a1", "event-state-1", {projected},
                                     {projectedOccurrence}, {})
                      .has_value());
    REQUIRE_FALSE(transaction.commit().has_value());

    QSqlQuery memberships{connection.database()};
    REQUIRE(memberships.exec(QStringLiteral(
        "SELECT range_start FROM calendar_window_occurrences WHERE account_id='a1' AND "
        "occurrence_id='moving-event' ORDER BY range_start")));
    REQUIRE(memberships.next());
    CHECK(memberships.value(0).toString() == QStringLiteral("2026-09-04T00:00:00"));
    CHECK_FALSE(memberships.next());
}

TEST_CASE("calendar projections preserve authoritative cross-timezone occurrence membership",
          "[jmap][calendar][cache][timezone]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    QTemporaryDir directory;
    REQUIRE(directory.isValid());
    auto opened = javelin::jmap::cache::DatabaseConnection::open(
        {.connectionName = QStringLiteral("calendar-projection-preserve-cross-timezone"),
         .databasePath = directory.filePath(QStringLiteral("cache.sqlite3"))});
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(opened));
    auto connection = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));
    REQUIRE(QSqlQuery{connection.database()}.exec(QStringLiteral(
        "INSERT INTO accounts (account_id,email_address,session_url,is_primary) VALUES "
        "('a1','alice@example.test','https://example.test/jmap',1)")));

    javelin::jmap::cache::CalendarRepository repository{connection};
    auto projected = event("cross-zone", "2026-09-03T10:00:00");
    projected.calendarIds.clear();
    auto projectedOccurrence = occurrence("cross-zone", "2026-09-03T10:00:00");
    projectedOccurrence.localEnd = {.value = "2026-09-03T11:00:00"};
    REQUIRE_FALSE(repository
                      .reconcileWindow({
                          .accountId = "a1",
                          .start = {.value = "2026-09-02T00:00:00"},
                          .end = {.value = "2026-09-04T00:00:00"},
                          .displayTimeZone = {.value = "America/Los_Angeles"},
                          .queryState = "query-state-1",
                          .eventState = "event-state-1",
                          .events = {projected},
                          .occurrences = {projectedOccurrence},
                      })
                      .has_value());

    projected.title = "Optimistically updated";
    auto transactionResult = javelin::jmap::cache::DatabaseTransaction::begin(
        connection, QStringLiteral("Project cross-timezone calendar occurrence"));
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseTransaction>(transactionResult));
    auto transaction =
        std::get<javelin::jmap::cache::DatabaseTransaction>(std::move(transactionResult));
    REQUIRE_FALSE(repository
                      .projectEvents(transaction, "a1", "event-state-1", {projected},
                                     {projectedOccurrence}, {})
                      .has_value());
    REQUIRE_FALSE(transaction.commit().has_value());

    QSqlQuery memberships{connection.database()};
    REQUIRE(memberships.exec(QStringLiteral(
        "SELECT display_time_zone FROM calendar_window_occurrences WHERE account_id='a1' AND "
        "occurrence_id='cross-zone' ORDER BY display_time_zone")));
    REQUIRE(memberships.next());
    CHECK(memberships.value(0).toString() == QStringLiteral("America/Los_Angeles"));
    CHECK_FALSE(memberships.next());
}

TEST_CASE("calendar projections preserve reminder ownership only while occurrence timing is stable",
          "[jmap][calendar][cache][notification]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    QTemporaryDir directory;
    REQUIRE(directory.isValid());
    auto opened = javelin::jmap::cache::DatabaseConnection::open(
        {.connectionName = QStringLiteral("calendar-projection-reminder-ownership"),
         .databasePath = directory.filePath(QStringLiteral("cache.sqlite3"))});
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(opened));
    auto connection = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));
    REQUIRE(QSqlQuery{connection.database()}.exec(QStringLiteral(
        "INSERT INTO accounts (account_id,email_address,session_url,is_primary) VALUES "
        "('a1','alice@example.test','https://example.test/jmap',1)")));

    javelin::jmap::cache::CalendarRepository repository{connection};
    auto projected = event("reminder-event", "2026-09-03T10:00:00");
    projected.calendarIds.clear();
    projected.utcStart = javelin::jmap::calendar::UtcInstant{.value = "2026-09-02T22:00:00Z"};
    projected.utcEnd = javelin::jmap::calendar::UtcInstant{.value = "2026-09-02T23:00:00Z"};
    auto projectedOccurrence = occurrence("reminder-event", "2026-09-03T10:00:00");
    projectedOccurrence.localEnd = {.value = "2026-09-03T11:00:00"};
    projectedOccurrence.utcStart = projected.utcStart;
    projectedOccurrence.utcEnd = projected.utcEnd;
    REQUIRE_FALSE(repository
                      .reconcileWindow({
                          .accountId = "a1",
                          .start = {.value = "2026-09-02T00:00:00"},
                          .end = {.value = "2026-09-04T00:00:00"},
                          .displayTimeZone = {.value = "Pacific/Auckland"},
                          .queryState = "query-state-1",
                          .eventState = "event-state-1",
                          .events = {projected},
                          .occurrences = {projectedOccurrence},
                      })
                      .has_value());
    REQUIRE_FALSE(repository
                      .reconcileReminderHorizon({
                          .accountId = "a1",
                          .start = {.value = "2026-09-02T00:00:00"},
                          .end = {.value = "2026-12-02T00:00:00"},
                          .displayTimeZone = {.value = "Pacific/Auckland"},
                          .eventState = "event-state-1",
                          .events = {projected},
                          .occurrences = {projectedOccurrence},
                      })
                      .has_value());

    projected.title = "Title-only edit";
    auto titleTransactionResult = javelin::jmap::cache::DatabaseTransaction::begin(
        connection, QStringLiteral("Project title-only calendar edit"));
    REQUIRE(
        std::holds_alternative<javelin::jmap::cache::DatabaseTransaction>(titleTransactionResult));
    auto titleTransaction =
        std::get<javelin::jmap::cache::DatabaseTransaction>(std::move(titleTransactionResult));
    REQUIRE_FALSE(repository
                      .projectEvents(titleTransaction, "a1", "event-state-1", {projected},
                                     {projectedOccurrence}, {})
                      .has_value());
    REQUIRE_FALSE(titleTransaction.commit().has_value());

    QSqlQuery reminder{connection.database()};
    REQUIRE(reminder.exec(QStringLiteral(
        "SELECT start_utc,end_utc FROM calendar_reminder_occurrences WHERE account_id='a1' AND "
        "occurrence_id='reminder-event'")));
    REQUIRE(reminder.next());
    CHECK(reminder.value(0).toString() == QStringLiteral("2026-09-02T22:00:00Z"));
    CHECK(reminder.value(1).toString() == QStringLiteral("2026-09-02T23:00:00Z"));
    CHECK_FALSE(reminder.next());

    projected.start = {.value = "2026-09-03T12:00:00"};
    projected.utcStart.reset();
    projected.utcEnd.reset();
    projectedOccurrence.localStart = projected.start;
    projectedOccurrence.localEnd = {.value = "2026-09-03T13:00:00"};
    projectedOccurrence.utcStart.reset();
    projectedOccurrence.utcEnd.reset();
    auto timingTransactionResult = javelin::jmap::cache::DatabaseTransaction::begin(
        connection, QStringLiteral("Project timing calendar edit"));
    REQUIRE(
        std::holds_alternative<javelin::jmap::cache::DatabaseTransaction>(timingTransactionResult));
    auto timingTransaction =
        std::get<javelin::jmap::cache::DatabaseTransaction>(std::move(timingTransactionResult));
    REQUIRE_FALSE(repository
                      .projectEvents(timingTransaction, "a1", "event-state-1", {projected},
                                     {projectedOccurrence}, {})
                      .has_value());
    REQUIRE_FALSE(timingTransaction.commit().has_value());

    QSqlQuery invalidatedReminder{connection.database()};
    REQUIRE(invalidatedReminder.exec(QStringLiteral(
        "SELECT COUNT(*) FROM calendar_reminder_occurrences WHERE account_id='a1' AND "
        "occurrence_id='reminder-event'")));
    REQUIRE(invalidatedReminder.next());
    CHECK(invalidatedReminder.value(0).toInt() == 0);
}

TEST_CASE("calendar reminder horizon derives UTC timing for floating occurrences",
          "[jmap][calendar][cache][notification][timezone]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    QTemporaryDir directory;
    REQUIRE(directory.isValid());
    auto opened = javelin::jmap::cache::DatabaseConnection::open(
        {.connectionName = QStringLiteral("calendar-reminder-floating-utc"),
         .databasePath = directory.filePath(QStringLiteral("cache.sqlite3"))});
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(opened));
    auto connection = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));
    REQUIRE(QSqlQuery{connection.database()}.exec(QStringLiteral(
        "INSERT INTO accounts (account_id,email_address,session_url,is_primary) VALUES "
        "('a1','alice@example.test','https://example.test/jmap',1)")));

    javelin::jmap::cache::CalendarRepository repository{connection};
    auto floating = event("floating-reminder", "2026-09-03T10:00:00");
    floating.calendarIds.clear();
    floating.timeZone.reset();
    auto floatingOccurrence = occurrence("floating-reminder", "2026-09-03T10:00:00");
    floatingOccurrence.localEnd = {.value = "2026-09-03T11:00:00"};
    REQUIRE_FALSE(repository
                      .reconcileReminderHorizon({
                          .accountId = "a1",
                          .start = {.value = "2026-09-01T00:00:00"},
                          .end = {.value = "2026-12-01T00:00:00"},
                          .displayTimeZone = {.value = "America/Los_Angeles"},
                          .eventState = "event-state-1",
                          .events = {floating},
                          .occurrences = {floatingOccurrence},
                      })
                      .has_value());

    QSqlQuery timing{connection.database()};
    REQUIRE(timing.exec(QStringLiteral(
        "SELECT start_utc,end_utc FROM calendar_reminder_occurrences WHERE account_id='a1' AND "
        "occurrence_id='floating-reminder'")));
    REQUIRE(timing.next());
    CHECK(timing.value(0).toString() == QStringLiteral("2026-09-03T17:00:00.000Z"));
    CHECK(timing.value(1).toString() == QStringLiteral("2026-09-03T18:00:00.000Z"));
}

TEST_CASE("calendar projection removes stale occurrences when replacement set is empty",
          "[jmap][calendar][cache][projection][notification]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    QTemporaryDir directory;
    REQUIRE(directory.isValid());
    auto opened = javelin::jmap::cache::DatabaseConnection::open(
        {.connectionName = QStringLiteral("calendar-projection-empty-replacement"),
         .databasePath = directory.filePath(QStringLiteral("cache.sqlite3"))});
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(opened));
    auto connection = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));
    REQUIRE(QSqlQuery{connection.database()}.exec(QStringLiteral(
        "INSERT INTO accounts (account_id,email_address,session_url,is_primary) VALUES "
        "('a1','alice@example.test','https://example.test/jmap',1)")));

    javelin::jmap::cache::CalendarRepository repository{connection};
    auto series = event("series", "2026-09-03T10:00:00");
    series.calendarIds.clear();
    series.recurrenceRule = javelin::jmap::calendar::RecurrenceRule{};
    auto expanded = occurrence("series-occurrence", "2026-09-03T10:00:00");
    expanded.eventId = "series";
    expanded.recurrenceId = javelin::jmap::calendar::LocalDateTime{.value = "2026-09-03T10:00:00"};
    expanded.localEnd = {.value = "2026-09-03T11:00:00"};
    REQUIRE_FALSE(repository
                      .reconcileWindow({
                          .accountId = "a1",
                          .start = {.value = "2026-09-01T00:00:00"},
                          .end = {.value = "2026-10-01T00:00:00"},
                          .displayTimeZone = {.value = "Pacific/Auckland"},
                          .queryState = "query-state-1",
                          .eventState = "event-state-1",
                          .events = {series},
                          .occurrences = {expanded},
                      })
                      .has_value());
    REQUIRE_FALSE(repository
                      .reconcileReminderHorizon({
                          .accountId = "a1",
                          .start = {.value = "2026-09-01T00:00:00"},
                          .end = {.value = "2026-12-01T00:00:00"},
                          .displayTimeZone = {.value = "Pacific/Auckland"},
                          .eventState = "event-state-1",
                          .events = {series},
                          .occurrences = {expanded},
                      })
                      .has_value());

    auto transactionResult = javelin::jmap::cache::DatabaseTransaction::begin(
        connection, QStringLiteral("Project empty recurring replacement"));
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseTransaction>(transactionResult));
    auto transaction =
        std::get<javelin::jmap::cache::DatabaseTransaction>(std::move(transactionResult));
    const std::array<std::string, 1> replacementEventIds{"series"};
    REQUIRE_FALSE(
        repository
            .projectEvents(transaction, "a1", "event-state-1", {series}, {}, {},
                           javelin::jmap::cache::CalendarEventStatePersistence::AdvanceCursor,
                           replacementEventIds)
            .has_value());
    REQUIRE_FALSE(transaction.commit().has_value());

    for (const auto& table :
         {QStringLiteral("calendar_occurrences"), QStringLiteral("calendar_window_occurrences"),
          QStringLiteral("calendar_reminder_occurrences")})
    {
        QSqlQuery remaining{connection.database()};
        REQUIRE(remaining.exec(
            QStringLiteral("SELECT COUNT(*) FROM %1 WHERE account_id='a1'").arg(table)));
        REQUIRE(remaining.next());
        CHECK(remaining.value(0).toInt() == 0);
    }
}

TEST_CASE("calendar reminder horizon survives presentation-window eviction",
          "[jmap][calendar][cache][notification]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    QTemporaryDir directory;
    REQUIRE(directory.isValid());
    auto opened = javelin::jmap::cache::DatabaseConnection::open(
        {.connectionName = QStringLiteral("calendar-reminder-horizon"),
         .databasePath = directory.filePath(QStringLiteral("cache.sqlite3"))});
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(opened));
    auto connection = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));
    QSqlQuery account{connection.database()};
    REQUIRE(account.exec(QStringLiteral(
        "INSERT INTO accounts (account_id,email_address,session_url,is_primary) VALUES "
        "('a1','alice@example.test','https://example.test/jmap',1)")));

    javelin::jmap::cache::CalendarRepository repository{connection};
    javelin::jmap::calendar::Calendar calendar{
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
    REQUIRE_FALSE(repository.replaceCalendars("a1", "calendar-state", {calendar}).has_value());
    QSqlQuery eventCursor{connection.database()};
    REQUIRE(eventCursor.exec(
        QStringLiteral("INSERT INTO calendar_state_tokens(account_id,data_type,state) VALUES "
                       "('a1','CalendarEvent','cursor-before-horizon')")));

    auto reminderEvent = event("reminder", "2026-09-03T10:00:00");
    reminderEvent.utcStart = javelin::jmap::calendar::UtcInstant{.value = "2026-09-02T22:00:00Z"};
    reminderEvent.utcEnd = javelin::jmap::calendar::UtcInstant{.value = "2026-09-02T23:00:00Z"};
    reminderEvent.alerts.emplace(
        "alert-1", javelin::jmap::calendar::Alert{
                       .id = "alert-1",
                       .action = "display",
                       .triggerKind = javelin::jmap::calendar::AlertTriggerKind::Offset,
                       .relativeTo = "start",
                       .offset = javelin::jmap::calendar::Duration{.value = "-PT10M"},
                       .when = std::nullopt,
                       .acknowledged = std::nullopt,
                   });
    auto reminderOccurrence = occurrence("reminder", "2026-09-03T10:00:00");
    reminderOccurrence.localEnd = {.value = "2026-09-03T11:00:00"};
    reminderOccurrence.utcStart = reminderEvent.utcStart;
    reminderOccurrence.utcEnd = reminderEvent.utcEnd;
    const javelin::jmap::cache::CalendarReminderHorizon horizon{
        .accountId = "a1",
        .start = {.value = "2026-09-02T00:00:00"},
        .end = {.value = "2026-12-02T00:00:00"},
        .displayTimeZone = {.value = "Pacific/Auckland"},
        .eventState = "event-state-1",
        .events = {reminderEvent},
        .occurrences = {reminderOccurrence},
    };
    REQUIRE_FALSE(repository.reconcileReminderHorizon(horizon).has_value());
    QSqlQuery retainedCursor{connection.database()};
    REQUIRE(retainedCursor.exec(
        QStringLiteral("SELECT state FROM calendar_state_tokens WHERE account_id='a1' AND "
                       "data_type='CalendarEvent'")));
    REQUIRE(retainedCursor.next());
    CHECK(retainedCursor.value(0).toString() == QStringLiteral("cursor-before-horizon"));
    QSqlQuery retainedEventState{connection.database()};
    REQUIRE(retainedEventState.exec(QStringLiteral(
        "SELECT state FROM calendar_events WHERE account_id='a1' AND event_id='reminder'")));
    REQUIRE(retainedEventState.next());
    CHECK(retainedEventState.value(0).toString() == QStringLiteral("cursor-before-horizon"));

    for (int index = 0; index < 13; ++index)
    {
        const auto month = QStringLiteral("%1").arg(index + 1, 2, 10, QLatin1Char('0'));
        const auto nextMonth = QStringLiteral("%1").arg(index + 2, 2, 10, QLatin1Char('0'));
        const auto start = index < 12 ? QStringLiteral("2025-%1-01T00:00:00").arg(month)
                                      : QStringLiteral("2026-01-01T00:00:00");
        const auto end = index < 11    ? QStringLiteral("2025-%1-01T00:00:00").arg(nextMonth)
                         : index == 11 ? QStringLiteral("2026-01-01T00:00:00")
                                       : QStringLiteral("2026-02-01T00:00:00");
        REQUIRE_FALSE(repository
                          .reconcileWindow({
                              .accountId = "a1",
                              .start = {.value = start.toStdString()},
                              .end = {.value = end.toStdString()},
                              .displayTimeZone = {.value = "Pacific/Auckland"},
                              .queryState = "query-" + std::to_string(index),
                              .eventState = "event-state-" + std::to_string(index + 2),
                              .events = {},
                              .occurrences = {},
                          })
                          .has_value());
    }

    QSqlQuery windowCount{connection.database()};
    REQUIRE(windowCount.exec(
        QStringLiteral("SELECT COUNT(*) FROM calendar_query_windows WHERE account_id='a1'")));
    REQUIRE(windowCount.next());
    CHECK(windowCount.value(0).toInt() == 12);

    QSqlQuery reminderCount{connection.database()};
    REQUIRE(reminderCount.exec(QStringLiteral(
        "SELECT COUNT(*) FROM calendar_reminder_occurrences WHERE account_id='a1' AND "
        "occurrence_id='reminder'")));
    REQUIRE(reminderCount.next());
    CHECK(reminderCount.value(0).toInt() == 1);

    javelin::jmap::cache::CalendarNotificationRepository notifications{connection};
    const auto claimed = notifications.claimDue(
        QDateTime::fromString(QStringLiteral("2026-09-02T21:55:00Z"), Qt::ISODate));
    REQUIRE(
        std::holds_alternative<std::vector<javelin::jmap::cache::CalendarNotificationCandidate>>(
            claimed));
    const auto& candidates =
        std::get<std::vector<javelin::jmap::cache::CalendarNotificationCandidate>>(claimed);
    REQUIRE(candidates.size() == 1);
    CHECK(candidates.front().eventId == "reminder");
}

TEST_CASE("calendar reminder timing is isolated from presentation timezone materialization",
          "[jmap][calendar][cache][notification][timezone]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    QTemporaryDir directory;
    REQUIRE(directory.isValid());
    auto opened = javelin::jmap::cache::DatabaseConnection::open(
        {.connectionName = QStringLiteral("calendar-reminder-timezone-isolation"),
         .databasePath = directory.filePath(QStringLiteral("cache.sqlite3"))});
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(opened));
    auto connection = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));
    REQUIRE(QSqlQuery{connection.database()}.exec(QStringLiteral(
        "INSERT INTO accounts (account_id,email_address,session_url,is_primary) VALUES "
        "('a1','alice@example.test','https://example.test/jmap',1)")));

    javelin::jmap::cache::CalendarRepository repository{connection};
    const javelin::jmap::calendar::Calendar calendar{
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
        .myRights = {.mayReadItems = true},
    };
    REQUIRE_FALSE(repository.replaceCalendars("a1", "calendar-state", {calendar}).has_value());

    auto floatingEvent = event("floating", "2026-09-03T10:00:00");
    floatingEvent.timeZone.reset();
    floatingEvent.alerts.emplace(
        "alert-1", javelin::jmap::calendar::Alert{
                       .id = "alert-1",
                       .action = "display",
                       .triggerKind = javelin::jmap::calendar::AlertTriggerKind::Offset,
                       .relativeTo = "start",
                       .offset = javelin::jmap::calendar::Duration{.value = "-PT10M"},
                       .when = std::nullopt,
                       .acknowledged = std::nullopt});
    auto reminderOccurrence = occurrence("floating", "2026-09-03T10:00:00");
    reminderOccurrence.localEnd = {.value = "2026-09-03T11:00:00"};
    reminderOccurrence.utcStart =
        javelin::jmap::calendar::UtcInstant{.value = "2026-09-02T22:00:00Z"};
    reminderOccurrence.utcEnd =
        javelin::jmap::calendar::UtcInstant{.value = "2026-09-02T23:00:00Z"};
    auto reminderEvent = floatingEvent;
    reminderEvent.utcStart = reminderOccurrence.utcStart;
    reminderEvent.utcEnd = reminderOccurrence.utcEnd;
    REQUIRE_FALSE(repository
                      .reconcileReminderHorizon({
                          .accountId = "a1",
                          .start = {.value = "2026-09-02T00:00:00"},
                          .end = {.value = "2026-12-02T00:00:00"},
                          .displayTimeZone = {.value = "Pacific/Auckland"},
                          .eventState = "event-state-1",
                          .events = {reminderEvent},
                          .occurrences = {reminderOccurrence},
                      })
                      .has_value());

    auto presentationOccurrence = reminderOccurrence;
    presentationOccurrence.utcStart =
        javelin::jmap::calendar::UtcInstant{.value = "2026-09-03T17:00:00Z"};
    presentationOccurrence.utcEnd =
        javelin::jmap::calendar::UtcInstant{.value = "2026-09-03T18:00:00Z"};
    auto presentationEvent = floatingEvent;
    presentationEvent.utcStart = presentationOccurrence.utcStart;
    presentationEvent.utcEnd = presentationOccurrence.utcEnd;
    REQUIRE_FALSE(repository
                      .reconcileWindow({
                          .accountId = "a1",
                          .start = {.value = "2026-09-03T00:00:00"},
                          .end = {.value = "2026-09-04T00:00:00"},
                          .displayTimeZone = {.value = "America/Los_Angeles"},
                          .queryState = "query-state-2",
                          .eventState = "event-state-2",
                          .events = {presentationEvent},
                          .occurrences = {presentationOccurrence},
                      })
                      .has_value());

    QSqlQuery timing{connection.database()};
    REQUIRE(timing.exec(
        QStringLiteral("SELECT o.start_utc,r.start_utc FROM calendar_occurrences o JOIN "
                       "calendar_reminder_occurrences r ON r.account_id=o.account_id AND "
                       "r.occurrence_id=o.occurrence_id WHERE o.account_id='a1' AND "
                       "o.occurrence_id='floating'")));
    REQUIRE(timing.next());
    CHECK(timing.value(0).toString() == QStringLiteral("2026-09-03T17:00:00Z"));
    CHECK(timing.value(1).toString() == QStringLiteral("2026-09-02T22:00:00Z"));

    javelin::jmap::cache::CalendarNotificationRepository notifications{connection};
    const auto claimed = notifications.claimDue(
        QDateTime::fromString(QStringLiteral("2026-09-02T21:55:00Z"), Qt::ISODate));
    REQUIRE(
        std::holds_alternative<std::vector<javelin::jmap::cache::CalendarNotificationCandidate>>(
            claimed));
    const auto& candidates =
        std::get<std::vector<javelin::jmap::cache::CalendarNotificationCandidate>>(claimed);
    REQUIRE(candidates.size() == 1);
    CHECK(candidates.front().eventId == "floating");
    CHECK(candidates.front().startsAt ==
          QDateTime::fromString(QStringLiteral("2026-09-02T22:00:00Z"), Qt::ISODate));
}

TEST_CASE("unchanged calendar state advancement preserves daemon reminder ownership",
          "[jmap][calendar][cache][notification][state]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    QTemporaryDir directory;
    REQUIRE(directory.isValid());
    auto opened = javelin::jmap::cache::DatabaseConnection::open(
        {.connectionName = QStringLiteral("calendar-reminder-state-advance"),
         .databasePath = directory.filePath(QStringLiteral("cache.sqlite3"))});
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(opened));
    auto connection = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));
    REQUIRE(QSqlQuery{connection.database()}.exec(QStringLiteral(
        "INSERT INTO accounts (account_id,email_address,session_url,is_primary) VALUES "
        "('a1','alice@example.test','https://example.test/jmap',1)")));

    javelin::jmap::cache::CalendarRepository repository{connection};
    const javelin::jmap::calendar::Calendar calendar{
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
    REQUIRE_FALSE(repository.replaceCalendars("a1", "calendar-state-1", {calendar}).has_value());

    const auto firstEvent = event("first", "2026-09-03T10:00:00");
    const auto secondEvent = event("second", "2026-10-03T10:00:00");
    auto firstOccurrence = occurrence("first", "2026-09-03T10:00:00");
    firstOccurrence.localEnd = {.value = "2026-09-03T11:00:00"};
    auto secondOccurrence = occurrence("second", "2026-10-03T10:00:00");
    secondOccurrence.localEnd = {.value = "2026-10-03T11:00:00"};
    REQUIRE_FALSE(repository
                      .reconcileReminderHorizon({
                          .accountId = "a1",
                          .start = {.value = "2026-09-02T00:00:00"},
                          .end = {.value = "2026-12-03T00:00:00"},
                          .displayTimeZone = {.value = "Pacific/Auckland"},
                          .eventState = "event-state-1",
                          .events = {firstEvent, secondEvent},
                          .occurrences = {firstOccurrence, secondOccurrence},
                      })
                      .has_value());
    REQUIRE_FALSE(repository
                      .reconcileWindow({
                          .accountId = "a1",
                          .start = {.value = "2026-09-01T00:00:00"},
                          .end = {.value = "2026-09-10T00:00:00"},
                          .displayTimeZone = {.value = "Pacific/Auckland"},
                          .queryState = "query-state-1",
                          .eventState = "event-state-1",
                          .events = {firstEvent},
                          .occurrences = {firstOccurrence},
                      })
                      .has_value());

    const auto advanced = repository.advanceUnchangedEventState("a1", "calendar-state-2",
                                                                "event-state-1", "event-state-2");
    REQUIRE(std::holds_alternative<bool>(advanced));
    CHECK(std::get<bool>(advanced));

    QSqlQuery reminderMembership{connection.database()};
    REQUIRE(reminderMembership.exec(QStringLiteral(
        "SELECT occurrence_id FROM calendar_reminder_occurrences WHERE account_id='a1' "
        "ORDER BY occurrence_id")));
    REQUIRE(reminderMembership.next());
    CHECK(reminderMembership.value(0).toString() == QStringLiteral("first"));
    REQUIRE(reminderMembership.next());
    CHECK(reminderMembership.value(0).toString() == QStringLiteral("second"));
    CHECK_FALSE(reminderMembership.next());

    QSqlQuery rowStates{connection.database()};
    REQUIRE(rowStates.exec(QStringLiteral(
        "SELECT DISTINCT state FROM calendar_events WHERE account_id='a1' ORDER BY state")));
    REQUIRE(rowStates.next());
    CHECK(rowStates.value(0).isNull());
    REQUIRE(rowStates.next());
    CHECK(rowStates.value(0).toString() == QStringLiteral("event-state-2"));
    CHECK_FALSE(rowStates.next());
}

TEST_CASE("calendar windows retain occurrences referenced by overlapping windows",
          "[jmap][calendar][cache]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    QTemporaryDir directory;
    REQUIRE(directory.isValid());
    auto opened = javelin::jmap::cache::DatabaseConnection::open(
        {.connectionName = QStringLiteral("calendar-window-overlap"),
         .databasePath = directory.filePath(QStringLiteral("cache.sqlite3"))});
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(opened));
    auto connection = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));
    QSqlQuery account{connection.database()};
    REQUIRE(account.exec(QStringLiteral(
        "INSERT INTO accounts (account_id,email_address,session_url,is_primary) VALUES "
        "('a1','alice@example.test','https://example.test/jmap',1)")));

    javelin::jmap::cache::CalendarRepository repository{connection};
    javelin::jmap::calendar::Calendar calendar{
        .accountId = "a1",
        .id = "work",
        .name = "Work",
        .description = std::nullopt,
        .color = "#2457a6",
        .sortOrder = 0,
        .isSubscribed = true,
        .isVisible = true,
        .isDefault = true,
        .timeZone = javelin::jmap::calendar::TimeZoneId{.value = "Pacific/Auckland"},
        .defaultAlertsWithTime = {},
        .defaultAlertsWithoutTime = {},
        .myRights = {.mayReadFreeBusy = true,
                     .mayReadItems = true,
                     .mayWriteAll = true,
                     .mayWriteOwn = true,
                     .mayUpdatePrivate = true,
                     .mayRSVP = true,
                     .mayShare = false,
                     .mayDelete = false}};
    REQUIRE_FALSE(repository.replaceCalendars("a1", "c1", {calendar}).has_value());
    REQUIRE_FALSE(repository.setCalendarVisible("a1", "work", false).has_value());
    auto hiddenCalendars = repository.listCalendars("a1");
    REQUIRE(
        std::holds_alternative<std::vector<javelin::jmap::calendar::Calendar>>(hiddenCalendars));
    REQUIRE(std::get<std::vector<javelin::jmap::calendar::Calendar>>(hiddenCalendars).size() == 1);
    CHECK_FALSE(std::get<std::vector<javelin::jmap::calendar::Calendar>>(hiddenCalendars)
                    .front()
                    .isVisible);
    auto serverChangedCalendar = calendar;
    serverChangedCalendar.isDefault = false;
    REQUIRE_FALSE(
        repository.replaceCalendars("a1", "c1-refreshed", {serverChangedCalendar}).has_value());
    hiddenCalendars = repository.listCalendars("a1");
    CHECK_FALSE(std::get<std::vector<javelin::jmap::calendar::Calendar>>(hiddenCalendars)
                    .front()
                    .isVisible);
    CHECK_FALSE(std::get<std::vector<javelin::jmap::calendar::Calendar>>(hiddenCalendars)
                    .front()
                    .isDefault);
    auto defaultTransactionResult = javelin::jmap::cache::DatabaseTransaction::begin(
        connection, QStringLiteral("Test server calendar default"));
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseTransaction>(
        defaultTransactionResult));
    auto defaultTransaction =
        std::get<javelin::jmap::cache::DatabaseTransaction>(std::move(defaultTransactionResult));
    REQUIRE_FALSE(
        repository.applyCalendarDefaults(defaultTransaction, "a1", "c1-default", {{"work", true}})
            .has_value());
    REQUIRE_FALSE(defaultTransaction.commit().has_value());
    hiddenCalendars = repository.listCalendars("a1");
    CHECK(std::get<std::vector<javelin::jmap::calendar::Calendar>>(hiddenCalendars)
              .front()
              .isDefault);

    const javelin::jmap::calendar::TimeZoneId zone{.value = "Pacific/Auckland"};
    const javelin::jmap::cache::CalendarWindow first{
        .accountId = "a1",
        .start = {.value = "2026-03-01T00:00:00"},
        .end = {.value = "2026-04-12T00:00:00"},
        .displayTimeZone = zone,
        .queryState = "q1",
        .eventState = "e1-state",
        .events = {event("e1", "2026-03-04T09:00:00"), event("e2", "2026-04-02T09:00:00")},
        .occurrences = {occurrence("e1", "2026-03-04T09:00:00"),
                        occurrence("e2", "2026-04-02T09:00:00")}};
    REQUIRE_FALSE(repository.reconcileWindow(first).has_value());
    const javelin::jmap::cache::CalendarWindow second{
        .accountId = "a1",
        .start = {.value = "2026-03-29T00:00:00"},
        .end = {.value = "2026-05-10T00:00:00"},
        .displayTimeZone = zone,
        .queryState = "q2",
        .eventState = "e1-state",
        .events = {event("e2", "2026-04-02T09:00:00")},
        .occurrences = {occurrence("e2", "2026-04-02T09:00:00")}};
    REQUIRE_FALSE(repository.reconcileWindow(second).has_value());

    const auto foundEvent = repository.findEvent("a1", "e1");
    REQUIRE(
        std::holds_alternative<std::optional<javelin::jmap::calendar::CalendarEvent>>(foundEvent));
    REQUIRE(
        std::get<std::optional<javelin::jmap::calendar::CalendarEvent>>(foundEvent).has_value());
    CHECK(std::get<std::optional<javelin::jmap::calendar::CalendarEvent>>(foundEvent)->title ==
          "Event e1");

    auto projectedEvent = event("e1", "2026-03-04T10:00:00");
    projectedEvent.title = "Projected event";
    auto projectedOccurrence = occurrence("e1", "2026-03-04T10:00:00");
    projectedOccurrence.localEnd = {.value = "2026-03-04T11:00:00"};
    auto projectResult = javelin::jmap::cache::DatabaseTransaction::begin(
        connection, QStringLiteral("Project calendar event"));
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseTransaction>(projectResult));
    auto projection = std::get<javelin::jmap::cache::DatabaseTransaction>(std::move(projectResult));
    REQUIRE_FALSE(repository
                      .projectEvents(projection, "a1", "e1-state", {projectedEvent},
                                     {projectedOccurrence}, {})
                      .has_value());
    REQUIRE_FALSE(projection.commit().has_value());
    const auto projectedWindow = javelin::test::loadCurrentWindow(repository, "a1", first.start,
                                                                  first.end, first.displayTimeZone);
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::cache::CalendarWindow>>(
        projectedWindow));
    const auto& projectedValue =
        std::get<std::optional<javelin::jmap::cache::CalendarWindow>>(projectedWindow);
    REQUIRE(projectedValue.has_value());
    REQUIRE(projectedValue->events.size() == 2);
    const auto projectedItem = std::ranges::find(projectedValue->events, "e1",
                                                 &javelin::jmap::calendar::CalendarEvent::id);
    REQUIRE(projectedItem != projectedValue->events.end());
    CHECK(projectedItem->title == "Projected event");
    const auto projectedInstance = std::ranges::find(projectedValue->occurrences, "e1",
                                                     &javelin::jmap::calendar::Occurrence::id);
    REQUIRE(projectedInstance != projectedValue->occurrences.end());
    CHECK(projectedInstance->localStart.value == "2026-03-04T10:00:00");

    auto journalEvent = projectedEvent;
    journalEvent.title = "Journal event";
    const auto baseDocument = javelin::jmap::api::serializeCalendarEventDocument(projectedEvent);
    const auto projectedDocument = javelin::jmap::api::serializeCalendarEventDocument(journalEvent);
    REQUIRE(baseDocument.has_value());
    REQUIRE(projectedDocument.has_value());
    const javelin::jmap::calendar::CalendarMutationRecord mutation{
        .mutationId = "calendar-update-1",
        .operationGroupId = std::nullopt,
        .accountId = "a1",
        .objectId = "e1",
        .creationId = std::nullopt,
        .kind = javelin::jmap::calendar::CalendarMutationKind::Update,
        .status = javelin::jmap::sync::MutationStatus::Pending,
        .requestedDocument = *projectedDocument,
        .baseDocument = *baseDocument,
        .projectedDocument = *projectedDocument,
        .baseState = "e1-state",
        .acceptedState = std::nullopt,
        .errorJson = std::nullopt,
    };
    javelin::jmap::calendar::CalendarMutationJournal journal{connection, repository};
    REQUIRE_FALSE(journal.queue({mutation}, "e1-state", {journalEvent}, {projectedOccurrence}, {})
                      .has_value());
    const auto journalRecords = journal.listForEvent("a1", "e1");
    REQUIRE(std::holds_alternative<std::vector<javelin::jmap::calendar::CalendarMutationRecord>>(
        journalRecords));
    REQUIRE(std::get<std::vector<javelin::jmap::calendar::CalendarMutationRecord>>(journalRecords)
                .size() == 1);
    CHECK(std::get<std::vector<javelin::jmap::calendar::CalendarMutationRecord>>(journalRecords)
              .front()
              .status == javelin::jmap::sync::MutationStatus::Pending);
    REQUIRE_FALSE(
        journal.transition({mutation}, javelin::jmap::sync::MutationStatus::InFlight).has_value());
    const auto journalProjected = repository.findEvent("a1", "e1");
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::calendar::CalendarEvent>>(
        journalProjected));
    REQUIRE(std::get<std::optional<javelin::jmap::calendar::CalendarEvent>>(journalProjected)
                .has_value());
    CHECK(
        std::get<std::optional<javelin::jmap::calendar::CalendarEvent>>(journalProjected)->title ==
        "Journal event");

    auto rollbackResult = javelin::jmap::cache::DatabaseTransaction::begin(
        connection, QStringLiteral("Rollback calendar projection"));
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseTransaction>(rollbackResult));
    auto rollback = std::get<javelin::jmap::cache::DatabaseTransaction>(std::move(rollbackResult));
    const std::array destroyed{std::string{"e2"}};
    REQUIRE_FALSE(
        repository.projectEvents(rollback, "a1", "e1-state", {}, {}, destroyed).has_value());
    rollback.rollback();
    const auto retainedEvent = repository.findEvent("a1", "e2");
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::calendar::CalendarEvent>>(
        retainedEvent));
    CHECK(
        std::get<std::optional<javelin::jmap::calendar::CalendarEvent>>(retainedEvent).has_value());

    auto refreshedFirst = first;
    refreshedFirst.queryState = "q3";
    refreshedFirst.events.clear();
    refreshedFirst.occurrences.clear();
    REQUIRE_FALSE(repository.reconcileWindow(refreshedFirst).has_value());

    const auto loadedSecond = javelin::test::loadCurrentWindow(repository, "a1", second.start,
                                                               second.end, second.displayTimeZone);
    REQUIRE(
        std::holds_alternative<std::optional<javelin::jmap::cache::CalendarWindow>>(loadedSecond));
    const auto& value = std::get<std::optional<javelin::jmap::cache::CalendarWindow>>(loadedSecond);
    REQUIRE(value.has_value());
    REQUIRE(value->occurrences.size() == 1);
    CHECK(value->occurrences.front().id == "e2");
    CHECK(value->eventState == "e1-state");

    const auto calendarState = repository.stateToken("a1", "Calendar");
    REQUIRE(std::holds_alternative<std::optional<std::string>>(calendarState));
    CHECK(std::get<std::optional<std::string>>(calendarState) ==
          std::optional<std::string>{"c1-default"});
    const auto eventState = repository.stateToken("a1", "CalendarEvent");
    REQUIRE(std::holds_alternative<std::optional<std::string>>(eventState));
    CHECK(std::get<std::optional<std::string>>(eventState) ==
          std::optional<std::string>{"e1-state"});

    QSqlQuery count{connection.database()};
    REQUIRE(count.exec(QStringLiteral("SELECT COUNT(*) FROM calendar_occurrences")));
    REQUIRE(count.next());
    CHECK(count.value(0).toInt() == 1);

    const auto advancedState =
        repository.advanceUnchangedEventState("a1", "c2", "e1-state", "e2-state");
    REQUIRE(std::holds_alternative<bool>(advancedState));
    CHECK(std::get<bool>(advancedState));
    const auto stateAdvancedFirst = javelin::test::loadCurrentWindow(
        repository, "a1", first.start, first.end, first.displayTimeZone);
    const auto stateAdvancedSecond = javelin::test::loadCurrentWindow(
        repository, "a1", second.start, second.end, second.displayTimeZone);
    REQUIRE(std::get<std::optional<javelin::jmap::cache::CalendarWindow>>(stateAdvancedFirst)
                .has_value());
    REQUIRE(std::get<std::optional<javelin::jmap::cache::CalendarWindow>>(stateAdvancedSecond)
                .has_value());
    CHECK(std::get<std::optional<javelin::jmap::cache::CalendarWindow>>(stateAdvancedFirst)
              ->eventState == "e2-state");
    CHECK(std::get<std::optional<javelin::jmap::cache::CalendarWindow>>(stateAdvancedSecond)
              ->eventState == "e2-state");

    REQUIRE(count.exec(
        QStringLiteral("UPDATE calendar_query_windows SET updated_at=CASE range_start WHEN "
                       "'2026-03-01T00:00:00' THEN '2000-01-01T00:00:00.000Z' ELSE "
                       "'2001-01-01T00:00:00.000Z' END")));
    const auto touchedFirst = javelin::test::loadCurrentWindow(repository, "a1", first.start,
                                                               first.end, first.displayTimeZone);
    REQUIRE(
        std::holds_alternative<std::optional<javelin::jmap::cache::CalendarWindow>>(touchedFirst));
    REQUIRE(
        std::get<std::optional<javelin::jmap::cache::CalendarWindow>>(touchedFirst).has_value());
    for (auto month = 1; month <= 11; ++month)
    {
        const auto start =
            QStringLiteral("2030-%1-01T00:00:00").arg(month, 2, 10, QLatin1Char('0'));
        const auto end = QStringLiteral("2030-%1-28T00:00:00").arg(month, 2, 10, QLatin1Char('0'));
        const javelin::jmap::cache::CalendarWindow window{.accountId = "a1",
                                                          .start = {.value = start.toStdString()},
                                                          .end = {.value = end.toStdString()},
                                                          .displayTimeZone = zone,
                                                          .queryState =
                                                              "bounded-" + std::to_string(month),
                                                          .eventState = "e2-state",
                                                          .events = {},
                                                          .occurrences = {}};
        REQUIRE_FALSE(repository.reconcileWindow(window).has_value());
    }

    const auto retainedFirst = javelin::test::loadCurrentWindow(repository, "a1", first.start,
                                                                first.end, first.displayTimeZone);
    REQUIRE(
        std::holds_alternative<std::optional<javelin::jmap::cache::CalendarWindow>>(retainedFirst));
    CHECK(std::get<std::optional<javelin::jmap::cache::CalendarWindow>>(retainedFirst).has_value());
    const auto evictedSecond = javelin::test::loadCurrentWindow(repository, "a1", second.start,
                                                                second.end, second.displayTimeZone);
    REQUIRE(
        std::holds_alternative<std::optional<javelin::jmap::cache::CalendarWindow>>(evictedSecond));
    CHECK_FALSE(
        std::get<std::optional<javelin::jmap::cache::CalendarWindow>>(evictedSecond).has_value());
    REQUIRE(count.exec(QStringLiteral("SELECT COUNT(*) FROM calendar_query_windows")));
    REQUIRE(count.next());
    CHECK(count.value(0).toInt() == 12);
}

TEST_CASE("calendar range snapshots do not depend on query-window membership",
          "[jmap][calendar][cache]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    QTemporaryDir directory;
    REQUIRE(directory.isValid());
    auto opened = javelin::jmap::cache::DatabaseConnection::open(
        {.connectionName = QStringLiteral("calendar-range-snapshot"),
         .databasePath = directory.filePath(QStringLiteral("cache.sqlite3"))});
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(opened));
    auto connection = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));
    REQUIRE(QSqlQuery{connection.database()}.exec(QStringLiteral(
        "INSERT INTO accounts (account_id,email_address,session_url,is_primary) VALUES "
        "('a1','alice@example.test','https://example.test/jmap',1)")));

    javelin::jmap::cache::CalendarRepository repository{connection};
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
                     .mayDelete = true},
    };
    REQUIRE_FALSE(repository.replaceCalendars("a1", "calendar-1", {work}).has_value());
    const javelin::jmap::calendar::TimeZoneId zone{.value = "Pacific/Auckland"};
    const javelin::jmap::cache::CalendarWindow window{
        .accountId = "a1",
        .start = {.value = "2026-08-01T00:00:00"},
        .end = {.value = "2026-09-01T00:00:00"},
        .displayTimeZone = zone,
        .queryState = "query-1",
        .eventState = "event-1",
        .events = {event("e1", "2026-08-15T09:00:00"), event("e2", "2026-08-15T11:00:00")},
        .occurrences = {occurrence("e1", "2026-08-15T09:00:00"),
                        occurrence("e2", "2026-08-15T11:00:00")},
    };
    REQUIRE_FALSE(repository.reconcileWindow(window).has_value());

    QSqlQuery clearMembership{connection.database()};
    REQUIRE(clearMembership.exec(QStringLiteral("DELETE FROM calendar_window_occurrences")));

    const auto exact =
        javelin::test::loadCurrentWindow(repository, "a1", window.start, window.end, zone);
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::cache::CalendarWindow>>(exact));
    REQUIRE(std::get<std::optional<javelin::jmap::cache::CalendarWindow>>(exact).has_value());
    CHECK(
        std::get<std::optional<javelin::jmap::cache::CalendarWindow>>(exact)->occurrences.empty());

    const auto snapshot = repository.loadRangeSnapshot("a1", {.value = "2026-08-15T00:00:00"},
                                                       {.value = "2026-08-16T00:00:00"}, zone);
    REQUIRE(std::holds_alternative<javelin::jmap::cache::CalendarWindow>(snapshot));
    const auto& range = std::get<javelin::jmap::cache::CalendarWindow>(snapshot);
    REQUIRE(range.events.size() == 2);
    REQUIRE(range.occurrences.size() == 2);
    CHECK(range.events[0].id == "e1");
    CHECK(range.events[1].id == "e2");
    CHECK(range.occurrences[0].eventId == "e1");
    CHECK(range.occurrences[1].eventId == "e2");
    CHECK(range.eventState == "event-1");
}

TEST_CASE("calendar reminders are claimed once and can be snoozed or dismissed",
          "[jmap][calendar][notification]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    QTemporaryDir directory;
    REQUIRE(directory.isValid());
    auto opened = javelin::jmap::cache::DatabaseConnection::open(
        {.connectionName = QStringLiteral("calendar-notification-state"),
         .databasePath = directory.filePath(QStringLiteral("cache.sqlite3"))});
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(opened));
    auto connection = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));
    REQUIRE(QSqlQuery{connection.database()}.exec(QStringLiteral(
        "INSERT INTO accounts (account_id,email_address,session_url,is_primary) VALUES "
        "('a1','alice@example.test','https://example.test/jmap',1)")));

    javelin::jmap::cache::CalendarRepository calendars{connection};
    javelin::jmap::calendar::Calendar calendar{
        .accountId = "a1",
        .id = "work",
        .name = "Work",
        .description = std::nullopt,
        .color = std::nullopt,
        .sortOrder = 0,
        .isSubscribed = true,
        .isVisible = true,
        .isDefault = true,
        .timeZone = javelin::jmap::calendar::TimeZoneId{.value = "Etc/UTC"},
        .defaultAlertsWithTime = {},
        .defaultAlertsWithoutTime = {},
        .myRights = {.mayReadFreeBusy = true, .mayReadItems = true}};
    calendar.defaultAlertsWithTime.emplace(
        "default-alert", javelin::jmap::calendar::Alert{
                             .id = "default-alert",
                             .action = "display",
                             .triggerKind = javelin::jmap::calendar::AlertTriggerKind::Offset,
                             .relativeTo = "start",
                             .offset = javelin::jmap::calendar::Duration{.value = "-PT10M"},
                             .when = std::nullopt,
                             .acknowledged = std::nullopt});
    REQUIRE_FALSE(calendars.replaceCalendars("a1", "c1", {calendar}).has_value());

    auto remindedEvent = event("event-1", "2026-07-18T10:00:00");
    remindedEvent.timeZone = javelin::jmap::calendar::TimeZoneId{.value = "Etc/UTC"};
    remindedEvent.utcStart = javelin::jmap::calendar::UtcInstant{.value = "2026-07-18T10:00:00Z"};
    remindedEvent.utcEnd = javelin::jmap::calendar::UtcInstant{.value = "2026-07-18T11:00:00Z"};
    remindedEvent.alerts.emplace(
        "alert-1", javelin::jmap::calendar::Alert{
                       .id = "alert-1",
                       .action = "display",
                       .triggerKind = javelin::jmap::calendar::AlertTriggerKind::Offset,
                       .relativeTo = "start",
                       .offset = javelin::jmap::calendar::Duration{.value = "-PT10M"},
                       .when = std::nullopt,
                       .acknowledged = std::nullopt});
    auto remindedOccurrence = occurrence("event-1", "2026-07-18T10:00:00");
    remindedOccurrence.localEnd = {.value = "2026-07-18T11:00:00"};
    remindedOccurrence.utcStart =
        javelin::jmap::calendar::UtcInstant{.value = "2026-07-18T10:00:00Z"};
    remindedOccurrence.utcEnd =
        javelin::jmap::calendar::UtcInstant{.value = "2026-07-18T11:00:00Z"};
    REQUIRE_FALSE(calendars
                      .reconcileWindow({.accountId = "a1",
                                        .start = {.value = "2026-07-01T00:00:00"},
                                        .end = {.value = "2026-08-01T00:00:00"},
                                        .displayTimeZone = {.value = "Etc/UTC"},
                                        .queryState = "q1",
                                        .eventState = "e1",
                                        .events = {remindedEvent},
                                        .occurrences = {remindedOccurrence}})
                      .has_value());

    javelin::jmap::cache::CalendarNotificationRepository notifications{connection};
    const QDateTime now =
        QDateTime::fromString(QStringLiteral("2026-07-18T10:05:00Z"), Qt::ISODate);
    const auto presentationOnly = notifications.claimDue(now);
    REQUIRE(
        std::holds_alternative<std::vector<javelin::jmap::cache::CalendarNotificationCandidate>>(
            presentationOnly));
    CHECK(
        std::get<std::vector<javelin::jmap::cache::CalendarNotificationCandidate>>(presentationOnly)
            .empty());
    retainForReminders(connection, {"event-1"});
    auto first = notifications.claimDue(now);
    REQUIRE(
        std::holds_alternative<std::vector<javelin::jmap::cache::CalendarNotificationCandidate>>(
            first));
    auto candidates =
        std::get<std::vector<javelin::jmap::cache::CalendarNotificationCandidate>>(first);
    REQUIRE(candidates.size() == 1);
    CHECK(candidates.front().title == "Event event-1");
    const auto originalTrigger =
        QDateTime::fromString(QStringLiteral("2026-07-18T09:50:00Z"), Qt::ISODate);
    CHECK(candidates.front().key ==
          "a1:event-1:alert-1:" + std::to_string(originalTrigger.toMSecsSinceEpoch()));
    CHECK(candidates.front().identityKey != candidates.front().key);
    CHECK(std::get<std::vector<javelin::jmap::cache::CalendarNotificationCandidate>>(
              notifications.claimDue(now))
              .empty());
    const auto duplicatePush = notifications.claimPushed(candidates.front().identityKey, now);
    REQUIRE(std::holds_alternative<javelin::jmap::cache::CalendarPushedAlertClaim>(duplicatePush));
    CHECK_FALSE(std::get<javelin::jmap::cache::CalendarPushedAlertClaim>(duplicatePush).claimed);
    REQUIRE_FALSE(
        notifications.markDelivered(candidates.front().key, candidates.front().identityKey, now)
            .has_value());

    REQUIRE_FALSE(notifications.snooze(candidates.front().key, now.addSecs(300)).has_value());
    CHECK(std::get<std::vector<javelin::jmap::cache::CalendarNotificationCandidate>>(
              notifications.claimDue(now.addSecs(299)))
              .empty());
    auto snoozed = notifications.claimDue(now.addSecs(300));
    REQUIRE(std::get<std::vector<javelin::jmap::cache::CalendarNotificationCandidate>>(snoozed)
                .size() == 1);
    REQUIRE_FALSE(
        notifications
            .markDelivered(candidates.front().key, candidates.front().identityKey, now.addSecs(300))
            .has_value());
    REQUIRE_FALSE(notifications.dismiss(candidates.front().key).has_value());
    CHECK(std::get<std::vector<javelin::jmap::cache::CalendarNotificationCandidate>>(
              notifications.claimDue(now.addSecs(600)))
              .empty());

    remindedEvent.alerts.at("alert-1").offset = javelin::jmap::calendar::Duration{.value = "-PT5M"};
    REQUIRE_FALSE(calendars
                      .reconcileWindow({.accountId = "a1",
                                        .start = {.value = "2026-07-01T00:00:00"},
                                        .end = {.value = "2026-08-01T00:00:00"},
                                        .displayTimeZone = {.value = "Etc/UTC"},
                                        .queryState = "q2",
                                        .eventState = "e2",
                                        .events = {remindedEvent},
                                        .occurrences = {remindedOccurrence}})
                      .has_value());
    CHECK(std::get<std::vector<javelin::jmap::cache::CalendarNotificationCandidate>>(
              notifications.claimDue(now.addSecs(600)))
              .size() == 1);

    remindedEvent.useDefaultAlerts = true;
    remindedEvent.alerts.clear();
    REQUIRE_FALSE(calendars
                      .reconcileWindow({.accountId = "a1",
                                        .start = {.value = "2026-07-01T00:00:00"},
                                        .end = {.value = "2026-08-01T00:00:00"},
                                        .displayTimeZone = {.value = "Etc/UTC"},
                                        .queryState = "q3",
                                        .eventState = "e3",
                                        .events = {remindedEvent},
                                        .occurrences = {remindedOccurrence}})
                      .has_value());
    const auto defaultReminder = notifications.claimDue(now.addSecs(600));
    REQUIRE(
        std::get<std::vector<javelin::jmap::cache::CalendarNotificationCandidate>>(defaultReminder)
            .size() == 1);
    CHECK(
        std::get<std::vector<javelin::jmap::cache::CalendarNotificationCandidate>>(defaultReminder)
            .front()
            .alertId == "default-alert");

    auto pushedEvent = event("event-2", "2026-07-18T10:00:00");
    pushedEvent.timeZone = javelin::jmap::calendar::TimeZoneId{.value = "Etc/UTC"};
    pushedEvent.utcStart = javelin::jmap::calendar::UtcInstant{.value = "2026-07-18T10:00:00Z"};
    pushedEvent.utcEnd = javelin::jmap::calendar::UtcInstant{.value = "2026-07-18T11:00:00Z"};
    pushedEvent.alerts.emplace("push-alert",
                               javelin::jmap::calendar::Alert{
                                   .id = "push-alert",
                                   .action = "display",
                                   .triggerKind = javelin::jmap::calendar::AlertTriggerKind::Offset,
                                   .relativeTo = "start",
                                   .offset = javelin::jmap::calendar::Duration{.value = "-PT10M"},
                                   .when = std::nullopt,
                                   .acknowledged = std::nullopt});
    const auto pushedIdentity = javelin::jmap::cache::calendarNotificationIdentityKey(
        "a1", "event-2", std::nullopt, "push-alert", originalTrigger);
    const auto pushedClaim = notifications.claimPushed(pushedIdentity, now);
    REQUIRE(std::holds_alternative<javelin::jmap::cache::CalendarPushedAlertClaim>(pushedClaim));
    REQUIRE(std::get<javelin::jmap::cache::CalendarPushedAlertClaim>(pushedClaim).claimed);
    REQUIRE_FALSE(notifications.markDelivered(pushedIdentity, pushedIdentity, now).has_value());

    auto pushedOccurrence = occurrence("event-2", "2026-07-18T10:00:00");
    pushedOccurrence.localEnd = {.value = "2026-07-18T11:00:00"};
    pushedOccurrence.utcStart =
        javelin::jmap::calendar::UtcInstant{.value = "2026-07-18T10:00:00Z"};
    pushedOccurrence.utcEnd = javelin::jmap::calendar::UtcInstant{.value = "2026-07-18T11:00:00Z"};
    REQUIRE_FALSE(calendars
                      .reconcileWindow({.accountId = "a1",
                                        .start = {.value = "2026-07-01T00:00:00"},
                                        .end = {.value = "2026-08-01T00:00:00"},
                                        .displayTimeZone = {.value = "Etc/UTC"},
                                        .queryState = "q4",
                                        .eventState = "e4",
                                        .events = {pushedEvent},
                                        .occurrences = {pushedOccurrence}})
                      .has_value());
    const auto afterPushMaterialization = notifications.claimDue(now.addSecs(600));
    const auto& afterPushCandidates =
        std::get<std::vector<javelin::jmap::cache::CalendarNotificationCandidate>>(
            afterPushMaterialization);
    CHECK(std::ranges::find(afterPushCandidates, "event-2",
                            &javelin::jmap::cache::CalendarNotificationCandidate::eventId) ==
          afterPushCandidates.end());
}

TEST_CASE("calendar default reminders keep related snoozes and unknown default triggers",
          "[jmap][calendar][notification]")
{
    using javelin::jmap::calendar::Alert;
    using javelin::jmap::calendar::AlertTriggerKind;
    ApplicationGuard application;
    Q_UNUSED(application);
    QTemporaryDir directory;
    REQUIRE(directory.isValid());
    auto opened = javelin::jmap::cache::DatabaseConnection::open(
        {.connectionName = QStringLiteral("calendar-notification-default-snooze"),
         .databasePath = directory.filePath(QStringLiteral("cache.sqlite3"))});
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(opened));
    auto connection = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));
    REQUIRE(QSqlQuery{connection.database()}.exec(QStringLiteral(
        "INSERT INTO accounts (account_id,email_address,session_url,is_primary) VALUES "
        "('a1','alice@example.test','https://example.test/jmap',1)")));

    const auto offsetAlert = [](std::string id, std::string offset)
    {
        return Alert{.id = id,
                     .action = "display",
                     .triggerKind = AlertTriggerKind::Offset,
                     .relativeTo = "start",
                     .offset = javelin::jmap::calendar::Duration{.value = std::move(offset)},
                     .when = std::nullopt,
                     .acknowledged = std::nullopt};
    };
    Alert unknownDefault{.id = "legacy",
                         .action = "display",
                         .triggerKind = AlertTriggerKind::Unknown,
                         .relativeTo = "start",
                         .offset = std::nullopt,
                         .when = std::nullopt,
                         .acknowledged = std::nullopt};
    javelin::jmap::cache::CalendarRepository calendars{connection};
    const javelin::jmap::calendar::Calendar calendar{
        .accountId = "a1",
        .id = "work",
        .name = "Work",
        .description = std::nullopt,
        .color = std::nullopt,
        .sortOrder = 0,
        .isSubscribed = true,
        .isVisible = true,
        .isDefault = true,
        .timeZone = javelin::jmap::calendar::TimeZoneId{.value = "Etc/UTC"},
        .defaultAlertsWithTime = {{"default-alert", offsetAlert("default-alert", "-PT10M")},
                                  {"legacy", unknownDefault}},
        .defaultAlertsWithoutTime = {},
        .myRights = {.mayReadFreeBusy = true, .mayReadItems = true}};
    REQUIRE_FALSE(calendars.replaceCalendars("a1", "c1", {calendar}).has_value());

    const auto listed = calendars.listCalendars("a1");
    REQUIRE(std::holds_alternative<std::vector<javelin::jmap::calendar::Calendar>>(listed));
    const auto& stored = std::get<std::vector<javelin::jmap::calendar::Calendar>>(listed);
    REQUIRE(stored.size() == 1);
    CHECK(stored.front().defaultAlertsWithTime == calendar.defaultAlertsWithTime);

    // The default fired at 09:50 and was snoozed (JMAP Calendars §6.3) until 10:02.
    auto snoozedEvent = event("event-1", "2026-07-18T10:00:00");
    snoozedEvent.timeZone = javelin::jmap::calendar::TimeZoneId{.value = "Etc/UTC"};
    snoozedEvent.utcStart = javelin::jmap::calendar::UtcInstant{.value = "2026-07-18T10:00:00Z"};
    snoozedEvent.utcEnd = javelin::jmap::calendar::UtcInstant{.value = "2026-07-18T11:00:00Z"};
    snoozedEvent.useDefaultAlerts = true;
    auto acknowledged = offsetAlert("default-alert", "-PT10M");
    acknowledged.acknowledged =
        javelin::jmap::calendar::UtcInstant{.value = "2026-07-18T09:51:00Z"};
    Alert snooze{.id = "snooze",
                 .action = "display",
                 .triggerKind = AlertTriggerKind::Absolute,
                 .relativeTo = "start",
                 .offset = std::nullopt,
                 .when = javelin::jmap::calendar::UtcInstant{.value = "2026-07-18T10:02:00Z"},
                 .acknowledged = std::nullopt};
    snooze.relatedTo = {{"default-alert", {{"snooze", true}}}};
    snoozedEvent.alerts = {{"default-alert", acknowledged},
                           {"snooze", snooze},
                           {"ignored", offsetAlert("ignored", "-PT5M")}};
    auto snoozedOccurrence = occurrence("event-1", "2026-07-18T10:00:00");
    snoozedOccurrence.localEnd = {.value = "2026-07-18T11:00:00"};
    snoozedOccurrence.utcStart =
        javelin::jmap::calendar::UtcInstant{.value = "2026-07-18T10:00:00Z"};
    snoozedOccurrence.utcEnd = javelin::jmap::calendar::UtcInstant{.value = "2026-07-18T11:00:00Z"};
    REQUIRE_FALSE(calendars
                      .reconcileWindow({.accountId = "a1",
                                        .start = {.value = "2026-07-01T00:00:00"},
                                        .end = {.value = "2026-08-01T00:00:00"},
                                        .displayTimeZone = {.value = "Etc/UTC"},
                                        .queryState = "q1",
                                        .eventState = "e1",
                                        .events = {snoozedEvent},
                                        .occurrences = {snoozedOccurrence}})
                      .has_value());
    retainForReminders(connection, {"event-1"});

    javelin::jmap::cache::CalendarNotificationRepository notifications{connection};
    const auto claimed = notifications.claimDue(
        QDateTime::fromString(QStringLiteral("2026-07-18T10:05:00Z"), Qt::ISODate));
    REQUIRE(
        std::holds_alternative<std::vector<javelin::jmap::cache::CalendarNotificationCandidate>>(
            claimed));
    const auto& candidates =
        std::get<std::vector<javelin::jmap::cache::CalendarNotificationCandidate>>(claimed);
    REQUIRE(candidates.size() == 1);
    CHECK(candidates.front().alertId == "snooze");

    const auto snoozeAlert = notifications.effectiveAlert("a1", snoozedEvent, "snooze");
    REQUIRE(std::holds_alternative<std::optional<Alert>>(snoozeAlert));
    CHECK(std::get<std::optional<Alert>>(snoozeAlert) == std::optional{snooze});
    const auto ignoredAlert = notifications.effectiveAlert("a1", snoozedEvent, "ignored");
    REQUIRE(std::holds_alternative<std::optional<Alert>>(ignoredAlert));
    CHECK_FALSE(std::get<std::optional<Alert>>(ignoredAlert).has_value());
    const auto defaultAlert = notifications.effectiveAlert("a1", snoozedEvent, "default-alert");
    REQUIRE(std::holds_alternative<std::optional<Alert>>(defaultAlert));
    REQUIRE(std::get<std::optional<Alert>>(defaultAlert).has_value());
    CHECK(std::get<std::optional<Alert>>(defaultAlert)->acknowledged == acknowledged.acknowledged);
}

TEST_CASE("calendar reminders use their actual trigger rather than occurrence start bounds",
          "[jmap][calendar][notification]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    QTemporaryDir directory;
    REQUIRE(directory.isValid());
    auto opened = javelin::jmap::cache::DatabaseConnection::open(
        {.connectionName = QStringLiteral("calendar-notification-trigger-time"),
         .databasePath = directory.filePath(QStringLiteral("cache.sqlite3"))});
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(opened));
    auto connection = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));
    REQUIRE(QSqlQuery{connection.database()}.exec(QStringLiteral(
        "INSERT INTO accounts (account_id,email_address,session_url,is_primary) VALUES "
        "('a1','alice@example.test','https://example.test/jmap',1)")));

    javelin::jmap::cache::CalendarRepository calendars{connection};
    const javelin::jmap::calendar::Calendar calendar{
        .accountId = "a1",
        .id = "work",
        .name = "Work",
        .description = std::nullopt,
        .color = std::nullopt,
        .sortOrder = 0,
        .isSubscribed = true,
        .isVisible = true,
        .isDefault = true,
        .timeZone = javelin::jmap::calendar::TimeZoneId{.value = "Etc/UTC"},
        .defaultAlertsWithTime = {},
        .defaultAlertsWithoutTime = {},
        .myRights = {.mayReadFreeBusy = true, .mayReadItems = true}};
    REQUIRE_FALSE(calendars.replaceCalendars("a1", "c1", {calendar}).has_value());

    auto longEvent = event("long-event", "2026-07-14T10:00:00");
    longEvent.timeZone = javelin::jmap::calendar::TimeZoneId{.value = "Etc/UTC"};
    longEvent.duration = {.value = "P4D"};
    longEvent.alerts.emplace("before-end",
                             javelin::jmap::calendar::Alert{
                                 .id = "before-end",
                                 .action = "display",
                                 .triggerKind = javelin::jmap::calendar::AlertTriggerKind::Offset,
                                 .relativeTo = "end",
                                 .offset = javelin::jmap::calendar::Duration{.value = "-PT10M"},
                                 .when = std::nullopt,
                                 .acknowledged = std::nullopt});
    auto longOccurrence = occurrence("long-event", "2026-07-14T10:00:00");
    longOccurrence.localEnd = {.value = "2026-07-18T10:00:00"};
    longOccurrence.utcStart = javelin::jmap::calendar::UtcInstant{.value = "2026-07-14T10:00:00Z"};
    longOccurrence.utcEnd = javelin::jmap::calendar::UtcInstant{.value = "2026-07-18T10:00:00Z"};

    auto absoluteEvent = event("future-event", "2028-07-18T10:00:00");
    absoluteEvent.timeZone = javelin::jmap::calendar::TimeZoneId{.value = "Etc/UTC"};
    absoluteEvent.useDefaultAlerts = false;
    absoluteEvent.alerts.emplace(
        "absolute",
        javelin::jmap::calendar::Alert{
            .id = "absolute",
            .action = "display",
            .triggerKind = javelin::jmap::calendar::AlertTriggerKind::Absolute,
            .relativeTo = "start",
            .offset = std::nullopt,
            .when = javelin::jmap::calendar::UtcInstant{.value = "2026-07-18T09:50:00Z"},
            .acknowledged = std::nullopt});
    auto firstFutureOccurrence = occurrence("future-event", "2028-07-18T10:00:00");
    firstFutureOccurrence.id = "future-event:first";
    firstFutureOccurrence.utcStart =
        javelin::jmap::calendar::UtcInstant{.value = "2028-07-18T10:00:00Z"};
    firstFutureOccurrence.utcEnd =
        javelin::jmap::calendar::UtcInstant{.value = "2028-07-18T11:00:00Z"};
    auto secondFutureOccurrence = firstFutureOccurrence;
    secondFutureOccurrence.id = "future-event:second";
    secondFutureOccurrence.localStart = {.value = "2028-07-19T10:00:00"};
    secondFutureOccurrence.localEnd = {.value = "2028-07-19T11:00:00"};
    secondFutureOccurrence.utcStart =
        javelin::jmap::calendar::UtcInstant{.value = "2028-07-19T10:00:00Z"};
    secondFutureOccurrence.utcEnd =
        javelin::jmap::calendar::UtcInstant{.value = "2028-07-19T11:00:00Z"};

    auto defaultlessEvent = event("defaultless-event", "2026-07-18T10:00:00");
    defaultlessEvent.timeZone = javelin::jmap::calendar::TimeZoneId{.value = "Etc/UTC"};
    defaultlessEvent.useDefaultAlerts = true;
    defaultlessEvent.alerts.emplace(
        "ignored-event-alert", javelin::jmap::calendar::Alert{
                                   .id = "ignored-event-alert",
                                   .action = "display",
                                   .triggerKind = javelin::jmap::calendar::AlertTriggerKind::Offset,
                                   .relativeTo = "start",
                                   .offset = javelin::jmap::calendar::Duration{.value = "-PT10M"},
                                   .when = std::nullopt,
                                   .acknowledged = std::nullopt});
    auto defaultlessOccurrence = occurrence("defaultless-event", "2026-07-18T10:00:00");
    defaultlessOccurrence.utcStart =
        javelin::jmap::calendar::UtcInstant{.value = "2026-07-18T10:00:00Z"};
    defaultlessOccurrence.utcEnd =
        javelin::jmap::calendar::UtcInstant{.value = "2026-07-18T11:00:00Z"};

    REQUIRE_FALSE(
        calendars
            .reconcileWindow({.accountId = "a1",
                              .start = {.value = "2026-01-01T00:00:00"},
                              .end = {.value = "2029-01-01T00:00:00"},
                              .displayTimeZone = {.value = "Etc/UTC"},
                              .queryState = "q1",
                              .eventState = "e1",
                              .events = {longEvent, absoluteEvent, defaultlessEvent},
                              .occurrences = {longOccurrence, firstFutureOccurrence,
                                              secondFutureOccurrence, defaultlessOccurrence}})
            .has_value());
    retainForReminders(connection, {"long-event", "future-event:first", "future-event:second",
                                    "defaultless-event"});

    javelin::jmap::cache::CalendarNotificationRepository notifications{connection};
    const auto trigger = QDateTime::fromString(QStringLiteral("2026-07-18T09:50:00Z"), Qt::ISODate);
    CHECK(std::get<std::vector<javelin::jmap::cache::CalendarNotificationCandidate>>(
              notifications.claimDue(trigger.addSecs(-1)))
              .empty());
    const auto due = notifications.claimDue(trigger);
    REQUIRE(
        std::holds_alternative<std::vector<javelin::jmap::cache::CalendarNotificationCandidate>>(
            due));
    const auto& candidates =
        std::get<std::vector<javelin::jmap::cache::CalendarNotificationCandidate>>(due);
    REQUIRE(candidates.size() == 2);
    CHECK(std::ranges::count(candidates, std::string{"before-end"},
                             &javelin::jmap::cache::CalendarNotificationCandidate::alertId) == 1);
    CHECK(std::ranges::count(candidates, std::string{"absolute"},
                             &javelin::jmap::cache::CalendarNotificationCandidate::alertId) == 1);
    CHECK(std::ranges::count(candidates, std::string{"ignored-event-alert"},
                             &javelin::jmap::cache::CalendarNotificationCandidate::alertId) == 0);
}

TEST_CASE("calendar invitations reconcile atomically and rejected RSVP does not alert twice",
          "[jmap][calendar][invitation][cache]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    QTemporaryDir directory;
    REQUIRE(directory.isValid());
    auto opened = javelin::jmap::cache::DatabaseConnection::open(
        {.connectionName = QStringLiteral("calendar-invitation-reconciliation"),
         .databasePath = directory.filePath(QStringLiteral("cache.sqlite3"))});
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseConnection>(opened));
    auto connection = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));
    QSqlQuery account{connection.database()};
    REQUIRE(account.exec(QStringLiteral(
        "INSERT INTO accounts (account_id,email_address,session_url,is_primary) VALUES "
        "('a1','alice@example.test','https://example.test/jmap',1)")));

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
        .timeZone = javelin::jmap::calendar::TimeZoneId{.value = "Pacific/Auckland"},
        .defaultAlertsWithTime = {},
        .defaultAlertsWithoutTime = {},
        .myRights = {.mayReadFreeBusy = true,
                     .mayReadItems = true,
                     .mayWriteAll = false,
                     .mayWriteOwn = false,
                     .mayUpdatePrivate = false,
                     .mayRSVP = true,
                     .mayShare = false,
                     .mayDelete = false},
    };
    auto noRsvp = work;
    noRsvp.id = "reference";
    noRsvp.name = "Reference";
    noRsvp.isDefault = false;
    noRsvp.myRights.mayRSVP = false;
    REQUIRE_FALSE(calendars.replaceCalendars("a1", "c1", {work, noRsvp}).has_value());

    auto invitation = event("invite-1", "2000-08-20T10:00:00");
    invitation.calendarIds = {{"work", true}, {"reference", true}};
    invitation.isOrigin = false;
    invitation.recurrenceRule = javelin::jmap::calendar::RecurrenceRule{};
    invitation.recurrenceRule->frequency = javelin::jmap::calendar::RecurrenceFrequency::Weekly;
    invitation.attendees = {{.id = "organizer",
                             .name = "Organizer",
                             .email = "organizer@example.test",
                             .calendarAddress = "mailto:organizer@example.test",
                             .participationStatus = "accepted",
                             .isOwner = true,
                             .isAttendee = true,
                             .roles = {{"owner", true}, {"attendee", true}},
                             .expectReply = false,
                             .scheduleSequence = 0,
                             .scheduleUpdated = std::nullopt},
                            {.id = "self",
                             .name = "Alice",
                             .email = "alice@example.test",
                             .calendarAddress = "mailto:alice@example.test",
                             .participationStatus = "needs-action",
                             .isOwner = false,
                             .isAttendee = true,
                             .roles = {{"attendee", true}},
                             .expectReply = false,
                             .scheduleSequence = 0,
                             .scheduleUpdated = std::nullopt}};
    invitation.organizerCalendarAddress = "mailto:organizer@example.test";
    const javelin::jmap::calendar::Occurrence futureOccurrence{
        .accountId = "a1",
        .id = "invite-1:future",
        .eventId = "invite-1",
        .recurrenceId = javelin::jmap::calendar::LocalDateTime{.value = "2099-08-20T10:00:00"},
        .localStart = {.value = "2099-08-20T10:00:00"},
        .localEnd = {.value = "2099-08-20T11:00:00"},
        .utcStart = javelin::jmap::calendar::UtcInstant{.value = "2099-08-19T22:00:00Z"},
        .utcEnd = javelin::jmap::calendar::UtcInstant{.value = "2099-08-19T23:00:00Z"},
        .allDay = false,
    };
    REQUIRE_FALSE(calendars
                      .reconcileWindow({.accountId = "a1",
                                        .start = {.value = "2099-08-01T00:00:00"},
                                        .end = {.value = "2099-09-01T00:00:00"},
                                        .displayTimeZone = {.value = "Pacific/Auckland"},
                                        .queryState = "q1",
                                        .eventState = "e0",
                                        .events = {invitation},
                                        .occurrences = {futureOccurrence}})
                      .has_value());

    auto invitationSnapshot = invitation;
    invitationSnapshot.title = "Invitation snapshot";
    const javelin::jmap::calendar::CalendarEventNotification notification{
        .accountId = "a1",
        .id = "notification-1",
        .created = {.value = "2026-08-14T01:02:03Z"},
        .changedBy = {.name = "Organizer",
                      .email = "organizer@example.test",
                      .principalId = std::nullopt,
                      .calendarAddress = "mailto:organizer@example.test"},
        .comment = std::nullopt,
        .type = javelin::jmap::calendar::CalendarEventNotificationType::Created,
        .calendarEventId = "invite-1",
        .isDraft = false,
        .event = invitation,
        .eventPatchJson = std::nullopt,
    };

    javelin::jmap::cache::CalendarInvitationRepository invitations{connection};
    REQUIRE_FALSE(
        invitations
            .replaceParticipantIdentities("a1", "p1",
                                          {{.id = "primary",
                                            .name = "Alice",
                                            .calendarAddress = "mailto:alice@example.test",
                                            .isDefault = true},
                                           {.id = "alias",
                                            .name = "Alice Alias",
                                            .calendarAddress = "mailto:alias@example.test",
                                            .isDefault = false}})
            .has_value());
    javelin::jmap::calendar::CalendarCacheReader cacheReader{connection};
    const auto identityRead = cacheReader.participantIdentities("a1");
    REQUIRE(std::holds_alternative<std::vector<javelin::jmap::calendar::ParticipantIdentity>>(
        identityRead));
    const auto& identities =
        std::get<std::vector<javelin::jmap::calendar::ParticipantIdentity>>(identityRead);
    REQUIRE(identities.size() == 2);
    CHECK(identities.front().id == "primary");
    CHECK(identities.back().calendarAddress == "mailto:alias@example.test");
    const auto participantIdentityState = calendars.stateToken("a1", "ParticipantIdentity");
    REQUIRE(std::holds_alternative<std::optional<std::string>>(participantIdentityState));
    REQUIRE(std::get<std::optional<std::string>>(participantIdentityState).has_value());
    CHECK(*std::get<std::optional<std::string>>(participantIdentityState) == "p1");

    REQUIRE_FALSE(invitations
                      .reconcile({.accountId = "a1",
                                  .notificationState = "n1",
                                  .replaceNotifications = true,
                                  .notifications = {notification},
                                  .deletedNotificationIds = {},
                                  .destroyedEventIds = {},
                                  .consideredEventIds = {"invite-1"},
                                  .pendingInvitations = {{.event = invitationSnapshot,
                                                          .eventId = "invite-1",
                                                          .selfParticipantId = "self",
                                                          .sourceNotificationId = "notification-1",
                                                          .enqueueDesktopNotification = true}}})
                      .has_value());

    auto state = calendars.stateToken("a1", "CalendarEventNotification");
    REQUIRE(std::holds_alternative<std::optional<std::string>>(state));
    CHECK(std::get<std::optional<std::string>>(state) == std::optional<std::string>{"n1"});
    const auto eventState = calendars.stateToken("a1", "CalendarEvent");
    REQUIRE(std::holds_alternative<std::optional<std::string>>(eventState));
    CHECK(std::get<std::optional<std::string>>(eventState) == std::optional<std::string>{"e0"});
    const auto authoritativeEvent = calendars.findEvent("a1", "invite-1");
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::calendar::CalendarEvent>>(
        authoritativeEvent));
    REQUIRE(std::get<std::optional<javelin::jmap::calendar::CalendarEvent>>(authoritativeEvent)
                .has_value());
    CHECK(std::get<std::optional<javelin::jmap::calendar::CalendarEvent>>(authoritativeEvent)
              ->title == invitation.title);
    QSqlQuery projected{connection.database()};
    REQUIRE(projected.exec(QStringLiteral(
        "SELECT p.self_participant_id,o.status FROM calendar_pending_invitations p JOIN "
        "calendar_invitation_outbox o ON o.account_id=p.account_id AND o.event_id=p.event_id "
        "WHERE p.account_id='a1' AND p.event_id='invite-1'")));
    REQUIRE(projected.next());
    CHECK(projected.value(0).toString() == QStringLiteral("self"));
    CHECK(projected.value(1).toString() == QStringLiteral("pending"));

    const auto pendingRead = cacheReader.pendingInvitations();
    REQUIRE(std::holds_alternative<std::vector<javelin::jmap::calendar::PendingCalendarInvitation>>(
        pendingRead));
    const auto& pendingInvitations =
        std::get<std::vector<javelin::jmap::calendar::PendingCalendarInvitation>>(pendingRead);
    REQUIRE(pendingInvitations.size() == 1);
    CHECK(pendingInvitations.front().displayTime.value == "2099-08-20T10:00:00");
    CHECK_FALSE(pendingInvitations.front().displayUtc.has_value());

    const auto firstClaim = invitations.claimPendingDispatches();
    REQUIRE(std::holds_alternative<
            std::vector<javelin::jmap::cache::CalendarInvitationDispatchCandidate>>(firstClaim));
    const auto& candidates =
        std::get<std::vector<javelin::jmap::cache::CalendarInvitationDispatchCandidate>>(
            firstClaim);
    REQUIRE(candidates.size() == 1);
    CHECK(candidates.front().title == invitationSnapshot.title);
    CHECK(candidates.front().start.value == "2099-08-20T10:00:00");
    CHECK_FALSE(candidates.front().utcStart.has_value());
    CHECK_FALSE(candidates.front().recurrenceId.has_value());
    CHECK(candidates.front().displayRecurrenceId ==
          std::optional<javelin::jmap::calendar::LocalDateTime>{{.value = "2099-08-20T10:00:00"}});
    const auto invitationKey = candidates.front().invitationKey;
    const auto duplicateClaim = invitations.claimPendingDispatches();
    REQUIRE(std::holds_alternative<
            std::vector<javelin::jmap::cache::CalendarInvitationDispatchCandidate>>(
        duplicateClaim));
    CHECK(std::get<std::vector<javelin::jmap::cache::CalendarInvitationDispatchCandidate>>(
              duplicateClaim)
              .empty());
    REQUIRE_FALSE(invitations
                      .markDelivered(invitationKey,
                                     QDateTime::fromString(QStringLiteral("2026-08-14T02:00:00Z"),
                                                           Qt::ISODate))
                      .has_value());

    auto accepted = invitation;
    accepted.attendees[1].participationStatus = "accepted";
    auto acceptTransaction = javelin::jmap::cache::DatabaseTransaction::begin(
        connection, QStringLiteral("Optimistic calendar RSVP"));
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseTransaction>(acceptTransaction));
    auto acceptedProjection =
        std::get<javelin::jmap::cache::DatabaseTransaction>(std::move(acceptTransaction));
    REQUIRE_FALSE(
        calendars.projectEvents(acceptedProjection, "a1", "e2", {accepted}, {}, {}).has_value());
    REQUIRE_FALSE(acceptedProjection.commit().has_value());

    QSqlQuery answered{connection.database()};
    REQUIRE(answered.exec(QStringLiteral(
        "SELECT (SELECT count(*) FROM calendar_pending_invitations WHERE account_id='a1' AND "
        "event_id='invite-1'),status FROM calendar_invitation_outbox WHERE account_id='a1' AND "
        "event_id='invite-1'")));
    REQUIRE(answered.next());
    CHECK(answered.value(0).toInt() == 0);
    CHECK(answered.value(1).toString() == QStringLiteral("resolved"));

    auto rejectTransaction = javelin::jmap::cache::DatabaseTransaction::begin(
        connection, QStringLiteral("Reject calendar RSVP"));
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseTransaction>(rejectTransaction));
    auto rejectedProjection =
        std::get<javelin::jmap::cache::DatabaseTransaction>(std::move(rejectTransaction));
    REQUIRE_FALSE(
        calendars.projectEvents(rejectedProjection, "a1", "e3", {invitation}, {}, {}).has_value());
    REQUIRE_FALSE(rejectedProjection.commit().has_value());

    QSqlQuery restored{connection.database()};
    REQUIRE(restored.exec(QStringLiteral(
        "SELECT p.self_participant_id,o.status FROM calendar_pending_invitations p JOIN "
        "calendar_invitation_outbox o ON o.account_id=p.account_id AND o.event_id=p.event_id "
        "WHERE p.account_id='a1' AND p.event_id='invite-1'")));
    REQUIRE(restored.next());
    CHECK(restored.value(0).toString() == QStringLiteral("self"));
    CHECK(restored.value(1).toString() == QStringLiteral("resolved"));
    const auto restoredClaim = invitations.claimPendingDispatches();
    REQUIRE(std::holds_alternative<
            std::vector<javelin::jmap::cache::CalendarInvitationDispatchCandidate>>(restoredClaim));
    CHECK(std::get<std::vector<javelin::jmap::cache::CalendarInvitationDispatchCandidate>>(
              restoredClaim)
              .empty());

    REQUIRE_FALSE(invitations
                      .reconcile({.accountId = "a1",
                                  .notificationState = "n-delivered-requeue",
                                  .replaceNotifications = false,
                                  .notifications = {},
                                  .deletedNotificationIds = {},
                                  .destroyedEventIds = {},
                                  .consideredEventIds = {"invite-1"},
                                  .pendingInvitations = {{.event = invitation,
                                                          .eventId = "invite-1",
                                                          .selfParticipantId = "self",
                                                          .sourceNotificationId = "notification-2",
                                                          .enqueueDesktopNotification = true}}})
                      .has_value());
    QSqlQuery deliveredRequeue{connection.database()};
    REQUIRE(deliveredRequeue.exec(QStringLiteral(
        "SELECT status,delivered_at FROM calendar_invitation_outbox WHERE account_id='a1' AND "
        "event_id='invite-1' AND recurrence_id=''")));
    REQUIRE(deliveredRequeue.next());
    CHECK(deliveredRequeue.value(0).toString() == QStringLiteral("resolved"));
    CHECK_FALSE(deliveredRequeue.value(1).isNull());

    auto occurrenceInvitations = invitation;
    occurrenceInvitations.attendees[1].participationStatus = "accepted";
    occurrenceInvitations.recurrenceOverrides["2099-08-20T10:00:00"]
        .participantParticipationStatus.insert_or_assign("self", "needs-action");
    occurrenceInvitations.recurrenceOverrides["2099-08-27T10:00:00"]
        .participantParticipationStatus.insert_or_assign("self", "needs-action");
    REQUIRE_FALSE(
        invitations
            .reconcile(
                {.accountId = "a1",
                 .notificationState = "n2",
                 .replaceNotifications = false,
                 .notifications = {},
                 .deletedNotificationIds = {},
                 .destroyedEventIds = {},
                 .consideredEventIds = {"invite-1"},
                 .pendingInvitations =
                     {{.event = occurrenceInvitations,
                       .eventId = "invite-1",
                       .recurrenceId =
                           javelin::jmap::calendar::LocalDateTime{.value = "2099-08-20T10:00:00"},
                       .selfParticipantId = "self",
                       .displayRecurrenceId =
                           javelin::jmap::calendar::LocalDateTime{.value = "2099-08-20T10:00:00"},
                       .displayStart =
                           javelin::jmap::calendar::LocalDateTime{.value = "2099-08-20T10:00:00"},
                       .enqueueDesktopNotification = true},
                      {.event = occurrenceInvitations,
                       .eventId = "invite-1",
                       .recurrenceId =
                           javelin::jmap::calendar::LocalDateTime{.value = "2099-08-27T10:00:00"},
                       .selfParticipantId = "self",
                       .displayRecurrenceId =
                           javelin::jmap::calendar::LocalDateTime{.value = "2099-08-27T10:00:00"},
                       .displayStart =
                           javelin::jmap::calendar::LocalDateTime{.value = "2099-08-27T10:00:00"},
                       .enqueueDesktopNotification = true}}})
            .has_value());
    QSqlQuery twoOccurrences{connection.database()};
    REQUIRE(twoOccurrences.exec(QStringLiteral(
        "SELECT count(*),count(DISTINCT invitation_key) FROM calendar_invitation_outbox WHERE "
        "account_id='a1' AND event_id='invite-1' AND recurrence_id<>'' AND status='pending'")));
    REQUIRE(twoOccurrences.next());
    CHECK(twoOccurrences.value(0).toInt() == 2);
    CHECK(twoOccurrences.value(1).toInt() == 2);

    auto oneAccepted = javelin::jmap::calendar::setOccurrenceParticipationStatus(
        occurrenceInvitations, {.value = "2099-08-20T10:00:00"}, "self", "accepted");
    auto occurrenceTransaction = javelin::jmap::cache::DatabaseTransaction::begin(
        connection, QStringLiteral("Answer one recurring invitation"));
    REQUIRE(
        std::holds_alternative<javelin::jmap::cache::DatabaseTransaction>(occurrenceTransaction));
    auto occurrenceProjection =
        std::get<javelin::jmap::cache::DatabaseTransaction>(std::move(occurrenceTransaction));
    REQUIRE_FALSE(calendars.projectEvents(occurrenceProjection, "a1", "e5", {oneAccepted}, {}, {})
                      .has_value());
    REQUIRE_FALSE(occurrenceProjection.commit().has_value());
    QSqlQuery oneRemaining{connection.database()};
    REQUIRE(oneRemaining.exec(QStringLiteral(
        "SELECT recurrence_id FROM calendar_pending_invitations WHERE account_id='a1' AND "
        "event_id='invite-1' ORDER BY recurrence_id")));
    REQUIRE(oneRemaining.next());
    CHECK(oneRemaining.value(0).toString() == QStringLiteral("2099-08-27T10:00:00"));
    CHECK_FALSE(oneRemaining.next());

    REQUIRE_FALSE(
        invitations
            .reconcile(
                {.accountId = "a1",
                 .notificationState = "n3",
                 .replaceNotifications = false,
                 .notifications = {},
                 .deletedNotificationIds = {},
                 .destroyedEventIds = {},
                 .consideredEventIds = {"invite-1"},
                 .pendingInvitations =
                     {{.event = occurrenceInvitations,
                       .eventId = "invite-1",
                       .recurrenceId =
                           javelin::jmap::calendar::LocalDateTime{.value = "2099-08-20T10:00:00"},
                       .selfParticipantId = "self",
                       .displayRecurrenceId =
                           javelin::jmap::calendar::LocalDateTime{.value = "2099-08-20T10:00:00"},
                       .displayStart =
                           javelin::jmap::calendar::LocalDateTime{.value = "2099-08-20T10:00:00"},
                       .enqueueDesktopNotification = true},
                      {.event = occurrenceInvitations,
                       .eventId = "invite-1",
                       .recurrenceId =
                           javelin::jmap::calendar::LocalDateTime{.value = "2099-08-27T10:00:00"},
                       .selfParticipantId = "self",
                       .displayRecurrenceId =
                           javelin::jmap::calendar::LocalDateTime{.value = "2099-08-27T10:00:00"},
                       .displayStart =
                           javelin::jmap::calendar::LocalDateTime{.value = "2099-08-27T10:00:00"},
                       .enqueueDesktopNotification = true}}})
            .has_value());
    QSqlQuery reopened{connection.database()};
    REQUIRE(reopened.exec(QStringLiteral(
        "SELECT status,delivered_at,resolved_at FROM calendar_invitation_outbox WHERE "
        "account_id='a1' AND event_id='invite-1' AND recurrence_id='2099-08-20T10:00:00'")));
    REQUIRE(reopened.next());
    CHECK(reopened.value(0).toString() == QStringLiteral("pending"));
    CHECK(reopened.value(1).isNull());
    CHECK(reopened.value(2).isNull());

    auto cancelled = invitation;
    cancelled.status = "cancelled";
    auto cancelTransaction = javelin::jmap::cache::DatabaseTransaction::begin(
        connection, QStringLiteral("Cancel calendar invitation"));
    REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseTransaction>(cancelTransaction));
    auto cancelledProjection =
        std::get<javelin::jmap::cache::DatabaseTransaction>(std::move(cancelTransaction));
    REQUIRE_FALSE(
        calendars.projectEvents(cancelledProjection, "a1", "e6", {cancelled}, {}, {}).has_value());
    REQUIRE_FALSE(cancelledProjection.commit().has_value());
    QSqlQuery cancelledRow{connection.database()};
    REQUIRE(cancelledRow.exec(QStringLiteral(
        "SELECT count(*) FROM calendar_pending_invitations WHERE account_id='a1' AND "
        "event_id='invite-1'")));
    REQUIRE(cancelledRow.next());
    CHECK(cancelledRow.value(0).toInt() == 0);
}
