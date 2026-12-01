#include "daemon/DaemonBackgroundController.h"
#include "daemon/NetworkReachabilityPolicy.h"

#include "app/AccountRuntimeManager.h"
#include "app/ApplicationErrorCoordinator.h"
#include "app/CalendarApplicationService.h"
#include "app/CalendarInvitationService.h"
#include "app/CalendarNotificationService.h"
#include "app/ComposePreferences.h"
#include "app/DeferredSendService.h"
#include "app/FullMailSyncService.h"
#include "app/LocalMaintenanceService.h"
#include "app/MailApplicationEventsPorts.h"
#include "app/MailApplicationPorts.h"
#include "app/MailIndexService.h"
#include "app/MailMutationApplicationService.h"
#include "app/MailNotificationService.h"
#include "app/MailQueryApplicationService.h"
#include "app/MailboxSelectionMutation.h"
#include "app/MessageContentApplicationService.h"
#include "app/MessageSelection.h"
#include "daemon/DaemonServices.h"
#include "desktop/notifications/DesktopAuthActionExecutor.h"
#include "desktop/notifications/DesktopNotificationController.h"
#include "desktop/tray/DaemonTrayController.h"

#include <KLocalizedString>
#include <QCoroTask>

#include <QDBusConnection>
#include <QDateTime>
#include <QDebug>
#include <QMetaEnum>
#include <QNetworkInformation>

#include <chrono>
#include <ranges>
#include <utility>
#include <vector>

namespace javelin::app
{
    namespace
    {
        constexpr auto resumeNetworkFallbackDelay = std::chrono::seconds{10};
    }

    DaemonBackgroundController::DaemonBackgroundController(DaemonServices& services,
                                                           QObject* parent)
        : DaemonBackgroundController(services, std::make_unique<DesktopNotificationController>(),
                                     parent)
    {
    }

    DaemonBackgroundController::DaemonBackgroundController(
        DaemonServices& services, std::unique_ptr<DesktopNotificationController> notifications,
        QObject* parent)
        : QObject(parent), m_services(services), m_notifications(std::move(notifications)),
          m_tray(std::make_unique<DaemonTrayController>(services.workScheduler(), this))
    {
        m_resumeNetworkFallbackTimer.setSingleShot(true);
        m_resumeNetworkFallbackTimer.setInterval(resumeNetworkFallbackDelay);
        connect(&m_resumeNetworkFallbackTimer, &QTimer::timeout, this,
                [this]
                {
                    auto* networkInformation = QNetworkInformation::instance();
                    if (networkInformation != nullptr &&
                        reachabilityPermitsNetworkWork(networkInformation->reachability()))
                    {
                        qInfo() << QStringLiteral(
                            "Resume fallback confirms network reachability; reconnecting accounts");
                        m_services.accountRuntimeManager().networkBecameReachable();
                    }
                });
        m_notifications->setParent(this);
        connect(m_notifications.get(), &DesktopNotificationController::notificationActivated, this,
                [this](const QString& accountId, const QString& mailboxId,
                       const QString& mailboxName, const QString& threadId, const QString& emailId,
                       const QString& activationToken)
                {
                    Q_EMIT activationRequested(protocol::OpenMessageRoute{
                        .accountId = accountId,
                        .mailboxId = mailboxId,
                        .mailboxName = mailboxName,
                        .threadId = threadId,
                        .emailId = emailId,
                        .activationToken = activationToken,
                    });
                });
        connect(m_notifications.get(), &DesktopNotificationController::mailArchiveRequested, this,
                [this](const QString& accountId, const QString& mailboxId, const QString& emailId)
                {
                    if (accountId.isEmpty() || mailboxId.isEmpty() || emailId.isEmpty())
                        return;
                    MessageSelection selection;
                    selection.emplace_back(SelectedEmail{.emailId = emailId.toStdString()});
                    auto task = m_services.mailCommandPort().queueMailboxSelectionMutation({
                        .accountId = accountId.toStdString(),
                        .selection = std::move(selection),
                        .operation = MailboxSelectionOperation::Archive,
                        .sourceMailboxId = mailboxId.toStdString(),
                        .destinationMailboxId = std::nullopt,
                    });
                    QCoro::connect(
                        std::move(task), this,
                        [this, accountId = accountId.toStdString()](
                            QueuedMailboxSelectionMutationResult result)
                        {
                            if (const auto* error =
                                    std::get_if<javelin::jmap::OperationError>(&result))
                            {
                                m_notifications->notifyError({}, i18n("Unable to archive message"),
                                                             error->message, false, false);
                                return;
                            }
                            const auto& queued = std::get<QueuedMailboxSelectionMutation>(result);
                            if (queued.queuedEmailCount == 0 || queued.queuedMutations.empty())
                                return;
                            submitNotificationMutations(
                                accountId, queued.queuedMutations.front().patch.operationGroupId,
                                i18n("Unable to archive message"));
                        });
                });
        connect(
            m_notifications.get(), &DesktopNotificationController::mailMarkReadRequested, this,
            [this](const QString& accountId, const QString& emailId)
            {
                if (accountId.isEmpty() || emailId.isEmpty())
                    return;
                auto task = m_services.mailCommandPort().queueMarkEmailRead(accountId.toStdString(),
                                                                            emailId.toStdString());
                QCoro::connect(
                    std::move(task), this,
                    [this, accountId =
                               accountId.toStdString()](QueuedMessageSelectionMutationResult result)
                    {
                        if (const auto* error = std::get_if<javelin::jmap::OperationError>(&result))
                        {
                            m_notifications->notifyError({}, i18n("Unable to mark message read"),
                                                         error->message, false, false);
                            return;
                        }
                        const auto& queued = std::get<QueuedMessageSelectionMutation>(result);
                        if (queued.queuedEmailCount == 0 || queued.queuedMutations.empty())
                            return;
                        submitNotificationMutations(
                            accountId, queued.queuedMutations.front().patch.operationGroupId,
                            i18n("Unable to mark message read"));
                    });
            });
        connect(
            m_notifications.get(), &DesktopNotificationController::mailReplyRequested, this,
            [this](const QString& accountId, const QString& emailId, const QString& activationToken)
            {
                if (accountId.isEmpty() || emailId.isEmpty())
                    return;
                Q_EMIT activationRequested(protocol::ReplyMessageRoute{
                    .accountId = accountId,
                    .emailId = emailId,
                    .activationToken = activationToken,
                });
            });
        auto* authActions = new DesktopAuthActionExecutor(this);
        connect(m_notifications.get(), &DesktopNotificationController::mailAuthCodeCopyRequested,
                authActions, &DesktopAuthActionExecutor::copyCode);
        connect(m_notifications.get(), &DesktopNotificationController::mailAuthLinkOpenRequested,
                authActions, &DesktopAuthActionExecutor::openLink);
        connect(authActions, &DesktopAuthActionExecutor::actionFailed, m_notifications.get(),
                [this](const QString& title, const QString& detail)
                { m_notifications->notifyError({}, title, detail, false, false); });
        connect(m_notifications.get(), &DesktopNotificationController::errorNotificationActivated,
                this,
                [this](const QString& connectionId, const QString& activationToken)
                {
                    Q_EMIT activationRequested(protocol::OpenSettingsRoute{
                        .connectionId = connectionId,
                        .activationToken = activationToken,
                    });
                });
    }

    DaemonBackgroundController::~DaemonBackgroundController()
    {
        stop();
    }

    void DaemonBackgroundController::start(const bool enableNetworkReachability)
    {
        if (m_started)
            return;
        m_started = true;

        auto& accountRuntime = m_services.accountRuntimeManager();
        auto& notificationService = m_services.mailNotificationService();
        notificationService.setDeliveryPort(m_notifications.get());
        const auto cacheCommitted = [this](MailCacheChange change)
        {
            const auto& background = change.background;
            if (background.vaultProjectionWorkQueued)
                m_services.localMaintenanceService().requestReplay();
            if (!background.offlineCatchUp.empty())
            {
                if (background.offlineCatchUp.accountWide)
                {
                    m_services.fullMailSyncService().requestCatchUp(change.accountId.toStdString());
                }
                else
                {
                    std::vector<std::string> mailboxIds;
                    mailboxIds.reserve(
                        static_cast<std::size_t>(background.offlineCatchUp.mailboxIds.size()));
                    for (const auto& mailboxId : background.offlineCatchUp.mailboxIds)
                        mailboxIds.push_back(mailboxId.toStdString());
                    m_services.fullMailSyncService().requestCatchUp(change.accountId.toStdString(),
                                                                    std::move(mailboxIds));
                }
            }
            if (background.rawSourceAvailabilityChanged)
                m_services.mailIndexService().requestIndex(change.accountId.toStdString());
            if (background.mailboxCountsChanged)
                refreshTrayUnreadCount();
        };
        connect(&accountRuntime, &AccountRuntimeManager::cacheCommitted, this, cacheCommitted);
        connect(&accountRuntime, &AccountRuntimeManager::accountStatusChanged, this,
                [this](const QString&, AccountSyncCoordinator::Status)
                { refreshTrayUnreadCount(); });
        connect(&m_services.mailQueryApplicationService(),
                &MailQueryApplicationService::cacheCommitted, this, cacheCommitted);
        connect(&m_services.mailMutationApplicationService(),
                &MailMutationApplicationService::cacheCommitted, this, cacheCommitted);
        connect(&m_services.messageContentApplicationService(),
                &MessageContentApplicationService::cacheCommitted, this, cacheCommitted);
        connect(&m_services.errorCoordinator(), &ApplicationErrorCoordinator::incidentRaised, this,
                [this](const QString& connectionId, const QString&, const QString& title,
                       const QString& message, const bool persistent, const bool opensSettings)
                {
                    m_notifications->notifyError(connectionId, title, message, persistent,
                                                 opensSettings);
                });
        connect(&m_services.calendarNotificationService(),
                &CalendarNotificationService::reminderDue, this,
                [this](const QString& key, const QString& title, const QString& message)
                {
                    if (m_notifications->notifyCalendarEvent(key, title, message))
                        m_services.calendarNotificationService().deliveryAccepted(key);
                    else
                        m_services.calendarNotificationService().deliveryFailed(key);
                });
        connect(m_notifications.get(), &DesktopNotificationController::calendarNotificationAction,
                this,
                [this](const QString& key, const bool snooze)
                {
                    if (snooze)
                        m_services.calendarNotificationService().snooze(key);
                    else
                        m_services.calendarNotificationService().dismiss(key);
                });
        connect(&m_services.calendarInvitationService(),
                &CalendarInvitationService::invitationReady, this,
                [this](const QString& key, const QString& calendarAccountId, const QString& eventId,
                       const QString& recurrenceId, const QString& navigationDate,
                       const QString& title, const QString& message)
                {
                    if (m_notifications->notifyCalendarInvitation(key, calendarAccountId, eventId,
                                                                  recurrenceId, navigationDate,
                                                                  title, message))
                        m_services.calendarInvitationService().deliveryAccepted(key);
                    else
                        m_services.calendarInvitationService().deliveryFailed(key);
                });
        connect(&m_services.calendarInvitationService(),
                &CalendarInvitationService::invitationResolved, m_notifications.get(),
                &DesktopNotificationController::closeCalendarInvitation);
        connect(m_notifications.get(), &DesktopNotificationController::calendarInvitationActivated,
                this,
                [this](const QString&, const QString& calendarAccountId, const QString& eventId,
                       const QString& recurrenceId, const QString& navigationDate,
                       const QString& activationToken)
                {
                    Q_EMIT activationRequested(protocol::OpenCalendarEventRoute{
                        .calendarAccountId = calendarAccountId,
                        .eventId = eventId,
                        .recurrenceId = recurrenceId.isEmpty()
                                            ? std::nullopt
                                            : std::optional<QString>{recurrenceId},
                        .navigationDate = navigationDate,
                        .activationToken = activationToken,
                    });
                });
        connect(&m_services.deferredSendService(), &DeferredSendService::undoableSendScheduled,
                this,
                [this](const QString& sendId, const QString& title, const QString& message,
                       const int timeoutMs)
                {
                    if (ComposePreferences::undoSendUsesDialog())
                    {
                        Q_EMIT activationRequested(protocol::ShowUndoSendDialogRoute{
                            .sendId = sendId,
                            .title = title,
                            .message = message,
                            .deadlineEpochMilliseconds =
                                QDateTime::currentMSecsSinceEpoch() + timeoutMs,
                        });
                        return;
                    }
                    const bool lifetimeTracked =
                        m_notifications->notifyUndoableSend(sendId, title, message, timeoutMs);
                    if (lifetimeTracked)
                        m_services.deferredSendService().notificationWindowPresented(sendId);
                });
        connect(
            &m_services.deferredSendService(), &DeferredSendService::undoableSendWaiting,
            m_notifications.get(),
            [this](const QString& sendId, const QString& title, const QString& message)
            { static_cast<void>(m_notifications->notifyUndoableSend(sendId, title, message, 0)); });
        connect(&m_services.deferredSendService(), &DeferredSendService::undoableSendClosed, this,
                [this](const QString& sendId)
                {
                    m_notifications->closeUndoableSendNotification(sendId);
                    Q_EMIT activationRequested(
                        protocol::CloseUndoSendDialogRoute{.sendId = sendId});
                });
        connect(m_notifications.get(), &DesktopNotificationController::undoableSendWindowEnded,
                this, [this](const QString& sendId, DesktopNotificationCloseReason)
                { m_services.deferredSendService().notificationWindowEnded(sendId); });
        connect(m_notifications.get(), &DesktopNotificationController::undoSendRequested, this,
                [this](const QString& sendId)
                {
                    const auto cancelled = m_services.deferredSendService().cancelTargeted(sendId);
                    if (const auto* error = std::get_if<javelin::jmap::OperationError>(&cancelled))
                    {
                        m_notifications->notifyError({}, QStringLiteral("Unable to undo message"),
                                                     error->message, false, false);
                    }
                    else if (!std::get<bool>(cancelled))
                    {
                        m_notifications->notifyError(
                            {}, QStringLiteral("Unable to undo message"),
                            QStringLiteral("The message has already started sending."), false,
                            false);
                    }
                });
        connect(&m_services.deferredSendService(), &DeferredSendService::draftRestoreRequested,
                this,
                [this](const QString& accountId, const QString& draftEmailId,
                       const QString& composeSessionId)
                {
                    Q_EMIT activationRequested(protocol::RestoreDraftRoute{
                        .accountId = accountId,
                        .draftEmailId = draftEmailId,
                        .composeSessionId = composeSessionId,
                        .activationToken = {},
                    });
                });
        connect(&m_services.deferredSendService(), &DeferredSendService::sendFailed,
                m_notifications.get(),
                [this](const QString&, const QString& message)
                {
                    m_notifications->notifyError({}, QStringLiteral("Unable to send message"),
                                                 message, true, false);
                });
        connect(m_tray.get(), &DaemonTrayController::raiseGuiRequested, this,
                [this](const QString& activationToken)
                {
                    Q_EMIT activationRequested(
                        protocol::RaiseGuiRoute{.activationToken = activationToken});
                });
        connect(m_tray.get(), &DaemonTrayController::newMessageRequested, this,
                [this] { Q_EMIT activationRequested(protocol::NewMessageRoute{}); });
        connect(m_tray.get(), &DaemonTrayController::inboxRequested, this,
                [this]
                {
                    Q_EMIT activationRequested(protocol::OpenWorkspaceRoute{
                        .section = protocol::WorkspaceSection::Inbox,
                        .activationToken = {},
                    });
                });
        connect(m_tray.get(), &DaemonTrayController::contactsRequested, this,
                [this]
                {
                    Q_EMIT activationRequested(protocol::OpenWorkspaceRoute{
                        .section = protocol::WorkspaceSection::Contacts,
                        .activationToken = {},
                    });
                });
        connect(m_tray.get(), &DaemonTrayController::calendarRequested, this,
                [this]
                {
                    Q_EMIT activationRequested(protocol::OpenWorkspaceRoute{
                        .section = protocol::WorkspaceSection::Calendar,
                        .activationToken = {},
                    });
                });
        connect(m_tray.get(), &DaemonTrayController::taskCenterRequested, this,
                [this] { Q_EMIT activationRequested(protocol::OpenTaskCenterRoute{}); });
        connect(m_tray.get(), &DaemonTrayController::stopBackgroundServiceRequested, this,
                &DaemonBackgroundController::shutdownRequested);

        if (enableNetworkReachability)
            setupNetworkReachability();

        if (const auto error = notificationService.recoverDispatches())
            qWarning().noquote() << QStringLiteral("Recover mail notification delivery:")
                                 << error->message;
        else
            for (const auto& accountId : accountRuntime.configuredAccountIds())
                notificationService.accountChanged(QString::fromStdString(accountId));
        m_services.deferredSendService().start();
        m_services.calendarNotificationService().start();
        m_services.calendarInvitationService().start();
        for (const auto& ownerAccountId :
             m_services.calendarApplicationService().calendarMetadataReadyOwners())
        {
            const auto owner = QString::fromStdString(ownerAccountId);
            m_services.calendarInvitationService().accountChanged(owner);
            m_services.calendarNotificationService().calendarMetadataReady(owner);
        }
        refreshTrayUnreadCount();
        if (!m_tray->start())
            qInfo() << QStringLiteral("Tray integration is unavailable; daemon services continue");
    }

    void DaemonBackgroundController::stop()
    {
        m_notifications->closeAllUndoableSendNotifications();
        if (!m_started && !m_tray->isAvailable())
            return;
        m_services.mailNotificationService().setDeliveryPort(nullptr);
        m_resumeNetworkFallbackTimer.stop();
        if (auto* networkInformation = QNetworkInformation::instance();
            networkInformation != nullptr)
            disconnect(networkInformation, nullptr, this, nullptr);
        static_cast<void>(QDBusConnection::systemBus().disconnect(
            QStringLiteral("org.freedesktop.login1"), QStringLiteral("/org/freedesktop/login1"),
            QStringLiteral("org.freedesktop.login1.Manager"), QStringLiteral("PrepareForSleep"),
            this, SLOT(systemPreparingForSleep(bool))));
        m_tray->stop();
        m_started = false;
    }

    void DaemonBackgroundController::setupNetworkReachability()
    {
        if (QNetworkInformation::instance() == nullptr)
        {
            const auto backends = QNetworkInformation::availableBackends();
            const auto networkManager = std::ranges::find_if(
                backends,
                [](const QString& backend)
                {
                    return backend.contains(QStringLiteral("networkmanager"), Qt::CaseInsensitive);
                });
            bool loaded = networkManager != backends.end() &&
                          QNetworkInformation::loadBackendByName(*networkManager);
            if (!loaded)
                loaded = QNetworkInformation::loadDefaultBackend();
            if (!loaded)
            {
                qWarning() << QStringLiteral(
                    "Network reachability backend unavailable; resume watchdog remains active");
                return;
            }
        }

        auto* networkInformation = QNetworkInformation::instance();
        if (networkInformation == nullptr)
            return;

        if (!QDBusConnection::systemBus().connect(
                QStringLiteral("org.freedesktop.login1"), QStringLiteral("/org/freedesktop/login1"),
                QStringLiteral("org.freedesktop.login1.Manager"), QStringLiteral("PrepareForSleep"),
                this, SLOT(systemPreparingForSleep(bool))))
        {
            qWarning() << QStringLiteral("System suspend monitoring unavailable; NetworkManager "
                                         "reachability remains active");
        }

        qInfo().noquote() << QStringLiteral("Network reachability backend: %1")
                                 .arg(networkInformation->backendName());
        const auto applyReachability = [this](const QNetworkInformation::Reachability reachability)
        {
            if (reachabilityPermitsNetworkWork(reachability))
            {
                qInfo().noquote()
                    << QStringLiteral("Network reachability is %1; reconnecting account "
                                      "synchronization")
                           .arg(QLatin1StringView{
                               QMetaEnum::fromType<QNetworkInformation::Reachability>().valueToKey(
                                   static_cast<quint64>(reachability))});
                m_services.accountRuntimeManager().networkBecameReachable();
                return;
            }

            qInfo() << QStringLiteral("Network is disconnected; pausing account synchronization");
            m_services.accountRuntimeManager().networkBecameUnavailable();
        };
        connect(networkInformation, &QNetworkInformation::reachabilityChanged, this,
                applyReachability);
        applyReachability(networkInformation->reachability());
    }

    void DaemonBackgroundController::systemPreparingForSleep(const bool preparingForSleep)
    {
        if (preparingForSleep)
        {
            m_resumeNetworkFallbackTimer.stop();
            qInfo() << QStringLiteral("System is suspending; pausing account synchronization");
            m_services.accountRuntimeManager().networkBecameUnavailable();
            return;
        }

        qInfo() << QStringLiteral(
            "System resumed; waiting for NetworkManager to report network reachability");
        m_resumeNetworkFallbackTimer.start();
    }

    void DaemonBackgroundController::refreshTrayUnreadCount()
    {
        std::uint64_t unreadCount = 0;
        bool attentionRequired = false;
        for (const auto& [accountId, status] : m_services.accountRuntimeManager().accountStatuses())
        {
            attentionRequired =
                attentionRequired || status == AccountSyncCoordinator::Status::AuthenticationPaused;
            const auto mailboxes = m_services.mailboxReader().listMailboxTree(accountId);
            const auto* items =
                std::get_if<std::vector<javelin::jmap::cache::MailboxTreeItem>>(&mailboxes);
            if (items == nullptr)
                continue;

            for (const auto& mailbox : *items)
            {
                if (mailbox.role.has_value() && *mailbox.role == "inbox")
                    unreadCount += mailbox.unreadEmails;
            }
        }
        m_tray->setInboxUnreadCount(unreadCount);
        m_tray->setAttentionRequired(attentionRequired);
    }

    void DaemonBackgroundController::submitNotificationMutations(
        std::string accountId, std::optional<std::string> operationGroupId, QString failureTitle)
    {
        auto task = m_services.mailCommandPort().submitPendingEmailMutations(
            std::move(accountId), std::move(operationGroupId));
        QCoro::connect(
            std::move(task), this,
            [this, failureTitle =
                       std::move(failureTitle)](javelin::jmap::SubmittedEmailMutationsResult result)
            {
                if (const auto* error = std::get_if<javelin::jmap::OperationError>(&result))
                {
                    m_notifications->notifyError({}, failureTitle, error->message, false, false);
                    return;
                }

                const auto& submitted = std::get<javelin::jmap::SubmittedEmailMutations>(result);
                if (submitted.failedEmailCount == 0)
                    return;

                QString detail = i18n("The server rejected the requested message change.");
                for (const auto& item : submitted.items)
                {
                    if (item.error.has_value() && !item.error->empty())
                    {
                        detail = QString::fromStdString(*item.error);
                        break;
                    }
                }
                m_notifications->notifyError({}, failureTitle, detail, false, false);
            });
    }

} // namespace javelin::app
