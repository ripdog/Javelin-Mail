#pragma once

#include "jmap/calendar/CalendarTypes.h"

#include <QDateTime>
#include <QTimeZone>

#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace javelin::jmap::calendar
{
    [[nodiscard]] std::optional<std::size_t>
    participantIndexForAddress(const CalendarEvent& event, std::string_view calendarAddress);
    [[nodiscard]] bool eventOwnedByAddress(const CalendarEvent& event,
                                           std::string_view calendarAddress);
    [[nodiscard]] bool eventHasOwner(const CalendarEvent& event);
    [[nodiscard]] bool eventInvitesAddress(const CalendarEvent& event,
                                           std::string_view calendarAddress);
    /// Whether the user may edit non-per-user properties. draft-ietf-jmap-calendars-26 §5.9:
    /// when isOrigin is false, clients MUST NOT allow editing anything but per-user properties.
    [[nodiscard]] bool eventEditableWithRights(const CalendarEvent& event,
                                               const CalendarRights& rights,
                                               std::string_view calendarAddress);
    /// Whether the user may remove the event from their calendars. Invitations addressed to the
    /// user are declined instead of removed.
    [[nodiscard]] bool eventRemovableWithRights(const CalendarEvent& event,
                                                const CalendarRights& rights,
                                                std::string_view calendarAddress);

    /// The name of the first named location, ordered by location id.
    [[nodiscard]] std::optional<std::string> primaryLocationName(const CalendarEvent& event);
    /// Renames the primary location in place, keeping its id and other properties, or adds a
    /// location when none is named. An absent name removes the name, and the location too when
    /// nothing else describes it.
    void setPrimaryLocationName(CalendarEvent& event, std::optional<std::string> name);

    [[nodiscard]] std::vector<std::string>
    editableAttendeeAddresses(const std::vector<Attendee>& attendees);

    [[nodiscard]] std::vector<Attendee>
    reconcileEditableAttendees(const std::vector<Attendee>& existing,
                               std::span<const std::string> requestedAddresses);

    [[nodiscard]] std::optional<CalendarEvent>
    effectiveOccurrenceEvent(const CalendarEvent& baseEvent, const LocalDateTime& recurrenceId);
    [[nodiscard]] CalendarEvent applyOccurrenceEdit(const CalendarEvent& baseEvent,
                                                    const LocalDateTime& recurrenceId,
                                                    const CalendarEvent& editedOccurrence);
    [[nodiscard]] CalendarEvent setOccurrenceParticipationStatus(const CalendarEvent& baseEvent,
                                                                 const LocalDateTime& recurrenceId,
                                                                 std::string_view participantId,
                                                                 std::string participationStatus);
    [[nodiscard]] CalendarEvent excludeOccurrence(const CalendarEvent& baseEvent,
                                                  const LocalDateTime& recurrenceId);
    [[nodiscard]] std::optional<qint64> durationSeconds(const Duration& duration);
    /// Local end of an event: RFC 8984 §1.4.6 nominal weeks and days advance the wall-clock date,
    /// and the exact hours, minutes and seconds are elapsed time in the event's time zone.
    [[nodiscard]] std::optional<LocalDateTime>
    localEndOf(const LocalDateTime& start, const Duration& duration,
               const std::optional<TimeZoneId>& timeZone);
    /// Stable cache encoding of an alert trigger kind.
    [[nodiscard]] std::string_view alertTriggerKindName(AlertTriggerKind kind);
    [[nodiscard]] std::optional<AlertTriggerKind> alertTriggerKindFromName(std::string_view name);

    /// The trigger instant, or an invalid QDateTime when the alert has no evaluable trigger.
    [[nodiscard]] QDateTime alertTrigger(const Alert& alert, const QDateTime& startsAt,
                                         const QDateTime& endsAt, const QTimeZone& timeZone);
    [[nodiscard]] CalendarEvent acknowledgeAlert(CalendarEvent event, Alert alert,
                                                 UtcInstant acknowledgedAt);
    /// The alert a snooze alert postpones: the target of its "snooze" relation
    /// (draft-ietf-jmap-calendars-26 §6.3) or "parent" relation (RFC 8984 §4.5.2).
    [[nodiscard]] std::optional<std::string> snoozedAlertId(const Alert& alert);
    /// Dismisses an alert (draft-ietf-jmap-calendars-26 §6.2). A snooze alert is removed rather
    /// than acknowledged (§6.3).
    [[nodiscard]] CalendarEvent dismissAlert(CalendarEvent event, Alert alert,
                                             UtcInstant acknowledgedAt);
    /// Snoozes an alert until an instant (draft-ietf-jmap-calendars-26 §6.3): the alert is
    /// dismissed and a new absolute alert, related to the original alert, is added beside it.
    /// Snoozing a snooze alert replaces it, still related to the original alert.
    [[nodiscard]] CalendarEvent snoozeAlert(CalendarEvent event, Alert alert,
                                            UtcInstant acknowledgedAt, UtcInstant until,
                                            std::string snoozeAlertId);
} // namespace javelin::jmap::calendar
