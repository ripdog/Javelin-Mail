#include "app/MailImportService.h"
#include "app/AccountConnectionProvider.h"
#include "app/MailImportRepository.h"
#include "app/WorkScheduler.h"
#include "jmap/api/JmapMethodTransport.h"
#include "jmap/api/Session.h"
#include "jmap/api/Transport.h"
#include "jmap/cache/MailboxRepository.h"
#include "jmap/cache/SessionRepository.h"

#include <QCoroTask>

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSqlQuery>
#include <QTemporaryDir>
#include <QThread>
#include <QUuid>

#include <catch2/catch_test_macros.hpp>

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace
{
    using namespace javelin::app;
    using javelin::jmap::api::HttpRequest;
    using javelin::jmap::api::HttpResponse;
    using javelin::jmap::api::JmapMethodRequest;
    using javelin::jmap::api::JmapMethodTransportResult;
    using javelin::jmap::api::ResponseEnvelope;
    using javelin::jmap::api::TransportError;
    using javelin::jmap::api::TransportErrorCode;

    class ApplicationGuard
    {
      public:
        ApplicationGuard()
        {
            if (QCoreApplication::instance() != nullptr)
                return;
            static int argc = 1;
            static char name[] = "mail-import-service-test";
            static char* argv[]{name, nullptr};
            m_application = std::make_unique<QCoreApplication>(argc, argv);
        }

      private:
        std::unique_ptr<QCoreApplication> m_application;
    };

    [[nodiscard]] bool spinUntil(const std::function<bool()>& predicate,
                                 const qint64 timeoutMilliseconds = 3000)
    {
        QElapsedTimer timer;
        timer.start();
        while (!predicate() && timer.elapsed() < timeoutMilliseconds)
        {
            QCoreApplication::processEvents();
            QThread::msleep(1);
        }
        QCoreApplication::processEvents();
        return predicate();
    }

    [[nodiscard]] javelin::jmap::cache::DatabaseConnection openDatabase(const QString& path)
    {
        auto opened = javelin::jmap::cache::DatabaseConnection::open({
            .connectionName = QStringLiteral("mail-import-service-%1")
                                  .arg(QUuid::createUuid().toString(QUuid::WithoutBraces)),
            .databasePath = path,
        });
        if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&opened))
            FAIL(error->message.toStdString());
        return std::get<javelin::jmap::cache::DatabaseConnection>(std::move(opened));
    }

    [[nodiscard]] javelin::jmap::api::Session session()
    {
        javelin::jmap::api::Session value{
            .username = "alice@example.test",
            .apiUrl = "https://destination.example.test/jmap",
            .downloadUrl = "https://destination.example.test/download/{accountId}/{blobId}/{name}",
            .uploadUrl = "https://destination.example.test/upload/{accountId}",
            .eventSourceUrl = std::nullopt,
            .state = "session-state",
            .capabilities =
                {
                    .core = true,
                    .coreDetails =
                        javelin::jmap::api::CoreCapability{
                            .maxSizeUpload = 64 * 1024 * 1024,
                            .maxConcurrentUpload = 2,
                            .maxSizeRequest = 1024 * 1024,
                            .maxConcurrentRequests = 4,
                            .maxCallsInRequest = 8,
                            .maxObjectsInGet = 256,
                            .maxObjectsInSet = 128,
                            .collationAlgorithms = {},
                        },
                    .mail = true,
                    .submission = false,
                    .contacts = false,
                    .calendars = false,
                    .sieve = false,
                    .websocket = std::nullopt,
                },
            .accounts = {},
            .primaryAccounts = {.mailAccountId = "u1",
                                .submissionAccountId = std::nullopt,
                                .contactsAccountId = std::nullopt,
                                .calendarsAccountId = std::nullopt,
                                .sieveAccountId = std::nullopt},
        };
        value.accounts.emplace("u1", javelin::jmap::api::Account{
                                         .id = "u1",
                                         .name = "Mail",
                                         .isPersonal = true,
                                         .isReadOnly = false,
                                         .accountCapabilities =
                                             {
                                                 .mail = true,
                                                 .mailDetails =
                                                     javelin::jmap::api::MailAccountCapability{
                                                         .mayCreateTopLevelMailbox = true},
                                                 .submission = std::nullopt,
                                                 .contacts = std::nullopt,
                                                 .calendars = std::nullopt,
                                                 .sieve = false,
                                             },
                                     });
        return value;
    }

    [[nodiscard]] std::string storeSession(javelin::jmap::cache::DatabaseConnection& database)
    {
        javelin::jmap::cache::SessionRepository sessions{database};
        const auto stored = sessions.replaceForConnection("connection-a", "u1", session());
        if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&stored))
            FAIL(error->message.toStdString());
        return std::get<javelin::jmap::cache::StoredSessionAccounts>(stored)
            .accountIdsByRemoteId.at("u1");
    }

    [[nodiscard]] javelin::jmap::domain::Mailbox mailbox()
    {
        return {
            .id = "archive",
            .name = "Archive",
            .parentId = std::nullopt,
            .role = std::nullopt,
            .sortOrder = 0,
            .totalEmails = 0,
            .unreadEmails = 0,
            .totalThreads = 0,
            .unreadThreads = 0,
            .isSubscribed = true,
            .myRights = {.mayReadItems = true,
                         .mayAddItems = true,
                         .mayRemoveItems = true,
                         .maySetSeen = true,
                         .maySetKeywords = true,
                         .mayCreateChild = true,
                         .mayRename = true,
                         .mayDelete = true,
                         .maySubmit = true},
        };
    }

    class ConnectionProvider final : public AccountConnectionProvider
    {
      public:
        std::unordered_map<std::string, AccountConnectionSettings> settings;

        [[nodiscard]] std::optional<AccountConnectionSettings>
        connectionSettingsFor(std::string_view ownerAccountId) const override
        {
            const auto found = settings.find(std::string{ownerAccountId});
            return found == settings.end() ? std::nullopt : std::optional{found->second};
        }
    };

    class RecordingResourceTransport final : public javelin::jmap::api::AbstractTransport
    {
      public:
        QByteArray uploadedPayload;
        int uploadCalls = 0;
        // The content served for every blob download, or nothing for a 404.
        std::optional<QByteArray> downloadedPayload;
        // An HTTP failure status answered instead of the content.
        std::optional<int> downloadFailureStatus;
        int downloadCalls = 0;

        [[nodiscard]] QCoro::Task<javelin::jmap::api::TransportResult>
        send(HttpRequest request) override
        {
            if (request.method != javelin::jmap::api::HttpMethod::Get ||
                !request.url.path().startsWith(QStringLiteral("/download/")))
                co_return TransportError{.code = TransportErrorCode::NetworkFailure,
                                         .message = "unexpected buffered HTTP request"};
            ++downloadCalls;
            if (downloadFailureStatus.has_value())
                co_return HttpResponse{.statusCode = *downloadFailureStatus, .body = {}};
            if (!downloadedPayload.has_value())
                co_return HttpResponse{.statusCode = 404, .body = {}};
            co_return HttpResponse{.statusCode = 200, .body = *downloadedPayload};
        }

        [[nodiscard]] QCoro::Task<javelin::jmap::api::TransportResult>
        sendFromFile(HttpRequest request, QString filePath) override
        {
            ++uploadCalls;
            if (request.dispatched)
                request.dispatched();
            QFile file{filePath};
            REQUIRE(file.open(QIODevice::ReadOnly));
            uploadedPayload = file.readAll();
            const auto body =
                QStringLiteral(
                    R"({"accountId":"u1","blobId":"uploaded-blob","type":"message/rfc822","size":%1})")
                    .arg(uploadedPayload.size())
                    .toUtf8();
            co_return HttpResponse{.statusCode = 201, .body = body};
        }

        [[nodiscard]] QCoro::Task<javelin::jmap::api::TransportResult>
        sendFromDevice(HttpRequest request, QIODevice& device,
                       const std::uint64_t contentLength) override
        {
            ++uploadCalls;
            if (request.dispatched)
                request.dispatched();
            uploadedPayload = device.readAll();
            REQUIRE(uploadedPayload.size() == static_cast<qsizetype>(contentLength));
            const auto body =
                QStringLiteral(
                    R"({"accountId":"u1","blobId":"uploaded-blob","type":"message/rfc822","size":%1})")
                    .arg(uploadedPayload.size())
                    .toUtf8();
            co_return HttpResponse{.statusCode = 201, .body = body};
        }
    };

    enum class ImportBehavior
    {
        Success,
        AlreadyExistsNeedsMembership,
        DispatchedFailure,
    };

    class RecordingMethodTransport final : public javelin::jmap::api::JmapMethodTransport
    {
      public:
        ImportBehavior behavior = ImportBehavior::Success;
        int stateCalls = 0;
        int importCalls = 0;
        int existingGetCalls = 0;
        int transientStateFailuresRemaining = 0;
        int setCalls = 0;
        int changesCalls = 0;
        int candidateGetCalls = 0;
        std::string importArguments;
        std::string setArguments;
        bool membershipApplied = false;
        std::vector<std::string> reconciliationCreatedIds;
        std::string candidateBlobId = "uploaded-blob";
        std::uint64_t candidateSize = 57;

        [[nodiscard]] QCoro::Task<JmapMethodTransportResult>
        call(JmapMethodRequest request) override
        {
            REQUIRE(request.apiUrl == "https://destination.example.test/jmap");
            REQUIRE_FALSE(request.envelope.methodCalls.empty());
            const auto& method = request.envelope.methodCalls.front();

            if (method.name == "Email/get")
            {
                if (request.dispatched)
                    request.dispatched();
                if (method.arguments.find("existing-email") != std::string::npos)
                {
                    ++existingGetCalls;
                    const auto mailboxIds = membershipApplied
                                                ? R"({"old-mailbox":true,"archive":true})"
                                                : R"({"old-mailbox":true})";
                    const auto response =
                        std::string{
                            R"({"accountId":"u1","state":"existing-state","list":[{"id":"existing-email","blobId":"existing-blob","threadId":"existing-thread","mailboxIds":)"} +
                        mailboxIds +
                        R"(,"keywords":{"destination-tag":true},"size":91,"receivedAt":"2026-08-14T00:00:00Z","hasAttachment":false,"subject":"Existing","from":[],"to":[],"cc":[],"bcc":[],"replyTo":[],"preview":"Existing"}],"notFound":[]})";
                    co_return ResponseEnvelope{
                        .methodResponses = {{.name = "Email/get",
                                             .arguments = response,
                                             .callId = method.callId}},
                        .createdIds = std::nullopt,
                        .sessionState = "session-state",
                    };
                }

                bool candidateLookup = false;
                for (const auto& id : reconciliationCreatedIds)
                    candidateLookup =
                        candidateLookup || method.arguments.find(id) != std::string::npos;
                if (candidateLookup)
                {
                    ++candidateGetCalls;
                    std::string list;
                    for (const auto& id : reconciliationCreatedIds)
                    {
                        if (method.arguments.find(id) == std::string::npos)
                            continue;
                        if (!list.empty())
                            list += ',';
                        list +=
                            std::string{R"({"id":")"} + id + R"(","blobId":")" + candidateBlobId +
                            R"(","threadId":"candidate-thread","mailboxIds":{"archive":true},"keywords":{},"size":)" +
                            std::to_string(candidateSize) +
                            R"(,"receivedAt":"2026-08-22T00:00:00Z","hasAttachment":false,"subject":"Imported","from":[],"to":[],"cc":[],"bcc":[],"replyTo":[],"preview":"Imported"})";
                    }
                    co_return ResponseEnvelope{
                        .methodResponses = {{
                            .name = "Email/get",
                            .arguments =
                                std::string{
                                    R"({"accountId":"u1","state":"reconciled-state","list":[)"} +
                                list + R"(],"notFound":[]})",
                            .callId = method.callId,
                        }},
                        .createdIds = std::nullopt,
                        .sessionState = "session-state",
                    };
                }

                ++stateCalls;
                if (transientStateFailuresRemaining > 0)
                {
                    --transientStateFailuresRemaining;
                    co_return TransportError{.code = TransportErrorCode::NetworkFailure,
                                             .message = "temporary state lookup failure"};
                }
                co_return ResponseEnvelope{
                    .methodResponses = {{
                        .name = "Email/get",
                        .arguments =
                            R"({"accountId":"u1","state":"state-1","list":[],"notFound":[]})",
                        .callId = method.callId,
                    }},
                    .createdIds = std::nullopt,
                    .sessionState = "session-state",
                };
            }

            if (method.name == "Email/import")
            {
                ++importCalls;
                importArguments = method.arguments;
                if (request.dispatched)
                    request.dispatched();
                if (behavior == ImportBehavior::DispatchedFailure)
                {
                    co_return TransportError{.code = TransportErrorCode::NetworkFailure,
                                             .message = "connection lost after import dispatch"};
                }
                const auto arguments =
                    QJsonDocument::fromJson(QByteArray::fromStdString(method.arguments)).object();
                const auto emails = arguments.value(QStringLiteral("emails")).toObject();
                REQUIRE(emails.size() == 1);
                const auto creationId = emails.begin().key();
                if (behavior == ImportBehavior::AlreadyExistsNeedsMembership)
                {
                    const auto response =
                        QStringLiteral(
                            R"({"accountId":"u1","oldState":"state-1","newState":"state-1","created":{},"notCreated":{"%1":{"type":"alreadyExists","existingId":"existing-email","properties":[]}}})")
                            .arg(creationId)
                            .toStdString();
                    co_return ResponseEnvelope{
                        .methodResponses = {{.name = "Email/import",
                                             .arguments = response,
                                             .callId = method.callId}},
                        .createdIds = std::nullopt,
                        .sessionState = "session-state",
                    };
                }
                const auto response =
                    QStringLiteral(
                        R"({"accountId":"u1","oldState":"state-1","newState":"state-2","created":{"%1":{"id":"created-email","blobId":"uploaded-blob","threadId":"created-thread","size":57}},"notCreated":{}})")
                        .arg(creationId)
                        .toStdString();
                co_return ResponseEnvelope{
                    .methodResponses = {{.name = "Email/import",
                                         .arguments = response,
                                         .callId = method.callId}},
                    .createdIds = std::nullopt,
                    .sessionState = "session-state",
                };
            }

            if (method.name == "Email/set")
            {
                ++setCalls;
                setArguments = method.arguments;
                membershipApplied = true;
                if (request.dispatched)
                    request.dispatched();
                std::vector<javelin::jmap::api::MethodInvocation> responses{{
                    .name = "Email/set",
                    .arguments =
                        R"({"accountId":"u1","oldState":"existing-state","newState":"membership-state","created":{},"updated":{"existing-email":null},"destroyed":[],"notCreated":{},"notUpdated":{},"notDestroyed":{}})",
                    .callId = method.callId,
                }};
                for (std::size_t index = 1; index < request.envelope.methodCalls.size(); ++index)
                {
                    const auto& extra = request.envelope.methodCalls[index];
                    REQUIRE(extra.name == "Mailbox/get");
                    responses.push_back({.name = "error",
                                         .arguments = R"({"type":"serverUnavailable"})",
                                         .callId = extra.callId});
                }
                co_return ResponseEnvelope{
                    .methodResponses = std::move(responses),
                    .createdIds = std::nullopt,
                    .sessionState = "session-state",
                };
            }

            REQUIRE(method.name == "Email/changes");
            ++changesCalls;
            if (request.dispatched)
                request.dispatched();
            const auto arguments =
                QJsonDocument::fromJson(QByteArray::fromStdString(method.arguments)).object();
            const auto sinceState = arguments.value(QStringLiteral("sinceState")).toString();
            std::string created;
            for (const auto& id : reconciliationCreatedIds)
            {
                if (!created.empty())
                    created += ',';
                created += '"' + id + '"';
            }
            co_return ResponseEnvelope{
                .methodResponses = {{
                    .name = "Email/changes",
                    .arguments =
                        QStringLiteral(
                            R"({"accountId":"u1","oldState":"%1","newState":"reconciled-state","hasMoreChanges":false,"created":[%2],"updated":[],"destroyed":[]})")
                            .arg(sinceState, QString::fromStdString(created))
                            .toStdString(),
                    .callId = method.callId,
                }},
                .createdIds = std::nullopt,
                .sessionState = "session-state",
            };
        }
    };

    struct Fixture
    {
        ApplicationGuard application;
        QTemporaryDir directory;
        javelin::jmap::cache::DatabaseConnection database;
        std::string accountId;
        ConnectionProvider connections;
        WorkScheduler scheduler;
        RecordingResourceTransport resourceTransport;
        RecordingMethodTransport methodTransport;
        std::vector<std::pair<std::string, std::string>> resyncs;
        MailImportService service;
        QString sourcePath;
        QByteArray raw =
            QByteArrayLiteral("From: sender@example.test\r\nSubject: Imported\r\n\r\nBody\r\n");

        explicit Fixture(MailImportScheduling scheduling = {})
            : database(openDatabase(
                  [this]
                  {
                      REQUIRE(directory.isValid());
                      return directory.filePath(QStringLiteral("cache.sqlite3"));
                  }())),
              accountId(storeSession(database)),
              scheduler(database, nullptr, std::chrono::milliseconds{0}),
              service(
                  database, resourceTransport, methodTransport, connections, scheduler,
                  [this](const std::string_view account, const std::string_view mailboxId)
                  { resyncs.emplace_back(account, mailboxId); }, std::move(scheduling))
        {
            connections.settings.emplace(
                accountId,
                AccountConnectionSettings{.connectionId = "connection-a",
                                          .revision = 1,
                                          .displayName = "Destination",
                                          .sessionUrl = "https://destination.example.test/session",
                                          .loginEmail = "destination@example.test",
                                          .apiKey = "destination-token",
                                          .refreshToken = {},
                                          .tokenEndpoint = {},
                                          .oauthClientId = {},
                                          .oauthIssuer = {},
                                          .oauthResource = {},
                                          .oauthScope = {},
                                          .revocationEndpoint = {},
                                          .registrationClientUri = {},
                                          .registrationAccessToken = {}});
            javelin::jmap::cache::MailboxRepository mailboxes{database};
            REQUIRE_FALSE(mailboxes.replaceAll(accountId, {mailbox()}).has_value());
            sourcePath = directory.filePath(QStringLiteral("message.eml"));
            QFile source{sourcePath};
            REQUIRE(source.open(QIODevice::WriteOnly));
            REQUIRE(source.write(raw) == raw.size());
        }

        [[nodiscard]] MailImportAdmission start()
        {
            const auto result = QCoro::waitFor(service.startImport({
                .accountId = accountId,
                .mailboxId = std::optional<std::string>{"archive"},
                .sourcePaths = {sourcePath},
                .recreateHierarchy = false,
            }));
            if (const auto* error = std::get_if<javelin::jmap::OperationError>(&result))
                FAIL(error->message.toStdString());
            return std::get<MailImportAdmission>(result);
        }

        void useTwoMessageMbox()
        {
            const QByteArray mbox = QByteArrayLiteral(
                "From first@example.test Sat Aug 22 10:20:30 2026\n"
                "From: first@example.test\r\nSubject: First\r\n\r\nFirst body\r\n"
                "From second@example.test Sat Aug 22 10:21:30 2026\n"
                "From: second@example.test\r\nSubject: Second\r\n\r\nSecond body\r\n");
            QFile source{sourcePath};
            REQUIRE(source.open(QIODevice::WriteOnly | QIODevice::Truncate));
            REQUIRE(source.write(mbox) == mbox.size());
        }

        [[nodiscard]] MailImportOperationRecord operation(const std::string_view operationId)
        {
            MailImportRepository repository{database};
            const auto result = repository.findOperation(operationId);
            if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&result))
                FAIL(error->message.toStdString());
            const auto& value = std::get<std::optional<MailImportOperationRecord>>(result);
            REQUIRE(value.has_value());
            return *value;
        }

        [[nodiscard]] MailImportProgressSnapshot progress(const std::string_view operationId)
        {
            MailImportRepository repository{database};
            const auto result = repository.progress(operationId);
            if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&result))
                FAIL(error->message.toStdString());
            return std::get<MailImportProgressSnapshot>(result);
        }

        void captureState(const MailImportAdmission& admission)
        {
            const auto current = operation(admission.operationId);
            const auto snapshot = progress(admission.operationId);
            const auto jobResult = scheduler.find(admission.jobId);
            const auto metrics = scheduler.admissionMetrics();
            WARN("import state status="
                 << static_cast<int>(current.status) << " sealed=" << current.scanSealed
                 << " total=" << snapshot.totalItems << " completed=" << snapshot.completedItems
                 << " created=" << snapshot.createdItems << " reused=" << snapshot.reusedItems
                 << " failed=" << snapshot.failedItems << " unknown=" << snapshot.unknownItems
                 << " uploads=" << resourceTransport.uploadCalls << " stateCalls="
                 << methodTransport.stateCalls << " importCalls=" << methodTransport.importCalls
                 << " existingGets=" << methodTransport.existingGetCalls << " setCalls="
                 << methodTransport.setCalls << " changesCalls=" << methodTransport.changesCalls
                 << " candidateGets=" << methodTransport.candidateGetCalls << " admissions="
                 << scheduler.activeAdmissions() << " admitted=" << metrics.admitted
                 << " rejected=" << metrics.rejected << " released=" << metrics.completed);
            if (const auto* job = std::get_if<std::optional<WorkRecord>>(&jobResult);
                job != nullptr && job->has_value())
            {
                const auto& record = **job;
                WARN("job state status=" << static_cast<int>(record.status)
                                         << " paused=" << record.pauseRequested << " completed="
                                         << record.progress.completedUnits << " total="
                                         << (record.progress.totalUnits.has_value()
                                                 ? std::to_string(*record.progress.totalUnits)
                                                 : std::string{"none"}));
            }
        }
    };
} // namespace

TEST_CASE("mail import service streams raw EML and completes through Email import",
          "[app][mail-import][service]")
{
    Fixture fixture;
    const auto admission = fixture.start();
    const bool completed = spinUntil(
        [&]
        { return fixture.operation(admission.operationId).status == MailImportStatus::Complete; });
    if (!completed)
        fixture.captureState(admission);
    REQUIRE(completed);

    CHECK(fixture.resourceTransport.uploadCalls == 1);
    CHECK(fixture.resourceTransport.uploadedPayload == fixture.raw);
    CHECK(fixture.methodTransport.importCalls == 1);
    CHECK(fixture.methodTransport.importArguments.find("\"archive\":true") != std::string::npos);
    CHECK(fixture.methodTransport.importArguments.find("ifInState") == std::string::npos);
    const auto progress = fixture.progress(admission.operationId);
    CHECK(progress.createdItems == 1);
    CHECK(progress.reusedItems == 0);
    CHECK(progress.failedItems == 0);
    REQUIRE(fixture.resyncs.size() == 1);
    CHECK(fixture.resyncs.front() == std::pair{fixture.accountId, std::string{"archive"}});
}

TEST_CASE("mail import keeps one scheduler admission across a multi-message operation",
          "[app][mail-import][service][scheduler]")
{
    Fixture fixture;
    fixture.useTwoMessageMbox();
    const auto admission = fixture.start();
    const bool completed = spinUntil(
        [&]
        { return fixture.operation(admission.operationId).status == MailImportStatus::Complete; });
    if (!completed)
        fixture.captureState(admission);
    REQUIRE(completed);

    CHECK(fixture.resourceTransport.uploadCalls == 2);
    CHECK(fixture.methodTransport.importCalls == 2);
    const auto metrics = fixture.scheduler.admissionMetrics();
    CHECK(metrics.admitted == 1);
    CHECK(metrics.completed == 1);
}

TEST_CASE("mail import service reuses server duplicate and adds only target membership",
          "[app][mail-import][service][duplicate]")
{
    Fixture fixture;
    fixture.methodTransport.behavior = ImportBehavior::AlreadyExistsNeedsMembership;
    const auto admission = fixture.start();
    const bool completed = spinUntil(
        [&]
        { return fixture.operation(admission.operationId).status == MailImportStatus::Complete; });
    if (!completed)
        fixture.captureState(admission);
    REQUIRE(completed);

    CHECK(fixture.methodTransport.importCalls == 1);
    CHECK(fixture.methodTransport.existingGetCalls >= 1);
    CHECK(fixture.methodTransport.setCalls == 1);
    CHECK(fixture.methodTransport.setArguments.find("mailboxIds/archive") != std::string::npos);
    CHECK(fixture.methodTransport.setArguments.find("mailboxIds/old-mailbox") == std::string::npos);
    CHECK(fixture.methodTransport.setArguments.find("keywords") == std::string::npos);
    const auto progress = fixture.progress(admission.operationId);
    CHECK(progress.createdItems == 0);
    CHECK(progress.reusedItems == 1);
    CHECK(progress.failedItems == 0);
}

TEST_CASE("mail import service retries transient failures without a reachability transition",
          "[app][mail-import][service][retry]")
{
    Fixture fixture;
    fixture.methodTransport.transientStateFailuresRemaining = 1;
    const auto admission = fixture.start();
    const bool completed = spinUntil(
        [&]
        { return fixture.operation(admission.operationId).status == MailImportStatus::Complete; });
    if (!completed)
        fixture.captureState(admission);
    REQUIRE(completed);

    CHECK(fixture.methodTransport.stateCalls == 2);
    CHECK(fixture.methodTransport.importCalls == 1);
    CHECK(fixture.resourceTransport.uploadCalls == 1);
}

TEST_CASE("mail import retry repairs partial waiting-state persistence",
          "[app][mail-import][service][retry][database]")
{
    std::vector<std::function<void()>> deferred;
    std::vector<std::function<void()>> retries;
    Fixture fixture{MailImportScheduling{
        .defer = [&deferred](std::function<void()> callback)
        { deferred.push_back(std::move(callback)); },
        .retry = [&retries](const std::chrono::milliseconds, std::function<void()> callback)
        { retries.push_back(std::move(callback)); },
    }};
    const auto admission = fixture.start();

    MailImportRepository repository{fixture.database};
    REQUIRE_FALSE(repository.replaceScan(admission.operationId, {}, {}).has_value());
    REQUIRE_FALSE(repository
                      .setStatus(admission.operationId, MailImportStatus::WaitingForNetwork,
                                 QStringLiteral("temporary network failure"))
                      .has_value());
    const auto initialJobResult = fixture.scheduler.find(admission.jobId);
    const auto* initialJob = std::get_if<std::optional<WorkRecord>>(&initialJobResult);
    REQUIRE(initialJob != nullptr);
    REQUIRE(initialJob->has_value());
    REQUIRE_FALSE(fixture.scheduler
                      .update(admission.jobId, WorkStatus::Running, (*initialJob)->progress,
                              (*initialJob)->checkpointJson)
                      .has_value());

    SECTION("waiting operation with a failed waiting work write")
    {
        QSqlQuery setup{fixture.database.database()};
        REQUIRE(setup.exec(QStringLiteral(
            "CREATE TEMP TRIGGER fail_import_waiting_work BEFORE UPDATE OF status ON "
            "background_jobs WHEN NEW.status='waiting_network' "
            "BEGIN SELECT RAISE(ABORT, 'forced waiting work failure'); END")));
        fixture.service.restoreRecoverable();
        REQUIRE(setup.exec(QStringLiteral("DROP TRIGGER fail_import_waiting_work")));
        REQUIRE(fixture.operation(admission.operationId).status ==
                MailImportStatus::WaitingForNetwork);
    }

    SECTION("ready operation after a failed waiting operation write")
    {
        fixture.service.restoreRecoverable();
        REQUIRE_FALSE(
            repository.setStatus(admission.operationId, MailImportStatus::Running).has_value());
        const auto runningJobResult = fixture.scheduler.find(admission.jobId);
        const auto* runningJob = std::get_if<std::optional<WorkRecord>>(&runningJobResult);
        REQUIRE(runningJob != nullptr);
        REQUIRE(runningJob->has_value());
        REQUIRE_FALSE(fixture.scheduler
                          .update(admission.jobId, WorkStatus::Running, (*runningJob)->progress,
                                  (*runningJob)->checkpointJson)
                          .has_value());
    }

    REQUIRE(retries.size() == 1);
    auto retry = std::move(retries.front());
    retries.clear();
    retry();

    REQUIRE(fixture.operation(admission.operationId).status == MailImportStatus::Running);
    const auto queuedJobResult = fixture.scheduler.find(admission.jobId);
    const auto* queuedJob = std::get_if<std::optional<WorkRecord>>(&queuedJobResult);
    REQUIRE(queuedJob != nullptr);
    REQUIRE(queuedJob->has_value());
    CHECK((*queuedJob)->status == WorkStatus::Queued);
}

TEST_CASE("mail import retry recovers when queuing persistence fails once",
          "[app][mail-import][service][retry][database]")
{
    Fixture fixture;
    fixture.methodTransport.transientStateFailuresRemaining = 1;
    const auto admission = fixture.start();
    REQUIRE(spinUntil(
        [&]
        {
            return fixture.operation(admission.operationId).status ==
                   MailImportStatus::WaitingForNetwork;
        }));

    QSqlQuery setup{fixture.database.database()};
    REQUIRE(setup.exec(QStringLiteral("CREATE TEMP TABLE retry_gate(block INTEGER NOT NULL)")));
    REQUIRE(setup.exec(QStringLiteral("INSERT INTO retry_gate(block) VALUES(1)")));
    REQUIRE(setup.exec(QStringLiteral(
        "CREATE TEMP TRIGGER fail_import_requeue BEFORE UPDATE OF status ON background_jobs "
        "WHEN NEW.status='queued' AND (SELECT block FROM retry_gate LIMIT 1)=1 "
        "BEGIN SELECT RAISE(ABORT, 'forced retry queue failure'); END")));

    fixture.service.networkBecameReachable();
    const bool splitStateObserved = spinUntil(
        [&]
        {
            const auto operation = fixture.operation(admission.operationId);
            const auto jobResult = fixture.scheduler.find(admission.jobId);
            const auto* job = std::get_if<std::optional<WorkRecord>>(&jobResult);
            return operation.status == MailImportStatus::Running && job != nullptr &&
                   job->has_value() && (*job)->status == WorkStatus::WaitingForNetwork;
        },
        2500);
    if (!splitStateObserved)
        fixture.captureState(admission);
    REQUIRE(splitStateObserved);

    REQUIRE(setup.exec(QStringLiteral("UPDATE retry_gate SET block=0")));
    const bool completed = spinUntil(
        [&]
        { return fixture.operation(admission.operationId).status == MailImportStatus::Complete; },
        4000);
    if (!completed)
        fixture.captureState(admission);
    REQUIRE(completed);

    CHECK(fixture.methodTransport.stateCalls == 2);
    CHECK(fixture.methodTransport.importCalls == 1);
    CHECK(fixture.resourceTransport.uploadCalls == 1);
}

TEST_CASE("mail import authentication requeue recovers when queuing persistence fails once",
          "[app][mail-import][service][retry][authentication][database]")
{
    std::vector<std::function<void()>> deferred;
    std::vector<std::function<void()>> retries;
    Fixture fixture{MailImportScheduling{
        .defer = [&deferred](std::function<void()> callback)
        { deferred.push_back(std::move(callback)); },
        .retry = [&retries](const std::chrono::milliseconds, std::function<void()> callback)
        { retries.push_back(std::move(callback)); },
    }};
    const auto admission = fixture.start();
    REQUIRE(deferred.size() == 1);

    MailImportRepository repository{fixture.database};
    REQUIRE_FALSE(repository.replaceScan(admission.operationId, {}, {}).has_value());
    REQUIRE_FALSE(
        repository.setStatus(admission.operationId, MailImportStatus::WaitingForAuth).has_value());
    const auto waitingJob = fixture.scheduler.find(admission.jobId);
    const auto* waitingRecord = std::get_if<std::optional<WorkRecord>>(&waitingJob);
    REQUIRE(waitingRecord != nullptr);
    REQUIRE(waitingRecord->has_value());
    REQUIRE_FALSE(fixture.scheduler
                      .update(admission.jobId, WorkStatus::WaitingForAuth,
                              (*waitingRecord)->progress, (*waitingRecord)->checkpointJson)
                      .has_value());

    QSqlQuery setup{fixture.database.database()};
    REQUIRE(
        setup.exec(QStringLiteral("CREATE TEMP TABLE auth_retry_gate(block INTEGER NOT NULL)")));
    REQUIRE(setup.exec(QStringLiteral("INSERT INTO auth_retry_gate(block) VALUES(1)")));
    REQUIRE(setup.exec(QStringLiteral(
        "CREATE TEMP TRIGGER fail_auth_import_requeue BEFORE UPDATE OF status ON background_jobs "
        "WHEN NEW.status='queued' AND (SELECT block FROM auth_retry_gate LIMIT 1)=1 "
        "BEGIN SELECT RAISE(ABORT, 'forced auth retry queue failure'); END")));

    fixture.service.authenticationBecameAvailable();
    REQUIRE(fixture.operation(admission.operationId).status == MailImportStatus::Running);
    const auto splitJob = fixture.scheduler.find(admission.jobId);
    const auto* splitRecord = std::get_if<std::optional<WorkRecord>>(&splitJob);
    REQUIRE(splitRecord != nullptr);
    REQUIRE(splitRecord->has_value());
    REQUIRE((*splitRecord)->status == WorkStatus::WaitingForAuth);
    REQUIRE(retries.size() == 1);

    REQUIRE(setup.exec(QStringLiteral("UPDATE auth_retry_gate SET block=0")));
    auto retry = std::move(retries.front());
    retries.clear();
    retry();

    const auto queuedJob = fixture.scheduler.find(admission.jobId);
    const auto* queuedRecord = std::get_if<std::optional<WorkRecord>>(&queuedJob);
    REQUIRE(queuedRecord != nullptr);
    REQUIRE(queuedRecord->has_value());
    REQUIRE((*queuedRecord)->status == WorkStatus::Queued);

    auto runPump = std::move(deferred.front());
    deferred.clear();
    runPump();

    REQUIRE(fixture.operation(admission.operationId).status == MailImportStatus::Complete);
    const auto completedJob = fixture.scheduler.find(admission.jobId);
    const auto* completedRecord = std::get_if<std::optional<WorkRecord>>(&completedJob);
    REQUIRE(completedRecord != nullptr);
    REQUIRE(completedRecord->has_value());
    CHECK((*completedRecord)->status == WorkStatus::Complete);
    CHECK(fixture.methodTransport.stateCalls == 0);
    CHECK(fixture.methodTransport.importCalls == 0);
    CHECK(fixture.resourceTransport.uploadCalls == 0);
}

TEST_CASE("mail import service reconciles ambiguous Email import without replaying creation",
          "[app][mail-import][service][ambiguity]")
{
    Fixture fixture;
    fixture.methodTransport.behavior = ImportBehavior::DispatchedFailure;
    const auto admission = fixture.start();
    const bool blocked = spinUntil(
        [&]
        {
            return fixture.operation(admission.operationId).status ==
                   MailImportStatus::BlockedUnknown;
        });
    if (!blocked)
        fixture.captureState(admission);
    REQUIRE(blocked);
    CHECK(fixture.methodTransport.importCalls == 1);

    fixture.methodTransport.reconciliationCreatedIds = {"candidate-email"};
    REQUIRE_FALSE(fixture.scheduler.retry(admission.jobId).has_value());
    const bool reconciled = spinUntil(
        [&]
        { return fixture.operation(admission.operationId).status == MailImportStatus::Complete; });
    if (!reconciled)
        fixture.captureState(admission);
    REQUIRE(reconciled);

    CHECK(fixture.methodTransport.importCalls == 1);
    CHECK(fixture.methodTransport.changesCalls == 1);
    CHECK(fixture.methodTransport.candidateGetCalls == 1);
    const auto progress = fixture.progress(admission.operationId);
    CHECK(progress.createdItems == 1);
    CHECK(progress.unknownItems == 0);
}

TEST_CASE("mail import reconciles an ambiguous import stored under a new blob id",
          "[app][mail-import][service][ambiguity]")
{
    Fixture fixture;
    fixture.methodTransport.behavior = ImportBehavior::DispatchedFailure;
    const auto admission = fixture.start();
    REQUIRE(spinUntil(
        [&]
        {
            return fixture.operation(admission.operationId).status ==
                   MailImportStatus::BlockedUnknown;
        }));

    fixture.methodTransport.reconciliationCreatedIds = {"other-email", "candidate-email"};
    fixture.methodTransport.candidateBlobId = "server-blob-7";
    const auto uploadedSize =
        static_cast<std::uint64_t>(fixture.resourceTransport.uploadedPayload.size());
    // The operation stays BlockedUnknown while the retried job runs, so its job settling as failed
    // is what shows that reconciliation finished without correlating the import.
    const auto settledBlocked = [&]
    {
        const auto job = fixture.scheduler.find(admission.jobId);
        const auto* record = std::get_if<std::optional<WorkRecord>>(&job);
        return record != nullptr && record->has_value() &&
               (*record)->status == WorkStatus::Failed &&
               fixture.operation(admission.operationId).status == MailImportStatus::BlockedUnknown;
    };
    SECTION("the uploaded content identifies the only new Email in the destination")
    {
        fixture.methodTransport.candidateSize = uploadedSize;
        fixture.methodTransport.reconciliationCreatedIds = {"candidate-email"};
        fixture.resourceTransport.downloadedPayload = fixture.resourceTransport.uploadedPayload;
        REQUIRE_FALSE(fixture.scheduler.retry(admission.jobId).has_value());
        REQUIRE(spinUntil(
            [&]
            {
                return fixture.operation(admission.operationId).status ==
                       MailImportStatus::Complete;
            }));
        CHECK(fixture.methodTransport.importCalls == 1);
        CHECK(fixture.resourceTransport.downloadCalls == 1);
        CHECK(fixture.progress(admission.operationId).createdItems == 1);
    }
    SECTION("a same-size Email with other content is not the imported message")
    {
        fixture.methodTransport.candidateSize = uploadedSize;
        fixture.methodTransport.reconciliationCreatedIds = {"candidate-email"};
        auto delivered = fixture.resourceTransport.uploadedPayload;
        REQUIRE_FALSE(delivered.isEmpty());
        delivered.back() = delivered.back() == 'x' ? 'y' : 'x';
        fixture.resourceTransport.downloadedPayload = std::move(delivered);
        REQUIRE_FALSE(fixture.scheduler.retry(admission.jobId).has_value());
        REQUIRE(spinUntil([&] { return fixture.resourceTransport.downloadCalls == 1; }));
        REQUIRE(spinUntil(settledBlocked));
        CHECK(fixture.methodTransport.importCalls == 1);
        CHECK(fixture.progress(admission.operationId).createdItems == 0);
    }
    SECTION("an unavailable server waits to compare the content again")
    {
        fixture.methodTransport.candidateSize = uploadedSize;
        fixture.methodTransport.reconciliationCreatedIds = {"candidate-email"};
        fixture.resourceTransport.downloadFailureStatus = 503;
        REQUIRE_FALSE(fixture.scheduler.retry(admission.jobId).has_value());
        REQUIRE(spinUntil(
            [&]
            {
                return fixture.operation(admission.operationId).status ==
                       MailImportStatus::WaitingForNetwork;
            }));
        CHECK(fixture.resourceTransport.downloadCalls == 1);
        CHECK(fixture.progress(admission.operationId).createdItems == 0);
    }
    SECTION("several same-size candidates with the uploaded content stay blocked")
    {
        fixture.methodTransport.candidateSize = uploadedSize;
        fixture.resourceTransport.downloadedPayload = fixture.resourceTransport.uploadedPayload;
        REQUIRE_FALSE(fixture.scheduler.retry(admission.jobId).has_value());
        REQUIRE(spinUntil([&] { return fixture.resourceTransport.downloadCalls == 2; }));
        REQUIRE(spinUntil(settledBlocked));
        CHECK(fixture.methodTransport.importCalls == 1);
        CHECK(fixture.progress(admission.operationId).createdItems == 0);
    }
    SECTION("a different size is not the imported message")
    {
        fixture.methodTransport.candidateSize = uploadedSize + 1;
        fixture.methodTransport.reconciliationCreatedIds = {"candidate-email"};
        REQUIRE_FALSE(fixture.scheduler.retry(admission.jobId).has_value());
        REQUIRE(spinUntil([&] { return fixture.methodTransport.candidateGetCalls == 1; }));
        REQUIRE(spinUntil(
            [&]
            {
                return fixture.operation(admission.operationId).status ==
                       MailImportStatus::BlockedUnknown;
            }));
        CHECK(fixture.methodTransport.importCalls == 1);
    }
}
