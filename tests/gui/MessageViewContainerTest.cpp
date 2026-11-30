#include "gui/messageview/MessageViewContainer.h"
#include "gui/MessageReaderTestSupport.h"
#include "gui/messageview/HtmlMessageView.h"

#include <KMessageWidget>

#include <QAction>
#include <QApplication>
#include <QClipboard>
#include <QKeyEvent>
#include <QLineEdit>
#include <QTextBrowser>
#include <QUrl>

#include <catch2/catch_test_macros.hpp>

TEST_CASE("message view find footer and internal mailto routing",
          "[qtwebengine][gui][message-view]")
{
    javelin::tests::MessageReaderTestEnvironment environment;
    REQUIRE(environment.temporaryDirectory.isValid());

    javelin::gui::messageview::MessageViewContainer view{
        environment.settings, environment.translationService, environment.contactIdentityLookup};
    CHECK_FALSE(view.readerActionsAvailable());

    auto* findBar = view.findChild<QWidget*>(QStringLiteral("messageFindBar"));
    auto* findEdit = view.findChild<QLineEdit*>(QStringLiteral("messageFindEdit"));
    REQUIRE(findBar != nullptr);
    REQUIRE(findEdit != nullptr);

    view.show();
    findBar->show();
    findEdit->setFocus(Qt::ShortcutFocusReason);
    QApplication::processEvents();
    REQUIRE(findEdit->hasFocus());

    QKeyEvent escapePress{QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier};
    QApplication::sendEvent(findEdit, &escapePress);
    CHECK(findBar->isHidden());

    QString activatedMailto;
    QObject::connect(&view, &javelin::gui::messageview::MessageViewContainer::mailtoActivated,
                     [&activatedMailto](const QString& uri) { activatedMailto = uri; });

    auto* plainTextView = view.findChild<QTextBrowser*>();
    REQUIRE(plainTextView != nullptr);
    plainTextView->anchorClicked(
        QUrl{QStringLiteral("mailto:plain@example.test?subject=Plain%20link")});
    CHECK(activatedMailto == QStringLiteral("mailto:plain@example.test?subject=Plain%20link"));

    auto* htmlView = view.findChild<javelin::gui::messageview::HtmlMessageView*>();
    REQUIRE(htmlView != nullptr);
    htmlView->linkActivated(QUrl{QStringLiteral("mailto:html@example.test?subject=HTML%20link")});
    CHECK(activatedMailto == QStringLiteral("mailto:html@example.test?subject=HTML%20link"));
}

TEST_CASE("message view exposes detected authentication code as a banner action",
          "[qtwebengine][gui][message-view][auth-action]")
{
    javelin::tests::MessageReaderTestEnvironment environment;
    REQUIRE(environment.temporaryDirectory.isValid());

    auto snapshot = javelin::tests::plainTextMessage("email-1", "Your verification code",
                                                     "Use 381942 to finish signing in.");
    snapshot.authActionDetection = {
        .action =
            javelin::jmap::cache::MessageAuthAction{
                .kind = javelin::jmap::cache::MessageAuthActionKind::CopyCode,
                .value = QStringLiteral("381942"),
                .score = 8,
            },
        .diagnostics = {QStringLiteral("candidate score=8: authentication wording")},
    };
    javelin::tests::FakeMessageViewReader reader;
    reader.store(std::move(snapshot));

    javelin::gui::messageview::MessageViewContainer view{
        environment.settings, environment.translationService, environment.contactIdentityLookup};
    view.show();
    view.setSelection(reader, std::string{"account-1"}, std::string{"inbox"},
                      std::string{"email-1"}, std::nullopt);
    for (int i = 0; i < 4; ++i)
        QApplication::processEvents();

    auto* banner = view.findChild<KMessageWidget*>(QStringLiteral("messageAuthActionBanner"));
    auto* primary = view.findChild<QAction*>(QStringLiteral("messageAuthActionPrimary"));
    auto* debug = view.findChild<QAction*>(QStringLiteral("messageAuthActionDebug"));
    REQUIRE(banner != nullptr);
    REQUIRE(primary != nullptr);
    CHECK(debug == nullptr);
    CHECK(banner->toolTip().isEmpty());
    REQUIRE(banner->actions().size() == 1);
    CHECK(banner->actions().front() == primary);
    CHECK(banner->isVisible());
    CHECK(banner->text().contains(QStringLiteral("381942")));
    CHECK(primary->text().contains(QStringLiteral("Copy"), Qt::CaseInsensitive));

    QApplication::clipboard()->clear();
    primary->trigger();
    CHECK(QApplication::clipboard()->text() == QStringLiteral("381942"));
}
