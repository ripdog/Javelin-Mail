// A minimal javelind stand-in for a given build revision. It answers the GUI bootstrap so tests
// can exercise replacing a daemon from another build with real processes.

#include "protocol/LocalDaemonServer.h"

#include <QCommandLineOption>
#include <QCommandLineParser>
#include <QCoreApplication>
#include <QDir>
#include <QTimer>
#include <QUuid>

#include <atomic>
#include <csignal>

namespace
{
    using namespace javelin::protocol;

    std::atomic_bool terminationRequested = false;

    void requestTermination(int)
    {
        terminationRequested.store(true);
    }

    class BootstrapHandler final : public DaemonRequestHandler
    {
      public:
        explicit BootstrapHandler(QString cachePath) : m_cachePath(std::move(cachePath))
        {
        }

        HandshakeReply handleHello(const HelloRequest&) override
        {
            return ReadyReply{.protocol = {},
                              .daemon = {.value = QUuid::createUuid()},
                              .cache = {.instance = {.value = QUuid::createUuid()},
                                        .schema = {.value = 3},
                                        .dataVersion = {.value = 1}},
                              .cacheDatabasePath = m_cachePath,
                              .epoch = {.value = 1},
                              .settingsRevision = {.value = 1}};
        }

        CommandReply handleCommand(CommandRequest request) override
        {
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
            SettingsSnapshot snapshot;
            snapshot.revision = {.value = 1};
            return SettingsSnapshotReply{.snapshot = std::move(snapshot)};
        }

        SettingsUpdateReply handleUpdateSettings(UpdateSettingsRequest request) override
        {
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
            return std::nullopt;
        }

      private:
        QString m_cachePath;
    };
} // namespace

int main(int argc, char* argv[])
{
    QCoreApplication application{argc, argv};
    QCommandLineParser parser;
    const QCommandLineOption runtimeOption{
        QStringLiteral("runtime-directory"), {}, QStringLiteral("directory")};
    const QCommandLineOption socketOption{QStringLiteral("socket"), {}, QStringLiteral("path")};
    const QCommandLineOption revisionOption{
        QStringLiteral("revision"), {}, QStringLiteral("revision"), QStringLiteral("test")};
    parser.addOption(runtimeOption);
    parser.addOption(socketOption);
    parser.addOption(revisionOption);
    parser.process(application);

    const auto runtimeDirectory = parser.value(runtimeOption);
    const auto socketPath = parser.value(socketOption);
    if (runtimeDirectory.isEmpty() || socketPath.isEmpty())
        return 2;

    BootstrapHandler handler{
        QDir{runtimeDirectory}.filePath(QStringLiteral("javelin-cache.sqlite3"))};
    SocketDaemonEndpoint endpoint{
        handler,
        {.runtimeDirectory = runtimeDirectory,
         .socketPath = socketPath,
         .limits = {},
         .protocol = {},
         .expectedBuild = BuildIdentity{.application = QStringLiteral("Javelin-Mail"),
                                        .revision = parser.value(revisionOption)},
         .maximumQueuedFrames = 8,
         .maximumQueuedBytes = 4 * 1024 * 1024,
         .responseTimeoutMilliseconds = 2000,
         .enforcePeerCredentials = true}};
    if (endpoint.listen().has_value())
        return 3;

    std::signal(SIGTERM, requestTermination);
    QTimer terminationCheck;
    QObject::connect(&terminationCheck, &QTimer::timeout, &application,
                     []
                     {
                         if (terminationRequested.load())
                             QCoreApplication::quit();
                     });
    terminationCheck.start(10);
    const auto result = QCoreApplication::exec();
    endpoint.close();
    return result;
}
