#include "gui/calendar/CalendarViewMode.h"

#include "gui/calendar/MonthCalendarLayout.h"

#include <KLocalizedString>

namespace javelin::gui::calendar
{
    QString calendarViewModeKey(const CalendarViewMode mode)
    {
        switch (mode)
        {
        case CalendarViewMode::Day:
            return QStringLiteral("day");
        case CalendarViewMode::Week:
            return QStringLiteral("week");
        case CalendarViewMode::Month:
            return QStringLiteral("month");
        }
        return {};
    }

    std::optional<CalendarViewMode> calendarViewModeFromKey(const QStringView key)
    {
        for (const auto mode : calendarViewModes)
        {
            if (key == calendarViewModeKey(mode))
                return mode;
        }
        return std::nullopt;
    }

    QDate calendarWeekStart(const QDate& date, const QLocale& locale)
    {
        const auto firstDay = static_cast<int>(locale.firstDayOfWeek());
        return date.addDays(-((date.dayOfWeek() - firstDay + 7) % 7));
    }

    CalendarDateRange calendarVisibleRange(const CalendarViewMode mode, const QDate& date,
                                           const QLocale& locale)
    {
        switch (mode)
        {
        case CalendarViewMode::Day:
            return {.start = date, .end = date.addDays(1)};
        case CalendarViewMode::Week:
        {
            const auto start = calendarWeekStart(date, locale);
            return {.start = start, .end = start.addDays(7)};
        }
        case CalendarViewMode::Month:
            break;
        }
        const auto start = monthGridStart(date, locale);
        return {.start = start, .end = start.addDays(42)};
    }

    QDate calendarSteppedDate(const CalendarViewMode mode, const QDate& date, const int steps)
    {
        switch (mode)
        {
        case CalendarViewMode::Day:
            return date.addDays(steps);
        case CalendarViewMode::Week:
            return date.addDays(7 * steps);
        case CalendarViewMode::Month:
            break;
        }
        return date.addMonths(steps);
    }

    QString calendarViewTitle(const CalendarViewMode mode, const QDate& date, const QLocale& locale)
    {
        switch (mode)
        {
        case CalendarViewMode::Day:
            return locale.toString(date, QLocale::LongFormat);
        case CalendarViewMode::Week:
        {
            const auto range = calendarVisibleRange(mode, date, locale);
            const auto last = range.end.addDays(-1);
            const auto startFormat = range.start.year() != last.year()
                                         ? QStringLiteral("d MMM yyyy")
                                     : range.start.month() != last.month() ? QStringLiteral("d MMM")
                                                                           : QStringLiteral("d");
            return i18nc("@title calendar week range, first and last day", "%1 – %2",
                         locale.toString(range.start, startFormat),
                         locale.toString(last, QStringLiteral("d MMM yyyy")));
        }
        case CalendarViewMode::Month:
            break;
        }
        return locale.toString(date, QStringLiteral("MMMM yyyy"));
    }
} // namespace javelin::gui::calendar
