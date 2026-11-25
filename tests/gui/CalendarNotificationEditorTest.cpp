#include "gui/calendar/CalendarNotificationEditor.h"
#include "gui/calendar/CalendarDefaultNotificationsDialog.h"
#include "gui/calendar/EventDialog.h"

#include <KMessageWidget>

#include <QAction>
#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QDateTimeEdit>
#include <QLineEdit>
#include <QPushButton>
#include <QSpinBox>
#include <QTabWidget>
#include <QTimer>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <ranges>

TEST_CASE("calendar notification editor exposes relative reminders only",
          "[gui][calendar][notifications]")
{
    javelin::gui::calendar::CalendarNotificationEditor editor{false};
    const std::unordered_map<std::string, javelin::jmap::calendar::Alert> alerts{
        {"relative",
         {.id = "relative",
          .action = "display",
          .triggerKind = javelin::jmap::calendar::AlertTriggerKind::Offset,
          .relativeTo = "start",
          .offset = javelin::jmap::calendar::Duration{.value = "-PT10M"},
          .when = std::nullopt,
          .acknowledged = std::nullopt}},
        {"absolute",
         {.id = "absolute",
          .action = "display",
          .triggerKind = javelin::jmap::calendar::AlertTriggerKind::Absolute,
          .relativeTo = "start",
          .offset = std::nullopt,
          .when = javelin::jmap::calendar::UtcInstant{.value = "2026-08-21T10:00:00Z"},
          .acknowledged = std::nullopt}},
    };

    editor.setAlerts(alerts);

    CHECK(editor.findChildren<QDateTimeEdit*>().empty());
    const auto displayed = editor.displayAlerts();
    REQUIRE(displayed.size() == 1);
    REQUIRE(displayed.contains("relative"));
    CHECK(displayed.at("relative").triggerKind ==
          javelin::jmap::calendar::AlertTriggerKind::Offset);
}

TEST_CASE("default notification dialog preserves alerts it cannot edit",
          "[gui][calendar][notifications]")
{
    const javelin::jmap::calendar::Alert absolute{
        .id = "absolute",
        .action = "display",
        .triggerKind = javelin::jmap::calendar::AlertTriggerKind::Absolute,
        .relativeTo = "start",
        .offset = std::nullopt,
        .when = javelin::jmap::calendar::UtcInstant{.value = "2026-08-21T10:00:00Z"},
        .acknowledged = std::nullopt,
    };
    javelin::gui::calendar::CalendarDefaultNotificationsDialog dialog{
        QStringLiteral("Calendar"), {{"absolute", absolute}}, {}, false};

    const auto alerts = dialog.alertsWithTime();
    REQUIRE(alerts.contains("absolute"));
    CHECK(alerts.at("absolute") == absolute);
}

TEST_CASE("calendar notification editor preserves untouched offset representation",
          "[gui][calendar][notifications]")
{
    javelin::gui::calendar::CalendarNotificationEditor editor{false};
    const std::unordered_map<std::string, javelin::jmap::calendar::Alert> alerts{
        {"relative",
         {.id = "relative",
          .action = "display",
          .triggerKind = javelin::jmap::calendar::AlertTriggerKind::Offset,
          .relativeTo = "end",
          .offset = javelin::jmap::calendar::Duration{.value = "-P2DT3H4M5S"},
          .when = std::nullopt,
          .acknowledged = javelin::jmap::calendar::UtcInstant{.value = "2026-08-21T00:00:00Z"}}},
    };

    editor.setAlerts(alerts);

    const auto displayed = editor.displayAlerts();
    REQUIRE(displayed.contains("relative"));
    CHECK(displayed.at("relative").relativeTo == "end");
    REQUIRE(displayed.at("relative").offset.has_value());
    CHECK(displayed.at("relative").offset->value == "-P2DT3H4M5S");
    CHECK(displayed.at("relative").acknowledged == alerts.at("relative").acknowledged);
}

TEST_CASE("event notification edits preserve legacy absolute reminders",
          "[gui][calendar][notifications]")
{
    const javelin::jmap::calendar::Calendar calendar{
        .accountId = "account",
        .id = "calendar",
        .name = "Calendar",
        .description = std::nullopt,
        .color = std::nullopt,
        .sortOrder = 0,
        .isSubscribed = true,
        .isVisible = true,
        .isDefault = true,
        .timeZone = std::nullopt,
        .defaultAlertsWithTime = {},
        .defaultAlertsWithoutTime = {},
        .myRights = {.mayWriteAll = true},
    };
    javelin::jmap::calendar::CalendarEvent event;
    event.accountId = "account";
    event.id = "event";
    event.uid = "uid";
    event.calendarIds = {{"calendar", true}};
    event.title = "Event";
    event.start = {.value = "2026-08-21T12:00:00"};
    event.duration = {.value = "PT1H"};
    event.timeZone = javelin::jmap::calendar::TimeZoneId{.value = "Pacific/Auckland"};
    event.alerts = {
        {"relative",
         {.id = "relative",
          .action = "display",
          .triggerKind = javelin::jmap::calendar::AlertTriggerKind::Offset,
          .relativeTo = "start",
          .offset = javelin::jmap::calendar::Duration{.value = "-PT10M"},
          .when = std::nullopt,
          .acknowledged = std::nullopt}},
        {"absolute",
         {.id = "absolute",
          .action = "display",
          .triggerKind = javelin::jmap::calendar::AlertTriggerKind::Absolute,
          .relativeTo = "start",
          .offset = std::nullopt,
          .when = javelin::jmap::calendar::UtcInstant{.value = "2026-08-21T00:00:00Z"},
          .acknowledged = std::nullopt}},
    };

    javelin::gui::calendar::EventDialog dialog{{calendar}};
    dialog.setEvent(event);
    auto* add = dialog.findChild<QPushButton*>(QStringLiteral("addNotification"));
    REQUIRE(add != nullptr);
    add->click();

    const auto edited = dialog.eventDocument();
    REQUIRE(edited.alerts.contains("absolute"));
    CHECK(edited.alerts.at("absolute").triggerKind ==
          javelin::jmap::calendar::AlertTriggerKind::Absolute);
    CHECK(edited.alerts.at("absolute").when == event.alerts.at("absolute").when);
}

TEST_CASE("event editor shows effective calendar defaults and preserves dormant event alerts",
          "[gui][calendar][notifications][defaults]")
{
    const javelin::jmap::calendar::Alert defaultAlert{
        .id = "default-10",
        .action = "display",
        .triggerKind = javelin::jmap::calendar::AlertTriggerKind::Offset,
        .relativeTo = "start",
        .offset = javelin::jmap::calendar::Duration{.value = "-PT10M"},
        .when = std::nullopt,
        .acknowledged = std::nullopt,
    };
    auto acknowledgedDefault = defaultAlert;
    acknowledgedDefault.acknowledged =
        javelin::jmap::calendar::UtcInstant{.value = "2026-09-25T14:22:48Z"};
    const javelin::jmap::calendar::Alert dormantAlert{
        .id = "event-30",
        .action = "display",
        .triggerKind = javelin::jmap::calendar::AlertTriggerKind::Offset,
        .relativeTo = "start",
        .offset = javelin::jmap::calendar::Duration{.value = "-PT30M"},
        .when = std::nullopt,
        .acknowledged = javelin::jmap::calendar::UtcInstant{.value = "2026-09-04T18:20:22Z"},
    };
    const javelin::jmap::calendar::Calendar calendar{
        .accountId = "account",
        .id = "calendar",
        .name = "Calendar",
        .description = std::nullopt,
        .color = std::nullopt,
        .sortOrder = 0,
        .isSubscribed = true,
        .isVisible = true,
        .isDefault = true,
        .timeZone = std::nullopt,
        .defaultAlertsWithTime = {{"default-10", defaultAlert}},
        .defaultAlertsWithoutTime = {},
        .myRights = {.mayWriteAll = true},
    };
    javelin::jmap::calendar::CalendarEvent event;
    event.accountId = "account";
    event.id = "event";
    event.uid = "uid";
    event.calendarIds = {{"calendar", true}};
    event.title = "Event";
    event.start = {.value = "2026-09-26T12:00:00"};
    event.duration = {.value = "PT1H"};
    event.timeZone = javelin::jmap::calendar::TimeZoneId{.value = "Pacific/Auckland"};
    event.useDefaultAlerts = true;
    event.alerts = {{"event-30", dormantAlert}, {"default-10", acknowledgedDefault}};

    javelin::gui::calendar::EventDialog dialog{{calendar}};
    dialog.setEvent(event);

    auto amounts = [&dialog]
    {
        std::vector<int> values;
        for (const auto* spin : dialog.findChildren<QSpinBox*>())
            values.push_back(spin->value());
        return values;
    };

    auto values = amounts();
    REQUIRE(values.size() == 1);
    CHECK(values.front() == 10);

    const auto checkBoxes = dialog.findChildren<QCheckBox*>();
    const auto useDefaults = std::ranges::find_if(
        checkBoxes, [](const auto* checkBox)
        { return checkBox->text().contains(QStringLiteral("default notifications")); });
    REQUIRE(useDefaults != checkBoxes.end());

    // The acknowledged copy of the default only records its dismissal (JMAP Calendars §6.2); it is
    // not an event notification and must not become one when defaults are turned off.
    (*useDefaults)->setChecked(false);
    values = amounts();
    REQUIRE(values.size() == 1);
    CHECK(values.front() == 30);

    auto edited = dialog.eventDocument();
    CHECK_FALSE(edited.useDefaultAlerts);
    REQUIRE(edited.alerts.contains("event-30"));
    CHECK_FALSE(edited.alerts.contains("default-10"));
    CHECK(edited.alerts.at("event-30").acknowledged == dormantAlert.acknowledged);

    (*useDefaults)->setChecked(true);
    values = amounts();
    REQUIRE(values.size() == 1);
    CHECK(values.front() == 10);

    edited = dialog.eventDocument();
    CHECK(edited.useDefaultAlerts);
    REQUIRE(edited.alerts.contains("event-30"));
    REQUIRE(edited.alerts.contains("default-10"));
    CHECK(edited.alerts.at("event-30").acknowledged == dormantAlert.acknowledged);
    CHECK(edited.alerts.at("default-10").acknowledged == acknowledgedDefault.acknowledged);
}

TEST_CASE("event default notification warning follows the applicable calendar defaults",
          "[gui][calendar][notifications][warning]")
{
    const javelin::jmap::calendar::Alert timedDefault{
        .id = "timed-default",
        .action = "display",
        .triggerKind = javelin::jmap::calendar::AlertTriggerKind::Offset,
        .relativeTo = "start",
        .offset = javelin::jmap::calendar::Duration{.value = "-PT15M"},
        .when = std::nullopt,
        .acknowledged = std::nullopt,
    };
    const javelin::jmap::calendar::Calendar calendar{
        .accountId = "account",
        .id = "calendar",
        .name = "Calendar",
        .description = std::nullopt,
        .color = std::nullopt,
        .sortOrder = 0,
        .isSubscribed = true,
        .isVisible = true,
        .isDefault = true,
        .timeZone = std::nullopt,
        .defaultAlertsWithTime = {{"timed-default", timedDefault}},
        .defaultAlertsWithoutTime = {},
        .myRights = {.mayWriteAll = true},
    };
    javelin::jmap::calendar::CalendarEvent event;
    event.accountId = "account";
    event.id = "event";
    event.uid = "uid";
    event.calendarIds = {{"calendar", true}};
    event.title = "Event";
    event.start = {.value = "2026-08-21T12:00:00"};
    event.duration = {.value = "PT1H"};
    event.timeZone = javelin::jmap::calendar::TimeZoneId{.value = "Pacific/Auckland"};
    event.useDefaultAlerts = true;

    javelin::gui::calendar::EventDialog dialog{{calendar}};
    dialog.setEvent(event);
    auto* warning =
        dialog.findChild<KMessageWidget*>(QStringLiteral("defaultNotificationsWarning"));
    REQUIRE(warning != nullptr);
    CHECK(warning->isHidden());

    const auto checkBoxes = dialog.findChildren<QCheckBox*>();
    const auto allDay =
        std::ranges::find_if(checkBoxes, [](const auto* checkBox)
                             { return checkBox->text().contains(QStringLiteral("All day")); });
    REQUIRE(allDay != checkBoxes.end());
    (*allDay)->setChecked(true);

    CHECK(dialog.findChildren<QSpinBox*>().empty());
    CHECK_FALSE(warning->isHidden());
    CHECK(warning->text().contains(QStringLiteral("all-day")));
    CHECK(warning->text().contains(QStringLiteral("No display notification will be shown")));
    CHECK_FALSE(warning->text().contains(QStringLiteral("own notifications")));
}

TEST_CASE("event default notification warning opens direct calendar configuration",
          "[gui][calendar][notifications][warning][actions]")
{
    using Alerts = std::unordered_map<std::string, javelin::jmap::calendar::Alert>;
    const javelin::jmap::calendar::Calendar calendar{
        .accountId = "account",
        .id = "calendar",
        .name = "Calendar",
        .description = std::nullopt,
        .color = std::nullopt,
        .sortOrder = 0,
        .isSubscribed = true,
        .isVisible = true,
        .isDefault = true,
        .timeZone = std::nullopt,
        .defaultAlertsWithTime = {},
        .defaultAlertsWithoutTime = {},
        .myRights = {.mayWriteAll = true},
    };
    javelin::jmap::calendar::CalendarEvent event;
    event.accountId = "account";
    event.id = "event";
    event.uid = "uid";
    event.calendarIds = {{"calendar", true}};
    event.title = "Event";
    event.start = {.value = "2026-08-21T12:00:00"};
    event.duration = {.value = "PT1H"};
    event.timeZone = javelin::jmap::calendar::TimeZoneId{.value = "Pacific/Auckland"};
    event.useDefaultAlerts = true;

    javelin::gui::calendar::EventDialog dialog{{calendar}};
    dialog.setEvent(event);
    auto* warning =
        dialog.findChild<KMessageWidget*>(QStringLiteral("defaultNotificationsWarning"));
    auto* configure = dialog.findChild<QAction*>(QStringLiteral("configureDefaultNotifications"));
    REQUIRE(warning != nullptr);
    REQUIRE(configure != nullptr);
    CHECK_FALSE(warning->isHidden());

    bool requested = false;
    QString requestedAccount;
    QString requestedCalendar;
    Alerts requestedWithTime;
    QObject::connect(
        &dialog, &javelin::gui::calendar::EventDialog::defaultNotificationsChangeRequested, &dialog,
        [&](const QString& accountId, const QString& calendarId, Alerts withTime, Alerts)
        {
            requested = true;
            requestedAccount = accountId;
            requestedCalendar = calendarId;
            requestedWithTime = std::move(withTime);
        });
    QTimer::singleShot(
        0, &dialog,
        []
        {
            auto* defaultsDialog =
                qobject_cast<javelin::gui::calendar::CalendarDefaultNotificationsDialog*>(
                    QApplication::activeModalWidget());
            REQUIRE(defaultsDialog != nullptr);
            auto* tabs = defaultsDialog->findChild<QTabWidget*>();
            REQUIRE(tabs != nullptr);
            auto* timed = qobject_cast<javelin::gui::calendar::CalendarNotificationEditor*>(
                tabs->currentWidget());
            REQUIRE(timed != nullptr);
            auto* add = timed->findChild<QPushButton*>(QStringLiteral("addNotification"));
            REQUIRE(add != nullptr);
            add->click();
            defaultsDialog->accept();
        });

    configure->trigger();

    CHECK(requested);
    CHECK(requestedAccount == QStringLiteral("account"));
    CHECK(requestedCalendar == QStringLiteral("calendar"));
    CHECK(requestedWithTime.size() == 1);
    CHECK(warning->isHidden());
    dialog.completeDefaultNotificationsChange(requestedAccount, requestedCalendar, false,
                                              QStringLiteral("Save failed"));
    CHECK_FALSE(warning->isHidden());
    CHECK(configure->isEnabled());
}

TEST_CASE("event editor keeps untouched timing, description and location encodings",
          "[gui][calendar]")
{
    const javelin::jmap::calendar::Calendar calendar{
        .accountId = "account",
        .id = "calendar",
        .name = "Calendar",
        .description = std::nullopt,
        .color = std::nullopt,
        .sortOrder = 0,
        .isSubscribed = true,
        .isVisible = true,
        .isDefault = true,
        .timeZone = std::nullopt,
        .defaultAlertsWithTime = {},
        .defaultAlertsWithoutTime = {},
        .myRights = {.mayWriteAll = true},
    };
    javelin::jmap::calendar::CalendarEvent event;
    event.accountId = "account";
    event.id = "event";
    event.uid = "uid";
    event.calendarIds = {{"calendar", true}};
    event.title = "Event";
    event.description = "  Agenda\n";
    event.start = {.value = "2026-08-21T12:00:00"};
    event.duration = {.value = "PT1H"};
    event.timeZone = javelin::jmap::calendar::TimeZoneId{.value = "Pacific/Auckland"};
    event.locations = {
        {"L1",
         {.name = "Room 1",
          .otherProperties = {.values = {{"@type", R"("Location")"},
                                         {"coordinates", R"("geo:1,2")"}}}}},
    };

    javelin::gui::calendar::EventDialog dialog{{calendar}};
    dialog.setEvent(event);

    SECTION("adding a reminder changes nothing else")
    {
        auto* add = dialog.findChild<QPushButton*>(QStringLiteral("addNotification"));
        REQUIRE(add != nullptr);
        add->click();
        const auto edited = dialog.eventDocument();
        CHECK(edited.alerts.size() == 1);
        CHECK(edited.start == event.start);
        CHECK(edited.duration.value == "PT1H");
        CHECK(edited.description == event.description);
        CHECK(edited.locations == event.locations);
    }

    SECTION("a changed end and location are re-encoded in place")
    {
        auto* end = dialog.findChild<QComboBox*>(QStringLiteral("eventEndTime"));
        auto* location = dialog.findChild<QLineEdit*>(QStringLiteral("eventLocation"));
        REQUIRE(end != nullptr);
        REQUIRE(location != nullptr);
        end->setCurrentText(QStringLiteral("13:30"));
        location->setText(QStringLiteral("Room 2"));
        const auto edited = dialog.eventDocument();
        CHECK(edited.duration.value == "PT5400S");
        REQUIRE(edited.locations.size() == 1);
        REQUIRE(edited.locations.contains("L1"));
        CHECK(edited.locations.at("L1").name == "Room 2");
        CHECK(edited.locations.at("L1").otherProperties ==
              event.locations.at("L1").otherProperties);
    }
}
