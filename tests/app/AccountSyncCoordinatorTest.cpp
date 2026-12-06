#include "app/account/AccountSyncCoordinator.h"
#include "app/MailNotificationDeliveryPort.h"
#include "app/MailNotificationService.h"
#include "app/WorkScheduler.h"
#include "app/account/EndpointRetryGate.h"
#include "jmap/api/JmapMethodTransport.h"
#include "jmap/api/MethodCaller.h"
#include "jmap/cache/AccountRepository.h"
#include "jmap/cache/EmailRepository.h"
#include "jmap/cache/MailboxReadRepository.h"
#include "jmap/cache/MailboxRepository.h"
#include "jmap/cache/NotificationRepository.h"
#include "jmap/cache/SessionRepository.h"
#include "jmap/cache/SyncStateRepository.h"
#include "jmap/sync/EmailMutationJournal.h"
#include "jmap/sync/MailboxRefreshExecutor.h"

#include <QCoroTask>
#include <QCoroTimer>

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QNetworkAccessManager>
#include <QSqlQuery>
#include <QTemporaryDir>
#include <QTimer>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace
{

    class TestDeliveryPort final : public javelin::app::MailNotificationDeliveryPort
    {
      public:
        [[nodiscard]] bool
        deliverNewMail(const javelin::app::MailNotificationDelivery& notification) override
        {
            ++deliveryCount;
            lastEmailId = notification.emailId;
            return true;
        }

        int deliveryCount = 0;
        QString lastEmailId;
    };

    class ApplicationGuard
    {
      public:
        ApplicationGuard()
        {
            if (QCoreApplication::instance() != nullptr)
                return;
            static int argc = 1;
            static char appName[] = "javelin-tests";
            static char* argv[] = {appName, nullptr};
            m_application = std::make_unique<QCoreApplication>(argc, argv);
        }

        ApplicationGuard(const ApplicationGuard&) = delete;
        ApplicationGuard& operator=(const ApplicationGuard&) = delete;

        // Work cancelled while the test tears down resumes its coroutines through posted
        // events; deliver them so their frames are freed.
        ~ApplicationGuard()
        {
            QCoreApplication::sendPostedEvents();
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        }

      private:
        std::unique_ptr<QCoreApplication> m_application;
    };

    [[nodiscard]] bool waitUntil(const std::function<bool()>& predicate,
                                 const int timeoutMilliseconds = 5000)
    {
        QElapsedTimer timer;
        timer.start();
        while (!predicate() && timer.elapsed() < timeoutMilliseconds)
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        return predicate();
    }

    [[nodiscard]] bool containsMethod(const javelin::jmap::api::JmapMethodRequest& request,
                                      const std::string_view name)
    {
        return std::ranges::any_of(request.envelope.methodCalls,
                                   [name](const auto& call) { return call.name == name; });
    }

    class CoordinatorTransport final : public javelin::jmap::api::JmapMethodTransport
    {
      public:
        javelin::jmap::cache::DatabaseConnection* connection = nullptr;
        std::vector<std::vector<std::string>> requestMethods;
        std::size_t successfulEmailDeltas = 0;
        std::size_t emailDeltaAttempts = 0;
        std::size_t presentationRequests = 0;
        std::size_t emailRebaselineRequests = 0;
        std::size_t transientEmailFailuresRemaining = 0;
        std::size_t recoverableEmailGapsRemaining = 0;
        bool nextEmailDeltaCreatesPagedNotification = false;
        bool nextEmailDeltaConfirmsUnknownMove = false;
        bool failPagedEmailContinuation = false;
        bool notificationCommittedBeforePresentation = false;
        bool holdEmailDeltas = false;
        std::size_t heldEmailDeltas = 0;
        QTimer emailDeltaRelease;

        [[nodiscard]] QCoro::Task<javelin::jmap::api::JmapMethodTransportResult>
        call(javelin::jmap::api::JmapMethodRequest request) override
        {
            std::vector<std::string> methods;
            methods.reserve(request.envelope.methodCalls.size());
            for (const auto& invocation : request.envelope.methodCalls)
                methods.push_back(invocation.name);
            requestMethods.push_back(std::move(methods));

            const bool emailDelta = containsMethod(request, "Email/changes");
            const bool presentation = containsMethod(request, "Email/query") ||
                                      containsMethod(request, "Email/queryChanges");
            if (emailDelta && holdEmailDeltas)
            {
                ++heldEmailDeltas;
                if (!emailDeltaRelease.isActive())
                {
                    emailDeltaRelease.setSingleShot(true);
                    emailDeltaRelease.start(std::chrono::hours{1});
                }
                co_await qCoro(emailDeltaRelease).waitForTimeout();
            }
            if (emailDelta)
            {
                ++emailDeltaAttempts;
                if (failPagedEmailContinuation)
                {
                    failPagedEmailContinuation = false;
                    co_return javelin::jmap::api::TransportError{
                        .code = javelin::jmap::api::TransportErrorCode::NetworkFailure,
                        .message = "paged continuation failure",
                    };
                }
                if (transientEmailFailuresRemaining > 0)
                {
                    --transientEmailFailuresRemaining;
                    co_return javelin::jmap::api::TransportError{
                        .code = javelin::jmap::api::TransportErrorCode::NetworkFailure,
                        .message = "temporary coordinator test failure",
                    };
                }
            }
            const bool pagedNotificationDelta =
                emailDelta && nextEmailDeltaCreatesPagedNotification;
            if (pagedNotificationDelta)
                nextEmailDeltaCreatesPagedNotification = false;
            const bool unknownMoveDelta = emailDelta && nextEmailDeltaConfirmsUnknownMove;
            if (unknownMoveDelta)
            {
                nextEmailDeltaConfirmsUnknownMove = false;
                m_unknownMoveFetchPending = true;
            }
            const bool recoverableEmailGap = emailDelta && recoverableEmailGapsRemaining > 0;
            if (recoverableEmailGap)
                --recoverableEmailGapsRemaining;
            if (presentation)
            {
                ++presentationRequests;
                if (connection != nullptr)
                {
                    QSqlQuery query{connection->database()};
                    if (query.exec(QStringLiteral(
                            "SELECT COUNT(*) FROM mail_notification_event_outbox WHERE "
                            "account_id='account-1' AND email_id='email-new'")) &&
                        query.next() && query.value(0).toInt() == 1)
                    {
                        notificationCommittedBeforePresentation = true;
                    }
                }
            }

            const bool createsNotification = emailDelta && !recoverableEmailGap &&
                                             !unknownMoveDelta &&
                                             (pagedNotificationDelta || successfulEmailDeltas == 1);
            const std::string createdEmailId =
                pagedNotificationDelta ? "email-page-one" : "email-new";
            const std::string emailState = pagedNotificationDelta ? "email-state-page-one"
                                           : unknownMoveDelta     ? "email-state-move"
                                           : createsNotification  ? "email-state-2"
                                                                  : m_emailState;
            javelin::jmap::api::ResponseEnvelope response;
            response.sessionState = "session-state";
            for (const auto& invocation : request.envelope.methodCalls)
            {
                std::string name = invocation.name;
                std::string arguments;
                if (name == "Mailbox/changes")
                {
                    arguments =
                        R"({"accountId":"account-1","oldState":"mailbox-state-1","newState":"mailbox-state-1","hasMoreChanges":false,"created":[],"updated":[],"destroyed":[]})";
                }
                else if (name == "Mailbox/get")
                {
                    arguments =
                        R"({"accountId":"account-1","state":"mailbox-state-1","list":[],"notFound":[]})";
                }
                else if (name == "Email/changes")
                {
                    if (recoverableEmailGap)
                    {
                        name = "error";
                        arguments = R"({"type":"cannotCalculateChanges"})";
                    }
                    else
                    {
                        arguments =
                            std::string{R"({"accountId":"account-1","oldState":")"} + m_emailState +
                            R"(","newState":")" + emailState + R"(","hasMoreChanges":)" +
                            (pagedNotificationDelta ? "true" : "false") + R"(,"created":[)" +
                            (createsNotification ? "\"" + createdEmailId + "\"" : "") +
                            R"(],"updated":[)" + (unknownMoveDelta ? R"("email-move")" : "") +
                            R"(],"destroyed":[]})";
                    }
                }
                else if (name == "Email/get")
                {
                    const bool createdFetch = invocation.callId == "created-emails";
                    const bool rebaselineFetch = invocation.callId.starts_with("email-rebaseline-");
                    if (rebaselineFetch)
                    {
                        ++emailRebaselineRequests;
                        m_emailState = "email-state-gap";
                        m_unknownEmailPending = true;
                    }
                    const bool unknownPresentationFetch =
                        m_unknownEmailPending &&
                        (invocation.callId.starts_with("thread-ids-get") ||
                         invocation.callId.starts_with("updated-emails-get"));
                    const bool unknownMoveFetch =
                        m_unknownMoveFetchPending && invocation.callId == "relevant-updated-emails";
                    const std::string objects =
                        unknownMoveFetch
                            ? R"({"id":"email-move","blobId":"blob-move","threadId":"thread-move","mailboxIds":{"archive":true},"keywords":{},"size":42,"receivedAt":"2026-08-29T00:00:02Z","subject":"Moved mail","preview":"Preview"})"
                        : createsNotification && createdFetch
                            ? std::string{R"({"id":")"} + createdEmailId +
                                  R"(","blobId":"blob-new","threadId":"thread-new","mailboxIds":{"inbox":true},"keywords":{},"size":42,"receivedAt":"2026-08-29T00:00:00Z","subject":"New mail","preview":"Preview"})"
                        : unknownPresentationFetch
                            ? R"({"id":"email-gap-new","blobId":"blob-gap-new","threadId":"thread-gap-new","mailboxIds":{"inbox":true},"keywords":{},"size":42,"receivedAt":"2026-08-29T00:00:01Z","subject":"Recovered mail","preview":"Preview"})"
                            : "";
                    const auto& getState = rebaselineFetch ? m_emailState : emailState;
                    arguments = std::string{R"({"accountId":"account-1","state":")"} + getState +
                                R"(","list":[)" + objects + R"(],"notFound":[]})";
                    if (unknownPresentationFetch)
                        m_unknownEmailPending = false;
                    if (unknownMoveFetch)
                        m_unknownMoveFetchPending = false;
                }
                else if (name == "Email/query")
                {
                    m_queryState = "query-state-" + std::to_string(++m_queryGeneration);
                    arguments = std::string{R"({"accountId":"account-1","queryState":")"} +
                                m_queryState +
                                R"(","canCalculateChanges":true,"position":0,"ids":[)" +
                                (m_unknownEmailPending ? R"("email-gap-new")" : "") +
                                R"(],"total":)" + (m_unknownEmailPending ? "1" : "0") + "}";
                }
                else if (name == "Email/queryChanges")
                {
                    const auto oldState = m_queryState;
                    m_queryState = "query-state-" + std::to_string(++m_queryGeneration);
                    arguments =
                        std::string{R"({"accountId":"account-1","oldQueryState":")"} + oldState +
                        R"(","newQueryState":")" + m_queryState + R"(","added":[)" +
                        (m_unknownEmailPending ? R"({"id":"email-gap-new","index":0})" : "") +
                        R"(],"removed":[],"hasMoreChanges":false,"total":)" +
                        (m_unknownEmailPending ? "1" : "0") + "}";
                }
                else
                {
                    co_return javelin::jmap::api::ProtocolError{
                        .code = javelin::jmap::api::ProtocolErrorCode::InvalidRequest,
                        .message = "Unexpected coordinator test method: " + name,
                    };
                }
                response.methodResponses.push_back({
                    .name = std::move(name),
                    .arguments = std::move(arguments),
                    .callId = invocation.callId,
                });
            }
            if (emailDelta && !recoverableEmailGap)
            {
                ++successfulEmailDeltas;
                m_emailState = emailState;
                if (pagedNotificationDelta)
                    failPagedEmailContinuation = true;
            }
            co_return response;
        }

      private:
        std::string m_emailState = "email-state-1";
        std::string m_queryState;
        std::size_t m_queryGeneration = 0;
        bool m_unknownEmailPending = false;
        bool m_unknownMoveFetchPending = false;
    };

    class CoordinatorQueryRefreshPort final : public javelin::app::MailQueryRefreshPort
    {
      public:
        CoordinatorQueryRefreshPort(javelin::jmap::cache::DatabaseConnection& connection,
                                    CoordinatorTransport& transport)
            : m_connection(connection), m_transport(transport)
        {
        }

        [[nodiscard]] QCoro::Task<std::vector<javelin::app::CanonicalMailboxRefreshOutcome>>
        refreshCanonicalMailboxes(std::string accountId,
                                  std::vector<std::string> mailboxIds) override
        {
            ++refreshCalls;
            refreshedMailboxIds.push_back(mailboxIds);
            std::vector<javelin::app::CanonicalMailboxRefreshOutcome> outcomes;
            if (supersededRefreshes > 0)
            {
                --supersededRefreshes;
                for (auto& mailboxId : mailboxIds)
                    outcomes.push_back(
                        {.mailboxId = std::move(mailboxId),
                         .result = javelin::app::CanonicalMailboxRefreshSuperseded{}});
                co_return outcomes;
            }
            javelin::jmap::api::MethodCaller caller{m_transport};
            const javelin::jmap::api::ApiRequestContext context{
                .credentials =
                    {
                        .accountId = accountId,
                        .emailAddress = "alice@example.com",
                        .sessionUrl = "http://127.0.0.1:9/session",
                        .token = {.accessToken = "token",
                                  .refreshToken = std::nullopt,
                                  .expiry = std::nullopt},
                    },
                .apiUrl = "https://mail.example.test/api",
                .requestLimits =
                    javelin::jmap::api::CoreRequestLimits{
                        .maxSizeRequest = 1000000,
                        .maxConcurrentRequests = 4,
                        .maxCallsInRequest = 16,
                        .maxObjectsInGet = 500,
                        .maxObjectsInSet = 500,
                    },
            };
            javelin::jmap::sync::MailboxRefreshExecutor executor{m_connection, caller, context};
            std::vector<javelin::jmap::sync::MailboxRefreshTarget> targets;
            for (const auto& mailboxId : mailboxIds)
                targets.push_back({.mailboxId = mailboxId, .forceFullRefresh = false});
            auto result = co_await executor.refreshCollapsedMailboxes(accountId, std::move(targets),
                                                                      {}, accountId);
            if (const auto* error = std::get_if<javelin::jmap::OperationError>(&result))
            {
                for (auto& mailboxId : mailboxIds)
                    outcomes.push_back({.mailboxId = std::move(mailboxId), .result = *error});
                co_return outcomes;
            }
            auto& batch = std::get<javelin::jmap::sync::MailboxBatchRefreshSummary>(result);
            if (batch.superseded)
            {
                for (auto& mailboxId : mailboxIds)
                    outcomes.push_back(
                        {.mailboxId = std::move(mailboxId),
                         .result = javelin::app::CanonicalMailboxRefreshSuperseded{}});
                co_return outcomes;
            }
            for (auto& failure : batch.failures)
                outcomes.push_back({.mailboxId = std::move(failure.mailboxId),
                                    .result = std::move(failure.error)});
            for (const auto& mailbox : batch.mailboxes)
            {
                ++completedRefreshes;
                outcomes.push_back(
                    {.mailboxId = mailbox.mailboxId,
                     .result = javelin::app::CanonicalMailboxRefreshSummary{.cacheChanged = true}});
            }
            co_return outcomes;
        }

        std::size_t refreshCalls = 0;
        std::size_t completedRefreshes = 0;
        std::vector<std::vector<std::string>> refreshedMailboxIds;
        std::size_t supersededRefreshes = 0;

      private:
        javelin::jmap::cache::DatabaseConnection& m_connection;
        CoordinatorTransport& m_transport;
    };

    struct CoordinatorFixture
    {
        QTemporaryDir temporaryDirectory;
        javelin::jmap::cache::DatabaseConnection connection;
        CoordinatorTransport transport;
        QNetworkAccessManager networkAccessManager;
        javelin::jmap::api::WebSocketFailureCooldowns cooldowns;
        javelin::jmap::cache::AccountRepository accounts;
        javelin::jmap::cache::MailboxReadRepository mailboxes;
        javelin::app::WorkScheduler workScheduler;
        CoordinatorQueryRefreshPort queryRefreshPort;
        javelin::app::EndpointRetryGate retryGate;
        std::unique_ptr<javelin::app::AccountSyncCoordinator> ownedCoordinator;
        javelin::app::AccountSyncCoordinator& coordinator;

        explicit CoordinatorFixture(std::vector<std::string> watchedMailboxIds = {"inbox"})
            : connection(openDatabase()), accounts(connection), mailboxes(connection),
              workScheduler(connection, nullptr, std::chrono::milliseconds{0}),
              queryRefreshPort(connection, transport),
              retryGate({.initialDelay = std::chrono::milliseconds{1},
                         .maxDelay = std::chrono::milliseconds{1},
                         .probePollInterval = std::chrono::milliseconds{1}}),
              ownedCoordinator(std::make_unique<javelin::app::AccountSyncCoordinator>(
                  connection, transport, networkAccessManager, cooldowns, accounts, mailboxes,
                  workScheduler, queryRefreshPort, retryGate)),
              coordinator(*ownedCoordinator)
        {
            transport.connection = &connection;
            seed(watchedMailboxIds);
            coordinator.applySettings({.connectionId = "account-1",
                                       .revision = 0,
                                       .sessionUrl = "http://127.0.0.1:9/session",
                                       .loginEmail = "alice@example.com",
                                       .apiKey = "token",
                                       .refreshToken = {},
                                       .tokenEndpoint = {},
                                       .oauthClientId = {}},
                                      "account-1", std::move(watchedMailboxIds), {"inbox"});
        }

        ~CoordinatorFixture()
        {
            if (ownedCoordinator != nullptr)
                ownedCoordinator->stop();
        }

        // Mirrors account removal: the owner destroys the coordinator without stopping it first.
        void destroyCoordinator()
        {
            ownedCoordinator.reset();
        }

      private:
        [[nodiscard]] javelin::jmap::cache::DatabaseConnection openDatabase()
        {
            REQUIRE(temporaryDirectory.isValid());
            static int counter = 0;
            auto opened = javelin::jmap::cache::DatabaseConnection::open({
                .connectionName = QStringLiteral("account-sync-coordinator-%1").arg(++counter),
                .databasePath = temporaryDirectory.filePath(QStringLiteral("cache.sqlite3")),
            });
            if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&opened))
                FAIL(error->message.toStdString());
            return std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));
        }

        void seed(const std::vector<std::string>& watchedMailboxIds)
        {
            QSqlQuery account{connection.database()};
            REQUIRE(account.exec(QStringLiteral(
                "INSERT INTO accounts(account_id,email_address,session_url,is_primary,cap_mail) "
                "VALUES('account-1','alice@example.com','http://127.0.0.1:9/session',1,1)")));

            javelin::jmap::api::Session session{
                .username = "alice@example.com",
                .apiUrl = "https://mail.example.test/api",
                .downloadUrl = {},
                .uploadUrl = {},
                .eventSourceUrl = "http://127.0.0.1:9/events",
                .state = "session-state",
                .capabilities = {.core = true,
                                 .coreDetails =
                                     javelin::jmap::api::CoreCapability{
                                         .maxSizeUpload = std::nullopt,
                                         .maxConcurrentUpload = std::nullopt,
                                         .maxSizeRequest = 1000000,
                                         .maxConcurrentRequests = 4,
                                         .maxCallsInRequest = 16,
                                         .maxObjectsInGet = 500,
                                         .maxObjectsInSet = 500,
                                         .collationAlgorithms = {},
                                     },
                                 .mail = true,
                                 .submission = false,
                                 .contacts = false,
                                 .calendars = false,
                                 .sieve = false,
                                 .websocket = std::nullopt},
                .accounts = {{"account-1",
                              {.id = "account-1",
                               .name = "Personal",
                               .isPersonal = true,
                               .isReadOnly = false,
                               .accountCapabilities = {.mail = true,
                                                       .mailDetails = std::nullopt,
                                                       .submission = std::nullopt,
                                                       .contacts = std::nullopt,
                                                       .calendars = std::nullopt,
                                                       .sieve = false}}}},
                .primaryAccounts = {.mailAccountId = "account-1",
                                    .submissionAccountId = std::nullopt,
                                    .contactsAccountId = std::nullopt,
                                    .calendarsAccountId = std::nullopt,
                                    .sieveAccountId = std::nullopt},
            };
            javelin::jmap::cache::SessionRepository sessions{connection};
            REQUIRE_FALSE(sessions.replace("account-1", session).has_value());

            std::vector<javelin::jmap::domain::Mailbox> watchedMailboxes;
            for (const auto& mailboxId : watchedMailboxIds)
            {
                watchedMailboxes.push_back({.id = mailboxId,
                                            .name = mailboxId,
                                            .parentId = std::nullopt,
                                            .role = mailboxId == "inbox"
                                                        ? std::optional<std::string>{"inbox"}
                                                        : std::nullopt,
                                            .sortOrder = 0,
                                            .totalEmails = 0,
                                            .unreadEmails = 0,
                                            .totalThreads = 0,
                                            .unreadThreads = 0,
                                            .isSubscribed = true,
                                            .myRights = {}});
            }
            javelin::jmap::cache::MailboxRepository mailboxRepository{connection};
            REQUIRE_FALSE(mailboxRepository.replaceAll("account-1", watchedMailboxes).has_value());
            javelin::jmap::cache::SyncStateRepository states{connection};
            REQUIRE_FALSE(
                states
                    .upsert({.accountId = "account-1", .objectType = "Mailbox", .queryKey = {}},
                            "mailbox-state-1")
                    .has_value());
            REQUIRE_FALSE(
                states
                    .upsert({.accountId = "account-1", .objectType = "Email", .queryKey = {}},
                            "email-state-1")
                    .has_value());
            javelin::jmap::cache::NotificationRepository notifications{connection};
            REQUIRE_FALSE(notifications.replaceActiveMailboxes("account-1", {"inbox"}).has_value());
        }
    };

} // namespace

TEST_CASE("full coordinator demands reconcile Email before refreshing all mailbox presentations",
          "[app][account][sync][ownership]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    CoordinatorFixture fixture;

    REQUIRE(waitUntil(
        [&fixture]
        {
            return fixture.transport.successfulEmailDeltas >= 1 &&
                   fixture.transport.presentationRequests >= 1;
        }));
    const auto initialPresentationRequests = fixture.transport.presentationRequests;

    REQUIRE(fixture.coordinator.requestSynchronization());
    REQUIRE(waitUntil(
        [&fixture, initialPresentationRequests]
        {
            return fixture.transport.successfulEmailDeltas >= 2 &&
                   fixture.transport.presentationRequests > initialPresentationRequests;
        }));

    CHECK(fixture.transport.notificationCommittedBeforePresentation);
    javelin::jmap::cache::SyncStateRepository states{fixture.connection};
    const auto emailState =
        states.find({.accountId = "account-1", .objectType = "Email", .queryKey = {}});
    REQUIRE(
        std::holds_alternative<std::optional<javelin::jmap::cache::SyncStateRecord>>(emailState));
    REQUIRE(std::get<std::optional<javelin::jmap::cache::SyncStateRecord>>(emailState).has_value());
    CHECK(std::get<std::optional<javelin::jmap::cache::SyncStateRecord>>(emailState)->stateToken ==
          "email-state-2");
}

TEST_CASE("new-mail notification delivery waits for the notification mailbox window refresh",
          "[app][account][sync][notification][ordering]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    CoordinatorFixture fixture;
    REQUIRE(waitUntil(
        [&fixture]
        {
            return fixture.transport.successfulEmailDeltas >= 1 &&
                   fixture.transport.presentationRequests >= 1;
        }));

    const auto refreshesBefore = fixture.queryRefreshPort.completedRefreshes;
    std::optional<std::size_t> refreshesAtDelivery;
    QObject connectionContext;
    QObject::connect(&fixture.coordinator,
                     &javelin::app::AccountSyncCoordinator::notificationEventsCommitted,
                     &connectionContext,
                     [&fixture, &refreshesAtDelivery](const QString&)
                     {
                         if (!refreshesAtDelivery.has_value())
                             refreshesAtDelivery = fixture.queryRefreshPort.completedRefreshes;
                     });

    REQUIRE(fixture.coordinator.requestSynchronization());
    REQUIRE(waitUntil([&refreshesAtDelivery] { return refreshesAtDelivery.has_value(); }));
    CHECK(fixture.transport.notificationCommittedBeforePresentation);
    CHECK(*refreshesAtDelivery > refreshesBefore);
}

TEST_CASE("new-mail notification delivery waits for a superseded mailbox refresh's replacement",
          "[app][account][sync][notification][supersession]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    CoordinatorFixture fixture;
    REQUIRE(waitUntil(
        [&fixture]
        {
            return fixture.transport.successfulEmailDeltas >= 1 &&
                   fixture.transport.presentationRequests >= 1;
        }));

    const auto callsBefore = fixture.queryRefreshPort.refreshCalls;
    std::optional<std::size_t> callsAtDelivery;
    QObject connectionContext;
    QObject::connect(&fixture.coordinator,
                     &javelin::app::AccountSyncCoordinator::notificationEventsCommitted,
                     &connectionContext,
                     [&fixture, &callsAtDelivery](const QString&)
                     {
                         if (!callsAtDelivery.has_value())
                             callsAtDelivery = fixture.queryRefreshPort.refreshCalls;
                     });

    fixture.queryRefreshPort.supersededRefreshes = 1;
    REQUIRE(fixture.coordinator.requestSynchronization());
    REQUIRE(waitUntil([&callsAtDelivery] { return callsAtDelivery.has_value(); }));
    CHECK(fixture.queryRefreshPort.supersededRefreshes == 0);
    CHECK(*callsAtDelivery >= callsBefore + 2);
}

TEST_CASE("a synchronization reconciles every watched mailbox in one batched refresh",
          "[app][account][sync][batch]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    CoordinatorFixture fixture{{"inbox", "archive"}};
    REQUIRE(waitUntil(
        [&fixture]
        {
            return fixture.transport.successfulEmailDeltas >= 1 &&
                   fixture.transport.presentationRequests >= 1;
        }));
    const auto refreshCallsBefore = fixture.queryRefreshPort.refreshCalls;
    const auto completedBefore = fixture.queryRefreshPort.completedRefreshes;
    const auto requestsBefore = fixture.transport.requestMethods.size();

    REQUIRE(fixture.coordinator.requestSynchronization());
    REQUIRE(
        waitUntil([&fixture, completedBefore]
                  { return fixture.queryRefreshPort.completedRefreshes >= completedBefore + 2; }));
    CHECK(fixture.queryRefreshPort.refreshCalls == refreshCallsBefore + 1);

    const auto& reconciled = fixture.queryRefreshPort.refreshedMailboxIds.back();
    CHECK(std::ranges::is_permutation(reconciled, std::vector<std::string>{"inbox", "archive"}));
    std::size_t presentationRequests = 0;
    for (auto index = requestsBefore; index < fixture.transport.requestMethods.size(); ++index)
    {
        const auto& methods = fixture.transport.requestMethods[index];
        const auto queries = std::ranges::count_if(
            methods, [](const std::string& method)
            { return method == "Email/query" || method == "Email/queryChanges"; });
        if (queries == 0)
            continue;
        ++presentationRequests;
        CHECK(queries == 2);
    }
    CHECK(presentationRequests == 1);
}

TEST_CASE("a superseded mailbox refresh is replaced without reporting an error",
          "[app][account][sync][supersession]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    CoordinatorFixture fixture;
    REQUIRE(waitUntil(
        [&fixture]
        {
            return fixture.transport.successfulEmailDeltas >= 1 &&
                   fixture.transport.presentationRequests >= 1;
        }));

    std::size_t failures = 0;
    const auto failureConnection = QObject::connect(
        &fixture.coordinator, &javelin::app::AccountSyncCoordinator::operationFailed,
        &fixture.coordinator, [&failures] { ++failures; });
    const auto callsBefore = fixture.queryRefreshPort.refreshCalls;
    fixture.queryRefreshPort.supersededRefreshes = 1;
    REQUIRE(fixture.coordinator.requestSynchronization());

    REQUIRE(waitUntil([&fixture, callsBefore]
                      { return fixture.queryRefreshPort.refreshCalls >= callsBefore + 2; }));
    CHECK(fixture.queryRefreshPort.supersededRefreshes == 0);
    QObject::disconnect(failureConnection);
    CHECK(failures == 0);
}

TEST_CASE("committed Email delta page publishes before a failed continuation",
          "[app][account][sync][publication][notification][retry]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    CoordinatorFixture fixture;
    REQUIRE(waitUntil(
        [&fixture]
        {
            return fixture.transport.successfulEmailDeltas >= 1 &&
                   fixture.transport.presentationRequests >= 1;
        }));

    javelin::app::MailNotificationService notifications{fixture.connection};
    TestDeliveryPort delivery;
    notifications.setDeliveryPort(&delivery);
    QObject::connect(&fixture.coordinator,
                     &javelin::app::AccountSyncCoordinator::notificationEventsCommitted,
                     &notifications, &javelin::app::MailNotificationService::accountChanged);

    int emailPublications = 0;
    QObject connectionContext;
    QObject::connect(&fixture.coordinator, &javelin::app::AccountSyncCoordinator::cacheCommitted,
                     &connectionContext,
                     [&emailPublications](const javelin::app::MailCacheChange& change)
                     {
                         if (change.emailObjectsChanged)
                             ++emailPublications;
                     });

    const auto attemptsBefore = fixture.transport.emailDeltaAttempts;
    fixture.transport.nextEmailDeltaCreatesPagedNotification = true;
    REQUIRE(fixture.coordinator.requestSynchronization());
    REQUIRE(waitUntil(
        [&fixture, attemptsBefore, &delivery, &emailPublications]
        {
            return fixture.transport.emailDeltaAttempts >= attemptsBefore + 2 &&
                   delivery.deliveryCount == 1 && emailPublications >= 1;
        }));

    javelin::jmap::cache::SyncStateRepository states{fixture.connection};
    const auto committedState =
        states.find({.accountId = "account-1", .objectType = "Email", .queryKey = {}});
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::cache::SyncStateRecord>>(
        committedState));
    REQUIRE(
        std::get<std::optional<javelin::jmap::cache::SyncStateRecord>>(committedState).has_value());
    CHECK(std::get<std::optional<javelin::jmap::cache::SyncStateRecord>>(committedState)
              ->stateToken == "email-state-page-one");

    REQUIRE(waitUntil([&fixture, attemptsBefore]
                      { return fixture.transport.emailDeltaAttempts >= attemptsBefore + 3; }));
    CHECK(delivery.deliveryCount == 1);

    javelin::jmap::cache::NotificationRepository repository{fixture.connection};
    const auto pending = repository.listPendingEvents("account-1");
    REQUIRE(std::holds_alternative<std::vector<javelin::jmap::cache::MailNotificationPendingEvent>>(
        pending));
    CHECK(
        std::get<std::vector<javelin::jmap::cache::MailNotificationPendingEvent>>(pending).empty());
}

TEST_CASE("continuous mail pushes cannot postpone the first debounce deadline",
          "[app][account][sync][debounce]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    CoordinatorFixture fixture;
    REQUIRE(waitUntil(
        [&fixture]
        {
            return fixture.transport.successfulEmailDeltas >= 1 &&
                   fixture.transport.presentationRequests >= 1;
        }));

    const auto attemptsBefore = fixture.transport.emailDeltaAttempts;
    for (int index = 0; index < 10; ++index)
    {
        QCoro::waitFor(fixture.coordinator.onStateChange({
            .resumeToken = std::nullopt,
            .changedTypes = {"Email"},
            .changedStates = {{"account-1", {{"Email", "email-burst-state"}}}},
        }));

        QElapsedTimer spacing;
        spacing.start();
        while (spacing.elapsed() < 100)
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
    }

    CHECK(fixture.transport.emailDeltaAttempts > attemptsBefore);
}

TEST_CASE("network loss quiesces account synchronization until reachability returns",
          "[app][account][sync][network]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    CoordinatorFixture fixture;
    REQUIRE(waitUntil(
        [&fixture]
        {
            return fixture.transport.successfulEmailDeltas >= 1 &&
                   fixture.transport.presentationRequests >= 1;
        }));

    fixture.coordinator.networkBecameUnavailable();
    CHECK(fixture.coordinator.status() ==
          javelin::app::AccountSyncCoordinator::Status::Disconnected);
    const auto attemptsWhileOffline = fixture.transport.emailDeltaAttempts;
    REQUIRE(fixture.coordinator.requestSynchronization());

    QElapsedTimer offlineWindow;
    offlineWindow.start();
    while (offlineWindow.elapsed() < 900)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
    CHECK(fixture.transport.emailDeltaAttempts == attemptsWhileOffline);

    fixture.coordinator.networkBecameReachable();
    REQUIRE(waitUntil([&fixture, attemptsWhileOffline]
                      { return fixture.transport.emailDeltaAttempts > attemptsWhileOffline; }));
}

TEST_CASE("reconnect and transient retry keep the authoritative Email reconciliation demand",
          "[app][account][sync][ownership][retry]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    CoordinatorFixture fixture;
    REQUIRE(waitUntil(
        [&fixture]
        {
            return fixture.transport.successfulEmailDeltas >= 1 &&
                   fixture.transport.presentationRequests >= 1;
        }));

    const auto beforeReconnect = fixture.transport.successfulEmailDeltas;
    const auto presentationsBeforeReconnect = fixture.transport.presentationRequests;
    fixture.coordinator.networkBecameReachable();
    REQUIRE(waitUntil(
        [&fixture, beforeReconnect, presentationsBeforeReconnect]
        {
            return fixture.transport.successfulEmailDeltas > beforeReconnect &&
                   fixture.transport.presentationRequests > presentationsBeforeReconnect;
        }));

    const auto beforeRetry = fixture.transport.successfulEmailDeltas;
    const auto attemptsBeforeRetry = fixture.transport.emailDeltaAttempts;
    fixture.transport.transientEmailFailuresRemaining = 1;
    REQUIRE(fixture.coordinator.requestSynchronization());
    REQUIRE(waitUntil(
        [&fixture, beforeRetry, attemptsBeforeRetry]
        {
            return fixture.transport.emailDeltaAttempts >= attemptsBeforeRetry + 2 &&
                   fixture.transport.successfulEmailDeltas > beforeRetry;
        }));
}

TEST_CASE("notification baseline execution has one coordinator retry path",
          "[app][account][sync][notification][baseline][retry]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    CoordinatorFixture fixture;
    REQUIRE(waitUntil(
        [&fixture]
        {
            return fixture.transport.successfulEmailDeltas >= 1 &&
                   fixture.transport.presentationRequests >= 1;
        }));

    const auto attemptsBeforeBaseline = fixture.transport.emailDeltaAttempts;
    const auto successesBeforeBaseline = fixture.transport.successfulEmailDeltas;
    fixture.transport.transientEmailFailuresRemaining = 1;
    REQUIRE_FALSE(fixture.coordinator.requestNotificationBaseline({"inbox"}).has_value());
    REQUIRE(fixture.coordinator.requestSynchronization());
    REQUIRE(waitUntil([&fixture, attemptsBeforeBaseline]
                      { return fixture.transport.emailDeltaAttempts > attemptsBeforeBaseline; }));

    QElapsedTimer immediateRetryWindow;
    immediateRetryWindow.start();
    while (immediateRetryWindow.elapsed() < 100)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
    CHECK(fixture.transport.emailDeltaAttempts == attemptsBeforeBaseline + 1);

    REQUIRE(
        waitUntil([&fixture, successesBeforeBaseline]
                  { return fixture.transport.successfulEmailDeltas > successesBeforeBaseline; }));
}

TEST_CASE("calendar alert push routes independently of collection state",
          "[app][account][sync][calendar][alert]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    CoordinatorFixture fixture;

    int deliveries = 0;
    QString ownerAccountId;
    QString calendarAccountId;
    QString eventId;
    QString recurrenceId;
    QString alertId;
    QObject connectionContext;
    QObject::connect(&fixture.coordinator,
                     &javelin::app::AccountSyncCoordinator::calendarAlertReceived,
                     &connectionContext,
                     [&deliveries, &ownerAccountId, &calendarAccountId, &eventId, &recurrenceId,
                      &alertId](const QString& owner, const QString& account, const QString& event,
                                const QString&, const QString& recurrence, const QString& alert)
                     {
                         ++deliveries;
                         ownerAccountId = owner;
                         calendarAccountId = account;
                         eventId = event;
                         recurrenceId = recurrence;
                         alertId = alert;
                     });

    QCoro::waitFor(fixture.coordinator.onCalendarAlert({
        .accountId = "calendar-account",
        .calendarEventId = "event-1",
        .uid = "uid-1",
        .recurrenceId = std::string{"2026-09-03T09:00:00"},
        .alertId = "alert-1",
    }));

    CHECK(deliveries == 1);
    CHECK(ownerAccountId == QStringLiteral("account-1"));
    CHECK(calendarAccountId == QStringLiteral("calendar-account"));
    CHECK(eventId == QStringLiteral("event-1"));
    CHECK(recurrenceId == QStringLiteral("2026-09-03T09:00:00"));
    CHECK(alertId == QStringLiteral("alert-1"));
}

TEST_CASE("lost-response move confirmation schedules offline catch-up for both mailboxes",
          "[app][account][sync][mutation][offline]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    CoordinatorFixture fixture;
    REQUIRE(waitUntil(
        [&fixture]
        {
            return fixture.transport.successfulEmailDeltas >= 1 &&
                   fixture.transport.presentationRequests >= 1;
        }));

    javelin::jmap::cache::MailboxRepository mailboxes{fixture.connection};
    REQUIRE_FALSE(mailboxes
                      .upsertMany("account-1", {{.id = "archive",
                                                 .name = "Archive",
                                                 .parentId = std::nullopt,
                                                 .role = "archive",
                                                 .sortOrder = 0,
                                                 .totalEmails = 1,
                                                 .unreadEmails = 0,
                                                 .totalThreads = 1,
                                                 .unreadThreads = 0,
                                                 .isSubscribed = true,
                                                 .myRights = {}}})
                      .has_value());
    javelin::jmap::cache::EmailRepository emails{fixture.connection};
    javelin::jmap::domain::Email movedEmail;
    movedEmail.id = "email-move";
    movedEmail.blobId = "blob-move";
    movedEmail.threadId = "thread-move";
    movedEmail.mailboxIds = {"archive"};
    movedEmail.size = 42;
    movedEmail.receivedAt = "2026-08-29T00:00:02Z";
    movedEmail.subject = "Moved mail";
    movedEmail.preview = "Preview";
    REQUIRE_FALSE(emails.upsertMany("account-1", {movedEmail}).has_value());
    javelin::jmap::sync::EmailMutationJournal journal{fixture.connection};
    REQUIRE_FALSE(journal
                      .put({
                          .mutationId = "lost-move",
                          .operationGroupId = std::nullopt,
                          .accountId = "account-1",
                          .status = javelin::jmap::sync::MutationStatus::Unknown,
                          .patch =
                              {
                                  .emailId = "email-move",
                                  .addMailboxIds = {"archive"},
                                  .removeMailboxIds = {"inbox"},
                                  .addKeywords = {},
                                  .removeKeywords = {},
                                  .destroy = false,
                              },
                          .baseMailboxIds = std::vector<std::string>{"inbox"},
                          .baseKeywords = std::vector<std::string>{},
                          .baseState = "email-state-1",
                          .acceptedState = std::nullopt,
                          .errorJson = std::nullopt,
                      })
                      .has_value());

    QStringList scheduledMailboxes;
    QObject connectionContext;
    QObject::connect(&fixture.coordinator, &javelin::app::AccountSyncCoordinator::cacheCommitted,
                     &connectionContext,
                     [&scheduledMailboxes](const javelin::app::MailCacheChange& change)
                     {
                         if (!change.background.offlineCatchUp.empty())
                             scheduledMailboxes = change.background.offlineCatchUp.mailboxIds;
                     });

    fixture.transport.nextEmailDeltaConfirmsUnknownMove = true;
    REQUIRE(fixture.coordinator.requestSynchronization());
    REQUIRE(waitUntil([&scheduledMailboxes]
                      { return scheduledMailboxes.contains(QStringLiteral("archive")); }));
    CHECK(scheduledMailboxes.contains(QStringLiteral("inbox")));
    CHECK(scheduledMailboxes.contains(QStringLiteral("archive")));

    const auto remaining = journal.listActive("account-1");
    REQUIRE(
        std::holds_alternative<std::vector<javelin::jmap::sync::EmailMutationRecord>>(remaining));
    CHECK(std::get<std::vector<javelin::jmap::sync::EmailMutationRecord>>(remaining).empty());
}

TEST_CASE("lost account Email history reconciles every tracked mailbox query",
          "[app][account][sync][ownership][rebaseline]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    CoordinatorFixture fixture;
    REQUIRE(waitUntil(
        [&fixture]
        {
            return fixture.transport.successfulEmailDeltas >= 1 &&
                   fixture.transport.presentationRequests >= 1;
        }));

    const auto presentationsBeforeGap = fixture.transport.presentationRequests;
    fixture.transport.recoverableEmailGapsRemaining = 1;
    QCoro::waitFor(fixture.coordinator.onStateChange({
        .resumeToken = std::nullopt,
        .changedTypes = {"Email"},
        .changedStates = {{"account-1", {{"Email", "email-state-gap"}}}},
    }));

    REQUIRE(waitUntil(
        [&fixture, presentationsBeforeGap]
        {
            return fixture.transport.emailRebaselineRequests == 1 &&
                   fixture.transport.presentationRequests > presentationsBeforeGap;
        }));
    CHECK(fixture.transport.emailDeltaAttempts >= 2);
    javelin::jmap::cache::EmailRepository emails{fixture.connection};
    const auto recovered = emails.find("account-1", "email-gap-new");
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::domain::Email>>(recovered));
    CHECK(std::get<std::optional<javelin::jmap::domain::Email>>(recovered).has_value());
}

TEST_CASE("destroying the coordinator during a mail refresh stops the suspended refresh",
          "[app][account][sync][lifetime]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    CoordinatorFixture fixture;
    REQUIRE(waitUntil(
        [&fixture]
        {
            return fixture.transport.successfulEmailDeltas >= 1 &&
                   fixture.transport.presentationRequests >= 1;
        }));

    fixture.transport.holdEmailDeltas = true;
    REQUIRE(fixture.coordinator.requestSynchronization());
    REQUIRE(waitUntil([&fixture] { return fixture.transport.heldEmailDeltas == 1; }));
    const auto refreshCallsBeforeDestruction = fixture.queryRefreshPort.refreshCalls;
    const auto successfulDeltasBeforeDestruction = fixture.transport.successfulEmailDeltas;

    fixture.destroyCoordinator();
    fixture.transport.holdEmailDeltas = false;
    fixture.transport.emailDeltaRelease.start(0);

    REQUIRE(waitUntil(
        [&fixture, successfulDeltasBeforeDestruction]
        { return fixture.transport.successfulEmailDeltas > successfulDeltasBeforeDestruction; }));
    CHECK_FALSE(waitUntil(
        [&fixture, refreshCallsBeforeDestruction]
        { return fixture.queryRefreshPort.refreshCalls > refreshCallsBeforeDestruction; }, 200));
}
