#pragma once

#include <QDate>
#include <QLocale>
#include <QString>
#include <QStringView>

#include <array>
#include <optional>

namespace javelin::gui::calendar
{
    enum class CalendarViewMode
    {
        Day,
        Week,
        Month,
    };

    inline constexpr std::array calendarViewModes{CalendarViewMode::Day, CalendarViewMode::Week,
                                                  CalendarViewMode::Month};

    /// Which view the calendar shows and the date it is anchored on.
    struct CalendarViewPosition
    {
        CalendarViewMode mode = CalendarViewMode::Month;
        QDate date;
    };

    /// A half-open run of whole days.
    struct CalendarDateRange
    {
        QDate start;
        QDate end;

        friend bool operator==(const CalendarDateRange&, const CalendarDateRange&) = default;
    };

    [[nodiscard]] QString calendarViewModeKey(CalendarViewMode mode);
    [[nodiscard]] std::optional<CalendarViewMode> calendarViewModeFromKey(QStringView key);

    [[nodiscard]] QDate calendarWeekStart(const QDate& date, const QLocale& locale);
    /// The days a view anchored on `date` shows: the six-week month grid, the locale's week, or
    /// the day itself.
    [[nodiscard]] CalendarDateRange calendarVisibleRange(CalendarViewMode mode, const QDate& date,
                                                         const QLocale& locale);
    /// The date `steps` whole periods (months, weeks or days) away from `date`.
    [[nodiscard]] QDate calendarSteppedDate(CalendarViewMode mode, const QDate& date, int steps);
    [[nodiscard]] QString calendarViewTitle(CalendarViewMode mode, const QDate& date,
                                            const QLocale& locale);
} // namespace javelin::gui::calendar
