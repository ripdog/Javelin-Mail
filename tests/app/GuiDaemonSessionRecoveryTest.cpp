#include "client/GuiDaemonSession.h"
#include "client/RemoteActionClient.h"
#include "protocol/LocalDaemonServer.h"
#include "storage/sqlite/DatabaseConnection.h"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QMetaObject>
#include <QPointer>
#include <QProcess>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>
#include <QUuid>

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <variant>
#include <vector>

#include <signal.h>
#include <sys/types.h>

namespace
{
    using namespace javelin::protocol;

    class ApplicationGuard
    {
      public:
        ApplicationGuard()
        {
            if (QCoreApplication::instance() != nullptr)
                return;
            static int argc = 1;
            static char applicationName[] = "javelin-gui-daemon-session-recovery-tests";
            static char* argv[] = {applicationName, nullptr};
            m_application = std::make_unique<QCoreApplication>(argc, argv);
        }

      private:
        std::unique_ptr<QCoreApplication> m_application;
    };

    enum class SlowBootstrapStage
    {
        Hello,
        Settings,
        Activation,
    };

    class SlowBootstrapHandler final : public DaemonRequestHandler
    {
      public:
        SlowBootstrapHandler(QString cachePath, const SlowBootstrapStage slowStage)
            : m_cachePath(std::move(cachePath)), m_slowStage(slowStage)
        {
        }

        HandshakeReply handleHello(const HelloRequest&) override
        {
            if (helloCount.fetch_add(1) == 0 && m_slowStage == SlowBootstrapStage::Hello)
                QThread::msleep(150);
            return ReadyReply{.daemon = {.value = QUuid::createUuid()},
                              .cache = {.instance = {.value = QUuid::createUuid()},
                                        .schema = {.value = 3},
                                        .dataVersion = {.value = 1}},
                              .cacheDatabasePath = m_cachePath,
                              .epoch = {.value = 1},
                              .settingsRevision = {.value = 1}};
        }

        CommandReply handleCommand(CommandRequest request) override
        {
            // Result acknowledgements follow every call and are not part of the invocation order.
            if (const auto* action = std::get_if<RemoteActionCommand>(&request.command);
                action != nullptr &&
                action->action != javelin::protocol::actions::AcknowledgeRemoteActionResult::id)
            {
                const std::scoped_lock lock{m_commandMutex};
                m_actions.push_back(action->action.value);
            }
            return CommandAccepted{.id = request.id,
                                   .operation = std::nullopt,
                                   .epoch = {.value = 1},
                                   .changedDomains = {},
                                   .affectedKeys = {},
                                   .immediateResult = std::nullopt};
        }

        MaterializationReply handleMaterialization(MaterializationRequest request) override
        {
            return MaterializationAccepted{.id = request.id};
        }

        void handleCancelMaterializationScope(const CancelMaterializationScopeRequest&) override
        {
        }

        SettingsReadReply handleGetSettings(const GetSettingsRequest&) override
        {
            if (settingsCount.fetch_add(1) == 0 && m_slowStage == SlowBootstrapStage::Settings)
                QThread::msleep(150);
            return SettingsSnapshotReply{
                .snapshot = {
                    .revision = {.value = settingsRevision.load()},
                    .schemaVersion = 3,
                    .accounts = {},
                    .syncedMailboxSelections = {},
                    .notificationMailboxSelections = {},
                    .remoteContentSenders = {},
                    .remoteContentDomains = {},
                    .appearance = {},
                    .attachments = {},
                    .undoSendDelaySeconds = 10,
                    .undoSendUsesDialog = false,
                    .workspace =
                        {
                            .formatVersion = 1,
                            .mainWindowState = QByteArrayLiteral("window-state"),
                            .composeRichTextDefault = false,
                            .defaultCalendarDestination = {.ownerAccountId =
                                                               QStringLiteral("server-1"),
                                                           .accountId = QStringLiteral("account-1"),
                                                           .calendarId =
                                                               QStringLiteral("calendar-default")},
                            .emailContextMenuLayout = {},
                            .calendarEventContextMenuLayout = {},
                            .favouriteMailboxes = {},
                        },
                }};
        }

        SettingsUpdateReply handleUpdateSettings(UpdateSettingsRequest request) override
        {
            if (rejectUpdatesAsStale.load())
            {
                return SettingsUpdateRejected{
                    .currentRevision = {.value = settingsRevision.load()},
                    .error = {.code = BoundaryErrorCode::StaleSettingsRevision,
                              .field = QStringLiteral("settings.revision"),
                              .detail = QStringLiteral("settings changed since this update was "
                                                       "read")}};
            }
            return SettingsUpdated{.revision = {.value = request.baseRevision.value + 1}};
        }

        std::optional<BoundaryError>
        handleCacheAccessSuspended(const CacheAccessSuspendedAcknowledgement&) override
        {
            return std::nullopt;
        }

        std::optional<BoundaryError> handlePing(const PingRequest&) override
        {
            return std::nullopt;
        }

        std::optional<BoundaryError> handleGuiReadyForActivation() override
        {
            if (activationCount.fetch_add(1) == 0 && m_slowStage == SlowBootstrapStage::Activation)
            {
                QThread::msleep(150);
            }
            guiReady.store(true);
            return std::nullopt;
        }

        std::atomic_int helloCount = 0;
        std::atomic_int settingsCount = 0;
        std::atomic_int activationCount = 0;
        std::atomic_bool guiReady = false;
        std::atomic<std::uint64_t> settingsRevision = 1;
        std::atomic_bool rejectUpdatesAsStale = false;

        [[nodiscard]] std::vector<std::uint16_t> actions() const
        {
            const std::scoped_lock lock{m_commandMutex};
            return m_actions;
        }

      private:
        QString m_cachePath;
        SlowBootstrapStage m_slowStage = SlowBootstrapStage::Hello;
        mutable std::mutex m_commandMutex;
        std::vector<std::uint16_t> m_actions;
    };

    class SocketEndpointThread final
    {
      public:
        SocketEndpointThread(DaemonRequestHandler& handler, SocketEndpointOptions options)
            : m_endpoint(new SocketDaemonEndpoint(handler, std::move(options)))
        {
            m_endpoint->moveToThread(&m_thread);
            QObject::connect(&m_thread, &QThread::finished, m_endpoint, &QObject::deleteLater);
            m_thread.start();
        }

        ~SocketEndpointThread()
        {
            close();
            m_thread.quit();
            m_thread.wait();
        }

        void close()
        {
            if (m_endpoint == nullptr || !m_thread.isRunning())
                return;
            const QPointer<SocketDaemonEndpoint> endpoint = m_endpoint;
            QMetaObject::invokeMethod(
                endpoint.data(),
                [endpoint]
                {
                    if (endpoint != nullptr)
                        endpoint->close();
                },
                Qt::BlockingQueuedConnection);
        }

        [[nodiscard]] std::optional<SocketTransportError> listen()
        {
            std::optional<SocketTransportError> error;
            QMetaObject::invokeMethod(
                m_endpoint, [this, &error] { error = m_endpoint->listen(); },
                Qt::BlockingQueuedConnection);
            return error;
        }

      private:
        QThread m_thread;
        QPointer<SocketDaemonEndpoint> m_endpoint;
    };

    // An exited daemon whose parent has not reaped it is a zombie. Detached processes are
    // reparented to PID 1, which in a CI container may never reap them.
    [[nodiscard]] bool processExited(const qint64 pid)
    {
        if (::kill(static_cast<pid_t>(pid), 0) != 0)
            return true;
        QFile stat{QStringLiteral("/proc/%1/stat").arg(pid)};
        if (!stat.open(QIODevice::ReadOnly))
            return true;
        // The state follows the parenthesized command name, which may itself contain spaces.
        const auto fields = stat.readAll();
        const auto nameEnd = fields.lastIndexOf(')');
        return nameEnd >= 0 && fields.size() > nameEnd + 2 && fields.at(nameEnd + 2) == 'Z';
    }

    template <typename Predicate> void processUntil(Predicate predicate)
    {
        QElapsedTimer timer;
        timer.start();
        while (!predicate() && timer.elapsed() < 2000)
        {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
            QThread::msleep(1);
        }
    }
} // namespace

TEST_CASE("GUI start replaces a running daemon from another build", "[app][gui][recovery]")
{
    ApplicationGuard application;
    QTemporaryDir runtimeDirectory;
    REQUIRE(runtimeDirectory.isValid());
    const auto runtimePath = runtimeDirectory.path();
    {
        auto opened = javelin::jmap::cache::DatabaseConnection::open({
            .connectionName = QStringLiteral("gui-replace-writer-%1")
                                  .arg(QUuid::createUuid().toString(QUuid::WithoutBraces)),
            .databasePath = QDir{runtimePath}.filePath(QStringLiteral("javelin-cache.sqlite3")),
        });
        if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&opened))
            FAIL(error->message.toStdString());
    }
    const auto socketPath = QDir{runtimePath}.filePath(QStringLiteral("javelind.sock"));
    const auto helper = QStringLiteral(JAVELIN_BUILD_DAEMON_HELPER_PATH);
    const SocketClientOptions probeOptions{.runtimeDirectory = runtimePath,
                                           .socketPath = socketPath,
                                           .limits = {},
                                           .expectedBuild = std::nullopt,
                                           .maximumQueuedFrames = 8,
                                           .maximumQueuedBytes = 4096,
                                           .responseTimeoutMilliseconds = 1000,
                                           .enforcePeerCredentials = true};
    const auto runningDaemon = [&]() -> std::optional<qint64>
    {
        SocketDaemonClient probe{probeOptions};
        if (probe.connectToDaemon().has_value())
            return std::nullopt;
        return probe.daemonProcessId();
    };

    qint64 oldDaemon = 0;
    REQUIRE(QProcess::startDetached(helper,
                                    {QStringLiteral("--runtime-directory"), runtimePath,
                                     QStringLiteral("--socket"), socketPath,
                                     QStringLiteral("--revision"), QStringLiteral("old-build")},
                                    {}, &oldDaemon));
    processUntil([&] { return runningDaemon().has_value(); });
    REQUIRE(runningDaemon() == std::optional<qint64>{oldDaemon});

    // The installed GUI never starts a missing daemon unasked but does replace another build's.
    const javelin::app::GuiDaemonSessionOptions guiOptions{
        .runtimeDirectory = runtimePath,
        .socketPath = socketPath,
        .daemonExecutable = helper,
        .build = {.application = QStringLiteral("Javelin-Mail"),
                  .revision = QStringLiteral("test")},
        .startTimeoutMilliseconds = 5000,
        .responseTimeoutMilliseconds = 2000,
        .startDaemonIfMissing = false,
        .replaceDaemonFromAnotherBuild = true};
    {
        // A build-tree GUI leaves the installed daemon and its cache alone.
        auto buildTreeOptions = guiOptions;
        buildTreeOptions.replaceDaemonFromAnotherBuild = false;
        javelin::app::GuiDaemonSession buildTree{buildTreeOptions};
        const auto refused = buildTree.start();
        REQUIRE(refused.has_value());
        CHECK(refused->code == javelin::app::GuiBootstrapErrorCode::IncompatibleDaemon);
        CHECK(runningDaemon() == std::optional<qint64>{oldDaemon});
    }
    {
        // A GUI that only reconnects may be the stale build itself, so it leaves the daemon alone.
        javelin::app::GuiDaemonSession reconnecting{guiOptions};
        const auto refused = reconnecting.reconnect();
        REQUIRE(refused.has_value());
        CHECK(refused->code == javelin::app::GuiBootstrapErrorCode::IncompatibleDaemon);
        CHECK(runningDaemon() == std::optional<qint64>{oldDaemon});
    }

    javelin::app::GuiDaemonSession session{guiOptions};
    const auto error = session.start();
    CHECK_FALSE(error.has_value());
    CHECK(session.isReady());
    // The old daemon has exited; its parent may not have reaped it yet.
    processUntil([&] { return processExited(oldDaemon); });
    CHECK(processExited(oldDaemon));

    const auto newDaemon = runningDaemon();
    REQUIRE(newDaemon.has_value());
    CHECK(*newDaemon != oldDaemon);
    session.stop();
    ::kill(static_cast<pid_t>(*newDaemon), SIGTERM);
    processUntil([&] { return processExited(*newDaemon); });
}

TEST_CASE("GUI bootstrap reports an absent daemon as unavailable immediately",
          "[app][gui][recovery]")
{
    ApplicationGuard application;
    QTemporaryDir runtimeDirectory;
    REQUIRE(runtimeDirectory.isValid());

    javelin::app::GuiDaemonSession session{
        {.runtimeDirectory = runtimeDirectory.path(),
         .socketPath = QDir{runtimeDirectory.path()}.filePath(QStringLiteral("missing.sock")),
         .daemonExecutable = {},
         .build = {.application = QStringLiteral("Javelin-Mail"),
                   .revision = QStringLiteral("test")},
         .startTimeoutMilliseconds = 50,
         .responseTimeoutMilliseconds = 50,
         .startDaemonIfMissing = false}};

    const auto error = session.start();
    REQUIRE(error.has_value());
    CHECK(error->code == javelin::app::GuiBootstrapErrorCode::DaemonUnavailable);
    CHECK_FALSE(session.isReady());
}

TEST_CASE("GUI recovery performs only one automatic reconnect when the daemon is gone",
          "[app][gui][recovery]")
{
    ApplicationGuard application;
    QTemporaryDir runtimeDirectory;
    REQUIRE(runtimeDirectory.isValid());

    const auto cachePath =
        QDir{runtimeDirectory.path()}.filePath(QStringLiteral("javelin-cache.sqlite3"));
    {
        auto opened = javelin::jmap::cache::DatabaseConnection::open({
            .connectionName = QStringLiteral("gui-recovery-writer-%1")
                                  .arg(QUuid::createUuid().toString(QUuid::WithoutBraces)),
            .databasePath = cachePath,
        });
        if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&opened))
            FAIL(error->message.toStdString());
    }

    const auto socketPath = QDir{runtimeDirectory.path()}.filePath(QStringLiteral("javelind.sock"));
    SlowBootstrapHandler handler{cachePath, SlowBootstrapStage::Hello};
    SocketEndpointThread endpoint{
        handler,
        {.runtimeDirectory = runtimeDirectory.path(),
         .socketPath = socketPath,
         .limits = {},
         .expectedBuild = BuildIdentity{.application = QStringLiteral("Javelin-Mail"),
                                        .revision = QStringLiteral("test")},
         .maximumQueuedFrames = 8,
         .maximumQueuedBytes = 4 * 1024 * 1024,
         .responseTimeoutMilliseconds = 2000,
         .enforcePeerCredentials = true}};
    REQUIRE_FALSE(endpoint.listen().has_value());

    javelin::app::GuiDaemonSession session{{.runtimeDirectory = runtimeDirectory.path(),
                                            .socketPath = socketPath,
                                            .daemonExecutable = {},
                                            .build = {.application = QStringLiteral("Javelin-Mail"),
                                                      .revision = QStringLiteral("test")},
                                            .startTimeoutMilliseconds = 500,
                                            .responseTimeoutMilliseconds = 500,
                                            .startDaemonIfMissing = false}};
    REQUIRE_FALSE(session.start().has_value());
    REQUIRE(session.isReady());

    int recoveryStarts = 0;
    int reconnectAttempts = 0;
    QObject::connect(&session, &javelin::app::GuiDaemonSession::recoveryStarted, &session,
                     [&](const QString&)
                     {
                         ++recoveryStarts;
                         QTimer::singleShot(0, &session,
                                            [&]
                                            {
                                                ++reconnectAttempts;
                                                static_cast<void>(session.reconnect());
                                            });
                     });

    endpoint.close();
    processUntil([&] { return reconnectAttempts > 0; });
    CHECK(recoveryStarts == 1);
    CHECK(reconnectAttempts == 1);

    QElapsedTimer settleTimer;
    settleTimer.start();
    while (settleTimer.elapsed() < 100)
    {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        QThread::msleep(1);
    }
    CHECK(recoveryStarts == 1);
    CHECK(reconnectAttempts == 1);
}

TEST_CASE("GUI bootstrap automatically resumes the exact late daemon reply at every stage",
          "[app][gui][recovery]")
{
    SlowBootstrapStage slowStage = SlowBootstrapStage::Hello;
    SECTION("Hello")
    {
        slowStage = SlowBootstrapStage::Hello;
    }
    SECTION("settings")
    {
        slowStage = SlowBootstrapStage::Settings;
    }
    SECTION("activation")
    {
        slowStage = SlowBootstrapStage::Activation;
    }

    ApplicationGuard application;
    QTemporaryDir runtimeDirectory;
    REQUIRE(runtimeDirectory.isValid());

    const auto cachePath =
        QDir{runtimeDirectory.path()}.filePath(QStringLiteral("javelin-cache.sqlite3"));
    {
        auto opened = javelin::jmap::cache::DatabaseConnection::open({
            .connectionName = QStringLiteral("gui-recovery-writer-%1")
                                  .arg(QUuid::createUuid().toString(QUuid::WithoutBraces)),
            .databasePath = cachePath,
        });
        if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&opened))
        {
            FAIL(error->message.toStdString());
        }
    }

    const auto socketPath = QDir{runtimeDirectory.path()}.filePath(QStringLiteral("javelind.sock"));
    SlowBootstrapHandler handler{cachePath, slowStage};
    SocketEndpointThread endpoint{
        handler,
        {.runtimeDirectory = runtimeDirectory.path(),
         .socketPath = socketPath,
         .limits = {},
         .expectedBuild = BuildIdentity{.application = QStringLiteral("Javelin-Mail"),
                                        .revision = QStringLiteral("test")},
         .maximumQueuedFrames = 8,
         .maximumQueuedBytes = 4 * 1024 * 1024,
         .responseTimeoutMilliseconds = 2000,
         .enforcePeerCredentials = true}};
    REQUIRE_FALSE(endpoint.listen().has_value());

    javelin::app::GuiDaemonSession session{{.runtimeDirectory = runtimeDirectory.path(),
                                            .socketPath = socketPath,
                                            .daemonExecutable = {},
                                            .build = {.application = QStringLiteral("Javelin-Mail"),
                                                      .revision = QStringLiteral("test")},
                                            .startTimeoutMilliseconds = 50,
                                            .responseTimeoutMilliseconds = 50,
                                            .startDaemonIfMissing = false}};

    bool ready = false;
    bool recovered = false;
    QObject::connect(&session, &javelin::app::GuiDaemonSession::ready, [&ready] { ready = true; });
    QObject::connect(&session, &javelin::app::GuiDaemonSession::recoveryFinished,
                     [&recovered] { recovered = true; });

    const auto startError = session.start();
    REQUIRE(startError.has_value());
    CHECK(startError->code == javelin::app::GuiBootstrapErrorCode::DaemonBusy);
    CHECK_FALSE(session.isReady());
    CHECK(handler.helloCount.load() == 1);

    processUntil([&] { return recovered; });

    CHECK(recovered);
    CHECK(ready);
    CHECK(session.isReady());
    CHECK(handler.guiReady.load());
    CHECK(handler.helloCount.load() == 1);
    CHECK(handler.settingsCount.load() == 1);
    CHECK(handler.activationCount.load() == 1);
}

TEST_CASE("GUI settings snapshot is current after the daemon rejects an update as stale",
          "[app][gui][settings]")
{
    ApplicationGuard application;
    QTemporaryDir runtimeDirectory;
    REQUIRE(runtimeDirectory.isValid());

    const auto cachePath =
        QDir{runtimeDirectory.path()}.filePath(QStringLiteral("javelin-cache.sqlite3"));
    {
        auto opened = javelin::jmap::cache::DatabaseConnection::open({
            .connectionName = QStringLiteral("gui-recovery-writer-%1")
                                  .arg(QUuid::createUuid().toString(QUuid::WithoutBraces)),
            .databasePath = cachePath,
        });
        if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&opened))
            FAIL(error->message.toStdString());
    }

    const auto socketPath = QDir{runtimeDirectory.path()}.filePath(QStringLiteral("javelind.sock"));
    SlowBootstrapHandler handler{cachePath, SlowBootstrapStage::Hello};
    SocketEndpointThread endpoint{
        handler,
        {.runtimeDirectory = runtimeDirectory.path(),
         .socketPath = socketPath,
         .limits = {},
         .expectedBuild = BuildIdentity{.application = QStringLiteral("Javelin-Mail"),
                                        .revision = QStringLiteral("test")},
         .maximumQueuedFrames = 8,
         .maximumQueuedBytes = 4 * 1024 * 1024,
         .responseTimeoutMilliseconds = 2000,
         .enforcePeerCredentials = true}};
    REQUIRE_FALSE(endpoint.listen().has_value());

    javelin::app::GuiDaemonSession session{{.runtimeDirectory = runtimeDirectory.path(),
                                            .socketPath = socketPath,
                                            .daemonExecutable = {},
                                            .build = {.application = QStringLiteral("Javelin-Mail"),
                                                      .revision = QStringLiteral("test")},
                                            .startTimeoutMilliseconds = 500,
                                            .responseTimeoutMilliseconds = 500,
                                            .startDaemonIfMissing = false}};
    REQUIRE_FALSE(session.start().has_value());
    REQUIRE(session.settings().revision.value == 1);

    // Another writer, such as the main window saving its geometry, moves the daemon on.
    handler.settingsRevision.store(2);
    handler.rejectUpdatesAsStale.store(true);

    SettingsUpdate update;
    update.undoSendDelaySeconds = 30;
    const auto error = session.updateSettings({.value = 1}, std::move(update));

    REQUIRE(error.has_value());
    CHECK(error->code == BoundaryErrorCode::StaleSettingsRevision);
    CHECK(session.settings().revision.value == 2);
}

TEST_CASE("GUI resubmits actions queued during recovery in invocation order",
          "[app][gui][recovery]")
{
    ApplicationGuard application;
    QTemporaryDir runtimeDirectory;
    REQUIRE(runtimeDirectory.isValid());

    const auto cachePath =
        QDir{runtimeDirectory.path()}.filePath(QStringLiteral("javelin-cache.sqlite3"));
    {
        auto opened = javelin::jmap::cache::DatabaseConnection::open({
            .connectionName = QStringLiteral("gui-recovery-writer-%1")
                                  .arg(QUuid::createUuid().toString(QUuid::WithoutBraces)),
            .databasePath = cachePath,
        });
        if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&opened))
            FAIL(error->message.toStdString());
    }

    const auto socketPath = QDir{runtimeDirectory.path()}.filePath(QStringLiteral("javelind.sock"));
    SlowBootstrapHandler handler{cachePath, SlowBootstrapStage::Hello};
    SocketEndpointThread endpoint{
        handler,
        {.runtimeDirectory = runtimeDirectory.path(),
         .socketPath = socketPath,
         .limits = {},
         .expectedBuild = BuildIdentity{.application = QStringLiteral("Javelin-Mail"),
                                        .revision = QStringLiteral("test")},
         .maximumQueuedFrames = 64,
         .maximumQueuedBytes = 4 * 1024 * 1024,
         .responseTimeoutMilliseconds = 2000,
         .enforcePeerCredentials = true}};
    REQUIRE_FALSE(endpoint.listen().has_value());

    javelin::app::GuiDaemonSession session{{.runtimeDirectory = runtimeDirectory.path(),
                                            .socketPath = socketPath,
                                            .daemonExecutable = {},
                                            .build = {.application = QStringLiteral("Javelin-Mail"),
                                                      .revision = QStringLiteral("test")},
                                            .startTimeoutMilliseconds = 50,
                                            .responseTimeoutMilliseconds = 50,
                                            .startDaemonIfMissing = false}};
    javelin::app::RemoteActionClient client{session};
    bool recovered = false;
    QObject::connect(&session, &javelin::app::GuiDaemonSession::recoveryFinished,
                     [&recovered] { recovered = true; });

    // The slow Hello leaves the session recovering, so every invocation is held for resubmission.
    REQUIRE(session.start().has_value());
    REQUIRE_FALSE(session.isReady());
    std::vector<std::uint16_t> invoked;
    for (std::uint16_t action = 1; action <= 32; ++action)
    {
        invoked.push_back(action);
        static_cast<void>(client.invoke({.value = action}, QByteArray{}));
    }

    processUntil([&] { return recovered && handler.actions().size() == invoked.size(); });
    REQUIRE(recovered);
    CHECK(handler.actions() == invoked);
}
