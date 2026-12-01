#include "gui/calendar/CalendarViewMode.h"
#include "gui/calendar/CalendarTimeline.h"

#include <QLocale>

#include <catch2/catch_test_macros.hpp>

#include <array>

using javelin::gui::calendar::CalendarDateRange;
using javelin::gui::calendar::CalendarViewMode;

TEST_CASE("calendar view modes round-trip through their persisted keys", "[gui][calendar]")
{
    using javelin::gui::calendar::calendarViewModeFromKey;
    using javelin::gui::calendar::calendarViewModeKey;
    for (const auto mode : javelin::gui::calendar::calendarViewModes)
        CHECK(calendarViewModeFromKey(calendarViewModeKey(mode)) == mode);
    CHECK_FALSE(calendarViewModeFromKey(u"fortnight").has_value());
    CHECK_FALSE(calendarViewModeFromKey(u"").has_value());
}

TEST_CASE("calendar weeks start on the locale's first day", "[gui][calendar]")
{
    using javelin::gui::calendar::calendarWeekStart;
    const QLocale monday{QLocale::English, QLocale::UnitedKingdom};
    const QLocale sunday{QLocale::English, QLocale::UnitedStates};
    const QDate wednesday{2026, 7, 15};

    CHECK(calendarWeekStart(wednesday, monday) == QDate{2026, 7, 13});
    CHECK(calendarWeekStart(wednesday, sunday) == QDate{2026, 7, 12});
    CHECK(calendarWeekStart(QDate{2026, 7, 13}, monday) == QDate{2026, 7, 13});
    CHECK(calendarWeekStart(QDate{2026, 7, 12}, monday) == QDate{2026, 7, 6});
    CHECK(calendarWeekStart(QDate{2026, 7, 12}, sunday) == QDate{2026, 7, 12});
}

TEST_CASE("calendar views load exactly the days they show", "[gui][calendar]")
{
    using javelin::gui::calendar::calendarVisibleRange;
    const QLocale locale{QLocale::English, QLocale::UnitedKingdom};
    const QDate date{2026, 3, 18};

    CHECK(calendarVisibleRange(CalendarViewMode::Day, date, locale) ==
          CalendarDateRange{.start = date, .end = QDate{2026, 3, 19}});
    CHECK(calendarVisibleRange(CalendarViewMode::Week, date, locale) ==
          CalendarDateRange{.start = QDate{2026, 3, 16}, .end = QDate{2026, 3, 23}});
    CHECK(calendarVisibleRange(CalendarViewMode::Month, date, locale) ==
          CalendarDateRange{.start = QDate{2026, 2, 23}, .end = QDate{2026, 4, 6}});
}

TEST_CASE("calendar navigation steps by the view's period", "[gui][calendar]")
{
    using javelin::gui::calendar::calendarSteppedDate;
    const QDate date{2026, 1, 31};

    CHECK(calendarSteppedDate(CalendarViewMode::Day, date, 1) == QDate{2026, 2, 1});
    CHECK(calendarSteppedDate(CalendarViewMode::Day, date, -1) == QDate{2026, 1, 30});
    CHECK(calendarSteppedDate(CalendarViewMode::Week, date, 1) == QDate{2026, 2, 7});
    CHECK(calendarSteppedDate(CalendarViewMode::Week, date, -2) == QDate{2026, 1, 17});
    CHECK(calendarSteppedDate(CalendarViewMode::Month, date, 1) == QDate{2026, 2, 28});
}

TEST_CASE("calendar view titles name the period on display", "[gui][calendar]")
{
    using javelin::gui::calendar::calendarViewTitle;
    const QLocale locale{QLocale::English, QLocale::UnitedKingdom};

    CHECK(calendarViewTitle(CalendarViewMode::Month, QDate{2026, 3, 18}, locale) ==
          QStringLiteral("March 2026"));
    CHECK(calendarViewTitle(CalendarViewMode::Day, QDate{2026, 3, 18}, locale) ==
          locale.toString(QDate{2026, 3, 18}, QLocale::LongFormat));
    CHECK(calendarViewTitle(CalendarViewMode::Week, QDate{2026, 3, 18}, locale) ==
          QStringLiteral("16 – 22 Mar 2026"));
    CHECK(calendarViewTitle(CalendarViewMode::Week, QDate{2026, 4, 1}, locale) ==
          QStringLiteral("30 Mar – 5 Apr 2026"));
    CHECK(calendarViewTitle(CalendarViewMode::Week, QDate{2026, 12, 30}, locale) ==
          QStringLiteral("28 Dec 2026 – 3 Jan 2027"));
}

TEST_CASE("calendar timeline shares a day between overlapping events", "[gui][calendar]")
{
    using javelin::gui::calendar::TimelineSpan;
    const QDate day{2026, 8, 10};
    const std::array spans{
        TimelineSpan{.start = QDateTime{day, QTime{9, 0}},
                     .end = QDateTime{day, QTime{10, 0}},
                     .title = QStringLiteral("First")},
        TimelineSpan{.start = QDateTime{day, QTime{9, 30}},
                     .end = QDateTime{day, QTime{10, 30}},
                     .title = QStringLiteral("Second")},
        TimelineSpan{.start = QDateTime{day, QTime{11, 0}},
                     .end = QDateTime{day, QTime{12, 0}},
                     .title = QStringLiteral("Alone")},
    };

    const auto placements = javelin::gui::calendar::timelinePlacements(spans, day);

    REQUIRE(placements.size() == 3);
    const auto placementOf = [&placements](const std::size_t span)
    {
        for (const auto& placement : placements)
        {
            if (placement.span == span)
                return placement;
        }
        FAIL("span has no placement");
        return placements.front();
    };
    CHECK(placementOf(0).columns == 2);
    CHECK(placementOf(1).columns == 2);
    CHECK(placementOf(0).column != placementOf(1).column);
    CHECK(placementOf(2).columns == 1);
    CHECK(placementOf(2).column == 0);
}

TEST_CASE("calendar timeline clamps events to the day they are drawn on", "[gui][calendar]")
{
    using javelin::gui::calendar::timelineMinuteOfDay;
    const QDate day{2026, 8, 10};

    CHECK(timelineMinuteOfDay(QDateTime{day, QTime{9, 30}}, day, false) == 9 * 60 + 30);
    CHECK(timelineMinuteOfDay(QDateTime{day.addDays(-1), QTime{23, 0}}, day, false) == 0);
    CHECK(timelineMinuteOfDay(QDateTime{day.addDays(1), QTime{0, 0}}, day, true) == 24 * 60);
    CHECK(timelineMinuteOfDay(QDateTime{day.addDays(1), QTime{2, 0}}, day, true) == 24 * 60);
}
