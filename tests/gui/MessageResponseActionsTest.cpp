#include "gui/shell/MessageResponseActions.h"

#include <QAction>
#include <QColor>
#include <QObject>

#include <catch2/catch_test_macros.hpp>

#include <vector>

using javelin::gui::shell::createMessageResponseActions;
using javelin::jmap::submission::ComposeMode;

TEST_CASE("message response actions request their own compose mode", "[gui][message-reader]")
{
    QObject owner;
    std::vector<ComposeMode> requested;
    const auto actions = createMessageResponseActions(
        QColor{Qt::black}, [&requested](const ComposeMode mode) { requested.push_back(mode); },
        &owner);

    actions.reply->trigger();
    actions.replyAll->trigger();
    actions.forward->trigger();

    CHECK((requested == std::vector<ComposeMode>{ComposeMode::Reply, ComposeMode::ReplyAll,
                                                 ComposeMode::Forward}));
    CHECK(actions.reply->shortcut() == QKeySequence{Qt::Key_R});
}

TEST_CASE("message response actions are disabled together and keep themed icons",
          "[gui][message-reader]")
{
    QObject owner;
    const auto actions =
        createMessageResponseActions(QColor{Qt::black}, [](ComposeMode) {}, &owner);

    actions.setEnabled(false);
    for (const auto* action : actions.all())
        CHECK_FALSE(action->isEnabled());

    const auto themed = actions.themedActions();
    REQUIRE(themed.size() == 3);
    CHECK(themed[0].action == actions.reply);
    CHECK(themed[0].resourcePath == QStringLiteral(":/icons/thunderbird-icons/reply.svg"));
    CHECK(themed[1].resourcePath == QStringLiteral(":/icons/thunderbird-icons/reply-all.svg"));
    CHECK(themed[2].resourcePath == QStringLiteral(":/icons/thunderbird-icons/forward.svg"));
}
