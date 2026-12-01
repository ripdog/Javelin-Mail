#include "gui/shell/MainWindow.h"

#include "app/AccountApplicationPorts.h"
#include "app/AccountRefreshApplicationPorts.h"
#include "app/ComposeApplicationPorts.h"
#include "app/IdentityApplicationPorts.h"
#include "app/MailApplicationEventsPorts.h"
#include "app/MailboxSession.h"
#include "app/MessageContentApplicationPorts.h"
#include "app/MessageListSession.h"
#include "app/MessageListSessionFactory.h"
#include "app/MessageNavigationPort.h"
#include "app/OutboxSession.h"
#include "app/PerformanceMetrics.h"
#include "app/SearchSession.h"
#include "app/UndoApplicationPorts.h"
#include "gui/FontUtils.h"
#include "gui/IconUtils.h"
#include "gui/calendar/CalendarEventContextMenuEditorDialog.h"
#include "gui/compose/MailtoParser.h"
#include "gui/developer/DeveloperOptionsDialog.h"
#include "gui/identity/IdentityManagerDialog.h"
#include "gui/logging/LogViewerDialog.h"
#include "gui/mailboxes/MailboxFavourites.h"
#include "gui/mailboxes/MailboxPresentation.h"
#include "gui/mailboxes/MailboxPropertiesDialog.h"
#include "gui/mailboxes/MailboxSelection.h"
#include "gui/mailboxes/MailboxTreeModel.h"
#include "gui/mailboxes/MailboxTreeView.h"
#include "gui/messages/InfiniteScroll.h"
#include "gui/messages/MessageDragListView.h"
#include "gui/messages/MessageListDelegate.h"
#include "gui/messages/MessageListModel.h"
#include "gui/messages/MessageListPanePresenter.h"
#include "gui/messages/MessageSelectionRestoration.h"
#include "gui/messageview/MessageViewContainer.h"
#include "gui/search/SearchDialog.h"
#include "gui/settings/ConnectionSettingsAdapter.h"
#include "gui/settings/GuiSettings.h"
#include "gui/settings/PreferencesDialog.h"
#include "gui/shell/AccountRefreshController.h"
#include "gui/shell/AuthenticationPromptCoordinator.h"
#include "gui/shell/CalendarTabController.h"
#include "gui/shell/ComposeTabController.h"
#include "gui/shell/ComposeTabPolicy.h"
#include "gui/shell/ContactsTabController.h"
#include "gui/shell/ElidingLabel.h"
#include "gui/shell/EmailContextMenuEditorDialog.h"
#include "gui/shell/FocusedCommandRouter.h"
#include "gui/shell/LayeredStatusBar.h"
#include "gui/shell/MailActionController.h"
#include "gui/shell/MailExportController.h"
#include "gui/shell/MailImportController.h"
#include "gui/shell/MailWorkspaceController.h"
#include "gui/shell/MainWindowStateStore.h"
#include "gui/shell/MessageCommandController.h"
#include "gui/shell/MessageFileController.h"
#include "gui/shell/MessageListTabBindingPresenter.h"
#include "gui/shell/MessageListTabController.h"
#include "gui/shell/MessageListTabPresenter.h"
#include "gui/shell/MessageNavigationController.h"
#include "gui/shell/MessageReaderBinding.h"
#include "gui/shell/MessageReaderWindow.h"
#include "gui/shell/MessageResponseActions.h"
#include "gui/shell/MessageSelectionController.h"
#include "gui/shell/QuickFilterController.h"
#include "gui/shell/TabActivationPolicy.h"
#include "gui/shell/TabBarPresenter.h"
#include "gui/shell/TabPersistence.h"
#include "gui/shell/ThemeController.h"
#include "gui/sieve/SieveEditorDialog.h"
#include "gui/translation/TranslationService.h"
#include "gui/widgets/IndeterminateProgressBar.h"
#include "jmap/cache/AccountReadRepository.h"
#include "jmap/cache/IdentityReader.h"
#include "jmap/cache/MailTagReader.h"
#include "jmap/cache/MailboxReadRepository.h"
#include "jmap/cache/MessageViewReader.h"
#include "jmap/contacts/ContactIdentityLookup.h"
#include "jmap/contacts/ContactResults.h"
#include "jmap/sync/MailboxQueryDescriptor.h"

#include <QCoroTask>

#include <KActionCollection>
#include <KLocalizedString>
#include <KStandardAction>
#include <KToolBar>
#include <KXMLGUIFactory>

#include <QAbstractButton>
#include <QAction>
#include <QActionGroup>
#include <QApplication>
#include <QCloseEvent>
#include <QCoreApplication>
#include <QDebug>
#include <QDialog>
#include <QElapsedTimer>
#include <QEvent>
#include <QFrame>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QItemSelection>
#include <QItemSelectionModel>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListView>
#include <QLoggingCategory>
#include <QMenu>
#include <QMenuBar>
#include <QMessageBox>
#include <QMetaObject>
#include <QMouseEvent>
#include <QProgressBar>
#include <QPushButton>
#include <QScrollBar>
#include <QShortcut>
#include <QSignalBlocker>
#include <QSizePolicy>
#include <QSplitter>
#include <QStackedWidget>
#include <QStyle>
#include <QTabBar>
#include <QTimer>
#include <QToolButton>
#include <QTreeView>
#include <QVBoxLayout>

#include <QWidget>

#include <algorithm>
#include <chrono>
#include <iterator>
#include <type_traits>
#include <utility>
#include <variant>

namespace javelin::gui::shell
{
    Q_LOGGING_CATEGORY(logGuiMailbox, "gui.mailbox")
    Q_LOGGING_CATEGORY(logUserOperations, "user.operations")
    void MainWindow::presentError(const javelin::jmap::OperationError& error)
    {
        qCWarning(logUserOperations).noquote() << "operation failed" << error.message;
        m_statusBar->showMessage(error.message, 10000);
    }

    void MainWindow::presentUserInterventionError(const QString& message)
    {
        m_statusBar->showMessage(message, 10000);
        QMessageBox::critical(this, i18n("Action Required"), message);
    }

    namespace
    {
        /// Returns the account ID for the currently selected mailbox tree index.
        /// Works for both account-level nodes and mailbox nodes.
        [[nodiscard]] std::optional<std::string> currentAccountId(const QTreeView& mailboxView)
        {
            const auto current = mailboxView.currentIndex();
            if (!current.isValid())
            {
                return std::nullopt;
            }

            const auto accountId =
                current.data(javelin::gui::mailboxes::MailboxTreeModel::AccountIdRole).toString();
            return accountId.isEmpty() ? std::optional<std::string>{std::nullopt}
                                       : std::optional<std::string>{accountId.toStdString()};
        }

        [[nodiscard]] std::optional<std::string> currentMailboxId(const QTreeView& mailboxView)
        {
            const auto currentIndex = mailboxView.currentIndex();
            if (!currentIndex.isValid())
            {
                return std::nullopt;
            }

            const auto mailboxId =
                currentIndex.data(javelin::gui::mailboxes::MailboxTreeModel::MailboxIdRole)
                    .toString();
            // Empty mailbox id means an account-level node is selected.
            return mailboxId.isEmpty() ? std::optional<std::string>{std::nullopt}
                                       : std::optional<std::string>{mailboxId.toStdString()};
        }

        [[nodiscard]] bool currentIsOutbox(const QTreeView& mailboxView)
        {
            return mailboxView.currentIndex()
                .data(javelin::gui::mailboxes::MailboxTreeModel::OutboxRole)
                .toBool();
        }

        [[nodiscard]] std::optional<std::string> currentMailboxRole(const QTreeView& mailboxView)
        {
            const auto currentIndex = mailboxView.currentIndex();
            if (!currentIndex.isValid())
            {
                return std::nullopt;
            }

            const auto role =
                currentIndex.data(javelin::gui::mailboxes::MailboxTreeModel::MailboxRoleRole)
                    .toString();
            return role.isEmpty() ? std::optional<std::string>{std::nullopt}
                                  : std::optional<std::string>{role.toStdString()};
        }

        [[nodiscard]] std::vector<javelin::protocol::MailboxSelectionSettings>
        withoutMailboxSelection(std::vector<javelin::protocol::MailboxSelectionSettings> selections,
                                const QStringView accountId, const QStringView mailboxId)
        {
            const auto account =
                std::ranges::find(selections, accountId.toString(),
                                  &javelin::protocol::MailboxSelectionSettings::accountId);
            if (account == selections.end())
                return selections;
            std::erase(account->mailboxIds, mailboxId.toString());
            return selections;
        }

        [[nodiscard]] bool indexIsUnread(const QModelIndex& index)
        {
            return index.isValid() &&
                   index.data(javelin::gui::messages::MessageListModel::IsUnreadRole).toBool();
        }

        using javelin::gui::mailboxes::findMailboxIndexForSelection;

        [[nodiscard]] std::optional<javelin::jmap::cache::MailboxTreeItem>
        findMailboxByRole(javelin::jmap::cache::MailboxReader& mailboxReader,
                          const std::string_view accountId, const std::string_view role)
        {
            const auto result = mailboxReader.listMailboxTree(accountId);
            const auto* mailboxes =
                std::get_if<std::vector<javelin::jmap::cache::MailboxTreeItem>>(&result);
            if (mailboxes == nullptr)
            {
                return std::nullopt;
            }

            for (const auto& mailbox : *mailboxes)
            {
                if (mailbox.role == std::optional<std::string>{std::string{role}})
                {
                    return mailbox;
                }
            }

            return std::nullopt;
        }

        [[nodiscard]] QString
        sortPropertyLabel(const javelin::jmap::query::EmailListSortProperty property)
        {
            switch (property)
            {
            case javelin::jmap::query::EmailListSortProperty::ReceivedAt:
                return i18n("Date received");
            case javelin::jmap::query::EmailListSortProperty::SentAt:
                return i18n("Date sent");
            case javelin::jmap::query::EmailListSortProperty::From:
                return i18nc("@item message sort property", "From");
            case javelin::jmap::query::EmailListSortProperty::To:
                return i18nc("@item message sort property", "To");
            case javelin::jmap::query::EmailListSortProperty::Subject:
                return i18nc("@item message sort property", "Subject");
            case javelin::jmap::query::EmailListSortProperty::Size:
                return i18nc("@item message sort property", "Size");
            }

            return i18n("Date received");
        }

        [[nodiscard]] QString
        sortDirectionLabel(const javelin::jmap::query::EmailListSortDirection direction)
        {
            return direction == javelin::jmap::query::EmailListSortDirection::Ascending
                       ? i18nc("@item message sort direction", "ascending")
                       : i18nc("@item message sort direction", "descending");
        }

    } // namespace

    MainWindow::MainWindow(javelin::gui::settings::GuiSettings& settings,
                           javelin::app::AccountCommandPort& accountCommandPort,
                           javelin::jmap::cache::AccountReader& accountReader,
                           javelin::jmap::cache::MailboxReader& mailboxReader,
                           javelin::jmap::cache::MailTagReader& mailTagReader,
                           javelin::jmap::contacts::ContactIdentityLookup& contactIdentityLookup,
                           javelin::jmap::cache::IdentityReader& identityReader,
                           javelin::jmap::cache::MessageViewReader& messageViewReader,
                           QString databasePath,
                           javelin::gui::translation::TranslationService& translationService,
                           javelin::app::DeveloperDiagnosticsPort& developerDiagnosticsPort,
                           javelin::app::DeveloperMaintenancePort& developerMaintenancePort,
                           javelin::app::DaemonLogPort& daemonLogPort,
                           javelin::app::MailCommandPort& mailCommandPort,
                           javelin::app::MailExportPort& mailExportPort,
                           javelin::app::MailImportPort& mailImportPort,
                           javelin::app::SieveCommandPort& sieveCommandPort,
                           javelin::app::IdentityCommandPort& identityCommandPort,
                           javelin::app::AccountRefreshPort& accountRefreshPort,
                           javelin::app::OnboardingPort& onboardingPort,
                           javelin::app::MessageContentPort& messageContentPort,
                           javelin::app::MessageListSessionFactoryPort& messageListSessionFactory,
                           javelin::app::MailApplicationEventsPort& mailEvents,
                           javelin::app::MessageNavigationPort& messageNavigationPort,
                           javelin::app::UndoCommandPort& undoCommandPort,
                           MainWindowFeatureFactories featureFactories, QWidget* parent)
        : KXmlGuiWindow(parent), m_settings(settings), m_accountCommandPort(accountCommandPort),
          m_accountReader(accountReader), m_mailboxReader(mailboxReader),
          m_mailTagReader(mailTagReader), m_contactIdentityLookup(contactIdentityLookup),
          m_identityReader(identityReader), m_messageViewReader(messageViewReader),
          m_databasePath(std::move(databasePath)), m_translationService(translationService),
          m_developerDiagnosticsPort(developerDiagnosticsPort),
          m_developerMaintenancePort(developerMaintenancePort), m_daemonLogPort(daemonLogPort),
          m_mailCommandPort(mailCommandPort), m_sieveCommandPort(sieveCommandPort),
          m_identityCommandPort(identityCommandPort), m_accountRefreshPort(accountRefreshPort),
          m_onboardingPort(onboardingPort), m_messageContentPort(messageContentPort),
          m_mailEvents(mailEvents), m_messageNavigationPort(messageNavigationPort),
          m_undoCommandPort(undoCommandPort),
          m_mailWorkspaceController(std::make_unique<MailWorkspaceController>(
              messageListSessionFactory, messageWindowSize, this)),
          m_emailListSort(m_mailWorkspaceController->sort()),
          m_activeTabIndex(m_mailWorkspaceController->activeIndex()),
          m_tabs(m_mailWorkspaceController->tabs())
    {
        m_statusBar = new LayeredStatusBar(this);
        setStatusBar(m_statusBar);
        m_messageFileController = new MessageFileController(m_settings, m_messageContentPort,
                                                            m_messageViewReader, this, this);
        connect(m_messageFileController, &MessageFileController::statusMessage, this,
                [this](const QString& message, const int durationMilliseconds)
                {
                    if (durationMilliseconds > 0)
                        m_statusBar->showMessage(message, durationMilliseconds);
                    else
                        m_statusBar->showMessage(message);
                });
        connect(m_messageFileController, &MessageFileController::operationFailed, this,
                [this](const javelin::jmap::OperationError& error) { presentError(error); });
        connect(m_messageFileController, &MessageFileController::userInterventionRequired, this,
                &MainWindow::presentUserInterventionError);
        m_mailExportController = new MailExportController(mailExportPort, m_accountReader,
                                                          m_mailboxReader, m_settings, *this, this);
        connect(m_mailExportController, &MailExportController::statusMessage, this,
                [this](const QString& message, const int durationMilliseconds)
                { m_statusBar->showMessage(message, durationMilliseconds); });
        connect(m_mailExportController, &MailExportController::operationFailed, this,
                [this](const javelin::jmap::OperationError& error) { presentError(error); });
        m_mailImportController =
            new MailImportController(mailImportPort, m_accountReader, m_mailboxReader, *this, this);
        connect(m_mailImportController, &MailImportController::statusMessage, this,
                [this](const QString& message, const int durationMilliseconds)
                { m_statusBar->showMessage(message, durationMilliseconds); });
        connect(m_mailImportController, &MailImportController::operationFailed, this,
                [this](const javelin::jmap::OperationError& error) { presentError(error); });
        setupUi();
        connect(&m_undoCommandPort, &javelin::app::UndoCommandPort::historyStateChanged, this,
                [this](const javelin::app::undo::HistoryState&) { updateUndoRedoActions(); });
        connect(
            &m_undoCommandPort, &javelin::app::UndoCommandPort::executionCompleted, this,
            [this](const QString& entryId, const javelin::app::undo::HistoryRefreshScope&)
            {
                refreshViewsFromCache();
                const auto& entries = m_undoCommandPort.entries();
                const auto completed =
                    std::ranges::find(entries, entryId, &javelin::app::undo::HistoryEntry::entryId);
                if (completed == entries.end())
                    return;
                m_statusBar->showMessage(completed->stack == javelin::app::undo::HistoryStack::Redo
                                             ? i18n("Undid %1.", completed->label)
                                             : i18n("Redid %1.", completed->label),
                                         5000);
            });
        connect(&m_undoCommandPort, &javelin::app::UndoCommandPort::executionFailed, this,
                &MainWindow::presentHistoryFailure);
        connect(qApp, &QApplication::focusChanged, this,
                [this](QWidget*, QWidget*) { updateUndoRedoActions(); });
        qApp->installEventFilter(this);
        updateUndoRedoActions();
        m_accountRefreshController = new AccountRefreshController(
            m_settings, m_accountRefreshPort, m_accountReader, m_mailboxReader, this);
        m_authenticationPromptCoordinator = new AuthenticationPromptCoordinator(
            m_settings, m_onboardingPort, *m_accountRefreshController, *this, this);
        connect(m_accountRefreshController, &AccountRefreshController::busyChanged, this,
                [this](const bool busy)
                {
                    m_refreshAction->setEnabled(!busy);
                    m_preferencesAction->setEnabled(!busy);
                });
        connect(m_accountRefreshController, &AccountRefreshController::statusMessage, this,
                [this](const QString& message, const int durationMilliseconds)
                {
                    if (durationMilliseconds > 0)
                        m_statusBar->showMessage(message, durationMilliseconds);
                    else
                        m_statusBar->showMessage(message);
                });
        connect(m_accountRefreshController, &AccountRefreshController::userInterventionRequired,
                this, &MainWindow::presentUserInterventionError);
        connect(m_accountRefreshController, &AccountRefreshController::operationFailed, this,
                [this](const javelin::jmap::OperationError& error) { presentError(error); });
        connect(m_accountRefreshController, &AccountRefreshController::accountRefreshed, this,
                [this](const javelin::jmap::LiveRefreshSummary& summary)
                {
                    if (summary.selectedMailboxId.has_value())
                        markTabsStaleForAccount(summary.accountId,
                                                std::string_view{*summary.selectedMailboxId});
                    else
                        markTabsStaleForAccount(summary.accountId);
                    if (m_tabs.empty() && !currentMailboxId(*m_mailboxView).has_value())
                        m_pendingInitialMailboxAccountId = summary.accountId;
                    reloadAccounts();
                    loadActiveTabFromCache(true);
                    selectPendingInitialMailbox();
                    const auto account =
                        m_settings.accountForCachedId(QString::fromStdString(summary.accountId));
                    const auto accountName =
                        account.displayName.isEmpty() ? i18n("this account") : account.displayName;
                    m_statusBar->showMessage(i18n("Synced %1 mailboxes and %2 messages for %3.",
                                                  summary.mailboxCount, summary.emailCount,
                                                  accountName),
                                             10000);
                });
        connect(m_accountRefreshController, &AccountRefreshController::contactsRefreshed, this,
                [this](const javelin::jmap::contacts::ContactRefreshSummary&)
                { reloadAccounts(); });
        m_calendarTabController = featureFactories.calendar(*m_contentStack, m_tabs, this);
        connect(m_calendarTabController, &CalendarTabController::tabReady, this,
                [this](const int index)
                {
                    m_mailWorkspaceController->setActiveIndex(index);
                    updateTabBar();
                    activateTab(index, false);
                });
        connect(m_calendarTabController, &CalendarTabController::workspaceStateChanged, this,
                &MainWindow::updateActiveContextUi);
        connect(m_calendarTabController, &CalendarTabController::viewModeChanged, this,
                &MainWindow::updateActiveContextUi);
        connect(m_calendarTabController, &CalendarTabController::statusMessage, this,
                [this](const QString& message, const int durationMilliseconds)
                { m_statusBar->showMessage(message, durationMilliseconds); });
        connect(m_calendarTabController, &CalendarTabController::operationFailed, this,
                [this](const javelin::jmap::OperationError& error) { presentError(error); });
        m_contactsTabController = featureFactories.contacts(*m_contentStack, m_tabs, this);
        connect(m_contactsTabController, &ContactsTabController::tabReady, this,
                [this](const int index)
                {
                    m_mailWorkspaceController->setActiveIndex(index);
                    updateTabBar();
                    activateTab(index, false);
                });
        connect(m_contactsTabController, &ContactsTabController::workspaceStateChanged, this,
                &MainWindow::updateActiveContextUi);
        connect(m_contactsTabController, &ContactsTabController::toolbarStateChanged, this,
                &MainWindow::updateActiveContextUi);
        connect(m_contactsTabController, &ContactsTabController::statusMessage, this,
                [this](const QString& message, const int durationMilliseconds)
                { m_statusBar->showMessage(message, durationMilliseconds); });
        connect(m_contactsTabController, &ContactsTabController::userInterventionRequired, this,
                &MainWindow::presentUserInterventionError);
        connect(m_contactsTabController, &ContactsTabController::composeMailRequested, this,
                [this](const QString& accountId, const QString& name, const QString& email)
                {
                    openComposeForRequest({
                        .accountId = accountId.toStdString(),
                        .mode = javelin::jmap::submission::ComposeMode::NewMessage,
                        .referenceEmailId = std::nullopt,
                        .draftEmailId = std::nullopt,
                        .initialTo = {{.name = name.isEmpty()
                                                   ? std::nullopt
                                                   : std::optional<std::string>{name.toStdString()},
                                       .email = email.toStdString()}},
                    });
                });
        connect(m_contactsTabController, &ContactsTabController::searchMailFromRequested, this,
                [this](const QString& accountId, const QString& email)
                {
                    const auto normalizedAccountId = accountId.trimmed();
                    const auto normalizedEmail = email.trimmed();
                    if (normalizedAccountId.isEmpty() || normalizedEmail.isEmpty())
                        return;
                    openOrActivateSearchTab(normalizedAccountId.toStdString(),
                                            javelin::jmap::search::EmailSearchCriteria{
                                                .from = normalizedEmail.toStdString()},
                                            true);
                });
        m_composeTabController = featureFactories.compose(*m_contentStack, m_tabs, this);
        connect(m_composeTabController, &ComposeTabController::tabReady, this,
                [this](const int index)
                {
                    m_mailWorkspaceController->setActiveIndex(index);
                    updateTabBar();
                    activateTab(index, false);
                });
        connect(m_composeTabController, &ComposeTabController::tabBarChanged, this,
                &MainWindow::updateTabBar);
        connect(m_composeTabController, &ComposeTabController::closeRequested, this,
                &MainWindow::closeTab);
        connect(m_composeTabController, &ComposeTabController::statusMessage, this,
                [this](const QString& message, const int durationMilliseconds)
                { m_statusBar->showMessage(message, durationMilliseconds); });
        connect(m_composeTabController, &ComposeTabController::userInterventionRequired, this,
                &MainWindow::presentUserInterventionError);
        connect(m_composeTabController, &ComposeTabController::operationFailed, this,
                [this](const javelin::jmap::OperationError& error) { presentError(error); });
        connect(m_composeTabController, &ComposeTabController::toolbarStateChanged, this,
                &MainWindow::updateActiveContextUi);
        connect(m_composeTabController, &ComposeTabController::manageIdentitiesRequested, this,
                &MainWindow::openSendingIdentitiesFor);
        m_messageListTabBindingPresenter = std::make_unique<MessageListTabBindingPresenter>(
            *m_mailboxModel, *m_mailboxView, *m_messageModel, *m_mailboxPane);
        m_messageSelectionController = std::make_unique<MessageSelectionController>(
            *m_mailboxModel, *m_mailboxView, *m_messageModel, *m_messageView);
        m_messageNavigationController = std::make_unique<MessageNavigationController>(
            m_messageNavigationPort, m_mailWorkspaceController->messageListTabs());
        m_messageReaderContent = new MessageReaderContentBinding(
            *m_messageViewContainer, m_messageViewReader, m_messageContentPort, m_mailEvents, this);
        connect(m_messageReaderContent, &MessageReaderContentBinding::contentUnavailable, this,
                [this](const QString& message) { m_statusBar->showMessage(message, 10000); });
        connect(m_messageReaderContent, &MessageReaderContentBinding::operationFailed, this,
                [this](const javelin::jmap::OperationError& error) { presentError(error); });
        connect(m_messageReaderContent, &MessageReaderContentBinding::contentRefreshed, this,
                [this](const javelin::jmap::MessageContentRefreshSummary& summary)
                {
                    updateEmptyStates();
                    updateMessageListHeader();
                    m_mailActionController->update();
                    if (!summary.usedCachedContent)
                        m_statusBar->showMessage(i18n("Message ready."), 5000);
                });
        connect(m_messageReaderContent, &MessageReaderContentBinding::contentChanged, this,
                &MainWindow::updateEmptyStates);
        connect(m_mailWorkspaceController.get(), &MailWorkspaceController::stateChanged, this,
                [this](javelin::app::MessageListSession* session)
                {
                    if (!m_mailWorkspaceController->ownsActiveSession(session))
                        return;

                    applyActiveTabItemsPreservingSelection(
                        m_messageSelectionController->currentRow());
                    updateEmptyStates();
                    updateMessageListHeader();
                    m_quickFilterController->activate(activeTab());
                    resolveOpenEmailRoute();
                    QTimer::singleShot(0, this, &MainWindow::maybeLoadMoreMessages);
                });
        connect(m_mailWorkspaceController.get(), &MailWorkspaceController::operationFailed, this,
                [this](const javelin::jmap::OperationError& error) { presentError(error); });
        connect(&m_mailEvents, &javelin::app::MailApplicationEventsPort::sessionCapabilitiesChanged,
                this,
                [this](const QString&)
                {
                    reloadAccounts();
                    m_calendarTabController->accountsChanged();
                });
        refreshAccountActionAccounts();
        createActions();
        setupGUI(KXmlGuiWindow::ToolBar | KXmlGuiWindow::Keys | KXmlGuiWindow::Save |
                     KXmlGuiWindow::Create,
                 QStringLiteral("javelinmailui.rc"));
        m_emailContextMenu = qobject_cast<QMenu*>(
            guiFactory()->container(QStringLiteral("email_context_menu"), this));
        if (m_emailContextMenu != nullptr)
        {
            m_mailActionController->configureContextMenu(
                *m_emailContextMenu,
                [this] { return m_settings.workspaceSettings().emailContextMenuLayout; },
                [this](const QList<QAction*>& actions)
                {
                    unplugActionList(QStringLiteral("email_context_menu_layout"));
                    if (!actions.empty())
                        plugActionList(QStringLiteral("email_context_menu_layout"), actions);
                });
        }
        m_calendarTabController->configureEventContextMenu(
            [this] { return m_settings.workspaceSettings().calendarEventContextMenuLayout; },
            {.edit = *m_calendarEventEditAction,
             .duplicate = *m_calendarEventDuplicateAction,
             .move = *m_calendarEventMoveAction,
             .accept = *m_calendarEventAcceptAction,
             .tentative = *m_calendarEventTentativeAction,
             .decline = *m_calendarEventDeclineAction,
             .copyDetails = *m_calendarEventCopyDetailsAction,
             .deleteEvent = *m_calendarEventDeleteAction});
        if (auto* composeToolBar = toolBar(QStringLiteral("composeToolBar"));
            composeToolBar != nullptr)
        {
            if (auto* signatureButton = qobject_cast<QToolButton*>(
                    composeToolBar->widgetForAction(m_composeSignatureAction)))
                signatureButton->setPopupMode(QToolButton::MenuButtonPopup);
        }
        updateActiveContextUi();
        connectSelection();
        connect(&m_messageNavigationPort, &javelin::app::MessageNavigationPort::routeRequested,
                this, &MainWindow::openEmailRoute);
        const auto applyAccountStatus = [this](const QString& accountId, const auto status)
        {
            using Model = javelin::gui::mailboxes::MailboxTreeModel;
            Model::ConnectionStatus modelStatus = Model::ConnectionStatus::Disconnected;
            if (status == javelin::app::MailAccountStatus::Connecting)
            {
                modelStatus = Model::ConnectionStatus::Connecting;
            }
            else if (status == javelin::app::MailAccountStatus::Connected)
            {
                modelStatus = Model::ConnectionStatus::Connected;
            }
            else if (status == javelin::app::MailAccountStatus::AuthenticationPaused)
            {
                modelStatus = Model::ConnectionStatus::AuthenticationPaused;
            }
            m_accountStatuses[accountId.toStdString()] = status;
            m_mailboxModel->setConnectionStatus(accountId, modelStatus);
            m_authenticationPromptCoordinator->updateAccountStatus(accountId, status);
            updateEmptyStates();
        };
        connect(&m_mailEvents, &javelin::app::MailApplicationEventsPort::accountStatusChanged, this,
                applyAccountStatus);
        for (const auto& [accountId, status] : m_mailEvents.accountStatuses())
            applyAccountStatus(QString::fromStdString(accountId), status);
        connect(&m_mailEvents, &javelin::app::MailApplicationEventsPort::cacheInvalidated, this,
                [this](const javelin::app::MailCacheInvalidation& invalidation)
                {
                    const auto& change = invalidation.change;
                    if (change.mailboxTreeChanged)
                    {
                        QSignalBlocker mailboxSelectionBlocker{m_mailboxView->selectionModel()};
                        if (m_mailboxModel->refreshAccount(change.accountId))
                            m_mailboxView->expandAll();
                    }
                    if (change.mailTagsChanged)
                    {
                        m_quickFilterController->rebuildTagsMenu();
                        m_mailActionController->rebuildTagsMenu();
                    }

                    resolveOpenEmailRoute();
                });
        restorePersistentState();

        const auto accounts = m_settings.accounts();
        const auto uninitialized =
            std::ranges::find_if(accounts, javelin::gui::settings::needsInitialAccountBootstrap);
        if (uninitialized != accounts.end())
        {
            QTimer::singleShot(0, this, [this, settings = *uninitialized]
                               { m_accountRefreshController->refreshConnection(settings); });
        }

        auto* stateSaveTimer = new QTimer(this);
        stateSaveTimer->setInterval(std::chrono::minutes{1});
        connect(stateSaveTimer, &QTimer::timeout, this, &MainWindow::savePersistentState);
        stateSaveTimer->start();
    }

    struct MainWindow::ClosedTabState
    {
        PersistedTab tab;
    };

    MainWindow::~MainWindow() = default;

    void MainWindow::openEmailRoute(const javelin::app::OpenEmailRoute& route)
    {
        m_messageCommandController->markEmailRead(route.accountId, route.emailId);

        const auto accountId = QString::fromStdString(route.accountId);
        const auto mailboxId = QString::fromStdString(route.mailboxId);

        reloadAccounts();
        QString mailboxTitle = mailboxId;
        if (route.mailboxName.has_value() && !route.mailboxName->empty())
            mailboxTitle = QString::fromStdString(*route.mailboxName);
        std::optional<std::string> mailboxRole;
        const auto mailboxIndex = findMailboxIndexForSelection(*m_mailboxModel, accountId,
                                                               std::optional<QString>{mailboxId});
        if (mailboxIndex.isValid())
        {
            const auto cachedMailboxTitle =
                mailboxIndex.data(javelin::gui::mailboxes::MailboxTreeModel::MailboxNameRole)
                    .toString();
            if (!cachedMailboxTitle.isEmpty())
                mailboxTitle = cachedMailboxTitle;
            const auto role =
                mailboxIndex.data(javelin::gui::mailboxes::MailboxTreeModel::MailboxRoleRole)
                    .toString();
            if (!role.isEmpty())
                mailboxRole = role.toStdString();
        }

        activateMailboxInHomeTab(route.accountId, route.mailboxId, mailboxTitle, mailboxRole,
                                 false);
        if (auto* tab = activeTab())
            m_messageNavigationController->begin(*tab, route);
        loadActiveTabFromCache(true, false);
        resolveOpenEmailRoute();
    }

    void MainWindow::resolveOpenEmailRoute()
    {
        const auto resolution = m_messageNavigationController->resolve(
            activeTab(), m_messageSelectionController->rowIdentities());
        if (!resolution.route.has_value())
            return;

        const auto& route = *resolution.route;
        if (resolution.currentRow.has_value())
        {
            const auto index = m_messageModel->index(static_cast<int>(*resolution.currentRow), 0);
            if (index.isValid())
            {
                const auto rowEmailId =
                    index.data(javelin::gui::messages::MessageListModel::EmailIdRole).toString();
                if (m_messageSelectionController->selectMessageAlone(rowEmailId))
                {
                    m_messageSelectionController->syncTabSelection(activeTab());
                    if (resolution.completeRoute &&
                        m_messageSelectionController->currentEmailId() ==
                            std::optional<std::string>{route.emailId})
                    {
                        m_messageNavigationController->complete(route.id);
                    }
                }
            }
        }

        setMessageViewSelection(route.accountId, route.mailboxId, route.emailId);
    }

    void MainWindow::createActions()
    {
        const auto iconColor = palette().color(QPalette::Text);
        auto thunderbirdIcon = [iconColor](const QString& resourcePath)
        { return javelin::gui::themedSvgIcon(resourcePath, iconColor); };

        m_undoAction = new QAction(QIcon::fromTheme(QStringLiteral("edit-undo")),
                                   i18nc("@action", "Undo"), this);
        connect(m_undoAction, &QAction::triggered, this, &MainWindow::routeUndo);
        actionCollection()->addAction(QStringLiteral("undo_operation"), m_undoAction);
        actionCollection()->setDefaultShortcut(m_undoAction, QKeySequence::Undo);

        m_redoAction = new QAction(QIcon::fromTheme(QStringLiteral("edit-redo")),
                                   i18nc("@action", "Redo"), this);
        connect(m_redoAction, &QAction::triggered, this, &MainWindow::routeRedo);
        actionCollection()->addAction(QStringLiteral("redo_operation"), m_redoAction);
        auto redoShortcuts = QKeySequence::keyBindings(QKeySequence::Redo);
        const QKeySequence controlShiftZ{Qt::CTRL | Qt::SHIFT | Qt::Key_Z};
        if (!redoShortcuts.contains(controlShiftZ))
            redoShortcuts.prepend(controlShiftZ);
        actionCollection()->setDefaultShortcuts(m_redoAction, redoShortcuts);

        m_closeTabAction = new QAction(QIcon::fromTheme(QStringLiteral("tab-close")),
                                       i18nc("@action", "Close Tab"), this);
        connect(m_closeTabAction, &QAction::triggered, this,
                [this]
                {
                    if (m_activeTabIndex.has_value())
                        closeTab(*m_activeTabIndex);
                });
        actionCollection()->addAction(QStringLiteral("close_tab"), m_closeTabAction);
        actionCollection()->setDefaultShortcuts(m_closeTabAction,
                                                QKeySequence::keyBindings(QKeySequence::Close));

        m_previousTabAction = new QAction(QIcon::fromTheme(QStringLiteral("go-previous")),
                                          i18nc("@action", "Previous Tab"), this);
        connect(m_previousTabAction, &QAction::triggered, this,
                [this] { activateRelativeTab(-1); });
        actionCollection()->addAction(QStringLiteral("previous_tab"), m_previousTabAction);
        actionCollection()->setDefaultShortcuts(
            m_previousTabAction, QKeySequence::keyBindings(QKeySequence::PreviousChild));

        m_nextTabAction = new QAction(QIcon::fromTheme(QStringLiteral("go-next")),
                                      i18nc("@action", "Next Tab"), this);
        connect(m_nextTabAction, &QAction::triggered, this, [this] { activateRelativeTab(1); });
        actionCollection()->addAction(QStringLiteral("next_tab"), m_nextTabAction);
        actionCollection()->setDefaultShortcuts(m_nextTabAction,
                                                QKeySequence::keyBindings(QKeySequence::NextChild));

        m_reopenClosedTabAction = new QAction(QIcon::fromTheme(QStringLiteral("edit-undo")),
                                              i18nc("@action", "Reopen Closed Tab"), this);
        connect(m_reopenClosedTabAction, &QAction::triggered, this,
                &MainWindow::reopenLastClosedTab);
        actionCollection()->addAction(QStringLiteral("reopen_closed_tab"), m_reopenClosedTabAction);
        actionCollection()->setDefaultShortcut(m_reopenClosedTabAction,
                                               QKeySequence{Qt::CTRL | Qt::SHIFT | Qt::Key_T});
        m_reopenClosedTabAction->setEnabled(false);

        m_previousMessageAction = new QAction(QIcon::fromTheme(QStringLiteral("go-up")),
                                              i18nc("@action", "Previous Message"), this);
        connect(m_previousMessageAction, &QAction::triggered, this,
                [this] { moveMessageSelection(-1, false); });
        actionCollection()->addAction(QStringLiteral("previous_message"), m_previousMessageAction);
        actionCollection()->setDefaultShortcut(m_previousMessageAction,
                                               QKeySequence{Qt::ALT | Qt::Key_Up});

        m_nextMessageAction = new QAction(QIcon::fromTheme(QStringLiteral("go-down")),
                                          i18nc("@action", "Next Message"), this);
        connect(m_nextMessageAction, &QAction::triggered, this,
                [this] { moveMessageSelection(1, false); });
        actionCollection()->addAction(QStringLiteral("next_message"), m_nextMessageAction);
        actionCollection()->setDefaultShortcut(m_nextMessageAction,
                                               QKeySequence{Qt::ALT | Qt::Key_Down});

        m_previousUnreadMessageAction =
            new QAction(QIcon::fromTheme(QStringLiteral("mail-unread")),
                        i18nc("@action", "Previous Unread Message"), this);
        connect(m_previousUnreadMessageAction, &QAction::triggered, this,
                [this] { moveMessageSelection(-1, true); });
        actionCollection()->addAction(QStringLiteral("previous_unread_message"),
                                      m_previousUnreadMessageAction);
        actionCollection()->setDefaultShortcut(m_previousUnreadMessageAction,
                                               QKeySequence{Qt::CTRL | Qt::ALT | Qt::Key_Up});

        m_nextUnreadMessageAction = new QAction(QIcon::fromTheme(QStringLiteral("mail-unread")),
                                                i18nc("@action", "Next Unread Message"), this);
        connect(m_nextUnreadMessageAction, &QAction::triggered, this,
                [this] { moveMessageSelection(1, true); });
        actionCollection()->addAction(QStringLiteral("next_unread_message"),
                                      m_nextUnreadMessageAction);
        actionCollection()->setDefaultShortcut(m_nextUnreadMessageAction,
                                               QKeySequence{Qt::CTRL | Qt::ALT | Qt::Key_Down});

        m_focusMailboxTreeAction =
            new QAction(QIcon::fromTheme(QStringLiteral("mail-folder-inbox")),
                        i18nc("@action", "Focus Mailbox Tree"), this);
        connect(m_focusMailboxTreeAction, &QAction::triggered, this,
                [this] { m_mailboxView->setFocus(Qt::ShortcutFocusReason); });
        actionCollection()->addAction(QStringLiteral("focus_mailbox_tree"),
                                      m_focusMailboxTreeAction);
        actionCollection()->setDefaultShortcut(m_focusMailboxTreeAction,
                                               QKeySequence{Qt::ALT | Qt::Key_1});

        m_focusMessageListAction =
            new QAction(QIcon::fromTheme(QStringLiteral("view-list-details")),
                        i18nc("@action", "Focus Message List"), this);
        connect(m_focusMessageListAction, &QAction::triggered, this,
                [this] { m_messageView->setFocus(Qt::ShortcutFocusReason); });
        actionCollection()->addAction(QStringLiteral("focus_message_list"),
                                      m_focusMessageListAction);
        actionCollection()->setDefaultShortcut(m_focusMessageListAction,
                                               QKeySequence{Qt::ALT | Qt::Key_2});

        m_focusMessageReaderAction = new QAction(QIcon::fromTheme(QStringLiteral("mail-read")),
                                                 i18nc("@action", "Focus Message Reader"), this);
        connect(m_focusMessageReaderAction, &QAction::triggered, m_messageViewContainer,
                &javelin::gui::messageview::MessageViewContainer::focusMessageBody);
        actionCollection()->addAction(QStringLiteral("focus_message_reader"),
                                      m_focusMessageReaderAction);
        actionCollection()->setDefaultShortcut(m_focusMessageReaderAction,
                                               QKeySequence{Qt::ALT | Qt::Key_3});

        m_readerActions =
            javelin::gui::messageview::createMessageReaderActions(*m_messageViewContainer, this);
        actionCollection()->addAction(QStringLiteral("find_in_message"), m_readerActions.find);
        actionCollection()->setDefaultShortcuts(m_readerActions.find,
                                                QKeySequence::keyBindings(QKeySequence::Find));
        actionCollection()->addAction(QStringLiteral("print_message"), m_readerActions.print);
        actionCollection()->setDefaultShortcuts(m_readerActions.print,
                                                QKeySequence::keyBindings(QKeySequence::Print));
        actionCollection()->addAction(QStringLiteral("message_zoom_in"), m_readerActions.zoomIn);
        actionCollection()->setDefaultShortcuts(m_readerActions.zoomIn,
                                                QKeySequence::keyBindings(QKeySequence::ZoomIn));
        actionCollection()->addAction(QStringLiteral("message_zoom_out"), m_readerActions.zoomOut);
        actionCollection()->setDefaultShortcuts(m_readerActions.zoomOut,
                                                QKeySequence::keyBindings(QKeySequence::ZoomOut));
        actionCollection()->addAction(QStringLiteral("message_zoom_reset"),
                                      m_readerActions.resetZoom);
        actionCollection()->setDefaultShortcut(m_readerActions.resetZoom,
                                               QKeySequence{Qt::CTRL | Qt::Key_0});

        auto* readingPaneLayoutGroup = new QActionGroup(this);
        readingPaneLayoutGroup->setExclusive(true);
        const auto addReadingPaneLayoutAction =
            [this, readingPaneLayoutGroup](const ReadingPaneLayout layout, const QString& name,
                                           const QString& text, const QString& toolTip)
        {
            auto* action = new QAction(text, readingPaneLayoutGroup);
            action->setCheckable(true);
            action->setToolTip(toolTip);
            action->setChecked(layout == m_readingPaneLayout);
            connect(action, &QAction::triggered, this,
                    [this, layout] { setReadingPaneLayout(layout); });
            actionCollection()->addAction(name, action);
            m_readingPaneLayoutActions.insert_or_assign(layout, action);
        };
        addReadingPaneLayoutAction(
            ReadingPaneLayout::Wide, QStringLiteral("reading_pane_layout_wide"),
            i18nc("@action:inmenu reading pane layout", "Wide"),
            i18nc("@info:tooltip", "Show mailboxes, messages and the reader side by side"));
        addReadingPaneLayoutAction(
            ReadingPaneLayout::Classic, QStringLiteral("reading_pane_layout_classic"),
            i18nc("@action:inmenu reading pane layout", "Classic"),
            i18nc("@info:tooltip", "Show the reader below the message list"));
        addReadingPaneLayoutAction(
            ReadingPaneLayout::ListOnly, QStringLiteral("reading_pane_layout_list_only"),
            i18nc("@action:inmenu reading pane layout", "List Only"),
            i18nc("@info:tooltip", "Hide the reader and open messages in their own windows"));

        m_saveCurrentAction = new QAction(QIcon::fromTheme(QStringLiteral("document-save")),
                                          i18nc("@action", "Save"), this);
        connect(m_saveCurrentAction, &QAction::triggered, this, &MainWindow::routeSaveCurrent);
        actionCollection()->addAction(QStringLiteral("save_current_item"), m_saveCurrentAction);
        actionCollection()->setDefaultShortcut(m_saveCurrentAction, QKeySequence::Save);

        m_exportMailboxAction = new QAction(QIcon::fromTheme(QStringLiteral("document-export")),
                                            i18n("Mailbox…"), this);
        connect(m_exportMailboxAction, &QAction::triggered, this,
                &MainWindow::exportCurrentMailbox);
        actionCollection()->addAction(QStringLiteral("export_mailbox"), m_exportMailboxAction);

        m_exportAccountAction = new QAction(QIcon::fromTheme(QStringLiteral("document-export")),
                                            i18n("Account…"), this);
        connect(m_exportAccountAction, &QAction::triggered, this,
                &MainWindow::exportCurrentAccount);
        actionCollection()->addAction(QStringLiteral("export_account"), m_exportAccountAction);

        m_importMessagesAction = new QAction(QIcon::fromTheme(QStringLiteral("document-import")),
                                             i18n("Messages…"), this);
        connect(m_importMessagesAction, &QAction::triggered, m_mailImportController,
                [this] { m_mailImportController->importMessages(); });
        actionCollection()->addAction(QStringLiteral("import_messages"), m_importMessagesAction);

        m_importFolderTreeAction = new QAction(QIcon::fromTheme(QStringLiteral("document-import")),
                                               i18n("Folder Tree…"), this);
        connect(m_importFolderTreeAction, &QAction::triggered, m_mailImportController,
                [this] { m_mailImportController->importFolderTree(); });
        actionCollection()->addAction(QStringLiteral("import_folder_tree"),
                                      m_importFolderTreeAction);

        m_refreshAction = new QAction(
            thunderbirdIcon(QStringLiteral(":/icons/thunderbird-icons/cloud-download.svg")),
            i18n("Refresh From Server"), this);
        m_refreshAction->setShortcut(QKeySequence::Refresh);
        connect(m_refreshAction, &QAction::triggered, this, &MainWindow::refreshFromServer);
        actionCollection()->addAction(QStringLiteral("refresh_from_server"), m_refreshAction);
        actionCollection()->setDefaultShortcut(m_refreshAction, QKeySequence::Refresh);

        m_quitAction = new QAction(QIcon::fromTheme(QStringLiteral("application-exit")),
                                   i18nc("@action:inmenu", "&Quit Javelin Mail"), this);
        m_quitAction->setStatusTip(
            i18n("Close Javelin Mail; the background service keeps running."));
        m_quitAction->setShortcut(QKeySequence::Quit);
        connect(m_quitAction, &QAction::triggered, qApp, &QCoreApplication::quit);
        actionCollection()->addAction(QStringLiteral("quit_application"), m_quitAction);
        actionCollection()->setDefaultShortcut(m_quitAction, QKeySequence::Quit);

        m_preferencesAction =
            KStandardAction::preferences(this, &MainWindow::openPreferences, actionCollection());
        m_preferencesAction->setIcon(
            thunderbirdIcon(QStringLiteral(":/icons/thunderbird-icons/settings.svg")));

        m_configureEmailContextMenuAction =
            new QAction(QIcon::fromTheme(QStringLiteral("configure")),
                        i18n("Configure Email Context Menu…"), this);
        connect(m_configureEmailContextMenuAction, &QAction::triggered, this,
                &MainWindow::configureEmailContextMenu);
        actionCollection()->addAction(QStringLiteral("configure_email_context_menu"),
                                      m_configureEmailContextMenuAction);

        m_configureCalendarEventContextMenuAction =
            new QAction(QIcon::fromTheme(QStringLiteral("configure")),
                        i18n("Configure Calendar Event Context Menu…"), this);
        connect(m_configureCalendarEventContextMenuAction, &QAction::triggered, this,
                &MainWindow::configureCalendarEventContextMenu);
        actionCollection()->addAction(QStringLiteral("configure_calendar_event_context_menu"),
                                      m_configureCalendarEventContextMenuAction);

        m_themeController = new ThemeController(
            *this, *m_quickFilterController, *m_messageSortButton,
            [this]
            {
                updateTabBar();
                m_calendarTabController->applicationPaletteChanged();
                m_contactsTabController->applicationPaletteChanged();
                m_mailboxView->viewport()->update();
                m_messageView->viewport()->update();
            },
            this);
        actionCollection()->addAction(QStringLiteral("toggle_dark_mode"),
                                      &m_themeController->darkModeAction());

        m_developerOptionsAction =
            new QAction(QIcon::fromTheme(QStringLiteral("applications-development")),
                        i18n("Developer Options…"), this);
        connect(m_developerOptionsAction, &QAction::triggered, this,
                &MainWindow::openDeveloperOptions);
        actionCollection()->addAction(QStringLiteral("open_developer_options"),
                                      m_developerOptionsAction);

        m_contactsAction = new QAction(QIcon::fromTheme(QStringLiteral("view-pim-contacts")),
                                       i18n("Contacts"), this);
        connect(m_contactsAction, &QAction::triggered, this, &MainWindow::openContacts);
        actionCollection()->addAction(QStringLiteral("open_contacts"), m_contactsAction);
        m_contactsAction->setEnabled(false);

        m_calendarAction = new QAction(QIcon::fromTheme(QStringLiteral("view-calendar-month")),
                                       i18n("Calendar"), this);
        connect(m_calendarAction, &QAction::triggered, this, &MainWindow::openCalendar);
        actionCollection()->addAction(QStringLiteral("open_calendar"), m_calendarAction);
        m_calendarAction->setEnabled(false);

        m_sieveAction = new QAction(QIcon::fromTheme(QStringLiteral("document-edit")),
                                    i18n("Sieve Rules"), this);
        connect(m_sieveAction, &QAction::triggered, this, &MainWindow::openSieveEditor);
        actionCollection()->addAction(QStringLiteral("open_sieve_editor"), m_sieveAction);

        m_sendingIdentitiesAction = new QAction(QIcon::fromTheme(QStringLiteral("mail-identity")),
                                                i18n("Sending Identities and Signatures…"), this);
        connect(m_sendingIdentitiesAction, &QAction::triggered, this,
                &MainWindow::openSendingIdentities);
        actionCollection()->addAction(QStringLiteral("open_sending_identities"),
                                      m_sendingIdentitiesAction);

        m_newMessageAction =
            new QAction(thunderbirdIcon(QStringLiteral(":/icons/thunderbird-icons/new-mail.svg")),
                        i18nc("@action", "&New Message"), this);
        m_newMessageAction->setShortcut(QKeySequence::New);
        connect(m_newMessageAction, &QAction::triggered, this, &MainWindow::composeNewMessage);
        actionCollection()->addAction(QStringLiteral("compose_new_message"), m_newMessageAction);
        actionCollection()->setDefaultShortcut(m_newMessageAction, QKeySequence::New);

        m_responseActions = createMessageResponseActions(
            iconColor, [this](const javelin::jmap::submission::ComposeMode mode)
            { composeResponseToSelection(mode); }, this);
        actionCollection()->addAction(QStringLiteral("compose_reply"), m_responseActions.reply);
        actionCollection()->setDefaultShortcut(m_responseActions.reply, QKeySequence{Qt::Key_R});
        actionCollection()->addAction(QStringLiteral("compose_reply_all"),
                                      m_responseActions.replyAll);
        actionCollection()->addAction(QStringLiteral("compose_forward"), m_responseActions.forward);

        m_editDraftAction =
            new QAction(thunderbirdIcon(QStringLiteral(":/icons/thunderbird-icons/draft.svg")),
                        i18nc("@action", "Edit &Draft"), this);
        connect(m_editDraftAction, &QAction::triggered, this, &MainWindow::editSelectedDraft);
        actionCollection()->addAction(QStringLiteral("compose_edit_draft"), m_editDraftAction);

        m_cancelScheduledSendAction =
            new QAction(QIcon::fromTheme(QStringLiteral("mail-send-cancel"),
                                         QIcon::fromTheme(QStringLiteral("dialog-cancel"))),
                        i18nc("@action", "&Cancel Scheduled Send"), this);
        m_cancelScheduledSendAction->setEnabled(false);
        connect(m_cancelScheduledSendAction, &QAction::triggered, this,
                &MainWindow::cancelSelectedScheduledSend);
        actionCollection()->addAction(QStringLiteral("cancel_scheduled_send"),
                                      m_cancelScheduledSendAction);

        m_archiveAction =
            new QAction(thunderbirdIcon(QStringLiteral(":/icons/thunderbird-icons/archive.svg")),
                        i18nc("@action", "&Archive"), this);
        m_archiveAction->setShortcut(QKeySequence{Qt::Key_A});
        actionCollection()->addAction(QStringLiteral("archive_email"), m_archiveAction);
        actionCollection()->setDefaultShortcut(m_archiveAction, QKeySequence{Qt::Key_A});

        m_markUnreadAction =
            new QAction(thunderbirdIcon(QStringLiteral(":/icons/thunderbird-icons/unread.svg")),
                        i18nc("@action", "Mark &Unread"), this);
        actionCollection()->addAction(QStringLiteral("mark_email_unread"), m_markUnreadAction);

        m_starAction =
            new QAction(thunderbirdIcon(QStringLiteral(":/icons/thunderbird-icons/star.svg")),
                        i18nc("@action", "&Star"), this);
        m_starAction->setShortcut(QKeySequence{Qt::Key_S});
        actionCollection()->addAction(QStringLiteral("toggle_email_starred"), m_starAction);
        actionCollection()->setDefaultShortcut(m_starAction, QKeySequence{Qt::Key_S});

        m_junkAction =
            new QAction(thunderbirdIcon(QStringLiteral(":/icons/thunderbird-icons/spam.svg")),
                        i18nc("@action", "&Junk"), this);
        actionCollection()->addAction(QStringLiteral("toggle_email_junk"), m_junkAction);

        m_tagsAction =
            new QAction(thunderbirdIcon(QStringLiteral(":/icons/thunderbird-icons/tag.svg")),
                        i18nc("@action", "&Tags"), this);
        m_tagsMenu = new QMenu(this);
        m_tagsAction->setMenu(m_tagsMenu);
        actionCollection()->addAction(QStringLiteral("tag_email"), m_tagsAction);

        m_deleteAction =
            new QAction(thunderbirdIcon(QStringLiteral(":/icons/thunderbird-icons/delete.svg")),
                        i18nc("@action", "&Delete"), this);
        m_deleteAction->setShortcut(QKeySequence::Delete);
        actionCollection()->addAction(QStringLiteral("delete_email"), m_deleteAction);
        actionCollection()->setDefaultShortcut(m_deleteAction, QKeySequence::Delete);

        m_permanentDeleteAction = new QAction(i18n("Delete Permanently"), this);
        actionCollection()->addAction(QStringLiteral("permanently_delete_email"),
                                      m_permanentDeleteAction);
        actionCollection()->setDefaultShortcut(m_permanentDeleteAction,
                                               QKeySequence{Qt::SHIFT | Qt::Key_Delete});

        m_moveAction = new QAction(QIcon::fromTheme(QStringLiteral("mail-move")),
                                   i18nc("@action", "&Move to…"), this);
        m_moveMenu = new QMenu(this);
        m_moveAction->setMenu(m_moveMenu);
        actionCollection()->addAction(QStringLiteral("move_email"), m_moveAction);

        m_copyAction = new QAction(QIcon::fromTheme(QStringLiteral("edit-copy")),
                                   i18nc("@action", "&Copy to…"), this);
        m_copyMenu = new QMenu(this);
        m_copyAction->setMenu(m_copyMenu);
        actionCollection()->addAction(QStringLiteral("copy_email"), m_copyAction);

        m_viewSourceAction = new QAction(QIcon::fromTheme(QStringLiteral("document-open")),
                                         i18nc("@action", "View &Source"), this);
        connect(m_viewSourceAction, &QAction::triggered, this,
                &MainWindow::viewSelectedMessageSource);
        actionCollection()->addAction(QStringLiteral("view_message_source"), m_viewSourceAction);

        m_findSenderContextAction = new QAction(QIcon::fromTheme(QStringLiteral("system-search")),
                                                i18n("Find all conversations with sender"), this);
        connect(m_findSenderContextAction, &QAction::triggered, this,
                [this] { findConversationsWithSender(m_messageView->currentIndex()); });
        actionCollection()->addAction(QStringLiteral("find_conversations_with_sender"),
                                      m_findSenderContextAction);
        KActionCollection::setShortcutsConfigurable(m_findSenderContextAction, false);

        m_searchAction =
            new QAction(thunderbirdIcon(QStringLiteral(":/icons/thunderbird-icons/search.svg")),
                        i18nc("@action", "Search…"), this);
        m_searchAction->setIconText(i18nc("@action:intoolbar", "Search"));
        m_searchAction->setToolTip(i18nc("@info:tooltip", "Search mail on the server"));
        connect(m_searchAction, &QAction::triggered, this, &MainWindow::showSearchDialog);
        actionCollection()->addAction(QStringLiteral("search_mail"), m_searchAction);
        actionCollection()->setDefaultShortcut(m_searchAction, QKeySequence{Qt::CTRL | Qt::Key_K});

        m_composeSendAction = new QAction(QIcon::fromTheme(QStringLiteral("mail-send")),
                                          i18nc("@action", "Send"), this);
        connect(m_composeSendAction, &QAction::triggered, this,
                [this] { m_composeTabController->sendMessage(activeTab()); });
        actionCollection()->addAction(QStringLiteral("compose_send"), m_composeSendAction);

        m_composeScheduleSendAction =
            new QAction(QIcon::fromTheme(QStringLiteral("appointment-new")),
                        i18nc("@action", "Schedule Send…"), this);
        connect(m_composeScheduleSendAction, &QAction::triggered, this,
                [this] { m_composeTabController->scheduleMessage(activeTab()); });
        actionCollection()->addAction(QStringLiteral("compose_schedule_send"),
                                      m_composeScheduleSendAction);

        m_composeAttachFilesAction = new QAction(
            QIcon::fromTheme(QStringLiteral("mail-attachment")), i18n("Attach Files"), this);
        connect(m_composeAttachFilesAction, &QAction::triggered, this,
                [this] { m_composeTabController->attachFiles(activeTab()); });
        actionCollection()->addAction(QStringLiteral("compose_attach_files"),
                                      m_composeAttachFilesAction);

        m_composeSignatureAction = new QAction(QIcon::fromTheme(QStringLiteral("mail-signature")),
                                               i18n("Signature"), this);
        connect(m_composeSignatureAction, &QAction::triggered, this,
                [this] { m_composeTabController->editCurrentSignature(activeTab()); });
        actionCollection()->addAction(QStringLiteral("compose_signature"),
                                      m_composeSignatureAction);

        m_composeRichTextAction =
            new QAction(QIcon::fromTheme(QStringLiteral("preferences-desktop-font")),
                        i18nc("@action:button compose mode", "Rich Text"), this);
        m_composeRichTextAction->setCheckable(true);
        m_composeRichTextAction->setToolTip(
            i18nc("@info:tooltip", "Toggle rich text editing mode"));
        connect(m_composeRichTextAction, &QAction::toggled, this, [this](const bool enabled)
                { m_composeTabController->setRichTextEnabled(activeTab(), enabled); });
        actionCollection()->addAction(QStringLiteral("compose_rich_text"), m_composeRichTextAction);

        const auto invokeContact = [this](const ContactsTabCommand command)
        { m_contactsTabController->invoke(activeTab(), command); };
        const auto invokeContactWorkspace = [this](const ContactsTabCommand command)
        { m_contactsTabController->invokeWorkspace(command); };
        m_contactNewAction = new QAction(QIcon::fromTheme(QStringLiteral("contact-new")),
                                         i18nc("@action", "Add"), this);
        connect(m_contactNewAction, &QAction::triggered, this, [invokeContactWorkspace]
                { invokeContactWorkspace(ContactsTabCommand::CreateContact); });
        auto* contactAddMenu = new QMenu(this);
        auto* newContact = contactAddMenu->addAction(
            QIcon::fromTheme(QStringLiteral("contact-new")), i18n("New Contact"));
        connect(newContact, &QAction::triggered, this, [invokeContactWorkspace]
                { invokeContactWorkspace(ContactsTabCommand::CreateContact); });
        auto* newGroup = contactAddMenu->addAction(QIcon::fromTheme(QStringLiteral("system-users")),
                                                   i18n("New Group"));
        connect(newGroup, &QAction::triggered, this, [invokeContactWorkspace]
                { invokeContactWorkspace(ContactsTabCommand::CreateGroup); });
        m_contactNewAction->setMenu(contactAddMenu);
        actionCollection()->addAction(QStringLiteral("contact_new"), m_contactNewAction);
        m_contactEditAction = new QAction(QIcon::fromTheme(QStringLiteral("document-edit")),
                                          i18n("Edit Contact"), this);
        connect(m_contactEditAction, &QAction::triggered, this,
                [invokeContact] { invokeContact(ContactsTabCommand::EditContact); });
        actionCollection()->addAction(QStringLiteral("contact_edit"), m_contactEditAction);
        m_contactDeleteAction = new QAction(QIcon::fromTheme(QStringLiteral("edit-delete")),
                                            i18n("Delete Contact"), this);
        connect(m_contactDeleteAction, &QAction::triggered, this,
                [invokeContact] { invokeContact(ContactsTabCommand::DeleteContact); });
        actionCollection()->addAction(QStringLiteral("contact_delete"), m_contactDeleteAction);
        m_contactCopyAction =
            new QAction(QIcon::fromTheme(QStringLiteral("edit-copy")), i18n("Copy Contact"), this);
        connect(m_contactCopyAction, &QAction::triggered, this,
                [invokeContact] { invokeContact(ContactsTabCommand::CopyContact); });
        actionCollection()->addAction(QStringLiteral("contact_copy"), m_contactCopyAction);
        m_contactImportAction = new QAction(QIcon::fromTheme(QStringLiteral("document-import")),
                                            i18n("Import vCard…"), this);
        connect(m_contactImportAction, &QAction::triggered, this, [invokeContactWorkspace]
                { invokeContactWorkspace(ContactsTabCommand::ImportVCard); });
        actionCollection()->addAction(QStringLiteral("contact_import"), m_contactImportAction);
        m_contactExportAction = new QAction(QIcon::fromTheme(QStringLiteral("document-save")),
                                            i18n("Save Contact As…"), this);
        connect(m_contactExportAction, &QAction::triggered, this,
                [invokeContact] { invokeContact(ContactsTabCommand::ExportVCard); });
        actionCollection()->addAction(QStringLiteral("contact_export"), m_contactExportAction);
        m_contactDuplicatesAction =
            new QAction(QIcon::fromTheme(QStringLiteral("merge")), i18n("Find Duplicates…"), this);
        connect(m_contactDuplicatesAction, &QAction::triggered, this, [invokeContactWorkspace]
                { invokeContactWorkspace(ContactsTabCommand::FindDuplicates); });
        actionCollection()->addAction(QStringLiteral("contact_duplicates"),
                                      m_contactDuplicatesAction);
        m_contactAddToGroupAction =
            new QAction(QIcon::fromTheme(QStringLiteral("list-add")), i18n("Add to Group"), this);
        m_contactAddToGroupMenu = new QMenu(this);
        connect(m_contactAddToGroupMenu, &QMenu::aboutToShow, this,
                [this]
                {
                    m_contactsTabController->populateAddToGroupMenu(activeTab(),
                                                                    *m_contactAddToGroupMenu);
                });
        m_contactAddToGroupAction->setMenu(m_contactAddToGroupMenu);
        actionCollection()->addAction(QStringLiteral("contact_add_to_group"),
                                      m_contactAddToGroupAction);
        m_contactRemoveFromGroupAction = new QAction(
            QIcon::fromTheme(QStringLiteral("list-remove")), i18n("Remove from Group"), this);
        m_contactRemoveFromGroupMenu = new QMenu(this);
        connect(m_contactRemoveFromGroupMenu, &QMenu::aboutToShow, this,
                [this]
                {
                    m_contactsTabController->populateRemoveFromGroupMenu(
                        activeTab(), *m_contactRemoveFromGroupMenu);
                });
        m_contactRemoveFromGroupAction->setMenu(m_contactRemoveFromGroupMenu);
        actionCollection()->addAction(QStringLiteral("contact_remove_from_group"),
                                      m_contactRemoveFromGroupAction);
        m_contactManageAddressBooksAction =
            new QAction(QIcon::fromTheme(QStringLiteral("view-list-details")),
                        i18n("Manage Address Books…"), this);
        connect(m_contactManageAddressBooksAction, &QAction::triggered, this,
                [invokeContactWorkspace]
                { invokeContactWorkspace(ContactsTabCommand::ManageAddressBooks); });
        m_contactAddressBooksMenu = new QMenu(this);
        connect(m_contactAddressBooksMenu, &QMenu::aboutToShow, this,
                [this]
                {
                    m_contactsTabController->populateAddressBookMenu(activeTab(),
                                                                     *m_contactAddressBooksMenu);
                });
        m_contactManageAddressBooksAction->setMenu(m_contactAddressBooksMenu);
        actionCollection()->addAction(QStringLiteral("contact_manage_address_books"),
                                      m_contactManageAddressBooksAction);
        m_contactRefreshAction = new QAction(QIcon::fromTheme(QStringLiteral("view-refresh")),
                                             i18n("Refresh Contacts"), this);
        connect(m_contactRefreshAction, &QAction::triggered, this,
                [invokeContactWorkspace] { invokeContactWorkspace(ContactsTabCommand::Refresh); });
        actionCollection()->addAction(QStringLiteral("contact_refresh"), m_contactRefreshAction);

        const auto invokeCalendar = [this](const CalendarTabCommand command)
        { m_calendarTabController->invokeWorkspace(command); };
        m_calendarNewEventAction = new QAction(QIcon::fromTheme(QStringLiteral("appointment-new")),
                                               i18n("New Event"), this);
        connect(m_calendarNewEventAction, &QAction::triggered, this,
                [invokeCalendar] { invokeCalendar(CalendarTabCommand::CreateEvent); });
        actionCollection()->addAction(QStringLiteral("calendar_new_event"),
                                      m_calendarNewEventAction);
        m_calendarPreviousAction = new QAction(QIcon::fromTheme(QStringLiteral("go-previous")),
                                               i18nc("@action calendar period", "Previous"), this);
        connect(m_calendarPreviousAction, &QAction::triggered, this,
                [invokeCalendar] { invokeCalendar(CalendarTabCommand::Previous); });
        actionCollection()->addAction(QStringLiteral("calendar_previous"),
                                      m_calendarPreviousAction);
        m_calendarTodayAction =
            new QAction(QIcon::fromTheme(QStringLiteral("go-jump-today")), i18n("Today"), this);
        connect(m_calendarTodayAction, &QAction::triggered, this,
                [invokeCalendar] { invokeCalendar(CalendarTabCommand::Today); });
        actionCollection()->addAction(QStringLiteral("calendar_today"), m_calendarTodayAction);
        m_calendarGoToDateAction = new QAction(QIcon::fromTheme(QStringLiteral("view-calendar")),
                                               i18n("Go to Date…"), this);
        connect(m_calendarGoToDateAction, &QAction::triggered, this,
                [invokeCalendar] { invokeCalendar(CalendarTabCommand::GoToDate); });
        actionCollection()->addAction(QStringLiteral("calendar_go_to_date"),
                                      m_calendarGoToDateAction);
        m_calendarNextAction = new QAction(QIcon::fromTheme(QStringLiteral("go-next")),
                                           i18nc("@action calendar period", "Next"), this);
        connect(m_calendarNextAction, &QAction::triggered, this,
                [invokeCalendar] { invokeCalendar(CalendarTabCommand::Next); });
        actionCollection()->addAction(QStringLiteral("calendar_next"), m_calendarNextAction);
        auto* calendarViewGroup = new QActionGroup(this);
        calendarViewGroup->setExclusive(true);
        const auto addCalendarViewAction =
            [this, calendarViewGroup, invokeCalendar](QAction*& target, const QString& id,
                                                      const QString& icon, const QString& text,
                                                      const CalendarTabCommand command)
        {
            target = new QAction(QIcon::fromTheme(icon), text, this);
            target->setCheckable(true);
            calendarViewGroup->addAction(target);
            connect(target, &QAction::triggered, this,
                    [invokeCalendar, command] { invokeCalendar(command); });
            actionCollection()->addAction(id, target);
        };
        addCalendarViewAction(m_calendarDayViewAction, QStringLiteral("calendar_view_day"),
                              QStringLiteral("view-calendar-day"),
                              i18nc("@action calendar view mode", "Day"),
                              CalendarTabCommand::DayView);
        addCalendarViewAction(m_calendarWeekViewAction, QStringLiteral("calendar_view_week"),
                              QStringLiteral("view-calendar-week"),
                              i18nc("@action calendar view mode", "Week"),
                              CalendarTabCommand::WeekView);
        addCalendarViewAction(m_calendarMonthViewAction, QStringLiteral("calendar_view_month"),
                              QStringLiteral("view-calendar-month"),
                              i18nc("@action calendar view mode", "Month"),
                              CalendarTabCommand::MonthView);
        m_calendarListAction = new QAction(QIcon::fromTheme(QStringLiteral("view-calendar-list")),
                                           i18n("Calendars"), this);
        connect(m_calendarListAction, &QAction::triggered, this,
                [invokeCalendar] { invokeCalendar(CalendarTabCommand::ManageCalendars); });
        actionCollection()->addAction(QStringLiteral("calendar_list"), m_calendarListAction);
        m_calendarRefreshAction = new QAction(QIcon::fromTheme(QStringLiteral("view-refresh")),
                                              i18n("Refresh Calendar"), this);
        connect(m_calendarRefreshAction, &QAction::triggered, this,
                [invokeCalendar] { invokeCalendar(CalendarTabCommand::Refresh); });
        actionCollection()->addAction(QStringLiteral("calendar_refresh"), m_calendarRefreshAction);

        const auto addCalendarEventAction =
            [this](QAction*& target, const QString& id, const QString& icon, const QString& text)
        {
            target = new QAction(QIcon::fromTheme(icon), text, this);
            target->setEnabled(false);
            actionCollection()->addAction(id, target);
            KActionCollection::setShortcutsConfigurable(target, false);
        };
        addCalendarEventAction(m_calendarEventEditAction, QStringLiteral("calendar_event_edit"),
                               QStringLiteral("document-edit"), i18n("Edit Event…"));
        addCalendarEventAction(m_calendarEventDuplicateAction,
                               QStringLiteral("calendar_event_duplicate"),
                               QStringLiteral("edit-copy"), i18n("Duplicate Event…"));
        addCalendarEventAction(m_calendarEventMoveAction, QStringLiteral("calendar_event_move"),
                               QStringLiteral("mail-move"), i18n("Move to Calendar"));
        addCalendarEventAction(m_calendarEventAcceptAction, QStringLiteral("calendar_event_accept"),
                               QStringLiteral("dialog-ok-apply"),
                               i18nc("@action calendar RSVP", "Accept"));
        addCalendarEventAction(
            m_calendarEventTentativeAction, QStringLiteral("calendar_event_tentative"),
            QStringLiteral("dialog-question"), i18nc("@action calendar RSVP", "Tentative"));
        addCalendarEventAction(
            m_calendarEventDeclineAction, QStringLiteral("calendar_event_decline"),
            QStringLiteral("dialog-cancel"), i18nc("@action calendar RSVP", "Decline"));
        addCalendarEventAction(m_calendarEventCopyDetailsAction,
                               QStringLiteral("calendar_event_copy_details"),
                               QStringLiteral("edit-copy"), i18n("Copy Event Details"));
        addCalendarEventAction(m_calendarEventDeleteAction, QStringLiteral("calendar_event_delete"),
                               QStringLiteral("edit-delete"), i18n("Delete Event…"));

        auto* logAction = new QAction(QIcon::fromTheme(QStringLiteral("view-list-text")),
                                      i18n("Application Log"), this);
        connect(logAction, &QAction::triggered, this,
                [this]
                {
                    auto* dialog =
                        new javelin::gui::logging::LogViewerDialog(m_daemonLogPort, this);
                    dialog->setAttribute(Qt::WA_DeleteOnClose);
                    dialog->show();
                });
        actionCollection()->addAction(QStringLiteral("open_application_log"), logAction);

        m_mailActionController = new MailActionController(
            m_mailboxReader, m_mailTagReader, m_mailCommandPort, *m_messageSelectionController,
            *m_messageCommandController, *m_quickFilterController, *m_messageView, *m_tagsMenu,
            *this,
            {.newMessage = *m_newMessageAction,
             .reply = *m_responseActions.reply,
             .replyAll = *m_responseActions.replyAll,
             .forward = *m_responseActions.forward,
             .editDraft = *m_editDraftAction,
             .cancelScheduledSend = *m_cancelScheduledSendAction,
             .archive = *m_archiveAction,
             .markUnread = *m_markUnreadAction,
             .star = *m_starAction,
             .junk = *m_junkAction,
             .tags = *m_tagsAction,
             .deleteFromMailbox = *m_deleteAction,
             .permanentDelete = *m_permanentDeleteAction,
             .move = *m_moveAction,
             .copy = *m_copyAction,
             .save = *m_saveCurrentAction,
             .viewSource = *m_viewSourceAction,
             .findSender = *m_findSenderContextAction},
            [this](QString message, const int durationMilliseconds)
            { m_statusBar->showMessage(message, durationMilliseconds); },
            [this](const javelin::jmap::OperationError& error) { presentError(error); }, this);
        m_mailActionController->activate(activeTab());

        std::vector<ThemedAction> themedActions{
            {m_refreshAction, QStringLiteral(":/icons/thunderbird-icons/cloud-download.svg")},
            {m_preferencesAction, QStringLiteral(":/icons/thunderbird-icons/settings.svg")},
            {m_newMessageAction, QStringLiteral(":/icons/thunderbird-icons/new-mail.svg")},
            {m_editDraftAction, QStringLiteral(":/icons/thunderbird-icons/draft.svg")},
            {m_archiveAction, QStringLiteral(":/icons/thunderbird-icons/archive.svg")},
            {m_markUnreadAction, QStringLiteral(":/icons/thunderbird-icons/unread.svg")},
            {m_starAction, QStringLiteral(":/icons/thunderbird-icons/star.svg")},
            {m_junkAction, QStringLiteral(":/icons/thunderbird-icons/spam.svg")},
            {m_tagsAction, QStringLiteral(":/icons/thunderbird-icons/tag.svg")},
            {m_deleteAction, QStringLiteral(":/icons/thunderbird-icons/delete.svg")},
            {m_searchAction, QStringLiteral(":/icons/thunderbird-icons/search.svg")},
        };
        std::ranges::copy(m_responseActions.themedActions(), std::back_inserter(themedActions));
        m_themeController->setThemedActions(std::move(themedActions));
    }

    void MainWindow::routeUndo()
    {
        if (FocusedCommandRouter::invokeNativeCommand(QApplication::focusWidget(),
                                                      EditHistoryDirection::Undo))
        {
            updateUndoRedoActions();
            return;
        }
        auto task = m_undoCommandPort.undo();
        QCoro::connect(std::move(task), this, [](const bool) {});
    }

    void MainWindow::routeRedo()
    {
        if (FocusedCommandRouter::invokeNativeCommand(QApplication::focusWidget(),
                                                      EditHistoryDirection::Redo))
        {
            updateUndoRedoActions();
            return;
        }
        auto task = m_undoCommandPort.redo();
        QCoro::connect(std::move(task), this, [](const bool) {});
    }

    void MainWindow::routeSaveCurrent()
    {
        if (activeTabIsCompose())
        {
            m_composeTabController->saveDraft(activeTab());
            return;
        }
        if (activeTabIsContacts())
        {
            m_contactsTabController->invoke(activeTab(), ContactsTabCommand::ExportVCard);
            return;
        }
        if (activeTabIsMailbox() || activeTabIsSearch())
        {
            saveSelectedMessages();
            return;
        }
        m_statusBar->showMessage(i18n("There is nothing to save in this view."), 3000);
    }

    void MainWindow::saveSelectedMessages()
    {
        const auto accountId = activeAccountId();
        if (!accountId.has_value())
        {
            m_statusBar->showMessage(i18n("Select a message to save."), 3000);
            return;
        }
        auto selection = m_messageCommandController->selectedActionItems();
        if (selection.empty())
        {
            m_statusBar->showMessage(i18n("Select a message to save."), 3000);
            return;
        }
        // Save follows conversation semantics rather than mailbox-mutation semantics: a collapsed
        // Thread represents the whole conversation, including members currently filed elsewhere.
        m_messageFileController->saveMessages(*accountId, std::nullopt, std::move(selection));
    }

    void MainWindow::exportCurrentMailbox()
    {
        const auto accountId = activeAccountId();
        const auto mailboxId = activeMailboxId();
        if (!accountId.has_value() || !mailboxId.has_value())
        {
            m_statusBar->showMessage(i18n("Open a mailbox to export it."), 3000);
            return;
        }
        m_mailExportController->exportMailbox(*accountId, *mailboxId);
    }

    void MainWindow::exportCurrentAccount()
    {
        const auto accountId = preferredMailAccountId();
        if (!accountId.has_value())
        {
            m_statusBar->showMessage(i18n("Select a mail account to export it."), 3000);
            return;
        }
        m_mailExportController->exportAccount(*accountId);
    }

    void MainWindow::updateUndoRedoActions()
    {
        if (m_undoAction == nullptr || m_redoAction == nullptr)
            return;
        auto* focus = QApplication::focusWidget();
        const bool nativeUndo =
            FocusedCommandRouter::isNativeCommandAvailable(focus, EditHistoryDirection::Undo);
        const bool nativeRedo =
            FocusedCommandRouter::isNativeCommandAvailable(focus, EditHistoryDirection::Redo);
        const auto& state = m_undoCommandPort.state();
        m_undoAction->setText(nativeUndo ? i18nc("@action", "Undo") : state.undoLabel);
        m_redoAction->setText(nativeRedo ? i18nc("@action", "Redo") : state.redoLabel);
        m_undoAction->setEnabled(nativeUndo || state.canUndo);
        m_redoAction->setEnabled(nativeRedo || state.canRedo);
    }

    void MainWindow::presentHistoryFailure(const javelin::app::undo::HistoryFailure& failure)
    {
        QString details;
        for (const auto& objectFailure : failure.objectFailures)
        {
            if (!details.isEmpty())
                details += QLatin1Char('\n');
            details += objectFailure.objectId + QStringLiteral(": ") + objectFailure.summary;
        }

        QMessageBox messageBox{QMessageBox::Critical, failure.actionLabel, failure.summary,
                               QMessageBox::Ok, this};
        if (!details.isEmpty())
            messageBox.setDetailedText(details);
        QAbstractButton* removeButton = nullptr;
        if (failure.mayRemoveFromHistory && !failure.acknowledgeAndRemove)
        {
            removeButton =
                messageBox.addButton(i18n("Remove from History"), QMessageBox::DestructiveRole);
        }
        messageBox.exec();
        if (failure.acknowledgeAndRemove)
        {
            QCoro::connect(m_undoCommandPort.acknowledgeAndRemove(failure.entryId), this,
                           [](const std::optional<javelin::jmap::cache::DatabaseError>&) {});
        }
        else if (removeButton != nullptr && messageBox.clickedButton() == removeButton)
        {
            QCoro::connect(m_undoCommandPort.forget(failure.entryId), this,
                           [](const std::optional<javelin::jmap::cache::DatabaseError>&) {});
        }
    }

    void MainWindow::setupUi()
    {
        setWindowTitle(i18n("Javelin Mail"));

        m_mailboxModel = new javelin::gui::mailboxes::MailboxTreeModel(
            m_accountReader, m_mailboxReader, m_databasePath,
            {.accountId = std::nullopt,
             .showAccount = true,
             .checkable = false,
             .checkedMailboxIds = {},
             .showFavourites = true,
             .favouriteMailboxes = javelin::gui::mailboxes::favouriteMailboxSet(
                 m_settings.workspaceSettings().favouriteMailboxes),
             .showOutbox = true,
             .accountDisplayName = [this](const QStringView accountId)
             { return m_settings.accountForCachedId(accountId).displayName; }},
            this);
        static_cast<void>(m_settings.connectChanged(this, [this] { syncFavouriteMailboxes(); }));
        m_messageModel = new javelin::gui::messages::MessageListModel(m_databasePath, this);
        connect(m_messageModel,
                &javelin::gui::messages::MessageListModel::threadMaterializationRequired, this,
                [this](const QString& threadId)
                {
                    auto* tab = activeTab();
                    auto* session = tab == nullptr ? nullptr : messageListSession(*tab);
                    if (session != nullptr)
                        session->ensureThreadMaterialized(threadId.toStdString());
                });

        m_tabBar = new QTabBar(this);
        m_tabBar->setDocumentMode(true);
        m_tabBar->setTabsClosable(true);
        m_tabBar->setMovable(true);
        m_tabBar->setExpanding(false);
        m_tabBar->setElideMode(Qt::ElideRight);
        m_tabBar->setUsesScrollButtons(true);
        m_tabBar->setStyleSheet(
            QStringLiteral("QTabBar::tab { max-width: 220px; min-width: 120px; }"));
        m_tabBar->hide();
        m_tabBarPresenter = new TabBarPresenter(m_settings, *m_tabBar, *this, this);

        m_mailboxView = new javelin::gui::mailboxes::MailboxTreeView(this);
        m_mailboxView->setModel(m_mailboxModel);
        connect(m_mailboxModel, &QAbstractItemModel::modelReset, m_mailboxView,
                &QTreeView::expandAll);
        connect(m_mailboxModel, &QAbstractItemModel::modelAboutToBeReset, this,
                [this]
                {
                    using Model = javelin::gui::mailboxes::MailboxTreeModel;
                    const auto current = m_mailboxView->currentIndex();
                    const auto accountId = current.data(Model::AccountIdRole).toString();
                    if (!current.isValid() || accountId.isEmpty())
                    {
                        m_mailboxTreeHighlightBeforeReset.reset();
                        return;
                    }
                    const auto mailboxId = current.data(Model::MailboxIdRole).toString();
                    using Row = MailboxTreeHighlight::Row;
                    m_mailboxTreeHighlightBeforeReset = MailboxTreeHighlight{
                        .accountId = accountId,
                        .mailboxId =
                            mailboxId.isEmpty() ? std::nullopt : std::optional<QString>{mailboxId},
                        .row = current.data(Model::OutboxRole).toBool() ? Row::Outbox
                               : current.data(Model::FavouriteShortcutRole).toBool()
                                   ? Row::FavouriteShortcut
                                   : Row::Canonical,
                    };
                });
        connect(m_mailboxModel, &QAbstractItemModel::modelReset, this,
                [this]
                {
                    restoreMailboxTreeHighlight();
                    selectPendingInitialMailbox();
                });
        m_mailboxView->expandAll();
        m_mailboxView->setContextMenuPolicy(Qt::CustomContextMenu);
        m_mailboxView->setAcceptDrops(true);
        m_mailboxView->setDropIndicatorShown(true);
        m_mailboxView->setDragDropMode(QAbstractItemView::DropOnly);

        m_mailboxPane = new QWidget(this);
        auto* mailboxLayout = new QVBoxLayout(m_mailboxPane);
        mailboxLayout->setContentsMargins(0, 0, 0, 0);
        mailboxLayout->setSpacing(6);
        mailboxLayout->addWidget(m_mailboxView);

        m_messageView = new javelin::gui::messages::MessageDragListView(this);
        m_messageView->setModel(m_messageModel);
        auto* messageListDelegate = new javelin::gui::messages::MessageListDelegate(m_messageView);
        m_messageView->setItemDelegate(messageListDelegate);
        m_messageView->setSpacing(6);
        m_messageView->setFrameShape(QFrame::NoFrame);
        m_messageView->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
        m_messageView->setSelectionMode(QAbstractItemView::ExtendedSelection);
        m_messageView->setDragEnabled(true);
        m_messageView->setDragDropMode(QAbstractItemView::DragOnly);
        m_messageView->setDefaultDropAction(Qt::MoveAction);
        auto* messageDragView =
            static_cast<javelin::gui::messages::MessageDragListView*>(m_messageView);
        messageDragView->setExternalFileProvider(
            [this](const javelin::gui::messages::MessageDragPayload& payload)
            { return m_messageFileController->materializeMessageDragFiles(payload); });
        m_messageView->setStyleSheet(QStringLiteral("QListView { border: none; padding: 3px; }"));
        m_messageView->setMouseTracking(true);
        m_messageView->viewport()->setMouseTracking(true);
        m_messageView->installEventFilter(this);
        m_messageView->viewport()->installEventFilter(this);

        m_messageCommandController = new MessageCommandController(
            m_mailCommandPort, m_accountReader, m_mailboxReader, [this](const QStringView accountId)
            { return m_settings.accountForCachedId(accountId).displayName; }, *m_messageView, this,
            this);
        connect(m_messageCommandController, &MessageCommandController::statusMessage, this,
                [this](const QString& message, const int durationMilliseconds)
                { m_statusBar->showMessage(message, durationMilliseconds); });
        connect(m_messageCommandController, &MessageCommandController::operationFailed, this,
                [this](const javelin::jmap::OperationError& error) { presentError(error); });
        connect(
            m_messageCommandController, &MessageCommandController::emailMutationsSubmitted, this,
            [this](const EmailMutationSubmissionSummary& summary)
            {
                if (summary.failedEmailCount == 0)
                    return;
                presentError(javelin::jmap::OperationError{
                    .message = i18np("The server rejected %1 email mutation. The confirmed mailbox "
                                     "state has been restored.",
                                     "The server rejected %1 email mutations. The confirmed "
                                     "mailbox state has been restored.",
                                     summary.failedEmailCount),
                });
            });

        connect(m_mailboxModel, &javelin::gui::mailboxes::MailboxTreeModel::emailsDropped, this,
                [this](const javelin::gui::messages::MessageDragPayload& payload,
                       const QString& destinationAccountId, const QString& destinationMailboxId,
                       const Qt::DropAction action)
                {
                    if (action != Qt::MoveAction && action != Qt::CopyAction)
                        return;
                    const bool copy = action == Qt::CopyAction;
                    m_messageCommandController->queueTransfer(
                        payload.sourceAccountId, payload.sourceMailboxId,
                        destinationAccountId.toStdString(), destinationMailboxId.toStdString(),
                        payload.selection,
                        copy ? MessageTransferOperation::Copy : MessageTransferOperation::Move,
                        copy ? i18n("Queued copy.") : i18n("Queued move."));
                });
        connect(m_mailboxModel, &javelin::gui::mailboxes::MailboxTreeModel::filesDropped, this,
                [this](QStringList paths, const QString& destinationAccountId,
                       const QString& destinationMailboxId)
                {
                    m_mailImportController->importDroppedPaths(std::move(paths),
                                                               destinationAccountId.toStdString(),
                                                               destinationMailboxId.toStdString());
                });

        auto* messagePane = new QWidget(this);
        auto* messageLayout = new QVBoxLayout(messagePane);
        messageLayout->setContentsMargins(0, 0, 0, 0);
        messageLayout->setSpacing(0);
        auto* messageHeader = new QWidget(messagePane);
        auto* messageHeaderLayout = new QVBoxLayout(messageHeader);
        messageHeaderLayout->setContentsMargins(0, 0, 0, 0);
        messageHeaderLayout->setSpacing(0);
        auto* messageHeaderRow = new QWidget(messageHeader);
        auto* messageHeaderRowLayout = new QHBoxLayout(messageHeaderRow);
        messageHeaderRowLayout->setContentsMargins(8, 3, 8, 3);
        messageHeaderRowLayout->setSpacing(8);
        m_messageListTitleLabel = new ElidingLabel(messageHeaderRow);
        m_messageListMetaLabel = new QLabel(messageHeaderRow);
        m_searchServerButton = new QToolButton(messageHeaderRow);
        m_searchServerButton->setText(i18n("Search server"));
        m_searchServerButton->setToolButtonStyle(Qt::ToolButtonTextOnly);
        m_searchServerButton->setToolTip(
            i18n("Replace results indexed on this device with authoritative server results"));
        m_searchServerButton->setVisible(false);
        const auto quickFilterIcon = [this](const QString& resourcePath)
        {
            return javelin::gui::themedSvgIcon(resourcePath,
                                               palette().color(QPalette::Active, QPalette::Text));
        };
        auto* quickFilterButton = new QToolButton(messageHeaderRow);
        quickFilterButton->setText(i18n("Quick Filter"));
        quickFilterButton->setIcon(
            quickFilterIcon(QStringLiteral(":/icons/thunderbird-icons/filter.svg")));
        quickFilterButton->setCheckable(true);
        quickFilterButton->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
        quickFilterButton->setToolTip(i18n("Show quick filter controls"));
        m_messageSortButton = new QToolButton(messageHeaderRow);
        m_messageSortButton->setIcon(javelin::gui::themedSvgIcon(
            QStringLiteral(":/icons/thunderbird-icons/display-options.svg"),
            palette().color(QPalette::Text)));
        m_messageSortButton->setAccessibleName(i18n("Sort messages"));
        m_messageSortButton->setToolTip(i18n("Sort messages"));
        auto titleFont = javelin::gui::fontWithSizeDelta(m_messageListTitleLabel->font(), 4);
        titleFont.setBold(true);
        m_messageListTitleLabel->setFont(titleFont);
        messageHeaderRowLayout->addWidget(m_messageListTitleLabel, 1);
        messageHeaderRowLayout->addWidget(m_messageListMetaLabel);
        messageHeaderRowLayout->addWidget(m_searchServerButton);
        messageHeaderRowLayout->addWidget(quickFilterButton);
        messageHeaderRowLayout->addWidget(m_messageSortButton);
        messageHeaderLayout->addWidget(messageHeaderRow);

        auto* quickFilterPanel = new QWidget(messageHeader);
        auto* quickFilterLayout = new QVBoxLayout(quickFilterPanel);
        quickFilterLayout->setContentsMargins(8, 3, 8, 3);
        quickFilterLayout->setSpacing(3);
        auto* quickFilterButtonsRow = new QWidget(quickFilterPanel);
        auto* quickFilterButtonsLayout = new QHBoxLayout(quickFilterButtonsRow);
        quickFilterButtonsLayout->setContentsMargins(0, 0, 0, 0);
        quickFilterButtonsLayout->setSpacing(4);

        const auto makeFilterButton =
            [quickFilterButtonsRow, &quickFilterIcon](const QString& text, const QString& iconPath)
        {
            auto* button = new QToolButton(quickFilterButtonsRow);
            button->setText(text);
            button->setIcon(quickFilterIcon(iconPath));
            button->setCheckable(true);
            button->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
            return button;
        };
        auto* quickFilterPinButton =
            makeFilterButton(i18n("Pin"), QStringLiteral(":/icons/thunderbird-icons/pin.svg"));
        quickFilterPinButton->setToolTip(i18n("Keep these filters when switching folders"));
        auto* quickFilterUnreadButton = makeFilterButton(
            i18n("Unread"), QStringLiteral(":/icons/thunderbird-icons/unread.svg"));
        auto* quickFilterStarredButton =
            makeFilterButton(i18n("Starred"), QStringLiteral(":/icons/thunderbird-icons/star.svg"));
        auto* quickFilterContactButton = makeFilterButton(
            i18n("Contact"), QStringLiteral(":/icons/thunderbird-icons/address-book.svg"));
        auto* quickFilterTagsButton =
            makeFilterButton(i18n("Tags"), QStringLiteral(":/icons/thunderbird-icons/tag.svg"));
        auto* quickFilterAttachmentButton = makeFilterButton(
            i18n("Attachment"), QStringLiteral(":/icons/thunderbird-icons/attachment.svg"));
        auto* quickFilterTagsMenu = new QMenu(quickFilterTagsButton);
        quickFilterTagsButton->setMenu(quickFilterTagsMenu);
        quickFilterTagsButton->setPopupMode(QToolButton::MenuButtonPopup);

        quickFilterButtonsLayout->addWidget(quickFilterPinButton);
        quickFilterButtonsLayout->addWidget(quickFilterUnreadButton);
        quickFilterButtonsLayout->addWidget(quickFilterStarredButton);
        quickFilterButtonsLayout->addWidget(quickFilterContactButton);
        quickFilterButtonsLayout->addWidget(quickFilterTagsButton);
        quickFilterButtonsLayout->addWidget(quickFilterAttachmentButton);
        quickFilterButtonsLayout->addStretch(1);
        quickFilterLayout->addWidget(quickFilterButtonsRow);

        auto* quickFilterTextRow = new QWidget(quickFilterPanel);
        auto* quickFilterTextLayout = new QHBoxLayout(quickFilterTextRow);
        quickFilterTextLayout->setContentsMargins(0, 0, 0, 0);
        quickFilterTextLayout->setSpacing(4);
        auto* quickFilterTextEdit = new QLineEdit(quickFilterTextRow);
        quickFilterTextEdit->setPlaceholderText(i18n("Filter messages"));
        quickFilterTextEdit->setClearButtonEnabled(true);
        const auto makeScopeButton = [quickFilterTextRow](const QString& text, const bool checked)
        {
            auto* button = new QToolButton(quickFilterTextRow);
            button->setText(text);
            button->setCheckable(true);
            button->setChecked(checked);
            button->setToolButtonStyle(Qt::ToolButtonTextOnly);
            return button;
        };
        auto* quickFilterSenderButton = makeScopeButton(i18n("Sender"), true);
        auto* quickFilterRecipientsButton = makeScopeButton(i18n("Recipients"), true);
        auto* quickFilterSubjectButton = makeScopeButton(i18n("Subject"), true);
        auto* quickFilterBodyButton = makeScopeButton(i18n("Body"), false);
        quickFilterTextLayout->addWidget(quickFilterTextEdit, 1);
        quickFilterTextLayout->addWidget(quickFilterSenderButton);
        quickFilterTextLayout->addWidget(quickFilterRecipientsButton);
        quickFilterTextLayout->addWidget(quickFilterSubjectButton);
        quickFilterTextLayout->addWidget(quickFilterBodyButton);
        quickFilterLayout->addWidget(quickFilterTextRow);
        quickFilterPanel->setVisible(false);
        messageHeaderLayout->addWidget(quickFilterPanel);
        m_quickFilterController =
            new QuickFilterController(m_mailTagReader,
                                      {.toggleButton = *quickFilterButton,
                                       .panel = *quickFilterPanel,
                                       .pinButton = *quickFilterPinButton,
                                       .unreadButton = *quickFilterUnreadButton,
                                       .starredButton = *quickFilterStarredButton,
                                       .contactButton = *quickFilterContactButton,
                                       .tagsButton = *quickFilterTagsButton,
                                       .attachmentButton = *quickFilterAttachmentButton,
                                       .textEdit = *quickFilterTextEdit,
                                       .senderButton = *quickFilterSenderButton,
                                       .recipientsButton = *quickFilterRecipientsButton,
                                       .subjectButton = *quickFilterSubjectButton,
                                       .bodyButton = *quickFilterBodyButton,
                                       .tagsMenu = *quickFilterTagsMenu},
                                      *this, this);
        m_messageLoadingIndicator =
            new javelin::gui::widgets::IndeterminateProgressBar(messageHeader);
        m_messageLoadingIndicator->setAccessibleName(i18n("Loading messages"));
        m_messageLoadingIndicator->setFixedHeight(2);
        m_messageLoadingIndicator->setTextVisible(false);
        m_messageLoadingIndicator->setRange(0, 1);
        m_messageLoadingIndicator->setValue(0);
        m_messageLoadingIndicator->setStyleSheet(
            QStringLiteral("QProgressBar { border: none; background: transparent; }"
                           "QProgressBar::chunk { background-color: palette(highlight); }"));
        messageHeaderLayout->addWidget(m_messageLoadingIndicator);

        auto* messageListArea = new QWidget(messagePane);
        auto* messageListAreaLayout = new QGridLayout(messageListArea);
        messageListAreaLayout->setContentsMargins(0, 0, 0, 0);
        messageListAreaLayout->setSpacing(0);
        m_messageEmptyStatePanel = new QWidget(messageListArea);
        m_messageEmptyStatePanel->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Ignored);
        auto* messageEmptyStateLayout = new QVBoxLayout(m_messageEmptyStatePanel);
        messageEmptyStateLayout->setContentsMargins(24, 24, 24, 24);
        messageEmptyStateLayout->setSpacing(10);
        messageEmptyStateLayout->addStretch(1);
        m_messageEmptyState = new QLabel(i18n("This mailbox is empty."), m_messageEmptyStatePanel);
        m_messageEmptyState->setAlignment(Qt::AlignCenter);
        m_messageEmptyState->setWordWrap(true);
        m_messageEmptyState->setTextInteractionFlags(Qt::TextSelectableByMouse);
        messageEmptyStateLayout->addWidget(m_messageEmptyState);
        m_messageEmptyStateActionButton = new QToolButton(m_messageEmptyStatePanel);
        m_messageEmptyStateActionButton->setToolButtonStyle(Qt::ToolButtonTextOnly);
        m_messageEmptyStateActionButton->setVisible(false);
        messageEmptyStateLayout->addWidget(m_messageEmptyStateActionButton, 0, Qt::AlignHCenter);
        messageEmptyStateLayout->addStretch(1);
        messageListAreaLayout->addWidget(m_messageView, 0, 0);
        messageListAreaLayout->addWidget(m_messageEmptyStatePanel, 0, 0);
        m_messageListFooter = new QWidget(messagePane);
        auto* messageListFooterLayout = new QHBoxLayout(m_messageListFooter);
        messageListFooterLayout->setContentsMargins(8, 3, 8, 3);
        messageListFooterLayout->setSpacing(8);
        m_messageListFooterLabel = new QLabel(m_messageListFooter);
        m_messageListFooterRetryButton = new QToolButton(m_messageListFooter);
        m_messageListFooterRetryButton->setText(i18n("Retry"));
        m_messageListFooterRetryButton->setToolButtonStyle(Qt::ToolButtonTextOnly);
        messageListFooterLayout->addWidget(m_messageListFooterLabel, 1);
        messageListFooterLayout->addWidget(m_messageListFooterRetryButton);
        m_messageListFooter->setVisible(false);
        messageLayout->addWidget(messageHeader);
        messageLayout->addWidget(messageListArea, 1);
        messageLayout->addWidget(m_messageListFooter);

        m_messageViewContainer = new javelin::gui::messageview::MessageViewContainer(
            m_settings, m_translationService, m_contactIdentityLookup, this);
        connectMessageReaderCommands(*m_messageViewContainer, *m_messageFileController,
                                     *m_messageCommandController, *m_composeTabController);
        connect(m_messageViewContainer,
                &javelin::gui::messageview::MessageViewContainer::messageActivated, this,
                [this](const QString& emailId)
                {
                    if (m_messageSelectionController->selectMessageAlone(emailId))
                        refreshSelectionFromModels();
                });
        connect(m_messageViewContainer,
                &javelin::gui::messageview::MessageViewContainer::hoveredLinkChanged, this,
                [this](const QString& url) { m_statusBar->setOverlayMessage(url); });
        connect(m_messageViewContainer,
                &javelin::gui::messageview::MessageViewContainer::mailtoActivated, this,
                &MainWindow::openMailtoUri);
        connect(m_messageViewContainer,
                &javelin::gui::messageview::MessageViewContainer::readerActionsAvailabilityChanged,
                this, [this] { updateActiveContextUi(); });

        m_messageView->setContextMenuPolicy(Qt::CustomContextMenu);
        connect(m_messageView, &QListView::customContextMenuRequested, this,
                [this](const QPoint& position)
                {
                    m_mailActionController->showContextMenu(
                        position,
                        [this](QModelIndex index) { findConversationsWithSender(index); });
                });
        connect(m_mailboxView, &QTreeView::customContextMenuRequested, this,
                &MainWindow::showMailboxContextMenu);
        connect(m_messageView, &QAbstractItemView::activated, this,
                [this](const QModelIndex& index)
                {
                    // With a reading pane the selection already shows the message.
                    if (!readingPaneVisible())
                        openMessageReaderWindow(index);
                });
        connect(
            messageListDelegate,
            &javelin::gui::messages::MessageListDelegate::threadExpansionToggled, this,
            [this](const QModelIndex& index)
            {
                if (!index.isValid())
                {
                    return;
                }

                const auto threadId =
                    index.data(javelin::gui::messages::MessageListModel::ThreadIdRole).toString();
                if (threadId.isEmpty())
                {
                    return;
                }

                const bool isExpanded =
                    index.data(javelin::gui::messages::MessageListModel::IsExpandedRole).toBool();
                if (isExpanded && m_messageSelectionController->currentThreadId() ==
                                      std::optional<std::string>{threadId.toStdString()})
                {
                    m_messageView->setCurrentIndex(index);
                }

                static_cast<void>(setActiveThreadExpanded(threadId.toStdString(), !isExpanded));
            });
        connect(messageListDelegate,
                &javelin::gui::messages::MessageListDelegate::attachmentButtonClicked, this,
                [this](const QModelIndex& index)
                {
                    if (!index.isValid())
                    {
                        return;
                    }
                    m_messageView->setCurrentIndex(index);
                    refreshSelectionFromModels();
                });
        connect(messageListDelegate, &javelin::gui::messages::MessageListDelegate::flaggedToggled,
                this, [this](const QModelIndex& index)
                { m_messageCommandController->toggleFlagged(activeAccountId(), index); });

        m_readerSplitter = new QSplitter(Qt::Horizontal, this);
        m_readerSplitter->addWidget(messagePane);
        m_readerSplitter->addWidget(m_messageViewContainer);
        m_readerSplitter->setStretchFactor(0, 2);
        m_readerSplitter->setStretchFactor(1, 3);
        m_navigationSplitter = new QSplitter(Qt::Horizontal, this);
        m_navigationSplitter->addWidget(m_mailboxPane);
        m_navigationSplitter->addWidget(m_readerSplitter);
        m_navigationSplitter->setStretchFactor(0, 1);
        m_navigationSplitter->setStretchFactor(1, 5);
        m_navigationSplitter->setSizes({240, 1200});
        presentReadingPaneLayout();

        auto* centralContainer = new QWidget(this);
        auto* centralLayout = new QVBoxLayout(centralContainer);
        centralLayout->setContentsMargins(0, 0, 0, 0);
        centralLayout->setSpacing(0);
        m_contentStack = new QStackedWidget(centralContainer);
        m_contentStack->addWidget(m_navigationSplitter);
        centralLayout->addWidget(m_tabBar);
        centralLayout->addWidget(m_contentStack);

        setCentralWidget(centralContainer);

        QWidget::setTabOrder(m_mailboxView, m_searchServerButton);
        QWidget::setTabOrder(m_searchServerButton, quickFilterButton);
        QWidget::setTabOrder(quickFilterButton, quickFilterPinButton);
        QWidget::setTabOrder(quickFilterPinButton, quickFilterUnreadButton);
        QWidget::setTabOrder(quickFilterUnreadButton, quickFilterStarredButton);
        QWidget::setTabOrder(quickFilterStarredButton, quickFilterContactButton);
        QWidget::setTabOrder(quickFilterContactButton, quickFilterTagsButton);
        QWidget::setTabOrder(quickFilterTagsButton, quickFilterAttachmentButton);
        QWidget::setTabOrder(quickFilterAttachmentButton, quickFilterTextEdit);
        QWidget::setTabOrder(quickFilterTextEdit, quickFilterSenderButton);
        QWidget::setTabOrder(quickFilterSenderButton, quickFilterRecipientsButton);
        QWidget::setTabOrder(quickFilterRecipientsButton, quickFilterSubjectButton);
        QWidget::setTabOrder(quickFilterSubjectButton, quickFilterBodyButton);
        QWidget::setTabOrder(quickFilterBodyButton, m_messageSortButton);
        QWidget::setTabOrder(m_messageSortButton, m_messageView);
        QWidget::setTabOrder(m_messageView, m_messageViewContainer);

        m_messageListPanePresenter =
            std::make_unique<javelin::gui::messages::MessageListPanePresenter>(
                *m_messageListTitleLabel, *m_messageListMetaLabel, *m_messageEmptyStatePanel,
                *m_messageEmptyState, *m_messageEmptyStateActionButton, *m_messageView,
                *m_messageLoadingIndicator, *m_searchServerButton, *m_messageListFooter,
                *m_messageListFooterLabel, *m_messageListFooterRetryButton);
        m_messageListTabPresenter = std::make_unique<MessageListTabPresenter>(
            *m_messageListPanePresenter, *m_tabBarPresenter);
        updateEmptyStates();
        updateMessageListHeader();
        m_quickFilterController->activate(activeTab());
    }

    void MainWindow::connectSelection()
    {
        connect(m_tabBar, &QTabBar::currentChanged, this,
                [this](const int index)
                {
                    m_messageNavigationPort.cancel();
                    activateTab(index, false);
                });
        connect(m_tabBar, &QTabBar::tabCloseRequested, this, &MainWindow::closeTab);
        connect(m_tabBar, &QTabBar::tabMoved, this,
                [this](const int fromIndex, const int toIndex)
                {
                    if (!m_mailWorkspaceController->moveTab(fromIndex, toIndex))
                    {
                        const QSignalBlocker blocker{m_tabBar};
                        m_tabBar->moveTab(toIndex, fromIndex);
                        return;
                    }
                    updateTabBar();
                    if (m_activeTabIndex.has_value())
                        activateTab(*m_activeTabIndex, false);
                });
        connect(m_tabBarPresenter, &TabBarPresenter::closeRequested, this, &MainWindow::closeTab);
        connect(m_messageListFooterRetryButton, &QToolButton::clicked, this,
                &MainWindow::loadMoreMessages);
        connect(m_messageEmptyStateActionButton, &QToolButton::clicked, this,
                &MainWindow::activateMessageListEmptyAction);
        connect(m_messageView->verticalScrollBar(), &QScrollBar::valueChanged, this,
                [this] { maybeLoadMoreMessages(); });
        connect(m_messageView->verticalScrollBar(), &QScrollBar::rangeChanged, this,
                [this] { QTimer::singleShot(0, this, &MainWindow::maybeLoadMoreMessages); });
        connect(m_messageSortButton, &QToolButton::clicked, this, &MainWindow::showSortMenu);
        connect(m_searchServerButton, &QToolButton::clicked, this,
                [this]
                {
                    if (auto* tab = activeTab(); tab != nullptr)
                        static_cast<void>(m_mailWorkspaceController->promoteSearch(*tab));
                });
        connect(m_mailboxView->selectionModel(), &QItemSelectionModel::currentChanged, this,
                [this](const QModelIndex& current, const QModelIndex&)
                {
                    if (current.isValid())
                        activateMailboxSelection(false);
                });
        connect(m_mailboxView, &QTreeView::doubleClicked, this,
                [this](const QModelIndex& index)
                {
                    if (!index.isValid())
                    {
                        return;
                    }

                    openMailboxSelectionInTab(false);
                });

        connect(m_messageView->selectionModel(), &QItemSelectionModel::currentChanged, this,
                [this](const QModelIndex& current, const QModelIndex&)
                {
                    handleCurrentMessageChanged(current);
                    updateActiveContextUi();
                });
        connect(m_messageView->selectionModel(), &QItemSelectionModel::selectionChanged, this,
                [this](const QItemSelection&, const QItemSelection&)
                { refreshSelectionFromModels(); });
    }

    void MainWindow::handleCurrentMessageChanged(const QModelIndex& current)
    {
        if (m_modelUpdateInProgress)
            return;
        auto* tab = activeTab();
        const auto accountId = activeAccountId();
        const auto mailboxId = activeMailboxId();
        const bool allowSearchSelection = activeTabIsSearch() && accountId.has_value();
        if (!accountId.has_value() || (!mailboxId.has_value() && !allowSearchSelection))
        {
            setMessageViewSelection(accountId, mailboxId, std::nullopt);
            m_mailActionController->update();
            return;
        }

        if (!current.isValid())
        {
            m_quickFilterController->syncContinuitySelection(std::nullopt, std::nullopt);
            setMessageViewSelection(accountId, mailboxId, std::nullopt);
            m_mailActionController->update();
            return;
        }

        const auto emailId =
            current.data(javelin::gui::messages::MessageListModel::EmailIdRole).toString();
        const auto threadId =
            current.data(javelin::gui::messages::MessageListModel::ThreadIdRole).toString();
        const auto selectedEmailId = emailId.toStdString();
        const auto selectedThreadId = threadId.toStdString();
        m_quickFilterController->syncContinuitySelection(
            emailId.isEmpty() ? std::nullopt : std::optional<std::string>{selectedEmailId},
            threadId.isEmpty() ? std::nullopt : std::optional<std::string>{selectedThreadId});
        m_messageNavigationController->cancelIfSelectionChanged(
            tab, selectedEmailId, std::optional<std::string_view>{selectedThreadId});
        const bool isUnread = indexIsUnread(current);
        if (!threadId.isEmpty() && !activeTabIsSearch())
        {
            QTimer::singleShot(0, this,
                               [this, threadId = threadId.toStdString()]
                               {
                                   if (m_messageSelectionController->currentThreadId() ==
                                       std::optional<std::string>{threadId})
                                   {
                                       static_cast<void>(setActiveThreadExpanded(threadId, true));
                                   }
                               });
        }
        setMessageViewSelection(accountId, mailboxId,
                                emailId.isEmpty()
                                    ? std::optional<std::string>{std::nullopt}
                                    : std::optional<std::string>{emailId.toStdString()});
        updateEmptyStates();
        updateMessageListHeader();
        m_mailActionController->update();
        if (!emailId.isEmpty())
        {
            if (isUnread)
            {
                m_messageCommandController->markEmailRead(*accountId, emailId.toStdString());
            }
        }

        m_messageSelectionController->syncTabSelection(activeTab());
    }

    void MainWindow::openInbox()
    {
        const auto accountsResult = m_accountReader.listAll();
        const auto* accounts =
            std::get_if<std::vector<javelin::jmap::cache::CachedAccount>>(&accountsResult);
        if (accounts == nullptr)
        {
            m_statusBar->showMessage(i18n("Inbox is unavailable."), 5000);
            return;
        }

        std::vector<std::string> candidates;
        const auto appendCandidate = [&candidates](const std::string& accountId)
        {
            if (std::ranges::find(candidates, accountId) == candidates.end())
                candidates.push_back(accountId);
        };
        if (const auto preferred = preferredMailAccountId(); preferred.has_value())
        {
            const auto account = std::ranges::find(*accounts, *preferred,
                                                   &javelin::jmap::cache::CachedAccount::accountId);
            if (account != accounts->end() && account->hasMailCapability)
                appendCandidate(account->accountId);
        }
        for (const auto& account : *accounts)
        {
            if (account.isPrimary && account.hasMailCapability)
                appendCandidate(account.accountId);
        }
        for (const auto& account : *accounts)
        {
            if (account.hasMailCapability)
                appendCandidate(account.accountId);
        }

        for (const auto& accountId : candidates)
        {
            const auto inbox = findMailboxByRole(m_mailboxReader, accountId, "inbox");
            if (!inbox.has_value())
                continue;
            activateMailboxInHomeTab(accountId, inbox->id, QString::fromStdString(inbox->name),
                                     inbox->role, false);
            return;
        }

        m_statusBar->showMessage(i18n("No Inbox is available."), 5000);
    }

    void MainWindow::openContacts()
    {
        m_contactsTabController->open();
    }

    void MainWindow::openSieveEditor()
    {
        const auto accountId = preferredMailAccountId();
        if (!accountId)
        {
            m_statusBar->showMessage(i18n("Select an account to edit its Sieve rules."), 5000);
            return;
        }
        javelin::gui::sieve::SieveEditorDialog dialog{m_sieveCommandPort, *accountId, this};
        dialog.exec();
    }

    void MainWindow::openSendingIdentities()
    {
        openSendingIdentitiesFor({}, {});
    }

    void MainWindow::openSendingIdentitiesFor(QString accountId, QString identityId)
    {
        javelin::gui::identity::IdentityManagerDialog dialog{
            m_settings, m_accountReader, m_identityReader, m_identityCommandPort, m_mailEvents,
            this};
        if (!accountId.isEmpty() && !identityId.isEmpty())
            dialog.selectIdentity(accountId.toStdString(), identityId.toStdString());
        dialog.exec();
    }

    void MainWindow::openCalendar()
    {
        m_calendarTabController->open();
    }

    void MainWindow::openCalendarEvent(const QString& calendarAccountId, const QString& eventId,
                                       const QString& recurrenceId, const QDate& navigationDate)
    {
        m_calendarTabController->openEvent(calendarAccountId, eventId, recurrenceId,
                                           navigationDate);
    }

    void MainWindow::composeNewMessage()
    {
        const auto accountId = preferredSubmissionAccountId();
        if (!accountId.has_value())
        {
            m_statusBar->showMessage(i18n("No account is available for sending mail."), 5000);
            return;
        }

        openComposeForRequest({
            .accountId = *accountId,
            .mode = javelin::jmap::submission::ComposeMode::NewMessage,
            .referenceEmailId = std::nullopt,
            .draftEmailId = std::nullopt,
            .initialTo = {},
        });
    }

    void MainWindow::openMailtoUri(const QString& uri)
    {
        const auto parsed = javelin::gui::compose::parseMailtoUri(uri);
        if (!parsed.has_value())
        {
            m_statusBar->showMessage(i18n("The mail link is invalid."), 7000);
            return;
        }

        const auto accountId = preferredSubmissionAccountId();
        if (!accountId.has_value())
        {
            m_statusBar->showMessage(i18n("No account is available for sending mail."), 7000);
            return;
        }

        openComposeForRequest({
            .accountId = *accountId,
            .mode = javelin::jmap::submission::ComposeMode::NewMessage,
            .referenceEmailId = std::nullopt,
            .draftEmailId = std::nullopt,
            .initialTo = parsed->to,
            .initialCc = parsed->cc,
            .initialBcc = parsed->bcc,
            .initialSubject = parsed->subject,
            .initialBody = parsed->body,
            .useExistingWorkingCopy = false,
        });
    }

    void MainWindow::composeReplyTo(const QString& accountId, const QString& emailId)
    {
        if (accountId.isEmpty() || emailId.isEmpty())
            return;
        composeResponse(accountId.toStdString(), emailId.toStdString(),
                        javelin::jmap::submission::ComposeMode::Reply);
    }

    void MainWindow::composeResponse(std::string accountId, std::string emailId,
                                     const javelin::jmap::submission::ComposeMode mode)
    {
        openComposeForRequest({
            .accountId = std::move(accountId),
            .mode = mode,
            .referenceEmailId = std::move(emailId),
            .draftEmailId = std::nullopt,
            .initialTo = {},
        });
    }

    void MainWindow::composeResponseToSelection(const javelin::jmap::submission::ComposeMode mode)
    {
        const auto accountId = activeAccountId();
        const auto emailId = m_messageSelectionController->currentEmailId();
        if (!accountId.has_value() || !emailId.has_value())
        {
            m_statusBar->showMessage(mode == javelin::jmap::submission::ComposeMode::Forward
                                         ? i18n("Select a message to forward.")
                                         : i18n("Select a message to reply to."),
                                     5000);
            return;
        }
        composeResponse(*accountId, *emailId, mode);
    }

    void MainWindow::cancelSelectedScheduledSend()
    {
        const auto accountId = activeAccountId();
        auto submissionId = m_mailActionController->selectedScheduledSubmissionId();
        if (!accountId.has_value() || !submissionId.has_value())
        {
            m_statusBar->showMessage(i18n("Select a scheduled message to cancel."), 5000);
            return;
        }
        m_composeTabController->cancelScheduledSend(*accountId, std::move(*submissionId));
    }

    void MainWindow::editSelectedDraft()
    {
        const auto accountId = activeAccountId();
        const auto emailId = m_messageSelectionController->currentEmailId();
        if (!accountId.has_value() || !emailId.has_value())
        {
            m_statusBar->showMessage(i18n("Select a draft to edit."), 5000);
            return;
        }

        const auto draftsMailbox = findMailboxByRole(m_mailboxReader, *accountId, "drafts");
        if (!activeMailboxId().has_value() || !draftsMailbox.has_value() ||
            draftsMailbox->id != *activeMailboxId())
        {
            m_statusBar->showMessage(i18n("Open a message from Drafts to edit it."), 5000);
            return;
        }

        openComposeForRequest({
            .accountId = *accountId,
            .mode = javelin::jmap::submission::ComposeMode::EditDraft,
            .referenceEmailId = std::nullopt,
            .draftEmailId = *emailId,
            .initialTo = {},
        });
    }

    const TabState* MainWindow::activeTab() const
    {
        return m_mailWorkspaceController->activeTab();
    }

    TabState* MainWindow::activeTab()
    {
        return m_mailWorkspaceController->activeTab();
    }

    bool MainWindow::setActiveThreadExpanded(const std::string_view threadId, const bool expanded)
    {
        auto* tab = activeTab();
        if (tab == nullptr || !m_messageModel->setThreadExpanded(threadId, expanded))
            return false;

        auto* expandedThreadIds = tabExpandedThreadIds(*tab);
        if (expandedThreadIds == nullptr)
            return true;
        if (expanded)
        {
            if (!std::ranges::contains(*expandedThreadIds, threadId))
                expandedThreadIds->emplace_back(threadId);
        }
        else
        {
            std::erase(*expandedThreadIds, threadId);
        }
        return true;
    }

    bool MainWindow::activeTabIsMailbox() const
    {
        const auto* tab = activeTab();
        return tab != nullptr && tabKind(*tab) == TabKind::Mailbox;
    }

    bool MainWindow::activeTabIsSearch() const
    {
        const auto* tab = activeTab();
        return tab != nullptr && tabKind(*tab) == TabKind::Search;
    }

    bool MainWindow::activeTabIsCompose() const
    {
        const auto* tab = activeTab();
        return tab != nullptr && tabKind(*tab) == TabKind::Compose;
    }

    bool MainWindow::activeTabIsContacts() const
    {
        const auto* tab = activeTab();
        return tab != nullptr && tabKind(*tab) == TabKind::Contacts;
    }

    std::optional<std::string> MainWindow::activeAccountId() const
    {
        const auto* tab = activeTab();
        return tab == nullptr ? std::optional<std::string>{std::nullopt} : tabAccountId(*tab);
    }

    std::optional<std::string> MainWindow::preferredAccountId() const
    {
        if (auto accountId = activeAccountId(); accountId.has_value())
            return accountId;
        return currentAccountId(*m_mailboxView);
    }

    std::optional<std::string> MainWindow::preferredMailAccountId() const
    {
        const auto preferred = preferredAccountId();
        return accountWorkspaceActionState(m_accountActionAccounts,
                                           preferred.has_value()
                                               ? std::optional<std::string_view>{*preferred}
                                               : std::nullopt)
            .preferredMailAccountId;
    }

    std::optional<std::string> MainWindow::preferredSubmissionAccountId() const
    {
        const auto preferred = preferredAccountId();
        return accountWorkspaceActionState(m_accountActionAccounts,
                                           preferred.has_value()
                                               ? std::optional<std::string_view>{*preferred}
                                               : std::nullopt)
            .preferredSubmissionAccountId;
    }

    std::optional<std::string> MainWindow::activeMailboxId() const
    {
        const auto* tab = activeTab();
        return tab == nullptr ? std::optional<std::string>{std::nullopt} : tabMailboxId(*tab);
    }

    void MainWindow::updateTabBar()
    {
        m_tabBarPresenter->refresh(m_tabs, m_activeTabIndex);
    }

    void MainWindow::activateRelativeTab(const int offset)
    {
        if (m_tabs.size() < 2 || offset == 0)
            return;

        const int count = static_cast<int>(m_tabs.size());
        const int current = m_activeTabIndex.value_or(0);
        const int target = ((current + offset) % count + count) % count;
        activateTab(target, false);
    }

    void MainWindow::moveMessageSelection(const int direction, const bool unreadOnly)
    {
        if (direction == 0 || toolbarContextForActiveTab() != ToolbarContext::Mail ||
            m_messageModel->rowCount() <= 0)
        {
            return;
        }

        const auto current = m_messageView->currentIndex();
        int row =
            current.isValid() ? current.row() : (direction > 0 ? -1 : m_messageModel->rowCount());
        for (row += direction; row >= 0 && row < m_messageModel->rowCount(); row += direction)
        {
            const auto index = m_messageModel->index(row, 0);
            if (!index.isValid() ||
                (unreadOnly &&
                 !index.data(javelin::gui::messages::MessageListModel::IsUnreadRole).toBool()))
            {
                continue;
            }

            m_messageView->selectionModel()->setCurrentIndex(
                index, QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
            m_messageView->scrollTo(index);
            return;
        }
    }

    void MainWindow::reopenLastClosedTab()
    {
        if (m_lastClosedTab == nullptr)
            return;

        auto persisted = m_lastClosedTab->tab;
        const auto previousTabCount = m_tabs.size();
        std::visit(
            [this](auto& tab)
            {
                using Persisted = std::decay_t<decltype(tab)>;
                if constexpr (std::is_same_v<Persisted, PersistedMailboxTab>)
                    restoreMailboxTab(tab);
                else if constexpr (std::is_same_v<Persisted, PersistedSearchTab>)
                    restoreSearchTab(std::move(tab));
                else if constexpr (std::is_same_v<Persisted, PersistedOutboxTab>)
                    restoreOutboxTab(tab);
                else if constexpr (std::is_same_v<Persisted, PersistedContactsTab>)
                    restoreContactsTab(tab);
                else if constexpr (std::is_same_v<Persisted, PersistedCalendarTab>)
                    m_calendarTabController->open(tab.position);
            },
            persisted);

        if (m_tabs.size() <= previousTabCount)
            return;

        m_lastClosedTab.reset();
        m_reopenClosedTabAction->setEnabled(false);
        const int index = static_cast<int>(m_tabs.size() - 1);
        m_mailWorkspaceController->setActiveIndex(index);
        updateTabBar();
        activateTab(index, false);
    }

    MainWindow::ToolbarContext MainWindow::toolbarContextForActiveTab() const
    {
        const auto* tab = activeTab();
        if (tab == nullptr)
        {
            return ToolbarContext::Mail;
        }

        switch (tabKind(*tab))
        {
        case TabKind::Mailbox:
        case TabKind::Search:
        case TabKind::Outbox:
            return ToolbarContext::Mail;
        case TabKind::Compose:
            return ToolbarContext::Compose;
        case TabKind::Contacts:
            return ToolbarContext::Contacts;
        case TabKind::Calendar:
            return ToolbarContext::Calendar;
        }
        return ToolbarContext::Mail;
    }

    void MainWindow::updateActiveContextUi()
    {
        const auto context = toolbarContextForActiveTab();
        const bool mailContext = context == ToolbarContext::Mail;
        const auto contactsWorkspace = m_contactsTabController->workspaceState();
        const auto calendarWorkspace = m_calendarTabController->workspaceState();
        const bool contactsAvailable = contactsWorkspace.available;
        const bool calendarAvailable = calendarWorkspace.available;
        const auto selectedAccount = activeAccountId();
        const auto preferredMailAccount = preferredMailAccountId();
        const auto preferredSubmissionAccount = preferredSubmissionAccountId();
        m_closeTabAction->setEnabled(
            m_activeTabIndex.has_value() &&
            tabCanClose(m_tabs[static_cast<std::size_t>(*m_activeTabIndex)],
                        static_cast<std::size_t>(*m_activeTabIndex)));
        m_previousTabAction->setEnabled(m_tabs.size() > 1);
        m_nextTabAction->setEnabled(m_tabs.size() > 1);
        const auto canMoveMessageSelection =
            [this, mailContext](const int direction, const bool unreadOnly)
        {
            if (!mailContext || direction == 0 || m_messageModel->rowCount() <= 0)
                return false;
            const auto current = m_messageView->currentIndex();
            int row = current.isValid() ? current.row()
                                        : (direction > 0 ? -1 : m_messageModel->rowCount());
            for (row += direction; row >= 0 && row < m_messageModel->rowCount(); row += direction)
            {
                const auto index = m_messageModel->index(row, 0);
                if (!index.isValid())
                    continue;
                if (!unreadOnly ||
                    index.data(javelin::gui::messages::MessageListModel::IsUnreadRole).toBool())
                    return true;
            }
            return false;
        };
        m_previousMessageAction->setEnabled(canMoveMessageSelection(-1, false));
        m_nextMessageAction->setEnabled(canMoveMessageSelection(1, false));
        m_previousUnreadMessageAction->setEnabled(canMoveMessageSelection(-1, true));
        m_nextUnreadMessageAction->setEnabled(canMoveMessageSelection(1, true));
        m_focusMailboxTreeAction->setEnabled(mailContext);
        m_focusMessageListAction->setEnabled(mailContext);
        m_focusMessageReaderAction->setEnabled(mailContext && readingPaneVisible());
        m_readerActions.setEnabled(mailContext && readingPaneVisible() &&
                                   m_messageViewContainer->readerActionsAvailable());
        m_contactsAction->setEnabled(contactsAvailable);
        m_calendarAction->setEnabled(calendarAvailable);
        m_newMessageAction->setEnabled(preferredSubmissionAccount.has_value());
        m_sendingIdentitiesAction->setEnabled(preferredSubmissionAccount.has_value());
        m_searchAction->setEnabled(preferredMailAccount.has_value());
        m_sieveAction->setEnabled(preferredMailAccount.has_value());
        m_refreshAction->setEnabled(context == ToolbarContext::Contacts ||
                                    context == ToolbarContext::Calendar ||
                                    preferredMailAccount.has_value());
        m_exportMailboxAction->setEnabled(mailContext && activeTabIsMailbox() &&
                                          activeMailboxId().has_value());
        m_exportAccountAction->setEnabled(preferredMailAccount.has_value());
        m_importMessagesAction->setEnabled(preferredMailAccount.has_value());
        m_importFolderTreeAction->setEnabled(preferredMailAccount.has_value());

        m_composeSendAction->setEnabled(false);
        m_composeScheduleSendAction->setEnabled(false);
        m_composeAttachFilesAction->setEnabled(false);
        m_composeSignatureAction->setEnabled(false);
        m_composeRichTextAction->setEnabled(false);

        m_contactNewAction->setEnabled(contactsWorkspace.canCreateContact);
        m_contactEditAction->setEnabled(false);
        m_contactDeleteAction->setEnabled(false);
        m_contactCopyAction->setEnabled(false);
        m_contactImportAction->setEnabled(contactsWorkspace.canCreateContact);
        m_contactExportAction->setEnabled(false);
        m_contactDuplicatesAction->setEnabled(contactsAvailable);
        m_contactAddToGroupAction->setEnabled(false);
        m_contactRemoveFromGroupAction->setEnabled(false);
        m_contactManageAddressBooksAction->setEnabled(contactsAvailable);
        m_contactManageAddressBooksAction->setMenu(
            context == ToolbarContext::Contacts ? m_contactAddressBooksMenu : nullptr);
        m_contactRefreshAction->setEnabled(contactsAvailable);

        m_calendarNewEventAction->setEnabled(calendarWorkspace.canCreateEvent);
        m_calendarPreviousAction->setEnabled(calendarAvailable);
        m_calendarTodayAction->setEnabled(calendarAvailable);
        m_calendarGoToDateAction->setEnabled(calendarAvailable);
        m_calendarNextAction->setEnabled(calendarAvailable);
        const auto calendarViewMode = m_calendarTabController->viewMode();
        for (const auto& [action, mode] :
             {std::pair{m_calendarDayViewAction, javelin::gui::calendar::CalendarViewMode::Day},
              std::pair{m_calendarWeekViewAction, javelin::gui::calendar::CalendarViewMode::Week},
              std::pair{m_calendarMonthViewAction,
                        javelin::gui::calendar::CalendarViewMode::Month}})
        {
            action->setEnabled(calendarAvailable);
            action->setChecked(calendarViewMode == mode);
        }
        m_calendarListAction->setEnabled(false);
        if (context != ToolbarContext::Calendar)
            m_calendarListAction->setMenu(nullptr);
        m_calendarRefreshAction->setEnabled(calendarWorkspace.canRefresh);

        setToolBarVisible(QStringLiteral("mainToolBar"), context == ToolbarContext::Mail);
        setToolBarVisible(QStringLiteral("composeToolBar"), context == ToolbarContext::Compose);
        setToolBarVisible(QStringLiteral("contactsToolBar"), context == ToolbarContext::Contacts);
        setToolBarVisible(QStringLiteral("calendarToolBar"), context == ToolbarContext::Calendar);
        if (context == ToolbarContext::Mail)
        {
            m_mailActionController->update();
            m_newMessageAction->setEnabled(preferredSubmissionAccount.has_value());
            const bool activeAccountCanSubmit =
                selectedAccount.has_value() && preferredSubmissionAccount == selectedAccount;
            for (auto* action : m_responseActions.all())
                action->setEnabled(action->isEnabled() && activeAccountCanSubmit);
        }
        for (auto* window : findChildren<MessageReaderWindow*>(Qt::FindDirectChildrenOnly))
        {
            window->setResponsesEnabled(window->reader().accountId().has_value() &&
                                        window->reader().accountId() == preferredSubmissionAccount);
        }
        if (context == ToolbarContext::Compose)
        {
            const auto state = m_composeTabController->toolbarState(activeTab());
            m_saveCurrentAction->setText(i18nc("@action", "Save Draft"));
            m_saveCurrentAction->setEnabled(state.canSaveDraft);
            const QSignalBlocker blocker{m_composeRichTextAction};
            m_composeSendAction->setEnabled(state.canSend);
            m_composeScheduleSendAction->setVisible(state.canScheduleSend);
            m_composeScheduleSendAction->setEnabled(state.canScheduleSend);
            m_composeAttachFilesAction->setEnabled(state.canAttachFiles);
            auto* signatureMenu = m_composeTabController->signatureMenuForTab(activeTab());
            m_composeSignatureAction->setMenu(signatureMenu);
            m_composeSignatureAction->setEnabled(state.canUseSignature && signatureMenu != nullptr);
            m_composeRichTextAction->setChecked(state.richText);
            m_composeRichTextAction->setEnabled(state.canToggleRichText);
        }
        if (context == ToolbarContext::Contacts)
        {
            const auto state = m_contactsTabController->toolbarState(activeTab());
            m_saveCurrentAction->setText(i18nc("@action", "Save Contact As…"));
            m_saveCurrentAction->setEnabled(state.canExportContact);
            m_contactNewAction->setEnabled(contactsWorkspace.canCreateContact);
            m_contactEditAction->setEnabled(state.canEditContact);
            m_contactDeleteAction->setEnabled(state.canDeleteContact);
            m_contactCopyAction->setEnabled(state.canCopyContact);
            m_contactImportAction->setEnabled(contactsWorkspace.canCreateContact);
            m_contactExportAction->setEnabled(state.canExportContact);
            m_contactDuplicatesAction->setEnabled(state.canFindDuplicates);
            m_contactAddToGroupAction->setEnabled(state.canAddToGroup);
            m_contactRemoveFromGroupAction->setEnabled(state.canRemoveFromGroup);
            m_contactManageAddressBooksAction->setEnabled(state.canManageAddressBooks);
            m_contactRefreshAction->setEnabled(state.canRefresh);
            m_refreshAction->setEnabled(state.canRefresh);
            if (state.canAddToGroup)
                m_contactsTabController->populateAddToGroupMenu(activeTab(),
                                                                *m_contactAddToGroupMenu);
            if (state.canRemoveFromGroup)
                m_contactsTabController->populateRemoveFromGroupMenu(activeTab(),
                                                                     *m_contactRemoveFromGroupMenu);
            if (state.canManageAddressBooks)
                m_contactsTabController->populateAddressBookMenu(activeTab(),
                                                                 *m_contactAddressBooksMenu);
        }
        if (context == ToolbarContext::Calendar)
        {
            m_saveCurrentAction->setText(i18nc("@action", "Save"));
            m_saveCurrentAction->setEnabled(false);
            m_refreshAction->setEnabled(calendarWorkspace.canRefresh);
            auto* menu = m_calendarTabController->calendarMenuForTab(activeTab());
            m_calendarListAction->setMenu(menu);
            m_calendarListAction->setEnabled(menu != nullptr);
        }
    }

    void MainWindow::saveNewToolbarConfig()
    {
        KXmlGuiWindow::saveNewToolbarConfig();
        m_emailContextMenu = qobject_cast<QMenu*>(
            guiFactory()->container(QStringLiteral("email_context_menu"), this));
        if (m_emailContextMenu != nullptr)
        {
            m_mailActionController->configureContextMenu(
                *m_emailContextMenu,
                [this] { return m_settings.workspaceSettings().emailContextMenuLayout; },
                [this](const QList<QAction*>& actions)
                {
                    unplugActionList(QStringLiteral("email_context_menu_layout"));
                    if (!actions.empty())
                        plugActionList(QStringLiteral("email_context_menu_layout"), actions);
                });
        }
        updateActiveContextUi();
    }

    void MainWindow::openOrActivateMailboxTab(std::string accountId, std::string mailboxId,
                                              const QString title, std::optional<std::string> role,
                                              const bool refreshRemote)
    {
        // Tabs opened while the persisted tabs are being recreated would land ahead of them.
        if (m_mailWorkspaceController->restoring())
        {
            m_mailWorkspaceController->whenRestored(
                [this, accountId = std::move(accountId), mailboxId = std::move(mailboxId), title,
                 role = std::move(role), refreshRemote]() mutable
                {
                    openOrActivateMailboxTab(std::move(accountId), std::move(mailboxId), title,
                                             std::move(role), refreshRemote);
                });
            return;
        }
        const auto index = m_mailWorkspaceController->openMailbox(
            std::move(accountId), std::move(mailboxId), title, std::move(role));
        updateTabBar();
        activateTab(index, refreshRemote);
    }

    void MainWindow::activateMailboxInHomeTab(std::string accountId, std::string mailboxId,
                                              QString title, std::optional<std::string> role,
                                              const bool refreshRemote)
    {
        // A home tab created mid-restore would duplicate the restored home tab.
        if (m_mailWorkspaceController->restoring())
        {
            m_mailWorkspaceController->whenRestored(
                [this, accountId = std::move(accountId), mailboxId = std::move(mailboxId),
                 title = std::move(title), role = std::move(role), refreshRemote]() mutable
                {
                    activateMailboxInHomeTab(std::move(accountId), std::move(mailboxId),
                                             std::move(title), std::move(role), refreshRemote);
                });
            return;
        }
        const auto index = m_mailWorkspaceController->activateHomeMailbox(
            std::move(accountId), std::move(mailboxId), std::move(title), std::move(role));
        updateTabBar();
        activateTab(index, refreshRemote);
    }

    void MainWindow::openOrActivateSearchTab(std::string accountId, QString query,
                                             const bool refreshRemote)
    {
        openOrActivateSearchTab(
            std::move(accountId),
            javelin::jmap::search::EmailSearchCriteria{.text = query.toStdString()}, refreshRemote);
    }

    void MainWindow::openOrActivateSearchTab(std::string accountId,
                                             javelin::jmap::search::EmailSearchCriteria criteria,
                                             const bool refreshRemote)
    {
        const auto index =
            m_mailWorkspaceController->openSearch(std::move(accountId), std::move(criteria));
        updateTabBar();
        activateTab(index, refreshRemote);
    }

    void MainWindow::openOrActivateOutboxTab(std::string accountId, const bool refreshRemote)
    {
        if (m_mailWorkspaceController->restoring())
        {
            m_mailWorkspaceController->whenRestored(
                [this, accountId = std::move(accountId), refreshRemote]() mutable
                { openOrActivateOutboxTab(std::move(accountId), refreshRemote); });
            return;
        }
        const auto index = m_mailWorkspaceController->openOutbox(std::move(accountId),
                                                                 i18nc("@title:tab", "Outbox"));
        updateTabBar();
        activateTab(index, refreshRemote);
    }

    void MainWindow::activateTab(const int index, const bool refreshRemote)
    {
        javelin::app::PerformanceSpan metrics{
            QStringLiteral("gui"), QStringLiteral("tab_activation"),
            QStringLiteral("index=%1 refresh_remote=%2").arg(index).arg(refreshRemote)};
        QElapsedTimer timer;
        timer.start();
        if (index < 0 || static_cast<std::size_t>(index) >= m_tabs.size())
        {
            const auto plan = planTabActivation({});
            m_mailWorkspaceController->setActiveIndex(std::nullopt);
            m_messageListTabBindingPresenter->applyItems(nullptr);
            setMessageViewSelection(std::nullopt, std::nullopt, std::nullopt);
            if (m_contentStack != nullptr)
                m_contentStack->setCurrentIndex(0);
            if (m_mailboxPane != nullptr)
                m_mailboxPane->setVisible(plan.showMailboxPane);
            updateTabBar();
            updateEmptyStates();
            updateMessageListHeader();
            m_quickFilterController->activate(nullptr);
            m_mailActionController->activate(nullptr);
            updateActiveContextUi();
            metrics.finish(QStringLiteral("empty"));
            return;
        }

        m_mailWorkspaceController->setActiveIndex(index);
        auto& tab = m_tabs[static_cast<std::size_t>(index)];
        m_quickFilterController->activate(&tab);
        m_mailActionController->activate(&tab);
        const auto initialPlan = planTabActivation({
            .kind = tabKind(tab),
            .homeTab = index == 0,
            .messageListStale = m_mailWorkspaceController->stateStale(tab),
            .remoteRefreshRequested = refreshRemote,
        });

        updateActiveContextUi();
        if (m_tabBar->currentIndex() != index)
        {
            QSignalBlocker blocker{m_tabBar};
            m_tabBar->setCurrentIndex(index);
        }
        if (auto* composeWidget = m_composeTabController->contentWidgetForTab(&tab);
            composeWidget != nullptr)
        {
            m_contentStack->setCurrentWidget(composeWidget);
        }
        else if (auto* contactsWidget = m_contactsTabController->contentWidgetForTab(&tab);
                 contactsWidget != nullptr)
        {
            m_contentStack->setCurrentWidget(contactsWidget);
        }
        else if (auto* calendarWidget = m_calendarTabController->contentWidgetForTab(&tab);
                 calendarWidget != nullptr)
        {
            m_contentStack->setCurrentWidget(calendarWidget);
        }
        else if (m_contentStack != nullptr)
        {
            m_contentStack->setCurrentIndex(0);
        }

        m_messageListTabBindingPresenter->syncNavigation(&tab, initialPlan.showMailboxPane);
        loadActiveTabFromCache(false, false);
        const auto loadedPlan = planTabActivation({
            .kind = tabKind(tab),
            .homeTab = index == 0,
            .messageListStale = m_mailWorkspaceController->stateStale(tab),
            .remoteRefreshRequested = refreshRemote,
        });
        if (loadedPlan.refreshRemote)
        {
            QTimer::singleShot(
                100, this,
                [this, index, refreshRemote]
                {
                    if (m_activeTabIndex != std::optional<int>{index} || index < 0 ||
                        static_cast<std::size_t>(index) >= m_tabs.size())
                        return;
                    const auto& currentTab = m_tabs[static_cast<std::size_t>(index)];
                    const auto plan = planTabActivation({
                        .kind = tabKind(currentTab),
                        .homeTab = index == 0,
                        .messageListStale = m_mailWorkspaceController->stateStale(currentTab),
                        .remoteRefreshRequested = refreshRemote,
                    });
                    if (plan.refreshRemote)
                        refreshTabFromServer(static_cast<std::size_t>(index));
                });
        }

        qCDebug(logGuiMailbox).noquote() << "activate tab" << index << "refreshRemote"
                                         << refreshRemote << "ms" << timer.elapsed();
        metrics.finish(QStringLiteral("completed"));
    }

    void MainWindow::closeTab(const int index)
    {
        closeTabForReason(index, TabCloseReason::UserRequested);
    }

    void MainWindow::closeTabForReason(const int index, const TabCloseReason reason)
    {
        if (index < 0 || static_cast<std::size_t>(index) >= m_tabs.size())
        {
            return;
        }
        auto& tab = m_tabs[static_cast<std::size_t>(index)];
        // A removed account takes its home tab with it, and its tabs cannot be reopened.
        const bool accountRemoved = reason == TabCloseReason::AccountRemoved;
        if (!accountRemoved && !tabCanClose(tab, static_cast<std::size_t>(index)))
        {
            return;
        }

        const auto kind = tabKind(tab);
        std::unique_ptr<ClosedTabState> closedTab;
        if (kind != TabKind::Compose && !accountRemoved)
            closedTab = std::make_unique<ClosedTabState>(ClosedTabState{persistTab(tab)});

        if (kind == TabKind::Compose && !closeComposeTab(index))
        {
            return;
        }

        if (kind == TabKind::Contacts && !m_contactsTabController->close(tab))
        {
            return;
        }

        if (kind == TabKind::Calendar)
            static_cast<void>(m_calendarTabController->close(tab));

        if (!m_mailWorkspaceController->eraseTab(index))
            return;

        if (!accountRemoved)
        {
            m_lastClosedTab = std::move(closedTab);
            m_reopenClosedTabAction->setEnabled(m_lastClosedTab != nullptr);
        }
        if (!m_activeTabIndex.has_value())
        {
            activateTab(-1, false);
            return;
        }

        updateTabBar();
        activateTab(*m_activeTabIndex, false);
    }

    bool MainWindow::hasHomeMailboxTab() const
    {
        return !m_tabs.empty() && std::holds_alternative<MailboxTabState>(m_tabs.front().content);
    }

    void MainWindow::closeTabsOfRemovedAccounts(const QStringList& removedAccountIds)
    {
        if (!refreshAccountActionAccounts())
            return;

        // The daemon deletes removed accounts' cache rows after Preferences closes, so the cache
        // may still list them. Treat the accounts Preferences committed for removal as gone.
        const auto isRemoved = [&removedAccountIds](const std::string& accountId)
        { return removedAccountIds.contains(QString::fromStdString(accountId)); };
        std::erase_if(m_accountActionAccounts, [&isRemoved](const AccountActionAccount& account)
                      { return isRemoved(account.accountId); });
        std::erase_if(m_mailAccountNames,
                      [&isRemoved](const auto& entry) { return isRemoved(entry.first); });

        if (m_lastClosedTab != nullptr)
        {
            const auto lastClosedAccountId = std::visit(
                [](const auto& tab) -> std::optional<std::string>
                {
                    using Persisted = std::decay_t<decltype(tab)>;
                    if constexpr (std::is_same_v<Persisted, PersistedMailboxTab> ||
                                  std::is_same_v<Persisted, PersistedSearchTab> ||
                                  std::is_same_v<Persisted, PersistedOutboxTab> ||
                                  std::is_same_v<Persisted, PersistedComposeTab>)
                        return tab.accountId;
                    else
                        return std::nullopt;
                },
                m_lastClosedTab->tab);
            const auto accounts = std::span<const AccountActionAccount>{m_accountActionAccounts};
            if (lastClosedAccountId.has_value() &&
                std::ranges::find(accounts, *lastClosedAccountId,
                                  &AccountActionAccount::accountId) == accounts.end())
            {
                m_lastClosedTab.reset();
                m_reopenClosedTabAction->setEnabled(false);
            }
        }

        const auto removedTabIndexes = [this]
        {
            std::vector<std::optional<std::string>> tabAccountIds;
            tabAccountIds.reserve(m_tabs.size());
            for (const auto& tab : m_tabs)
                tabAccountIds.push_back(tabAccountId(tab));
            return tabIndexesOfRemovedAccounts(tabAccountIds, m_accountActionAccounts);
        };
        const auto initiallyRemoved = removedTabIndexes().size();
        if (initiallyRemoved == 0)
            return;

        // Closing a compose tab can run a nested confirmation loop that inserts or erases tabs, so
        // each close resolves its index afresh. Tabs that stay open, such as a compose tab waiting
        // for the daemon to discard its working copy, are skipped by rank on later passes.
        std::size_t keptOpen = 0;
        for (std::size_t attempt = 0; attempt < initiallyRemoved; ++attempt)
        {
            const auto removedTabs = removedTabIndexes();
            if (removedTabs.size() <= keptOpen)
                break;
            closeTabForReason(static_cast<int>(removedTabs[keptOpen]),
                              TabCloseReason::AccountRemoved);
            if (removedTabIndexes().size() >= removedTabs.size())
                ++keptOpen;
        }

        // The mailbox tree selection drives the home tab, so reselect an Inbox once the tree has
        // been rebuilt without the removed account.
        if (!hasHomeMailboxTab())
        {
            m_pendingInitialMailboxAccountId =
                accountWorkspaceActionState(m_accountActionAccounts, std::nullopt)
                    .preferredMailAccountId;
        }
    }

    void
    MainWindow::applyActiveTabItemsPreservingSelection(const std::optional<int> previousMessageRow)
    {
        bool restoredSelectionChanged = false;
        const bool wasUpdatingModel = m_modelUpdateInProgress;
        m_modelUpdateInProgress = true;
        {
            QSignalBlocker messageSelectionBlocker{m_messageView->selectionModel()};
            m_messageListTabBindingPresenter->applyItems(activeTab());
            restoredSelectionChanged =
                m_messageSelectionController->restoreTabSelection(activeTab(), previousMessageRow);
        }
        m_modelUpdateInProgress = wasUpdatingModel;
        const auto* tab = activeTab();
        const auto* mailbox =
            tab == nullptr ? nullptr : std::get_if<MailboxTabState>(&tab->content);
        const bool quickFilterActive = mailbox != nullptr && mailbox->session != nullptr &&
                                       mailbox->session->quickFilterActive();
        const bool messageNavigationActive =
            m_messageNavigationController->activeRoute(activeTab()) != nullptr;
        if (javelin::gui::messages::shouldActivateRestoredSelection(
                restoredSelectionChanged, quickFilterActive, messageNavigationActive))
            handleCurrentMessageChanged(m_messageView->currentIndex());
        else
            refreshSelectionFromModels();
        updateActiveContextUi();
    }

    void MainWindow::loadActiveTabFromCache(const bool forceReload, const bool refreshRemote)
    {
        javelin::app::PerformanceSpan metrics{QStringLiteral("gui"),
                                              QStringLiteral("cached_view_activation"),
                                              QStringLiteral("force_reload=%1 refresh_remote=%2")
                                                  .arg(forceReload)
                                                  .arg(refreshRemote)};
        QElapsedTimer timer;
        timer.start();
        auto* tab = activeTab();
        if (tab == nullptr)
        {
            m_messageListTabBindingPresenter->applyItems(nullptr);
            refreshSelectionFromModels();
            metrics.finish(QStringLiteral("empty"));
            return;
        }

        if (!m_mailWorkspaceController->loadCachedState(*tab, forceReload))
        {
            // Non-mail tabs own their own content widget. Switching to one must not disturb the
            // latent mail projection: the message list and selection remain ready for the next
            // mail-tab activation even though they are not currently visible.
            m_mailActionController->update();
            metrics.finish(QStringLiteral("cache_miss"));
            return;
        }

        const auto cacheMilliseconds = timer.restart();
        applyActiveTabItemsPreservingSelection(m_messageSelectionController->currentRow());
        const auto applyMilliseconds = timer.elapsed();
        if (cacheMilliseconds + applyMilliseconds >= 50)
        {
            qCWarning(logGuiMailbox).noquote()
                << "slow cached tab activation cacheMs" << cacheMilliseconds << "applyMs"
                << applyMilliseconds;
        }
        metrics.finish(QStringLiteral("loaded"), QStringLiteral("cache_ms=%1 apply_ms=%2")
                                                     .arg(cacheMilliseconds)
                                                     .arg(applyMilliseconds));
        // An Outbox refresh always asks the server, like a Mailbox refresh from the server.
        if (m_mailWorkspaceController->stateStale(*tab) ||
            (refreshRemote &&
             (tabKind(*tab) == TabKind::Mailbox || tabKind(*tab) == TabKind::Outbox)))
        {
            const auto mode = refreshRemote && tabKind(*tab) == TabKind::Mailbox
                                  ? javelin::app::MessageListRefreshMode::RefreshFromServer
                                  : javelin::app::MessageListRefreshMode::Materialize;
            static_cast<void>(m_mailWorkspaceController->refresh(*tab, mode));
        }
    }

    void MainWindow::refreshActiveTabFromServer()
    {
        if (!m_activeTabIndex.has_value() || *m_activeTabIndex < 0 ||
            static_cast<std::size_t>(*m_activeTabIndex) >= m_tabs.size())
        {
            return;
        }

        refreshTabFromServer(static_cast<std::size_t>(*m_activeTabIndex));
    }

    void MainWindow::refreshTabFromServer(const std::size_t tabIndex)
    {
        if (tabIndex >= m_tabs.size())
        {
            return;
        }

        auto& tab = m_tabs[tabIndex];
        if (m_mailWorkspaceController->refresh(
                tab, javelin::app::MessageListRefreshMode::RefreshFromServer))
            return;

        if (m_contactsTabController->refresh(&tab))
            return;
        static_cast<void>(m_calendarTabController->refresh(&tab));
    }

    void MainWindow::activateMailboxSelection(const bool refreshRemote)
    {
        javelin::app::PerformanceSpan metrics{
            QStringLiteral("gui"), QStringLiteral("mailbox_navigation"),
            QStringLiteral("refresh_remote=%1").arg(refreshRemote)};
        QElapsedTimer timer;
        timer.start();
        const auto accountId = currentAccountId(*m_mailboxView);
        if (accountId.has_value() && currentIsOutbox(*m_mailboxView))
        {
            openOrActivateOutboxTab(*accountId, refreshRemote);
            metrics.finish(QStringLiteral("outbox"));
            return;
        }
        const auto mailboxId = currentMailboxId(*m_mailboxView);
        if (!accountId.has_value() || !mailboxId.has_value())
        {
            metrics.finish(QStringLiteral("no_selection"));
            return;
        }

        m_messageNavigationPort.cancel();

        const auto currentIndex = m_mailboxView->currentIndex();
        activateMailboxInHomeTab(
            *accountId, *mailboxId,
            currentIndex.data(javelin::gui::mailboxes::MailboxTreeModel::MailboxNameRole)
                .toString(),
            currentMailboxRole(*m_mailboxView), refreshRemote);
        metrics.finish(QStringLiteral("completed"),
                       QStringLiteral("elapsed_ms=%1").arg(timer.elapsed()));
    }

    void
    MainWindow::markTabsStaleForAccount(const std::string_view accountId,
                                        const std::optional<std::string_view> refreshedMailboxId)
    {
        m_mailWorkspaceController->markTabsStaleForAccount(accountId, refreshedMailboxId);
    }

    void MainWindow::openMailboxSelectionInTab(const bool refreshRemote)
    {
        if (m_mailWorkspaceController->restoring())
        {
            m_mailWorkspaceController->whenRestored([this, refreshRemote]
                                                    { openMailboxSelectionInTab(refreshRemote); });
            return;
        }
        const auto accountId = currentAccountId(*m_mailboxView);
        if (accountId.has_value() && currentIsOutbox(*m_mailboxView))
        {
            openOrActivateOutboxTab(*accountId, refreshRemote);
            return;
        }
        const auto mailboxId = currentMailboxId(*m_mailboxView);
        if (!accountId.has_value() || !mailboxId.has_value())
        {
            return;
        }

        const auto currentIndex = m_mailboxView->currentIndex();
        const auto title =
            currentIndex.data(javelin::gui::mailboxes::MailboxTreeModel::MailboxNameRole)
                .toString();
        const auto role = currentMailboxRole(*m_mailboxView);
        const auto index =
            m_mailWorkspaceController->openMailbox(*accountId, *mailboxId, title, role, 1);
        updateTabBar();
        activateTab(index, refreshRemote);
    }

    void MainWindow::openComposeForRequest(javelin::jmap::submission::OpenComposeRequest request)
    {
        m_composeTabController->open(std::move(request));
    }

    void MainWindow::restoreDraft(const QString& accountId, const QString& draftEmailId,
                                  const QString& composeSessionId)
    {
        openComposeForRequest({
            .accountId = accountId.toStdString(),
            .mode = javelin::jmap::submission::ComposeMode::EditDraft,
            .referenceEmailId = std::nullopt,
            .draftEmailId = draftEmailId.toStdString(),
            .initialTo = {},
            .useExistingWorkingCopy = true,
            .composeSessionId = composeSessionId.toStdString(),
        });
    }

    bool MainWindow::closeComposeTab(const int index)
    {
        const auto input = m_composeTabController->closeInput(index);
        if (!input.has_value())
            return false;

        switch (planComposeTabClose(*input))
        {
        case ComposeTabClosePlan::BlockWhileBusy:
            m_statusBar->showMessage(
                i18n("Wait for the current compose operation to finish first."), 5000);
            return false;
        case ComposeTabClosePlan::CloseImmediately:
            return m_composeTabController->closeImmediately(index);
        case ComposeTabClosePlan::DiscardWorkingCopyAndClose:
            // The tab closes once the daemon has discarded the working copy.
            m_composeTabController->discardAndClose(index);
            return false;
        case ComposeTabClosePlan::ConfirmKeepSavedDraft:
        {
            QMessageBox messageBox{this};
            messageBox.setWindowTitle(i18n("Close Draft"));
            messageBox.setText(
                i18n("This message is already saved in Drafts. Close the tab and keep it there?"));
            messageBox.setInformativeText(m_composeTabController->confirmationDetails(index));
            QAbstractButton* keepDraftButton =
                messageBox.addButton(i18n("Keep Draft"), QMessageBox::AcceptRole);
            messageBox.addButton(QMessageBox::Cancel);
            messageBox.exec();
            if (messageBox.clickedButton() != keepDraftButton)
                return false;
            m_composeTabController->discardAndClose(index);
            return false;
        }
        case ComposeTabClosePlan::ConfirmSaveOrDiscard:
        {
            QMessageBox messageBox{this};
            messageBox.setWindowTitle(i18n("Save Changes?"));
            messageBox.setText(i18n("Save changes to this draft before closing?"));
            messageBox.setInformativeText(m_composeTabController->confirmationDetails(index));
            QAbstractButton* saveButton =
                messageBox.addButton(i18nc("@action:button", "Save"), QMessageBox::AcceptRole);
            QAbstractButton* discardButton = messageBox.addButton(
                i18nc("@action:button", "Don't Save"), QMessageBox::DestructiveRole);
            messageBox.addButton(QMessageBox::Cancel);
            messageBox.exec();
            if (messageBox.clickedButton() == saveButton)
            {
                m_composeTabController->saveDraftAndClose(index);
                return false;
            }
            if (messageBox.clickedButton() != discardButton)
                return false;
            m_composeTabController->discardAndClose(index);
            return false;
        }
        }
        return false;
    }

    void MainWindow::showSearchDialog()
    {
        const auto preferredAccountId = preferredMailAccountId();
        if (!preferredAccountId.has_value())
        {
            m_statusBar->showMessage(i18n("Select an account before searching."), 5000);
            return;
        }

        const auto* tab = activeTab();
        const auto* search = tab == nullptr ? nullptr : std::get_if<SearchTabState>(&tab->content);
        const bool editsExistingSearch =
            search != nullptr && search->session != nullptr && m_activeTabIndex.has_value();
        const auto* editedSession = editsExistingSearch ? search->session : nullptr;

        std::vector<javelin::gui::search::SearchAccountChoice> accounts;
        accounts.reserve(m_mailAccountNames.size());
        for (const auto& [accountId, name] : m_mailAccountNames)
        {
            const auto configuredName =
                m_settings.accountForCachedId(QString::fromStdString(accountId)).displayName;
            accounts.push_back({
                .accountId = accountId,
                .label = !configuredName.isEmpty() ? configuredName
                         : name.empty()            ? i18n("Unnamed account")
                                                   : QString::fromStdString(name),
            });
        }

        javelin::gui::search::SearchDialog dialog{
            {
                .accounts = std::move(accounts),
                .selectedAccountId =
                    editsExistingSearch ? search->session->accountId() : *preferredAccountId,
                .criteria = editsExistingSearch ? search->session->criteria()
                                                : javelin::jmap::search::EmailSearchCriteria{},
                .editsExistingSearch = editsExistingSearch,
            },
            this};
        if (dialog.exec() != QDialog::Accepted)
            return;

        auto criteria = dialog.criteria();
        auto accountId = dialog.accountId();
        if (javelin::jmap::search::isEmpty(criteria) || accountId.empty())
            return;

        // The dialog is modal, but notification routing can still change the active tab while it
        // is open. Only replace the search that was edited.
        const auto* currentTab = activeTab();
        const auto* currentSearch =
            currentTab == nullptr ? nullptr : std::get_if<SearchTabState>(&currentTab->content);
        const bool replacesActiveSearch =
            editsExistingSearch && !dialog.opensNewTab() && currentSearch != nullptr &&
            currentSearch->session == editedSession && m_activeTabIndex.has_value();
        if (!replacesActiveSearch)
        {
            openOrActivateSearchTab(std::move(accountId), std::move(criteria), true);
            return;
        }

        const int oldIndex = *m_activeTabIndex;
        const int newIndex =
            m_mailWorkspaceController->openSearch(std::move(accountId), std::move(criteria));
        if (newIndex != oldIndex)
        {
            const auto replacementIndex =
                activeTabIndexAfterClose(m_tabs.size(), newIndex, oldIndex);
            closeTab(oldIndex);
            if (replacementIndex.has_value() &&
                static_cast<std::size_t>(*replacementIndex) < m_tabs.size())
            {
                updateTabBar();
                activateTab(*replacementIndex, true);
            }
            return;
        }

        updateTabBar();
        activateTab(newIndex, true);
    }

    void MainWindow::showSortMenu()
    {
        QMenu menu{this};
        // RFC 8621 §1.3.1: the account lists the Email/query sort properties it supports.
        std::optional<std::vector<std::string>> sortOptions;
        if (const auto accountId = activeAccountId(); accountId.has_value())
        {
            const auto accountResult = m_accountReader.findById(*accountId);
            if (const auto* account =
                    std::get_if<std::optional<javelin::jmap::cache::CachedAccount>>(&accountResult);
                account != nullptr && account->has_value())
            {
                sortOptions = (*account)->emailQuerySortOptions;
            }
        }
        const auto addPropertyAction =
            [this, &menu, &sortOptions](const QString& label,
                                        const javelin::jmap::query::EmailListSortProperty property)
        {
            auto* action = menu.addAction(label);
            action->setCheckable(true);
            action->setChecked(m_emailListSort.property == property);
            action->setEnabled(
                !sortOptions.has_value() ||
                property == javelin::jmap::query::EmailListSortProperty::ReceivedAt ||
                std::ranges::contains(*sortOptions, javelin::jmap::query::propertyName(property)));
            connect(action, &QAction::triggered, this,
                    [this, property]
                    {
                        setEmailListSort(javelin::jmap::query::EmailListSort{
                            .property = property,
                            .direction = m_emailListSort.direction,
                        });
                    });
        };

        addPropertyAction(i18n("Date received"),
                          javelin::jmap::query::EmailListSortProperty::ReceivedAt);
        addPropertyAction(i18n("Date sent"), javelin::jmap::query::EmailListSortProperty::SentAt);
        addPropertyAction(i18nc("@item message sort property", "From"),
                          javelin::jmap::query::EmailListSortProperty::From);
        addPropertyAction(i18nc("@item message sort property", "To"),
                          javelin::jmap::query::EmailListSortProperty::To);
        addPropertyAction(i18nc("@item message sort property", "Subject"),
                          javelin::jmap::query::EmailListSortProperty::Subject);
        addPropertyAction(i18nc("@item message sort property", "Size"),
                          javelin::jmap::query::EmailListSortProperty::Size);
        menu.addSeparator();

        const auto addDirectionAction =
            [this, &menu](const QString& label,
                          const javelin::jmap::query::EmailListSortDirection direction)
        {
            auto* action = menu.addAction(label);
            action->setCheckable(true);
            action->setChecked(m_emailListSort.direction == direction);
            connect(action, &QAction::triggered, this,
                    [this, direction]
                    {
                        setEmailListSort(javelin::jmap::query::EmailListSort{
                            .property = m_emailListSort.property,
                            .direction = direction,
                        });
                    });
        };

        addDirectionAction(i18nc("@item message sort direction", "Descending"),
                           javelin::jmap::query::EmailListSortDirection::Descending);
        addDirectionAction(i18nc("@item message sort direction", "Ascending"),
                           javelin::jmap::query::EmailListSortDirection::Ascending);

        menu.exec(m_messageSortButton->mapToGlobal(QPoint{0, m_messageSortButton->height()}));
    }

    void MainWindow::setEmailListSort(javelin::jmap::query::EmailListSort sort)
    {
        if (m_emailListSort.property == sort.property &&
            m_emailListSort.direction == sort.direction)
        {
            return;
        }

        m_mailWorkspaceController->setSort(std::move(sort));
        auto workspace = m_settings.workspaceSettings();
        auto persisted = deserializeMainWindowState(workspace.mainWindowState, m_emailListSort);
        persisted.emailListSort = m_emailListSort;
        workspace.mainWindowState = serializeMainWindowState(persisted);
        if (const auto error = m_settings.updateWorkspace(std::move(workspace)))
        {
            qWarning().noquote() << QStringLiteral("Could not save message-list sort:")
                                 << error->detail;
            m_statusBar->showMessage(i18n("Could not save the message-list sort."), 5000);
        }

        updateSortButton();
        loadActiveTabFromCache(true);
        updateMessageListHeader();
        m_statusBar->showMessage(i18n("Sorting by %1, %2.",
                                      sortPropertyLabel(m_emailListSort.property),
                                      sortDirectionLabel(m_emailListSort.direction)),
                                 5000);
    }

    void MainWindow::maybeLoadMoreMessages()
    {
        auto* tab = activeTab();
        if (tab == nullptr || m_messageView == nullptr || m_messageModel == nullptr)
            return;
        const auto* session = messageListSession(*tab);
        if (session == nullptr || !session->state().loadMoreError.isEmpty() ||
            !m_mailWorkspaceController->canLoadMore(*tab))
        {
            return;
        }

        const auto* scrollBar = m_messageView->verticalScrollBar();
        if (scrollBar == nullptr || m_messageModel->rowCount() == 0)
            return;
        if (javelin::gui::messages::shouldLoadMoreMessages(scrollBar->value(), scrollBar->maximum(),
                                                           scrollBar->pageStep(),
                                                           m_messageModel->rowCount()))
        {
            static_cast<void>(m_mailWorkspaceController->loadMore(*tab));
        }
    }

    void MainWindow::loadMoreMessages()
    {
        auto* tab = activeTab();
        if (tab == nullptr)
            return;
        static_cast<void>(m_mailWorkspaceController->loadMore(*tab));
    }

    bool MainWindow::refreshAccountActionAccounts()
    {
        m_accountActionAccounts.clear();
        m_mailAccountNames.clear();
        const auto accountsResult = m_accountReader.listAll();
        const auto* accounts =
            std::get_if<std::vector<javelin::jmap::cache::CachedAccount>>(&accountsResult);
        if (accounts == nullptr)
            return false;
        m_accountActionAccounts.reserve(accounts->size());
        for (const auto& account : *accounts)
        {
            m_accountActionAccounts.push_back({
                .accountId = account.accountId,
                .isReadOnly = account.isReadOnly,
                .isPrimary = account.isPrimary,
                .hasMailCapability = account.hasMailCapability,
                .hasSubmissionCapability = account.hasSubmissionCapability,
            });
            if (account.hasMailCapability)
                m_mailAccountNames.emplace_back(account.accountId, account.name);
        }
        return true;
    }

    void MainWindow::reloadAccounts()
    {
        refreshAccountActionAccounts();
        m_mailboxModel->refresh();
        m_mailboxView->expandAll();
        if (m_contactsAction != nullptr)
            updateActiveContextUi();
    }

    void MainWindow::syncFavouriteMailboxes()
    {
        m_mailboxModel->setFavouriteMailboxes(javelin::gui::mailboxes::favouriteMailboxSet(
            m_settings.workspaceSettings().favouriteMailboxes));
    }

    void MainWindow::setMailboxFavourite(const QString& accountId, const QString& mailboxId,
                                         const bool favourite)
    {
        auto workspace = m_settings.workspaceSettings();
        workspace.favouriteMailboxes = javelin::gui::mailboxes::withFavouriteMailbox(
            std::move(workspace.favouriteMailboxes), accountId, mailboxId, favourite);
        if (const auto error = m_settings.updateWorkspace(std::move(workspace)))
        {
            m_statusBar->showMessage(i18n("Could not update favorite mailboxes: %1", error->detail),
                                     10000);
            return;
        }
        syncFavouriteMailboxes();
    }

    void MainWindow::refreshViewsFromCache()
    {
        m_mailboxModel->refresh();
        m_mailboxView->expandAll();
        loadActiveTabFromCache(true);
    }

    std::optional<std::string> MainWindow::junkMailboxIdFor(const std::string& accountId) const
    {
        if (m_mailboxModel == nullptr)
            return std::nullopt;
        const auto junkIndex = javelin::gui::mailboxes::findMailboxIndexForRole(
            *m_mailboxModel, QString::fromStdString(accountId), QStringLiteral("junk"));
        const auto id =
            junkIndex.data(javelin::gui::mailboxes::MailboxTreeModel::MailboxIdRole).toString();
        return id.isEmpty() ? std::nullopt : std::optional<std::string>{id.toStdString()};
    }

    void MainWindow::setMessageViewSelection(std::optional<std::string> accountId,
                                             std::optional<std::string> mailboxId,
                                             std::optional<std::string> emailId)
    {
        // A hidden reading pane must not load or download the selected message.
        if (!readingPaneVisible())
        {
            accountId.reset();
            mailboxId.reset();
            emailId.reset();
        }
        auto junkMailboxId =
            accountId.has_value() ? junkMailboxIdFor(*accountId) : std::optional<std::string>{};
        m_messageViewContainer->setSelection(m_messageViewReader, std::move(accountId),
                                             std::move(mailboxId), std::move(emailId),
                                             std::move(junkMailboxId));
    }

    bool MainWindow::readingPaneVisible() const
    {
        return readingPaneArrangement(m_readingPaneLayout).readerVisible;
    }

    void MainWindow::presentReadingPaneLayout()
    {
        const auto arrangement = readingPaneArrangement(m_readingPaneLayout);
        m_readerSplitter->setOrientation(arrangement.readerBesideList ? Qt::Horizontal
                                                                      : Qt::Vertical);
        m_messageViewContainer->setVisible(arrangement.readerVisible);
        if (arrangement.readerVisible)
        {
            const auto saved = m_readerSplitterStates.find(m_readingPaneLayout);
            if (saved == m_readerSplitterStates.end() ||
                !m_readerSplitter->restoreState(saved->second))
            {
                m_readerSplitter->setSizes(arrangement.readerBesideList ? QList<int>{420, 780}
                                                                        : QList<int>{280, 520});
            }
        }
        if (const auto action = m_readingPaneLayoutActions.find(m_readingPaneLayout);
            action != m_readingPaneLayoutActions.end())
            action->second->setChecked(true);
    }

    void MainWindow::rememberReaderSplitterState()
    {
        if (readingPaneVisible())
            m_readerSplitterStates.insert_or_assign(m_readingPaneLayout,
                                                    m_readerSplitter->saveState());
    }

    void MainWindow::setReadingPaneLayout(const ReadingPaneLayout layout)
    {
        if (layout == m_readingPaneLayout)
            return;
        rememberReaderSplitterState();
        m_readingPaneLayout = layout;
        presentReadingPaneLayout();
        refreshSelectionFromModels();
        updateActiveContextUi();
        savePersistentState();
    }

    MessageReaderServices MainWindow::messageReaderServices() const
    {
        return {
            .settings = m_settings,
            .translationService = m_translationService,
            .contactIdentityLookup = m_contactIdentityLookup,
            .messageViewReader = m_messageViewReader,
            .contentPort = m_messageContentPort,
            .mailEvents = m_mailEvents,
            .files = *m_messageFileController,
            .commands = *m_messageCommandController,
            .compose = *m_composeTabController,
        };
    }

    void MainWindow::openMessageReaderWindow(const QModelIndex& index)
    {
        const auto accountId = activeAccountId();
        const auto emailId = index.data(javelin::gui::messages::MessageListModel::EmailIdRole)
                                 .toString()
                                 .toStdString();
        if (!accountId.has_value() || emailId.empty())
            return;

        for (auto* window : findChildren<MessageReaderWindow*>(Qt::FindDirectChildrenOnly))
        {
            if (window->presents(*accountId, emailId))
            {
                window->raise();
                window->activateWindow();
                return;
            }
        }

        auto* window = new MessageReaderWindow(messageReaderServices(),
                                               {
                                                   .accountId = *accountId,
                                                   .mailboxId = activeMailboxId(),
                                                   .emailId = emailId,
                                                   .junkMailboxId = junkMailboxIdFor(*accountId),
                                               },
                                               this);
        window->resize(m_readerWindowSize.isValid() ? m_readerWindowSize : QSize{900, 720});
        connect(&window->reader(),
                &javelin::gui::messageview::MessageViewContainer::mailtoActivated, this,
                &MainWindow::openMailtoUri);
        connect(&window->content(), &MessageReaderContentBinding::operationFailed, this,
                [this](const javelin::jmap::OperationError& error) { presentError(error); });
        connect(window, &MessageReaderWindow::closing, this,
                [this](const QSize size) { m_readerWindowSize = size; });
        connect(window, &MessageReaderWindow::responseRequested, this,
                [this, window](const javelin::jmap::submission::ComposeMode mode)
                {
                    const auto& presentedAccountId = window->reader().accountId();
                    const auto& presentedEmailId = window->reader().emailId();
                    if (!presentedAccountId.has_value() || !presentedEmailId.has_value())
                        return;
                    composeResponse(*presentedAccountId, *presentedEmailId, mode);
                    raise();
                    activateWindow();
                });
        window->show();
        updateActiveContextUi();
    }

    void MainWindow::refreshSelectionFromModels()
    {
        if (activeTabIsCompose())
        {
            m_mailActionController->update();
            return;
        }

        const auto accountId = activeAccountId();
        const auto mailboxId = activeMailboxId();
        m_quickFilterController->syncContinuitySelection(
            m_messageSelectionController->currentEmailId(),
            m_messageSelectionController->currentThreadId());
        auto selectedSummaries = m_messageSelectionController->selectedMessageSummaries();
        if (selectedSummaries.size() > 1 && readingPaneVisible())
        {
            m_messageViewContainer->setMultipleSelection(accountId, mailboxId,
                                                         std::move(selectedSummaries));
            m_messageSelectionController->syncTabSelection(activeTab());
            updateEmptyStates();
            updateMessageListHeader();
            m_mailActionController->update();
            return;
        }

        if (const auto* route = m_messageNavigationController->activeRoute(activeTab()))
        {
            setMessageViewSelection(route->accountId, route->mailboxId, route->emailId);
            updateEmptyStates();
            updateMessageListHeader();
            m_mailActionController->update();
            return;
        }

        const auto emailId = m_messageSelectionController->currentEmailId();
        setMessageViewSelection(accountId, mailboxId, emailId);
        m_messageSelectionController->syncTabSelection(activeTab());
        updateEmptyStates();
        updateMessageListHeader();
        m_mailActionController->update();
    }

    void MainWindow::restoreMailboxTreeHighlight()
    {
        const auto highlight = std::exchange(m_mailboxTreeHighlightBeforeReset, std::nullopt);
        if (!highlight.has_value() || m_mailboxView->currentIndex().isValid())
            return;

        // A reset only re-presents the same selection, so it must not activate the mailbox again.
        QModelIndex index;
        if (highlight->row == MailboxTreeHighlight::Row::Outbox)
        {
            index = javelin::gui::mailboxes::findOutboxIndex(*m_mailboxModel, highlight->accountId);
        }
        else if (highlight->row == MailboxTreeHighlight::Row::FavouriteShortcut &&
                 highlight->mailboxId.has_value())
        {
            index = javelin::gui::mailboxes::findFavouriteShortcutIndex(
                *m_mailboxModel, highlight->accountId, *highlight->mailboxId);
        }
        if (!index.isValid())
        {
            index = javelin::gui::mailboxes::findMailboxIndexForSelection(
                *m_mailboxModel, highlight->accountId, highlight->mailboxId);
        }
        if (!index.isValid())
            return;
        QSignalBlocker blocker{m_mailboxView->selectionModel()};
        m_mailboxView->setCurrentIndex(index);
    }

    void MainWindow::selectPendingInitialMailbox()
    {
        if (!m_pendingInitialMailboxAccountId.has_value())
            return;

        // The restored home tab, once recreated, supersedes the initial Inbox selection.
        if (m_mailWorkspaceController->restoring())
        {
            m_mailWorkspaceController->whenRestored([this] { selectPendingInitialMailbox(); });
            return;
        }

        if (hasHomeMailboxTab() || currentMailboxId(*m_mailboxView).has_value())
        {
            m_pendingInitialMailboxAccountId.reset();
            return;
        }

        const auto index = javelin::gui::mailboxes::findMailboxIndexForRole(
            *m_mailboxModel, QString::fromStdString(*m_pendingInitialMailboxAccountId),
            QStringLiteral("inbox"));
        if (!index.isValid())
            return;

        m_pendingInitialMailboxAccountId.reset();
        m_mailboxView->setCurrentIndex(index);
        m_mailboxView->scrollTo(index);
    }

    void MainWindow::updateEmptyStates()
    {
        std::optional<javelin::app::MailAccountStatus> accountStatus;
        if (const auto accountId = activeAccountId(); accountId.has_value())
        {
            if (const auto found = m_accountStatuses.find(*accountId);
                found != m_accountStatuses.end())
            {
                accountStatus = found->second;
            }
        }
        m_messageEmptyStateAction = m_messageListTabPresenter->showEmptyState(
            activeTab(), static_cast<std::size_t>(m_messageModel->rowCount()), accountStatus);
    }

    void MainWindow::activateMessageListEmptyAction()
    {
        using javelin::gui::messages::MessageListEmptyAction;
        switch (m_messageEmptyStateAction)
        {
        case MessageListEmptyAction::None:
            return;
        case MessageListEmptyAction::ClearFilters:
            m_quickFilterController->clear();
            return;
        case MessageListEmptyAction::SearchServer:
            if (auto* tab = activeTab(); tab != nullptr)
                static_cast<void>(m_mailWorkspaceController->promoteSearch(*tab));
            return;
        case MessageListEmptyAction::EditSearch:
            showSearchDialog();
            return;
        case MessageListEmptyAction::Retry:
            refreshActiveTabFromServer();
            return;
        case MessageListEmptyAction::SignInAgain:
            if (const auto accountId = activeAccountId(); accountId.has_value())
            {
                m_authenticationPromptCoordinator->signInAgainForAccount(
                    QString::fromStdString(*accountId));
            }
            return;
        }
    }

    void MainWindow::updateMessageListHeader()
    {
        m_messageListTabPresenter->showHeader(activeTab());
    }

    void MainWindow::updateSortButton()
    {
        if (m_messageSortButton == nullptr)
        {
            return;
        }

        const auto description =
            i18n("Sort messages: %1, %2", sortPropertyLabel(m_emailListSort.property),
                 sortDirectionLabel(m_emailListSort.direction));
        m_messageSortButton->setAccessibleName(description);
        m_messageSortButton->setToolTip(description);
    }

    bool MainWindow::eventFilter(QObject* watched, QEvent* event)
    {
        if (event->type() == QEvent::KeyRelease || event->type() == QEvent::InputMethod ||
            event->type() == QEvent::FocusIn || event->type() == QEvent::FocusOut ||
            event->type() == QEvent::MouseButtonRelease)
        {
            QTimer::singleShot(0, this, &MainWindow::updateUndoRedoActions);
        }

        if (watched == m_tabBar && event->type() == QEvent::MouseButtonRelease)
        {
            const auto* mouseEvent = static_cast<QMouseEvent*>(event);
            if (mouseEvent->button() == Qt::MiddleButton)
            {
                const int index = m_tabBar->tabAt(mouseEvent->position().toPoint());
                if (index >= 0)
                {
                    closeTab(index);
                    return true;
                }
            }
        }

        if (m_messageView != nullptr && watched == m_messageView->viewport() &&
            event->type() == QEvent::MouseButtonPress)
        {
            const auto* mouseEvent = static_cast<QMouseEvent*>(event);
            if (mouseEvent->button() == Qt::RightButton)
            {
                const QModelIndex index = m_messageView->indexAt(mouseEvent->position().toPoint());
                if (index.isValid() && m_messageView->selectionModel()->isSelected(index))
                {
                    return true;
                }
            }
        }

        if (watched == m_messageView && event->type() == QEvent::KeyPress)
        {
            const auto* keyEvent = static_cast<QKeyEvent*>(event);
            const QModelIndex currentIndex = m_messageView->currentIndex();
            if (!currentIndex.isValid())
            {
                return KXmlGuiWindow::eventFilter(watched, event);
            }

            const bool controlOnly = keyEvent->modifiers() == Qt::ControlModifier;
            if (controlOnly && (keyEvent->key() == Qt::Key_Up || keyEvent->key() == Qt::Key_Down))
            {
                const int direction = keyEvent->key() == Qt::Key_Up ? -1 : 1;
                const int nextRow = currentIndex.row() + direction;
                if (nextRow < 0 || nextRow >= m_messageModel->rowCount())
                {
                    return true;
                }

                const QModelIndex nextIndex = m_messageModel->index(nextRow, 0);
                if (!nextIndex.isValid())
                {
                    return true;
                }

                m_messageView->selectionModel()->setCurrentIndex(
                    nextIndex, QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
                m_messageView->scrollTo(nextIndex);
                return true;
            }

            const auto threadId =
                currentIndex.data(javelin::gui::messages::MessageListModel::ThreadIdRole)
                    .toString();
            if (threadId.isEmpty())
            {
                return KXmlGuiWindow::eventFilter(watched, event);
            }

            if (keyEvent->key() == Qt::Key_Right)
            {
                if (setActiveThreadExpanded(threadId.toStdString(), true))
                {
                    return true;
                }
            }

            if (keyEvent->key() == Qt::Key_Left)
            {
                if (setActiveThreadExpanded(threadId.toStdString(), false))
                {
                    const auto summaryEmailId =
                        m_messageModel->summaryEmailIdForThread(threadId.toStdString());
                    if (summaryEmailId.has_value())
                    {
                        m_messageSelectionController->restoreSelection(
                            activeAccountId(), activeMailboxId(),
                            std::optional<std::string>{threadId.toStdString()}, summaryEmailId);
                    }
                    return true;
                }
            }
        }

        return KXmlGuiWindow::eventFilter(watched, event);
    }

    void MainWindow::openDeveloperOptions()
    {
        if (m_developerOptionsDialog == nullptr)
        {
            m_developerOptionsDialog = new javelin::gui::developer::DeveloperOptionsDialog(
                m_developerDiagnosticsPort, m_developerMaintenancePort, this);
            m_developerOptionsDialog->setAttribute(Qt::WA_DeleteOnClose);
            connect(m_developerOptionsDialog, &QObject::destroyed, this,
                    [this] { m_developerOptionsDialog = nullptr; });
        }
        m_developerOptionsDialog->show();
        m_developerOptionsDialog->raise();
        m_developerOptionsDialog->activateWindow();
    }

    void MainWindow::openPreferences()
    {
        openPreferencesForConnection({});
    }

    void MainWindow::configureEmailContextMenu()
    {
        EmailContextMenuEditorDialog dialog{m_settings, *actionCollection(), this};
        dialog.exec();
    }

    void MainWindow::configureCalendarEventContextMenu()
    {
        javelin::gui::calendar::CalendarEventContextMenuEditorDialog dialog{
            m_settings, *actionCollection(), this};
        dialog.exec();
    }

    void MainWindow::openPreferencesForConnection(const QString& connectionId)
    {
        javelin::gui::settings::PreferencesDialog dialog{m_settings,
                                                         m_accountCommandPort,
                                                         m_mailCommandPort,
                                                         m_onboardingPort,
                                                         m_translationService,
                                                         m_accountReader,
                                                         m_mailboxReader,
                                                         m_developerDiagnosticsPort,
                                                         m_developerMaintenancePort,
                                                         this};
        connect(&dialog, &javelin::gui::settings::PreferencesDialog::accountAdded, this,
                [this](const javelin::gui::settings::ConnectionSettings& settings)
                { m_accountRefreshController->refreshConnection(settings); });
        connect(&dialog, &javelin::gui::settings::PreferencesDialog::accountReauthenticated, this,
                [this](const javelin::gui::settings::ConnectionSettings& settings)
                { m_accountRefreshController->refreshConnection(settings); });
        if (!connectionId.isEmpty())
            dialog.selectConfiguredAccount(connectionId);
        const bool accepted = dialog.exec() == QDialog::Accepted;
        // Apply followed by Cancel can also remove accounts.
        closeTabsOfRemovedAccounts(dialog.committedRemovedAccountIds());
        m_mailboxModel->refresh();
        if (accepted)
        {
            // Standalone reader windows are children too, so this reaches every reader.
            for (auto* reader : findChildren<javelin::gui::messageview::MessageViewContainer*>())
            {
                reader->appearanceSettingsChanged();
                reader->translationSettingsChanged();
            }
            m_statusBar->showMessage(i18n("Saved preferences."), 3000);
            const auto accountId = preferredMailAccountId();
            if (accountId.has_value())
            {
                refreshAccountFromServer(*accountId);
            }
        }
    }

    void MainWindow::refreshFromServer()
    {
        if (toolbarContextForActiveTab() == ToolbarContext::Contacts)
        {
            m_contactsTabController->invoke(activeTab(), ContactsTabCommand::Refresh);
            return;
        }
        if (toolbarContextForActiveTab() == ToolbarContext::Calendar)
        {
            m_calendarTabController->invoke(activeTab(), CalendarTabCommand::Refresh);
            return;
        }
        if (activeTabIsSearch())
        {
            refreshActiveTabFromServer();
            return;
        }

        const auto accountId = preferredMailAccountId();
        if (!accountId.has_value())
        {
            presentUserInterventionError(i18n("Select an account to refresh."));
            return;
        }
        refreshAccountFromServer(*accountId);
    }

    void MainWindow::refreshAccountFromServer(std::string accountId)
    {
        m_accountRefreshController->refreshAccount(std::move(accountId));
    }

    void MainWindow::findConversationsWithSender(const QModelIndex& index)
    {
        const auto accountId = activeAccountId();
        const auto senderEmail =
            index.data(javelin::gui::messages::MessageListModel::SenderEmailRole)
                .toString()
                .trimmed();
        if (!accountId.has_value() || senderEmail.isEmpty())
        {
            m_statusBar->showMessage(i18n("No sender address is available."), 5000);
            return;
        }

        openOrActivateSearchTab(
            *accountId,
            javelin::jmap::search::EmailSearchCriteria{.with = senderEmail.toStdString()}, true);
    }

    void MainWindow::showMailboxContextMenu(const QPoint& position)
    {
        const QModelIndex index = m_mailboxView->indexAt(position);
        if (!index.isValid())
        {
            return;
        }

        const auto accountId =
            index.data(javelin::gui::mailboxes::MailboxTreeModel::AccountIdRole).toString();
        const auto mailboxId =
            index.data(javelin::gui::mailboxes::MailboxTreeModel::MailboxIdRole).toString();
        if (accountId.isEmpty())
        {
            return;
        }
        if (index.data(javelin::gui::mailboxes::MailboxTreeModel::MailboxPendingCreateRole)
                .toBool() ||
            index.data(javelin::gui::mailboxes::MailboxTreeModel::OutboxRole).toBool())
            return;

        m_mailboxView->setCurrentIndex(index);

        QMenu menu{this};
        if (mailboxId.isEmpty())
        {
            auto* newMailboxAction = menu.addAction(QIcon::fromTheme(QStringLiteral("folder-new")),
                                                    i18n("New Mailbox…"));
            const auto accountResult = m_accountReader.findById(accountId.toStdString());
            const auto* account =
                std::get_if<std::optional<javelin::jmap::cache::CachedAccount>>(&accountResult);
            const bool canCreate = account != nullptr && account->has_value() &&
                                   !(*account)->isReadOnly && (*account)->hasMailCapability &&
                                   (*account)->mayCreateTopLevelMailbox;
            newMailboxAction->setEnabled(canCreate);
            if (!canCreate)
            {
                newMailboxAction->setToolTip(i18n(
                    "The server does not allow creating top-level mailboxes in this account."));
            }
            connect(newMailboxAction, &QAction::triggered, this,
                    [this, accountId]
                    {
                        bool accepted = false;
                        auto name =
                            QInputDialog::getText(this, i18n("New Mailbox"), i18n("Mailbox name:"),
                                                  QLineEdit::Normal, {}, &accepted)
                                .trimmed();
                        if (!accepted || name.isEmpty())
                            return;
                        auto task = m_mailCommandPort.createMailbox(accountId.toStdString(),
                                                                    name.toStdString());
                        QCoro::connect(
                            std::move(task), this,
                            [this](javelin::jmap::MailboxCreateResult result)
                            {
                                if (const auto* error =
                                        std::get_if<javelin::jmap::OperationError>(&result))
                                {
                                    presentError(*error);
                                    return;
                                }
                                const auto& created =
                                    std::get<javelin::jmap::MailboxCreateChange>(result);
                                m_statusBar->showMessage(i18n("Mailbox “%1” created.",
                                                              QString::fromStdString(created.name)),
                                                         3000);
                            });
                    });
            menu.addSeparator();
            auto* refreshAccountAction = menu.addAction(i18n("Refresh Account"));
            connect(refreshAccountAction, &QAction::triggered, this,
                    [this, account = accountId.toStdString()]
                    { refreshAccountFromServer(account); });
            auto* exportAccountAction = menu.addAction(
                QIcon::fromTheme(QStringLiteral("document-export")), i18n("Export Account…"));
            connect(exportAccountAction, &QAction::triggered, this, [this, accountId]
                    { m_mailExportController->exportAccount(accountId.toStdString()); });
            auto* importMessagesAction = menu.addAction(
                QIcon::fromTheme(QStringLiteral("document-import")), i18n("Import Messages…"));
            importMessagesAction->setEnabled(account != nullptr && account->has_value() &&
                                             !(*account)->isReadOnly &&
                                             (*account)->hasMailCapability);
            connect(importMessagesAction, &QAction::triggered, this, [this, accountId]
                    { m_mailImportController->importMessages(accountId.toStdString()); });
            auto* importTreeAction = menu.addAction(
                QIcon::fromTheme(QStringLiteral("document-import")), i18n("Import Folder Tree…"));
            bool canImportTree = importMessagesAction->isEnabled() && account != nullptr &&
                                 account->has_value() && (*account)->mayCreateTopLevelMailbox;
            if (!canImportTree && importMessagesAction->isEnabled())
            {
                const auto mailboxResult = m_mailboxReader.listMailboxTree(accountId.toStdString());
                if (const auto* mailboxes =
                        std::get_if<std::vector<javelin::jmap::cache::MailboxTreeItem>>(
                            &mailboxResult))
                {
                    canImportTree = std::ranges::any_of(*mailboxes,
                                                        [](const auto& mailbox)
                                                        {
                                                            return !mailbox.pendingCreate &&
                                                                   mailbox.myRights.mayAddItems &&
                                                                   mailbox.myRights.mayCreateChild;
                                                        });
                }
            }
            importTreeAction->setEnabled(canImportTree);
            connect(importTreeAction, &QAction::triggered, this, [this, accountId]
                    { m_mailImportController->importFolderTree(accountId.toStdString()); });
            menu.exec(m_mailboxView->viewport()->mapToGlobal(position));
            return;
        }
        const auto mailboxResult = m_mailboxReader.listMailboxTree(accountId.toStdString());
        if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&mailboxResult))
        {
            m_statusBar->showMessage(error->message, 10000);
            return;
        }
        const auto& currentMailboxes =
            std::get<std::vector<javelin::jmap::cache::MailboxTreeItem>>(mailboxResult);
        const auto currentMailbox = std::ranges::find(currentMailboxes, mailboxId.toStdString(),
                                                      &javelin::jmap::cache::MailboxTreeItem::id);
        if (currentMailbox == currentMailboxes.end())
        {
            m_statusBar->showMessage(i18n("The mailbox is no longer available."), 5000);
            return;
        }
        const bool subscribed = currentMailbox->isSubscribed;

        auto* openAsTabAction = menu.addAction(i18n("Open as Tab"));
        connect(openAsTabAction, &QAction::triggered, this,
                [this] { openMailboxSelectionInTab(true); });
        const bool favourite =
            index.data(javelin::gui::mailboxes::MailboxTreeModel::MailboxFavouriteRole).toBool();
        auto* favouriteAction =
            favourite ? menu.addAction(QIcon::fromTheme(QStringLiteral("non-starred-symbolic")),
                                       i18n("Remove from Favorites"))
                      : menu.addAction(QIcon::fromTheme(QStringLiteral("starred-symbolic")),
                                       i18n("Add to Favorites"));
        connect(favouriteAction, &QAction::triggered, this, [this, accountId, mailboxId, favourite]
                { setMailboxFavourite(accountId, mailboxId, !favourite); });
        auto* visibilityAction = menu.addAction(subscribed ? i18n("Hide") : i18n("Show"));
        connect(
            visibilityAction, &QAction::triggered, this,
            [this, accountId, mailboxId, subscribed]
            {
                auto task = m_mailCommandPort.setMailboxSubscribed(
                    accountId.toStdString(), mailboxId.toStdString(), !subscribed);
                QCoro::connect(
                    std::move(task), this,
                    [this, accountId, mailboxId,
                     subscribed](javelin::jmap::MailboxSubscriptionChangeResult result)
                    {
                        if (const auto* error = std::get_if<javelin::jmap::OperationError>(&result))
                        {
                            presentError(*error);
                            return;
                        }
                        if (subscribed)
                        {
                            const auto& snapshot = m_settings.snapshot();
                            javelin::protocol::SettingsUpdate update;
                            update.syncedMailboxSelections = withoutMailboxSelection(
                                snapshot.syncedMailboxSelections, accountId, mailboxId);
                            update.notificationMailboxSelections = withoutMailboxSelection(
                                snapshot.notificationMailboxSelections, accountId, mailboxId);
                            if (const auto error =
                                    m_settings.update(snapshot.revision, std::move(update)))
                            {
                                m_statusBar->showMessage(
                                    i18n("Mailbox hidden, but its local background settings could "
                                         "not be updated: %1",
                                         error->detail),
                                    10000);
                                return;
                            }
                        }
                        m_statusBar->showMessage(
                            subscribed ? i18n("Mailbox hidden.") : i18n("Mailbox shown."), 3000);
                    });
            });
        menu.addSeparator();
        auto* exportMailboxAction = menu.addAction(
            QIcon::fromTheme(QStringLiteral("document-export")), i18n("Export Mailbox…"));
        connect(exportMailboxAction, &QAction::triggered, this,
                [this, accountId, mailboxId]
                {
                    m_mailExportController->exportMailbox(accountId.toStdString(),
                                                          mailboxId.toStdString());
                });
        auto* importMailboxAction = menu.addAction(
            QIcon::fromTheme(QStringLiteral("document-import")), i18n("Import Into This Mailbox…"));
        importMailboxAction->setEnabled(currentMailbox->myRights.mayAddItems);
        connect(importMailboxAction, &QAction::triggered, this,
                [this, accountId, mailboxId]
                {
                    m_mailImportController->importMessages(accountId.toStdString(),
                                                           mailboxId.toStdString());
                });
        auto* importTreeAction = menu.addAction(QIcon::fromTheme(QStringLiteral("document-import")),
                                                i18n("Import Folder Tree Under This Mailbox…"));
        importTreeAction->setEnabled(currentMailbox->myRights.mayAddItems &&
                                     currentMailbox->myRights.mayCreateChild);
        connect(importTreeAction, &QAction::triggered, this,
                [this, accountId, mailboxId]
                {
                    m_mailImportController->importFolderTree(accountId.toStdString(),
                                                             mailboxId.toStdString());
                });
        auto* propertiesAction = menu.addAction(i18n("Properties…"));
        connect(
            propertiesAction, &QAction::triggered, this,
            [this, accountId, mailboxId]
            {
                const auto result = m_mailboxReader.listMailboxTree(accountId.toStdString());
                if (const auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&result))
                {
                    m_statusBar->showMessage(error->message, 10000);
                    return;
                }

                const auto& mailboxes =
                    std::get<std::vector<javelin::jmap::cache::MailboxTreeItem>>(result);
                const auto mailbox = std::ranges::find(mailboxes, mailboxId.toStdString(),
                                                       &javelin::jmap::cache::MailboxTreeItem::id);
                if (mailbox == mailboxes.cend())
                {
                    m_statusBar->showMessage(i18n("The mailbox is no longer available."), 5000);
                    return;
                }

                auto accountName = m_settings.accountForCachedId(accountId).displayName;
                if (accountName.isEmpty())
                {
                    const auto accountResult = m_accountReader.findById(accountId.toStdString());
                    if (const auto* account =
                            std::get_if<std::optional<javelin::jmap::cache::CachedAccount>>(
                                &accountResult);
                        account != nullptr && account->has_value())
                        accountName = QString::fromStdString((*account)->name);
                }
                if (accountName.isEmpty())
                    accountName = i18n("Unnamed account");

                QString parentName;
                if (mailbox->parentId.has_value())
                {
                    const auto parentMailbox = std::ranges::find(
                        mailboxes, *mailbox->parentId, &javelin::jmap::cache::MailboxTreeItem::id);
                    parentName = parentMailbox == mailboxes.cend()
                                     ? i18n("Unavailable")
                                     : QString::fromStdString(parentMailbox->name);
                }

                const bool availableOffline =
                    m_settings.syncedMailboxIds(accountId).contains(mailboxId);
                const bool notificationsEnabled =
                    m_settings.notificationMailboxIds(accountId).contains(mailboxId);
                javelin::gui::mailboxes::MailboxPropertiesDialog dialog{
                    std::move(accountName), std::move(parentName), *mailbox,
                    availableOffline,       notificationsEnabled,  this};
                dialog.exec();
                if (!dialog.deleteRequested())
                    return;

                auto task = m_mailCommandPort.destroyMailbox(accountId.toStdString(),
                                                             mailboxId.toStdString());
                QCoro::connect(
                    std::move(task), this,
                    [this, accountId, mailboxId](javelin::jmap::MailboxDestroyResult destroyResult)
                    {
                        if (const auto* error =
                                std::get_if<javelin::jmap::OperationError>(&destroyResult))
                        {
                            presentError(*error);
                            return;
                        }

                        const auto& snapshot = m_settings.snapshot();
                        javelin::protocol::SettingsUpdate update;
                        update.syncedMailboxSelections = withoutMailboxSelection(
                            snapshot.syncedMailboxSelections, accountId, mailboxId);
                        update.notificationMailboxSelections = withoutMailboxSelection(
                            snapshot.notificationMailboxSelections, accountId, mailboxId);
                        auto workspace = snapshot.workspace;
                        workspace.favouriteMailboxes =
                            javelin::gui::mailboxes::withFavouriteMailbox(
                                std::move(workspace.favouriteMailboxes), accountId, mailboxId,
                                false);
                        if (workspace != snapshot.workspace)
                            update.workspace = std::move(workspace);
                        if (const auto error =
                                m_settings.update(snapshot.revision, std::move(update)))
                        {
                            m_statusBar->showMessage(
                                i18n("Mailbox deleted, but its local background settings could not "
                                     "be updated: %1",
                                     error->detail),
                                10000);
                            return;
                        }
                        m_statusBar->showMessage(i18n("Mailbox deleted."), 3000);
                    });
            });
        menu.exec(m_mailboxView->viewport()->mapToGlobal(position));
    }

    void MainWindow::refreshMessageListPreservingSelection()
    {
        m_messageSelectionController->syncTabSelection(activeTab());

        QSignalBlocker blocker{m_messageView->selectionModel()};
        loadActiveTabFromCache(true, false);
    }

    void MainWindow::viewSelectedMessageSource()
    {
        const auto accountId = activeAccountId();
        const auto emailId = m_messageSelectionController->currentEmailId();
        if (!accountId.has_value() || !emailId.has_value())
        {
            m_statusBar->showMessage(i18n("Select a message to view its source."), 3000);
            return;
        }

        m_messageFileController->viewMessageSource(*accountId, *emailId);
    }

    void MainWindow::restorePersistentState()
    {
        QCoro::connect(restorePersistentStateAsync(), this, [] {});
    }

    void MainWindow::whenWorkspaceRestored(std::function<void()> action)
    {
        m_mailWorkspaceController->whenRestored(std::move(action));
    }

    QCoro::Task<> MainWindow::restorePersistentStateAsync()
    {
        auto state = deserializeMainWindowState(m_settings.workspaceSettings().mainWindowState,
                                                m_emailListSort);
        if (!state.geometry.isEmpty())
            restoreGeometry(state.geometry);
        if (!state.navigationSplitterState.isEmpty())
            m_navigationSplitter->restoreState(state.navigationSplitterState);
        m_readerSplitterStates = std::move(state.readerSplitterStates);
        m_readerWindowSize = state.readerWindowSize;
        m_readingPaneLayout = state.readingPaneLayout;
        presentReadingPaneLayout();
        updateActiveContextUi();

        m_mailWorkspaceController->setSort(state.emailListSort);
        updateSortButton();
        m_mailWorkspaceController->prepareRestore(state.tabs.size());

        // Fetch everything restored tabs need from the daemon first, so the tabs themselves are
        // recreated synchronously and in their persisted order.
        const QPointer<MainWindow> self{this};
        std::vector<std::optional<javelin::jmap::submission::DraftSnapshot>> workingCopies(
            state.tabs.size());
        bool restoresCalendar = false;
        for (std::size_t index = 0; index < state.tabs.size(); ++index)
        {
            if (const auto* compose = std::get_if<PersistedComposeTab>(&state.tabs[index]))
            {
                workingCopies[index] = co_await m_composeTabController->loadRestoredWorkingCopy(
                    compose->composeSessionId);
                if (!self)
                    co_return;
            }
            else if (std::holds_alternative<PersistedCalendarTab>(state.tabs[index]))
            {
                restoresCalendar = true;
            }
        }
        if (restoresCalendar)
        {
            co_await m_calendarTabController->ensureAccountsLoaded();
            if (!self)
                co_return;
        }

        std::vector<std::optional<int>> restoredTabIndices;
        restoredTabIndices.reserve(state.tabs.size());
        for (std::size_t tabIndex = 0; tabIndex < state.tabs.size(); ++tabIndex)
        {
            const auto tabCountBeforeRestore = m_tabs.size();
            std::visit(
                [this, &workingCopy = workingCopies[tabIndex]](auto& persisted)
                {
                    using Persisted = std::decay_t<decltype(persisted)>;
                    if constexpr (std::is_same_v<Persisted, PersistedMailboxTab>)
                        restoreMailboxTab(persisted);
                    else if constexpr (std::is_same_v<Persisted, PersistedSearchTab>)
                        restoreSearchTab(std::move(persisted));
                    else if constexpr (std::is_same_v<Persisted, PersistedOutboxTab>)
                        restoreOutboxTab(persisted);
                    else if constexpr (std::is_same_v<Persisted, PersistedComposeTab>)
                    {
                        if (workingCopy.has_value())
                            restoreComposeTab(persisted, std::move(*workingCopy));
                    }
                    else if constexpr (std::is_same_v<Persisted, PersistedContactsTab>)
                        restoreContactsTab(persisted);
                    else if constexpr (std::is_same_v<Persisted, PersistedCalendarTab>)
                        m_calendarTabController->open(persisted.position);
                },
                state.tabs[tabIndex]);
            restoredTabIndices.push_back(
                m_tabs.size() > tabCountBeforeRestore
                    ? std::optional<int>{static_cast<int>(tabCountBeforeRestore)}
                    : std::nullopt);
        }

        if (m_tabs.empty())
        {
            // Nothing was restored, so the first mailbox opens as an ordinary activation, ahead of
            // the actions that waited for the restore.
            m_mailWorkspaceController->finishRestore([this] { activateFirstMailbox(); });
            co_return;
        }

        m_mailWorkspaceController->setActiveIndex(
            resolveRestoredActiveTabIndex(state.activeTabIndex, restoredTabIndices).value_or(0));
        updateTabBar();
        activateTab(*m_activeTabIndex, false);
        m_mailWorkspaceController->finishRestore();
    }

    void MainWindow::activateFirstMailbox()
    {
        for (int rootRow = 0; rootRow < m_mailboxModel->rowCount(); ++rootRow)
        {
            const auto rootIndex = m_mailboxModel->index(rootRow, 0);
            // Favourite shortcuts are a convenience view; start in the first account.
            if (!rootIndex.isValid() || m_mailboxModel->rowCount(rootIndex) <= 0 ||
                rootIndex.data(javelin::gui::mailboxes::MailboxTreeModel::AccountIdRole)
                    .toString()
                    .isEmpty())
            {
                continue;
            }

            const auto mailboxIndex = m_mailboxModel->index(0, 0, rootIndex);
            if (!mailboxIndex.isValid() ||
                mailboxIndex.data(javelin::gui::mailboxes::MailboxTreeModel::OutboxRole).toBool())
            {
                continue;
            }

            m_mailboxView->setCurrentIndex(mailboxIndex);
            activateMailboxSelection(true);
            break;
        }
    }

    void MainWindow::restoreMailboxTab(const PersistedMailboxTab& tab)
    {
        auto plan = planMailboxTabRestore(tab);
        const auto index = m_mailWorkspaceController->restoreMailbox({
            .accountId = std::move(plan.accountId),
            .mailboxId = std::move(plan.mailboxId),
            .title = std::move(plan.title),
            .role = std::move(plan.mailboxRole),
            .sort = m_emailListSort,
            .restored = std::move(plan.restored),
        });
        tabSelection(m_tabs[static_cast<std::size_t>(index)]) = std::move(plan.selection);
    }

    void MainWindow::restoreSearchTab(PersistedSearchTab tab)
    {
        auto plan = planSearchTabRestore(std::move(tab));
        const auto index = m_mailWorkspaceController->restoreSearch({
            .accountId = std::move(plan.accountId),
            .criteria = std::move(plan.criteria),
            .sort = m_emailListSort,
            .restored = std::move(plan.restored),
        });
        tabSelection(m_tabs[static_cast<std::size_t>(index)]) = std::move(plan.selection);
    }

    void MainWindow::restoreOutboxTab(const PersistedOutboxTab& tab)
    {
        const auto index = m_mailWorkspaceController->restoreOutbox({
            .accountId = tab.accountId,
            .title = tab.common.title.isEmpty() ? i18nc("@title:tab", "Outbox") : tab.common.title,
        });
        tabSelection(m_tabs[static_cast<std::size_t>(index)]) = {
            .threadId = tab.common.selection.threadId,
            .emailId = tab.common.selection.emailId,
            .selectedEmailIds = {},
        };
    }

    void MainWindow::restoreComposeTab(const PersistedComposeTab& tab,
                                       javelin::jmap::submission::DraftSnapshot snapshot)
    {
        m_composeTabController->restore(tab, std::move(snapshot));
    }

    void MainWindow::restoreContactsTab(const PersistedContactsTab& tab)
    {
        static_cast<void>(m_contactsTabController->restore(tab));
    }

    void MainWindow::savePersistentState() const
    {
        // Saving before the restore finishes would drop the tabs that are not recreated yet.
        if (m_mailWorkspaceController->restoring())
            return;
        auto readerSplitterStates = m_readerSplitterStates;
        if (readingPaneVisible())
            readerSplitterStates.insert_or_assign(m_readingPaneLayout,
                                                  m_readerSplitter->saveState());
        auto readerWindowSize = m_readerWindowSize;
        if (const auto openWindows = findChildren<MessageReaderWindow*>(Qt::FindDirectChildrenOnly);
            !openWindows.isEmpty())
            readerWindowSize = openWindows.back()->size();
        PersistedMainWindowState state{
            .geometry = saveGeometry(),
            .navigationSplitterState = m_navigationSplitter->saveState(),
            .readingPaneLayout = m_readingPaneLayout,
            .readerSplitterStates = std::move(readerSplitterStates),
            .readerWindowSize = readerWindowSize,
            .activeTabIndex = m_activeTabIndex.value_or(0),
            .emailListSort = m_emailListSort,
            .tabs = {},
        };
        state.tabs.reserve(m_tabs.size());
        for (const auto& tab : m_tabs)
            state.tabs.push_back(persistTab(tab));
        auto workspace = m_settings.workspaceSettings();
        workspace.mainWindowState = serializeMainWindowState(state);
        if (const auto error = m_settings.updateWorkspace(std::move(workspace)))
            qWarning().noquote() << QStringLiteral("Could not save the main-window state:")
                                 << error->detail;
    }

    void MainWindow::closeEvent(QCloseEvent* event)
    {
        savePersistentState();
        KXmlGuiWindow::closeEvent(event);
    }

} // namespace javelin::gui::shell
