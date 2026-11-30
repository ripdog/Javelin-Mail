#include "app/MailQueryApplicationService.h"
#include "app/AccountRuntimeManager.h"
#include "app/ApplicationErrorCoordinator.h"
#include "app/MailboxMaintenanceRegistry.h"
#include "app/ThreadMaterializationCoordinator.h"
#include "app/WorkScheduler.h"
#include "jmap/AccountBootstrapClient.h"
#include "jmap/api/JmapMethodTransport.h"
#include "jmap/api/SessionRefreshClient.h"
#include "jmap/api/Transport.h"
#include "jmap/cache/AccountRepository.h"
#include "jmap/cache/ContactRepository.h"
#include "jmap/cache/EmailRepository.h"
#include "jmap/cache/MailTagReadRepository.h"
#include "jmap/cache/MailboxFilterReadRepository.h"
#include "jmap/cache/MailboxMessageReadRepository.h"
#include "jmap/cache/MailboxReadRepository.h"
#include "jmap/cache/MailboxStatisticsReadRepository.h"
#include "jmap/cache/MailboxWindowRepository.h"
#include "jmap/cache/SearchWindowRepository.h"
#include "jmap/cache/SessionRepository.h"
#include "jmap/query/MailQueryClient.h"
#include "jmap/query/MailQueryMaterializer.h"
#include "jmap/sync/MailCacheRevision.h"
#include "jmap/sync/MailCommitEffects.h"
#include "jmap/sync/MailboxQueryDescriptor.h"

#include <QCoroTask>
#include <QCoroTimer>

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QNetworkAccessManager>
#include <QSqlQuery>
#include <QTemporaryDir>
#include <QTimer>
#include <QUrl>

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <ranges>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace
{
    class ApplicationGuard
    {
      public:
        ApplicationGuard()
        {
            if (QCoreApplication::instance() != nullptr)
                return;
            static int argc = 1;
            static char appName[] = "mail-query-application-service-test";
            static char* argv[] = {appName, nullptr};
            m_application = std::make_unique<QCoreApplication>(argc, argv);
        }

      private:
        std::unique_ptr<QCoreApplication> m_application;
    };

    template <typename Predicate>
    [[nodiscard]] bool waitUntil(Predicate predicate, const int timeoutMilliseconds = 5000)
    {
        QElapsedTimer timer;
        timer.start();
        while (!predicate() && timer.elapsed() < timeoutMilliseconds)
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        return predicate();
    }

    // Serves the Session resource when a test provides one and rejects every other request.
    class ResourceTransport final : public javelin::jmap::api::AbstractTransport
    {
      public:
        std::optional<std::string> sessionBody;
        std::size_t sessionRequests = 0;

        [[nodiscard]] QCoro::Task<javelin::jmap::api::TransportResult>
        send(javelin::jmap::api::HttpRequest request) override
        {
            if (sessionBody.has_value() &&
                request.url == QUrl{QStringLiteral("https://example.test/.well-known/jmap")})
            {
                ++sessionRequests;
                co_return javelin::jmap::api::HttpResponse{
                    .statusCode = 200,
                    .body = QByteArray::fromStdString(*sessionBody),
                };
            }
            co_return javelin::jmap::api::TransportError{
                .code = javelin::jmap::api::TransportErrorCode::NetworkFailure,
                .message = "Unexpected resource request in mail-query admission test",
            };
        }
    };

    class DelayedQueryTransport final : public javelin::jmap::api::JmapMethodTransport
    {
      public:
        std::size_t calls = 0;
        std::size_t emailQueryCalls = 0;
        std::chrono::milliseconds delay{40};
        bool failFullFallbackAfterIncrementalCommit = false;
        std::function<void()> beforeResponse;

        [[nodiscard]] QCoro::Task<javelin::jmap::api::JmapMethodTransportResult>
        call(javelin::jmap::api::JmapMethodRequest request) override
        {
            if (request.dispatched)
                request.dispatched();
            const auto callNumber = ++calls;
            for (const auto& invocation : request.envelope.methodCalls)
                if (invocation.name == "Email/query")
                    ++emailQueryCalls;
            if (delay.count() > 0)
            {
                QTimer timer;
                timer.setSingleShot(true);
                timer.start(delay);
                co_await qCoro(timer).waitForTimeout();
            }

            if (beforeResponse)
                beforeResponse();
            const auto queryState = "query-state-" + std::to_string(callNumber);
            if (m_fallbackFailureArmed &&
                std::ranges::any_of(request.envelope.methodCalls, [](const auto& invocation)
                                    { return invocation.name == "Email/query"; }))
            {
                m_fallbackFailureArmed = false;
                co_return javelin::jmap::api::TransportError{
                    .code = javelin::jmap::api::TransportErrorCode::NetworkFailure,
                    .message = "forced full mailbox fallback failure",
                };
            }
            javelin::jmap::api::ResponseEnvelope response;
            response.sessionState = "session-state";
            for (const auto& invocation : request.envelope.methodCalls)
            {
                if (invocation.name == "Email/queryChanges")
                {
                    if (!failFullFallbackAfterIncrementalCommit)
                    {
                        co_return javelin::jmap::api::ProtocolError{
                            .code = javelin::jmap::api::ProtocolErrorCode::InvalidRequest,
                            .message = "Unexpected incremental mailbox query in admission test",
                        };
                    }
                    m_fallbackFailureArmed = true;
                    response.methodResponses.push_back({
                        .name = invocation.name,
                        .arguments =
                            R"({"accountId":"remote-1","oldQueryState":"query-state-1","newQueryState":"query-state-fallback","added":[{"id":"email-2","index":0}],"removed":[],"hasMoreChanges":true,"total":2})",
                        .callId = invocation.callId,
                    });
                    continue;
                }
                if (invocation.name == "Email/query")
                {
                    const auto queryPosition =
                        invocation.arguments.find(R"("position":0)") != std::string::npos ? 0 : 100;
                    response.methodResponses.push_back({
                        .name = invocation.name,
                        .arguments = std::string{R"({"accountId":"remote-1","queryState":")"} +
                                     queryState + R"(","canCalculateChanges":true,"position":)" +
                                     std::to_string(queryPosition) +
                                     R"(,"ids":["email-1"],"total":101,"limit":100})",
                        .callId = invocation.callId,
                    });
                    continue;
                }
                if (invocation.name == "Email/get")
                {
                    const bool incrementalAdded =
                        invocation.callId.starts_with("updated-emails-get");
                    response.methodResponses.push_back({
                        .name = invocation.name,
                        .arguments =
                            incrementalAdded
                                ? R"({"accountId":"remote-1","state":"email-state-2","list":[{"id":"email-2","blobId":"blob-2","threadId":"thread-2","mailboxIds":{"inbox":true},"keywords":{},"size":43,"receivedAt":"2026-09-05T00:00:01Z","hasAttachment":false,"subject":"Committed before fallback","from":[],"to":[],"cc":[],"bcc":[],"replyTo":[],"preview":"Preview"}],"notFound":[]})"
                                : R"({"accountId":"remote-1","state":"email-state-1","list":[{"id":"email-1","blobId":"blob-1","threadId":"thread-1","mailboxIds":{"inbox":true},"keywords":{},"size":42,"receivedAt":"2026-09-05T00:00:00Z","hasAttachment":false,"subject":"Admission test","from":[],"to":[],"cc":[],"bcc":[],"replyTo":[],"preview":"Preview"}],"notFound":[]})",
                        .callId = invocation.callId,
                    });
                    continue;
                }
                co_return javelin::jmap::api::ProtocolError{
                    .code = javelin::jmap::api::ProtocolErrorCode::InvalidRequest,
                    .message = "Unexpected method in mail-query admission test: " + invocation.name,
                };
            }
            co_return response;
        }

      private:
        bool m_fallbackFailureArmed = false;
    };

    [[nodiscard]] javelin::jmap::api::Session testSession()
    {
        return javelin::jmap::api::Session{
            .username = "user@example.test",
            .apiUrl = "https://example.test/jmap",
            .downloadUrl = {},
            .uploadUrl = {},
            .eventSourceUrl = std::nullopt,
            .state = "session-state",
            .capabilities = {.core = true,
                             .coreDetails =
                                 javelin::jmap::api::CoreCapability{
                                     .maxSizeUpload = std::nullopt,
                                     .maxConcurrentUpload = std::nullopt,
                                     .maxSizeRequest = 1024 * 1024,
                                     .maxConcurrentRequests = 4,
                                     .maxCallsInRequest = 16,
                                     .maxObjectsInGet = 100,
                                     .maxObjectsInSet = 100,
                                     .collationAlgorithms = {},
                                 },
                             .mail = true,
                             .submission = false,
                             .contacts = false,
                             .calendars = false,
                             .sieve = false,
                             .websocket = std::nullopt},
            .accounts = {{"remote-1",
                          {.id = "remote-1",
                           .name = "Personal",
                           .isPersonal = true,
                           .isReadOnly = false,
                           .accountCapabilities = {.mail = true,
                                                   .mailDetails =
                                                       javelin::jmap::api::MailAccountCapability{
                                                           .emailQuerySortOptions = {"receivedAt",
                                                                                     "subject"},
                                                       },
                                                   .submission = std::nullopt,
                                                   .contacts = std::nullopt,
                                                   .calendars = std::nullopt,
                                                   .sieve = false}}}},
            .primaryAccounts = {.mailAccountId = "remote-1",
                                .submissionAccountId = std::nullopt,
                                .contactsAccountId = std::nullopt,
                                .calendarsAccountId = std::nullopt,
                                .sieveAccountId = std::nullopt},
        };
    }

    struct Fixture
    {
        QTemporaryDir directory;
        javelin::jmap::cache::DatabaseConnection database;
        ResourceTransport resourceTransport;
        DelayedQueryTransport methodTransport;
        javelin::jmap::SessionRefreshClient sessionRefresh;
        javelin::jmap::AccountBootstrapClient bootstrap;
        QNetworkAccessManager networkAccessManager;
        javelin::jmap::api::WebSocketFailureCooldowns cooldowns;
        javelin::jmap::cache::AccountRepository accounts;
        javelin::jmap::cache::MailboxReadRepository mailboxes;
        javelin::app::ApplicationErrorCoordinator errors;
        javelin::app::WorkScheduler workScheduler;
        javelin::app::AccountRuntimeManager runtime;
        javelin::jmap::MailQueryClient queryClient;
        javelin::jmap::MailQueryMaterializer materializer;
        javelin::jmap::cache::ContactRepository contacts;
        javelin::jmap::cache::MailTagReadRepository tags;
        javelin::jmap::cache::MailboxStatisticsReadRepository statistics;
        javelin::jmap::cache::MailboxMessageReadRepository messages;
        javelin::jmap::cache::MailboxFilterReadRepository filters;
        javelin::app::MailboxMaintenanceRegistry maintenance;
        javelin::app::MailQueryApplicationService service;

        Fixture()
            : database(openDatabase()), sessionRefresh(database, resourceTransport),
              bootstrap(database, resourceTransport, methodTransport), accounts(database),
              mailboxes(database), errors(accounts),
              workScheduler(database, nullptr, std::chrono::milliseconds{0}),
              runtime(database, sessionRefresh, bootstrap, methodTransport, networkAccessManager,
                      cooldowns, accounts, mailboxes, errors, workScheduler),
              queryClient(database, methodTransport), materializer(database, queryClient),
              contacts(database), tags(database), statistics(database), messages(database),
              filters(database),
              service(database, materializer, methodTransport, accounts, contacts, tags, statistics,
                      messages, filters, runtime, errors, workScheduler, maintenance)
        {
            service.setThreadMaterializationCoordinator(nullptr);
            runtime.setMailQueryRefreshPort(service);
            seedAccount();
            runtime.applySettings({javelin::app::AccountSyncConfiguration{
                .settings = {.connectionId = "connection-1",
                             .revision = 1,
                             .sessionUrl = "https://example.test/.well-known/jmap",
                             .loginEmail = "user@example.test",
                             .apiKey = "token",
                             .refreshToken = {},
                             .tokenEndpoint = {},
                             .oauthClientId = {}},
                .accountId = "account-1",
                .mailboxIds = {},
                .fullSyncMailboxIds = {},
                .notificationMailboxIds = {},
            }});
            javelin::jmap::cache::SessionRepository sessions{database};
            const auto stored =
                sessions.replaceForConnection("connection-1", "remote-1", testSession());
            if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&stored))
                FAIL(error->message.toStdString());
        }

        ~Fixture()
        {
            runtime.applySettings({});
        }

        [[nodiscard]] javelin::app::MailboxWindowIntent pageIntent(const bool forceRefresh = false)
        {
            return {
                .accountId = "account-1",
                .mailboxId = "inbox",
                .offset = 100,
                .limit = 100,
                .sort = {},
                .forceRefresh = forceRefresh,
                .anchor = std::nullopt,
                .anchorOffset = 1,
            };
        }

        [[nodiscard]] javelin::app::MailboxWindowIntent canonicalIntent()
        {
            auto intent = pageIntent();
            intent.offset = 0;
            return intent;
        }

      private:
        [[nodiscard]] javelin::jmap::cache::DatabaseConnection openDatabase()
        {
            REQUIRE(directory.isValid());
            static int counter = 0;
            auto opened = javelin::jmap::cache::DatabaseConnection::open({
                .connectionName = QStringLiteral("mail-query-admission-%1").arg(++counter),
                .databasePath = directory.filePath(QStringLiteral("cache.sqlite3")),
            });
            if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&opened))
                FAIL(error->message.toStdString());
            return std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));
        }

        void seedAccount()
        {
            QSqlQuery account{database.database()};
            REQUIRE(account.exec(QStringLiteral(
                "INSERT INTO accounts(account_id,connection_id,remote_account_id,email_address,"
                "session_url,is_primary,cap_mail) VALUES('account-1','connection-1','remote-1',"
                "'user@example.test','https://example.test/.well-known/jmap',1,1)")));
        }
    };
} // namespace

TEST_CASE("mail query materialization publishes only semantic background dependencies",
          "[app][mail-query][background-effects]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    Fixture fixture;

    std::vector<javelin::app::MailCacheChange> changes;
    QObject::connect(&fixture.service, &javelin::app::MailQueryApplicationService::cacheCommitted,
                     &fixture.service, [&changes](javelin::app::MailCacheChange change)
                     { changes.push_back(std::move(change)); });

    std::optional<javelin::app::MailboxWindowResult> firstResult;
    auto first = fixture.service.requestMailboxWindow(fixture.pageIntent(true));
    QCoro::connect(std::move(first), &fixture.service,
                   [&firstResult](javelin::app::MailboxWindowResult result)
                   { firstResult = std::move(result); });
    REQUIRE(waitUntil([&firstResult] { return firstResult.has_value(); }));
    REQUIRE(std::holds_alternative<javelin::app::MailboxWindowSummary>(*firstResult));
    REQUIRE_FALSE(changes.empty());
    const auto& firstChange = changes.back();
    CHECK_FALSE(firstChange.background.offlineCatchUp.accountWide);
    CHECK(firstChange.background.offlineCatchUp.mailboxIds == QStringList{QStringLiteral("inbox")});
    CHECK(firstChange.background.vaultProjectionWorkQueued);

    changes.clear();
    std::optional<javelin::app::MailboxWindowResult> secondResult;
    auto second = fixture.service.requestMailboxWindow(fixture.pageIntent(true));
    QCoro::connect(std::move(second), &fixture.service,
                   [&secondResult](javelin::app::MailboxWindowResult result)
                   { secondResult = std::move(result); });
    REQUIRE(waitUntil([&secondResult] { return secondResult.has_value(); }));
    REQUIRE(std::holds_alternative<javelin::app::MailboxWindowSummary>(*secondResult));
    REQUIRE_FALSE(changes.empty());
    const auto& secondChange = changes.back();
    CHECK_FALSE(secondChange.queryWindows.empty());
    CHECK(secondChange.background.offlineCatchUp.empty());
    CHECK_FALSE(secondChange.background.vaultProjectionWorkQueued);
}

TEST_CASE("mail query publishes reconciliation effects as targeted offline catch-up",
          "[app][mail-query][background-effects][reconciliation]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    Fixture fixture;

    std::optional<javelin::app::MailCacheChange> published;
    QObject::connect(&fixture.service, &javelin::app::MailQueryApplicationService::cacheCommitted,
                     &fixture.service, [&published](javelin::app::MailCacheChange change)
                     { published = std::move(change); });

    fixture.service.publishMailCommitEffectsCommitted(
        QStringLiteral("account-1"), javelin::jmap::sync::MailCommitEffects{
                                         .emailObjectsChanged = false,
                                         .mailboxMembershipChanged = true,
                                         .sourceIdentityChanged = false,
                                         .affectedMailboxIds = {"inbox", "archive"},
                                     });

    REQUIRE(published.has_value());
    CHECK_FALSE(published->background.offlineCatchUp.accountWide);
    CHECK(published->background.offlineCatchUp.mailboxIds ==
          QStringList{QStringLiteral("inbox"), QStringLiteral("archive")});
    CHECK(published->background.vaultProjectionWorkQueued);
}

TEST_CASE("mail query admission shares equivalent in-flight mailbox pages",
          "[app][mail-query][admission][single-flight]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    Fixture fixture;

    std::optional<javelin::app::MailboxWindowResult> firstResult;
    std::optional<javelin::app::MailboxWindowResult> secondResult;
    auto first = fixture.service.requestMailboxWindow(fixture.pageIntent());
    QCoro::connect(std::move(first), &fixture.service,
                   [&firstResult](javelin::app::MailboxWindowResult result)
                   { firstResult = std::move(result); });
    REQUIRE(waitUntil([&fixture] { return fixture.methodTransport.calls == 1; }));

    auto second = fixture.service.requestMailboxWindow(fixture.pageIntent());
    QCoro::connect(std::move(second), &fixture.service,
                   [&secondResult](javelin::app::MailboxWindowResult result)
                   { secondResult = std::move(result); });

    REQUIRE(waitUntil([&] { return firstResult.has_value() && secondResult.has_value(); }));
    CHECK(fixture.methodTransport.calls == 1);
    CHECK(std::holds_alternative<javelin::app::MailboxWindowSummary>(*firstResult));
    CHECK(std::holds_alternative<javelin::app::MailboxWindowSummary>(*secondResult));
}

TEST_CASE("canonical background and foreground mailbox demand share one request",
          "[app][mail-query][admission][canonical]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    Fixture fixture;

    std::optional<javelin::app::CanonicalMailboxRefreshResult> backgroundResult;
    std::optional<javelin::app::MailboxWindowResult> foregroundResult;
    std::vector<javelin::app::MailCacheChange> changes;
    QObject::connect(&fixture.service, &javelin::app::MailQueryApplicationService::cacheCommitted,
                     &fixture.service, [&changes](javelin::app::MailCacheChange change)
                     { changes.push_back(std::move(change)); });
    auto background = fixture.service.refreshCanonicalMailboxes("account-1", {"inbox"});
    QCoro::connect(
        std::move(background), &fixture.service,
        [&backgroundResult](std::vector<javelin::app::CanonicalMailboxRefreshOutcome> outcomes)
        { backgroundResult = std::move(outcomes.front().result); });
    REQUIRE(waitUntil([&fixture] { return fixture.methodTransport.emailQueryCalls == 1; }));

    auto foreground = fixture.service.requestMailboxWindow(fixture.canonicalIntent());
    QCoro::connect(std::move(foreground), &fixture.service,
                   [&foregroundResult](javelin::app::MailboxWindowResult result)
                   { foregroundResult = std::move(result); });

    REQUIRE(
        waitUntil([&] { return backgroundResult.has_value() && foregroundResult.has_value(); }));
    CHECK(fixture.methodTransport.emailQueryCalls == 1);
    CHECK(std::holds_alternative<javelin::app::CanonicalMailboxRefreshSummary>(*backgroundResult));
    REQUIRE(std::holds_alternative<javelin::app::MailboxWindowSummary>(*foregroundResult));
    REQUIRE(changes.size() == 1);
    REQUIRE(changes.front().queryWindows.size() == 1);
    CHECK(changes.front().queryWindows.front().queryKey ==
          QString::fromStdString(javelin::jmap::sync::mailboxQueryKey({
              .mailboxId = "inbox",
              .sortProperty = "receivedAt",
              .isAscending = false,
              .collapseThreads = true,
          })));
    CHECK(changes.front().queryWindows.front().total == std::optional<std::size_t>{101});
    const auto& summary = std::get<javelin::app::MailboxWindowSummary>(*foregroundResult);
    CHECK(summary.total == std::optional<std::size_t>{101});
    CHECK(summary.representativeCount == 1);
}

TEST_CASE("canonical fallback failure leaves the confirmed cache untouched",
          "[app][mail-query][canonical][publication][fallback]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    Fixture fixture;

    std::optional<javelin::app::CanonicalMailboxRefreshResult> initialResult;
    auto initial = fixture.service.refreshCanonicalMailboxes("account-1", {"inbox"});
    QCoro::connect(
        std::move(initial), &fixture.service,
        [&initialResult](std::vector<javelin::app::CanonicalMailboxRefreshOutcome> outcomes)
        { initialResult = std::move(outcomes.front().result); });
    REQUIRE(waitUntil([&initialResult] { return initialResult.has_value(); }));
    REQUIRE(std::holds_alternative<javelin::app::CanonicalMailboxRefreshSummary>(*initialResult));

    std::vector<javelin::app::MailCacheChange> changes;
    QObject::connect(&fixture.service, &javelin::app::MailQueryApplicationService::cacheCommitted,
                     &fixture.service, [&changes](javelin::app::MailCacheChange change)
                     { changes.push_back(std::move(change)); });
    fixture.methodTransport.failFullFallbackAfterIncrementalCommit = true;

    std::optional<javelin::app::CanonicalMailboxRefreshResult> fallbackResult;
    auto fallback = fixture.service.refreshCanonicalMailboxes("account-1", {"inbox"});
    QCoro::connect(
        std::move(fallback), &fixture.service,
        [&fallbackResult](std::vector<javelin::app::CanonicalMailboxRefreshOutcome> outcomes)
        { fallbackResult = std::move(outcomes.front().result); });
    REQUIRE(waitUntil([&fallbackResult] { return fallbackResult.has_value(); }));
    REQUIRE(std::holds_alternative<javelin::jmap::OperationError>(*fallbackResult));

    // The query delta and its full fallback form one reconciliation: a failed fallback leaves
    // the previously confirmed cache untouched instead of publishing half of the delta.
    CHECK(changes.empty());
    javelin::jmap::cache::EmailRepository emails{fixture.database};
    const auto committed = emails.find("account-1", "email-2");
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::domain::Email>>(committed));
    CHECK_FALSE(std::get<std::optional<javelin::jmap::domain::Email>>(committed).has_value());
}

TEST_CASE("mail query admission merges explicit refreshes into one follow-up request",
          "[app][mail-query][admission][refresh]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    Fixture fixture;

    std::optional<javelin::app::MailboxWindowResult> firstResult;
    std::optional<javelin::app::MailboxWindowResult> secondResult;
    std::optional<javelin::app::MailboxWindowResult> thirdResult;
    auto first = fixture.service.requestMailboxWindow(fixture.pageIntent());
    QCoro::connect(std::move(first), &fixture.service,
                   [&firstResult](javelin::app::MailboxWindowResult result)
                   { firstResult = std::move(result); });
    REQUIRE(waitUntil([&fixture] { return fixture.methodTransport.calls == 1; }));

    auto second = fixture.service.requestMailboxWindow(fixture.pageIntent(true));
    QCoro::connect(std::move(second), &fixture.service,
                   [&secondResult](javelin::app::MailboxWindowResult result)
                   { secondResult = std::move(result); });
    auto third = fixture.service.requestMailboxWindow(fixture.pageIntent(true));
    QCoro::connect(std::move(third), &fixture.service,
                   [&thirdResult](javelin::app::MailboxWindowResult result)
                   { thirdResult = std::move(result); });

    REQUIRE(waitUntil(
        [&]
        {
            return firstResult.has_value() && secondResult.has_value() && thirdResult.has_value();
        }));
    CHECK(fixture.methodTransport.calls == 2);
    CHECK(std::holds_alternative<javelin::app::MailboxWindowSummary>(*firstResult));
    CHECK(std::holds_alternative<javelin::app::MailboxWindowSummary>(*secondResult));
    CHECK(std::holds_alternative<javelin::app::MailboxWindowSummary>(*thirdResult));
}

TEST_CASE("retiring a pending search prevents its late window from reappearing",
          "[app][mail-query][admission][search-retirement]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    Fixture fixture;

    javelin::app::SearchWindowIntent intent;
    intent.accountId = "account-1";
    intent.criteria.text = "needle";
    intent.offset = 0;
    intent.limit = 100;
    intent.sort = {};
    intent.anchor = std::nullopt;
    intent.windowKey = "search-window";

    std::optional<javelin::app::SearchWindowResult> result;
    auto task = fixture.service.requestSearchWindow(intent);
    QCoro::connect(std::move(task), &fixture.service,
                   [&result](javelin::app::SearchWindowResult completed)
                   { result = std::move(completed); });
    REQUIRE(waitUntil([&fixture] { return fixture.methodTransport.emailQueryCalls == 1; }));

    fixture.service.retireSearchWindow("account-1", "search-window");
    REQUIRE(waitUntil([&result] { return result.has_value(); }));
    CHECK(std::holds_alternative<javelin::jmap::OperationError>(*result));

    javelin::jmap::cache::SearchWindowRepository windows{fixture.database};
    const auto found = windows.find("account-1", "search-window", 0, 100);
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::cache::SearchWindowRecord>>(found));
    CHECK_FALSE(
        std::get<std::optional<javelin::jmap::cache::SearchWindowRecord>>(found).has_value());
}

TEST_CASE("mail query admission fails after repeated cache supersession",
          "[app][mail-query][admission][retry]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    Fixture fixture;
    fixture.methodTransport.beforeResponse = [&]
    {
        javelin::jmap::sync::MailCacheRevisionRepository revisions{fixture.database};
        auto begun = javelin::jmap::cache::DatabaseTransaction::begin(
            fixture.database, QStringLiteral("Concurrent test commit"));
        REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseTransaction>(begun));
        auto transaction = std::get<javelin::jmap::cache::DatabaseTransaction>(std::move(begun));
        REQUIRE_FALSE(revisions.advance(transaction, "account-1").has_value());
        REQUIRE_FALSE(transaction.commit().has_value());
    };
    SECTION("mailbox")
    {
        std::optional<javelin::app::MailboxWindowResult> result;
        auto task = fixture.service.requestMailboxWindow(fixture.pageIntent());
        QCoro::connect(std::move(task), &fixture.service,
                       [&result](auto value) { result = std::move(value); });
        REQUIRE(waitUntil([&] { return result.has_value(); }));
        REQUIRE(std::holds_alternative<javelin::jmap::OperationError>(*result));
        CHECK(std::get<javelin::jmap::OperationError>(*result).code ==
              javelin::jmap::OperationErrorCode::Conflict);
    }
    SECTION("background canonical refresh")
    {
        std::optional<javelin::app::CanonicalMailboxRefreshResult> result;
        auto task = fixture.service.refreshCanonicalMailboxes("account-1", {"inbox"});
        QCoro::connect(std::move(task), &fixture.service,
                       [&result](std::vector<javelin::app::CanonicalMailboxRefreshOutcome> outcomes)
                       { result = std::move(outcomes.front().result); });
        REQUIRE(waitUntil([&] { return result.has_value(); }));
        CHECK(std::holds_alternative<javelin::app::CanonicalMailboxRefreshSuperseded>(*result));
    }
    SECTION("search")
    {
        javelin::app::SearchWindowIntent intent;
        intent.accountId = "account-1";
        intent.criteria.text = "needle";
        intent.limit = 100;
        intent.windowKey = "retry-search";
        std::optional<javelin::app::SearchWindowResult> result;
        auto task = fixture.service.requestSearchWindow(intent);
        QCoro::connect(std::move(task), &fixture.service,
                       [&result](auto value) { result = std::move(value); });
        REQUIRE(waitUntil([&] { return result.has_value(); }));
        REQUIRE(std::holds_alternative<javelin::jmap::OperationError>(*result));
        CHECK(std::get<javelin::jmap::OperationError>(*result).code ==
              javelin::jmap::OperationErrorCode::Conflict);
    }
    CHECK(fixture.methodTransport.calls == 3);
}

TEST_CASE("mail query rejects a sort the account does not advertise before any request",
          "[app][mail-query][sort][capability]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    Fixture fixture;
    auto intent = fixture.pageIntent();
    intent.sort.property = javelin::jmap::query::EmailListSortProperty::From;
    std::optional<javelin::app::MailboxWindowResult> result;
    auto task = fixture.service.requestMailboxWindow(intent);
    QCoro::connect(std::move(task), &fixture.service,
                   [&result](auto value) { result = std::move(value); });
    REQUIRE(waitUntil([&] { return result.has_value(); }));
    REQUIRE(std::holds_alternative<javelin::jmap::OperationError>(*result));
    CHECK(std::get<javelin::jmap::OperationError>(*result).code ==
          javelin::jmap::OperationErrorCode::UnsupportedCapability);
    CHECK(fixture.methodTransport.calls == 0);
}

TEST_CASE("mail query admission keeps distinct sort and anchor requests independent",
          "[app][mail-query][admission][identity]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    Fixture fixture;
    auto firstIntent = fixture.pageIntent();
    auto secondIntent = firstIntent;
    SECTION("sort")
    {
        secondIntent.sort.property = javelin::jmap::query::EmailListSortProperty::Subject;
    }
    SECTION("anchor")
    {
        secondIntent.anchor = "email-1";
    }
    std::optional<javelin::app::MailboxWindowResult> firstResult;
    std::optional<javelin::app::MailboxWindowResult> secondResult;
    auto first = fixture.service.requestMailboxWindow(firstIntent);
    QCoro::connect(std::move(first), &fixture.service,
                   [&firstResult](auto value) { firstResult = std::move(value); });
    REQUIRE(waitUntil([&] { return fixture.methodTransport.calls == 1; }));
    auto second = fixture.service.requestMailboxWindow(secondIntent);
    QCoro::connect(std::move(second), &fixture.service,
                   [&secondResult](auto value) { secondResult = std::move(value); });
    REQUIRE(waitUntil([&] { return firstResult.has_value() && secondResult.has_value(); }));
    CHECK(fixture.methodTransport.calls >= 2);
    REQUIRE(std::holds_alternative<javelin::app::MailboxWindowSummary>(*firstResult));
    REQUIRE(std::holds_alternative<javelin::app::MailboxWindowSummary>(*secondResult));
    javelin::jmap::cache::MailboxWindowRepository windows{fixture.database};
    for (const auto& intent : {firstIntent, secondIntent})
    {
        const auto key = javelin::jmap::sync::mailboxQueryKey(
            {.mailboxId = intent.mailboxId,
             .sortProperty = javelin::jmap::query::propertyName(intent.sort.property),
             .isAscending = javelin::jmap::query::isAscending(intent.sort),
             .collapseThreads = true});
        const auto found = windows.find(intent.accountId, key, intent.offset, intent.limit);
        REQUIRE(std::holds_alternative<std::optional<javelin::jmap::cache::MailboxWindowRecord>>(
            found));
        REQUIRE(
            std::get<std::optional<javelin::jmap::cache::MailboxWindowRecord>>(found).has_value());
        CHECK(std::get<std::optional<javelin::jmap::cache::MailboxWindowRecord>>(found)->queryKey ==
              key);
    }
}

TEST_CASE("runtime mailbox publication hydrates the exact query identity",
          "[app][mail-query][identity][thread-materialization]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    Fixture fixture;
    javelin::jmap::domain::Email email;
    email.id = "representative";
    email.threadId = "custom-sort-thread";
    email.blobId = "blob";
    email.mailboxIds = {"inbox"};
    email.receivedAt = "2026-09-05T00:00:00Z";
    javelin::jmap::cache::EmailRepository emails{fixture.database};
    REQUIRE_FALSE(emails.upsertMany("account-1", {email}).has_value());
    const auto queryKey = javelin::jmap::sync::mailboxQueryKey({.mailboxId = "inbox",
                                                                .sortProperty = "subject",
                                                                .isAscending = true,
                                                                .collapseThreads = true});
    javelin::jmap::cache::MailboxWindowRepository windows{fixture.database};
    REQUIRE_FALSE(windows
                      .replace({.accountId = "account-1",
                                .mailboxId = "inbox",
                                .queryKey = queryKey,
                                .requestedOffset = 200,
                                .requestedLimit = 50,
                                .position = 200,
                                .returnedLimit = 50,
                                .total = 201,
                                .queryState = "query-state",
                                .emailIds = {email.id}})
                      .has_value());
    javelin::app::ThreadMaterializationCoordinator coordinator{fixture.database,
                                                               fixture.workScheduler};
    fixture.service.setThreadMaterializationCoordinator(&coordinator);
    javelin::app::MailCacheChange change;
    change.accountId = QStringLiteral("account-1");
    change.queryWindows = {{.mailboxId = QStringLiteral("inbox"),
                            .queryKey = QString::fromStdString(queryKey),
                            .offset = 200,
                            .limit = 50,
                            .total = 201}};
    fixture.runtime.cacheCommitted(change);
    CHECK(coordinator.pendingThreadCount("account-1") == 1);
    fixture.service.setThreadMaterializationCoordinator(nullptr);
}

TEST_CASE("a Session resource lagging behind method responses is refetched once per state",
          "[app][session]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    Fixture fixture;
    // The Session resource still reports the cached state after every refetch.
    fixture.resourceTransport.sessionBody = R"({
        "capabilities": {
            "urn:ietf:params:jmap:core": {
                "maxSizeUpload": 50000000, "maxConcurrentUpload": 4, "maxSizeRequest": 1048576,
                "maxConcurrentRequests": 4, "maxCallsInRequest": 16, "maxObjectsInGet": 100,
                "maxObjectsInSet": 100, "collationAlgorithms": []
            },
            "urn:ietf:params:jmap:mail": {}
        },
        "accounts": {
            "remote-1": {
                "name": "Personal", "isPersonal": true, "isReadOnly": false,
                "accountCapabilities": {"urn:ietf:params:jmap:mail": {}}
            }
        },
        "primaryAccounts": {"urn:ietf:params:jmap:mail": "remote-1"},
        "username": "user@example.test",
        "apiUrl": "https://example.test/jmap",
        "downloadUrl": "https://example.test/download/{accountId}/{blobId}/{name}?type={type}",
        "uploadUrl": "https://example.test/upload/{accountId}",
        "eventSourceUrl": "https://example.test/eventsource",
        "state": "session-state"
    })";
    std::size_t refreshed = 0;
    QObject::connect(&fixture.runtime, &javelin::app::AccountRuntimeManager::sessionRefreshed,
                     &fixture.runtime, [&refreshed] { ++refreshed; });
    const std::string apiUrl = "https://example.test/jmap";

    fixture.runtime.observeSessionState(apiUrl, "session-state-2");
    REQUIRE(waitUntil([&refreshed] { return refreshed == 1; }));
    CHECK(fixture.resourceTransport.sessionRequests == 1);

    // Responses keep reporting the newer state the refetched Session does not have yet.
    fixture.runtime.observeSessionState(apiUrl, "session-state-2");
    fixture.runtime.observeSessionState(apiUrl, "session-state-2");
    fixture.runtime.observeSessionState(apiUrl, "session-state");
    CHECK_FALSE(waitUntil([&refreshed] { return refreshed > 1; }, 200));
    CHECK(fixture.resourceTransport.sessionRequests == 1);

    // A further state change is still noticed.
    fixture.runtime.observeSessionState(apiUrl, "session-state-3");
    REQUIRE(waitUntil([&refreshed] { return refreshed == 2; }));
    CHECK(fixture.resourceTransport.sessionRequests == 2);
}
