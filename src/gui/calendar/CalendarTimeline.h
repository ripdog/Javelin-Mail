#pragma once

#include <QDate>
#include <QDateTime>
#include <QString>
#include <QWidget>

#include <cstddef>
#include <functional>
#include <optional>
#include <span>
#include <vector>

class QMouseEvent;
class QPaintEvent;
class QResizeEvent;

namespace javelin::gui::calendar
{
    class CalendarEventButton;

    inline constexpr int TimelinePixelsPerHour = 64;

    /// A timed event as the timeline lays it out.
    struct TimelineSpan
    {
        QDateTime start;
        QDateTime end;
        QString title;
    };

    /// Where a span sits within its day: overlapping spans share the day in equal columns.
    struct TimelinePlacement
    {
        std::size_t span = 0;
        int column = 0;
        int columns = 1;
    };

    /// The minute of `day` that `value` falls on, clamped to the day. An `end` at midnight on
    /// `day` itself is the start of the day.
    [[nodiscard]] int timelineMinuteOfDay(const QDateTime& value, const QDate& day, bool end);
    [[nodiscard]] std::vector<TimelinePlacement>
    timelinePlacements(std::span<const TimelineSpan> spans, const QDate& day);

    /// The hours of one or more days side by side, with each day's timed events placed by time.
    /// Pressing or dragging over empty time proposes a new event on that day.
    class CalendarTimelineWidget final : public QWidget
    {
        Q_OBJECT

      public:
        /// Creates the button presenting span `spanIndex` of day `dayIndex`.
        using ButtonFactory = std::function<CalendarEventButton*(
            std::size_t dayIndex, std::size_t spanIndex, QWidget* parent)>;

        explicit CalendarTimelineWidget(QWidget* parent = nullptr);

        /// Replaces the days and their timed events; `spansByDay[i]` belongs to `days[i]`.
        void setDays(std::vector<QDate> days,
                     const std::vector<std::vector<TimelineSpan>>& spansByDay,
                     const ButtonFactory& createButton);
        /// Shades one day's column; an invalid date shades none.
        void setHighlightedDay(const QDate& day);
        [[nodiscard]] const std::vector<CalendarEventButton*>& buttons() const;
        [[nodiscard]] int gutterWidth() const;

      Q_SIGNALS:
        void newEventRequested(QDateTime start, QDateTime end);

      protected:
        void paintEvent(QPaintEvent* event) override;
        void resizeEvent(QResizeEvent* event) override;
        void mousePressEvent(QMouseEvent* event) override;
        void mouseMoveEvent(QMouseEvent* event) override;
        void mouseReleaseEvent(QMouseEvent* event) override;

      private:
        struct PressedTime
        {
            std::size_t day = 0;
            int block = 0;
        };

        [[nodiscard]] int dayWidth() const;
        [[nodiscard]] int dayLeft(std::size_t day) const;
        [[nodiscard]] std::optional<std::size_t> dayAt(qreal x) const;
        void showNewEventPreview(std::size_t day, int firstBlock, int lastBlock);
        void layoutNewEventPreview();
        void layoutButtons();
        void layoutSpan(QWidget& widget, std::size_t day, int column, int columns, int startMinute,
                        int endMinute) const;

        std::vector<QDate> m_days;
        QDate m_highlightedDay;
        std::vector<CalendarEventButton*> m_buttons;
        CalendarEventButton* m_newEventPreview = nullptr;
        std::optional<PressedTime> m_pressed;
        bool m_dragged = false;
    };
} // namespace javelin::gui::calendar
