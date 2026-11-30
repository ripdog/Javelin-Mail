#include "jmap/submission/ScheduledSendService.h"

#include "jmap/api/JmapMethodTransport.h"
#include "jmap/api/Session.h"
#include "jmap/api/Transport.h"
#include "jmap/cache/EmailRepository.h"
#include "jmap/cache/MailboxRepository.h"
#include "jmap/cache/MessageSummaryReadRepository.h"
#include "jmap/cache/ScheduledSendReadRepository.h"
#include "jmap/cache/SessionRepository.h"
#include "jmap/cache/SubmissionRepository.h"
#include "jmap/cache/SyncStateRepository.h"
#include "jmap/sync/ConsistencyDomain.h"
#include "jmap/sync/EmailMutationJournal.h"
#include "jmap/sync/MutationJournal.h"

#include <QCoroTask>

#include <QCoreApplication>
#include <QTemporaryDir>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace
{
    using javelin::jmap::cache::DatabaseConnection;
    using javelin::jmap::sync::MutationStatus;

    constexpr auto accountId = "account-1";

    class FakeTransport final : public javelin::jmap::api::AbstractTransport
    {
      public:
        std::vector<javelin::jmap::api::HttpRequest> requests;
        std::vector<javelin::jmap::api::TransportResult> results;
        std::function<void()> beforeReturn;

        QCoro::Task<javelin::jmap::api::TransportResult>
        send(javelin::jmap::api::HttpRequest request) override
        {
            if (request.dispatched)
                request.dispatched();
            requests.push_back(std::move(request));
            REQUIRE_FALSE(results.empty());
            auto result = std::move(results.front());
            results.erase(results.begin());
            if (beforeReturn)
                beforeReturn();
            co_return result;
        }
    };

    void ensureApplication()
    {
        if (QCoreApplication::instance() != nullptr)
            return;
        static int argc = 1;
        static char name[] = "javelin-tests";
        static char* argv[] = {name, nullptr};
        static QCoreApplication application(argc, argv);
        Q_UNUSED(application);
    }

    [[nodiscard]] javelin::jmap::LiveConnectionSettings liveSettings()
    {
        return {
            .sessionUrl = "https://mail.example.test/.well-known/jmap",
            .loginEmail = "login@example.test",
            .apiKey = "secret",
        };
    }

    [[nodiscard]] javelin::jmap::api::Session session(const std::uint64_t maxObjectsInGet)
    {
        javelin::jmap::api::Session value{
            .username = "login@example.test",
            .apiUrl = "https://mail.example.test/jmap",
            .downloadUrl = "https://mail.example.test/download/{accountId}/{blobId}/{name}",
            .uploadUrl = "https://mail.example.test/upload/{accountId}",
            .eventSourceUrl = std::nullopt,
            .state = "session-state",
            .capabilities =
                {
                    .core = true,
                    .coreDetails =
                        javelin::jmap::api::CoreCapability{
                            .maxSizeUpload = 50000000,
                            .maxConcurrentUpload = 4,
                            .maxSizeRequest = 10000000,
                            .maxConcurrentRequests = 4,
                            .maxCallsInRequest = 16,
                            .maxObjectsInGet = maxObjectsInGet,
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
        value.accounts.emplace(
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
        return value;
    }

    [[nodiscard]] javelin::jmap::domain::Mailbox mailbox(const std::string& id,
                                                         const std::string& role)
    {
        return {
            .id = id,
            .name = role,
            .parentId = std::nullopt,
            .role = role,
            .sortOrder = 0,
            .totalEmails = 0,
            .unreadEmails = 0,
            .totalThreads = 0,
            .unreadThreads = 0,
            .isSubscribed = true,
            .myRights = {},
        };
    }

    [[nodiscard]] javelin::jmap::domain::Email email(const std::string& id,
                                                     std::vector<std::string> mailboxIds)
    {
        return {
            .id = id,
            .blobId = id + "-blob",
            .threadId = id + "-thread",
            .mailboxIds = std::move(mailboxIds),
            .keywords = {"$seen"},
            .size = 42,
            .receivedAt = "2026-11-28T00:00:00Z",
            .sentAt = std::nullopt,
            .messageId = {"<" + id + "@example.test>"},
            .inReplyTo = {},
            .references = {},
            .hasAttachment = false,
            .subject = "Scheduled " + id,
            .from = {{.name = "Sender", .email = "sender@example.invalid"}},
            .to = {{.name = std::nullopt, .email = "to@example.invalid"}},
            .cc = {},
            .bcc = {},
            .replyTo = {},
            .preview = std::nullopt,
        };
    }

    [[nodiscard]] javelin::jmap::cache::SubmissionRecord
    pendingSubmission(const std::string& submissionId, const std::string& emailId,
                      const std::string& sendAt)
    {
        return {
            .accountId = accountId,
            .submissionId = submissionId,
            .emailId = emailId,
            .threadId = emailId + "-thread",
            .identityId = "identity-1",
            .sendAt = sendAt,
            .undoStatus = javelin::jmap::cache::SubmissionUndoStatus::Pending,
            .deliveryStatusJson = std::nullopt,
        };
    }

    struct Fixture
    {
        explicit Fixture(const std::uint64_t maxObjectsInGet = 50)
        {
            ensureApplication();
            REQUIRE(directory.isValid());
            auto opened = DatabaseConnection::open({
                .connectionName =
                    QStringLiteral("scheduled-send-test-%1").arg(reinterpret_cast<quintptr>(this)),
                .databasePath = directory.filePath(QStringLiteral("cache.sqlite3")),
            });
            REQUIRE(std::holds_alternative<DatabaseConnection>(opened));
            connection.emplace(std::get<DatabaseConnection>(std::move(opened)));

            javelin::jmap::cache::SessionRepository sessions{*connection};
            REQUIRE_FALSE(sessions.replace(accountId, session(maxObjectsInGet)).has_value());
            javelin::jmap::cache::MailboxRepository mailboxes{*connection};
            REQUIRE_FALSE(
                mailboxes
                    .replaceAll(accountId, {mailbox("drafts", "drafts"), mailbox("sent", "sent")})
                    .has_value());
            javelin::jmap::cache::EmailRepository emails{*connection};
            REQUIRE_FALSE(
                emails
                    .upsertMany(accountId, {email("email-1", {"sent"}), email("email-2", {"sent"})})
                    .has_value());
            javelin::jmap::cache::SyncStateRepository states{*connection};
            REQUIRE_FALSE(
                states
                    .upsert(
                        {.accountId = accountId, .objectType = "EmailSubmission", .queryKey = {}},
                        "submission-1")
                    .has_value());
            methodTransport.emplace(transport);
            service.emplace(*connection, *methodTransport);
        }

        void storeSubmissions(const std::vector<javelin::jmap::cache::SubmissionRecord>& records)
        {
            auto transactionResult = javelin::jmap::cache::DatabaseTransaction::begin(
                *connection, QStringLiteral("Seed submissions"));
            REQUIRE(std::holds_alternative<javelin::jmap::cache::DatabaseTransaction>(
                transactionResult));
            auto transaction =
                std::get<javelin::jmap::cache::DatabaseTransaction>(std::move(transactionResult));
            javelin::jmap::cache::SubmissionRepository submissions{*connection};
            for (const auto& record : records)
                REQUIRE_FALSE(submissions.upsert(transaction, record).has_value());
            REQUIRE_FALSE(transaction.commit().has_value());
        }

        [[nodiscard]] std::vector<std::string> scheduledEmailIds() const
        {
            const javelin::jmap::cache::ScheduledSendReadRepository reads{
                javelin::jmap::cache::DatabaseReadView{*connection}};
            const auto result = reads.listScheduledEmailIds(accountId);
            REQUIRE(std::holds_alternative<std::vector<std::string>>(result));
            return std::get<std::vector<std::string>>(result);
        }

        [[nodiscard]] std::optional<javelin::jmap::cache::SubmissionRecord>
        submission(const std::string& submissionId)
        {
            javelin::jmap::cache::SubmissionRepository submissions{*connection};
            const auto result = submissions.find(accountId, submissionId);
            REQUIRE(std::holds_alternative<std::optional<javelin::jmap::cache::SubmissionRecord>>(
                result));
            return std::get<std::optional<javelin::jmap::cache::SubmissionRecord>>(result);
        }

        [[nodiscard]] javelin::jmap::domain::Email cachedEmail(const std::string& emailId)
        {
            javelin::jmap::cache::EmailRepository emails{*connection};
            const auto result = emails.find(accountId, emailId);
            REQUIRE(std::holds_alternative<std::optional<javelin::jmap::domain::Email>>(result));
            const auto& found = std::get<std::optional<javelin::jmap::domain::Email>>(result);
            REQUIRE(found.has_value());
            return *found;
        }

        [[nodiscard]] std::vector<javelin::jmap::sync::MutationRecord>
        submissionMutations(const MutationStatus status)
        {
            javelin::jmap::sync::MutationJournalRepository journal{*connection};
            const auto result = journal.listByStatus(
                {.accountId = accountId, .dataType = "EmailSubmission"}, status, 64);
            REQUIRE(
                std::holds_alternative<std::vector<javelin::jmap::sync::MutationRecord>>(result));
            return std::get<std::vector<javelin::jmap::sync::MutationRecord>>(result);
        }

        [[nodiscard]] std::vector<javelin::jmap::sync::EmailMutationRecord>
        emailMutations(const std::string& emailId)
        {
            javelin::jmap::sync::EmailMutationJournal journal{*connection};
            const auto result = journal.listForEmail(accountId, emailId);
            REQUIRE(std::holds_alternative<std::vector<javelin::jmap::sync::EmailMutationRecord>>(
                result));
            return std::get<std::vector<javelin::jmap::sync::EmailMutationRecord>>(result);
        }

        [[nodiscard]] std::optional<std::string> submissionState()
        {
            javelin::jmap::cache::SyncStateRepository states{*connection};
            const auto result = states.find(
                {.accountId = accountId, .objectType = "EmailSubmission", .queryKey = {}});
            REQUIRE(std::holds_alternative<std::optional<javelin::jmap::cache::SyncStateRecord>>(
                result));
            const auto& record =
                std::get<std::optional<javelin::jmap::cache::SyncStateRecord>>(result);
            if (!record.has_value())
                return std::nullopt;
            return record->stateToken;
        }

        QTemporaryDir directory;
        std::optional<DatabaseConnection> connection;
        FakeTransport transport;
        std::optional<javelin::jmap::api::HttpJmapMethodTransport> methodTransport;
        std::optional<javelin::jmap::submission::ScheduledSendService> service;
    };

    [[nodiscard]] javelin::jmap::api::HttpResponse response(const std::string& methodResponses)
    {
        return {
            .statusCode = 200,
            .body = QByteArray::fromStdString(R"({"methodResponses":[)" + methodResponses +
                                              R"(],"sessionState":"session-state"})"),
        };
    }

    [[nodiscard]] std::string submissionJson(const std::string& id, const std::string& emailId,
                                             const std::string& sendAt,
                                             const std::string& undoStatus = "pending")
    {
        return R"({"id":")" + id + R"(","identityId":"identity-1","emailId":")" + emailId +
               R"(","threadId":")" + emailId + R"(-thread","sendAt":")" + sendAt +
               R"(","undoStatus":")" + undoStatus + R"("})";
    }

    // One page of the pending submission read: EmailSubmission/query plus its back-referenced get.
    [[nodiscard]] javelin::jmap::api::HttpResponse
    pendingPage(const std::string& queryState, const std::string& state, std::uint64_t position,
                std::uint64_t total, const std::vector<std::pair<std::string, std::string>>& ids,
                const std::vector<std::string>& submissions)
    {
        std::string idList;
        for (const auto& [id, ignored] : ids)
            idList += (idList.empty() ? "\"" : ",\"") + id + "\"";
        std::string list;
        for (const auto& submission : submissions)
            list += (list.empty() ? "" : ",") + submission;
        return response(
            R"(["EmailSubmission/query",{"accountId":"account-1","queryState":")" + queryState +
            R"(","canCalculateChanges":false,"position":)" + std::to_string(position) +
            R"(,"total":)" + std::to_string(total) + R"(,"ids":[)" + idList +
            R"(]},"pending-query"],["EmailSubmission/get",{"accountId":"account-1","state":")" +
            state + R"(","list":[)" + list + R"(],"notFound":[]},"pending-get"])");
    }

    [[nodiscard]] javelin::jmap::api::HttpResponse
    singlePendingPage(const std::string& state, const std::vector<std::string>& submissionIds,
                      const std::vector<std::string>& submissions)
    {
        std::vector<std::pair<std::string, std::string>> ids;
        for (const auto& id : submissionIds)
            ids.emplace_back(id, std::string{});
        return pendingPage("query-1", state, 0, submissionIds.size(), ids, submissions);
    }

    [[nodiscard]] javelin::jmap::api::HttpResponse
    createdLookup(const std::string& state, const std::vector<std::string>& submissions)
    {
        std::string ids;
        std::string list;
        for (const auto& submission : submissions)
            list += (list.empty() ? "" : ",") + submission;
        return response(
            R"(["EmailSubmission/query",{"accountId":"account-1","queryState":"query-created","canCalculateChanges":false,"position":0,"total":)" +
            std::to_string(submissions.size()) +
            R"(,"ids":[]},"created-query"],["EmailSubmission/get",{"accountId":"account-1","state":")" +
            state + R"(","list":[)" + list + R"(],"notFound":[]},"created-get"])");
    }

    [[nodiscard]] javelin::jmap::api::HttpResponse cancelAccepted()
    {
        return response(
            R"(["EmailSubmission/set",{"accountId":"account-1","oldState":"submission-1","newState":"submission-2","created":{},"notCreated":{},"updated":{"submission-1":null},"notUpdated":{}},"cancel-send"],["Email/set",{"accountId":"account-1","oldState":"email-1","newState":"email-2","created":{},"updated":{"email-1":null},"destroyed":[],"notCreated":{},"notUpdated":{},"notDestroyed":{}},"cancel-send"])");
    }

    [[nodiscard]] javelin::jmap::api::HttpResponse
    cancelRefused(const std::string& type = "cannotUnsend")
    {
        return response(
            R"(["EmailSubmission/set",{"accountId":"account-1","oldState":"submission-1","newState":"submission-1","created":{},"notCreated":{},"updated":{},"notUpdated":{"submission-1":{"type":")" +
            type + R"("}}},"cancel-send"])");
    }

    [[nodiscard]] javelin::jmap::api::TransportError lostResponse()
    {
        return {
            .code = javelin::jmap::api::TransportErrorCode::NetworkFailure,
            .message = "Connection closed after dispatch",
        };
    }

    [[nodiscard]] javelin::jmap::submission::CancelScheduledSendRequest cancelRequest()
    {
        return {.accountId = accountId, .submissionId = "submission-1"};
    }

    void queueUnknownCreate(DatabaseConnection& connection, const std::string& emailId,
                            const MutationStatus emailStatus)
    {
        // The durable shape ComposeService leaves when a send's outcome is lost in transit:
        // the Email moved to Sent and a companion EmailSubmission create in one group.
        javelin::jmap::sync::EmailMutationJournal emailJournal{connection};
        const javelin::jmap::sync::EmailMutationRecord emailMutation{
            .mutationId = "send-email-" + emailId,
            .operationGroupId = "send-group-" + emailId,
            .accountId = accountId,
            .status = MutationStatus::Pending,
            .patch =
                {
                    .emailId = emailId,
                    .addMailboxIds = {"sent"},
                    .removeMailboxIds = {"drafts"},
                    .addKeywords = {},
                    .removeKeywords = {"$draft"},
                    .destroy = false,
                },
            .baseMailboxIds = std::vector<std::string>{"drafts"},
            .baseKeywords = std::vector<std::string>{"$draft"},
            .baseState = std::nullopt,
            .acceptedState = std::nullopt,
            .errorJson = std::nullopt,
        };
        const std::array companion{javelin::jmap::sync::MutationRecord{
            .mutationId = "send-submission-" + emailId,
            .operationGroupId = "send-group-" + emailId,
            .domain = {.accountId = accountId, .dataType = "EmailSubmission"},
            .objectId = "send",
            .mutationKind = "email_submission_create",
            .status = MutationStatus::Pending,
            .payloadJson = R"({"emailId":")" + emailId + R"("})",
            .baseState = "submission-1",
            .acceptedState = std::nullopt,
            .errorJson = std::nullopt,
        }};
        REQUIRE_FALSE(emailJournal.queueGroup(emailMutation, email(emailId, {"sent"}), companion)
                          .has_value());
        javelin::jmap::sync::MutationJournalRepository journal{connection};
        REQUIRE_FALSE(
            journal.transition("send-submission-" + emailId, MutationStatus::InFlight).has_value());
        REQUIRE_FALSE(
            journal.transition("send-email-" + emailId, MutationStatus::InFlight).has_value());
        // A restart turns every in-flight mutation into an unknown outcome.
        const auto recovered = journal.recoverInFlight();
        REQUIRE(std::holds_alternative<std::size_t>(recovered));
        if (emailStatus != MutationStatus::Unknown)
            REQUIRE_FALSE(journal.transition("send-email-" + emailId, emailStatus).has_value());
    }
} // namespace

TEST_CASE("scheduled send refresh replaces the cached pending set in pages",
          "[jmap][submission][scheduled]")
{
    Fixture fixture{1};
    fixture.storeSubmissions({
        pendingSubmission("submission-stale", "email-2", "2026-11-29T08:00:00Z"),
        {
            .accountId = accountId,
            .submissionId = "submission-sent",
            .emailId = "email-2",
            .threadId = "email-2-thread",
            .identityId = "identity-1",
            .sendAt = "2026-11-27T08:00:00Z",
            .undoStatus = javelin::jmap::cache::SubmissionUndoStatus::Final,
            .deliveryStatusJson = std::nullopt,
        },
    });
    fixture.transport.results = {
        pendingPage("query-1", "submission-5", 0, 2, {{"submission-1", ""}},
                    {submissionJson("submission-1", "email-1", "2026-12-02T09:00:00Z")}),
        pendingPage("query-1", "submission-5", 1, 2, {{"submission-2", ""}},
                    {submissionJson("submission-2", "email-2", "2026-12-01T09:00:00Z")}),
    };

    const auto result =
        QCoro::waitFor(fixture.service->refresh(liveSettings(), std::string{accountId}));

    REQUIRE(std::holds_alternative<javelin::jmap::submission::ScheduledSendRefreshSummary>(result));
    CHECK(std::get<javelin::jmap::submission::ScheduledSendRefreshSummary>(result).scheduledCount ==
          2);
    REQUIRE(fixture.transport.requests.size() == 2);
    CHECK(fixture.transport.requests.at(0).body.contains(R"("undoStatus":"pending")"));
    CHECK(fixture.transport.requests.at(0).body.contains(R"("limit":1)"));
    CHECK(fixture.transport.requests.at(1).body.contains(R"("position":1)"));
    // Earliest release first.
    CHECK(fixture.scheduledEmailIds() == std::vector<std::string>{"email-2", "email-1"});
    CHECK_FALSE(fixture.submission("submission-stale").has_value());
    const auto sent = fixture.submission("submission-sent");
    REQUIRE(sent.has_value());
    CHECK(sent->undoStatus == javelin::jmap::cache::SubmissionUndoStatus::Final);
    const auto scheduled = fixture.submission("submission-1");
    REQUIRE(scheduled.has_value());
    CHECK(scheduled->sendAt == std::optional<std::string>{"2026-12-02T09:00:00Z"});
    CHECK(scheduled->identityId == std::optional<std::string>{"identity-1"});
    CHECK(fixture.submissionState() == std::optional<std::string>{"submission-5"});
}

TEST_CASE("scheduled send refresh restarts when the server changes between pages",
          "[jmap][submission][scheduled]")
{
    Fixture fixture{1};
    fixture.transport.results = {
        pendingPage("query-1", "submission-5", 0, 2, {{"submission-1", ""}},
                    {submissionJson("submission-1", "email-1", "2026-12-02T09:00:00Z")}),
        pendingPage("query-2", "submission-6", 1, 1, {}, {}),
        pendingPage("query-2", "submission-6", 0, 1, {{"submission-2", ""}},
                    {submissionJson("submission-2", "email-2", "2026-12-01T09:00:00Z")}),
    };

    const auto result =
        QCoro::waitFor(fixture.service->refresh(liveSettings(), std::string{accountId}));

    REQUIRE(std::holds_alternative<javelin::jmap::submission::ScheduledSendRefreshSummary>(result));
    CHECK(fixture.transport.requests.size() == 3);
    CHECK(fixture.scheduledEmailIds() == std::vector<std::string>{"email-2"});
    CHECK(fixture.submissionState() == std::optional<std::string>{"submission-6"});
}

TEST_CASE("scheduled send refresh superseded by a submission mutation is repeated",
          "[jmap][submission][scheduled][consistency]")
{
    Fixture fixture;
    fixture.storeSubmissions(
        {pendingSubmission("submission-1", "email-1", "2026-12-02T09:00:00Z")});
    fixture.transport.results = {
        singlePendingPage("submission-5", {}, {}),
        singlePendingPage("submission-6", {"submission-1"},
                          {submissionJson("submission-1", "email-1", "2026-12-02T09:00:00Z")}),
    };
    bool advanced = false;
    fixture.transport.beforeReturn = [&fixture, &advanced]
    {
        if (advanced)
            return;
        advanced = true;
        // A submission mutation accepted while the first read is in flight makes it stale.
        javelin::jmap::sync::ConsistencyDomainRepository domains{*fixture.connection};
        REQUIRE(std::holds_alternative<std::uint64_t>(
            domains.advanceMutation({.accountId = accountId, .dataType = "EmailSubmission"})));
    };

    const auto result =
        QCoro::waitFor(fixture.service->refresh(liveSettings(), std::string{accountId}));

    REQUIRE(std::holds_alternative<javelin::jmap::submission::ScheduledSendRefreshSummary>(result));
    CHECK(fixture.transport.requests.size() == 2);
    // The stale empty snapshot never removed the scheduled send.
    CHECK(fixture.scheduledEmailIds() == std::vector<std::string>{"email-1"});
    CHECK(fixture.submissionState() == std::optional<std::string>{"submission-6"});
}

TEST_CASE("scheduled send refresh requires the submission capability",
          "[jmap][submission][scheduled]")
{
    Fixture fixture;
    auto unsupported = session(50);
    unsupported.capabilities.submission = false;
    unsupported.accounts.at(accountId).accountCapabilities.submission = std::nullopt;
    javelin::jmap::cache::SessionRepository sessions{*fixture.connection};
    REQUIRE_FALSE(sessions.replace(accountId, unsupported).has_value());

    const auto result =
        QCoro::waitFor(fixture.service->refresh(liveSettings(), std::string{accountId}));

    REQUIRE(std::holds_alternative<javelin::jmap::OperationError>(result));
    CHECK(std::get<javelin::jmap::OperationError>(result).code ==
          javelin::jmap::OperationErrorCode::UnsupportedCapability);
    CHECK(fixture.transport.requests.empty());
}

TEST_CASE("cancelling a scheduled send returns its Email to Drafts",
          "[jmap][submission][scheduled][consistency]")
{
    Fixture fixture;
    fixture.storeSubmissions(
        {pendingSubmission("submission-1", "email-1", "2026-12-02T09:00:00Z")});
    CHECK(fixture.scheduledEmailIds() == std::vector<std::string>{"email-1"});
    fixture.transport.results = {cancelAccepted()};
    fixture.transport.beforeReturn = [&fixture]
    {
        // Projected while the cancellation is in flight.
        CHECK(fixture.scheduledEmailIds().empty());
        const auto projected = fixture.cachedEmail("email-1");
        CHECK(projected.mailboxIds == std::vector<std::string>{"drafts"});
        CHECK(std::ranges::contains(projected.keywords, "$draft"));
        CHECK(fixture.submissionMutations(MutationStatus::InFlight).size() == 1);
    };

    const auto result = QCoro::waitFor(fixture.service->cancel(liveSettings(), cancelRequest()));

    REQUIRE(std::holds_alternative<javelin::jmap::submission::CancelScheduledSendSummary>(result));
    const auto& summary = std::get<javelin::jmap::submission::CancelScheduledSendSummary>(result);
    CHECK(summary.emailId == "email-1");
    CHECK(summary.affectedMailboxIds == std::vector<std::string>{"drafts", "sent"});
    REQUIRE(fixture.transport.requests.size() == 1);
    const auto& body = fixture.transport.requests.front().body;
    CHECK(body.contains(R"("update":{"submission-1":{"undoStatus":"canceled"}})"));
    CHECK(body.contains(R"("mailboxIds/drafts":true)"));
    CHECK(body.contains(R"("mailboxIds/sent":null)"));
    CHECK(body.contains(R"("keywords/$draft":true)"));

    const auto canceled = fixture.submission("submission-1");
    REQUIRE(canceled.has_value());
    CHECK(canceled->undoStatus == javelin::jmap::cache::SubmissionUndoStatus::Canceled);
    CHECK(fixture.scheduledEmailIds().empty());
    CHECK(fixture.cachedEmail("email-1").mailboxIds == std::vector<std::string>{"drafts"});
    CHECK(fixture.submissionState() == std::optional<std::string>{"submission-2"});
    CHECK(fixture.submissionMutations(MutationStatus::InFlight).empty());
    CHECK(fixture.emailMutations("email-1").empty());
}

TEST_CASE("a cancellation refused with cannotUnsend restores the sent message",
          "[jmap][submission][scheduled][consistency]")
{
    Fixture fixture;
    fixture.storeSubmissions(
        {pendingSubmission("submission-1", "email-1", "2026-12-02T09:00:00Z")});
    fixture.transport.results = {cancelRefused()};

    const auto result = QCoro::waitFor(fixture.service->cancel(liveSettings(), cancelRequest()));

    REQUIRE(std::holds_alternative<javelin::jmap::OperationError>(result));
    CHECK(std::get<javelin::jmap::OperationError>(result).code ==
          javelin::jmap::OperationErrorCode::Conflict);
    CHECK(std::get<javelin::jmap::OperationError>(result).message.contains(
        QStringLiteral("already been sent")));
    // cannotUnsend proves the message was released, so it leaves the scheduled list.
    CHECK(fixture.scheduledEmailIds().empty());
    const auto released = fixture.submission("submission-1");
    REQUIRE(released.has_value());
    CHECK(released->undoStatus == javelin::jmap::cache::SubmissionUndoStatus::Final);
    const auto restored = fixture.cachedEmail("email-1");
    CHECK(restored.mailboxIds == std::vector<std::string>{"sent"});
    CHECK_FALSE(std::ranges::contains(restored.keywords, "$draft"));
    CHECK(fixture.emailMutations("email-1").empty());
    for (const auto status :
         {MutationStatus::Pending, MutationStatus::InFlight, MutationStatus::Unknown})
        CHECK(fixture.submissionMutations(status).empty());
}

TEST_CASE("a refused cancellation undoes only its own Email change",
          "[jmap][submission][scheduled][consistency]")
{
    Fixture fixture;
    fixture.storeSubmissions(
        {pendingSubmission("submission-1", "email-1", "2026-12-02T09:00:00Z")});
    fixture.transport.results = {cancelRefused("forbidden")};
    fixture.transport.beforeReturn = [&fixture]
    {
        // While the cancellation is in flight an Email refresh flags the message and the user
        // marks it answered.
        auto refreshed = fixture.cachedEmail("email-1");
        refreshed.keywords.push_back("$flagged");
        javelin::jmap::cache::EmailRepository emails{*fixture.connection};
        REQUIRE_FALSE(emails.upsertMany(accountId, {refreshed}).has_value());
        const javelin::jmap::sync::EmailMutationRecord answered{
            .mutationId = "answer-email-1",
            .operationGroupId = std::nullopt,
            .accountId = accountId,
            .status = MutationStatus::Pending,
            .patch =
                {
                    .emailId = "email-1",
                    .addMailboxIds = {},
                    .removeMailboxIds = {},
                    .addKeywords = {"$answered"},
                    .removeKeywords = {},
                    .destroy = false,
                },
            .baseMailboxIds = refreshed.mailboxIds,
            .baseKeywords = refreshed.keywords,
            .baseState = std::nullopt,
            .acceptedState = std::nullopt,
            .errorJson = std::nullopt,
        };
        javelin::jmap::sync::EmailMutationJournal journal{*fixture.connection};
        REQUIRE_FALSE(
            journal
                .queue(answered, javelin::jmap::sync::projectEmailMutations(refreshed, {answered}))
                .has_value());
    };

    const auto result = QCoro::waitFor(fixture.service->cancel(liveSettings(), cancelRequest()));

    REQUIRE(std::holds_alternative<javelin::jmap::OperationError>(result));
    CHECK(std::get<javelin::jmap::OperationError>(result).code ==
          javelin::jmap::OperationErrorCode::Conflict);
    CHECK(fixture.scheduledEmailIds() == std::vector<std::string>{"email-1"});
    const auto restored = fixture.cachedEmail("email-1");
    CHECK(restored.mailboxIds == std::vector<std::string>{"sent"});
    CHECK(restored.keywords == std::vector<std::string>{"$answered", "$flagged", "$seen"});
    const auto remaining = fixture.emailMutations("email-1");
    REQUIRE(remaining.size() == 1);
    CHECK(remaining.front().mutationId == "answer-email-1");
    for (const auto status :
         {MutationStatus::Pending, MutationStatus::InFlight, MutationStatus::Unknown})
        CHECK(fixture.submissionMutations(status).empty());
}

TEST_CASE("an ambiguous cancellation stays projected until refresh settles it",
          "[jmap][submission][scheduled][consistency]")
{
    Fixture fixture;
    fixture.storeSubmissions(
        {pendingSubmission("submission-1", "email-1", "2026-12-02T09:00:00Z")});
    fixture.transport.results = {lostResponse()};

    const auto result = QCoro::waitFor(fixture.service->cancel(liveSettings(), cancelRequest()));

    REQUIRE(std::holds_alternative<javelin::jmap::OperationError>(result));
    CHECK(fixture.submissionMutations(MutationStatus::Unknown).size() == 1);
    CHECK(fixture.scheduledEmailIds().empty());
    CHECK(fixture.cachedEmail("email-1").mailboxIds == std::vector<std::string>{"drafts"});
    REQUIRE(fixture.emailMutations("email-1").size() == 1);
    CHECK(fixture.emailMutations("email-1").front().status == MutationStatus::Unknown);

    const auto again = QCoro::waitFor(fixture.service->cancel(liveSettings(), cancelRequest()));
    REQUIRE(std::holds_alternative<javelin::jmap::OperationError>(again));
    CHECK(std::get<javelin::jmap::OperationError>(again).code ==
          javelin::jmap::OperationErrorCode::Conflict);
    REQUIRE(fixture.transport.requests.size() == 1);

    SECTION("a submission still pending at the same state is cancelled again")
    {
        fixture.transport.results = {
            singlePendingPage("submission-1", {"submission-1"},
                              {submissionJson("submission-1", "email-1", "2026-12-02T09:00:00Z")}),
            cancelAccepted(),
        };
        fixture.transport.beforeReturn = [&fixture]
        {
            if (fixture.transport.requests.size() != 3)
                return;
            // The resubmission keeps the cancellation projected while it is in flight.
            CHECK(fixture.scheduledEmailIds().empty());
            CHECK(fixture.submissionMutations(MutationStatus::InFlight).size() == 1);
            CHECK(fixture.cachedEmail("email-1").mailboxIds == std::vector<std::string>{"drafts"});
        };
        const auto refreshed =
            QCoro::waitFor(fixture.service->refresh(liveSettings(), std::string{accountId}));
        REQUIRE(std::holds_alternative<javelin::jmap::submission::ScheduledSendRefreshSummary>(
            refreshed));
        const auto& summary =
            std::get<javelin::jmap::submission::ScheduledSendRefreshSummary>(refreshed);
        CHECK(summary.scheduledCount == 0);
        CHECK(summary.affectedMailboxIds == std::vector<std::string>{"drafts", "sent"});
        REQUIRE(fixture.transport.requests.size() == 3);
        const auto& body = fixture.transport.requests.back().body;
        CHECK(body.contains(R"("update":{"submission-1":{"undoStatus":"canceled"}})"));
        CHECK(body.contains(R"("mailboxIds/drafts":true)"));
        CHECK(body.contains(R"("mailboxIds/sent":null)"));
        CHECK(body.contains(R"("keywords/$draft":true)"));
        const auto canceled = fixture.submission("submission-1");
        REQUIRE(canceled.has_value());
        CHECK(canceled->undoStatus == javelin::jmap::cache::SubmissionUndoStatus::Canceled);
        CHECK(fixture.scheduledEmailIds().empty());
        CHECK(fixture.cachedEmail("email-1").mailboxIds == std::vector<std::string>{"drafts"});
        CHECK(fixture.emailMutations("email-1").empty());
        for (const auto status :
             {MutationStatus::Pending, MutationStatus::InFlight, MutationStatus::Unknown})
            CHECK(fixture.submissionMutations(status).empty());
    }

    SECTION("a resubmission whose outcome is lost again stays projected")
    {
        fixture.transport.results = {
            singlePendingPage("submission-3", {"submission-1"},
                              {submissionJson("submission-1", "email-1", "2026-12-02T09:00:00Z")}),
            lostResponse(),
        };
        const auto refreshed =
            QCoro::waitFor(fixture.service->refresh(liveSettings(), std::string{accountId}));
        REQUIRE(std::holds_alternative<javelin::jmap::submission::ScheduledSendRefreshSummary>(
            refreshed));
        CHECK(fixture.transport.requests.size() == 3);
        CHECK(fixture.submissionMutations(MutationStatus::Unknown).size() == 1);
        CHECK(fixture.scheduledEmailIds().empty());
        REQUIRE(fixture.emailMutations("email-1").size() == 1);
        CHECK(fixture.emailMutations("email-1").front().status == MutationStatus::Unknown);
        CHECK(fixture.cachedEmail("email-1").mailboxIds == std::vector<std::string>{"drafts"});
    }

    SECTION("a resubmission refused with cannotUnsend releases the message")
    {
        fixture.transport.results = {
            singlePendingPage("submission-1", {"submission-1"},
                              {submissionJson("submission-1", "email-1", "2026-12-02T09:00:00Z")}),
            cancelRefused(),
        };
        const auto refreshed =
            QCoro::waitFor(fixture.service->refresh(liveSettings(), std::string{accountId}));
        REQUIRE(std::holds_alternative<javelin::jmap::submission::ScheduledSendRefreshSummary>(
            refreshed));
        CHECK(fixture.scheduledEmailIds().empty());
        const auto released = fixture.submission("submission-1");
        REQUIRE(released.has_value());
        CHECK(released->undoStatus == javelin::jmap::cache::SubmissionUndoStatus::Final);
        CHECK(fixture.cachedEmail("email-1").mailboxIds == std::vector<std::string>{"sent"});
        CHECK(fixture.emailMutations("email-1").empty());
        CHECK(fixture.submissionMutations(MutationStatus::Unknown).empty());
    }

    SECTION("the server no longer holds it pending")
    {
        fixture.transport.results = {singlePendingPage("submission-2", {}, {})};
        const auto refreshed =
            QCoro::waitFor(fixture.service->refresh(liveSettings(), std::string{accountId}));
        REQUIRE(std::holds_alternative<javelin::jmap::submission::ScheduledSendRefreshSummary>(
            refreshed));
        CHECK(std::get<javelin::jmap::submission::ScheduledSendRefreshSummary>(refreshed)
                  .settledUnknownCount == 1);
        CHECK(fixture.transport.requests.size() == 2);
        CHECK(fixture.submissionMutations(MutationStatus::Unknown).empty());
        CHECK_FALSE(fixture.submission("submission-1").has_value());
        CHECK(fixture.scheduledEmailIds().empty());
    }
}

TEST_CASE("a cancellation lost in a crash is resubmitted by refresh",
          "[jmap][submission][scheduled][consistency]")
{
    Fixture fixture;
    fixture.storeSubmissions(
        {pendingSubmission("submission-1", "email-1", "2026-12-02T09:00:00Z")});
    fixture.transport.results = {lostResponse()};
    fixture.transport.beforeReturn = [&fixture]
    {
        // The daemon stops while the request is in flight.
        javelin::jmap::sync::MutationJournalRepository journal{*fixture.connection};
        REQUIRE(std::holds_alternative<std::size_t>(journal.recoverInFlight()));
    };
    const auto result = QCoro::waitFor(fixture.service->cancel(liveSettings(), cancelRequest()));
    REQUIRE(std::holds_alternative<javelin::jmap::OperationError>(result));
    REQUIRE(fixture.submissionMutations(MutationStatus::Unknown).size() == 1);

    fixture.transport.beforeReturn = nullptr;
    fixture.transport.results = {
        singlePendingPage("submission-1", {"submission-1"},
                          {submissionJson("submission-1", "email-1", "2026-12-02T09:00:00Z")}),
        cancelAccepted(),
    };
    const auto refreshed =
        QCoro::waitFor(fixture.service->refresh(liveSettings(), std::string{accountId}));

    REQUIRE(
        std::holds_alternative<javelin::jmap::submission::ScheduledSendRefreshSummary>(refreshed));
    REQUIRE(fixture.transport.requests.size() == 3);
    const auto canceled = fixture.submission("submission-1");
    REQUIRE(canceled.has_value());
    CHECK(canceled->undoStatus == javelin::jmap::cache::SubmissionUndoStatus::Canceled);
    CHECK(fixture.emailMutations("email-1").empty());
    CHECK(fixture.submissionMutations(MutationStatus::Unknown).empty());
}

TEST_CASE("a send lost in a crash is reconciled into the scheduled list",
          "[jmap][submission][scheduled][consistency]")
{
    Fixture fixture;
    queueUnknownCreate(*fixture.connection, "email-1", MutationStatus::Unknown);
    REQUIRE(fixture.submissionMutations(MutationStatus::Unknown).size() == 1);
    fixture.transport.results = {
        singlePendingPage("submission-4", {"submission-9"},
                          {submissionJson("submission-9", "email-1", "2026-12-03T09:00:00Z")}),
        createdLookup("submission-4",
                      {submissionJson("submission-9", "email-1", "2026-12-03T09:00:00Z")}),
    };

    const auto result =
        QCoro::waitFor(fixture.service->refresh(liveSettings(), std::string{accountId}));

    REQUIRE(std::holds_alternative<javelin::jmap::submission::ScheduledSendRefreshSummary>(result));
    CHECK(std::get<javelin::jmap::submission::ScheduledSendRefreshSummary>(result)
              .settledUnknownCount == 1);
    REQUIRE(fixture.transport.requests.size() == 2);
    CHECK(fixture.transport.requests.at(1).body.contains(R"("emailIds":["email-1"])"));
    CHECK(fixture.submissionMutations(MutationStatus::Unknown).empty());
    CHECK(fixture.scheduledEmailIds() == std::vector<std::string>{"email-1"});
    // The Email side reconciles through its own mutation and Email refresh.
    REQUIRE(fixture.emailMutations("email-1").size() == 1);
    CHECK(fixture.emailMutations("email-1").front().status == MutationStatus::Unknown);
}

TEST_CASE("a lost send without a submission settles with its Email",
          "[jmap][submission][scheduled][consistency]")
{
    Fixture fixture;

    SECTION("while the Email outcome is unresolved the create stays unknown")
    {
        queueUnknownCreate(*fixture.connection, "email-1", MutationStatus::Unknown);
        fixture.transport.results = {singlePendingPage("submission-4", {}, {}),
                                     createdLookup("submission-4", {})};
        const auto result =
            QCoro::waitFor(fixture.service->refresh(liveSettings(), std::string{accountId}));
        REQUIRE(
            std::holds_alternative<javelin::jmap::submission::ScheduledSendRefreshSummary>(result));
        CHECK(fixture.submissionMutations(MutationStatus::Unknown).size() == 1);
    }

    SECTION("once the Email outcome is settled the create settles too")
    {
        queueUnknownCreate(*fixture.connection, "email-1", MutationStatus::Rejected);
        fixture.transport.results = {singlePendingPage("submission-4", {}, {}),
                                     createdLookup("submission-4", {})};
        const auto result =
            QCoro::waitFor(fixture.service->refresh(liveSettings(), std::string{accountId}));
        REQUIRE(
            std::holds_alternative<javelin::jmap::submission::ScheduledSendRefreshSummary>(result));
        CHECK(std::get<javelin::jmap::submission::ScheduledSendRefreshSummary>(result)
                  .settledUnknownCount == 1);
        CHECK(fixture.submissionMutations(MutationStatus::Unknown).empty());
        CHECK(fixture.scheduledEmailIds().empty());
    }
}

TEST_CASE("message list reads carry the scheduled send", "[jmap][submission][scheduled]")
{
    Fixture fixture;
    fixture.storeSubmissions(
        {pendingSubmission("submission-1", "email-1", "2026-12-02T09:00:00Z")});
    const javelin::jmap::cache::MessageSummaryReadRepository summaries{
        javelin::jmap::cache::DatabaseReadView{*fixture.connection}};

    const auto result = summaries.listMessagesByEmailIds(accountId, {"email-1", "email-2"});

    REQUIRE(std::holds_alternative<std::vector<javelin::jmap::cache::MessageListItem>>(result));
    const auto& items = std::get<std::vector<javelin::jmap::cache::MessageListItem>>(result);
    REQUIRE(items.size() == 2);
    REQUIRE(items.at(0).scheduledSend.has_value());
    CHECK(*items.at(0).scheduledSend ==
          javelin::jmap::cache::ScheduledSend{.submissionId = "submission-1",
                                              .sendAt = "2026-12-02T09:00:00Z"});
    CHECK_FALSE(items.at(1).scheduledSend.has_value());
}
