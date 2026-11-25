#include "jmap/sync/MailboxRefreshExecutor.h"
#include "FixtureReader.h"
#include "jmap/api/JmapMethodTransport.h"
#include "jmap/api/MethodCaller.h"
#include "jmap/api/MethodEnvelope.h"
#include "jmap/api/Transport.h"
#include "jmap/cache/EmailRepository.h"
#include "jmap/cache/MailboxMessageReadRepository.h"
#include "jmap/cache/MailboxWindowRepository.h"
#include "jmap/cache/NotificationRepository.h"
#include "jmap/cache/SyncStateRepository.h"
#include "jmap/cache/ThreadRepository.h"
#include "jmap/domain/MailEntityParsers.h"
#include "jmap/sync/ConsistencyDomain.h"
#include "jmap/sync/EmailMutationJournal.h"
#include "jmap/sync/MailCacheRevision.h"
#include "jmap/sync/MailDeltaRefreshExecutor.h"
#include "jmap/sync/MailboxQueryDescriptor.h"

#include <QCoroTask>

#include <QCoreApplication>
#include <QSqlQuery>
#include <QTemporaryDir>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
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
            {
                return;
            }

            static int argc = 1;
            static char appName[] = "javelin-tests";
            static char* argv[] = {appName, nullptr};
            m_application = std::make_unique<QCoreApplication>(argc, argv);
        }

      private:
        std::unique_ptr<QCoreApplication> m_application;
    };

    class FakeTransport final : public javelin::jmap::api::AbstractTransport
    {
      public:
        FakeTransport() : methodTransport(*this)
        {
        }

        [[nodiscard]] operator javelin::jmap::api::JmapMethodTransport&()
        {
            return methodTransport;
        }

        javelin::jmap::api::HttpJmapMethodTransport methodTransport;
        std::vector<javelin::jmap::api::HttpRequest> requests;
        std::vector<javelin::jmap::api::TransportResult> queuedResults;
        std::function<void()> onSend;

        [[nodiscard]] QCoro::Task<javelin::jmap::api::TransportResult>
        send(javelin::jmap::api::HttpRequest request) override
        {
            requests.push_back(request);
            REQUIRE_FALSE(queuedResults.empty());

            auto result = std::move(queuedResults.front());
            queuedResults.erase(queuedResults.begin());
            if (onSend)
            {
                onSend();
            }
            co_return result;
        }
    };

    [[nodiscard]] QString makeConnectionName()
    {
        static int counter = 0;
        ++counter;
        return QStringLiteral("javelin-mailbox-refresh-%1").arg(counter);
    }

    struct TestDatabaseContext
    {
        QTemporaryDir temporaryDir;
        javelin::jmap::cache::DatabaseConnection connection;
    };

    [[nodiscard]] TestDatabaseContext makeDatabaseContext()
    {
        TestDatabaseContext context;
        REQUIRE(context.temporaryDir.isValid());

        auto result = javelin::jmap::cache::DatabaseConnection::open({
            .connectionName = makeConnectionName(),
            .databasePath = context.temporaryDir.filePath(QStringLiteral("cache.sqlite3")),
        });
        if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&result))
        {
            FAIL(error->message.toStdString());
        }

        context.connection = std::get<javelin::jmap::cache::DatabaseConnection>(std::move(result));
        return context;
    }

    void seedAccount(javelin::jmap::cache::DatabaseConnection& connection)
    {
        QSqlQuery query{connection.database()};
        query.prepare(QStringLiteral(
            "INSERT INTO accounts (account_id, email_address, session_url, is_primary) "
            "VALUES (:account_id, :email_address, :session_url, :is_primary)"));
        query.bindValue(QStringLiteral(":account_id"), QStringLiteral("account-1"));
        query.bindValue(QStringLiteral(":email_address"), QStringLiteral("alice@example.com"));
        query.bindValue(QStringLiteral(":session_url"),
                        QStringLiteral("https://mail.example.com/.well-known/jmap"));
        query.bindValue(QStringLiteral(":is_primary"), 1);
        REQUIRE(query.exec());
    }

    [[nodiscard]] javelin::jmap::api::ApiRequestContext makeRequestContext(
        std::optional<javelin::jmap::api::CoreRequestLimits> requestLimits = std::nullopt)
    {
        return javelin::jmap::api::ApiRequestContext{
            .credentials =
                {
                    .accountId = "account-1",
                    .emailAddress = "alice@example.com",
                    .sessionUrl = "https://mail.example.com/.well-known/jmap",
                    .token =
                        {
                            .accessToken = "access-token",
                            .refreshToken = std::nullopt,
                            .expiry = std::nullopt,
                        },
                },
            .apiUrl = "https://mail.example.com/jmap/api",
            .requestLimits = requestLimits,
        };
    }

    [[nodiscard]] std::string mailboxQueryKey();

    void seedCanonicalWindow(javelin::jmap::cache::DatabaseConnection& connection,
                             std::vector<std::string> emailIds = {"eml-1"})
    {
        javelin::jmap::cache::MailboxWindowRepository windows{connection};
        REQUIRE_FALSE(windows
                          .replace({
                              .accountId = "account-1",
                              .mailboxId = "mbx-inbox",
                              .queryKey = mailboxQueryKey(),
                              .requestedOffset = 0,
                              .requestedLimit = 100,
                              .position = 0,
                              .returnedLimit = 100,
                              .total = emailIds.size(),
                              .queryState = "query-state-1",
                              .coverage = javelin::jmap::cache::QueryWindowCoverage::Server,
                              .emailIds = std::move(emailIds),
                          })
                          .has_value());
    }

    [[nodiscard]] std::string mailboxQueryKey()
    {
        return javelin::jmap::sync::mailboxQueryKey({
            .mailboxId = "mbx-inbox",
            .sortProperty = "receivedAt",
            .isAscending = false,
            .collapseThreads = true,
        });
    }

    [[nodiscard]] std::string
    serializeResponseEnvelope(const javelin::jmap::api::ResponseEnvelope& envelope)
    {
        const auto serialized = javelin::jmap::api::serializeResponseEnvelope(envelope);
        REQUIRE(serialized.has_value());
        return *serialized;
    }

    [[nodiscard]] std::string newRepresentativeEmailFixture()
    {
        auto updated = javelin::tests::loadFixture("jmap/entities/email.json");
        const auto idPosition = updated.find("\"id\": \"eml-1\"");
        REQUIRE(idPosition != std::string::npos);
        updated.replace(idPosition, std::string{"\"id\": \"eml-1\""}.size(), "\"id\": \"eml-2\"");

        const auto receivedAtPosition = updated.find("\"receivedAt\": \"2026-04-05T11:22:33Z\"");
        REQUIRE(receivedAtPosition != std::string::npos);
        updated.replace(receivedAtPosition,
                        std::string{"\"receivedAt\": \"2026-04-05T11:22:33Z\""}.size(),
                        "\"receivedAt\": \"2026-04-06T12:22:33Z\"");

        const auto subjectPosition = updated.find("\"subject\": \"Quarterly update\"");
        REQUIRE(subjectPosition != std::string::npos);
        updated.replace(subjectPosition, std::string{"\"subject\": \"Quarterly update\""}.size(),
                        "\"subject\": \"New message in existing thread\"");

        const auto seenPosition = updated.find("\"$seen\": true");
        REQUIRE(seenPosition != std::string::npos);
        updated.replace(seenPosition, std::string{"\"$seen\": true"}.size(), "\"$seen\": false");
        return updated;
    }

    [[nodiscard]] std::string emailFixtureWithIdentity(std::string_view emailId,
                                                       std::string_view threadId)
    {
        auto email = javelin::tests::loadFixture("jmap/entities/email.json");
        const auto idPosition = email.find(R"("id": "eml-1")");
        REQUIRE(idPosition != std::string::npos);
        email.replace(idPosition, std::string{R"("id": "eml-1")"}.size(),
                      R"("id": ")" + std::string{emailId} + '"');

        const auto threadPosition = email.find(R"("threadId": "thr-123")");
        REQUIRE(threadPosition != std::string::npos);
        email.replace(threadPosition, std::string{R"("threadId": "thr-123")"}.size(),
                      R"("threadId": ")" + std::string{threadId} + '"');
        return email;
    }

    [[nodiscard]] std::string relatedMailboxEmailFixture()
    {
        auto updated = newRepresentativeEmailFixture();
        const auto mailboxPosition = updated.find("\"mbx-archive\": false");
        REQUIRE(mailboxPosition != std::string::npos);
        updated.replace(mailboxPosition, std::string{"\"mbx-archive\": false"}.size(),
                        "\"mbx-archive\": true");
        return updated;
    }

    [[nodiscard]] std::string sharedMailboxEmailFixture()
    {
        auto updated = javelin::tests::loadFixture("jmap/entities/email.json");
        const auto mailboxPosition = updated.find("\"mbx-archive\": false");
        REQUIRE(mailboxPosition != std::string::npos);
        updated.replace(mailboxPosition, std::string{"\"mbx-archive\": false"}.size(),
                        "\"mbx-archive\": true");
        return updated;
    }

    [[nodiscard]] std::string archivedEmailFixture(std::string_view subject)
    {
        auto updated = javelin::tests::loadFixture("jmap/entities/email.json");
        const auto idPosition = updated.find("\"id\": \"eml-1\"");
        REQUIRE(idPosition != std::string::npos);
        updated.replace(idPosition, std::string{"\"id\": \"eml-1\""}.size(),
                        "\"id\": \"eml-archive\"");

        const auto threadPosition = updated.find("\"threadId\": \"thr-123\"");
        REQUIRE(threadPosition != std::string::npos);
        updated.replace(threadPosition, std::string{"\"threadId\": \"thr-123\""}.size(),
                        "\"threadId\": \"thr-archive\"");

        const auto inboxPosition = updated.find("\"mbx-inbox\": true");
        REQUIRE(inboxPosition != std::string::npos);
        updated.replace(inboxPosition, std::string{"\"mbx-inbox\": true"}.size(),
                        "\"mbx-inbox\": false");

        const auto archivePosition = updated.find("\"mbx-archive\": false");
        REQUIRE(archivePosition != std::string::npos);
        updated.replace(archivePosition, std::string{"\"mbx-archive\": false"}.size(),
                        "\"mbx-archive\": true");

        const auto subjectPosition = updated.find("\"subject\": \"Quarterly update\"");
        REQUIRE(subjectPosition != std::string::npos);
        updated.replace(subjectPosition, std::string{"\"subject\": \"Quarterly update\""}.size(),
                        "\"subject\": \"" + std::string{subject} + "\"");
        return updated;
    }

    [[nodiscard]] javelin::jmap::domain::Email loadEmailFixture()
    {
        const auto parsed = javelin::jmap::domain::parseEmail(
            javelin::tests::loadFixture("jmap/entities/email.json"));
        REQUIRE(parsed.ok());
        REQUIRE(parsed.value.has_value());
        return *parsed.value;
    }

    [[nodiscard]] std::string emailGetArguments(std::string state, std::string emailJson)
    {
        return std::string{R"({"accountId":"account-1","state":")"} + std::move(state) +
               R"(","list":[)" + std::move(emailJson) + R"(],"notFound":[]})";
    }

    [[nodiscard]] std::string emailGetArguments(std::string state,
                                                const std::vector<std::string>& emailJsons)
    {
        std::string combined;
        for (std::size_t index = 0; index < emailJsons.size(); ++index)
        {
            if (index > 0)
            {
                combined += ",";
            }
            combined += emailJsons[index];
        }

        return emailGetArguments(std::move(state), std::move(combined));
    }

} // namespace

TEST_CASE("mailbox refresh executor bootstraps a collapsed mailbox into the cache",
          "[jmap][sync][refresh]")
{
    ApplicationGuard application;
    Q_UNUSED(application);

    auto databaseContext = makeDatabaseContext();
    seedAccount(databaseContext.connection);

    FakeTransport transport;
    transport
        .queuedResults.push_back(javelin::jmap::
                                     api::
                                         HttpResponse{
                                             .statusCode = 200,
                                             .body =
                                                 QByteArray::fromStdString(
                                                     serializeResponseEnvelope(
                                                         {
                                                             .methodResponses =
                                                                 {
                                                                     javelin::jmap::api::
                                                                         MethodInvocation{
                                                                             .name = "Email/query",
                                                                             .arguments =
                                                                                 R"({"accountId":"account-1","queryState":"query-state-1","canCalculateChanges":true,"position":0,"ids":["eml-1"],"total":1})",
                                                                             .callId =
                                                                                 "mailbox-query:"
                                                                                 "mbx-inbox",
                                                                         },
                                                                     javelin::
                                                                         jmap::api::MethodInvocation{
                                                                             .name = "Email/get",
                                                                             .arguments =
                                                                                 emailGetArguments("email-state-1",
                                                                                                   javelin::tests::loadFixture("jmap/entities/email.json")),
                                                                             .callId = "thread-ids-"
                                                                                       "get:mbx-"
                                                                                       "inbox",
                                                                         },
                                                                     javelin::jmap::
                                                                         api::MethodInvocation{
                                                                             .name = "Thread/"
                                                                                     "get",
                                                                             .arguments =
                                                                                 R"({"accountId":"account-1","state":"thread-state-1","list":[{"id":"thr-123","emailIds":["eml-1"]}],"notFound":[]})",
                                                                             .callId =
                                                                                 "threads-get",
                                                                         },
                                                                     javelin::jmap::
                                                                         api::MethodInvocation{
                                                                             .name = "Email/"
                                                                                     "get",
                                                                             .arguments = emailGetArguments("email-state-1",
                                                                                                            javelin::
                                                                                                                tests::loadFixture(
                                                                                                                    "jmap/entities/email.json")),
                                                                             .callId = "mailbox-"
                                                                                       "emails-get",
                                                                         },
                                                                 },
                                                             .createdIds = std::nullopt,
                                                             .sessionState = "session-state-1",
                                                         })),
                                         });

    javelin::jmap::api::MethodCaller methodCaller{transport};
    javelin::jmap::sync::MailboxRefreshExecutor executor{databaseContext.connection, methodCaller,
                                                         makeRequestContext()};
    const auto result =
        QCoro::waitFor(executor.refreshCollapsedMailbox("account-1", "mbx-inbox", {}));

    REQUIRE(std::holds_alternative<javelin::jmap::sync::MailboxRefreshSummary>(result));
    const auto& summary = std::get<javelin::jmap::sync::MailboxRefreshSummary>(result);
    CHECK(summary.representativeCount == 1);
    REQUIRE(summary.canonicalWindow.has_value());
    CHECK(summary.canonicalWindow->representativeCount == 1);
    CHECK_FALSE(summary.usedIncrementalRefresh);
    CHECK(summary.canonicalWindowMaterialized);
    CHECK(summary.insertedEmailIds.empty());
    CHECK(summary.removedEmailIds.empty());
    REQUIRE(transport.requests.size() == 1);

    javelin::jmap::cache::MailboxMessageReadRepository mailboxMessages{databaseContext.connection};
    const auto listResult = mailboxMessages.listMailboxMessages("account-1", "mbx-inbox", 100);
    REQUIRE(std::holds_alternative<std::vector<javelin::jmap::cache::MessageListItem>>(listResult));
    const auto& items = std::get<std::vector<javelin::jmap::cache::MessageListItem>>(listResult);
    REQUIRE(items.size() == 1);
    CHECK(items.front().emailId == "eml-1");
    CHECK(items.front().threadId == "thr-123");

    javelin::jmap::cache::SyncStateRepository syncStateRepository{databaseContext.connection};
    const auto queryState = syncStateRepository.find({
        .accountId = "account-1",
        .objectType = "EmailQuery",
        .queryKey = mailboxQueryKey(),
    });
    REQUIRE(
        std::holds_alternative<std::optional<javelin::jmap::cache::SyncStateRecord>>(queryState));
    REQUIRE(std::get<std::optional<javelin::jmap::cache::SyncStateRecord>>(queryState).has_value());
    CHECK(std::get<std::optional<javelin::jmap::cache::SyncStateRecord>>(queryState)->stateToken ==
          "query-state-1");

    javelin::jmap::cache::MailboxWindowRepository windows{databaseContext.connection};
    const auto windowResult = windows.find("account-1", mailboxQueryKey(), 0, 100);
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::cache::MailboxWindowRecord>>(
        windowResult));
    const auto& window =
        std::get<std::optional<javelin::jmap::cache::MailboxWindowRecord>>(windowResult);
    REQUIRE(window.has_value());
    CHECK(window->coverage == javelin::jmap::cache::QueryWindowCoverage::Server);
    CHECK(window->queryState == "query-state-1");
    CHECK(window->emailIds == std::vector<std::string>{"eml-1"});
}

TEST_CASE("full mailbox materialization cannot advance account Email state",
          "[jmap][sync][refresh][state-ownership]")
{
    ApplicationGuard application;
    Q_UNUSED(application);

    auto databaseContext = makeDatabaseContext();
    seedAccount(databaseContext.connection);

    const auto archivedBeforeJson = archivedEmailFixture("Archive before account delta");
    const auto parsedArchived = javelin::jmap::domain::parseEmail(archivedBeforeJson);
    REQUIRE(parsedArchived.ok());
    REQUIRE(parsedArchived.value.has_value());
    auto destroyedBeforeJson = archivedEmailFixture("Archive destroyed after account delta");
    const auto destroyedId = destroyedBeforeJson.find("\"eml-archive\"");
    REQUIRE(destroyedId != std::string::npos);
    destroyedBeforeJson.replace(destroyedId, std::string{"\"eml-archive\""}.size(),
                                "\"eml-destroyed\"");
    const auto destroyedThread = destroyedBeforeJson.find("\"thr-archive\"");
    REQUIRE(destroyedThread != std::string::npos);
    destroyedBeforeJson.replace(destroyedThread, std::string{"\"thr-archive\""}.size(),
                                "\"thr-destroyed\"");
    const auto parsedDestroyed = javelin::jmap::domain::parseEmail(destroyedBeforeJson);
    REQUIRE(parsedDestroyed.ok());
    REQUIRE(parsedDestroyed.value.has_value());
    javelin::jmap::cache::EmailRepository emails{databaseContext.connection};
    REQUIRE_FALSE(emails.replaceAll("account-1", {*parsedArchived.value, *parsedDestroyed.value})
                      .has_value());

    javelin::jmap::cache::SyncStateRepository states{databaseContext.connection};
    REQUIRE_FALSE(states
                      .upsert({.accountId = "account-1", .objectType = "Email", .queryKey = {}},
                              "email-state-1")
                      .has_value());

    FakeTransport transport;
    transport.queuedResults
        .push_back(
            javelin::jmap::api::HttpResponse{
                .statusCode = 200,
                .body =
                    QByteArray::fromStdString(
                        serializeResponseEnvelope(
                            {
                                .methodResponses =
                                    {
                                        {
                                            .name = "Email/query",
                                            .arguments =
                                                R"({"accountId":"account-1","queryState":"query-state-2","canCalculateChanges":true,"position":0,"ids":["eml-1"],"total":1})",
                                            .callId = "mailbox-query:mbx-inbox",
                                        },
                                        {
                                            .name = "Email/get",
                                            .arguments =
                                                emailGetArguments("email-state-2", javelin::
                                                                                       tests::loadFixture("jmap/entities/email.json")),
                                            .callId = "thread-ids-get:mbx-inbox",
                                        },
                                        {
                                            .name = "Thread/get",
                                            .arguments =
                                                R"({"accountId":"account-1","state":"thread-state-2","list":[{"id":"thr-123","emailIds":["eml-1"]}],"notFound":[]})",
                                            .callId = "threads-get",
                                        },
                                        {
                                            .name = "Email/get",
                                            .arguments =
                                                emailGetArguments("email-state-2", javelin::
                                                                                       tests::loadFixture("jmap/entities/email.json")),
                                            .callId = "mailbox-emails-get",
                                        },
                                    },
                                .createdIds = std::nullopt,
                                .sessionState = "session-state-2",
                            })),
            });

    javelin::jmap::api::MethodCaller methodCaller{transport};
    javelin::jmap::sync::MailboxRefreshExecutor mailboxExecutor{databaseContext.connection,
                                                                methodCaller, makeRequestContext()};
    const auto mailboxResult =
        QCoro::waitFor(mailboxExecutor.refreshCollapsedMailbox("account-1", "mbx-inbox", {}, true));
    REQUIRE(std::holds_alternative<javelin::jmap::sync::MailboxRefreshSummary>(mailboxResult));

    const auto stateAfterMailbox =
        states.find({.accountId = "account-1", .objectType = "Email", .queryKey = {}});
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::cache::SyncStateRecord>>(
        stateAfterMailbox));
    REQUIRE(std::get<std::optional<javelin::jmap::cache::SyncStateRecord>>(stateAfterMailbox)
                .has_value());
    CHECK(std::get<std::optional<javelin::jmap::cache::SyncStateRecord>>(stateAfterMailbox)
              ->stateToken == "email-state-1");

    const auto archivedAfterMailbox = emails.find("account-1", "eml-archive");
    REQUIRE(
        std::holds_alternative<std::optional<javelin::jmap::domain::Email>>(archivedAfterMailbox));
    REQUIRE(
        std::get<std::optional<javelin::jmap::domain::Email>>(archivedAfterMailbox).has_value());
    CHECK(std::get<std::optional<javelin::jmap::domain::Email>>(archivedAfterMailbox)->subject ==
          std::optional<std::string>{"Archive before account delta"});
    const auto destroyedAfterMailbox = emails.find("account-1", "eml-destroyed");
    REQUIRE(
        std::holds_alternative<std::optional<javelin::jmap::domain::Email>>(destroyedAfterMailbox));
    REQUIRE(
        std::get<std::optional<javelin::jmap::domain::Email>>(destroyedAfterMailbox).has_value());

    transport.queuedResults.push_back(javelin::jmap::api::HttpResponse{
        .statusCode = 200,
        .body = QByteArray::fromStdString(serializeResponseEnvelope({
            .methodResponses =
                {
                    {
                        .name = "Email/changes",
                        .arguments =
                            R"({"accountId":"account-1","oldState":"email-state-1","newState":"email-state-2","hasMoreChanges":false,"created":[],"updated":["eml-archive"],"destroyed":["eml-destroyed"]})",
                        .callId = "email-changes",
                    },
                    {
                        .name = "Email/get",
                        .arguments =
                            R"({"accountId":"account-1","state":"email-state-2","list":[],"notFound":[]})",
                        .callId = "created-emails",
                    },
                },
            .createdIds = std::nullopt,
            .sessionState = "session-state-2",
        })),
    });
    transport.queuedResults.push_back(javelin::jmap::api::HttpResponse{
        .statusCode = 200,
        .body = QByteArray::fromStdString(serializeResponseEnvelope({
            .methodResponses =
                {
                    {
                        .name = "Email/get",
                        .arguments = emailGetArguments(
                            "email-state-2", archivedEmailFixture("Archive after account delta")),
                        .callId = "relevant-updated-emails",
                    },
                },
            .createdIds = std::nullopt,
            .sessionState = "session-state-2",
        })),
    });

    javelin::jmap::sync::MailDeltaRefreshExecutor deltaExecutor{databaseContext.connection,
                                                                methodCaller, makeRequestContext()};
    const auto deltaResult =
        QCoro::waitFor(deltaExecutor.refresh("account-1", {.mailbox = false, .email = true}));
    REQUIRE(std::holds_alternative<javelin::jmap::sync::MailDeltaRefreshSummary>(deltaResult));

    const auto stateAfterDelta =
        states.find({.accountId = "account-1", .objectType = "Email", .queryKey = {}});
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::cache::SyncStateRecord>>(
        stateAfterDelta));
    REQUIRE(std::get<std::optional<javelin::jmap::cache::SyncStateRecord>>(stateAfterDelta)
                .has_value());
    CHECK(std::get<std::optional<javelin::jmap::cache::SyncStateRecord>>(stateAfterDelta)
              ->stateToken == "email-state-2");

    const auto archivedAfterDelta = emails.find("account-1", "eml-archive");
    REQUIRE(
        std::holds_alternative<std::optional<javelin::jmap::domain::Email>>(archivedAfterDelta));
    REQUIRE(std::get<std::optional<javelin::jmap::domain::Email>>(archivedAfterDelta).has_value());
    CHECK(std::get<std::optional<javelin::jmap::domain::Email>>(archivedAfterDelta)->subject ==
          std::optional<std::string>{"Archive after account delta"});
    const auto destroyedAfterDelta = emails.find("account-1", "eml-destroyed");
    REQUIRE(
        std::holds_alternative<std::optional<javelin::jmap::domain::Email>>(destroyedAfterDelta));
    CHECK_FALSE(
        std::get<std::optional<javelin::jmap::domain::Email>>(destroyedAfterDelta).has_value());
}

TEST_CASE("mailbox refresh materializes representatives within get limits",
          "[jmap][sync][refresh][thread-materialization]")
{
    ApplicationGuard application;
    Q_UNUSED(application);

    auto databaseContext = makeDatabaseContext();
    seedAccount(databaseContext.connection);

    const auto firstRepresentative = emailFixtureWithIdentity("eml-1", "thr-1");
    const auto secondRepresentative = emailFixtureWithIdentity("eml-4", "thr-2");
    FakeTransport transport;
    transport.queuedResults.push_back(javelin::jmap::api::HttpResponse{
        .statusCode = 200,
        .body = QByteArray::fromStdString(serializeResponseEnvelope({
            .methodResponses =
                {
                    {
                        .name = "Email/query",
                        .arguments =
                            R"({"accountId":"account-1","queryState":"query-state-1","canCalculateChanges":true,"position":0,"ids":["eml-1","eml-4"],"total":2,"limit":2})",
                        .callId = "mailbox-query:mbx-inbox",
                    },
                    {
                        .name = "Email/get",
                        .arguments = emailGetArguments("email-state-1",
                                                       {firstRepresentative, secondRepresentative}),
                        .callId = "thread-ids-get:mbx-inbox",
                    },
                },
            .createdIds = std::nullopt,
            .sessionState = "session-state-1",
        })),
    });

    const javelin::jmap::api::CoreRequestLimits tinyLimits{
        .maxSizeRequest = 1'000'000,
        .maxConcurrentRequests = 4,
        .maxCallsInRequest = 16,
        .maxObjectsInGet = 2,
        .maxObjectsInSet = 2,
    };
    javelin::jmap::api::MethodCaller methodCaller{transport};
    javelin::jmap::sync::MailboxRefreshExecutor executor{databaseContext.connection, methodCaller,
                                                         makeRequestContext(tinyLimits)};
    const auto result =
        QCoro::waitFor(executor.refreshCollapsedMailbox("account-1", "mbx-inbox", {}));

    REQUIRE(std::holds_alternative<javelin::jmap::sync::MailboxRefreshSummary>(result));
    const auto& summary = std::get<javelin::jmap::sync::MailboxRefreshSummary>(result);
    CHECK(summary.representativeCount == 2);
    CHECK(summary.canonicalWindowMaterialized);
    REQUIRE(transport.requests.size() == 1);

    const auto requestEnvelope =
        javelin::jmap::api::parseRequestEnvelope(transport.requests.front().body.toStdString());
    REQUIRE(requestEnvelope.ok());
    REQUIRE(requestEnvelope.value.has_value());
    REQUIRE(requestEnvelope.value->methodCalls.size() == 2);
    CHECK(requestEnvelope.value->methodCalls[0].arguments.find(R"("limit":2)") !=
          std::string::npos);
    CHECK(requestEnvelope.value->methodCalls[1].name == "Email/get");
    CHECK(
        requestEnvelope.value->methodCalls[1].arguments.find(
            R"("#ids":{"resultOf":"mailbox-query:mbx-inbox","name":"Email/query","path":"/ids"})") !=
        std::string::npos);

    javelin::jmap::cache::MailboxWindowRepository windows{databaseContext.connection};
    const auto windowResult = windows.find("account-1", mailboxQueryKey(), 0, 100);
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::cache::MailboxWindowRecord>>(
        windowResult));
    const auto& window =
        std::get<std::optional<javelin::jmap::cache::MailboxWindowRecord>>(windowResult);
    REQUIRE(window.has_value());
    CHECK(window->returnedLimit == 2);
    CHECK(window->materialization == javelin::jmap::cache::QueryWindowMaterialization::Complete);
    CHECK(window->emailIds == std::vector<std::string>{"eml-1", "eml-4"});

    javelin::jmap::cache::ThreadRepository threads{databaseContext.connection};
    const auto threadResult = threads.find("account-1", "thr-1");
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::domain::Thread>>(threadResult));
    CHECK_FALSE(std::get<std::optional<javelin::jmap::domain::Thread>>(threadResult).has_value());
}

TEST_CASE("mailbox refresh executor discards a response superseded by an accepted mutation",
          "[jmap][sync][refresh][consistency]")
{
    ApplicationGuard application;
    Q_UNUSED(application);

    auto databaseContext = makeDatabaseContext();
    seedAccount(databaseContext.connection);

    auto archivedEmail = loadEmailFixture();
    archivedEmail.mailboxIds = {"mbx-archive"};
    javelin::jmap::cache::EmailRepository emailRepository{databaseContext.connection};
    REQUIRE_FALSE(emailRepository.upsertMany("account-1", {archivedEmail}).has_value());

    FakeTransport transport;
    transport.queuedResults
        .push_back(
            javelin::jmap::api::HttpResponse{.statusCode = 200,
                                             .body =
                                                 QByteArray::fromStdString(
                                                     serializeResponseEnvelope(
                                                         {
                                                             .methodResponses =
                                                                 {
                                                                     javelin::jmap::api::
                                                                         MethodInvocation{
                                                                             .name = "E"
                                                                                     "m"
                                                                                     "a"
                                                                                     "i"
                                                                                     "l"
                                                                                     "/"
                                                                                     "q"
                                                                                     "u"
                                                                                     "e"
                                                                                     "r"
                                                                                     "y",
                                                                             .arguments =
                                                                                 R"({"accountId":"account-1","queryState":"stale-query-state","canCalculateChanges":true,"position":0,"ids":["eml-1"],"total":1})",
                                                                             .callId = "m"
                                                                                       "a"
                                                                                       "i"
                                                                                       "l"
                                                                                       "b"
                                                                                       "o"
                                                                                       "x"
                                                                                       "-"
                                                                                       "q"
                                                                                       "u"
                                                                                       "e"
                                                                                       "r"
                                                                                       "y"
                                                                                       ":"
                                                                                       "m"
                                                                                       "b"
                                                                                       "x"
                                                                                       "-"
                                                                                       "i"
                                                                                       "n"
                                                                                       "b"
                                                                                       "o"
                                                                                       "x",
                                                                         },
                                                                     javelin::
                                                                         jmap::api::MethodInvocation{
                                                                             .name = "Ema"
                                                                                     "il/"
                                                                                     "ge"
                                                                                     "t",
                                                                             .arguments = emailGetArguments("stale-email-state",
                                                                                                            javelin::
                                                                                                                tests::loadFixture(
                                                                                                                    "jmap/entities/email.json")),
                                                                             .callId = "thread-ids-"
                                                                                       "get:mbx-"
                                                                                       "inbox",
                                                                         },
                                                                     javelin::jmap::api::
                                                                         MethodInvocation{
                                                                             .name = "T"
                                                                                     "h"
                                                                                     "r"
                                                                                     "e"
                                                                                     "a"
                                                                                     "d"
                                                                                     "/"
                                                                                     "g"
                                                                                     "e"
                                                                                     "t",
                                                                             .arguments = R"({"accountId":"account-1","state":"thread-state","list":[{"id":"thr-123","emailIds":["eml-1"]}],"notFound":[]})",
                                                                             .callId = "t"
                                                                                       "h"
                                                                                       "r"
                                                                                       "e"
                                                                                       "a"
                                                                                       "d"
                                                                                       "s"
                                                                                       "-"
                                                                                       "g"
                                                                                       "e"
                                                                                       "t",
                                                                         },
                                                                     javelin::jmap::api::
                                                                         MethodInvocation{
                                                                             .name = "Ema"
                                                                                     "il/"
                                                                                     "ge"
                                                                                     "t",
                                                                             .arguments = emailGetArguments("stale-email-state", javelin::
                                                                                                                                     tests::loadFixture(
                                                                                                                                         "jmap/entities/email.json")),
                                                                             .callId = "m"
                                                                                       "a"
                                                                                       "i"
                                                                                       "l"
                                                                                       "b"
                                                                                       "o"
                                                                                       "x"
                                                                                       "-"
                                                                                       "e"
                                                                                       "m"
                                                                                       "a"
                                                                                       "i"
                                                                                       "l"
                                                                                       "s"
                                                                                       "-"
                                                                                       "g"
                                                                                       "e"
                                                                                       "t",
                                                                         },
                                                                 },
                                                             .createdIds = std::nullopt,
                                                             .sessionState = "session-state",
                                                         }))});
    transport.onSend = [&databaseContext]
    {
        javelin::jmap::sync::ConsistencyDomainRepository consistencyRepository{
            databaseContext.connection};
        const auto generation = consistencyRepository.advanceMutation({
            .accountId = "account-1",
            .dataType = "Email",
        });
        REQUIRE(std::holds_alternative<std::uint64_t>(generation));
    };

    javelin::jmap::api::MethodCaller methodCaller{transport};
    javelin::jmap::sync::MailboxRefreshExecutor executor{databaseContext.connection, methodCaller,
                                                         makeRequestContext()};
    const auto result =
        QCoro::waitFor(executor.refreshCollapsedMailbox("account-1", "mbx-inbox", {}));

    REQUIRE(std::holds_alternative<javelin::jmap::sync::MailboxRefreshSummary>(result));
    CHECK(std::get<javelin::jmap::sync::MailboxRefreshSummary>(result).superseded);

    const auto emailResult = emailRepository.find("account-1", "eml-1");
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::domain::Email>>(emailResult));
    const auto& email = std::get<std::optional<javelin::jmap::domain::Email>>(emailResult);
    REQUIRE(email.has_value());
    CHECK(email->mailboxIds == std::vector<std::string>{"mbx-archive"});

    javelin::jmap::cache::SyncStateRepository states{databaseContext.connection};
    const auto queryState = states.find({
        .accountId = "account-1",
        .objectType = "EmailQuery",
        .queryKey = mailboxQueryKey(),
    });
    REQUIRE(
        std::holds_alternative<std::optional<javelin::jmap::cache::SyncStateRecord>>(queryState));
    CHECK_FALSE(
        std::get<std::optional<javelin::jmap::cache::SyncStateRecord>>(queryState).has_value());
}

TEST_CASE("mailbox refresh executor reapplies pending keyword mutations after a full refresh",
          "[jmap][sync][refresh]")
{
    ApplicationGuard application;
    Q_UNUSED(application);

    auto databaseContext = makeDatabaseContext();
    seedAccount(databaseContext.connection);

    javelin::jmap::sync::EmailMutationJournal emailMutationJournal{databaseContext.connection};
    REQUIRE_FALSE(emailMutationJournal
                      .put({
                          .mutationId = "action-unread",
                          .operationGroupId = std::nullopt,
                          .accountId = "account-1",
                          .status = javelin::jmap::sync::MutationStatus::Pending,
                          .patch =
                              {
                                  .emailId = "eml-1",
                                  .addMailboxIds = {},
                                  .removeMailboxIds = {},
                                  .addKeywords = {},
                                  .removeKeywords = {"$seen"},
                              },
                          .baseMailboxIds = std::nullopt,
                          .baseKeywords = std::nullopt,
                          .baseState = std::nullopt,
                          .acceptedState = std::nullopt,
                          .errorJson = std::nullopt,
                      })
                      .has_value());
    REQUIRE_FALSE(emailMutationJournal
                      .put({
                          .mutationId = "action-confirmed-flagged",
                          .operationGroupId = std::nullopt,
                          .accountId = "account-1",
                          .status = javelin::jmap::sync::MutationStatus::Unknown,
                          .patch =
                              {
                                  .emailId = "eml-1",
                                  .addMailboxIds = {},
                                  .removeMailboxIds = {},
                                  .addKeywords = {"$flagged"},
                                  .removeKeywords = {},
                              },
                          .baseMailboxIds = std::nullopt,
                          .baseKeywords = std::nullopt,
                          .baseState = std::nullopt,
                          .acceptedState = std::nullopt,
                          .errorJson = std::nullopt,
                      })
                      .has_value());

    FakeTransport transport;
    transport
        .queuedResults.push_back(javelin::jmap::
                                     api::
                                         HttpResponse{
                                             .statusCode = 200,
                                             .body =
                                                 QByteArray::fromStdString(
                                                     serializeResponseEnvelope(
                                                         {
                                                             .methodResponses =
                                                                 {
                                                                     javelin::jmap::api::
                                                                         MethodInvocation{
                                                                             .name = "Email/query",
                                                                             .arguments =
                                                                                 R"({"accountId":"account-1","queryState":"query-state-1","canCalculateChanges":true,"position":0,"ids":["eml-1"],"total":1})",
                                                                             .callId =
                                                                                 "mailbox-query:"
                                                                                 "mbx-inbox",
                                                                         },
                                                                     javelin::
                                                                         jmap::api::MethodInvocation{
                                                                             .name = "Email/get",
                                                                             .arguments =
                                                                                 emailGetArguments("email-state-1",
                                                                                                   javelin::tests::loadFixture("jmap/entities/email.json")),
                                                                             .callId = "thread-ids-"
                                                                                       "get:mbx-"
                                                                                       "inbox",
                                                                         },
                                                                     javelin::jmap::
                                                                         api::MethodInvocation{
                                                                             .name = "Thread/"
                                                                                     "get",
                                                                             .arguments =
                                                                                 R"({"accountId":"account-1","state":"thread-state-1","list":[{"id":"thr-123","emailIds":["eml-1"]}],"notFound":[]})",
                                                                             .callId =
                                                                                 "threads-get",
                                                                         },
                                                                     javelin::jmap::
                                                                         api::MethodInvocation{
                                                                             .name = "Email/"
                                                                                     "get",
                                                                             .arguments = emailGetArguments("email-state-1",
                                                                                                            javelin::
                                                                                                                tests::loadFixture(
                                                                                                                    "jmap/entities/email.json")),
                                                                             .callId = "mailbox-"
                                                                                       "emails-get",
                                                                         },
                                                                 },
                                                             .createdIds = std::nullopt,
                                                             .sessionState = "session-state-1",
                                                         })),
                                         });

    javelin::jmap::api::MethodCaller methodCaller{transport};
    javelin::jmap::sync::MailboxRefreshExecutor executor{databaseContext.connection, methodCaller,
                                                         makeRequestContext()};
    const auto result =
        QCoro::waitFor(executor.refreshCollapsedMailbox("account-1", "mbx-inbox", {}));

    REQUIRE(std::holds_alternative<javelin::jmap::sync::MailboxRefreshSummary>(result));

    javelin::jmap::cache::EmailRepository emailRepository{databaseContext.connection};
    const auto emailResult = emailRepository.find("account-1", "eml-1");
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::domain::Email>>(emailResult));
    const auto& email = std::get<std::optional<javelin::jmap::domain::Email>>(emailResult);
    REQUIRE(email.has_value());
    CHECK(std::find(email->keywords.cbegin(), email->keywords.cend(), std::string{"$seen"}) ==
          email->keywords.cend());
    const auto remaining = emailMutationJournal.listForEmail("account-1", "eml-1");
    REQUIRE(
        std::holds_alternative<std::vector<javelin::jmap::sync::EmailMutationRecord>>(remaining));
    const auto& remainingRecords =
        std::get<std::vector<javelin::jmap::sync::EmailMutationRecord>>(remaining);
    REQUIRE(remainingRecords.size() == 1);
    CHECK(remainingRecords.front().mutationId == "action-unread");
}

TEST_CASE("mailbox query refresh does not own account Email deltas",
          "[jmap][sync][refresh][state-ownership]")
{
    ApplicationGuard application;
    Q_UNUSED(application);

    auto databaseContext = makeDatabaseContext();
    seedAccount(databaseContext.connection);

    javelin::jmap::cache::EmailRepository emailRepository{databaseContext.connection};
    const auto parsedEmail =
        javelin::jmap::domain::parseEmail(javelin::tests::loadFixture("jmap/entities/email.json"));
    REQUIRE(parsedEmail.ok());
    REQUIRE(parsedEmail.value.has_value());
    REQUIRE_FALSE(emailRepository.replaceAll("account-1", {*parsedEmail.value}).has_value());

    javelin::jmap::cache::SyncStateRepository syncStateRepository{databaseContext.connection};
    REQUIRE_FALSE(syncStateRepository
                      .upsert({.accountId = "account-1",
                               .objectType = "EmailQuery",
                               .queryKey = mailboxQueryKey()},
                              "query-state-1")
                      .has_value());
    REQUIRE_FALSE(syncStateRepository
                      .upsert({.accountId = "account-1", .objectType = "Email", .queryKey = {}},
                              "email-state-1")
                      .has_value());
    seedCanonicalWindow(databaseContext.connection);

    FakeTransport transport;
    transport.queuedResults
        .push_back(
            javelin::jmap::api::HttpResponse{
                .statusCode = 200,
                .body =
                    QByteArray::fromStdString(
                        serializeResponseEnvelope(
                            {
                                .methodResponses =
                                    {
                                        javelin::jmap::api::MethodInvocation{
                                            .name = "Email/queryChanges",
                                            .arguments =
                                                R"({"accountId":"account-1","oldQueryState":"query-state-1","newQueryState":"query-state-2","added":[],"removed":[],"hasMoreChanges":false,"total":1})",
                                            .callId = "mailbox-query-changes:mbx-inbox",
                                        },
                                    },
                                .createdIds = std::nullopt,
                                .sessionState = "session-state-2",
                            })),
            });

    javelin::jmap::api::MethodCaller methodCaller{transport};
    javelin::jmap::sync::MailboxRefreshExecutor executor{databaseContext.connection, methodCaller,
                                                         makeRequestContext()};
    const auto result =
        QCoro::waitFor(executor.refreshCollapsedMailbox("account-1", "mbx-inbox", {}));

    REQUIRE(std::holds_alternative<javelin::jmap::sync::MailboxRefreshSummary>(result));
    const auto& summary = std::get<javelin::jmap::sync::MailboxRefreshSummary>(result);
    CHECK(summary.representativeCount == 1);
    REQUIRE(summary.canonicalWindow.has_value());
    CHECK(summary.canonicalWindow->total == std::optional<std::size_t>{1});
    CHECK(summary.usedIncrementalRefresh);
    CHECK(summary.insertedEmailIds.empty());
    CHECK(summary.removedEmailIds.empty());
    REQUIRE(transport.requests.size() == 1);
    CHECK(transport.requests.front().body.contains("\"calculateTotal\":true"));
    CHECK(transport.requests.front().body.contains("\"Email/queryChanges\""));
    CHECK_FALSE(transport.requests.front().body.contains("\"Email/changes\""));

    javelin::jmap::cache::MailboxWindowRepository windows{databaseContext.connection};
    const auto windowResult = windows.find("account-1", mailboxQueryKey(), 0, 100);
    const auto& window =
        std::get<std::optional<javelin::jmap::cache::MailboxWindowRecord>>(windowResult);
    REQUIRE(window.has_value());
    CHECK(window->total == std::optional<std::size_t>{1});

    const auto updatedEmailResult = emailRepository.find("account-1", "eml-1");
    REQUIRE(
        std::holds_alternative<std::optional<javelin::jmap::domain::Email>>(updatedEmailResult));
    REQUIRE(std::get<std::optional<javelin::jmap::domain::Email>>(updatedEmailResult).has_value());
    CHECK(std::get<std::optional<javelin::jmap::domain::Email>>(updatedEmailResult)->subject ==
          std::optional<std::string>{"Quarterly update"});

    const auto emailState =
        syncStateRepository.find({.accountId = "account-1", .objectType = "Email", .queryKey = {}});
    REQUIRE(
        std::holds_alternative<std::optional<javelin::jmap::cache::SyncStateRecord>>(emailState));
    REQUIRE(std::get<std::optional<javelin::jmap::cache::SyncStateRecord>>(emailState).has_value());
    CHECK(std::get<std::optional<javelin::jmap::cache::SyncStateRecord>>(emailState)->stateToken ==
          "email-state-1");
}

TEST_CASE("mailbox query tooManyChanges falls back without advancing Email state",
          "[jmap][sync][refresh][state-ownership][recovery]")
{
    ApplicationGuard application;
    Q_UNUSED(application);

    auto databaseContext = makeDatabaseContext();
    seedAccount(databaseContext.connection);

    javelin::jmap::cache::SyncStateRepository syncStateRepository{databaseContext.connection};
    REQUIRE_FALSE(syncStateRepository
                      .upsert({.accountId = "account-1",
                               .objectType = "EmailQuery",
                               .queryKey = mailboxQueryKey()},
                              "query-state-1")
                      .has_value());
    REQUIRE_FALSE(syncStateRepository
                      .upsert({.accountId = "account-1", .objectType = "Email", .queryKey = {}},
                              "email-state-1")
                      .has_value());
    seedCanonicalWindow(databaseContext.connection);

    FakeTransport transport;
    transport.queuedResults.push_back(javelin::jmap::api::HttpResponse{
        .statusCode = 200,
        .body = QByteArray::fromStdString(serializeResponseEnvelope({
            .methodResponses =
                {
                    {
                        .name = "error",
                        .arguments =
                            R"({"type":"tooManyChanges","description":"query delta too large"})",
                        .callId = "mailbox-query-changes:mbx-inbox",
                    },
                },
            .createdIds = std::nullopt,
            .sessionState = "session-state-2",
        })),
    });
    transport.queuedResults.push_back(javelin::jmap::api::HttpResponse{
        .statusCode = 200,
        .body = QByteArray::fromStdString(serializeResponseEnvelope({
            .methodResponses =
                {
                    {
                        .name = "Email/query",
                        .arguments =
                            R"({"accountId":"account-1","queryState":"query-state-2","canCalculateChanges":true,"position":0,"ids":[],"total":0})",
                        .callId = "mailbox-query:mbx-inbox",
                    },
                    {
                        .name = "Email/get",
                        .arguments =
                            R"({"accountId":"account-1","state":"email-state-2","list":[],"notFound":[]})",
                        .callId = "thread-ids-get:mbx-inbox",
                    },
                },
            .createdIds = std::nullopt,
            .sessionState = "session-state-2",
        })),
    });

    javelin::jmap::api::MethodCaller methodCaller{transport};
    javelin::jmap::sync::MailboxRefreshExecutor executor{databaseContext.connection, methodCaller,
                                                         makeRequestContext()};
    const auto result =
        QCoro::waitFor(executor.refreshCollapsedMailbox("account-1", "mbx-inbox", {}));

    REQUIRE(std::holds_alternative<javelin::jmap::sync::MailboxRefreshSummary>(result));
    const auto& summary = std::get<javelin::jmap::sync::MailboxRefreshSummary>(result);
    CHECK_FALSE(summary.usedIncrementalRefresh);
    CHECK(summary.representativeCount == 0);
    REQUIRE(transport.requests.size() == 2);
    CHECK(transport.requests.front().body.contains("\"Email/queryChanges\""));
    CHECK(transport.requests.back().body.contains("\"Email/query\""));

    const auto emailState =
        syncStateRepository.find({.accountId = "account-1", .objectType = "Email", .queryKey = {}});
    REQUIRE(
        std::holds_alternative<std::optional<javelin::jmap::cache::SyncStateRecord>>(emailState));
    REQUIRE(std::get<std::optional<javelin::jmap::cache::SyncStateRecord>>(emailState).has_value());
    CHECK(std::get<std::optional<javelin::jmap::cache::SyncStateRecord>>(emailState)->stateToken ==
          "email-state-1");

    javelin::jmap::cache::MailboxWindowRepository windows{databaseContext.connection};
    const auto windowResult = windows.find("account-1", mailboxQueryKey(), 0, 100);
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::cache::MailboxWindowRecord>>(
        windowResult));
    const auto& window =
        std::get<std::optional<javelin::jmap::cache::MailboxWindowRecord>>(windowResult);
    REQUIRE(window.has_value());
    CHECK(window->queryState == "query-state-2");
    CHECK(window->emailIds.empty());
}

TEST_CASE("mailbox query rebuild cannot manufacture notifications from historical unread mail",
          "[jmap][sync][refresh][notification][historical]")
{
    ApplicationGuard application;
    Q_UNUSED(application);

    auto databaseContext = makeDatabaseContext();
    seedAccount(databaseContext.connection);

    javelin::jmap::cache::SyncStateRepository syncStateRepository{databaseContext.connection};
    REQUIRE_FALSE(syncStateRepository
                      .upsert({.accountId = "account-1",
                               .objectType = "EmailQuery",
                               .queryKey = mailboxQueryKey()},
                              "query-state-1")
                      .has_value());
    REQUIRE_FALSE(syncStateRepository
                      .upsert({.accountId = "account-1", .objectType = "Email", .queryKey = {}},
                              "email-state-1")
                      .has_value());
    seedCanonicalWindow(databaseContext.connection, {});
    javelin::jmap::cache::NotificationRepository notifications{databaseContext.connection};
    REQUIRE_FALSE(notifications.replaceActiveMailboxes("account-1", {"mbx-inbox"}).has_value());

    FakeTransport transport;
    transport.queuedResults.push_back(javelin::jmap::api::HttpResponse{
        .statusCode = 200,
        .body = QByteArray::fromStdString(serializeResponseEnvelope({
            .methodResponses =
                {
                    {
                        .name = "error",
                        .arguments =
                            R"({"type":"cannotCalculateChanges","description":"query delta unavailable"})",
                        .callId = "mailbox-query-changes:mbx-inbox",
                    },
                },
            .createdIds = std::nullopt,
            .sessionState = "session-state-2",
        })),
    });
    transport.queuedResults.push_back(javelin::jmap::api::HttpResponse{
        .statusCode = 200,
        .body = QByteArray::fromStdString(serializeResponseEnvelope({
            .methodResponses =
                {
                    {
                        .name = "Email/query",
                        .arguments =
                            R"({"accountId":"account-1","queryState":"query-state-2","canCalculateChanges":true,"position":0,"ids":["eml-2"],"total":1})",
                        .callId = "mailbox-query:mbx-inbox",
                    },
                    {
                        .name = "Email/get",
                        .arguments =
                            emailGetArguments("email-state-1", newRepresentativeEmailFixture()),
                        .callId = "thread-ids-get:mbx-inbox",
                    },
                },
            .createdIds = std::nullopt,
            .sessionState = "session-state-2",
        })),
    });

    javelin::jmap::api::MethodCaller methodCaller{transport};
    javelin::jmap::sync::MailboxRefreshExecutor executor{databaseContext.connection, methodCaller,
                                                         makeRequestContext()};
    const auto result =
        QCoro::waitFor(executor.refreshCollapsedMailbox("account-1", "mbx-inbox", {}));

    REQUIRE(std::holds_alternative<javelin::jmap::sync::MailboxRefreshSummary>(result));
    const auto& summary = std::get<javelin::jmap::sync::MailboxRefreshSummary>(result);
    CHECK_FALSE(summary.usedIncrementalRefresh);
    CHECK(summary.representativeCount == 1);
    const auto pending = notifications.listPendingEvents("account-1");
    REQUIRE(std::holds_alternative<std::vector<javelin::jmap::cache::MailNotificationPendingEvent>>(
        pending));
    CHECK(
        std::get<std::vector<javelin::jmap::cache::MailNotificationPendingEvent>>(pending).empty());

    QSqlQuery consumed{databaseContext.connection.database()};
    REQUIRE(consumed.exec(QStringLiteral(
        "SELECT COUNT(*) FROM mail_notification_state WHERE account_id='account-1'")));
    REQUIRE(consumed.next());
    CHECK(consumed.value(0).toInt() == 0);
}

TEST_CASE("mailbox query refresh fetches missing query additions without advancing Email state",
          "[jmap][sync][refresh][state-ownership]")
{
    ApplicationGuard application;
    Q_UNUSED(application);

    auto databaseContext = makeDatabaseContext();
    seedAccount(databaseContext.connection);

    auto existingEmail = loadEmailFixture();
    javelin::jmap::cache::EmailRepository emailRepository{databaseContext.connection};
    REQUIRE_FALSE(emailRepository.replaceAll("account-1", {existingEmail}).has_value());

    javelin::jmap::cache::SyncStateRepository syncStateRepository{databaseContext.connection};
    REQUIRE_FALSE(syncStateRepository
                      .upsert({.accountId = "account-1",
                               .objectType = "EmailQuery",
                               .queryKey = mailboxQueryKey()},
                              "query-state-1")
                      .has_value());
    REQUIRE_FALSE(syncStateRepository
                      .upsert({.accountId = "account-1", .objectType = "Email", .queryKey = {}},
                              "email-state-1")
                      .has_value());
    seedCanonicalWindow(databaseContext.connection);

    FakeTransport transport;
    transport.queuedResults.push_back(javelin::jmap::api::HttpResponse{
        .statusCode = 200,
        .body = QByteArray::fromStdString(serializeResponseEnvelope({
            .methodResponses =
                {
                    {
                        .name = "Email/queryChanges",
                        .arguments =
                            R"({"accountId":"account-1","oldQueryState":"query-state-1","newQueryState":"query-state-2","added":[{"id":"eml-2","index":0}],"removed":[],"hasMoreChanges":false,"total":2})",
                        .callId = "mailbox-query-changes:mbx-inbox",
                    },
                },
            .createdIds = std::nullopt,
            .sessionState = "session-state-2",
        })),
    });
    transport.queuedResults.push_back(javelin::jmap::api::HttpResponse{
        .statusCode = 200,
        .body = QByteArray::fromStdString(serializeResponseEnvelope({
            .methodResponses =
                {
                    {
                        .name = "Email/get",
                        .arguments =
                            emailGetArguments("email-state-2", newRepresentativeEmailFixture()),
                        .callId = "updated-emails-get:0",
                    },
                },
            .createdIds = std::nullopt,
            .sessionState = "session-state-2",
        })),
    });

    javelin::jmap::api::MethodCaller methodCaller{transport};
    javelin::jmap::sync::MailboxRefreshExecutor executor{databaseContext.connection, methodCaller,
                                                         makeRequestContext()};
    const auto result =
        QCoro::waitFor(executor.refreshCollapsedMailbox("account-1", "mbx-inbox", {}));

    REQUIRE(std::holds_alternative<javelin::jmap::sync::MailboxRefreshSummary>(result));
    const auto& summary = std::get<javelin::jmap::sync::MailboxRefreshSummary>(result);
    CHECK(summary.usedIncrementalRefresh);
    CHECK(summary.insertedEmailIds == std::vector<std::string>{"eml-2"});
    CHECK(summary.removedEmailIds.empty());
    REQUIRE(transport.requests.size() == 2);
    CHECK(transport.requests.front().body.contains("\"Email/queryChanges\""));
    CHECK_FALSE(transport.requests.front().body.contains("\"Email/changes\""));
    CHECK(transport.requests.back().body.contains("\"Email/get\""));
    CHECK(transport.requests.back().body.contains("eml-2"));

    const auto emailResult = emailRepository.find("account-1", "eml-2");
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::domain::Email>>(emailResult));
    REQUIRE(std::get<std::optional<javelin::jmap::domain::Email>>(emailResult).has_value());

    const auto emailState =
        syncStateRepository.find({.accountId = "account-1", .objectType = "Email", .queryKey = {}});
    REQUIRE(
        std::holds_alternative<std::optional<javelin::jmap::cache::SyncStateRecord>>(emailState));
    REQUIRE(std::get<std::optional<javelin::jmap::cache::SyncStateRecord>>(emailState).has_value());
    CHECK(std::get<std::optional<javelin::jmap::cache::SyncStateRecord>>(emailState)->stateToken ==
          "email-state-1");
}

TEST_CASE("mailbox refresh executor reuses an account Email state refreshed by an earlier mailbox",
          "[jmap][sync][refresh]")
{
    ApplicationGuard application;
    Q_UNUSED(application);

    auto databaseContext = makeDatabaseContext();
    seedAccount(databaseContext.connection);

    javelin::jmap::cache::SyncStateRepository syncStateRepository{databaseContext.connection};
    REQUIRE_FALSE(syncStateRepository
                      .upsert({.accountId = "account-1",
                               .objectType = "EmailQuery",
                               .queryKey = mailboxQueryKey()},
                              "query-state-1")
                      .has_value());
    REQUIRE_FALSE(syncStateRepository
                      .upsert({.accountId = "account-1", .objectType = "Email", .queryKey = {}},
                              "email-state-2")
                      .has_value());
    seedCanonicalWindow(databaseContext.connection);

    FakeTransport transport;
    transport.queuedResults
        .push_back(
            javelin::jmap::api::HttpResponse{
                .statusCode = 200,
                .body =
                    QByteArray::fromStdString(
                        serializeResponseEnvelope(
                            {
                                .methodResponses =
                                    {
                                        javelin::jmap::api::MethodInvocation{
                                            .name = "Email/queryChanges",
                                            .arguments =
                                                R"({"accountId":"account-1","oldQueryState":"query-state-1","newQueryState":"query-state-2","added":[],"removed":[],"hasMoreChanges":false,"total":1})",
                                            .callId = "mailbox-query-changes:mbx-inbox",
                                        },
                                    },
                                .createdIds = std::nullopt,
                                .sessionState = "session-state-2",
                            })),
            });

    javelin::jmap::api::MethodCaller methodCaller{transport};
    javelin::jmap::sync::MailboxRefreshExecutor executor{databaseContext.connection, methodCaller,
                                                         makeRequestContext()};
    const auto result =
        QCoro::waitFor(executor.refreshCollapsedMailbox("account-1", "mbx-inbox", {}, false));

    REQUIRE(std::holds_alternative<javelin::jmap::sync::MailboxRefreshSummary>(result));
    const auto& summary = std::get<javelin::jmap::sync::MailboxRefreshSummary>(result);
    CHECK(summary.usedIncrementalRefresh);
    CHECK(summary.representativeCount == 1);
    REQUIRE(transport.requests.size() == 1);
    CHECK(transport.requests.front().body.contains("\"Email/queryChanges\""));
    CHECK_FALSE(transport.requests.front().body.contains("\"Email/changes\""));

    const auto emailState =
        syncStateRepository.find({.accountId = "account-1", .objectType = "Email", .queryKey = {}});
    REQUIRE(
        std::holds_alternative<std::optional<javelin::jmap::cache::SyncStateRecord>>(emailState));
    REQUIRE(std::get<std::optional<javelin::jmap::cache::SyncStateRecord>>(emailState).has_value());
    CHECK(std::get<std::optional<javelin::jmap::cache::SyncStateRecord>>(emailState)->stateToken ==
          "email-state-2");

    javelin::jmap::cache::MailboxWindowRepository windows{databaseContext.connection};
    const auto windowResult = windows.find("account-1", mailboxQueryKey(), 0, 100);
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::cache::MailboxWindowRecord>>(
        windowResult));
    const auto& window =
        std::get<std::optional<javelin::jmap::cache::MailboxWindowRecord>>(windowResult);
    REQUIRE(window.has_value());
    CHECK(window->queryState == "query-state-2");
    CHECK(window->emailIds == std::vector<std::string>{"eml-1"});
}

TEST_CASE("sequential watched mailbox refreshes never advance account Email state",
          "[jmap][sync][refresh][state-ownership]")
{
    ApplicationGuard application;
    Q_UNUSED(application);

    auto databaseContext = makeDatabaseContext();
    seedAccount(databaseContext.connection);

    const auto parsedShared = javelin::jmap::domain::parseEmail(sharedMailboxEmailFixture());
    REQUIRE(parsedShared.ok());
    REQUIRE(parsedShared.value.has_value());
    javelin::jmap::cache::EmailRepository emails{databaseContext.connection};
    REQUIRE_FALSE(emails.replaceAll("account-1", {*parsedShared.value}).has_value());

    const auto archiveQueryKey = javelin::jmap::sync::mailboxQueryKey({
        .mailboxId = "mbx-archive",
        .sortProperty = "receivedAt",
        .isAscending = false,
        .collapseThreads = true,
    });
    javelin::jmap::cache::SyncStateRepository states{databaseContext.connection};
    REQUIRE_FALSE(states
                      .upsert({.accountId = "account-1",
                               .objectType = "EmailQuery",
                               .queryKey = mailboxQueryKey()},
                              "inbox-query-1")
                      .has_value());
    REQUIRE_FALSE(
        states
            .upsert(
                {.accountId = "account-1", .objectType = "EmailQuery", .queryKey = archiveQueryKey},
                "archive-query-1")
            .has_value());
    REQUIRE_FALSE(states
                      .upsert({.accountId = "account-1", .objectType = "Email", .queryKey = {}},
                              "email-state-2")
                      .has_value());

    javelin::jmap::cache::MailboxWindowRepository windows{databaseContext.connection};
    REQUIRE_FALSE(windows
                      .replace({.accountId = "account-1",
                                .mailboxId = "mbx-inbox",
                                .queryKey = mailboxQueryKey(),
                                .requestedOffset = 0,
                                .requestedLimit = 100,
                                .position = 0,
                                .returnedLimit = 1,
                                .total = 1,
                                .queryState = "inbox-query-1",
                                .emailIds = {"eml-1"}})
                      .has_value());
    REQUIRE_FALSE(windows
                      .replace({.accountId = "account-1",
                                .mailboxId = "mbx-archive",
                                .queryKey = archiveQueryKey,
                                .requestedOffset = 0,
                                .requestedLimit = 100,
                                .position = 0,
                                .returnedLimit = 1,
                                .total = 1,
                                .queryState = "archive-query-1",
                                .emailIds = {"eml-1"}})
                      .has_value());

    FakeTransport transport;
    for (const auto& [mailboxId, oldState, newState] :
         {std::tuple{std::string{"mbx-inbox"}, std::string{"inbox-query-1"},
                     std::string{"inbox-query-2"}},
          std::tuple{std::string{"mbx-archive"}, std::string{"archive-query-1"},
                     std::string{"archive-query-2"}}})
    {
        transport.queuedResults.push_back(javelin::jmap::api::HttpResponse{
            .statusCode = 200,
            .body = QByteArray::fromStdString(serializeResponseEnvelope({
                .methodResponses =
                    {{.name = "Email/queryChanges",
                      .arguments = std::string{R"({"accountId":"account-1","oldQueryState":")"} +
                                   oldState + R"(","newQueryState":")" + newState +
                                   R"(","added":[],"removed":[],"hasMoreChanges":false,"total":1})",
                      .callId = "mailbox-query-changes:" + mailboxId}},
                .createdIds = std::nullopt,
                .sessionState = "session-state-2",
            }))});
    }

    javelin::jmap::api::MethodCaller caller{transport};
    javelin::jmap::sync::MailboxRefreshExecutor executor{databaseContext.connection, caller,
                                                         makeRequestContext()};
    for (const auto& mailboxId : {std::string{"mbx-inbox"}, std::string{"mbx-archive"}})
    {
        const auto result =
            QCoro::waitFor(executor.refreshCollapsedMailbox("account-1", mailboxId, {}, false));
        REQUIRE(std::holds_alternative<javelin::jmap::sync::MailboxRefreshSummary>(result));
        CHECK(std::get<javelin::jmap::sync::MailboxRefreshSummary>(result).usedIncrementalRefresh);
        const auto emailState =
            states.find({.accountId = "account-1", .objectType = "Email", .queryKey = {}});
        REQUIRE(std::holds_alternative<std::optional<javelin::jmap::cache::SyncStateRecord>>(
            emailState));
        REQUIRE(
            std::get<std::optional<javelin::jmap::cache::SyncStateRecord>>(emailState).has_value());
        CHECK(std::get<std::optional<javelin::jmap::cache::SyncStateRecord>>(emailState)
                  ->stateToken == "email-state-2");
    }

    REQUIRE(transport.requests.size() == 2);
    CHECK_FALSE(transport.requests[0].body.contains("\"Email/changes\""));
    CHECK_FALSE(transport.requests[1].body.contains("\"Email/changes\""));
}

TEST_CASE(
    "mailbox refresh executor completes a paged query delta with a full query in the same refresh",
    "[jmap][sync][refresh]")
{
    ApplicationGuard application;
    Q_UNUSED(application);

    auto databaseContext = makeDatabaseContext();
    seedAccount(databaseContext.connection);

    auto originalEmail = loadEmailFixture();
    originalEmail.id = "eml-1";
    originalEmail.mailboxIds = {"mbx-inbox"};
    auto removedEmail = originalEmail;
    removedEmail.id = "eml-removed";
    removedEmail.threadId = "thr-removed";
    javelin::jmap::cache::EmailRepository emailRepository{databaseContext.connection};
    REQUIRE_FALSE(
        emailRepository.replaceAll("account-1", {originalEmail, removedEmail}).has_value());

    javelin::jmap::cache::SyncStateRepository syncStateRepository{databaseContext.connection};
    REQUIRE_FALSE(syncStateRepository
                      .upsert({.accountId = "account-1",
                               .objectType = "EmailQuery",
                               .queryKey = mailboxQueryKey()},
                              "query-state-1")
                      .has_value());
    REQUIRE_FALSE(syncStateRepository
                      .upsert({.accountId = "account-1", .objectType = "Email", .queryKey = {}},
                              "email-state-1")
                      .has_value());
    seedCanonicalWindow(databaseContext.connection, {"eml-1", "eml-removed"});

    FakeTransport transport;
    transport.queuedResults
        .push_back(
            javelin::jmap::api::HttpResponse{
                .statusCode = 200,
                .body =
                    QByteArray::fromStdString(
                        serializeResponseEnvelope(
                            {
                                .methodResponses =
                                    {
                                        javelin::jmap::api::MethodInvocation{
                                            .name = "Email/queryChanges",
                                            .arguments =
                                                R"({"accountId":"account-1","oldQueryState":"query-state-1","newQueryState":"query-state-2","added":[{"id":"eml-new","index":0}],"removed":["eml-removed"],"hasMoreChanges":true,"total":500})",
                                            .callId = "mailbox-query-changes:mbx-inbox",
                                        },
                                    },
                                .createdIds = std::nullopt,
                                .sessionState = "session-state-2",
                            })),
            });
    transport
        .queuedResults.push_back(javelin::jmap::
                                     api::
                                         HttpResponse{
                                             .statusCode = 200,
                                             .body =
                                                 QByteArray::fromStdString(
                                                     serializeResponseEnvelope(
                                                         {
                                                             .methodResponses =
                                                                 {
                                                                     javelin::jmap::api::
                                                                         MethodInvocation{
                                                                             .name = "Email/query",
                                                                             .arguments =
                                                                                 R"({"accountId":"account-1","queryState":"query-state-2","canCalculateChanges":true,"position":0,"ids":["eml-1"],"total":500})",
                                                                             .callId =
                                                                                 "mailbox-query:"
                                                                                 "mbx-inbox",
                                                                         },
                                                                     javelin::
                                                                         jmap::api::MethodInvocation{
                                                                             .name = "Email/get",
                                                                             .arguments =
                                                                                 emailGetArguments("email-state-2",
                                                                                                   javelin::tests::loadFixture("jmap/entities/email.json")),
                                                                             .callId = "thread-ids-"
                                                                                       "get:mbx-"
                                                                                       "inbox",
                                                                         },
                                                                     javelin::jmap::
                                                                         api::MethodInvocation{
                                                                             .name = "Thread/"
                                                                                     "get",
                                                                             .arguments =
                                                                                 R"({"accountId":"account-1","state":"thread-state-2","list":[{"id":"thr-123","emailIds":["eml-1"]}],"notFound":[]})",
                                                                             .callId =
                                                                                 "threads-get",
                                                                         },
                                                                     javelin::jmap::
                                                                         api::MethodInvocation{
                                                                             .name = "Email/"
                                                                                     "get",
                                                                             .arguments = emailGetArguments("email-state-2",
                                                                                                            javelin::
                                                                                                                tests::loadFixture(
                                                                                                                    "jmap/entities/email.json")),
                                                                             .callId = "mailbox-"
                                                                                       "emails-get",
                                                                         },
                                                                 },
                                                             .createdIds = std::nullopt,
                                                             .sessionState = "session-state-2",
                                                         })),
                                         });

    javelin::jmap::api::MethodCaller methodCaller{transport};
    javelin::jmap::sync::MailboxRefreshExecutor executor{databaseContext.connection, methodCaller,
                                                         makeRequestContext()};
    const auto result =
        QCoro::waitFor(executor.refreshCollapsedMailbox("account-1", "mbx-inbox", {}));
    REQUIRE(std::holds_alternative<javelin::jmap::sync::MailboxRefreshSummary>(result));
    const auto& summary = std::get<javelin::jmap::sync::MailboxRefreshSummary>(result);
    CHECK_FALSE(summary.usedIncrementalRefresh);
    CHECK(summary.canonicalWindowMaterialized);
    CHECK(summary.representativeCount == 1);
    CHECK(summary.insertedEmailIds.empty());
    REQUIRE(summary.canonicalWindow.has_value());
    CHECK(summary.canonicalWindow->queryState == "query-state-2");
    REQUIRE(transport.requests.size() == 2);
    CHECK(transport.requests[0].body.contains("\"Email/queryChanges\""));
    CHECK(transport.requests[1].body.contains("\"Email/query\""));
    const auto removedResult = emailRepository.find("account-1", "eml-removed");
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::domain::Email>>(removedResult));
    CHECK(std::get<std::optional<javelin::jmap::domain::Email>>(removedResult).has_value());

    const auto emailState =
        syncStateRepository.find({.accountId = "account-1", .objectType = "Email", .queryKey = {}});
    REQUIRE(
        std::holds_alternative<std::optional<javelin::jmap::cache::SyncStateRecord>>(emailState));
    REQUIRE(std::get<std::optional<javelin::jmap::cache::SyncStateRecord>>(emailState).has_value());
    CHECK(std::get<std::optional<javelin::jmap::cache::SyncStateRecord>>(emailState)->stateToken ==
          "email-state-1");
}

TEST_CASE("mailbox refresh executor derives inserted email ids from full fetch fallback",
          "[jmap][sync][refresh]")
{
    ApplicationGuard application;
    Q_UNUSED(application);

    auto databaseContext = makeDatabaseContext();
    seedAccount(databaseContext.connection);

    auto originalEmail = loadEmailFixture();
    originalEmail.id = "eml-1";
    originalEmail.threadId = "thr-123";
    originalEmail.mailboxIds = {"mbx-inbox"};

    javelin::jmap::cache::EmailRepository emailRepository{databaseContext.connection};
    REQUIRE_FALSE(emailRepository.replaceAll("account-1", {originalEmail}).has_value());

    javelin::jmap::cache::SyncStateRepository syncStateRepository{databaseContext.connection};
    REQUIRE_FALSE(syncStateRepository
                      .upsert({.accountId = "account-1",
                               .objectType = "EmailQuery",
                               .queryKey = mailboxQueryKey()},
                              "query-state-1")
                      .has_value());
    REQUIRE_FALSE(syncStateRepository
                      .upsert({.accountId = "account-1", .objectType = "Email", .queryKey = {}},
                              "email-state-1")
                      .has_value());
    seedCanonicalWindow(databaseContext.connection, {"eml-1"});

    FakeTransport transport;
    transport.queuedResults
        .push_back(
            javelin::jmap::api::HttpResponse{
                .statusCode = 200,
                .body =
                    QByteArray::fromStdString(
                        serializeResponseEnvelope(
                            {
                                .methodResponses =
                                    {
                                        javelin::jmap::api::MethodInvocation{
                                            .name = "error",
                                            .arguments =
                                                R"({"type":"cannotCalculateChanges","description":"delta unavailable"})",
                                            .callId = "mailbox-query-changes:mbx-inbox",
                                        },
                                    },
                                .createdIds = std::nullopt,
                                .sessionState = "session-state-2",
                            })),
            });
    transport.queuedResults
        .push_back(javelin::jmap::api::
                       HttpResponse{
                           .statusCode = 200,
                           .body =
                               QByteArray::fromStdString(
                                   serializeResponseEnvelope(
                                       {
                                           .methodResponses =
                                               {
                                                   javelin::jmap::api::MethodInvocation{
                                                       .name = "Email/query",
                                                       .arguments =
                                                           R"({"accountId":"account-1","queryState":"query-state-2","canCalculateChanges":true,"position":0,"ids":["eml-2"],"total":1})",
                                                       .callId = "mailbox-query:mbx-inbox",
                                                   },
                                                   javelin::
                                                       jmap::api::MethodInvocation{
                                                           .name = "Email"
                                                                   "/get",
                                                           .arguments =
                                                               emailGetArguments("email"
                                                                                 "-stat"
                                                                                 "e-2",
                                                                                 {newRepresentativeEmailFixture()}),
                                                           .callId = "thread-ids-get:mbx-inbox",
                                                       },
                                                   javelin::
                                                       jmap::
                                                           api::MethodInvocation{
                                                               .name = "Thread/get",
                                                               .arguments =
                                                                   R"({"accountId":"account-1","state":"thread-state-2","list":[{"id":"thr-123","emailIds":["eml-2","eml-1"]}],"notFound":[]})",
                                                               .callId = "threads-get",
                                                           },
                                                   javelin::
                                                       jmap::
                                                           api::MethodInvocation{
                                                               .name = "Email"
                                                                       "/get",
                                                               .arguments =
                                                                   emailGetArguments("email"
                                                                                     "-stat"
                                                                                     "e-2",
                                                                                     {javelin::
                                                                                          tests::loadFixture("jmap/entities/email.json"),
                                                                                      newRepresentativeEmailFixture()}),
                                                               .callId = "mailbox-"
                                                                         "emails-"
                                                                         "get",
                                                           },
                                               },
                                           .createdIds = std::nullopt,
                                           .sessionState = "session-state-2",
                                       })),
                       });

    javelin::jmap::api::MethodCaller methodCaller{transport};
    javelin::jmap::sync::MailboxRefreshExecutor executor{databaseContext.connection, methodCaller,
                                                         makeRequestContext()};
    const auto result =
        QCoro::waitFor(executor.refreshCollapsedMailbox("account-1", "mbx-inbox", {}));

    REQUIRE(std::holds_alternative<javelin::jmap::sync::MailboxRefreshSummary>(result));
    const auto& summary = std::get<javelin::jmap::sync::MailboxRefreshSummary>(result);
    CHECK_FALSE(summary.usedIncrementalRefresh);
    CHECK(summary.insertedEmailIds == std::vector<std::string>{"eml-2"});
    CHECK(summary.removedEmailIds.empty());
}

TEST_CASE("mailbox refresh executor full fallback preserves unrelated account cache rows",
          "[jmap][sync][refresh]")
{
    ApplicationGuard application;
    Q_UNUSED(application);

    auto databaseContext = makeDatabaseContext();
    seedAccount(databaseContext.connection);

    auto inboxEmail = loadEmailFixture();
    inboxEmail.id = "eml-1";
    inboxEmail.threadId = "thr-inbox";
    inboxEmail.mailboxIds = {"mbx-inbox"};

    auto archivedEmail = loadEmailFixture();
    archivedEmail.id = "eml-archive";
    archivedEmail.threadId = "thr-archive";
    archivedEmail.mailboxIds = {"mbx-archive"};

    javelin::jmap::cache::EmailRepository emailRepository{databaseContext.connection};
    REQUIRE_FALSE(emailRepository.replaceAll("account-1", {inboxEmail, archivedEmail}).has_value());

    javelin::jmap::cache::ThreadRepository threadRepository{databaseContext.connection};
    REQUIRE_FALSE(threadRepository
                      .replaceAll("account-1",
                                  {
                                      javelin::jmap::domain::Thread{
                                          .id = "thr-inbox",
                                          .emailIds = {"eml-1"},
                                      },
                                      javelin::jmap::domain::Thread{
                                          .id = "thr-archive",
                                          .emailIds = {"eml-archive"},
                                      },
                                  })
                      .has_value());

    javelin::jmap::cache::SyncStateRepository syncStateRepository{databaseContext.connection};
    REQUIRE_FALSE(syncStateRepository
                      .upsert({.accountId = "account-1",
                               .objectType = "EmailQuery",
                               .queryKey = mailboxQueryKey()},
                              "query-state-1")
                      .has_value());
    REQUIRE_FALSE(syncStateRepository
                      .upsert({.accountId = "account-1", .objectType = "Email", .queryKey = {}},
                              "email-state-1")
                      .has_value());
    seedCanonicalWindow(databaseContext.connection, {"eml-1"});
    const auto archiveQueryKey = javelin::jmap::sync::mailboxQueryKey({
        .mailboxId = "mbx-archive",
        .sortProperty = "receivedAt",
        .isAscending = false,
        .collapseThreads = true,
    });
    javelin::jmap::cache::MailboxWindowRepository windows{databaseContext.connection};
    REQUIRE_FALSE(windows
                      .replace({
                          .accountId = "account-1",
                          .mailboxId = "mbx-archive",
                          .queryKey = archiveQueryKey,
                          .requestedOffset = 0,
                          .requestedLimit = 100,
                          .position = 0,
                          .returnedLimit = 1,
                          .total = 1,
                          .queryState = "archive-query-state-1",
                          .coverage = javelin::jmap::cache::QueryWindowCoverage::Server,
                          .emailIds = {"eml-archive"},
                      })
                      .has_value());

    FakeTransport transport;
    transport.queuedResults
        .push_back(
            javelin::jmap::api::HttpResponse{
                .statusCode = 200,
                .body =
                    QByteArray::fromStdString(
                        serializeResponseEnvelope(
                            {
                                .methodResponses =
                                    {
                                        javelin::jmap::api::MethodInvocation{
                                            .name = "error",
                                            .arguments =
                                                R"({"type":"cannotCalculateChanges","description":"delta unavailable"})",
                                            .callId = "mailbox-query-changes:mbx-inbox",
                                        },
                                    },
                                .createdIds = std::nullopt,
                                .sessionState = "session-state-2",
                            })),
            });
    transport.queuedResults
        .push_back(javelin::jmap::api::
                       HttpResponse{
                           .statusCode = 200,
                           .body =
                               QByteArray::fromStdString(
                                   serializeResponseEnvelope(
                                       {
                                           .methodResponses =
                                               {
                                                   javelin::jmap::api::MethodInvocation{
                                                       .name = "Email/query",
                                                       .arguments =
                                                           R"({"accountId":"account-1","queryState":"query-state-2","canCalculateChanges":true,"position":0,"ids":["eml-2"],"total":1})",
                                                       .callId = "mailbox-query:mbx-inbox",
                                                   },
                                                   javelin::
                                                       jmap::api::MethodInvocation{
                                                           .name = "Email/get",
                                                           .arguments =
                                                               emailGetArguments("email-state-2",
                                                                                 {newRepresentativeEmailFixture()}),
                                                           .callId = "thread-ids-get:mbx-inbox",
                                                       },
                                                   javelin::
                                                       jmap::
                                                           api::MethodInvocation{
                                                               .name = "Thread/get",
                                                               .arguments =
                                                                   R"({"accountId":"account-1","state":"thread-state-2","list":[{"id":"thr-123","emailIds":["eml-2"]}],"notFound":[]})",
                                                               .callId = "threads-get",
                                                           },
                                                   javelin::
                                                       jmap::
                                                           api::MethodInvocation{
                                                               .name = "Email/get",
                                                               .arguments =
                                                                   emailGetArguments(
                                                                       "email-state-2", {relatedMailboxEmailFixture()}),
                                                               .callId = "mailbox-emails-get",
                                                           },
                                               },
                                           .createdIds = std::nullopt,
                                           .sessionState = "session-state-2",
                                       })),
                       });

    javelin::jmap::api::MethodCaller methodCaller{transport};
    javelin::jmap::sync::MailboxRefreshExecutor executor{databaseContext.connection, methodCaller,
                                                         makeRequestContext()};
    const auto result =
        QCoro::waitFor(executor.refreshCollapsedMailbox("account-1", "mbx-inbox", {}));

    REQUIRE(std::holds_alternative<javelin::jmap::sync::MailboxRefreshSummary>(result));
    const auto& summary = std::get<javelin::jmap::sync::MailboxRefreshSummary>(result);
    CHECK_FALSE(summary.usedIncrementalRefresh);
    CHECK(summary.insertedEmailIds == std::vector<std::string>{"eml-2"});
    CHECK(summary.removedEmailIds.empty());

    const auto archiveWindowResult = windows.find("account-1", archiveQueryKey, 0, 100);
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::cache::MailboxWindowRecord>>(
        archiveWindowResult));
    const auto& archiveWindow =
        std::get<std::optional<javelin::jmap::cache::MailboxWindowRecord>>(archiveWindowResult);
    REQUIRE(archiveWindow.has_value());
    CHECK(archiveWindow->coverage == javelin::jmap::cache::QueryWindowCoverage::Server);

    const auto inboxWindowResult = windows.find("account-1", mailboxQueryKey(), 0, 100);
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::cache::MailboxWindowRecord>>(
        inboxWindowResult));
    const auto& inboxWindow =
        std::get<std::optional<javelin::jmap::cache::MailboxWindowRecord>>(inboxWindowResult);
    REQUIRE(inboxWindow.has_value());
    CHECK(inboxWindow->emailIds == std::vector<std::string>{"eml-2"});

    javelin::jmap::cache::MailboxMessageReadRepository mailboxMessages{databaseContext.connection};
    const auto inboxListResult = mailboxMessages.listMailboxMessages("account-1", "mbx-inbox", 100);
    REQUIRE(std::holds_alternative<std::vector<javelin::jmap::cache::MessageListItem>>(
        inboxListResult));
    const auto& inboxItems =
        std::get<std::vector<javelin::jmap::cache::MessageListItem>>(inboxListResult);
    REQUIRE(inboxItems.size() == 2);

    const auto archivedEmailResult = emailRepository.find("account-1", "eml-archive");
    REQUIRE(
        std::holds_alternative<std::optional<javelin::jmap::domain::Email>>(archivedEmailResult));
    REQUIRE(std::get<std::optional<javelin::jmap::domain::Email>>(archivedEmailResult).has_value());
    CHECK(std::get<std::optional<javelin::jmap::domain::Email>>(archivedEmailResult)->mailboxIds ==
          std::vector<std::string>{"mbx-archive"});

    const auto archivedThreadResult = threadRepository.find("account-1", "thr-archive");
    REQUIRE(
        std::holds_alternative<std::optional<javelin::jmap::domain::Thread>>(archivedThreadResult));
    REQUIRE(
        std::get<std::optional<javelin::jmap::domain::Thread>>(archivedThreadResult).has_value());
    CHECK(std::get<std::optional<javelin::jmap::domain::Thread>>(archivedThreadResult)->emailIds ==
          std::vector<std::string>{"eml-archive"});
}

TEST_CASE("mailbox refresh executor preserves windows when shared membership is unchanged",
          "[jmap][sync][refresh]")
{
    ApplicationGuard application;
    Q_UNUSED(application);

    auto databaseContext = makeDatabaseContext();
    seedAccount(databaseContext.connection);

    auto sharedEmail = loadEmailFixture();
    sharedEmail.mailboxIds = {"mbx-inbox", "mbx-archive"};
    javelin::jmap::cache::EmailRepository emailRepository{databaseContext.connection};
    REQUIRE_FALSE(emailRepository.replaceAll("account-1", {sharedEmail}).has_value());
    javelin::jmap::cache::ThreadRepository threadRepository{databaseContext.connection};
    REQUIRE_FALSE(threadRepository
                      .replaceAll("account-1", {javelin::jmap::domain::Thread{
                                                   .id = sharedEmail.threadId,
                                                   .emailIds = {sharedEmail.id},
                                               }})
                      .has_value());

    const auto archiveQueryKey = javelin::jmap::sync::mailboxQueryKey({
        .mailboxId = "mbx-archive",
        .sortProperty = "receivedAt",
        .isAscending = false,
        .collapseThreads = true,
    });
    javelin::jmap::cache::MailboxWindowRepository windows{databaseContext.connection};
    REQUIRE_FALSE(windows
                      .replace({
                          .accountId = "account-1",
                          .mailboxId = "mbx-archive",
                          .queryKey = archiveQueryKey,
                          .requestedOffset = 0,
                          .requestedLimit = 100,
                          .position = 0,
                          .returnedLimit = 1,
                          .total = 1,
                          .queryState = "archive-query-state-1",
                          .coverage = javelin::jmap::cache::QueryWindowCoverage::Server,
                          .emailIds = {sharedEmail.id},
                      })
                      .has_value());

    const auto sharedFixture = sharedMailboxEmailFixture();
    FakeTransport transport;
    transport.queuedResults
        .push_back(javelin::jmap::api::
                       HttpResponse{
                           .statusCode = 200,
                           .body =
                               QByteArray::fromStdString(
                                   serializeResponseEnvelope(
                                       {
                                           .methodResponses =
                                               {
                                                   javelin::jmap::api::MethodInvocation{
                                                       .name = "Email/query",
                                                       .arguments =
                                                           R"({"accountId":"account-1","queryState":"query-state-2","canCalculateChanges":true,"position":0,"ids":["eml-1"],"total":1})",
                                                       .callId = "mailbox-query:mbx-inbox",
                                                   },
                                                   javelin::
                                                       jmap::api::MethodInvocation{
                                                           .name = "Email/get",
                                                           .arguments =
                                                               emailGetArguments("email-state-2",
                                                                                 sharedFixture),
                                                           .callId = "thread-ids-get:mbx-inbox",
                                                       },
                                                   javelin::
                                                       jmap::
                                                           api::MethodInvocation{
                                                               .name = "Thread/get",
                                                               .arguments =
                                                                   R"({"accountId":"account-1","state":"thread-state-2","list":[{"id":"thr-123","emailIds":["eml-1"]}],"notFound":[]})",
                                                               .callId = "threads-get",
                                                           },
                                                   javelin::
                                                       jmap::
                                                           api::MethodInvocation{
                                                               .name = "Email/get",
                                                               .arguments =
                                                                   emailGetArguments(
                                                                       "email-state-2", sharedFixture),
                                                               .callId = "mailbox-emails-get",
                                                           },
                                               },
                                           .createdIds = std::nullopt,
                                           .sessionState = "session-state-2",
                                       })),
                       });

    javelin::jmap::api::MethodCaller methodCaller{transport};
    javelin::jmap::sync::MailboxRefreshExecutor executor{databaseContext.connection, methodCaller,
                                                         makeRequestContext()};
    const auto result =
        QCoro::waitFor(executor.refreshCollapsedMailbox("account-1", "mbx-inbox", {}, true));
    REQUIRE(std::holds_alternative<javelin::jmap::sync::MailboxRefreshSummary>(result));

    const auto archiveWindowResult = windows.find("account-1", archiveQueryKey, 0, 100);
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::cache::MailboxWindowRecord>>(
        archiveWindowResult));
    const auto& archiveWindow =
        std::get<std::optional<javelin::jmap::cache::MailboxWindowRecord>>(archiveWindowResult);
    REQUIRE(archiveWindow.has_value());
    CHECK(archiveWindow->coverage == javelin::jmap::cache::QueryWindowCoverage::Server);
}

namespace
{
    const std::string inboxMailboxId = "mbx-inbox";
    const std::string archiveMailboxId = "mbx-archive";

    [[nodiscard]] std::string canonicalQueryKey(const std::string& mailboxId)
    {
        return javelin::jmap::sync::mailboxQueryKey({
            .mailboxId = mailboxId,
            .sortProperty = "receivedAt",
            .isAscending = false,
            .collapseThreads = true,
        });
    }

    // Seeds a canonical window and its tracked query state, then marks the window stale the way
    // an Email delta does when it touches the mailbox.
    void seedStaleCanonicalWindow(javelin::jmap::cache::DatabaseConnection& connection,
                                  const std::string& mailboxId, const std::string& queryState,
                                  std::vector<std::string> emailIds, const std::size_t total)
    {
        javelin::jmap::cache::SyncStateRepository states{connection};
        REQUIRE_FALSE(states
                          .upsert({.accountId = "account-1",
                                   .objectType = "EmailQuery",
                                   .queryKey = canonicalQueryKey(mailboxId)},
                                  queryState)
                          .has_value());
        javelin::jmap::cache::MailboxWindowRepository windows{connection};
        const auto returnedLimit = emailIds.size();
        REQUIRE_FALSE(windows
                          .replace({
                              .accountId = "account-1",
                              .mailboxId = mailboxId,
                              .queryKey = canonicalQueryKey(mailboxId),
                              .requestedOffset = 0,
                              .requestedLimit = 100,
                              .position = 0,
                              .returnedLimit = returnedLimit,
                              .total = total,
                              .queryState = queryState,
                              .coverage = javelin::jmap::cache::QueryWindowCoverage::Server,
                              .emailIds = std::move(emailIds),
                          })
                          .has_value());
        REQUIRE_FALSE(windows.invalidateMailbox("account-1", mailboxId).has_value());
    }

    [[nodiscard]] javelin::jmap::cache::MailboxWindowRecord
    canonicalWindow(javelin::jmap::cache::DatabaseConnection& connection,
                    const std::string& mailboxId)
    {
        javelin::jmap::cache::MailboxWindowRepository windows{connection};
        const auto result = windows.find("account-1", canonicalQueryKey(mailboxId), 0, 100);
        REQUIRE(std::holds_alternative<std::optional<javelin::jmap::cache::MailboxWindowRecord>>(
            result));
        const auto& window =
            std::get<std::optional<javelin::jmap::cache::MailboxWindowRecord>>(result);
        REQUIRE(window.has_value());
        return *window;
    }

    [[nodiscard]] javelin::jmap::api::MethodInvocation
    queryChangesResponse(const std::string& mailboxId, const std::string& oldState,
                         const std::string& newState, const std::string& added,
                         const std::string& removed, const std::size_t total)
    {
        return {
            .name = "Email/queryChanges",
            .arguments = R"({"accountId":"account-1","oldQueryState":")" + oldState +
                         R"(","newQueryState":")" + newState + R"(","added":[)" + added +
                         R"(],"removed":[)" + removed + R"(],"hasMoreChanges":false,"total":)" +
                         std::to_string(total) + "}",
            .callId = "mailbox-query-changes:" + mailboxId,
        };
    }

    [[nodiscard]] javelin::jmap::api::HttpResponse
    responseWith(std::vector<javelin::jmap::api::MethodInvocation> invocations)
    {
        return {
            .statusCode = 200,
            .body = QByteArray::fromStdString(serializeResponseEnvelope({
                .methodResponses = std::move(invocations),
                .createdIds = std::nullopt,
                .sessionState = "session-state",
            })),
        };
    }

    [[nodiscard]] std::size_t methodCount(const javelin::jmap::api::HttpRequest& request,
                                          const std::string_view method)
    {
        const auto envelope = javelin::jmap::api::parseRequestEnvelope(request.body.toStdString());
        REQUIRE(envelope.ok());
        REQUIRE(envelope.value.has_value());
        return static_cast<std::size_t>(std::ranges::count(
            envelope.value->methodCalls, method, &javelin::jmap::api::MethodInvocation::name));
    }

    [[nodiscard]] const javelin::jmap::sync::MailboxRefreshOutcome&
    outcomeFor(const javelin::jmap::sync::MailboxBatchRefreshSummary& summary,
               const std::string& mailboxId)
    {
        const auto outcome = std::ranges::find(
            summary.mailboxes, mailboxId, &javelin::jmap::sync::MailboxRefreshOutcome::mailboxId);
        REQUIRE(outcome != summary.mailboxes.end());
        return *outcome;
    }
} // namespace

TEST_CASE("batched mailbox reconciliation rebases delta-stale windows of every mailbox in one "
          "request",
          "[jmap][sync][refresh][batch]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    auto databaseContext = makeDatabaseContext();
    seedAccount(databaseContext.connection);
    javelin::jmap::cache::EmailRepository emails{databaseContext.connection};
    REQUIRE_FALSE(emails.replaceAll("account-1", {loadEmailFixture()}).has_value());
    seedStaleCanonicalWindow(databaseContext.connection, inboxMailboxId, "inbox-1", {"eml-1"}, 1);
    seedStaleCanonicalWindow(databaseContext.connection, archiveMailboxId, "archive-1",
                             {"eml-archived"}, 1);

    FakeTransport transport;
    transport.queuedResults.push_back(responseWith({
        queryChangesResponse(inboxMailboxId, "inbox-1", "inbox-2", R"({"id":"eml-2","index":0})",
                             "", 2),
        queryChangesResponse(archiveMailboxId, "archive-1", "archive-2", "", R"("eml-archived")",
                             0),
    }));
    transport.queuedResults.push_back(responseWith({{
        .name = "Email/get",
        .arguments = emailGetArguments("email-state-2", emailFixtureWithIdentity("eml-2", "thr-2")),
        .callId = "updated-emails-get:0",
    }}));

    javelin::jmap::api::MethodCaller caller{transport};
    javelin::jmap::sync::MailboxRefreshExecutor executor{databaseContext.connection, caller,
                                                         makeRequestContext()};
    const auto result = QCoro::waitFor(executor.refreshCollapsedMailboxes(
        "account-1", {{.mailboxId = inboxMailboxId}, {.mailboxId = archiveMailboxId}}, {}));

    REQUIRE(std::holds_alternative<javelin::jmap::sync::MailboxBatchRefreshSummary>(result));
    const auto& summary = std::get<javelin::jmap::sync::MailboxBatchRefreshSummary>(result);
    CHECK_FALSE(summary.superseded);
    CHECK(summary.failures.empty());
    REQUIRE(summary.mailboxes.size() == 2);
    const auto& inbox = outcomeFor(summary, inboxMailboxId);
    CHECK(inbox.usedIncrementalRefresh);
    CHECK(inbox.insertedEmailIds == std::vector<std::string>{"eml-2"});
    CHECK(inbox.canonicalWindow.queryState == "inbox-2");
    const auto& archive = outcomeFor(summary, archiveMailboxId);
    CHECK(archive.usedIncrementalRefresh);
    CHECK(archive.removedEmailIds == std::vector<std::string>{"eml-archived"});

    REQUIRE(transport.requests.size() == 2);
    CHECK(methodCount(transport.requests[0], "Email/queryChanges") == 2);
    CHECK(methodCount(transport.requests[0], "Email/query") == 0);
    CHECK(methodCount(transport.requests[1], "Email/get") == 1);
    CHECK(transport.requests[1].body.contains("\"eml-2\""));
    CHECK_FALSE(transport.requests[1].body.contains("\"eml-1\""));

    const auto inboxWindow = canonicalWindow(databaseContext.connection, inboxMailboxId);
    CHECK(inboxWindow.coverage == javelin::jmap::cache::QueryWindowCoverage::Server);
    CHECK(inboxWindow.queryState == "inbox-2");
    CHECK(inboxWindow.emailIds == std::vector<std::string>{"eml-2", "eml-1"});
    CHECK(inboxWindow.total == std::optional<std::size_t>{2});
    const auto archiveWindow = canonicalWindow(databaseContext.connection, archiveMailboxId);
    CHECK(archiveWindow.coverage == javelin::jmap::cache::QueryWindowCoverage::Server);
    CHECK(archiveWindow.emailIds.empty());
    CHECK(archiveWindow.total == std::optional<std::size_t>{0});

    const auto fetched = emails.find("account-1", "eml-2");
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::domain::Email>>(fetched));
    CHECK(std::get<std::optional<javelin::jmap::domain::Email>>(fetched).has_value());
}

TEST_CASE("batched mailbox reconciliation re-queries only a window a removal leaves unproven",
          "[jmap][sync][refresh][batch][fallback]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    auto databaseContext = makeDatabaseContext();
    seedAccount(databaseContext.connection);
    std::vector<std::string> fullPage;
    for (std::size_t index = 0; index < 100; ++index)
        fullPage.push_back("eml-page-" + std::to_string(index));
    seedStaleCanonicalWindow(databaseContext.connection, inboxMailboxId, "inbox-1", fullPage, 150);
    seedStaleCanonicalWindow(databaseContext.connection, archiveMailboxId, "archive-1", {}, 0);

    FakeTransport transport;
    transport.queuedResults.push_back(responseWith({
        queryChangesResponse(inboxMailboxId, "inbox-1", "inbox-2", "", R"("eml-page-0")", 149),
        queryChangesResponse(archiveMailboxId, "archive-1", "archive-2", "", "", 0),
    }));
    transport.queuedResults.push_back(responseWith({
        {
            .name = "Email/query",
            .arguments =
                R"({"accountId":"account-1","queryState":"inbox-3","canCalculateChanges":true,"position":0,"ids":["eml-1"],"total":1})",
            .callId = "mailbox-query:mbx-inbox",
        },
        {
            .name = "Email/get",
            .arguments = emailGetArguments("email-state-2",
                                           javelin::tests::loadFixture("jmap/entities/email.json")),
            .callId = "thread-ids-get:mbx-inbox",
        },
    }));

    javelin::jmap::api::MethodCaller caller{transport};
    javelin::jmap::sync::MailboxRefreshExecutor executor{databaseContext.connection, caller,
                                                         makeRequestContext()};
    const auto result = QCoro::waitFor(executor.refreshCollapsedMailboxes(
        "account-1", {{.mailboxId = inboxMailboxId}, {.mailboxId = archiveMailboxId}}, {}));

    REQUIRE(std::holds_alternative<javelin::jmap::sync::MailboxBatchRefreshSummary>(result));
    const auto& summary = std::get<javelin::jmap::sync::MailboxBatchRefreshSummary>(result);
    REQUIRE(summary.mailboxes.size() == 2);
    CHECK_FALSE(outcomeFor(summary, inboxMailboxId).usedIncrementalRefresh);
    CHECK(outcomeFor(summary, archiveMailboxId).usedIncrementalRefresh);
    REQUIRE(transport.requests.size() == 2);
    CHECK(methodCount(transport.requests[1], "Email/query") == 1);
    CHECK_FALSE(transport.requests[1].body.contains(archiveMailboxId));

    const auto inboxWindow = canonicalWindow(databaseContext.connection, inboxMailboxId);
    CHECK(inboxWindow.queryState == "inbox-3");
    CHECK(inboxWindow.emailIds == std::vector<std::string>{"eml-1"});
    CHECK(inboxWindow.coverage == javelin::jmap::cache::QueryWindowCoverage::Server);
    CHECK(canonicalWindow(databaseContext.connection, archiveMailboxId).queryState == "archive-2");
}

TEST_CASE("batched mailbox reconciliation falls back when the server cannot calculate changes",
          "[jmap][sync][refresh][batch][fallback]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    auto databaseContext = makeDatabaseContext();
    seedAccount(databaseContext.connection);
    seedStaleCanonicalWindow(databaseContext.connection, inboxMailboxId, "inbox-1", {"eml-old"}, 1);

    FakeTransport transport;
    transport.queuedResults.push_back(responseWith({{
        .name = "error",
        .arguments = R"({"type":"cannotCalculateChanges"})",
        .callId = "mailbox-query-changes:mbx-inbox",
    }}));
    transport.queuedResults.push_back(responseWith({
        {
            .name = "Email/query",
            .arguments =
                R"({"accountId":"account-1","queryState":"inbox-2","canCalculateChanges":true,"position":0,"ids":["eml-1"],"total":1})",
            .callId = "mailbox-query:mbx-inbox",
        },
        {
            .name = "Email/get",
            .arguments = emailGetArguments("email-state-2",
                                           javelin::tests::loadFixture("jmap/entities/email.json")),
            .callId = "thread-ids-get:mbx-inbox",
        },
    }));

    javelin::jmap::api::MethodCaller caller{transport};
    javelin::jmap::sync::MailboxRefreshExecutor executor{databaseContext.connection, caller,
                                                         makeRequestContext()};
    const auto result = QCoro::waitFor(
        executor.refreshCollapsedMailboxes("account-1", {{.mailboxId = inboxMailboxId}}, {}));

    REQUIRE(std::holds_alternative<javelin::jmap::sync::MailboxBatchRefreshSummary>(result));
    const auto& summary = std::get<javelin::jmap::sync::MailboxBatchRefreshSummary>(result);
    CHECK(summary.failures.empty());
    REQUIRE(summary.mailboxes.size() == 1);
    CHECK_FALSE(summary.mailboxes.front().usedIncrementalRefresh);
    CHECK(summary.mailboxes.front().insertedEmailIds == std::vector<std::string>{"eml-1"});
    REQUIRE(transport.requests.size() == 2);
    const auto window = canonicalWindow(databaseContext.connection, inboxMailboxId);
    CHECK(window.queryState == "inbox-2");
    CHECK(window.emailIds == std::vector<std::string>{"eml-1"});
}

TEST_CASE("batched mailbox reconciliation isolates one mailbox's method error",
          "[jmap][sync][refresh][batch][failure]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    auto databaseContext = makeDatabaseContext();
    seedAccount(databaseContext.connection);
    seedStaleCanonicalWindow(databaseContext.connection, inboxMailboxId, "inbox-1", {}, 0);
    seedStaleCanonicalWindow(databaseContext.connection, archiveMailboxId, "archive-1", {}, 0);

    FakeTransport transport;
    transport.queuedResults.push_back(responseWith({
        {
            .name = "error",
            .arguments = R"({"type":"serverFail"})",
            .callId = "mailbox-query-changes:mbx-inbox",
        },
        queryChangesResponse(archiveMailboxId, "archive-1", "archive-2", "", "", 0),
    }));

    javelin::jmap::api::MethodCaller caller{transport};
    javelin::jmap::sync::MailboxRefreshExecutor executor{databaseContext.connection, caller,
                                                         makeRequestContext()};
    const auto result = QCoro::waitFor(executor.refreshCollapsedMailboxes(
        "account-1", {{.mailboxId = inboxMailboxId}, {.mailboxId = archiveMailboxId}}, {}));

    REQUIRE(std::holds_alternative<javelin::jmap::sync::MailboxBatchRefreshSummary>(result));
    const auto& summary = std::get<javelin::jmap::sync::MailboxBatchRefreshSummary>(result);
    REQUIRE(summary.failures.size() == 1);
    CHECK(summary.failures.front().mailboxId == inboxMailboxId);
    REQUIRE(summary.mailboxes.size() == 1);
    CHECK(summary.mailboxes.front().mailboxId == archiveMailboxId);
    CHECK(transport.requests.size() == 1);

    const auto inboxWindow = canonicalWindow(databaseContext.connection, inboxMailboxId);
    CHECK(inboxWindow.queryState == "inbox-1");
    CHECK(inboxWindow.coverage == javelin::jmap::cache::QueryWindowCoverage::Stale);
    const auto archiveWindow = canonicalWindow(databaseContext.connection, archiveMailboxId);
    CHECK(archiveWindow.queryState == "archive-2");
    CHECK(archiveWindow.coverage == javelin::jmap::cache::QueryWindowCoverage::Server);
}

TEST_CASE("batched mailbox reconciliation splits calls at the server's request limit",
          "[jmap][sync][refresh][batch][limits]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    auto databaseContext = makeDatabaseContext();
    seedAccount(databaseContext.connection);
    seedStaleCanonicalWindow(databaseContext.connection, inboxMailboxId, "inbox-1", {}, 0);
    seedStaleCanonicalWindow(databaseContext.connection, archiveMailboxId, "archive-1", {}, 0);

    FakeTransport transport;
    transport.queuedResults.push_back(
        responseWith({queryChangesResponse(inboxMailboxId, "inbox-1", "inbox-2", "", "", 0)}));
    transport.queuedResults.push_back(responseWith(
        {queryChangesResponse(archiveMailboxId, "archive-1", "archive-2", "", "", 0)}));

    const javelin::jmap::api::CoreRequestLimits singleCallLimits{
        .maxSizeRequest = 1'000'000,
        .maxConcurrentRequests = 4,
        .maxCallsInRequest = 1,
        .maxObjectsInGet = 100,
        .maxObjectsInSet = 100,
    };
    javelin::jmap::api::MethodCaller caller{transport};
    javelin::jmap::sync::MailboxRefreshExecutor executor{databaseContext.connection, caller,
                                                         makeRequestContext(singleCallLimits)};
    const auto result = QCoro::waitFor(executor.refreshCollapsedMailboxes(
        "account-1", {{.mailboxId = inboxMailboxId}, {.mailboxId = archiveMailboxId}}, {}));

    REQUIRE(std::holds_alternative<javelin::jmap::sync::MailboxBatchRefreshSummary>(result));
    CHECK(std::get<javelin::jmap::sync::MailboxBatchRefreshSummary>(result).mailboxes.size() == 2);
    REQUIRE(transport.requests.size() == 2);
    CHECK(methodCount(transport.requests[0], "Email/queryChanges") == 1);
    CHECK(methodCount(transport.requests[1], "Email/queryChanges") == 1);
    CHECK(canonicalWindow(databaseContext.connection, inboxMailboxId).queryState == "inbox-2");
    CHECK(canonicalWindow(databaseContext.connection, archiveMailboxId).queryState == "archive-2");
}

TEST_CASE("batched mailbox reconciliation splits calls at the server's request size limit",
          "[jmap][sync][refresh][batch][limits]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    const auto refreshWithSizeLimit = [](const std::uint64_t maxSizeRequest, const bool split)
    {
        auto databaseContext = makeDatabaseContext();
        seedAccount(databaseContext.connection);
        seedStaleCanonicalWindow(databaseContext.connection, inboxMailboxId, "inbox-1", {}, 0);
        seedStaleCanonicalWindow(databaseContext.connection, archiveMailboxId, "archive-1", {}, 0);

        FakeTransport transport;
        if (split)
        {
            transport.queuedResults.push_back(responseWith(
                {queryChangesResponse(inboxMailboxId, "inbox-1", "inbox-2", "", "", 0)}));
            transport.queuedResults.push_back(responseWith(
                {queryChangesResponse(archiveMailboxId, "archive-1", "archive-2", "", "", 0)}));
        }
        else
        {
            transport.queuedResults.push_back(responseWith({
                queryChangesResponse(inboxMailboxId, "inbox-1", "inbox-2", "", "", 0),
                queryChangesResponse(archiveMailboxId, "archive-1", "archive-2", "", "", 0),
            }));
        }
        const javelin::jmap::api::CoreRequestLimits limits{
            .maxSizeRequest = maxSizeRequest,
            .maxConcurrentRequests = 4,
            .maxCallsInRequest = 16,
            .maxObjectsInGet = 100,
            .maxObjectsInSet = 100,
        };
        javelin::jmap::api::MethodCaller caller{transport};
        javelin::jmap::sync::MailboxRefreshExecutor executor{databaseContext.connection, caller,
                                                             makeRequestContext(limits)};
        const auto result = QCoro::waitFor(executor.refreshCollapsedMailboxes(
            "account-1", {{.mailboxId = inboxMailboxId}, {.mailboxId = archiveMailboxId}}, {}));
        REQUIRE(std::holds_alternative<javelin::jmap::sync::MailboxBatchRefreshSummary>(result));
        CHECK(std::get<javelin::jmap::sync::MailboxBatchRefreshSummary>(result).mailboxes.size() ==
              2);
        CHECK(canonicalWindow(databaseContext.connection, archiveMailboxId).queryState ==
              "archive-2");
        return transport.requests;
    };

    // Both calls fit one request under a generous limit; one byte less forces a second request.
    const auto combined = refreshWithSizeLimit(1'000'000, false);
    REQUIRE(combined.size() == 1);
    CHECK(methodCount(combined[0], "Email/queryChanges") == 2);
    const auto combinedSize = static_cast<std::uint64_t>(combined[0].body.size());

    const auto split = refreshWithSizeLimit(combinedSize - 1, true);
    REQUIRE(split.size() == 2);
    CHECK(methodCount(split[0], "Email/queryChanges") == 1);
    CHECK(methodCount(split[1], "Email/queryChanges") == 1);
    for (const auto& request : split)
        CHECK(static_cast<std::uint64_t>(request.body.size()) < combinedSize);
}

TEST_CASE("batched mailbox reconciliation discards the whole batch after a concurrent commit",
          "[jmap][sync][refresh][batch][supersession]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    auto databaseContext = makeDatabaseContext();
    seedAccount(databaseContext.connection);
    seedStaleCanonicalWindow(databaseContext.connection, inboxMailboxId, "inbox-1", {}, 0);
    seedStaleCanonicalWindow(databaseContext.connection, archiveMailboxId, "archive-1", {}, 0);

    FakeTransport transport;
    transport.queuedResults.push_back(responseWith({
        queryChangesResponse(inboxMailboxId, "inbox-1", "inbox-2", "", "", 0),
        queryChangesResponse(archiveMailboxId, "archive-1", "archive-2", "", "", 0),
    }));
    transport.onSend = [&databaseContext]
    {
        javelin::jmap::sync::MailCacheRevisionRepository revisions{databaseContext.connection};
        auto begun = javelin::jmap::cache::DatabaseTransaction::begin(
            databaseContext.connection, QStringLiteral("Concurrent test commit"));
        REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseTransaction>(begun));
        auto transaction = std::get<javelin::jmap::cache::DatabaseTransaction>(std::move(begun));
        REQUIRE_FALSE(revisions.advance(transaction, "account-1").has_value());
        REQUIRE_FALSE(transaction.commit().has_value());
    };

    javelin::jmap::api::MethodCaller caller{transport};
    javelin::jmap::sync::MailboxRefreshExecutor executor{databaseContext.connection, caller,
                                                         makeRequestContext()};
    const auto result = QCoro::waitFor(executor.refreshCollapsedMailboxes(
        "account-1", {{.mailboxId = inboxMailboxId}, {.mailboxId = archiveMailboxId}}, {}));

    REQUIRE(std::holds_alternative<javelin::jmap::sync::MailboxBatchRefreshSummary>(result));
    const auto& summary = std::get<javelin::jmap::sync::MailboxBatchRefreshSummary>(result);
    CHECK(summary.superseded);
    CHECK(summary.mailboxes.empty());
    CHECK(canonicalWindow(databaseContext.connection, inboxMailboxId).queryState == "inbox-1");
    CHECK(canonicalWindow(databaseContext.connection, archiveMailboxId).queryState == "archive-1");
}

TEST_CASE("batched mailbox reconciliation keeps an unknown mutation when two mailboxes return its "
          "Email",
          "[jmap][sync][refresh][batch][optimistic]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    auto databaseContext = makeDatabaseContext();
    seedAccount(databaseContext.connection);
    javelin::jmap::sync::EmailMutationJournal journal{databaseContext.connection};
    REQUIRE_FALSE(journal
                      .put({
                          .mutationId = "action-unread",
                          .operationGroupId = std::nullopt,
                          .accountId = "account-1",
                          .status = javelin::jmap::sync::MutationStatus::Unknown,
                          .patch =
                              {
                                  .emailId = "eml-1",
                                  .addMailboxIds = {},
                                  .removeMailboxIds = {},
                                  .addKeywords = {},
                                  .removeKeywords = {"$seen"},
                              },
                          .baseMailboxIds = std::nullopt,
                          .baseKeywords = std::nullopt,
                          .baseState = std::nullopt,
                          .acceptedState = std::nullopt,
                          .errorJson = std::nullopt,
                      })
                      .has_value());

    // The server still reports eml-1 as seen in both mailboxes, so the outcome stays unknown.
    const auto email = javelin::tests::loadFixture("jmap/entities/email.json");
    FakeTransport transport;
    transport.queuedResults.push_back(responseWith({
        {
            .name = "Email/query",
            .arguments =
                R"({"accountId":"account-1","queryState":"inbox-1","canCalculateChanges":true,"position":0,"ids":["eml-1"],"total":1})",
            .callId = "mailbox-query:mbx-inbox",
        },
        {
            .name = "Email/get",
            .arguments = emailGetArguments("email-state-1", email),
            .callId = "thread-ids-get:mbx-inbox",
        },
        {
            .name = "Email/query",
            .arguments =
                R"({"accountId":"account-1","queryState":"archive-1","canCalculateChanges":true,"position":0,"ids":["eml-1"],"total":1})",
            .callId = "mailbox-query:mbx-archive",
        },
        {
            .name = "Email/get",
            .arguments = emailGetArguments("email-state-1", email),
            .callId = "thread-ids-get:mbx-archive",
        },
    }));

    javelin::jmap::api::MethodCaller caller{transport};
    javelin::jmap::sync::MailboxRefreshExecutor executor{databaseContext.connection, caller,
                                                         makeRequestContext()};
    const auto result = QCoro::waitFor(executor.refreshCollapsedMailboxes(
        "account-1", {{.mailboxId = inboxMailboxId}, {.mailboxId = archiveMailboxId}}, {}));

    REQUIRE(std::holds_alternative<javelin::jmap::sync::MailboxBatchRefreshSummary>(result));
    const auto& summary = std::get<javelin::jmap::sync::MailboxBatchRefreshSummary>(result);
    CHECK(summary.failures.empty());
    CHECK(summary.mailboxes.size() == 2);

    const auto remaining = journal.listForEmail("account-1", "eml-1");
    REQUIRE(
        std::holds_alternative<std::vector<javelin::jmap::sync::EmailMutationRecord>>(remaining));
    const auto& records =
        std::get<std::vector<javelin::jmap::sync::EmailMutationRecord>>(remaining);
    REQUIRE(records.size() == 1);
    CHECK(records.front().mutationId == "action-unread");
    CHECK(records.front().status == javelin::jmap::sync::MutationStatus::Unknown);

    javelin::jmap::cache::EmailRepository emails{databaseContext.connection};
    const auto cached = emails.find("account-1", "eml-1");
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::domain::Email>>(cached));
    const auto& projected = std::get<std::optional<javelin::jmap::domain::Email>>(cached);
    REQUIRE(projected.has_value());
    CHECK(std::ranges::find(projected->keywords, std::string{"$seen"}) ==
          projected->keywords.end());
}

TEST_CASE("batched mailbox reconciliation re-queries a mailbox whose addition Email/get omits",
          "[jmap][sync][refresh][batch][fallback]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    auto databaseContext = makeDatabaseContext();
    seedAccount(databaseContext.connection);
    javelin::jmap::cache::EmailRepository emails{databaseContext.connection};
    REQUIRE_FALSE(emails.replaceAll("account-1", {loadEmailFixture()}).has_value());
    seedStaleCanonicalWindow(databaseContext.connection, inboxMailboxId, "inbox-1", {"eml-1"}, 1);
    seedStaleCanonicalWindow(databaseContext.connection, archiveMailboxId, "archive-1",
                             {"eml-archived"}, 1);

    FakeTransport transport;
    transport.queuedResults.push_back(responseWith({
        queryChangesResponse(inboxMailboxId, "inbox-1", "inbox-2", R"({"id":"eml-gone","index":0})",
                             "", 2),
        queryChangesResponse(archiveMailboxId, "archive-1", "archive-2", "", R"("eml-archived")",
                             0),
    }));
    // The addition was destroyed between Email/queryChanges and Email/get.
    transport.queuedResults.push_back(responseWith({{
        .name = "Email/get",
        .arguments =
            R"({"accountId":"account-1","state":"email-state-2","list":[],"notFound":["eml-gone"]})",
        .callId = "updated-emails-get:0",
    }}));
    transport.queuedResults.push_back(responseWith({
        {
            .name = "Email/query",
            .arguments =
                R"({"accountId":"account-1","queryState":"inbox-3","canCalculateChanges":true,"position":0,"ids":["eml-1"],"total":1})",
            .callId = "mailbox-query:mbx-inbox",
        },
        {
            .name = "Email/get",
            .arguments = emailGetArguments("email-state-2",
                                           javelin::tests::loadFixture("jmap/entities/email.json")),
            .callId = "thread-ids-get:mbx-inbox",
        },
    }));

    javelin::jmap::api::MethodCaller caller{transport};
    javelin::jmap::sync::MailboxRefreshExecutor executor{databaseContext.connection, caller,
                                                         makeRequestContext()};
    const auto result = QCoro::waitFor(executor.refreshCollapsedMailboxes(
        "account-1", {{.mailboxId = inboxMailboxId}, {.mailboxId = archiveMailboxId}}, {}));

    REQUIRE(std::holds_alternative<javelin::jmap::sync::MailboxBatchRefreshSummary>(result));
    const auto& summary = std::get<javelin::jmap::sync::MailboxBatchRefreshSummary>(result);
    CHECK_FALSE(summary.superseded);
    CHECK(summary.failures.empty());
    REQUIRE(summary.mailboxes.size() == 2);
    CHECK_FALSE(outcomeFor(summary, inboxMailboxId).usedIncrementalRefresh);
    CHECK(outcomeFor(summary, archiveMailboxId).usedIncrementalRefresh);
    REQUIRE(transport.requests.size() == 3);
    CHECK(methodCount(transport.requests.back(), "Email/query") == 1);

    const auto inboxWindow = canonicalWindow(databaseContext.connection, inboxMailboxId);
    CHECK(inboxWindow.queryState == "inbox-3");
    CHECK(inboxWindow.coverage == javelin::jmap::cache::QueryWindowCoverage::Server);
    CHECK(inboxWindow.emailIds == std::vector<std::string>{"eml-1"});
    CHECK(canonicalWindow(databaseContext.connection, archiveMailboxId).queryState == "archive-2");
}

TEST_CASE("batched mailbox reconciliation keeps the later round's copy of an Email",
          "[jmap][sync][refresh][batch][ordering]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    auto databaseContext = makeDatabaseContext();
    seedAccount(databaseContext.connection);
    seedStaleCanonicalWindow(databaseContext.connection, archiveMailboxId, "archive-1", {"eml-old"},
                             1);

    const auto earlier = javelin::tests::loadFixture("jmap/entities/email.json");
    auto later = earlier;
    const auto flagged = later.find(R"("$flagged": true)");
    REQUIRE(flagged != std::string::npos);
    later.replace(flagged, std::string_view{R"("$flagged": true)"}.size(),
                  R"("$flagged": true, "$answered": true)");

    FakeTransport transport;
    // Round 1: the inbox has no window and is queried in full; the archive cannot rebase.
    transport.queuedResults.push_back(responseWith({
        {
            .name = "error",
            .arguments = R"({"type":"cannotCalculateChanges"})",
            .callId = "mailbox-query-changes:mbx-archive",
        },
        {
            .name = "Email/query",
            .arguments =
                R"({"accountId":"account-1","queryState":"inbox-1","canCalculateChanges":true,"position":0,"ids":["eml-1"],"total":1})",
            .callId = "mailbox-query:mbx-inbox",
        },
        {
            .name = "Email/get",
            .arguments = emailGetArguments("email-state-1", earlier),
            .callId = "thread-ids-get:mbx-inbox",
        },
    }));
    // Round 2: the archive's full query returns a newer copy of the same Email.
    transport.queuedResults.push_back(responseWith({
        {
            .name = "Email/query",
            .arguments =
                R"({"accountId":"account-1","queryState":"archive-2","canCalculateChanges":true,"position":0,"ids":["eml-1"],"total":1})",
            .callId = "mailbox-query:mbx-archive",
        },
        {
            .name = "Email/get",
            .arguments = emailGetArguments("email-state-2", later),
            .callId = "thread-ids-get:mbx-archive",
        },
    }));

    javelin::jmap::api::MethodCaller caller{transport};
    javelin::jmap::sync::MailboxRefreshExecutor executor{databaseContext.connection, caller,
                                                         makeRequestContext()};
    const auto result = QCoro::waitFor(executor.refreshCollapsedMailboxes(
        "account-1", {{.mailboxId = archiveMailboxId}, {.mailboxId = inboxMailboxId}}, {}));

    REQUIRE(std::holds_alternative<javelin::jmap::sync::MailboxBatchRefreshSummary>(result));
    const auto& summary = std::get<javelin::jmap::sync::MailboxBatchRefreshSummary>(result);
    CHECK(summary.failures.empty());
    CHECK(summary.mailboxes.size() == 2);

    javelin::jmap::cache::EmailRepository emails{databaseContext.connection};
    const auto cached = emails.find("account-1", "eml-1");
    REQUIRE(std::holds_alternative<std::optional<javelin::jmap::domain::Email>>(cached));
    const auto& email = std::get<std::optional<javelin::jmap::domain::Email>>(cached);
    REQUIRE(email.has_value());
    CHECK(std::ranges::find(email->keywords, std::string{"$answered"}) != email->keywords.end());
}

TEST_CASE("batched mailbox reconciliation does not re-fetch an Email a full query returned",
          "[jmap][sync][refresh][batch]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    auto databaseContext = makeDatabaseContext();
    seedAccount(databaseContext.connection);
    seedStaleCanonicalWindow(databaseContext.connection, archiveMailboxId, "archive-1", {"eml-old"},
                             1);

    FakeTransport transport;
    transport.queuedResults.push_back(responseWith({
        queryChangesResponse(archiveMailboxId, "archive-1", "archive-2",
                             R"({"id":"eml-1","index":0})", "", 2),
        {
            .name = "Email/query",
            .arguments =
                R"({"accountId":"account-1","queryState":"inbox-1","canCalculateChanges":true,"position":0,"ids":["eml-1"],"total":1})",
            .callId = "mailbox-query:mbx-inbox",
        },
        {
            .name = "Email/get",
            .arguments = emailGetArguments("email-state-1",
                                           javelin::tests::loadFixture("jmap/entities/email.json")),
            .callId = "thread-ids-get:mbx-inbox",
        },
    }));

    javelin::jmap::api::MethodCaller caller{transport};
    javelin::jmap::sync::MailboxRefreshExecutor executor{databaseContext.connection, caller,
                                                         makeRequestContext()};
    const auto result = QCoro::waitFor(executor.refreshCollapsedMailboxes(
        "account-1", {{.mailboxId = archiveMailboxId}, {.mailboxId = inboxMailboxId}}, {}));

    REQUIRE(std::holds_alternative<javelin::jmap::sync::MailboxBatchRefreshSummary>(result));
    const auto& summary = std::get<javelin::jmap::sync::MailboxBatchRefreshSummary>(result);
    CHECK(summary.failures.empty());
    CHECK(summary.mailboxes.size() == 2);
    CHECK(outcomeFor(summary, archiveMailboxId).usedIncrementalRefresh);
    CHECK(transport.requests.size() == 1);
}

TEST_CASE("batched mailbox reconciliation never rebases an offline mirror window",
          "[jmap][sync][refresh][batch][offline]")
{
    ApplicationGuard application;
    Q_UNUSED(application);
    auto databaseContext = makeDatabaseContext();
    seedAccount(databaseContext.connection);
    javelin::jmap::cache::SyncStateRepository states{databaseContext.connection};
    REQUIRE_FALSE(states
                      .upsert({.accountId = "account-1",
                               .objectType = "EmailQuery",
                               .queryKey = canonicalQueryKey(inboxMailboxId)},
                              "inbox-1")
                      .has_value());
    // Listed from the local mirror, including a pending projection the server never returned.
    javelin::jmap::cache::MailboxWindowRepository windows{databaseContext.connection};
    REQUIRE_FALSE(windows
                      .replace({
                          .accountId = "account-1",
                          .mailboxId = inboxMailboxId,
                          .queryKey = canonicalQueryKey(inboxMailboxId),
                          .requestedOffset = 0,
                          .requestedLimit = 100,
                          .position = 0,
                          .returnedLimit = 100,
                          .total = 2,
                          .queryState = "inbox-1",
                          .coverage = javelin::jmap::cache::QueryWindowCoverage::Server,
                          .origin = javelin::jmap::cache::QueryWindowOrigin::OfflineMirror,
                          .emailIds = {"eml-projected", "eml-1"},
                      })
                      .has_value());
    CHECK(canonicalWindow(databaseContext.connection, inboxMailboxId).origin ==
          javelin::jmap::cache::QueryWindowOrigin::OfflineMirror);

    FakeTransport transport;
    transport.queuedResults.push_back(responseWith({
        {
            .name = "Email/query",
            .arguments =
                R"({"accountId":"account-1","queryState":"inbox-2","canCalculateChanges":true,"position":0,"ids":["eml-1"],"total":1})",
            .callId = "mailbox-query:mbx-inbox",
        },
        {
            .name = "Email/get",
            .arguments = emailGetArguments("email-state-1",
                                           javelin::tests::loadFixture("jmap/entities/email.json")),
            .callId = "thread-ids-get:mbx-inbox",
        },
    }));

    javelin::jmap::api::MethodCaller caller{transport};
    javelin::jmap::sync::MailboxRefreshExecutor executor{databaseContext.connection, caller,
                                                         makeRequestContext()};
    const auto result = QCoro::waitFor(
        executor.refreshCollapsedMailboxes("account-1", {{.mailboxId = inboxMailboxId}}, {}));

    REQUIRE(std::holds_alternative<javelin::jmap::sync::MailboxBatchRefreshSummary>(result));
    const auto& summary = std::get<javelin::jmap::sync::MailboxBatchRefreshSummary>(result);
    REQUIRE(summary.mailboxes.size() == 1);
    CHECK_FALSE(summary.mailboxes.front().usedIncrementalRefresh);
    REQUIRE(transport.requests.size() == 1);
    CHECK(methodCount(transport.requests[0], "Email/queryChanges") == 0);
    const auto window = canonicalWindow(databaseContext.connection, inboxMailboxId);
    CHECK(window.origin == javelin::jmap::cache::QueryWindowOrigin::ServerQuery);
    CHECK(window.queryState == "inbox-2");
    CHECK(window.emailIds == std::vector<std::string>{"eml-1"});
}
