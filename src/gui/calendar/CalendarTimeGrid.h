#pragma once

#include <QDate>
#include <QDateTime>
#include <QLocale>
#include <QString>
#include <QWidget>

#include <span>
#include <vector>

class QEvent;
class QHBoxLayout;
class QScrollArea;
class QToolButton;

namespace javelin::gui::calendar
{
    class CalendarEventButton;
    class CalendarTimelineWidget;
    struct MonthEvent;

    /// The Week and Day views: a header per day, the days' all-day events, then their hours
    /// with timed events placed by time.
    class CalendarTimeGridWidget final : public QWidget
    {
        Q_OBJECT

      public:
        explicit CalendarTimeGridWidget(QWidget* parent = nullptr);

        /// Presents `events` across `days`; events outside the days are ignored.
        void setPresentation(std::vector<QDate> days, const QDate& selectedDate,
                             const QLocale& locale, std::span<const MonthEvent> events);
        void setSelectedDate(const QDate& date);

      Q_SIGNALS:
        void dayActivated(QDate date);
        void eventActivated(QDate date, QString accountId, QString eventId, QString recurrenceId);
        void eventContextMenuRequested(QPoint globalPosition, QString accountId, QString eventId,
                                       QString recurrenceId);
        void newEventRequested(QDateTime start, QDateTime end);

      protected:
        void changeEvent(QEvent* event) override;

      private:
        void rebuildHeaders();
        void alignColumns();
        [[nodiscard]] CalendarEventButton* createEventButton(const MonthEvent& event,
                                                             const QDate& date, QWidget* parent);

        std::vector<QDate> m_days;
        QDate m_selectedDate;
        QLocale m_locale;
        QWidget* m_headerRow = nullptr;
        QHBoxLayout* m_headerLayout = nullptr;
        std::vector<QToolButton*> m_headers;
        QWidget* m_allDayRow = nullptr;
        QHBoxLayout* m_allDayLayout = nullptr;
        std::vector<QWidget*> m_allDayColumns;
        QScrollArea* m_scroll = nullptr;
        CalendarTimelineWidget* m_timeline = nullptr;
        bool m_workingHoursScrollPending = true;
    };
} // namespace javelin::gui::calendar
