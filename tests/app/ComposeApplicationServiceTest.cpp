#include "app/ComposeService.h"

#include "app/AccountConnectionProvider.h"
#include "app/ApplicationErrorCoordinator.h"
#include "app/DeferredSendRepository.h"
#include "app/DeferredSendService.h"
#include "app/MailApplicationPorts.h"
#include "app/WorkScheduler.h"
#include "app/undo/HistoryRepository.h"
#include "app/undo/UndoManager.h"
#include "jmap/MessageContentClient.h"
#include "jmap/api/JmapMethodTransport.h"
#include "jmap/api/Session.h"
#include "jmap/api/Transport.h"
#include "jmap/cache/AccountRepository.h"
#include "jmap/cache/EmailRepository.h"
#include "jmap/cache/IdentityRepository.h"
#include "jmap/cache/MailboxRepository.h"
#include "jmap/cache/SessionRepository.h"
#include "jmap/submission/ComposeService.h"
#include "jmap/submission/DraftSnapshotSerialization.h"
#include "jmap/submission/ScheduledSendService.h"
#include "jmap/sync/EmailMutationEngine.h"
#include "jmap/sync/EmailMutationJournal.h"

#include <QCoroTask>

#include <QCoreApplication>
#include <QTemporaryDir>
#include <QUuid>

#include <catch2/catch_test_macros.hpp>

#include <memory>
#include <optional>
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
            static char appName[] = "javelin-compose-application-service-tests";
            static char* argv[] = {appName, nullptr};
            m_application = std::make_unique<QCoreApplication>(argc, argv);
        }

      private:
        std::unique_ptr<QCoreApplication> m_application;
    };

    class ScriptedTransport final : public javelin::jmap::api::AbstractTransport
    {
      public:
        std::vector<javelin::jmap::api::HttpRequest> requests;
        std::vector<javelin::jmap::api::TransportResult> results;

        QCoro::Task<javelin::jmap::api::TransportResult>
        send(javelin::jmap::api::HttpRequest request) override
        {
            if (request.dispatched)
                request.dispatched();
            requests.push_back(std::move(request));
            REQUIRE_FALSE(results.empty());
            auto result = std::move(results.front());
            results.erase(results.begin());
            co_return result;
        }
    };

    class FixedConnectionProvider final : public javelin::app::AccountConnectionProvider
    {
      public:
        [[nodiscard]] std::optional<javelin::app::AccountConnectionSettings>
        connectionSettingsFor(std::string_view) const override
        {
            return settings;
        }

        javelin::app::AccountConnectionSettings settings{
            .connectionId = "connection",
            .revision = 1,
            .sessionUrl = "https://example.test/.well-known/jmap",
            .loginEmail = "shared-login@example.test",
            .apiKey = "secret",
            .refreshToken = {},
            .tokenEndpoint = {},
            .oauthClientId = {},
        };
    };

    class IgnoredCacheChanges final : public javelin::app::MailCacheChangePublisher
    {
      public:
        void publishCacheChange(javelin::app::MailCacheChange) override
        {
        }
    };

    class UnusedSubmitter final : public javelin::app::DeferredSendSubmitter
    {
      public:
        [[nodiscard]] QCoro::Task<javelin::app::DeferredSendSubmitResult>
        submit(javelin::jmap::LiveConnectionSettings, javelin::jmap::submission::PreparedSend,
               std::function<void()>) override
        {
            FAIL("The compose save test must not submit a message.");
            co_return javelin::jmap::OperationError{};
        }
    };

    [[nodiscard]] javelin::jmap::cache::DatabaseConnection openDatabase(const QString& path)
    {
        auto result = javelin::jmap::cache::DatabaseConnection::open({
            .connectionName = QStringLiteral("compose-application-service-test-%1")
                                  .arg(QUuid::createUuid().toString(QUuid::WithoutBraces)),
            .databasePath = path,
        });
        if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&result))
            FAIL(error->message.toStdString());
        return std::get<javelin::jmap::cache::DatabaseConnection>(std::move(result));
    }

    [[nodiscard]] javelin::jmap::api::Session sessionFor(const std::string& accountId)
    {
        const std::string apiUrl = "https://" + accountId + ".example.test/jmap";
        javelin::jmap::api::Session session{
            .username = "shared-login@example.test",
            .apiUrl = apiUrl,
            .downloadUrl = apiUrl + "/download/{accountId}/{blobId}/{name}",
            .uploadUrl = apiUrl + "/upload/{accountId}",
            .eventSourceUrl = std::nullopt,
            .state = "session-state",
            .capabilities =
                {
                    .core = true,
                    .coreDetails =
                        javelin::jmap::api::CoreCapability{
                            .maxSizeUpload = 50'000'000,
                            .maxConcurrentUpload = 4,
                            .maxSizeRequest = 10'000'000,
                            .maxConcurrentRequests = 4,
                            .maxCallsInRequest = 16,
                            .maxObjectsInGet = 500,
                            .maxObjectsInSet = 500,
                            .collationAlgorithms = {},
                        },
                    .mail = true,
                    .submission = true,
                    .contacts = false,
                    .calendars = false,
                    .websocket = std::nullopt,
                },
            .accounts = {},
            .primaryAccounts =
                {
                    .mailAccountId = accountId,
                    .submissionAccountId = accountId,
                    .contactsAccountId = std::nullopt,
                    .calendarsAccountId = std::nullopt,
                    .sieveAccountId = std::nullopt,
                },
        };
        session.accounts.emplace(
            accountId,
            javelin::jmap::api::Account{
                .id = accountId,
                .name = accountId,
                .isPersonal = true,
                .isReadOnly = false,
                .accountCapabilities =
                    {
                        .mail = true,
                        .submission =
                            javelin::jmap::api::SubmissionCapability{
                                .maxDelayedSend = 86400,
                                .submissionExtensions = {{"FUTURERELEASE", {"86400", ""}}},
                            },
                        .contacts = std::nullopt,
                        .calendars = std::nullopt,
                    },
            });
        return session;
    }

    void seedAccount(javelin::jmap::cache::DatabaseConnection& connection,
                     const std::string& accountId)
    {
        javelin::jmap::cache::SessionRepository sessions{connection};
        REQUIRE_FALSE(sessions.replace(accountId, sessionFor(accountId)).has_value());
        javelin::jmap::cache::MailboxRepository mailboxes{connection};
        REQUIRE_FALSE(mailboxes
                          .replaceAll(accountId, {javelin::jmap::domain::Mailbox{
                                                     .id = accountId + "-drafts",
                                                     .name = "Drafts",
                                                     .parentId = std::nullopt,
                                                     .role = "drafts",
                                                     .sortOrder = 0,
                                                     .totalEmails = 0,
                                                     .unreadEmails = 0,
                                                     .totalThreads = 0,
                                                     .unreadThreads = 0,
                                                     .isSubscribed = true,
                                                     .myRights = {},
                                                 }})
                          .has_value());
        javelin::jmap::cache::IdentityRepository identities{connection};
        REQUIRE_FALSE(identities
                          .replaceAll(accountId, {javelin::jmap::domain::Identity{
                                                     .id = accountId + "-identity",
                                                     .name = accountId,
                                                     .email = accountId + "@example.test",
                                                     .replyTo = {},
                                                     .bcc = {},
                                                     .textSignature = std::nullopt,
                                                     .htmlSignature = std::nullopt,
                                                     .mayDelete = false,
                                                 }})
                          .has_value());
    }

    void seedDraft(javelin::jmap::cache::EmailRepository& emails, const std::string& accountId,
                   const std::string& emailId)
    {
        REQUIRE_FALSE(emails
                          .upsertMany(accountId, {{
                                                     .id = emailId,
                                                     .blobId = emailId + "-blob",
                                                     .threadId = emailId + "-thread",
                                                     .mailboxIds = {accountId + "-drafts"},
                                                     .keywords = {"$seen", "$draft"},
                                                     .size = 10,
                                                     .receivedAt = "2026-07-17T00:00:00Z",
                                                     .sentAt = std::nullopt,
                                                     .messageId = {},
                                                     .inReplyTo = {},
                                                     .references = {},
                                                     .hasAttachment = false,
                                                     .subject = "Draft",
                                                     .from = {},
                                                     .to = {},
                                                     .cc = {},
                                                     .bcc = {},
                                                     .replyTo = {},
                                                     .preview = std::nullopt,
                                                 }})
                          .has_value());
    }

    [[nodiscard]] bool draftCached(javelin::jmap::cache::EmailRepository& emails,
                                   const std::string& accountId, const std::string& emailId)
    {
        const auto found = emails.find(accountId, emailId);
        REQUIRE(std::holds_alternative<std::optional<javelin::jmap::domain::Email>>(found));
        return std::get<std::optional<javelin::jmap::domain::Email>>(found).has_value();
    }

    [[nodiscard]] std::optional<javelin::jmap::sync::MutationStatus>
    queuedDestroyStatus(javelin::jmap::cache::DatabaseConnection& database,
                        const std::string& emailId)
    {
        javelin::jmap::sync::EmailMutationJournal journal{database};
        const auto records = journal.listForEmail("account-1", emailId);
        REQUIRE(
            std::holds_alternative<std::vector<javelin::jmap::sync::EmailMutationRecord>>(records));
        for (const auto& record :
             std::get<std::vector<javelin::jmap::sync::EmailMutationRecord>>(records))
            if (record.patch.destroy)
                return record.status;
        return std::nullopt;
    }

    [[nodiscard]] javelin::jmap::api::HttpResponse draftCreatedInSecondAccount()
    {
        return {
            .statusCode = 200,
            .body = QByteArrayLiteral(
                R"({"methodResponses":[["Email/set",{"accountId":"account-2","oldState":"email-1","newState":"email-2","created":{"draft":{"id":"draft-new","blobId":"blob-new","threadId":"thread-new","size":43}},"updated":{},"destroyed":[],"notCreated":{},"notUpdated":{},"notDestroyed":{}},"draft-save"]],"sessionState":"session-2"})"),
        };
    }

    [[nodiscard]] javelin::jmap::api::HttpResponse draftDestroyedInFirstAccount()
    {
        return {
            .statusCode = 200,
            .body = QByteArrayLiteral(
                R"({"methodResponses":[["Email/set",{"accountId":"account-1","oldState":"email-1","newState":"email-2","created":{},"updated":{},"destroyed":["draft-old"],"notCreated":{},"notUpdated":{},"notDestroyed":{}},"queued-email-set"],["Mailbox/get",{"accountId":"account-1","state":"mailbox-2","list":[{"id":"account-1-drafts","name":"Drafts","parentId":null,"role":"drafts","sortOrder":0,"totalEmails":0,"unreadEmails":0,"totalThreads":0,"unreadThreads":0,"isSubscribed":true,"myRights":{"mayReadItems":true,"mayAddItems":true,"mayRemoveItems":true,"maySetSeen":true,"maySetKeywords":true,"mayCreateChild":true,"mayRename":true,"mayDelete":true,"maySubmit":true}}],"notFound":[]},"queued-email-mailboxes"]],"sessionState":"session-2"})"),
        };
    }

    [[nodiscard]] javelin::jmap::submission::DraftSnapshot movedSnapshot()
    {
        return {
            .composeSessionId = "compose",
            .accountId = "account-2",
            .draftEmailId = std::nullopt,
            .supersededDrafts = {{.accountId = "account-1", .emailId = "draft-old"}},
            .mode = javelin::jmap::submission::ComposeMode::NewMessage,
            .editorMode = javelin::jmap::submission::BodyEditorMode::RichText,
            .identityId = "account-2-identity",
            .to = {{.name = std::nullopt, .email = "recipient@example.test"}},
            .cc = {},
            .bcc = {},
            .subject = "Moved",
            .plainTextBody = "Body",
            .htmlBody = "<p>Body</p>",
            .threading = {},
            .attachments = {},
        };
    }

    struct Fixture
    {
        ApplicationGuard application;
        QTemporaryDir directory;
        javelin::jmap::cache::DatabaseConnection database;
        javelin::jmap::cache::EmailRepository emails;
        ScriptedTransport transport;
        javelin::jmap::api::HttpJmapMethodTransport methodTransport;
        javelin::jmap::MessageContentClient contentClient;
        javelin::jmap::EmailMutationEngine emailMutationEngine;
        javelin::jmap::submission::ComposeService jmapService;
        javelin::jmap::cache::AccountRepository accountReader;
        javelin::app::ApplicationErrorCoordinator errorCoordinator;
        javelin::app::WorkScheduler workScheduler;
        FixedConnectionProvider connectionProvider;
        IgnoredCacheChanges cacheChanges;
        javelin::app::undo::HistoryRepository historyRepository;
        javelin::app::undo::UndoManager undoManager;
        javelin::app::DeferredSendRepository deferredSendRepository;
        UnusedSubmitter submitter;
        javelin::app::DeferredSendService deferredSendService;
        javelin::jmap::submission::ScheduledSendService scheduledSendService;
        javelin::app::ComposeService service;

        Fixture()
            : database(openDatabase(directory.filePath(QStringLiteral("cache.sqlite3")))),
              emails(database), methodTransport(transport), contentClient(database, transport),
              emailMutationEngine(database, methodTransport),
              jmapService(database, transport, methodTransport, contentClient, emailMutationEngine),
              accountReader(database), errorCoordinator(accountReader), workScheduler(database),
              historyRepository(database), undoManager(historyRepository),
              deferredSendRepository(database),
              deferredSendService(deferredSendRepository, submitter, connectionProvider,
                                  undoManager),
              scheduledSendService(database, methodTransport),
              service(jmapService, errorCoordinator, workScheduler, connectionProvider,
                      cacheChanges, undoManager, deferredSendService, scheduledSendService)
        {
            REQUIRE(directory.isValid());
            REQUIRE_FALSE(undoManager.load().has_value());
            seedAccount(database, "account-1");
            seedAccount(database, "account-2");
            seedDraft(emails, "account-1", "draft-old");
        }

        [[nodiscard]] javelin::jmap::submission::DraftSaveSummary save()
        {
            auto result =
                QCoro::waitFor(service.saveDraft(connectionProvider.settings, movedSnapshot(),
                                                 javelin::app::undo::CommandOrigin::User));
            if (const auto* error = std::get_if<javelin::jmap::OperationError>(&result))
                FAIL(error->message.toStdString());
            return std::get<javelin::jmap::submission::DraftSaveSummary>(std::move(result));
        }

        [[nodiscard]] javelin::jmap::submission::DraftSnapshot storedWorkingCopy()
        {
            auto stored = service.loadWorkingCopy("compose");
            REQUIRE(std::holds_alternative<std::optional<javelin::jmap::submission::DraftSnapshot>>(
                stored));
            auto snapshot = std::get<std::optional<javelin::jmap::submission::DraftSnapshot>>(
                std::move(stored));
            REQUIRE(snapshot.has_value());
            return std::move(*snapshot);
        }
    };
} // namespace

TEST_CASE("saving a draft from a new sender account destroys the draft left under the old one",
          "[app][compose][draft]")
{
    Fixture fixture;
    fixture.transport.results = {draftCreatedInSecondAccount(), draftDestroyedInFirstAccount()};

    const auto summary = fixture.save();

    CHECK(summary.accountId == "account-2");
    CHECK(summary.draftEmailId == "draft-new");
    CHECK(summary.savedSnapshot.supersededDrafts.empty());
    CHECK(fixture.storedWorkingCopy().supersededDrafts.empty());
    REQUIRE(fixture.transport.requests.size() == 2);
    CHECK(fixture.transport.requests.front().body.contains("\"accountId\":\"account-2\""));
    CHECK(fixture.transport.requests.back().body.contains("\"accountId\":\"account-1\""));
    CHECK(fixture.transport.requests.back().body.contains("\"destroy\":[\"draft-old\"]"));
    CHECK_FALSE(draftCached(fixture.emails, "account-1", "draft-old"));
    CHECK(draftCached(fixture.emails, "account-2", "draft-new"));
}

TEST_CASE("a superseded draft destroy that fails transiently stays queued for replay",
          "[app][compose][draft]")
{
    Fixture fixture;
    fixture.transport.results = {
        draftCreatedInSecondAccount(),
        javelin::jmap::api::HttpResponse{
            .statusCode = 200,
            .body = QByteArrayLiteral(
                R"({"methodResponses":[["error",{"type":"serverUnavailable"},"queued-email-set"]],"sessionState":"session-2"})"),
        },
    };

    const auto summary = fixture.save();

    CHECK(summary.draftEmailId == "draft-new");
    // The mail mutation queue owns the retry, so the compose session no longer carries it.
    CHECK(summary.savedSnapshot.supersededDrafts.empty());
    const auto stored = fixture.storedWorkingCopy();
    CHECK(stored.supersededDrafts.empty());
    CHECK(stored.draftEmailId == std::optional<std::string>{"draft-new"});
    CHECK(queuedDestroyStatus(fixture.database, "draft-old") ==
          javelin::jmap::sync::MutationStatus::Pending);

    // A later replay of the account's queued mail mutations destroys it.
    fixture.transport.results = {draftDestroyedInFirstAccount()};
    const auto replayed = QCoro::waitFor(fixture.emailMutationEngine.submitPending(
        {.sessionUrl = fixture.connectionProvider.settings.sessionUrl,
         .loginEmail = fixture.connectionProvider.settings.loginEmail,
         .apiKey = fixture.connectionProvider.settings.apiKey},
        "account-1"));
    REQUIRE(std::holds_alternative<javelin::jmap::SubmittedEmailMutations>(replayed));
    CHECK(std::get<javelin::jmap::SubmittedEmailMutations>(replayed).updatedEmailCount == 1);
    CHECK(fixture.transport.requests.back().body.contains("\"destroy\":[\"draft-old\"]"));
    CHECK_FALSE(draftCached(fixture.emails, "account-1", "draft-old"));
}

TEST_CASE("a superseded draft destroy with an ambiguous outcome is left to reconciliation",
          "[app][compose][draft]")
{
    Fixture fixture;
    fixture.transport.results = {
        draftCreatedInSecondAccount(),
        javelin::jmap::api::TransportError{
            .code = javelin::jmap::api::TransportErrorCode::NetworkFailure,
            .message = "The network is unreachable.",
        },
    };

    const auto summary = fixture.save();

    CHECK(summary.savedSnapshot.supersededDrafts.empty());
    CHECK(fixture.storedWorkingCopy().supersededDrafts.empty());
    CHECK(queuedDestroyStatus(fixture.database, "draft-old") ==
          javelin::jmap::sync::MutationStatus::Unknown);
}

TEST_CASE("compose working copies keep drafts superseded by a sender account change",
          "[app][compose][draft]")
{
    auto snapshot = movedSnapshot();
    snapshot.supersededDrafts.push_back({.accountId = "account-3", .emailId = "draft-third"});

    const auto restored = javelin::jmap::submission::deserializeDraftSnapshot(
        javelin::jmap::submission::serializeDraftSnapshot(snapshot));

    REQUIRE(restored.has_value());
    REQUIRE(restored->supersededDrafts.size() == 2);
    CHECK(restored->supersededDrafts[0].accountId == "account-1");
    CHECK(restored->supersededDrafts[0].emailId == "draft-old");
    CHECK(restored->supersededDrafts[1].accountId == "account-3");
    CHECK(restored->supersededDrafts[1].emailId == "draft-third");
    CHECK(restored->accountId == "account-2");
    CHECK_FALSE(restored->draftEmailId.has_value());
}
