#include "client/GuiDaemonSession.h"

#include "app/PerformanceMetrics.h"

#include <QCoreApplication>
#include <QDeadlineTimer>
#include <QDebug>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFileInfo>
#include <QProcess>
#include <QScopeGuard>
#include <QStandardPaths>
#include <QThread>
#include <QTimer>
#include <QUuid>

#include <algorithm>
#include <cerrno>
#include <type_traits>
#include <utility>

#include <signal.h>
#include <sys/types.h>

#ifdef Q_OS_LINUX
#include <poll.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

#ifndef JAVELIN_INSTALL_BINDIR
#define JAVELIN_INSTALL_BINDIR ""
#endif

namespace javelin::app
{
    namespace
    {
        [[nodiscard]] GuiBootstrapError transportError(const protocol::SocketTransportError& error)
        {
            return {.code = GuiBootstrapErrorCode::DaemonUnavailable, .detail = error.detail};
        }

        [[nodiscard]] GuiBootstrapError detailError(const GuiBootstrapErrorCode code,
                                                    QString detail)
        {
            return {.code = code, .detail = std::move(detail)};
        }

        [[nodiscard]] GuiBootstrapError daemonBoundaryError(const protocol::BoundaryError& error,
                                                            const bool transportConnected)
        {
            if (error.code == protocol::BoundaryErrorCode::IncompatibleBuild)
                return detailError(GuiBootstrapErrorCode::IncompatibleDaemon, error.detail);
            if (error.code == protocol::BoundaryErrorCode::TransportUnavailable &&
                transportConnected)
            {
                return detailError(GuiBootstrapErrorCode::DaemonBusy, error.detail);
            }
            return detailError(GuiBootstrapErrorCode::DaemonUnavailable, error.detail);
        }

        /// Whether a handshake rejection means the daemon is another build. Daemons from before
        /// exact build identity rejected another build's HELLO as an invalid protocol version.
        [[nodiscard]] bool rejectsAnotherBuild(const protocol::HandshakeRejected& rejected)
        {
            return rejected.error.code == protocol::BoundaryErrorCode::IncompatibleBuild ||
                   rejected.error.code == protocol::BoundaryErrorCode::InvalidProtocol;
        }

        enum class ProcessStopFailure
        {
            Signal,
            Timeout,
        };

        /// Sends SIGTERM to a process and blocks until it exits or the timeout passes. The pidfd
        /// names that exact process, so a reused pid is never signalled, and it becomes readable
        /// when the process exits, so the wait needs no polling. The calls go through syscall(2)
        /// because the Flatpak runtime's glibc predates the pidfd wrappers.
        [[nodiscard]] std::optional<ProcessStopFailure> stopProcess(const pid_t pid,
                                                                    const int timeoutMilliseconds)
        {
#ifdef Q_OS_LINUX
            const auto process = static_cast<int>(::syscall(SYS_pidfd_open, pid, 0U));
            if (process < 0)
                return errno == ESRCH ? std::nullopt : std::optional{ProcessStopFailure::Signal};
            const auto closeProcess = qScopeGuard([process] { ::close(process); });
            if (::syscall(SYS_pidfd_send_signal, process, SIGTERM, nullptr, 0U) != 0 &&
                errno != ESRCH)
                return ProcessStopFailure::Signal;
            const QDeadlineTimer deadline{timeoutMilliseconds};
            pollfd exited{.fd = process, .events = POLLIN, .revents = 0};
            int ready = 0;
            do
                ready = ::poll(&exited, 1, static_cast<int>(deadline.remainingTime()));
            while (ready < 0 && errno == EINTR);
            if (ready <= 0)
                return ProcessStopFailure::Timeout;
            return std::nullopt;
#else
            Q_UNUSED(pid);
            Q_UNUSED(timeoutMilliseconds);
            return ProcessStopFailure::Signal;
#endif
        }

        [[nodiscard]] QString systemdUnitName()
        {
            return QStringLiteral("javelind.service");
        }

        struct SystemdCommandResult
        {
            int exitCode = -1;
            QString standardOutput;
            QString standardError;
        };

        [[nodiscard]] QString systemctlExecutable()
        {
            return QStandardPaths::findExecutable(QStringLiteral("systemctl"));
        }

        [[nodiscard]] std::optional<SystemdCommandResult>
        runSystemctl(const QStringList& arguments, const int timeoutMilliseconds)
        {
            const auto executable = systemctlExecutable();
            if (executable.isEmpty())
                return std::nullopt;

            QProcess process;
            process.setProgram(executable);
            process.setArguments(arguments);
            process.setProcessChannelMode(QProcess::SeparateChannels);
            process.start();
            if (!process.waitForStarted(timeoutMilliseconds))
                return std::nullopt;
            if (!process.waitForFinished(timeoutMilliseconds))
            {
                process.kill();
                process.waitForFinished();
                return std::nullopt;
            }

            return SystemdCommandResult{
                .exitCode = process.exitCode(),
                .standardOutput = QString::fromLocal8Bit(process.readAllStandardOutput()),
                .standardError = QString::fromLocal8Bit(process.readAllStandardError()),
            };
        }

        [[nodiscard]] bool runningFromConfiguredInstallDirectory()
        {
            constexpr auto configuredDirectory = JAVELIN_INSTALL_BINDIR;
            if constexpr (configuredDirectory[0] == '\0')
                return false;

            const auto applicationDirectory =
                QFileInfo{QCoreApplication::applicationFilePath()}.canonicalPath();
            const auto installDirectory =
                QFileInfo{QString::fromLatin1(configuredDirectory)}.canonicalFilePath();
            const auto systemDirectories =
                QStringList{QStringLiteral("/bin"),           QStringLiteral("/sbin"),
                            QStringLiteral("/usr/bin"),       QStringLiteral("/usr/sbin"),
                            QStringLiteral("/usr/local/bin"), QStringLiteral("/usr/local/sbin")};
            return !applicationDirectory.isEmpty() && !installDirectory.isEmpty() &&
                   applicationDirectory == installDirectory &&
                   systemDirectories.contains(installDirectory);
        }

        [[nodiscard]] QString systemdFailureDetail(const QString& action,
                                                   const SystemdCommandResult& result)
        {
            const auto detail = result.standardError.trimmed();
            return detail.isEmpty()
                       ? QStringLiteral("systemctl --user %1 failed with exit status %2")
                             .arg(action)
                             .arg(result.exitCode)
                       : QStringLiteral("systemctl --user %1 failed: %2").arg(action, detail);
        }
    } // namespace

    GuiDaemonSession::GuiDaemonSession(GuiDaemonSessionOptions options, QObject* parent)
        : QObject(parent), m_options(std::move(options))
    {
        protocol::SocketClientOptions socketOptions{
            .runtimeDirectory = m_options.runtimeDirectory,
            .socketPath = m_options.socketPath,
            .limits = {.maximumCollectionItems = 256,
                       .maximumAffectedKeys = 64,
                       .maximumMaterializationItems = 500,
                       .maximumFrameBytes = 64 * 1024 * 1024},
            .expectedBuild = m_options.build,
            .maximumQueuedFrames = 128,
            .maximumQueuedBytes = 128 * 1024 * 1024,
            .responseTimeoutMilliseconds = m_options.responseTimeoutMilliseconds,
            .enforcePeerCredentials = true,
        };
        m_client = std::make_unique<protocol::SocketDaemonClient>(std::move(socketOptions), this);
        static_cast<void>(m_client->attachEventSink(*this));
        connect(m_client.get(), &protocol::SocketDaemonClient::connectionClosed, this,
                &GuiDaemonSession::onDaemonDisconnected);
        connect(m_client.get(), &protocol::SocketDaemonClient::deferredReplyAvailable, this,
                &GuiDaemonSession::resumePendingBootstrap, Qt::QueuedConnection);

        m_cacheParticipant = m_cacheAccessBarrier.registerParticipant({
            .name = QStringLiteral("GUI read connections"),
            .suspend = [this]() -> std::optional<javelin::jmap::cache::DatabaseError>
            {
                m_readConnection = javelin::jmap::cache::ReadOnlyDatabaseConnection{};
                return std::nullopt;
            },
            .resume = [this]() -> std::optional<javelin::jmap::cache::DatabaseError>
            {
                if (const auto error = openReadConnection())
                    return javelin::jmap::cache::DatabaseError{
                        .code = javelin::jmap::cache::DatabaseErrorCode::OpenFailed,
                        .message = error->detail};
                return std::nullopt;
            },
        });
    }

    GuiDaemonSession::~GuiDaemonSession()
    {
        stop();
        if (m_cacheParticipant != 0)
            m_cacheAccessBarrier.unregisterParticipant(m_cacheParticipant);
    }

    std::optional<GuiBootstrapError> GuiDaemonSession::start()
    {
        PerformanceSpan metrics{QStringLiteral("gui"), QStringLiteral("gui_startup")};
        if (m_readyReply.has_value() && !m_inRecovery)
        {
            metrics.finish(QStringLiteral("already_ready"));
            return std::nullopt;
        }
        const auto result = m_pendingBootstrap.has_value() ? continueBootstrap(*m_pendingBootstrap)
                                                           : continueBootstrap({
                                                                 .stage = BootstrapStage::Hello,
                                                                 .initial = true,
                                                                 .allowStart = true,
                                                                 .oldReady = std::nullopt,
                                                             });
        metrics.finish(result.has_value() ? QStringLiteral("error") : QStringLiteral("ready"),
                       result.has_value() ? QString{} : QStringLiteral("cached_view_ready=true"));
        return result;
    }

    std::optional<GuiBootstrapError> GuiDaemonSession::startDaemon()
    {
        PerformanceSpan metrics{QStringLiteral("gui"), QStringLiteral("daemon_start")};
        if (isReady())
        {
            metrics.finish(QStringLiteral("already_ready"));
            return std::nullopt;
        }

        if (const auto error = launchDaemon(true))
        {
            metrics.finish(QStringLiteral("error"));
            return error;
        }

        const bool wasRecovering = m_inRecovery;
        const auto result = m_readyReply.has_value() ? reconnect() : start();
        if (!result.has_value() && wasRecovering && m_inRecovery)
        {
            m_inRecovery = false;
            Q_EMIT recoveryFinished();
        }
        metrics.finish(result.has_value() ? QStringLiteral("error") : QStringLiteral("ready"));
        return result;
    }

    std::optional<GuiBootstrapError> GuiDaemonSession::launchDaemon(const bool enableService)
    {
        PerformanceSpan metrics{QStringLiteral("gui"), QStringLiteral("daemon_launch")};
        if (!m_client->isConnected())
        {
            const auto executable = m_options.daemonExecutable.isEmpty()
                                        ? QDir{QCoreApplication::applicationDirPath()}.filePath(
                                              QStringLiteral("javelind"))
                                        : m_options.daemonExecutable;
            if (canUseSystemdUserService())
            {
                QStringList arguments{QStringLiteral("--user"), QStringLiteral("--no-pager")};
                if (enableService)
                    arguments << QStringLiteral("enable") << QStringLiteral("--now");
                else
                    arguments << QStringLiteral("start");
                arguments << systemdUnitName();
                const auto result =
                    runSystemctl(std::move(arguments), m_options.startTimeoutMilliseconds);
                if (!result.has_value())
                {
                    metrics.finish(QStringLiteral("error"),
                                   enableService
                                       ? QStringLiteral("stage=enable_systemd_user_service")
                                       : QStringLiteral("stage=start_systemd_user_service"));
                    return detailError(
                        GuiBootstrapErrorCode::DaemonStartFailed,
                        QStringLiteral("could not run systemctl --user to start javelind"));
                }
                if (result->exitCode != 0)
                {
                    metrics.finish(QStringLiteral("error"),
                                   enableService
                                       ? QStringLiteral("stage=enable_systemd_user_service")
                                       : QStringLiteral("stage=start_systemd_user_service"));
                    return detailError(
                        GuiBootstrapErrorCode::DaemonStartFailed,
                        systemdFailureDetail(enableService
                                                 ? QStringLiteral("enable --now javelind.service")
                                                 : QStringLiteral("start javelind.service"),
                                             *result));
                }
            }
            else
            {
                QProcess daemonProcess;
                daemonProcess.setProgram(executable);
                daemonProcess.setArguments({QStringLiteral("--runtime-directory"),
                                            m_options.runtimeDirectory, QStringLiteral("--socket"),
                                            m_options.socketPath});
                const auto nullDevice = QProcess::nullDevice();
                daemonProcess.setStandardInputFile(nullDevice);
                if (qEnvironmentVariableIsSet("JAVELIN_FORWARD_DAEMON_STDIO"))
                {
                    // startDetached() does not forward process channels. Explicit device files keep
                    // development diagnostics attached to the terminal that launched `make run`.
                    daemonProcess.setStandardOutputFile(QStringLiteral("/dev/stdout"));
                    daemonProcess.setStandardErrorFile(QStringLiteral("/dev/stderr"));
                }
                else
                {
                    daemonProcess.setStandardOutputFile(nullDevice);
                    daemonProcess.setStandardErrorFile(nullDevice);
                }
                if (!daemonProcess.startDetached())
                {
                    metrics.finish(QStringLiteral("error"), QStringLiteral("stage=start_daemon"));
                    return detailError(
                        GuiBootstrapErrorCode::DaemonStartFailed,
                        QStringLiteral("could not start javelind: %1").arg(executable));
                }
            }

            QElapsedTimer timer;
            timer.start();
            while (!m_client->isConnected() && timer.elapsed() < m_options.startTimeoutMilliseconds)
            {
                QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
                QThread::msleep(20);
                static_cast<void>(m_client->connectToDaemon());
            }
            if (!m_client->isConnected())
            {
                metrics.finish(QStringLiteral("timeout"));
                return detailError(GuiBootstrapErrorCode::DaemonUnavailable,
                                   QStringLiteral("javelind did not become available"));
            }
        }
        metrics.finish(QStringLiteral("ready"));
        return std::nullopt;
    }

    std::optional<GuiBootstrapError> GuiDaemonSession::replaceIncompatibleDaemon()
    {
        PerformanceSpan metrics{QStringLiteral("gui"), QStringLiteral("daemon_replace")};
        const auto processId = m_client->daemonProcessId();
        m_client->disconnectFromDaemon();
        if (!processId.has_value())
        {
            metrics.finish(QStringLiteral("error"), QStringLiteral("stage=peer_process"));
            return detailError(GuiBootstrapErrorCode::IncompatibleDaemon,
                               QStringLiteral("javelind is from another build and its process "
                                              "cannot be identified to replace it"));
        }
        if (const auto failure =
                stopProcess(static_cast<pid_t>(*processId), m_options.startTimeoutMilliseconds))
        {
            const bool timedOut = *failure == ProcessStopFailure::Timeout;
            metrics.finish(timedOut ? QStringLiteral("timeout") : QStringLiteral("error"),
                           timedOut ? QString{} : QStringLiteral("stage=terminate"));
            return detailError(
                GuiBootstrapErrorCode::IncompatibleDaemon,
                (timedOut ? QStringLiteral("javelind %1 from another build did not exit")
                          : QStringLiteral("could not stop javelind %1 from another build"))
                    .arg(*processId));
        }
        qInfo().noquote()
            << QStringLiteral("Replaced javelind %1 from another build").arg(*processId);
        const auto error = launchDaemon(false);
        metrics.finish(error.has_value() ? QStringLiteral("error") : QStringLiteral("ready"));
        return error;
    }

    bool GuiDaemonSession::runsFromInstallDirectory()
    {
        return runningFromConfiguredInstallDirectory();
    }

    bool GuiDaemonSession::canUseSystemdUserService() const
    {
        if (!runningFromConfiguredInstallDirectory())
            return false;

        const auto result = runSystemctl(
            {QStringLiteral("--user"), QStringLiteral("--no-pager"), QStringLiteral("show"),
             QStringLiteral("--property=LoadState"), QStringLiteral("--value"), systemdUnitName()},
            2000);
        return result.has_value() && result->exitCode == 0 &&
               result->standardOutput.trimmed() == QStringLiteral("loaded");
    }

    std::optional<GuiBootstrapError> GuiDaemonSession::reconnect()
    {
        PerformanceSpan metrics{QStringLiteral("gui"), QStringLiteral("gui_reconnect")};
        const auto result = m_pendingBootstrap.has_value() ? continueBootstrap(*m_pendingBootstrap)
                                                           : continueBootstrap({
                                                                 .stage = BootstrapStage::Hello,
                                                                 .initial = false,
                                                                 .allowStart = false,
                                                                 .oldReady = m_readyReply,
                                                             });
        metrics.finish(result.has_value() ? QStringLiteral("error") : QStringLiteral("ready"));
        return result;
    }

    void GuiDaemonSession::stop()
    {
        if (m_client != nullptr)
            m_client->disconnectFromDaemon();
        m_readConnection = javelin::jmap::cache::ReadOnlyDatabaseConnection{};
        m_readyReply.reset();
        m_pendingBootstrap.reset();
        m_inRecovery = false;
    }

    bool GuiDaemonSession::isReady() const
    {
        return m_readyReply.has_value() && !m_inRecovery && m_client->isConnected();
    }

    const protocol::SettingsSnapshot& GuiDaemonSession::settings() const
    {
        return m_settings;
    }

    const std::optional<protocol::DaemonStatus>& GuiDaemonSession::daemonStatus() const
    {
        return m_daemonStatus;
    }

    std::optional<protocol::DaemonInstanceId> GuiDaemonSession::daemonInstance() const
    {
        if (!m_readyReply.has_value())
            return std::nullopt;
        return m_readyReply->daemon;
    }

    std::optional<protocol::BoundaryError>
    GuiDaemonSession::updateSettings(const protocol::SettingsRevision baseRevision,
                                     protocol::SettingsUpdate update)
    {
        const auto reply =
            m_client->updateSettings({.baseRevision = baseRevision, .update = std::move(update)});
        if (const auto* rejected = std::get_if<protocol::SettingsUpdateRejected>(&reply))
        {
            // Callers rebase a stale update on the snapshot, so it must already be current.
            if (rejected->error.code == protocol::BoundaryErrorCode::StaleSettingsRevision &&
                !refreshSettings().has_value())
                Q_EMIT settingsChanged();
            return rejected->error;
        }

        if (const auto error = refreshSettings())
        {
            return protocol::BoundaryError{
                .code = protocol::BoundaryErrorCode::SettingsStorageFailure,
                .field = QStringLiteral("settings"),
                .detail = error->detail,
            };
        }
        Q_EMIT settingsChanged();
        return std::nullopt;
    }

    QMetaObject::Connection GuiDaemonSession::connectSettingsChanged(QObject* context,
                                                                     std::function<void()> callback)
    {
        return connect(this, &GuiDaemonSession::settingsChanged, context, std::move(callback));
    }

    std::optional<protocol::BoundaryError>
    GuiDaemonSession::requestAccountRefresh(const QString& accountId)
    {
        PerformanceSpan metrics{QStringLiteral("gui"), QStringLiteral("command_admission"),
                                QStringLiteral("kind=refresh_account")};
        const auto reply = m_client->submitCommand(
            {.id = protocol::CommandId{.value = QUuid::createUuid()},
             .command = protocol::RefreshAccountCommand{.accountId = accountId, .force = true}});
        if (const auto* rejected = std::get_if<protocol::CommandRejected>(&reply))
        {
            metrics.finish(QStringLiteral("rejected"));
            return rejected->error;
        }
        metrics.finish(QStringLiteral("accepted"));
        return std::nullopt;
    }

    QFuture<protocol::CommandReply>
    GuiDaemonSession::submitRemoteActionAsync(const protocol::ActionId action, QByteArray payload,
                                              const protocol::CommandId id)
    {
        return m_client->submitCommandAsync({
            .id = id,
            .command =
                protocol::RemoteActionCommand{.action = action, .payload = std::move(payload)},
        });
    }

    CacheAccessBarrier::ParticipantId
    GuiDaemonSession::registerCacheParticipant(CacheAccessBarrier::Participant participant)
    {
        return m_cacheAccessBarrier.registerParticipant(std::move(participant));
    }

    void GuiDaemonSession::unregisterCacheParticipant(
        const CacheAccessBarrier::ParticipantId participant)
    {
        m_cacheAccessBarrier.unregisterParticipant(participant);
    }

    const QString& GuiDaemonSession::databasePath() const
    {
        return m_databasePath;
    }

    bool GuiDaemonSession::readConnectionOpen() const
    {
        return !m_readConnection.connectionName().isEmpty();
    }

    void GuiDaemonSession::onBoundaryEvent(const protocol::BoundaryEvent& event)
    {
        std::visit(
            [this](const auto& value)
            {
                using Event = std::decay_t<decltype(value)>;
                if constexpr (std::is_same_v<Event, protocol::CacheInvalidation>)
                {
                    m_currentEpoch = std::max(m_currentEpoch, value.epoch.value);
                    Q_EMIT cacheInvalidated(value);
                    Q_EMIT cacheChanged();
                }
                else if constexpr (std::is_same_v<Event, protocol::ThreadMaterializationProgress>)
                {
                    Q_EMIT threadMaterializationProgress(value);
                }
                else if constexpr (std::is_same_v<Event, protocol::OperationCompleted>)
                {
                    Q_EMIT operationCompleted(value.operation, value.result);
                }
                else if constexpr (std::is_same_v<Event, protocol::OperationFailed>)
                {
                    Q_EMIT operationFailed(value.operation, value.error);
                }
                else if constexpr (std::is_same_v<Event, protocol::CacheAccessSuspendRequested>)
                {
                    QTimer::singleShot(0, this, [this, request = value]
                                       { acknowledgeCacheSuspend(request); });
                }
                else if constexpr (std::is_same_v<Event, protocol::CacheAccessResumed>)
                {
                    m_currentEpoch = std::max(m_currentEpoch, value.epoch.value);
                    m_databasePath = value.cacheDatabasePath;
                    if (const auto error = resumeReadAccess())
                    {
                        beginRecovery(error->detail);
                    }
                    else
                    {
                        if (m_readyReply.has_value())
                        {
                            m_readyReply->cache = value.cache;
                            m_readyReply->cacheDatabasePath = value.cacheDatabasePath;
                        }
                        Q_EMIT cacheChanged();
                    }
                }
                else if constexpr (std::is_same_v<Event, protocol::ActivationRequested>)
                {
                    Q_EMIT activationRequested(value.route);
                }
                else if constexpr (std::is_same_v<Event, protocol::DaemonStatusChanged>)
                {
                    m_daemonStatus = value.status;
                    Q_EMIT daemonStatusChanged(value.status);
                }
                else if constexpr (std::is_same_v<Event, protocol::SettingsUpdated>)
                {
                    if (!refreshSettings().has_value())
                        Q_EMIT settingsChanged();
                }
                else if constexpr (std::is_same_v<Event, protocol::DaemonLogEntries>)
                {
                    for (const auto& entry : value.entries)
                    {
                        Q_EMIT daemonLogEntryAdded({
                            .timestamp = QDateTime::fromMSecsSinceEpoch(
                                static_cast<qint64>(entry.timestampMilliseconds)),
                            .level = static_cast<QtMsgType>(entry.level),
                            .subsystem = entry.subsystem,
                            .message = entry.message,
                        });
                    }
                }
                else if constexpr (std::is_same_v<Event, protocol::DaemonShutdownRequested>)
                {
                    Q_EMIT daemonShutdownRequested();
                }
            },
            event);
    }

    std::optional<GuiBootstrapError> GuiDaemonSession::connectAndHandshake(const bool allowStart)
    {
        PerformanceSpan metrics{QStringLiteral("gui"), QStringLiteral("daemon_handshake"),
                                QStringLiteral("allow_start=%1").arg(allowStart)};
        if (!m_client->isConnected())
        {
            if (const auto error = m_client->connectToDaemon())
            {
                if (!allowStart || !m_options.startDaemonIfMissing)
                {
                    metrics.finish(QStringLiteral("unavailable"));
                    return transportError(*error);
                }

                if (const auto startError = launchDaemon(false))
                    return startError;
            }
        }

        auto handshake = m_client->hello({.build = m_options.build});
        // Only a starting GUI that is allowed to replaces a daemon from another build. A GUI that
        // merely reconnects may itself be the stale build, and replacing from there would stop
        // the current daemon.
        if (const auto* rejected = std::get_if<protocol::HandshakeRejected>(&handshake);
            rejected != nullptr && allowStart && m_options.replaceDaemonFromAnotherBuild &&
            rejectsAnotherBuild(*rejected))
        {
            if (const auto error = replaceIncompatibleDaemon())
            {
                metrics.finish(QStringLiteral("replace_failed"));
                return error;
            }
            handshake = m_client->hello({.build = m_options.build});
        }
        if (const auto* rejected = std::get_if<protocol::HandshakeRejected>(&handshake))
        {
            const auto bootstrapError =
                rejectsAnotherBuild(*rejected)
                    ? detailError(GuiBootstrapErrorCode::IncompatibleDaemon, rejected->error.detail)
                    : daemonBoundaryError(rejected->error, m_client->isConnected());
            if (bootstrapError.code != GuiBootstrapErrorCode::DaemonBusy)
                m_client->disconnectFromDaemon();
            metrics.finish(QStringLiteral("rejected"));
            return bootstrapError;
        }
        m_readyReply = std::get<protocol::ReadyReply>(handshake);
        m_currentEpoch = m_readyReply->epoch.value;
        metrics.finish(QStringLiteral("ready"));
        return std::nullopt;
    }

    std::optional<GuiBootstrapError> GuiDaemonSession::continueBootstrap(PendingBootstrap bootstrap)
    {
        const auto recordBootstrapError =
            [this, &bootstrap](const BootstrapStage stage,
                               GuiBootstrapError error) -> std::optional<GuiBootstrapError>
        {
            m_inRecovery = true;
            if (error.code == GuiBootstrapErrorCode::DaemonBusy)
            {
                bootstrap.stage = stage;
                m_pendingBootstrap = bootstrap;
            }
            else
            {
                m_pendingBootstrap.reset();
            }
            return error;
        };

        switch (bootstrap.stage)
        {
        case BootstrapStage::Hello:
            if (const auto error = connectAndHandshake(bootstrap.allowStart))
                return recordBootstrapError(BootstrapStage::Hello, *error);
            bootstrap.stage = BootstrapStage::Settings;
            [[fallthrough]];
        case BootstrapStage::Settings:
            if (const auto error = loadSettingsAndCache())
                return recordBootstrapError(BootstrapStage::Settings, *error);
            bootstrap.stage = BootstrapStage::Activation;
            [[fallthrough]];
        case BootstrapStage::Activation:
            if (const auto error = m_client->readyForActivation())
            {
                auto bootstrapError = daemonBoundaryError(*error, m_client->isConnected());
                if (bootstrapError.code != GuiBootstrapErrorCode::DaemonBusy &&
                    m_client->isConnected())
                {
                    m_client->disconnectFromDaemon();
                }
                return recordBootstrapError(BootstrapStage::Activation, std::move(bootstrapError));
            }
            break;
        }

        if (!bootstrap.initial && bootstrap.oldReady.has_value() && m_readyReply.has_value() &&
            (bootstrap.oldReady->cache.instance != m_readyReply->cache.instance ||
             bootstrap.oldReady->cache.schema != m_readyReply->cache.schema))
        {
            if (const auto error = suspendReadAccess())
            {
                m_pendingBootstrap.reset();
                return error;
            }
            if (const auto error = resumeReadAccess())
            {
                m_pendingBootstrap.reset();
                return error;
            }
        }

        const bool wasRecovering = m_inRecovery;
        m_pendingBootstrap.reset();
        m_inRecovery = false;
        if (bootstrap.initial)
            Q_EMIT ready();
        if (!bootstrap.initial || wasRecovering)
            Q_EMIT recoveryFinished();
        return std::nullopt;
    }

    void GuiDaemonSession::resumePendingBootstrap(const protocol::SocketFrameKind requestKind)
    {
        if (!m_pendingBootstrap.has_value())
            return;

        const auto expectedRequestKind = [this]()
        {
            switch (m_pendingBootstrap->stage)
            {
            case BootstrapStage::Hello:
                return protocol::SocketFrameKind::HelloRequest;
            case BootstrapStage::Settings:
                return protocol::SocketFrameKind::GetSettingsRequest;
            case BootstrapStage::Activation:
                return protocol::SocketFrameKind::ReadyForActivationRequest;
            }
            return protocol::SocketFrameKind::ProtocolError;
        }();
        if (requestKind != expectedRequestKind)
            return;

        const auto bootstrap = *m_pendingBootstrap;
        if (const auto error = continueBootstrap(bootstrap);
            error.has_value() && error->code != GuiBootstrapErrorCode::DaemonBusy)
        {
            Q_EMIT recoveryFailed(error->code, error->detail);
        }
    }

    std::optional<GuiBootstrapError> GuiDaemonSession::refreshSettings()
    {
        PerformanceSpan metrics{QStringLiteral("gui"), QStringLiteral("settings_read")};
        const auto reply = m_client->getSettings();
        if (const auto* rejected = std::get_if<protocol::SettingsReadRejected>(&reply))
        {
            metrics.finish(QStringLiteral("rejected"));
            if (rejected->error.code == protocol::BoundaryErrorCode::TransportUnavailable)
                return daemonBoundaryError(rejected->error, m_client->isConnected());
            return detailError(GuiBootstrapErrorCode::SettingsUnavailable, rejected->error.detail);
        }
        m_settings = std::get<protocol::SettingsSnapshotReply>(reply).snapshot;
        metrics.finish(QStringLiteral("ready"));
        return std::nullopt;
    }

    std::optional<GuiBootstrapError> GuiDaemonSession::loadSettingsAndCache()
    {
        if (const auto error = refreshSettings())
            return error;

        if (!m_readyReply.has_value() || m_readyReply->cacheDatabasePath.isEmpty())
            return detailError(GuiBootstrapErrorCode::CacheUnavailable,
                               QStringLiteral("daemon did not provide a cache path"));
        m_databasePath = m_readyReply->cacheDatabasePath;
        return openReadConnection();
    }

    std::optional<GuiBootstrapError> GuiDaemonSession::openReadConnection()
    {
        PerformanceSpan metrics{QStringLiteral("gui"), QStringLiteral("cache_read_connection")};
        if (m_databasePath.isEmpty())
        {
            metrics.finish(QStringLiteral("error"), QStringLiteral("stage=path"));
            return detailError(GuiBootstrapErrorCode::CacheUnavailable,
                               QStringLiteral("daemon did not provide a cache path"));
        }
        if (readConnectionOpen())
        {
            metrics.finish(QStringLiteral("already_open"));
            return std::nullopt;
        }
        auto opened = javelin::jmap::cache::GuiDatabaseFactory{
            javelin::jmap::cache::ReadOnlyThreadConnectionFactoryOptions{
                .connectionNamePrefix = QStringLiteral("javelin-gui-read"),
                .databasePath = m_databasePath,
            }}.openForCurrentThread("bootstrap");
        if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&opened))
        {
            metrics.finish(QStringLiteral("error"));
            return detailError(GuiBootstrapErrorCode::CacheUnavailable, error->message);
        }
        m_readConnection =
            std::get<javelin::jmap::cache::ReadOnlyDatabaseConnection>(std::move(opened));
        metrics.finish(QStringLiteral("ready"));
        return std::nullopt;
    }

    std::optional<GuiBootstrapError> GuiDaemonSession::suspendReadAccess()
    {
        if (const auto error = m_cacheAccessBarrier.suspend())
            return detailError(GuiBootstrapErrorCode::CacheBarrierFailed, error->message);
        return std::nullopt;
    }

    std::optional<GuiBootstrapError> GuiDaemonSession::resumeReadAccess()
    {
        if (const auto error = m_cacheAccessBarrier.resume())
            return detailError(GuiBootstrapErrorCode::CacheBarrierFailed, error->message);
        return std::nullopt;
    }

    void GuiDaemonSession::beginRecovery(const QString& detail)
    {
        m_inRecovery = true;
        Q_EMIT recoveryStarted(detail);
    }

    void GuiDaemonSession::onDaemonDisconnected(const protocol::SocketDisconnectReason,
                                                const QString& detail)
    {
        const bool wasWaitingForLateReply = m_pendingBootstrap.has_value();
        m_pendingBootstrap.reset();
        if (m_inRecovery)
        {
            // Recovery may itself attempt one reconnect. A failed reconnect emits another socket
            // disconnect, but must not recursively start recovery again: the caller of reconnect()
            // will surface that failure. If a connected-but-slow daemon finally disconnects while
            // we are waiting for its late bootstrap reply, there is no synchronous caller left to
            // report that transition, so terminate the pending recovery exactly once.
            if (wasWaitingForLateReply)
                Q_EMIT recoveryFailed(GuiBootstrapErrorCode::DaemonUnavailable, detail);
            return;
        }
        beginRecovery(detail);
    }

    void GuiDaemonSession::acknowledgeCacheSuspend(protocol::CacheAccessSuspendRequested request)
    {
        if (const auto error = suspendReadAccess())
        {
            beginRecovery(error->detail);
            return;
        }
        if (const auto error = m_client->acknowledgeCacheAccessSuspended({
                .instance = request.instance,
            }))
        {
            beginRecovery(error->detail);
        }
    }
} // namespace javelin::app
