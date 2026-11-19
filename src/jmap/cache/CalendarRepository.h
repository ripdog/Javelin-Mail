#pragma once

#include "jmap/calendar/CalendarTypes.h"
#include "storage/sqlite/DatabaseConnection.h"

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <variant>
#include <vector>

namespace javelin::jmap::cache
{
    struct CalendarWindow
    {
        std::string accountId;
        calendar::LocalDateTime start;
        calendar::LocalDateTime end;
        calendar::TimeZoneId displayTimeZone;
        std::string queryState;
        std::string eventState;
        std::vector<calendar::CalendarEvent> events;
        std::vector<calendar::Occurrence> occurrences;
    };

    // Whether a materialized window still matches the account's CalendarEvent state. Freshness
    // decides whether the window must be revalidated, never whether it may be presented.
    enum class CalendarWindowFreshness : std::uint8_t
    {
        Current,
        Stale,
    };

    // A materialized window as presentation reads it: a stale window remains the best cached view
    // while an authoritative range refresh replaces it.
    struct CachedCalendarWindow
    {
        CalendarWindow window;
        CalendarWindowFreshness freshness;
    };

    struct CalendarReminderHorizon
    {
        std::string accountId;
        calendar::LocalDateTime start;
        calendar::LocalDateTime end;
        calendar::TimeZoneId displayTimeZone;
        std::string eventState;
        std::vector<calendar::CalendarEvent> events;
        std::vector<calendar::Occurrence> occurrences;
    };

    // Every materialized CalendarEvent query window of an account.
    struct AllCalendarEventWindows
    {
    };

    // Only the CalendarEvent query windows materialized in one display time zone.
    struct CalendarEventWindowsInDisplayZone
    {
        calendar::TimeZoneId displayTimeZone;
    };

    // The query windows whose membership an accepted mutation left exact, so their CalendarEvent
    // state may advance with it.
    using CalendarEventWindowScope =
        std::variant<AllCalendarEventWindows, CalendarEventWindowsInDisplayZone>;

    enum class CalendarEventStatePersistence
    {
        AdvanceCursor,
        PreserveCursor,
    };

    struct CalendarAccount
    {
        std::string ownerAccountId;
        std::string accountId;
        std::string name;
    };

    class CalendarRepository
    {
      public:
        explicit CalendarRepository(DatabaseConnection& connection);

        [[nodiscard]] std::optional<DatabaseError>
        replaceCalendars(std::string_view accountId, std::string_view state,
                         const std::vector<calendar::Calendar>& calendars);

        [[nodiscard]] std::variant<std::vector<calendar::Calendar>, DatabaseError>
        listCalendars(std::string_view accountId) const;
        [[nodiscard]] std::optional<DatabaseError>
        setCalendarVisible(std::string_view accountId, std::string_view calendarId, bool visible);
        [[nodiscard]] std::optional<DatabaseError>
        applyCalendarSubscription(DatabaseTransaction& transaction, std::string_view accountId,
                                  std::string_view calendarId, std::string_view state,
                                  bool subscribed);
        [[nodiscard]] std::optional<DatabaseError>
        applyCalendarColor(DatabaseTransaction& transaction, std::string_view accountId,
                           std::string_view calendarId, std::string_view state,
                           const std::optional<std::string>& color);
        [[nodiscard]] std::optional<DatabaseError> applyCalendarDefaultAlerts(
            DatabaseTransaction& transaction, std::string_view accountId,
            std::string_view calendarId, std::string_view state,
            const std::unordered_map<std::string, calendar::Alert>& withTime,
            const std::unordered_map<std::string, calendar::Alert>& withoutTime);
        [[nodiscard]] std::optional<DatabaseError>
        applyCalendarDefaults(DatabaseTransaction& transaction, std::string_view accountId,
                              std::string_view state,
                              const std::unordered_map<std::string, bool>& defaults);
        [[nodiscard]] std::optional<DatabaseError>
        projectCalendarCreation(DatabaseTransaction& transaction, std::string_view accountId,
                                std::string_view state, const calendar::Calendar& calendar);
        [[nodiscard]] std::optional<DatabaseError>
        projectCalendarDeletion(DatabaseTransaction& transaction, std::string_view accountId,
                                std::string_view calendarId, std::string_view mutationId);
        [[nodiscard]] std::optional<DatabaseError>
        clearCalendarDeletion(DatabaseTransaction& transaction, std::string_view mutationId);
        [[nodiscard]] std::optional<DatabaseError>
        removeProjectedCalendar(DatabaseTransaction& transaction, std::string_view accountId,
                                std::string_view calendarId);
        [[nodiscard]] std::optional<DatabaseError>
        acceptProjectedCalendar(DatabaseTransaction& transaction, std::string_view accountId,
                                std::string_view projectedId, std::string_view acceptedId,
                                std::string_view state, bool isDefault);
        [[nodiscard]] std::variant<std::vector<CalendarAccount>, DatabaseError>
        listAccounts() const;
        [[nodiscard]] std::variant<std::optional<std::string>, DatabaseError>
        stateToken(std::string_view accountId, std::string_view dataType) const;
        [[nodiscard]] std::variant<std::optional<calendar::CalendarEvent>, DatabaseError>
        findEvent(std::string_view accountId, std::string_view eventId) const;
        [[nodiscard]] std::variant<std::vector<calendar::Occurrence>, DatabaseError>
        listEventOccurrences(std::string_view accountId, std::string_view eventId) const;
        [[nodiscard]] std::optional<DatabaseError>
        advanceEventWindows(DatabaseTransaction& transaction, std::string_view accountId,
                            const CalendarEventWindowScope& scope, std::string_view oldState,
                            std::string_view newState);
        [[nodiscard]] std::optional<DatabaseError> storeStateTokens(std::string_view accountId,
                                                                    std::string_view calendarState,
                                                                    std::string_view eventState);

        [[nodiscard]] std::optional<DatabaseError> reconcileWindow(const CalendarWindow& window);
        [[nodiscard]] std::optional<DatabaseError> reconcileWindow(DatabaseTransaction& transaction,
                                                                   const CalendarWindow& window);
        [[nodiscard]] std::optional<DatabaseError>
        reconcileReminderHorizon(const CalendarReminderHorizon& horizon);
        [[nodiscard]] std::optional<DatabaseError>
        reconcileReminderHorizon(DatabaseTransaction& transaction,
                                 const CalendarReminderHorizon& horizon);
        [[nodiscard]] std::variant<bool, DatabaseError>
        advanceUnchangedEventState(std::string_view accountId, std::string_view calendarState,
                                   std::string_view expectedEventState,
                                   std::string_view newEventState);
        // replacementOccurrences is authoritative for the event ids it contains. Use
        // occurrenceReplacementEventIds to represent an authoritative empty replacement set;
        // projected events absent from both preserve their server-expanded occurrences.
        [[nodiscard]] std::optional<DatabaseError>
        projectEvents(DatabaseTransaction& transaction, std::string_view accountId,
                      std::string_view eventState,
                      const std::vector<calendar::CalendarEvent>& events,
                      const std::vector<calendar::Occurrence>& replacementOccurrences,
                      std::span<const std::string> destroyedEventIds,
                      CalendarEventStatePersistence statePersistence =
                          CalendarEventStatePersistence::AdvanceCursor,
                      std::span<const std::string> occurrenceReplacementEventIds = {});

        // Any materialized window for the range, current or stale; absent only for an uncached
        // range.
        [[nodiscard]] std::variant<std::optional<CachedCalendarWindow>, DatabaseError>
        loadCachedWindow(std::string_view accountId, const calendar::LocalDateTime& start,
                         const calendar::LocalDateTime& end,
                         const calendar::TimeZoneId& displayTimeZone) const;
        [[nodiscard]] std::variant<CalendarWindow, DatabaseError>
        loadRangeSnapshot(std::string_view accountId, const calendar::LocalDateTime& start,
                          const calendar::LocalDateTime& end,
                          const calendar::TimeZoneId& displayTimeZone) const;

      private:
        DatabaseConnection& m_connection;
    };
} // namespace javelin::jmap::cache
