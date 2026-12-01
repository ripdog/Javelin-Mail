#include "gui/messageview/MessageViewContainer.h"
#include "gui/MessageReaderTestSupport.h"
#include "gui/messageview/HtmlMessageView.h"

#include <KMessageWidget>

#include <QAction>
#include <QApplication>
#include <QClipboard>
#include <QKeyEvent>
#include <QLineEdit>
#include <QNetworkProxy>
#include <QSettings>
#include <QTemporaryDir>
#include <QTextBrowser>
#include <QUrl>

#include <catch2/catch_test_macros.hpp>

#include <string>
#include <utility>
#include <vector>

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

TEST_CASE("message view offers to cancel a scheduled send from a content bar",
          "[qtwebengine][gui][message-view][scheduled-send]")
{
    javelin::tests::MessageReaderTestEnvironment environment;
    REQUIRE(environment.temporaryDirectory.isValid());

    javelin::tests::FakeMessageViewReader cache;
    auto scheduled = javelin::tests::plainTextMessage("email-1", "Later", "See you tomorrow.");
    scheduled.email.receivedAt = "2026-11-28T08:00:00Z";
    scheduled.scheduledSend = javelin::jmap::cache::ScheduledSend{
        .submissionId = "submission-1",
        .sendAt = "2026-11-29T08:00:00Z",
    };
    cache.store(std::move(scheduled));
    cache.store(javelin::tests::plainTextMessage("email-2", "Later", "See you tomorrow."));

    javelin::gui::messageview::MessageViewContainer view{
        environment.settings, environment.translationService, environment.contactIdentityLookup};
    std::vector<std::pair<QString, QString>> requests;
    QObject::connect(&view,
                     &javelin::gui::messageview::MessageViewContainer::cancelScheduledSendRequested,
                     &view, [&requests](const QString& accountId, const QString& submissionId)
                     { requests.emplace_back(accountId, submissionId); });
    view.show();
    view.setSelection(cache, std::string{"account-1"}, std::string{"sent"}, std::string{"email-1"},
                      std::nullopt);
    for (int i = 0; i < 4; ++i)
        QApplication::processEvents();

    auto* banner = view.findChild<KMessageWidget*>(QStringLiteral("messageScheduledSendBanner"));
    auto* cancel = view.findChild<QAction*>(QStringLiteral("messageCancelScheduledSend"));
    REQUIRE(banner != nullptr);
    REQUIRE(cancel != nullptr);
    CHECK(banner->isVisible());
    CHECK(banner->text().contains(QStringLiteral("scheduled to send")));
    cancel->trigger();
    REQUIRE(requests.size() == 1);
    CHECK(requests.front().first == QStringLiteral("account-1"));
    CHECK(requests.front().second == QStringLiteral("submission-1"));

    view.setSelection(cache, std::string{"account-1"}, std::string{"sent"}, std::string{"email-2"},
                      std::nullopt);
    for (int i = 0; i < 4; ++i)
        QApplication::processEvents();
    CHECK_FALSE(banner->isVisible());
}

namespace
{
    void processMessageViewEvents()
    {
        for (int i = 0; i < 4; ++i)
            QApplication::processEvents();
    }

    javelin::jmap::cache::MessageViewSnapshot remoteImageSnapshot(std::string emailId,
                                                                  std::string html)
    {
        javelin::jmap::cache::MessageViewSnapshot snapshot;
        snapshot.email.id = std::move(emailId);
        snapshot.email.receivedAt = "2026-12-01T08:00:00Z";
        snapshot.email.subject = "Newsletter";
        snapshot.htmlBody = javelin::jmap::cache::MessageBody{
            .kind = javelin::jmap::cache::MessageBodyKind::Html,
            .partId = "1",
            .isTruncated = false,
            .value = html,
        };
        snapshot.htmlRenderDocument = javelin::jmap::render::HtmlRenderDocument{
            .html = std::move(html),
            .inlineResourceCount = 0,
            .blockedRemoteResourceCount = 1,
        };
        return snapshot;
    }
} // namespace

TEST_CASE("message view keeps a one-off remote content load across cache refreshes",
          "[qtwebengine][gui][message-view][remote-content]")
{
    javelin::tests::MessageReaderTestEnvironment environment;
    REQUIRE(environment.temporaryDirectory.isValid());

    const std::string html =
        "<html><head></head><body><img data-javelin-blocked-src=\"https://remote.example.test/"
        "a.png\" src=\"about:blank\"></body></html>";
    javelin::tests::FakeMessageViewReader reader;
    reader.store(remoteImageSnapshot("email-1", html));
    reader.store(remoteImageSnapshot("email-2", html));
    javelin::tests::FakeMessageViewReader rerenderedReader;
    rerenderedReader.store(remoteImageSnapshot("email-1", html + "<!-- rerendered -->"));

    javelin::gui::messageview::MessageViewContainer view{
        environment.settings, environment.translationService, environment.contactIdentityLookup};
    view.show();
    view.setSelection(reader, std::string{"account-1"}, std::string{"inbox"},
                      std::string{"email-1"}, std::nullopt);
    processMessageViewEvents();

    auto* htmlView = view.findChild<javelin::gui::messageview::HtmlMessageView*>();
    auto* banner = view.findChild<KMessageWidget*>(QStringLiteral("messageRemoteContentBanner"));
    auto* load = view.findChild<QAction*>(QStringLiteral("messageLoadRemoteContent"));
    REQUIRE(htmlView != nullptr);
    REQUIRE(banner != nullptr);
    REQUIRE(load != nullptr);
    CHECK(banner->isVisible());
    CHECK_FALSE(htmlView->remoteContentEnabled());

    load->trigger();
    CHECK(htmlView->remoteContentEnabled());
    CHECK_FALSE(banner->isVisible());

    // A cache refresh of the same body must not re-block what the reader chose to load.
    view.refresh(reader);
    CHECK(htmlView->remoteContentEnabled());
    processMessageViewEvents();
    CHECK(htmlView->remoteContentEnabled());
    CHECK_FALSE(banner->isVisible());

    // Nor may a refresh that re-renders the body.
    view.refresh(rerenderedReader);
    processMessageViewEvents();
    CHECK(htmlView->remoteContentEnabled());
    CHECK_FALSE(banner->isVisible());

    // The choice belongs to the displayed message only.
    view.setSelection(reader, std::string{"account-1"}, std::string{"inbox"},
                      std::string{"email-2"}, std::nullopt);
    processMessageViewEvents();
    CHECK_FALSE(htmlView->remoteContentEnabled());
    CHECK(banner->isVisible());

    view.setSelection(reader, std::string{"account-1"}, std::string{"inbox"},
                      std::string{"email-1"}, std::nullopt);
    processMessageViewEvents();
    CHECK_FALSE(htmlView->remoteContentEnabled());
    CHECK(banner->isVisible());
}

TEST_CASE("message view keeps a translation across cache refreshes of the same body",
          "[qtwebengine][gui][message-view][translation]")
{
    // Translation preferences live in QSettings; keep them in a temporary directory that is in
    // place before the environment's settings store reads them.
    QTemporaryDir settingsDirectory;
    REQUIRE(settingsDirectory.isValid());
    QCoreApplication::setOrganizationName(QStringLiteral("Javelin Mail Tests"));
    QCoreApplication::setApplicationName(QStringLiteral("message-view-tests"));
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settingsDirectory.path());

    javelin::tests::MessageReaderTestEnvironment environment;
    REQUIRE(environment.temporaryDirectory.isValid());
    // The translation is served from the seeded cache; refuse any provider request locally.
    environment.networkAccessManager.setProxy(
        QNetworkProxy{QNetworkProxy::HttpProxy, QStringLiteral("127.0.0.1"), 9});
    auto& translationService = environment.translationService;
    REQUIRE(translationService.isEnabled());
    REQUIRE_FALSE(environment.translationCache
                      .upsert({{
                          .provider = javelin::gui::translation::TranslationProvider::Google,
                          .sourceLanguage = QStringLiteral("auto"),
                          .targetLanguage = translationService.targetLanguage(),
                          .backendRevision = environment.googleBackend.revision({}, {}),
                          .inputText = QStringLiteral("Bonjour"),
                          .translatedText = QStringLiteral("Hello"),
                      }})
                      .has_value());

    javelin::tests::FakeMessageViewReader reader;
    auto snapshot = javelin::tests::plainTextMessage("email-1", "Salut", "Bonjour");
    snapshot.email.receivedAt = "2026-12-01T08:00:00Z";
    reader.store(std::move(snapshot));

    javelin::gui::messageview::MessageViewContainer view{environment.settings, translationService,
                                                         environment.contactIdentityLookup};
    view.show();
    view.setSelection(reader, std::string{"account-1"}, std::string{"inbox"},
                      std::string{"email-1"}, std::nullopt);
    processMessageViewEvents();

    auto* plainTextView = view.findChild<QTextBrowser*>();
    auto* banner = view.findChild<KMessageWidget*>(QStringLiteral("messageTranslationBanner"));
    auto* translate = view.findChild<QAction*>(QStringLiteral("messageTranslate"));
    REQUIRE(plainTextView != nullptr);
    REQUIRE(banner != nullptr);
    REQUIRE(translate != nullptr);
    REQUIRE(plainTextView->toPlainText() == QStringLiteral("Bonjour"));

    // A refresh that lands while the translation is still being applied must not discard it.
    translate->trigger();
    view.refresh(reader);
    processMessageViewEvents();
    CHECK(plainTextView->toPlainText() == QStringLiteral("Hello"));
    CHECK(banner->isVisible());
    CHECK(translate->text() == QStringLiteral("Show original"));

    view.refresh(reader);
    processMessageViewEvents();
    CHECK(plainTextView->toPlainText() == QStringLiteral("Hello"));
    CHECK(banner->isVisible());
    CHECK(translate->text() == QStringLiteral("Show original"));

    translate->trigger();
    processMessageViewEvents();
    CHECK(plainTextView->toPlainText() == QStringLiteral("Bonjour"));
}
