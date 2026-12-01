#pragma once

#include <QColor>
#include <QDate>
#include <QDateTime>
#include <QLocale>
#include <QWidget>

#include "gui/calendar/CalendarViewMode.h"
#include "jmap/calendar/CalendarTypes.h"

#include <array>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

class QLabel;
class QFocusEvent;
class QGridLayout;
class QMenu;
class QResizeEvent;
class QToolButton;

namespace javelin::gui::calendar
{
    struct MonthEvent
    {
        std::string accountId;
        std::string calendarId;
        std::string eventId;
        QString title;
        QColor color;
        QDateTime start;
        QDateTime end;
        bool allDay = false;
        std::optional<std::string> recurrenceId;
        bool recurring = false;
    };

    struct CalendarDisplay
    {
        std::string id;
        std::string ownerAccountId;
        std::string accountId;
        std::string calendarId;
        QString accountName;
        QString name;
        QColor color;
        bool subscribed = false;
        bool writable = false;
        bool canSetColor = false;
        bool canSetDefaultAlerts = false;
        bool deletable = false;
        bool defaultDestination = false;
        std::unordered_map<std::string, javelin::jmap::calendar::Alert> defaultAlertsWithTime = {};
        std::unordered_map<std::string, javelin::jmap::calendar::Alert> defaultAlertsWithoutTime =
            {};
    };

    struct CalendarAccountDisplay
    {
        std::string id;
        QString name;
    };

    struct CalendarIdentity
    {
        std::string ownerAccountId;
        std::string accountId;
        std::string calendarId;

        friend bool operator==(const CalendarIdentity&, const CalendarIdentity&) = default;
    };

    struct CalendarColorEdit
    {
        CalendarIdentity calendar;
        std::optional<std::string> color;
    };

    struct CalendarDefaultAlertsEdit
    {
        CalendarIdentity calendar;
        std::unordered_map<std::string, javelin::jmap::calendar::Alert> withTime;
        std::unordered_map<std::string, javelin::jmap::calendar::Alert> withoutTime;
    };

    struct PendingInvitationDisplay
    {
        QString accountId;
        QString eventId;
        QString recurrenceId;
        QDate navigationDate;
        QString title;
        QString organizer;
        QDateTime displayTime;
        bool allDay = false;
    };

    class AccessibleDayCell;
    class AccessibleMonthCalendar;
    class AccessibleMonthCalendarGrid;
    class CalendarTimeGridWidget;
    class DayCellWidget;
    class MonthCalendarGridWidget;

    class MonthCalendarWidget final : public QWidget
    {
        Q_OBJECT

      public:
        explicit MonthCalendarWidget(QWidget* parent = nullptr);

        void setLocale(const QLocale& locale);
        void setDisplayedMonth(const QDate& month);
        void setViewMode(CalendarViewMode mode);
        /// Selects `date`, moving the visible period to include it.
        void showDate(const QDate& date);
        void setEvents(std::vector<MonthEvent> events);
        void setCalendars(std::vector<CalendarDisplay> calendars);
        void setPresentation(std::vector<CalendarDisplay> calendars,
                             std::vector<MonthEvent> events);
        void setCalendarAccounts(std::vector<CalendarAccountDisplay> accounts);
        void setPendingInvitations(std::vector<PendingInvitationDisplay> invitations);
        void applicationPaletteChanged();

        [[nodiscard]] CalendarViewMode viewMode() const;
        [[nodiscard]] QDate displayedMonth() const;
        [[nodiscard]] QDate selectedDate() const;
        [[nodiscard]] QDate visibleStart() const;
        [[nodiscard]] QDate visibleEnd() const;
        [[nodiscard]] QDate cellDate(int index) const;
        [[nodiscard]] int cellCount() const;
        [[nodiscard]] std::vector<MonthEvent> eventsForDate(const QDate& date) const;
        [[nodiscard]] QMenu* calendarMenu() const;

      public Q_SLOTS:
        void createEvent();
        void manageCalendars();
        /// Moves back or forward one month, week or day, following the view mode.
        void showPrevious();
        void showNext();
        void showToday();
        void showDatePicker();
        void setSelectedDateFromAgenda(const QDate& date);

      Q_SIGNALS:
        void visibleIntervalChanged(const QDate& start, const QDate& end);
        void viewModeChanged(javelin::gui::calendar::CalendarViewMode mode);
        void selectionChanged(const QDate& date);
        void eventPresentationChanged();
        void dayAgendaRequested(const QDate& date, const QString& accountId, const QString& eventId,
                                const QString& recurrenceId);
        void eventActivated(const QString& accountId, const QString& eventId,
                            const QString& recurrenceId);
        void eventEditRequested(const QString& accountId, const QString& eventId,
                                const QString& recurrenceId);
        void pendingInvitationActivated(const QString& accountId, const QString& eventId,
                                        const QString& recurrenceId, const QDate& navigationDate);
        void eventContextMenuRequested(const QPoint& globalPosition, const QString& accountId,
                                       const QString& eventId, const QString& recurrenceId);
        void eventContextActionRequested(const QString& actionId, const QString& accountId,
                                         const QString& eventId, const QString& recurrenceId,
                                         const QString& targetCalendarId);
        void emptyTimeActivated(const QDateTime& start, const QDateTime& end);
        void calendarSubscriptionChanged(CalendarIdentity calendar, bool subscribed);
        void defaultCalendarChanged(const QString& ownerAccountId, const QString& accountId,
                                    const QString& calendarId);
        void calendarCreationRequested(const QString& accountId, const QString& name,
                                       const QString& color);
        void calendarDeletionRequested(CalendarIdentity calendar);
        void calendarColorsChanged(std::vector<CalendarColorEdit> changes);
        void calendarManagerChangesSaved(std::vector<CalendarColorEdit> colorChanges,
                                         std::vector<CalendarDefaultAlertsEdit> alertChanges);

      protected:
        void keyPressEvent(QKeyEvent* event) override;
        void focusInEvent(QFocusEvent* event) override;
        void resizeEvent(QResizeEvent* event) override;
        void changeEvent(QEvent* event) override;

      private:
        friend class AccessibleDayCell;
        friend class AccessibleMonthCalendar;
        friend class AccessibleMonthCalendarGrid;

        [[nodiscard]] QDate anchorDate() const;
        void rebuildDates();
        void updateEventPresentation();
        void rebuildCalendarMenu();
        void applyCalendarColors();
        [[nodiscard]] QColor defaultCalendarColor(const CalendarDisplay& calendar) const;
        [[nodiscard]] QColor effectiveCalendarColor(const std::string& calendarId) const;
        void selectDate(const QDate& date);
        void scheduleEventPresentationUpdate();
        [[nodiscard]] DayCellWidget* cellForDate(const QDate& date) const;
        void notifyAccessibilityGridChanged();
        void notifyAccessibilitySelectionChanged();

        QLocale m_locale;
        CalendarViewMode m_viewMode = CalendarViewMode::Month;
        QDate m_displayedMonth;
        QDate m_selectedDate;
        MonthCalendarGridWidget* m_gridHost = nullptr;
        CalendarTimeGridWidget* m_timeGrid = nullptr;
        QGridLayout* m_grid = nullptr;
        QLabel* m_title = nullptr;
        QWidget* m_invitationBanner = nullptr;
        QLabel* m_invitationLabel = nullptr;
        QToolButton* m_viewInvitations = nullptr;
        QMenu* m_invitationMenu = nullptr;
        QMenu* m_calendarMenu = nullptr;
        std::array<QLabel*, 7> m_weekdayHeaders{};
        std::array<DayCellWidget*, 42> m_cells{};
        std::vector<CalendarDisplay> m_calendars;
        std::vector<CalendarAccountDisplay> m_calendarAccounts;
        std::vector<MonthEvent> m_events;
        bool m_eventPresentationUpdatePending = false;
    };
} // namespace javelin::gui::calendar
