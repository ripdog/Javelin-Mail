#include "gui/calendar/CalendarEventButton.h"
#include "gui/calendar/CalendarTimeline.h"
#include "gui/calendar/CalendarViewMode.h"
#include "gui/calendar/MonthCalendarWidget.h"

#include <QApplication>
#include <QImage>
#include <QKeyEvent>
#include <QLocale>
#include <QMouseEvent>
#include <QScrollArea>
#include <QScrollBar>
#include <QToolButton>

#include <catch2/catch_test_macros.hpp>

#include <utility>
#include <vector>

using javelin::gui::calendar::CalendarViewMode;
using javelin::gui::calendar::MonthCalendarWidget;

namespace
{
    [[nodiscard]] javelin::gui::calendar::MonthEvent timedEvent(std::string id, QString title,
                                                                QDateTime start, QDateTime end)
    {
        javelin::gui::calendar::MonthEvent event;
        event.accountId = "account";
        event.calendarId = "account\ncalendar";
        event.eventId = std::move(id);
        event.title = std::move(title);
        event.start = std::move(start);
        event.end = std::move(end);
        return event;
    }

    void settleGui()
    {
        QApplication::processEvents();
        QApplication::processEvents();
    }

    void sendMouseEvent(QWidget* widget, const QEvent::Type type, const QPointF& position,
                        const Qt::MouseButton button, const Qt::MouseButtons buttons)
    {
        QMouseEvent event{type,   position, widget->mapToGlobal(position.toPoint()),
                          button, buttons,  Qt::NoModifier};
        QApplication::sendEvent(widget, &event);
    }

    void prepareWeek(MonthCalendarWidget& widget)
    {
        widget.setLocale(QLocale{QLocale::English, QLocale::UnitedKingdom});
        widget.showDate(QDate{2026, 7, 15});
        widget.setViewMode(CalendarViewMode::Week);
        widget.resize(1000, 700);
    }
} // namespace

TEST_CASE("week view shows the selected date's week and loads only that interval",
          "[gui][calendar][week]")
{
    MonthCalendarWidget widget;
    widget.setLocale(QLocale{QLocale::English, QLocale::UnitedKingdom});
    widget.showDate(QDate{2026, 7, 15});
    std::vector<std::pair<QDate, QDate>> intervals;
    std::vector<CalendarViewMode> modes;
    QObject::connect(&widget, &MonthCalendarWidget::visibleIntervalChanged, &widget,
                     [&intervals](const QDate& start, const QDate& end)
                     { intervals.emplace_back(start, end); });
    QObject::connect(&widget, &MonthCalendarWidget::viewModeChanged, &widget,
                     [&modes](const CalendarViewMode mode) { modes.push_back(mode); });

    widget.setViewMode(CalendarViewMode::Week);

    CHECK(widget.viewMode() == CalendarViewMode::Week);
    CHECK((modes == std::vector{CalendarViewMode::Week}));
    CHECK(widget.visibleStart() == QDate{2026, 7, 13});
    CHECK(widget.visibleEnd() == QDate{2026, 7, 20});
    REQUIRE_FALSE(intervals.empty());
    CHECK((intervals.back() == std::pair{QDate{2026, 7, 13}, QDate{2026, 7, 20}}));
    const auto headers = widget.findChildren<QToolButton*>(QStringLiteral("calendarDayHeader"));
    REQUIRE(headers.size() == 7);
    CHECK(headers[2]->isChecked());
    CHECK_FALSE(headers[0]->isChecked());

    widget.showNext();
    CHECK(widget.selectedDate() == QDate{2026, 7, 22});
    CHECK(widget.visibleStart() == QDate{2026, 7, 20});
    CHECK((intervals.back() == std::pair{QDate{2026, 7, 20}, QDate{2026, 7, 27}}));

    QKeyEvent pageUp{QEvent::KeyPress, Qt::Key_PageUp, Qt::NoModifier};
    QApplication::sendEvent(&widget, &pageUp);
    CHECK(widget.selectedDate() == QDate{2026, 7, 15});
    CHECK(widget.visibleStart() == QDate{2026, 7, 13});

    widget.setViewMode(CalendarViewMode::Day);
    CHECK(widget.visibleStart() == QDate{2026, 7, 15});
    CHECK(widget.visibleEnd() == QDate{2026, 7, 16});
    CHECK(widget.findChildren<QToolButton*>(QStringLiteral("calendarDayHeader")).size() == 1);
    widget.showPrevious();
    CHECK(widget.visibleStart() == QDate{2026, 7, 14});

    widget.setViewMode(CalendarViewMode::Month);
    CHECK(widget.displayedMonth() == QDate{2026, 7, 1});
    CHECK(widget.selectedDate() == QDate{2026, 7, 14});
    CHECK((modes ==
           std::vector{CalendarViewMode::Week, CalendarViewMode::Day, CalendarViewMode::Month}));
}

TEST_CASE("showing a date in month view displays the date's own month", "[gui][calendar]")
{
    MonthCalendarWidget widget;
    widget.setLocale(QLocale{QLocale::English, QLocale::UnitedKingdom});
    widget.setDisplayedMonth(QDate{2026, 3, 1});
    REQUIRE(widget.visibleEnd() > QDate{2026, 4, 3});

    widget.showDate(QDate{2026, 4, 3});

    CHECK(widget.displayedMonth() == QDate{2026, 4, 1});
    CHECK(widget.selectedDate() == QDate{2026, 4, 3});
}

TEST_CASE("week view places timed and all-day events on their days", "[gui][calendar][week]")
{
    MonthCalendarWidget widget;
    prepareWeek(widget);
    auto allDay =
        timedEvent("holiday", QStringLiteral("Holiday"), QDateTime{QDate{2026, 7, 16}, QTime{0, 0}},
                   QDateTime{QDate{2026, 7, 18}, QTime{0, 0}});
    allDay.allDay = true;
    widget.setEvents({
        timedEvent("standup", QStringLiteral("Standup"), QDateTime{QDate{2026, 7, 14}, QTime{9, 0}},
                   QDateTime{QDate{2026, 7, 14}, QTime{9, 30}}),
        timedEvent("review", QStringLiteral("Review"), QDateTime{QDate{2026, 7, 14}, QTime{9, 15}},
                   QDateTime{QDate{2026, 7, 14}, QTime{10, 0}}),
        timedEvent("next-week", QStringLiteral("Later"), QDateTime{QDate{2026, 7, 21}, QTime{9, 0}},
                   QDateTime{QDate{2026, 7, 21}, QTime{10, 0}}),
        allDay,
    });
    widget.show();
    settleGui();

    const auto timed =
        widget.findChildren<QToolButton*>(QStringLiteral("calendarTimedEventButton"));
    REQUIRE(timed.size() == 2);
    CHECK_FALSE(timed[0]->geometry().intersects(timed[1]->geometry()));
    auto* timeline = widget.findChild<QWidget*>(QStringLiteral("calendarTimeline"));
    REQUIRE(timeline != nullptr);
    // Both overlap on Tuesday, the second of seven columns.
    for (auto* button : timed)
    {
        CHECK(button->geometry().left() > timeline->width() / 7);
        CHECK(button->geometry().right() < timeline->width() * 3 / 7);
    }
    for (auto* button : timed)
    {
        auto* eventButton = qobject_cast<javelin::gui::calendar::CalendarEventButton*>(button);
        REQUIRE(eventButton != nullptr);
        CHECK(eventButton->textFlow() == javelin::gui::calendar::CalendarEventTextFlow::Wrapped);
        CHECK_FALSE(eventButton->text().contains(QChar{0x2026}));
    }
    const auto allDayButtons =
        widget.findChildren<QToolButton*>(QStringLiteral("calendarAllDayEventButton"));
    CHECK(allDayButtons.size() == 2);
    auto* allDayRow = widget.findChild<QWidget*>(QStringLiteral("calendarAllDayRow"));
    REQUIRE(allDayRow != nullptr);
    CHECK(allDayRow->isVisible());

    auto* scroll = widget.findChild<QScrollArea*>(QStringLiteral("calendarTimelineScroll"));
    REQUIRE(scroll != nullptr);
    CHECK(scroll->verticalScrollBar()->value() > 0);
}

TEST_CASE("week view events and day headers open the day agenda", "[gui][calendar][week]")
{
    MonthCalendarWidget widget;
    prepareWeek(widget);
    widget.setEvents({timedEvent("standup", QStringLiteral("Standup"),
                                 QDateTime{QDate{2026, 7, 17}, QTime{9, 0}},
                                 QDateTime{QDate{2026, 7, 17}, QTime{9, 30}})});
    widget.show();
    settleGui();
    QDate agendaDate;
    QString agendaEventId;
    QObject::connect(&widget, &MonthCalendarWidget::dayAgendaRequested, &widget,
                     [&agendaDate, &agendaEventId](const QDate& date, const QString&,
                                                   const QString& eventId, const QString&)
                     {
                         agendaDate = date;
                         agendaEventId = eventId;
                     });

    auto* event = widget.findChild<QToolButton*>(QStringLiteral("calendarTimedEventButton"));
    REQUIRE(event != nullptr);
    event->click();
    CHECK(agendaDate == QDate{2026, 7, 17});
    CHECK(agendaEventId == QStringLiteral("standup"));
    CHECK(widget.selectedDate() == QDate{2026, 7, 17});

    const auto headers = widget.findChildren<QToolButton*>(QStringLiteral("calendarDayHeader"));
    REQUIRE(headers.size() == 7);
    headers[0]->click();
    CHECK(agendaDate == QDate{2026, 7, 13});
    CHECK(agendaEventId.isEmpty());
    CHECK(widget.selectedDate() == QDate{2026, 7, 13});
    CHECK(headers[0]->isChecked());
}

TEST_CASE("week view drags a new event on the day column under the pointer",
          "[gui][calendar][week]")
{
    MonthCalendarWidget widget;
    prepareWeek(widget);
    widget.show();
    settleGui();
    QDateTime requestedStart;
    QDateTime requestedEnd;
    QObject::connect(&widget, &MonthCalendarWidget::emptyTimeActivated, &widget,
                     [&requestedStart, &requestedEnd](const QDateTime& start, const QDateTime& end)
                     {
                         requestedStart = start;
                         requestedEnd = end;
                     });
    auto* timeline = widget.findChild<javelin::gui::calendar::CalendarTimelineWidget*>(
        QStringLiteral("calendarTimeline"));
    REQUIRE(timeline != nullptr);
    const auto gutter = timeline->gutterWidth();
    const auto columnWidth = static_cast<double>(timeline->width() - gutter) / 7.0;
    const auto x = gutter + columnWidth * 4.5;
    const auto hour = javelin::gui::calendar::TimelinePixelsPerHour;

    sendMouseEvent(timeline, QEvent::MouseButtonPress, QPointF{x, 14.0 * hour + 2.0},
                   Qt::LeftButton, Qt::LeftButton);
    sendMouseEvent(timeline, QEvent::MouseMove, QPointF{x, 15.0 * hour + 2.0}, Qt::NoButton,
                   Qt::LeftButton);
    sendMouseEvent(timeline, QEvent::MouseButtonRelease, QPointF{x, 15.0 * hour + 2.0},
                   Qt::LeftButton, Qt::NoButton);

    CHECK(requestedStart == QDateTime{QDate{2026, 7, 17}, QTime{14, 0}});
    CHECK(requestedEnd == QDateTime{QDate{2026, 7, 17}, QTime{15, 15}});
}

TEST_CASE("timeline event labels wrap over the height their duration gives them",
          "[gui][calendar][week]")
{
    javelin::gui::calendar::CalendarEventButton button;
    button.resize(70, 120);
    button.setEventPresentation(
        QStringLiteral("09:15 Quarterly design review with the platform team"),
        QStringLiteral("Quarterly design review"), QColor{QStringLiteral("#1565c0")});
    CHECK(button.text().endsWith(QChar{0x2026}));

    button.setTextFlow(javelin::gui::calendar::CalendarEventTextFlow::Wrapped);
    CHECK(button.text() == QStringLiteral("09:15 Quarterly design review with the platform team"));

    // A tall wrapped label paints text on more than one line of the button.
    QImage image{button.size(), QImage::Format_ARGB32};
    image.fill(Qt::transparent);
    button.render(&image);
    const auto background = image.pixelColor(image.width() - 2, image.height() / 2);
    const auto lineHeight = button.fontMetrics().lineSpacing();
    const auto rowHasText = [&image, &background](const int top, const int bottom)
    {
        for (int y = top; y < bottom && y < image.height(); ++y)
        {
            for (int x = 4; x < image.width() - 4; ++x)
            {
                if (image.pixelColor(x, y) != background)
                    return true;
            }
        }
        return false;
    };
    CHECK(rowHasText(1, 1 + lineHeight));
    CHECK(rowHasText(1 + lineHeight, 1 + 2 * lineHeight));
    CHECK(rowHasText(1 + 2 * lineHeight, 1 + 3 * lineHeight));
}
