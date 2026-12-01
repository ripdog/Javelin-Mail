#include "gui/calendar/CalendarTimeGrid.h"

#include "gui/calendar/CalendarEventButton.h"
#include "gui/calendar/CalendarPresentation.h"
#include "gui/calendar/CalendarTimeline.h"
#include "gui/calendar/CalendarViewMode.h"
#include "gui/calendar/MonthCalendarLayout.h"
#include "gui/calendar/MonthCalendarWidget.h"

#include <KLocalizedString>

#include <QEvent>
#include <QHBoxLayout>
#include <QScrollArea>
#include <QScrollBar>
#include <QStyle>
#include <QToolButton>
#include <QVBoxLayout>

#include <algorithm>
#include <utility>

namespace javelin::gui::calendar
{
    namespace
    {
        [[nodiscard]] bool occursOn(const MonthEvent& event, const QDate& date)
        {
            return event.start.date() <= date && monthEventLastDate(event.start, event.end) >= date;
        }

        [[nodiscard]] QString eventKeyPart(const std::optional<std::string>& value)
        {
            return QString::fromStdString(value.value_or(std::string{}));
        }
    } // namespace

    CalendarTimeGridWidget::CalendarTimeGridWidget(QWidget* parent) : QWidget(parent)
    {
        setObjectName(QStringLiteral("calendarTimeGrid"));
        auto* layout = new QVBoxLayout(this);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->setSpacing(0);

        m_headerRow = new QWidget(this);
        m_headerLayout = new QHBoxLayout(m_headerRow);
        m_headerLayout->setContentsMargins(0, 0, 0, 0);
        m_headerLayout->setSpacing(0);
        layout->addWidget(m_headerRow);

        m_allDayRow = new QWidget(this);
        m_allDayRow->setObjectName(QStringLiteral("calendarAllDayRow"));
        m_allDayRow->setAccessibleName(i18n("All-day events"));
        m_allDayLayout = new QHBoxLayout(m_allDayRow);
        m_allDayLayout->setContentsMargins(0, 2, 0, 2);
        m_allDayLayout->setSpacing(0);
        layout->addWidget(m_allDayRow);

        m_scroll = new QScrollArea(this);
        m_scroll->setObjectName(QStringLiteral("calendarTimelineScroll"));
        m_scroll->setFrameShape(QFrame::NoFrame);
        m_scroll->setFocusPolicy(Qt::NoFocus);
        m_scroll->setWidgetResizable(true);
        m_scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        // A permanent scroll bar keeps the headers above aligned with the day columns.
        m_scroll->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOn);
        m_timeline = new CalendarTimelineWidget(m_scroll);
        m_timeline->setObjectName(QStringLiteral("calendarTimeline"));
        m_scroll->setWidget(m_timeline);
        layout->addWidget(m_scroll, 1);

        connect(m_timeline, &CalendarTimelineWidget::newEventRequested, this,
                &CalendarTimeGridWidget::newEventRequested);
        connect(m_scroll->verticalScrollBar(), &QScrollBar::rangeChanged, this,
                [this](const int, const int maximum)
                {
                    if (!m_workingHoursScrollPending || maximum <= 0)
                        return;
                    m_workingHoursScrollPending = false;
                    m_scroll->verticalScrollBar()->setValue(
                        std::min(8 * TimelinePixelsPerHour, maximum));
                });
    }

    void CalendarTimeGridWidget::setPresentation(std::vector<QDate> days, const QDate& selectedDate,
                                                 const QLocale& locale,
                                                 const std::span<const MonthEvent> events)
    {
        const auto daysChanged = days != m_days || locale != m_locale;
        m_days = std::move(days);
        m_selectedDate = selectedDate;
        m_locale = locale;
        if (daysChanged)
            rebuildHeaders();
        else
            setSelectedDate(selectedDate);

        for (auto* column : m_allDayColumns)
        {
            while (auto* item = column->layout()->takeAt(0))
            {
                delete item->widget();
                delete item;
            }
        }

        std::vector<const MonthEvent*> visible;
        for (const auto& event : events)
        {
            if (std::ranges::any_of(m_days,
                                    [&event](const QDate& day) { return occursOn(event, day); }))
                visible.push_back(&event);
        }
        std::ranges::sort(visible,
                          [](const MonthEvent* left, const MonthEvent* right)
                          {
                              if (left->start != right->start)
                                  return left->start < right->start;
                              return left->title.localeAwareCompare(right->title) < 0;
                          });

        bool hasAllDay = false;
        std::vector<std::vector<const MonthEvent*>> timedByDay(m_days.size());
        std::vector<std::vector<TimelineSpan>> spansByDay(m_days.size());
        for (std::size_t day = 0; day < m_days.size(); ++day)
        {
            for (const auto* event : visible)
            {
                if (!occursOn(*event, m_days[day]))
                    continue;
                if (event->allDay)
                {
                    hasAllDay = true;
                    m_allDayColumns[day]->layout()->addWidget(
                        createEventButton(*event, m_days[day], m_allDayColumns[day]));
                    continue;
                }
                timedByDay[day].push_back(event);
                spansByDay[day].push_back(
                    {.start = event->start, .end = event->end, .title = event->title});
            }
        }
        m_allDayRow->setVisible(hasAllDay);

        m_timeline->setAccessibleName(
            m_days.size() == 1
                ? i18n("Timed schedule for %1",
                       m_locale.toString(m_days.front(), QLocale::LongFormat))
                : i18n("Timed schedule for %1",
                       calendarViewTitle(CalendarViewMode::Week, m_days.front(), m_locale)));
        m_timeline->setDays(
            m_days, spansByDay,
            [this, &timedByDay](const std::size_t day, const std::size_t span, QWidget* parent)
            { return createEventButton(*timedByDay[day][span], m_days[day], parent); });
        m_timeline->setHighlightedDay(m_selectedDate);
    }

    void CalendarTimeGridWidget::setSelectedDate(const QDate& date)
    {
        m_selectedDate = date;
        for (std::size_t day = 0; day < m_headers.size(); ++day)
            m_headers[day]->setChecked(m_days[day] == date);
        m_timeline->setHighlightedDay(date);
    }

    void CalendarTimeGridWidget::changeEvent(QEvent* event)
    {
        QWidget::changeEvent(event);
        if (event->type() == QEvent::FontChange || event->type() == QEvent::StyleChange)
            alignColumns();
    }

    void CalendarTimeGridWidget::rebuildHeaders()
    {
        while (auto* item = m_headerLayout->takeAt(0))
        {
            delete item->widget();
            delete item;
        }
        while (auto* item = m_allDayLayout->takeAt(0))
        {
            delete item->widget();
            delete item;
        }
        m_headers.clear();
        m_allDayColumns.clear();

        m_headerLayout->addSpacing(0);
        m_allDayLayout->addSpacing(0);
        const auto today = QDate::currentDate();
        for (const auto& date : m_days)
        {
            auto* header = new QToolButton(m_headerRow);
            header->setObjectName(QStringLiteral("calendarDayHeader"));
            header->setAutoRaise(true);
            header->setCheckable(true);
            header->setChecked(date == m_selectedDate);
            header->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
            header->setText(i18nc("@action:button calendar day column header, weekday and day",
                                  "%1 %2", m_locale.dayName(date.dayOfWeek(), QLocale::ShortFormat),
                                  QString::number(date.day())));
            header->setAccessibleName(m_locale.toString(date, QLocale::LongFormat));
            header->setToolTip(
                i18n("Show the agenda for %1", m_locale.toString(date, QLocale::LongFormat)));
            if (date == today)
            {
                auto font = header->font();
                font.setBold(true);
                header->setFont(font);
            }
            connect(header, &QToolButton::clicked, this,
                    [this, date]
                    {
                        setSelectedDate(date);
                        Q_EMIT dayActivated(date);
                    });
            m_headerLayout->addWidget(header, 1);
            m_headers.push_back(header);

            auto* column = new QWidget(m_allDayRow);
            column->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
            auto* columnLayout = new QVBoxLayout(column);
            columnLayout->setContentsMargins(2, 0, 2, 0);
            columnLayout->setSpacing(2);
            m_allDayLayout->addWidget(column, 1);
            m_allDayColumns.push_back(column);
        }
        m_headerLayout->addSpacing(0);
        m_allDayLayout->addSpacing(0);
        alignColumns();
    }

    void CalendarTimeGridWidget::alignColumns()
    {
        // The rows above the timeline leave room for its hour gutter and scroll bar.
        const auto gutter = m_timeline->gutterWidth();
        const auto scrollBar = style()->pixelMetric(QStyle::PM_ScrollBarExtent, nullptr, this);
        for (auto* layout : {m_headerLayout, m_allDayLayout})
        {
            if (layout->count() < 2)
                continue;
            if (auto* leading = layout->itemAt(0)->spacerItem(); leading != nullptr)
                leading->changeSize(gutter, 0, QSizePolicy::Fixed, QSizePolicy::Minimum);
            if (auto* trailing = layout->itemAt(layout->count() - 1)->spacerItem();
                trailing != nullptr)
                trailing->changeSize(scrollBar, 0, QSizePolicy::Fixed, QSizePolicy::Minimum);
            layout->invalidate();
        }
    }

    CalendarEventButton* CalendarTimeGridWidget::createEventButton(const MonthEvent& event,
                                                                   const QDate& date,
                                                                   QWidget* parent)
    {
        auto* button = new CalendarEventButton(parent);
        button->setObjectName(event.allDay ? QStringLiteral("calendarAllDayEventButton")
                                           : QStringLiteral("calendarTimedEventButton"));
        button->setCalendarEventPresentation(event.title, event.start, event.end, event.allDay,
                                             event.recurring, date,
                                             monthEventAccessibleName(event, date), event.color);
        button->setToolTip(event.title);
        connect(button, &QToolButton::clicked, this,
                [this, date, accountId = QString::fromStdString(event.accountId),
                 eventId = QString::fromStdString(event.eventId),
                 recurrenceId = eventKeyPart(event.recurrenceId)]
                { Q_EMIT eventActivated(date, accountId, eventId, recurrenceId); });
        connect(button, &CalendarEventButton::contextMenuRequested, this,
                [this, accountId = QString::fromStdString(event.accountId),
                 eventId = QString::fromStdString(event.eventId),
                 recurrenceId = eventKeyPart(event.recurrenceId)](const QPoint& globalPosition)
                {
                    Q_EMIT eventContextMenuRequested(globalPosition, accountId, eventId,
                                                     recurrenceId);
                });
        return button;
    }
} // namespace javelin::gui::calendar
