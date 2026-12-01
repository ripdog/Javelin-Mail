#include "gui/shell/CalendarTabController.h"

#include "app/CalendarApplicationPorts.h"
#include "gui/calendar/CalendarDefaultNotificationsDialog.h"
#include "gui/calendar/CalendarEventButton.h"
#include "gui/calendar/CalendarNotificationEditor.h"
#include "gui/calendar/EventDialog.h"
#include "gui/calendar/MonthCalendarWidget.h"
#include "gui/settings/GuiSettings.h"

#include <KDatePicker>
#include <KMessageWidget>

#include <QAction>
#include <QApplication>
#include <QDate>
#include <QDialog>
#include <QPointer>
#include <QPushButton>
#include <QStackedWidget>
#include <QTabWidget>
#include <QTimer>

#include <catch2/catch_test_macros.hpp>

#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace
{
    class Reader final : public javelin::app::CalendarReadPort
    {
      public:
        bool writable = true;
        std::vector<javelin::jmap::calendar::CalendarEvent> cachedEvents;
        std::vector<javelin::jmap::calendar::Occurrence> cachedOccurrences;
        javelin::jmap::cache::CalendarWindowFreshness freshness =
            javelin::jmap::cache::CalendarWindowFreshness::Current;
        int accountReadCount = 0;
        int calendarReadCount = 0;

        QCoro::Task<javelin::jmap::calendar::CalendarLoadResult>
        loadCached(std::string accountId, javelin::jmap::calendar::VisibleInterval interval,
                   javelin::jmap::calendar::TimeZoneId displayTimeZone) override
        {
            co_return std::optional<javelin::jmap::cache::CachedCalendarWindow>{
                javelin::jmap::cache::CachedCalendarWindow{
                    .window =
                        {
                            .accountId = accountId,
                            .start = interval.start,
                            .end = interval.end,
                            .displayTimeZone = displayTimeZone,
                            .queryState = "q1",
                            .eventState = "e1",
                            .events = cachedEvents,
                            .occurrences = cachedOccurrences,
                        },
                    .freshness = freshness,
                }};
        }

        QCoro::Task<javelin::jmap::calendar::CalendarAccountsResult> accounts() override
        {
            ++accountReadCount;
            co_return std::vector<javelin::jmap::cache::CalendarAccount>{{
                .ownerAccountId = "owner-1",
                .accountId = "calendar-1",
                .name = "Personal",
            }};
        }

        QCoro::Task<javelin::jmap::calendar::CalendarListResult>
        calendars(std::string accountId) override
        {
            ++calendarReadCount;
            co_return std::vector<javelin::jmap::calendar::Calendar>{{
                .accountId = accountId,
                .id = "cal-1",
                .name = "Personal",
                .description = std::nullopt,
                .color = std::nullopt,
                .sortOrder = 0,
                .isSubscribed = true,
                .isVisible = true,
                .isDefault = true,
                .timeZone = std::nullopt,
                .defaultAlertsWithTime = {},
                .defaultAlertsWithoutTime = {},
                .myRights = {.mayReadFreeBusy = true,
                             .mayReadItems = true,
                             .mayWriteAll = writable,
                             .mayWriteOwn = writable,
                             .mayUpdatePrivate = true,
                             .mayRSVP = true,
                             .mayShare = false,
                             .mayDelete = false},
            }};
        }

        QCoro::Task<javelin::jmap::calendar::ParticipantIdentityListResult>
        participantIdentities(std::string) override
        {
            co_return std::vector<javelin::jmap::calendar::ParticipantIdentity>{};
        }

        QCoro::Task<javelin::jmap::calendar::PendingCalendarInvitationsResult>
        pendingInvitations() override
        {
            co_return std::vector<javelin::jmap::calendar::PendingCalendarInvitation>{};
        }
    };

    class CommandPort final : public javelin::app::CalendarCommandPort
    {
      public:
        int rangeRequestCount = 0;
        int forcedRangeRequestCount = 0;
        std::string lastRangeStart;
        std::string lastRangeEnd;
        int colorBatchRequestCount = 0;
        int defaultAlertsBatchRequestCount = 0;
        int subscriptionRequestCount = 0;
        int deleteCalendarRequestCount = 0;
        std::string lastOwnerAccountId;
        std::string lastAccountId;
        std::string lastCalendarId;
        bool lastSubscribed = false;
        std::vector<javelin::app::CalendarColorChange> lastColorBatch;
        std::vector<javelin::app::CalendarDefaultAlertsChange> lastDefaultAlertsBatch;
        std::optional<javelin::app::CalendarDefaultAlertsBatchResult> defaultAlertsBatchResult;
        std::vector<std::string> managerBatchOrder;

        QCoro::Task<javelin::jmap::calendar::CalendarRefreshResult>
        requestCalendarRange(std::string, javelin::jmap::calendar::VisibleInterval interval,
                             javelin::jmap::calendar::TimeZoneId displayTimeZone,
                             const bool forceRefresh = false) override
        {
            ++rangeRequestCount;
            forcedRangeRequestCount += forceRefresh ? 1 : 0;
            lastRangeStart = interval.start.value;
            lastRangeEnd = interval.end.value;
            co_return javelin::jmap::calendar::RefreshedRange{
                .interval = std::move(interval),
                .displayTimeZone = std::move(displayTimeZone),
                .accountCount = 1,
                .eventCount = 0,
                .calendarMetadataAuthoritative = true,
                .reconciledMutations = {},
            };
        }

        QCoro::Task<javelin::jmap::calendar::CalendarMutationResult>
        createCalendarEvent(std::string, javelin::jmap::calendar::CreateEventCommand command,
                            javelin::app::undo::CommandOrigin) override
        {
            co_return committed(command.accountId);
        }

        QCoro::Task<javelin::jmap::calendar::CalendarMutationResult>
        updateCalendarEvent(std::string, javelin::jmap::calendar::UpdateEventCommand command,
                            javelin::app::undo::CommandOrigin) override
        {
            co_return committed(command.accountId);
        }

        QCoro::Task<javelin::jmap::calendar::CalendarMutationResult>
        deleteCalendarEvent(std::string, javelin::jmap::calendar::DeleteEventCommand command,
                            javelin::app::undo::CommandOrigin) override
        {
            co_return committed(command.accountId);
        }

        QCoro::Task<javelin::jmap::calendar::CalendarMutationResult>
        respondToCalendarEvent(std::string,
                               javelin::jmap::calendar::RespondToEventCommand command) override
        {
            co_return committed(command.accountId);
        }

        QCoro::Task<javelin::jmap::calendar::CalendarMutationResult>
        setCalendarSubscribed(std::string ownerAccountId, std::string accountId,
                              std::string calendarId, const bool subscribed) override
        {
            ++subscriptionRequestCount;
            lastOwnerAccountId = std::move(ownerAccountId);
            lastAccountId = accountId;
            lastCalendarId = std::move(calendarId);
            lastSubscribed = subscribed;
            co_return committed(std::move(accountId));
        }

        QCoro::Task<javelin::jmap::calendar::CalendarMutationResult>
        setDefaultCalendar(std::string, std::string accountId, std::string,
                           javelin::app::undo::CommandOrigin) override
        {
            co_return committed(std::move(accountId));
        }

        QCoro::Task<javelin::jmap::calendar::CalendarMutationResult>
        setCalendarColor(std::string, std::string accountId, std::string,
                         std::optional<std::string>) override
        {
            co_return committed(std::move(accountId));
        }

        QCoro::Task<javelin::app::CalendarColorBatchResult>
        setCalendarColors(std::vector<javelin::app::CalendarColorChange> changes) override
        {
            ++colorBatchRequestCount;
            managerBatchOrder.push_back("color");
            lastColorBatch = std::move(changes);
            co_return javelin::app::CalendarColorBatchResult{
                .requestedCount = lastColorBatch.size(),
                .appliedCount = lastColorBatch.size(),
                .failures = {},
                .error = std::nullopt,
            };
        }

        QCoro::Task<javelin::app::CalendarDefaultAlertsBatchResult> setCalendarDefaultAlerts(
            std::vector<javelin::app::CalendarDefaultAlertsChange> changes) override
        {
            ++defaultAlertsBatchRequestCount;
            managerBatchOrder.push_back("alerts");
            lastDefaultAlertsBatch = std::move(changes);
            if (defaultAlertsBatchResult.has_value())
                co_return *defaultAlertsBatchResult;
            co_return javelin::app::CalendarDefaultAlertsBatchResult{
                .requestedCount = lastDefaultAlertsBatch.size(),
                .appliedCount = lastDefaultAlertsBatch.size(),
                .failures = {},
                .error = std::nullopt,
            };
        }

        QCoro::Task<javelin::jmap::calendar::CalendarMutationResult>
        createCalendar(std::string, javelin::jmap::calendar::CreateCalendarCommand command) override
        {
            co_return committed(command.accountId);
        }

        QCoro::Task<javelin::jmap::calendar::CalendarMutationResult>
        deleteCalendar(std::string ownerAccountId,
                       javelin::jmap::calendar::DeleteCalendarCommand command) override
        {
            ++deleteCalendarRequestCount;
            lastOwnerAccountId = std::move(ownerAccountId);
            lastAccountId = command.accountId;
            lastCalendarId = command.calendarId;
            co_return committed(command.accountId);
        }

        QCoro::Task<javelin::jmap::calendar::CalendarPreferenceResult>
        setCalendarVisible(std::string, std::string, bool,
                           javelin::app::undo::CommandOrigin) override
        {
            co_return std::monostate{};
        }

      private:
        static javelin::jmap::calendar::CommittedMutation committed(std::string accountId)
        {
            return {
                .accountId = std::move(accountId),
                .newState = "state-2",
                .createdId = std::nullopt,
                .receipt = {},
            };
        }
    };
} // namespace

TEST_CASE("calendar workspace state distinguishes availability from event creation rights",
          "[gui][calendar][actions][rights]")
{
    javelin::gui::settings::GuiSettings settings{javelin::protocol::SettingsSnapshot{}};
    Reader reader;
    reader.writable = false;
    CommandPort commands;
    QStackedWidget contentStack;
    std::vector<javelin::gui::shell::TabState> tabs;
    javelin::gui::shell::CalendarTabController controller{settings, reader, commands, contentStack,
                                                          tabs};

    const auto state = controller.workspaceState();
    CHECK(state.available);
    CHECK_FALSE(state.canCreateEvent);
    CHECK(state.canManageCalendars);
    CHECK(state.canRefresh);
    CHECK(reader.accountReadCount == 1);
    CHECK(reader.calendarReadCount == 1);

    static_cast<void>(controller.workspaceState());
    controller.invokeWorkspace(javelin::gui::shell::CalendarTabCommand::CreateEvent);
    CHECK(tabs.empty());
    CHECK(reader.accountReadCount == 1);
    CHECK(reader.calendarReadCount == 1);

    int stateChanges = 0;
    QObject::connect(&controller,
                     &javelin::gui::shell::CalendarTabController::workspaceStateChanged,
                     &contentStack, [&stateChanges] { ++stateChanges; });
    reader.writable = true;
    controller.accountsChanged();
    CHECK(stateChanges == 1);
    CHECK(controller.workspaceState().canCreateEvent);
    CHECK(reader.accountReadCount == 2);
    CHECK(reader.calendarReadCount == 2);
}

TEST_CASE("event default notification configuration uses the calendar command path",
          "[gui][calendar][notifications][actions]")
{
    javelin::gui::settings::GuiSettings settings{javelin::protocol::SettingsSnapshot{}};
    Reader reader;
    CommandPort commands;
    QStackedWidget contentStack;
    std::vector<javelin::gui::shell::TabState> tabs;
    javelin::gui::shell::CalendarTabController controller{settings, reader, commands, contentStack,
                                                          tabs};

    QTimer::singleShot(
        0, &contentStack,
        []
        {
            auto* eventDialog = qobject_cast<javelin::gui::calendar::EventDialog*>(
                QApplication::activeModalWidget());
            REQUIRE(eventDialog != nullptr);
            auto* notifications =
                eventDialog->findChild<javelin::gui::calendar::CalendarNotificationEditor*>();
            REQUIRE(notifications != nullptr);
            notifications->setUseCalendarDefaults(true);
            auto* configure =
                eventDialog->findChild<QAction*>(QStringLiteral("configureDefaultNotifications"));
            REQUIRE(configure != nullptr);

            QTimer::singleShot(
                0, eventDialog,
                []
                {
                    auto* defaultsDialog =
                        qobject_cast<javelin::gui::calendar::CalendarDefaultNotificationsDialog*>(
                            QApplication::activeModalWidget());
                    REQUIRE(defaultsDialog != nullptr);
                    auto* notificationTabs = defaultsDialog->findChild<QTabWidget*>();
                    REQUIRE(notificationTabs != nullptr);
                    auto* timed = qobject_cast<javelin::gui::calendar::CalendarNotificationEditor*>(
                        notificationTabs->currentWidget());
                    REQUIRE(timed != nullptr);
                    auto* add = timed->findChild<QPushButton*>(QStringLiteral("addNotification"));
                    REQUIRE(add != nullptr);
                    add->click();
                    defaultsDialog->accept();
                });
            configure->trigger();
            eventDialog->reject();
        });

    controller.invokeWorkspace(javelin::gui::shell::CalendarTabCommand::CreateEvent);
    QCoreApplication::processEvents();

    REQUIRE(commands.defaultAlertsBatchRequestCount == 1);
    REQUIRE(commands.lastDefaultAlertsBatch.size() == 1);
    const auto& change = commands.lastDefaultAlertsBatch.front();
    CHECK(change.ownerAccountId == "owner-1");
    CHECK(change.accountId == "calendar-1");
    CHECK(change.calendarId == "cal-1");
    CHECK(change.withTime.size() == 1);
}

TEST_CASE("ambiguous default notification outcome preserves the dialog projection",
          "[gui][calendar][notifications][actions][uncertain]")
{
    javelin::gui::settings::GuiSettings settings{javelin::protocol::SettingsSnapshot{}};
    Reader reader;
    CommandPort commands;
    commands.defaultAlertsBatchResult = javelin::app::CalendarDefaultAlertsBatchResult{
        .requestedCount = 1,
        .appliedCount = 0,
        .failures = {},
        .error =
            javelin::jmap::OperationError{
                .code = javelin::jmap::OperationErrorCode::Timeout,
                .message = QStringLiteral("Calendar update outcome is unknown."),
                .outcomeUnknown = true,
            },
    };
    QStackedWidget contentStack;
    std::vector<javelin::gui::shell::TabState> tabs;
    javelin::gui::shell::CalendarTabController controller{settings, reader, commands, contentStack,
                                                          tabs};

    bool projectedDefaultsRetained = false;
    bool configureReenabled = false;
    bool uncertaintyReported = false;
    QObject::connect(&controller, &javelin::gui::shell::CalendarTabController::operationFailed,
                     &contentStack,
                     [&uncertaintyReported](const javelin::jmap::OperationError& error)
                     { uncertaintyReported = error.outcomeUnknown; });

    QTimer::singleShot(
        0, &contentStack,
        [&projectedDefaultsRetained, &configureReenabled]
        {
            auto* eventDialog = qobject_cast<javelin::gui::calendar::EventDialog*>(
                QApplication::activeModalWidget());
            REQUIRE(eventDialog != nullptr);
            auto* notifications =
                eventDialog->findChild<javelin::gui::calendar::CalendarNotificationEditor*>();
            auto* warning = eventDialog->findChild<KMessageWidget*>(
                QStringLiteral("defaultNotificationsWarning"));
            auto* configure =
                eventDialog->findChild<QAction*>(QStringLiteral("configureDefaultNotifications"));
            REQUIRE(notifications != nullptr);
            REQUIRE(warning != nullptr);
            REQUIRE(configure != nullptr);
            notifications->setUseCalendarDefaults(true);
            REQUIRE_FALSE(warning->isHidden());

            QTimer::singleShot(
                0, eventDialog,
                []
                {
                    auto* defaultsDialog =
                        qobject_cast<javelin::gui::calendar::CalendarDefaultNotificationsDialog*>(
                            QApplication::activeModalWidget());
                    REQUIRE(defaultsDialog != nullptr);
                    auto* notificationTabs = defaultsDialog->findChild<QTabWidget*>();
                    REQUIRE(notificationTabs != nullptr);
                    auto* timed = qobject_cast<javelin::gui::calendar::CalendarNotificationEditor*>(
                        notificationTabs->currentWidget());
                    REQUIRE(timed != nullptr);
                    auto* add = timed->findChild<QPushButton*>(QStringLiteral("addNotification"));
                    REQUIRE(add != nullptr);
                    add->click();
                    defaultsDialog->accept();
                });
            configure->trigger();
            QCoreApplication::processEvents();
            projectedDefaultsRetained = warning->isHidden();
            configureReenabled = configure->isEnabled();
            eventDialog->reject();
        });

    controller.invokeWorkspace(javelin::gui::shell::CalendarTabCommand::CreateEvent);
    QCoreApplication::processEvents();

    CHECK(projectedDefaultsRetained);
    CHECK(configureReenabled);
    CHECK(uncertaintyReported);
}

TEST_CASE("opening Calendar observes the cached range without forcing a refresh",
          "[gui][calendar][actions]")
{
    javelin::gui::settings::GuiSettings settings{javelin::protocol::SettingsSnapshot{}};
    Reader reader;
    CommandPort commands;
    QStackedWidget contentStack;
    std::vector<javelin::gui::shell::TabState> tabs;
    javelin::gui::shell::CalendarTabController controller{settings, reader, commands, contentStack,
                                                          tabs};

    controller.open();

    REQUIRE(tabs.size() == 1);
    CHECK(commands.rangeRequestCount == 1);
    CHECK(commands.forcedRangeRequestCount == 0);
}

TEST_CASE("workspace Calendar refresh explicitly forces a range check", "[gui][calendar][actions]")
{
    javelin::gui::settings::GuiSettings settings{javelin::protocol::SettingsSnapshot{}};
    Reader reader;
    CommandPort commands;
    QStackedWidget contentStack;
    std::vector<javelin::gui::shell::TabState> tabs;
    javelin::gui::shell::CalendarTabController controller{settings, reader, commands, contentStack,
                                                          tabs};

    controller.invokeWorkspace(javelin::gui::shell::CalendarTabCommand::Refresh);

    REQUIRE(tabs.size() == 1);
    CHECK(commands.rangeRequestCount == 2);
    CHECK(commands.forcedRangeRequestCount == 1);

    controller.invokeWorkspace(javelin::gui::shell::CalendarTabCommand::Refresh);
    CHECK(commands.rangeRequestCount == 3);
    CHECK(commands.forcedRangeRequestCount == 2);
}

TEST_CASE("calendar cache refresh preserves unchanged rendered event widgets",
          "[gui][calendar][presentation]")
{
    javelin::gui::settings::GuiSettings settings{javelin::protocol::SettingsSnapshot{}};
    Reader reader;
    CommandPort commands;
    QStackedWidget contentStack;
    std::vector<javelin::gui::shell::TabState> tabs;

    const auto date = QDate::currentDate();
    const auto dateText = date.toString(Qt::ISODate).toStdString();
    javelin::jmap::calendar::CalendarEvent event;
    event.accountId = "calendar-1";
    event.id = "event-1";
    event.uid = "uid-1";
    event.calendarIds = {{"cal-1", true}};
    event.title = "Original title";
    event.start = {.value = dateText + "T09:00:00"};
    event.duration = {.value = "PT1H"};
    reader.cachedEvents = {event};
    reader.cachedOccurrences = {{
        .accountId = "calendar-1",
        .id = "event-1",
        .eventId = "event-1",
        .recurrenceId = std::nullopt,
        .localStart = {.value = dateText + "T09:00:00"},
        .localEnd = {.value = dateText + "T10:00:00"},
        .utcStart = std::nullopt,
        .utcEnd = std::nullopt,
        .allDay = false,
    }};

    javelin::gui::shell::CalendarTabController controller{settings, reader, commands, contentStack,
                                                          tabs};
    contentStack.resize(900, 700);
    controller.invokeWorkspace(javelin::gui::shell::CalendarTabCommand::Today);
    contentStack.show();
    QApplication::processEvents();

    REQUIRE(tabs.size() == 1);
    auto* widget =
        qobject_cast<javelin::gui::calendar::MonthCalendarWidget*>(contentStack.widget(0));
    REQUIRE(widget != nullptr);
    const auto initialButtons =
        widget->findChildren<javelin::gui::calendar::CalendarEventButton*>();
    REQUIRE(initialButtons.size() == 1);
    QPointer<javelin::gui::calendar::CalendarEventButton> retainedButton{initialButtons.front()};

    reader.cachedEvents.front().title = "Updated title";
    Q_EMIT commands.calendarCacheCommitted({
        .ownerAccountId = QStringLiteral("owner-1"),
        .interval = {.start = {.value = dateText + "T00:00:00"},
                     .end = {.value = date.addDays(1).toString(Qt::ISODate).toStdString() +
                                      "T00:00:00"}},
        .displayTimeZone = {.value = "UTC"},
        .accountCount = 1,
        .eventCount = 1,
    });
    QApplication::processEvents();

    REQUIRE_FALSE(retainedButton.isNull());
    CHECK(retainedButton->accessibleName().contains(QStringLiteral("Updated title")));
    CHECK(widget->findChildren<javelin::gui::calendar::CalendarEventButton*>().contains(
        retainedButton.data()));
}

TEST_CASE("calendar presents stale cached windows while the range revalidates",
          "[gui][calendar][presentation]")
{
    javelin::gui::settings::GuiSettings settings{javelin::protocol::SettingsSnapshot{}};
    Reader reader;
    CommandPort commands;
    QStackedWidget contentStack;
    std::vector<javelin::gui::shell::TabState> tabs;

    const auto date = QDate::currentDate();
    const auto dateText = date.toString(Qt::ISODate).toStdString();
    javelin::jmap::calendar::CalendarEvent event;
    event.accountId = "calendar-1";
    event.id = "event-1";
    event.uid = "uid-1";
    event.calendarIds = {{"cal-1", true}};
    event.title = "Cached title";
    event.start = {.value = dateText + "T09:00:00"};
    event.duration = {.value = "PT1H"};
    reader.cachedEvents = {event};
    reader.cachedOccurrences = {{
        .accountId = "calendar-1",
        .id = "event-1",
        .eventId = "event-1",
        .recurrenceId = std::nullopt,
        .localStart = {.value = dateText + "T09:00:00"},
        .localEnd = {.value = dateText + "T10:00:00"},
        .utcStart = std::nullopt,
        .utcEnd = std::nullopt,
        .allDay = false,
    }};
    // A persisted window from an older CalendarEvent state, as at startup or after an accepted
    // mutation outran the visible range.
    reader.freshness = javelin::jmap::cache::CalendarWindowFreshness::Stale;

    javelin::gui::shell::CalendarTabController controller{settings, reader, commands, contentStack,
                                                          tabs};
    contentStack.resize(900, 700);
    controller.invokeWorkspace(javelin::gui::shell::CalendarTabCommand::Today);
    contentStack.show();
    QApplication::processEvents();

    REQUIRE(tabs.size() == 1);
    auto* widget =
        qobject_cast<javelin::gui::calendar::MonthCalendarWidget*>(contentStack.widget(0));
    REQUIRE(widget != nullptr);
    const auto staleButtons = widget->findChildren<javelin::gui::calendar::CalendarEventButton*>();
    REQUIRE(staleButtons.size() == 1);
    QPointer<javelin::gui::calendar::CalendarEventButton> retainedButton{staleButtons.front()};
    CHECK(commands.rangeRequestCount >= 1);

    const auto commit = [&commands, &date, &dateText]
    {
        Q_EMIT commands.calendarCacheCommitted({
            .ownerAccountId = QStringLiteral("owner-1"),
            .interval = {.start = {.value = dateText + "T00:00:00"},
                         .end = {.value = date.addDays(1).toString(Qt::ISODate).toStdString() +
                                          "T00:00:00"}},
            .displayTimeZone = {.value = "UTC"},
            .accountCount = 1,
            .eventCount = 1,
        });
        QApplication::processEvents();
    };

    // An unrelated commit while the window is still stale must not blank the view.
    commit();
    REQUIRE_FALSE(retainedButton.isNull());
    CHECK(widget->findChildren<javelin::gui::calendar::CalendarEventButton*>().size() == 1);

    // The revalidated window replaces the presentation by stable identity.
    reader.freshness = javelin::jmap::cache::CalendarWindowFreshness::Current;
    reader.cachedEvents.front().title = "Revalidated title";
    commit();
    REQUIRE_FALSE(retainedButton.isNull());
    CHECK(retainedButton->accessibleName().contains(QStringLiteral("Revalidated title")));
}

TEST_CASE("calendar opens at a persisted week and loads only that week", "[gui][calendar][actions]")
{
    javelin::gui::settings::GuiSettings settings{javelin::protocol::SettingsSnapshot{}};
    Reader reader;
    CommandPort commands;
    QStackedWidget contentStack;
    std::vector<javelin::gui::shell::TabState> tabs;
    javelin::gui::shell::CalendarTabController controller{settings, reader, commands, contentStack,
                                                          tabs};
    const QDate anchor{2026, 7, 15};
    const auto weekStart = javelin::gui::calendar::calendarWeekStart(anchor, QLocale{});

    controller.open(javelin::gui::calendar::CalendarViewPosition{
        .mode = javelin::gui::calendar::CalendarViewMode::Week, .date = anchor});
    QCoreApplication::processEvents();

    REQUIRE(tabs.size() == 1);
    auto* widget =
        qobject_cast<javelin::gui::calendar::MonthCalendarWidget*>(contentStack.widget(0));
    REQUIRE(widget != nullptr);
    CHECK(controller.viewMode() == javelin::gui::calendar::CalendarViewMode::Week);
    CHECK(widget->selectedDate() == anchor);
    CHECK(widget->visibleStart() == weekStart);
    CHECK(widget->visibleEnd() == weekStart.addDays(7));
    CHECK(commands.lastRangeStart == weekStart.toString(Qt::ISODate).toStdString() + "T00:00:00");
    CHECK(commands.lastRangeEnd ==
          weekStart.addDays(7).toString(Qt::ISODate).toStdString() + "T00:00:00");
}

TEST_CASE("workspace calendar view commands switch modes and report the change",
          "[gui][calendar][actions]")
{
    javelin::gui::settings::GuiSettings settings{javelin::protocol::SettingsSnapshot{}};
    Reader reader;
    CommandPort commands;
    QStackedWidget contentStack;
    std::vector<javelin::gui::shell::TabState> tabs;
    javelin::gui::shell::CalendarTabController controller{settings, reader, commands, contentStack,
                                                          tabs};
    CHECK_FALSE(controller.viewMode().has_value());
    controller.open();
    QCoreApplication::processEvents();
    CHECK(controller.viewMode() == javelin::gui::calendar::CalendarViewMode::Month);
    int viewModeChanges = 0;
    QObject::connect(&controller, &javelin::gui::shell::CalendarTabController::viewModeChanged,
                     &contentStack, [&viewModeChanges] { ++viewModeChanges; });
    const auto requestsBefore = commands.rangeRequestCount;

    controller.invokeWorkspace(javelin::gui::shell::CalendarTabCommand::DayView);
    QCoreApplication::processEvents();

    CHECK(controller.viewMode() == javelin::gui::calendar::CalendarViewMode::Day);
    CHECK(viewModeChanges == 1);
    CHECK(commands.rangeRequestCount > requestsBefore);
    const auto today = QDate::currentDate();
    CHECK(commands.lastRangeStart == today.toString(Qt::ISODate).toStdString() + "T00:00:00");

    controller.invokeWorkspace(javelin::gui::shell::CalendarTabCommand::Next);
    QCoreApplication::processEvents();
    CHECK(commands.lastRangeStart ==
          today.addDays(1).toString(Qt::ISODate).toStdString() + "T00:00:00");

    controller.invokeWorkspace(javelin::gui::shell::CalendarTabCommand::DayView);
    CHECK(viewModeChanges == 1);
    controller.invokeWorkspace(javelin::gui::shell::CalendarTabCommand::MonthView);
    CHECK(controller.viewMode() == javelin::gui::calendar::CalendarViewMode::Month);
    CHECK(viewModeChanges == 2);
}

TEST_CASE("workspace calendar go-to-month command selects the picked day",
          "[gui][calendar][actions]")
{
    javelin::gui::settings::GuiSettings settings{javelin::protocol::SettingsSnapshot{}};
    Reader reader;
    CommandPort commands;
    QStackedWidget contentStack;
    std::vector<javelin::gui::shell::TabState> tabs;
    javelin::gui::shell::CalendarTabController controller{settings, reader, commands, contentStack,
                                                          tabs};
    const auto targetMonth = QDate::currentDate().addMonths(5);
    const QDate targetDate{targetMonth.year(), targetMonth.month(), 17};
    bool pickerOpened = false;
    QTimer::singleShot(0, &contentStack,
                       [&pickerOpened, targetDate]
                       {
                           auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
                           REQUIRE(dialog != nullptr);
                           auto* picker = dialog->findChild<KDatePicker*>();
                           REQUIRE(picker != nullptr);
                           CHECK(picker->date() == QDate::currentDate());
                           REQUIRE(picker->setDate(targetDate));
                           pickerOpened = true;
                           dialog->accept();
                       });

    controller.invokeWorkspace(javelin::gui::shell::CalendarTabCommand::GoToDate);

    CHECK(pickerOpened);
    REQUIRE(tabs.size() == 1);
    auto* widget =
        qobject_cast<javelin::gui::calendar::MonthCalendarWidget*>(contentStack.widget(0));
    REQUIRE(widget != nullptr);
    CHECK(widget->displayedMonth() == QDate{targetDate.year(), targetDate.month(), 1});
    CHECK(widget->selectedDate() == targetDate);
}

TEST_CASE("workspace calendar manager command materializes Calendar before opening",
          "[gui][calendar][actions]")
{
    javelin::gui::settings::GuiSettings settings{javelin::protocol::SettingsSnapshot{}};
    Reader reader;
    CommandPort commands;
    QStackedWidget contentStack;
    std::vector<javelin::gui::shell::TabState> tabs;
    javelin::gui::shell::CalendarTabController controller{settings, reader, commands, contentStack,
                                                          tabs};
    bool managerOpened = false;
    QTimer::singleShot(0, &contentStack,
                       [&managerOpened]
                       {
                           auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
                           REQUIRE(dialog != nullptr);
                           managerOpened = true;
                           dialog->reject();
                       });

    controller.invokeWorkspace(javelin::gui::shell::CalendarTabCommand::ManageCalendars);

    CHECK(managerOpened);
    REQUIRE(tabs.size() == 1);
    CHECK(qobject_cast<javelin::gui::calendar::MonthCalendarWidget*>(contentStack.widget(0)) !=
          nullptr);
}

TEST_CASE("calendar manager saves color before default notification changes",
          "[gui][calendar][notifications][actions]")
{
    javelin::gui::settings::GuiSettings settings{javelin::protocol::SettingsSnapshot{}};
    Reader reader;
    CommandPort commands;
    QStackedWidget contentStack;
    std::vector<javelin::gui::shell::TabState> tabs;
    javelin::gui::shell::CalendarTabController controller{settings, reader, commands, contentStack,
                                                          tabs};

    controller.invokeWorkspace(javelin::gui::shell::CalendarTabCommand::Today);
    REQUIRE(tabs.size() == 1);
    auto* widget =
        qobject_cast<javelin::gui::calendar::MonthCalendarWidget*>(contentStack.widget(0));
    REQUIRE(widget != nullptr);
    const std::unordered_map<std::string, javelin::jmap::calendar::Alert> timed{
        {"reminder",
         {.id = "reminder",
          .action = "display",
          .triggerKind = javelin::jmap::calendar::AlertTriggerKind::Offset,
          .relativeTo = "start",
          .offset = javelin::jmap::calendar::Duration{.value = "-PT15M"},
          .when = std::nullopt,
          .acknowledged = std::nullopt}},
    };

    Q_EMIT widget->calendarManagerChangesSaved({{.calendar = {.ownerAccountId = "owner-1",
                                                              .accountId = "calendar-1",
                                                              .calendarId = "cal-1"},
                                                 .color = std::optional<std::string>{"#336699"}}},
                                               {{.calendar = {.ownerAccountId = "owner-1",
                                                              .accountId = "calendar-1",
                                                              .calendarId = "cal-1"},
                                                 .withTime = timed,
                                                 .withoutTime = {}}});
    QCoreApplication::processEvents();

    REQUIRE(commands.managerBatchOrder.size() == 2);
    CHECK(commands.managerBatchOrder == std::vector<std::string>{"color", "alerts"});
    REQUIRE(commands.lastDefaultAlertsBatch.size() == 1);
    REQUIRE(commands.lastDefaultAlertsBatch.front().withTime.contains("reminder"));
    CHECK(commands.lastDefaultAlertsBatch.front().withTime.at("reminder").offset->value ==
          "-PT15M");
}

TEST_CASE("calendar color edits cross the controller as one typed batch",
          "[gui][calendar][color][actions]")
{
    javelin::gui::settings::GuiSettings settings{javelin::protocol::SettingsSnapshot{}};
    Reader reader;
    CommandPort commands;
    QStackedWidget contentStack;
    std::vector<javelin::gui::shell::TabState> tabs;
    javelin::gui::shell::CalendarTabController controller{settings, reader, commands, contentStack,
                                                          tabs};

    controller.invokeWorkspace(javelin::gui::shell::CalendarTabCommand::Today);
    REQUIRE(tabs.size() == 1);
    auto* widget =
        qobject_cast<javelin::gui::calendar::MonthCalendarWidget*>(contentStack.widget(0));
    REQUIRE(widget != nullptr);

    Q_EMIT widget->calendarColorsChanged({
        {.calendar = {.ownerAccountId = "owner-1",
                      .accountId = "calendar-1",
                      .calendarId = "cal-1"},
         .color = std::optional<std::string>{"#336699"}},
        {.calendar = {.ownerAccountId = "owner-2",
                      .accountId = "calendar-2",
                      .calendarId = "cal-2"},
         .color = std::nullopt},
    });
    QCoreApplication::processEvents();

    CHECK(commands.colorBatchRequestCount == 1);
    REQUIRE(commands.lastColorBatch.size() == 2);
    CHECK(commands.lastColorBatch[0].ownerAccountId == "owner-1");
    CHECK(commands.lastColorBatch[0].accountId == "calendar-1");
    CHECK(commands.lastColorBatch[0].calendarId == "cal-1");
    CHECK(commands.lastColorBatch[0].color == std::optional<std::string>{"#336699"});
    CHECK(commands.lastColorBatch[1].ownerAccountId == "owner-2");
    CHECK(commands.lastColorBatch[1].accountId == "calendar-2");
    CHECK(commands.lastColorBatch[1].calendarId == "cal-2");
    CHECK_FALSE(commands.lastColorBatch[1].color.has_value());

    const javelin::gui::calendar::CalendarIdentity identity{
        .ownerAccountId = "owner-1",
        .accountId = "calendar-1",
        .calendarId = "cal-1",
    };
    Q_EMIT widget->calendarSubscriptionChanged(identity, false);
    QCoreApplication::processEvents();
    CHECK(commands.subscriptionRequestCount == 1);
    CHECK(commands.lastOwnerAccountId == "owner-1");
    CHECK(commands.lastAccountId == "calendar-1");
    CHECK(commands.lastCalendarId == "cal-1");
    CHECK_FALSE(commands.lastSubscribed);

    Q_EMIT widget->calendarDeletionRequested(identity);
    QCoreApplication::processEvents();
    CHECK(commands.deleteCalendarRequestCount == 1);
    CHECK(commands.lastOwnerAccountId == "owner-1");
    CHECK(commands.lastAccountId == "calendar-1");
    CHECK(commands.lastCalendarId == "cal-1");
}

TEST_CASE("workspace calendar commands materialize Calendar before executing",
          "[gui][calendar][actions]")
{
    javelin::gui::settings::GuiSettings settings{javelin::protocol::SettingsSnapshot{}};
    Reader reader;
    CommandPort commands;
    QStackedWidget contentStack;
    std::vector<javelin::gui::shell::TabState> tabs;
    javelin::gui::shell::CalendarTabController controller{settings, reader, commands, contentStack,
                                                          tabs};
    int activatedIndex = -1;
    QObject::connect(&controller, &javelin::gui::shell::CalendarTabController::tabReady,
                     &contentStack, [&activatedIndex](const int index) { activatedIndex = index; });

    controller.invokeWorkspace(javelin::gui::shell::CalendarTabCommand::Today);

    CHECK(activatedIndex == 0);
    REQUIRE(tabs.size() == 1);
    auto* widget =
        qobject_cast<javelin::gui::calendar::MonthCalendarWidget*>(contentStack.widget(0));
    REQUIRE(widget != nullptr);
    CHECK(widget->selectedDate() == QDate::currentDate());
    CHECK(widget->displayedMonth() ==
          QDate{QDate::currentDate().year(), QDate::currentDate().month(), 1});
}
