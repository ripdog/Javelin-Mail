#include "gui/calendar/CalendarTimeline.h"

#include "gui/calendar/CalendarEventButton.h"

#include <KLocalizedString>

#include <QFontMetrics>
#include <QLocale>
#include <QMouseEvent>
#include <QPainter>
#include <QResizeEvent>

#include <algorithm>
#include <numeric>
#include <utility>

namespace javelin::gui::calendar
{
    namespace
    {
        constexpr int QuarterHourPixels = TimelinePixelsPerHour / 4;
        constexpr int TimelineHeight = 24 * TimelinePixelsPerHour + 1;
        constexpr int TimeGutterHorizontalPadding = 12;
        constexpr int EventGap = 3;
        constexpr int MinutesPerDay = 24 * 60;

        [[nodiscard]] int blockAt(const qreal y)
        {
            return std::clamp(static_cast<int>(y) / QuarterHourPixels, 0, 24 * 4 - 1);
        }
    } // namespace

    int timelineMinuteOfDay(const QDateTime& value, const QDate& day, const bool end)
    {
        if (value.date() < day)
            return 0;
        if (value.date() > day)
            return MinutesPerDay;
        if (end && value.time() == QTime{0, 0})
            return 0;
        return value.time().hour() * 60 + value.time().minute();
    }

    std::vector<TimelinePlacement> timelinePlacements(const std::span<const TimelineSpan> spans,
                                                      const QDate& day)
    {
        std::vector<std::size_t> order(spans.size());
        std::iota(order.begin(), order.end(), std::size_t{0});
        std::ranges::sort(order,
                          [spans](const std::size_t leftIndex, const std::size_t rightIndex)
                          {
                              const auto& left = spans[leftIndex];
                              const auto& right = spans[rightIndex];
                              if (left.start != right.start)
                                  return left.start < right.start;
                              if (left.end != right.end)
                                  return left.end < right.end;
                              return left.title.localeAwareCompare(right.title) < 0;
                          });

        std::vector<TimelinePlacement> result;
        result.reserve(order.size());
        std::size_t first = 0;
        while (first < order.size())
        {
            auto clusterEnd = spans[order[first]].end;
            std::size_t last = first + 1;
            while (last < order.size() && spans[order[last]].start < clusterEnd)
            {
                clusterEnd = std::max(clusterEnd, spans[order[last]].end);
                ++last;
            }

            std::vector<int> columnEnds;
            const auto clusterStart = result.size();
            for (std::size_t index = first; index < last; ++index)
            {
                const auto& span = spans[order[index]];
                const auto startMinute = timelineMinuteOfDay(span.start, day, false);
                const auto endMinute =
                    std::max(timelineMinuteOfDay(span.end, day, true), startMinute + 1);
                int column = 0;
                for (; column < static_cast<int>(columnEnds.size()); ++column)
                {
                    if (columnEnds[static_cast<std::size_t>(column)] <= startMinute)
                        break;
                }
                if (column == static_cast<int>(columnEnds.size()))
                    columnEnds.push_back(endMinute);
                else
                    columnEnds[static_cast<std::size_t>(column)] = endMinute;
                result.push_back({.span = order[index], .column = column, .columns = 1});
            }
            const auto columns = std::max(1, static_cast<int>(columnEnds.size()));
            for (auto index = clusterStart; index < result.size(); ++index)
                result[index].columns = columns;
            first = last;
        }
        return result;
    }

    CalendarTimelineWidget::CalendarTimelineWidget(QWidget* parent) : QWidget(parent)
    {
        setMinimumHeight(TimelineHeight);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    }

    void CalendarTimelineWidget::setDays(std::vector<QDate> days,
                                         const std::vector<std::vector<TimelineSpan>>& spansByDay,
                                         const ButtonFactory& createButton)
    {
        m_days = std::move(days);
        delete std::exchange(m_newEventPreview, nullptr);
        m_pressed.reset();
        for (auto* button : std::exchange(m_buttons, {}))
            delete button;

        for (std::size_t day = 0; day < m_days.size() && day < spansByDay.size(); ++day)
        {
            const auto& spans = spansByDay[day];
            for (const auto& placement : timelinePlacements(spans, m_days[day]))
            {
                auto* button = createButton(day, placement.span, this);
                button->setTextFlow(CalendarEventTextFlow::Wrapped);
                const auto& span = spans[placement.span];
                button->setProperty("timelineDay", static_cast<qulonglong>(day));
                button->setProperty("timelineColumn", placement.column);
                button->setProperty("timelineColumns", placement.columns);
                button->setProperty("timelineStartMinute",
                                    timelineMinuteOfDay(span.start, m_days[day], false));
                button->setProperty("timelineEndMinute",
                                    timelineMinuteOfDay(span.end, m_days[day], true));
                button->show();
                m_buttons.push_back(button);
            }
        }
        layoutButtons();
        update();
    }

    void CalendarTimelineWidget::setHighlightedDay(const QDate& day)
    {
        if (m_highlightedDay == day)
            return;
        m_highlightedDay = day;
        update();
    }

    const std::vector<CalendarEventButton*>& CalendarTimelineWidget::buttons() const
    {
        return m_buttons;
    }

    int CalendarTimelineWidget::gutterWidth() const
    {
        const QLocale locale;
        int widest = 0;
        for (int hour = 0; hour < 24; ++hour)
        {
            widest = std::max(widest, fontMetrics().horizontalAdvance(
                                          locale.toString(QTime{hour, 0}, QLocale::ShortFormat)));
        }
        return widest + TimeGutterHorizontalPadding;
    }

    void CalendarTimelineWidget::paintEvent(QPaintEvent* event)
    {
        Q_UNUSED(event);
        QPainter painter{this};
        painter.fillRect(rect(), palette().color(QPalette::Base));
        const auto gutter = gutterWidth();
        if (const auto highlighted = std::ranges::find(m_days, m_highlightedDay);
            highlighted != m_days.end() && m_days.size() > 1)
        {
            const auto day = static_cast<std::size_t>(highlighted - m_days.begin());
            painter.fillRect(QRect{dayLeft(day), 0, dayWidth(), height()},
                             palette().color(QPalette::AlternateBase));
        }
        const auto pale = palette().color(QPalette::Midlight);
        const auto dark = palette().color(QPalette::Mid);
        const auto text = palette().color(QPalette::Text);
        for (int quarter = 0; quarter <= 24 * 4; ++quarter)
        {
            const auto y = quarter * QuarterHourPixels;
            painter.setPen(quarter % 4 == 0 ? dark : pale);
            painter.drawLine(gutter, y, width(), y);
            if (quarter < 24 * 4 && quarter % 4 == 0)
            {
                painter.setPen(text);
                painter.drawText(
                    QRect{4, y + 2, gutter - TimeGutterHorizontalPadding, fontMetrics().height()},
                    Qt::AlignRight | Qt::AlignTop,
                    QLocale{}.toString(QTime{quarter / 4, 0}, QLocale::ShortFormat));
            }
        }
        painter.setPen(dark);
        for (std::size_t day = 0; day < m_days.size(); ++day)
            painter.drawLine(dayLeft(day), 0, dayLeft(day), height());
    }

    void CalendarTimelineWidget::resizeEvent(QResizeEvent* event)
    {
        QWidget::resizeEvent(event);
        layoutButtons();
        layoutNewEventPreview();
    }

    void CalendarTimelineWidget::mousePressEvent(QMouseEvent* event)
    {
        const auto day = dayAt(event->position().x());
        if (event->button() != Qt::LeftButton || !day.has_value())
        {
            QWidget::mousePressEvent(event);
            return;
        }

        m_pressed = PressedTime{.day = *day, .block = blockAt(event->position().y())};
        m_dragged = false;
        showNewEventPreview(m_pressed->day, m_pressed->block, m_pressed->block + 3);
        event->accept();
    }

    void CalendarTimelineWidget::mouseMoveEvent(QMouseEvent* event)
    {
        if (!m_pressed || !event->buttons().testFlag(Qt::LeftButton))
        {
            QWidget::mouseMoveEvent(event);
            return;
        }

        m_dragged = true;
        const auto currentBlock = blockAt(event->position().y());
        showNewEventPreview(m_pressed->day, std::min(m_pressed->block, currentBlock),
                            std::max(m_pressed->block, currentBlock));
        event->accept();
    }

    void CalendarTimelineWidget::mouseReleaseEvent(QMouseEvent* event)
    {
        if (event->button() != Qt::LeftButton || !m_pressed)
        {
            QWidget::mouseReleaseEvent(event);
            return;
        }

        const auto pressed = *std::exchange(m_pressed, std::nullopt);
        const auto releasedBlock = blockAt(event->position().y());
        const auto firstBlock = m_dragged ? std::min(pressed.block, releasedBlock) : pressed.block;
        const auto lastBlock =
            m_dragged ? std::max(pressed.block, releasedBlock) : pressed.block + 3;
        const QDateTime midnight{m_days[pressed.day], QTime{0, 0}};
        delete std::exchange(m_newEventPreview, nullptr);
        event->accept();
        Q_EMIT newEventRequested(midnight.addSecs(firstBlock * 15 * 60),
                                 midnight.addSecs((lastBlock + 1) * 15 * 60));
    }

    int CalendarTimelineWidget::dayWidth() const
    {
        const auto days = std::max<std::size_t>(1, m_days.size());
        return std::max(1, (width() - gutterWidth()) / static_cast<int>(days));
    }

    int CalendarTimelineWidget::dayLeft(const std::size_t day) const
    {
        return gutterWidth() + static_cast<int>(day) * dayWidth();
    }

    std::optional<std::size_t> CalendarTimelineWidget::dayAt(const qreal x) const
    {
        const auto gutter = gutterWidth();
        if (m_days.empty() || x < gutter)
            return std::nullopt;
        const auto day = static_cast<std::size_t>((static_cast<int>(x) - gutter) / dayWidth());
        return std::min(day, m_days.size() - 1);
    }

    void CalendarTimelineWidget::showNewEventPreview(const std::size_t day, const int firstBlock,
                                                     const int lastBlock)
    {
        if (m_newEventPreview == nullptr)
        {
            m_newEventPreview = new CalendarEventButton(this);
            m_newEventPreview->setObjectName(QStringLiteral("calendarTimelineNewEventButton"));
            m_newEventPreview->setFocusPolicy(Qt::NoFocus);
            m_newEventPreview->setTextFlow(CalendarEventTextFlow::Wrapped);
            m_newEventPreview->setAttribute(Qt::WA_TransparentForMouseEvents);
            m_newEventPreview->setEventPresentation(i18n("New Event"), i18n("New Event"),
                                                    palette().color(QPalette::Highlight));
            m_newEventPreview->show();
            m_newEventPreview->raise();
        }
        m_newEventPreview->setProperty("timelineDay", static_cast<qulonglong>(day));
        m_newEventPreview->setProperty("timelineStartMinute", firstBlock * 15);
        m_newEventPreview->setProperty("timelineEndMinute", (lastBlock + 1) * 15);
        layoutNewEventPreview();
    }

    void CalendarTimelineWidget::layoutNewEventPreview()
    {
        if (m_newEventPreview == nullptr)
            return;
        layoutSpan(
            *m_newEventPreview,
            static_cast<std::size_t>(m_newEventPreview->property("timelineDay").toULongLong()), 0,
            1, m_newEventPreview->property("timelineStartMinute").toInt(),
            m_newEventPreview->property("timelineEndMinute").toInt());
    }

    void CalendarTimelineWidget::layoutButtons()
    {
        for (auto* button : m_buttons)
        {
            layoutSpan(*button,
                       static_cast<std::size_t>(button->property("timelineDay").toULongLong()),
                       button->property("timelineColumn").toInt(),
                       button->property("timelineColumns").toInt(),
                       button->property("timelineStartMinute").toInt(),
                       button->property("timelineEndMinute").toInt());
        }
    }

    void CalendarTimelineWidget::layoutSpan(QWidget& widget, const std::size_t day,
                                            const int column, const int columns,
                                            const int startMinute, const int endMinute) const
    {
        const auto start = std::clamp(startMinute, 0, MinutesPerDay);
        auto end = std::clamp(endMinute, 0, MinutesPerDay);
        if (end <= start)
            end = std::min(MinutesPerDay, start + 15);
        const auto columnWidth = std::max(1, (dayWidth() - EventGap) / std::max(1, columns));
        const auto x = dayLeft(day) + column * columnWidth + EventGap;
        const auto y = start * TimelinePixelsPerHour / 60 + 1;
        const auto height = std::max(22, (end - start) * TimelinePixelsPerHour / 60 - 2);
        widget.setGeometry(x, y, std::max(24, columnWidth - EventGap), height);
    }
} // namespace javelin::gui::calendar
