#include "gui/shell/MessageReaderBinding.h"

#include "app/MailApplicationEventsPorts.h"
#include "app/MessageContentApplicationPorts.h"
#include "gui/MessageReaderTestSupport.h"
#include "gui/messageview/MessageViewContainer.h"

#include <QCoroFuture>
#include <QCoroTask>

#include <QApplication>
#include <QDeadlineTimer>
#include <QPromise>

#include <catch2/catch_test_macros.hpp>

#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using javelin::gui::messageview::MessageViewContainer;
using javelin::gui::shell::MessageReaderContentBinding;

namespace
{
    /// Downloads content into the fake cache only when the test releases each request.
    class GatedContentPort final : public javelin::app::MessageContentPort
    {
      public:
        struct Request
        {
            std::string accountId;
            std::string emailId;
            std::shared_ptr<QPromise<void>> release;
        };

        explicit GatedContentPort(javelin::tests::FakeMessageViewReader& cache) : m_cache(cache)
        {
        }

        QCoro::Task<javelin::jmap::MessageContentRefreshResult>
        requestMessageContent(std::string accountId, std::string emailId) override
        {
            auto release = std::make_shared<QPromise<void>>();
            release->start();
            auto released = release->future();
            requests.push_back(
                {.accountId = accountId, .emailId = emailId, .release = std::move(release)});
            co_await released;
            m_cache.store(javelin::tests::plainTextMessage(emailId, "Downloaded " + emailId,
                                                           "Body of " + emailId));
            co_return javelin::jmap::MessageContentRefreshSummary{
                .accountId = std::move(accountId),
                .emailId = std::move(emailId),
                .partCount = 1,
                .bodyValueCount = 1,
                .usedCachedContent = false,
            };
        }

        QCoro::Task<javelin::jmap::AttachmentDownloadResult>
        requestAttachment(std::string, std::string, std::string) override
        {
            co_return javelin::jmap::OperationError{.message = QStringLiteral("unused")};
        }

        QCoro::Task<javelin::jmap::MessageSourceDownloadResult>
        requestMessageSource(std::string, std::string) override
        {
            co_return javelin::jmap::OperationError{.message = QStringLiteral("unused")};
        }

        QCoro::Task<javelin::app::SaveMessagesResult>
        saveMessages(javelin::app::SaveMessagesIntent) override
        {
            co_return javelin::jmap::OperationError{.message = QStringLiteral("unused")};
        }

        void releaseAll()
        {
            for (auto& request : requests)
                request.release->finish();
        }

        std::vector<Request> requests;

      private:
        javelin::tests::FakeMessageViewReader& m_cache;
    };

    class QuietMailEvents final : public javelin::app::MailApplicationEventsPort
    {
      public:
        [[nodiscard]] std::unordered_map<std::string, javelin::app::MailAccountStatus>
        accountStatuses() const override
        {
            return {};
        }
    };

    bool waitUntil(const std::function<bool()>& condition)
    {
        QDeadlineTimer deadline{5000};
        while (!condition() && !deadline.hasExpired())
            QApplication::processEvents(QEventLoop::AllEvents, 10);
        return condition();
    }

    void settle()
    {
        for (int i = 0; i < 8; ++i)
            QApplication::processEvents();
    }

    [[nodiscard]] javelin::app::MailCacheInvalidation contentArrived(QString accountId,
                                                                     QString emailId)
    {
        javelin::app::MailCacheInvalidation invalidation;
        invalidation.epoch = 1;
        invalidation.change.accountId = std::move(accountId);
        invalidation.change.messageContentEmailIds = {std::move(emailId)};
        return invalidation;
    }

    struct ReaderUnderTest
    {
        ReaderUnderTest(javelin::tests::MessageReaderTestEnvironment& environment,
                        javelin::tests::FakeMessageViewReader& cache,
                        javelin::app::MessageContentPort& port,
                        javelin::app::MailApplicationEventsPort& events)
            : reader(environment.settings, environment.translationService,
                     environment.contactIdentityLookup),
              binding(reader, cache, port, events)
        {
            QObject::connect(&binding, &MessageReaderContentBinding::contentRefreshed,
                             [this] { ++refreshedCount; });
            QObject::connect(&binding, &MessageReaderContentBinding::contentChanged,
                             [this] { ++changedCount; });
        }

        MessageViewContainer reader;
        MessageReaderContentBinding binding;
        int refreshedCount = 0;
        int changedCount = 0;
    };

    void present(ReaderUnderTest& subject, javelin::tests::FakeMessageViewReader& cache,
                 std::string emailId)
    {
        subject.reader.setSelection(cache, std::string{"account-1"}, std::string{"inbox"},
                                    std::move(emailId), std::nullopt);
    }
} // namespace

TEST_CASE("reader binding downloads content the presented message is missing",
          "[qtwebengine][gui][message-reader]")
{
    javelin::tests::MessageReaderTestEnvironment environment;
    REQUIRE(environment.temporaryDirectory.isValid());
    javelin::tests::FakeMessageViewReader cache;
    GatedContentPort port{cache};
    QuietMailEvents events;
    ReaderUnderTest subject{environment, cache, port, events};

    present(subject, cache, "email-1");
    REQUIRE(waitUntil([&port] { return port.requests.size() == 1; }));
    CHECK(port.requests.front().accountId == "account-1");
    CHECK(port.requests.front().emailId == "email-1");

    port.releaseAll();
    REQUIRE(waitUntil([&subject]
                      { return subject.reader.title() == QStringLiteral("Downloaded email-1"); }));
    CHECK(subject.refreshedCount == 1);
}

TEST_CASE("reader binding ignores content for a message the reader moved away from",
          "[qtwebengine][gui][message-reader]")
{
    javelin::tests::MessageReaderTestEnvironment environment;
    REQUIRE(environment.temporaryDirectory.isValid());
    javelin::tests::FakeMessageViewReader cache;
    cache.store(javelin::tests::plainTextMessage("email-2", "Cached email-2", "Already here"));
    GatedContentPort port{cache};
    QuietMailEvents events;
    ReaderUnderTest subject{environment, cache, port, events};

    present(subject, cache, "email-1");
    REQUIRE(waitUntil([&port] { return port.requests.size() == 1; }));
    present(subject, cache, "email-2");
    REQUIRE(waitUntil([&subject]
                      { return subject.reader.title() == QStringLiteral("Cached email-2"); }));

    port.releaseAll();
    settle();
    CHECK(subject.reader.title() == QStringLiteral("Cached email-2"));
    CHECK(subject.refreshedCount == 0);
    CHECK(port.requests.size() == 1);
}

TEST_CASE("readers hosted side by side keep their own content requests",
          "[qtwebengine][gui][message-reader]")
{
    javelin::tests::MessageReaderTestEnvironment environment;
    REQUIRE(environment.temporaryDirectory.isValid());
    javelin::tests::FakeMessageViewReader cache;
    GatedContentPort port{cache};
    QuietMailEvents events;
    ReaderUnderTest pane{environment, cache, port, events};
    ReaderUnderTest window{environment, cache, port, events};

    present(pane, cache, "email-1");
    present(window, cache, "email-2");
    REQUIRE(waitUntil([&port] { return port.requests.size() == 2; }));

    port.releaseAll();
    REQUIRE(waitUntil(
        [&pane, &window]
        {
            return pane.reader.title() == QStringLiteral("Downloaded email-1") &&
                   window.reader.title() == QStringLiteral("Downloaded email-2");
        }));
    CHECK(pane.refreshedCount == 1);
    CHECK(window.refreshedCount == 1);
}

TEST_CASE("reader binding reloads when the cache receives the presented message content",
          "[qtwebengine][gui][message-reader]")
{
    javelin::tests::MessageReaderTestEnvironment environment;
    REQUIRE(environment.temporaryDirectory.isValid());
    javelin::tests::FakeMessageViewReader cache;
    cache.store(javelin::tests::plainTextMessage("email-1", "Truncated", "Partial"));
    GatedContentPort port{cache};
    QuietMailEvents events;
    ReaderUnderTest subject{environment, cache, port, events};

    present(subject, cache, "email-1");
    REQUIRE(
        waitUntil([&subject] { return subject.reader.title() == QStringLiteral("Truncated"); }));
    cache.store(javelin::tests::plainTextMessage("email-1", "Complete", "Whole body"));

    Q_EMIT events.cacheInvalidated(
        contentArrived(QStringLiteral("account-1"), QStringLiteral("email-9")));
    Q_EMIT events.cacheInvalidated(
        contentArrived(QStringLiteral("account-2"), QStringLiteral("email-1")));
    settle();
    CHECK(subject.reader.title() == QStringLiteral("Truncated"));
    CHECK(subject.changedCount == 0);

    Q_EMIT events.cacheInvalidated(
        contentArrived(QStringLiteral("account-1"), QStringLiteral("email-1")));
    REQUIRE(waitUntil([&subject] { return subject.reader.title() == QStringLiteral("Complete"); }));
    CHECK(subject.changedCount == 1);
    CHECK(port.requests.empty());
}
