#include "gui/shell/MessageReaderWindow.h"

#include "gui/messageview/MessageReaderActions.h"
#include "gui/messageview/MessageViewContainer.h"
#include "gui/shell/MessageReaderBinding.h"

#include <KLocalizedString>
#include <KStandardAction>

#include <QAction>
#include <QCloseEvent>
#include <QEvent>
#include <QPalette>
#include <QStatusBar>
#include <QToolBar>

#include <utility>

namespace javelin::gui::shell
{
    using javelin::gui::messageview::MessageViewContainer;

    MessageReaderWindow::MessageReaderWindow(const MessageReaderServices& services,
                                             MessageReaderTarget target, QWidget* parent)
        : QMainWindow(parent)
    {
        setAttribute(Qt::WA_DeleteOnClose);
        setWindowTitle(i18nc("@title:window", "Message"));

        m_reader = new MessageViewContainer(services.settings, services.translationService,
                                            services.contactIdentityLookup, this);
        setCentralWidget(m_reader);
        m_content = new MessageReaderContentBinding(
            *m_reader, services.messageViewReader, services.contentPort, services.mailEvents, this);
        connectMessageReaderCommands(*m_reader, services.files, services.commands,
                                     services.compose);

        const auto actions = javelin::gui::messageview::createMessageReaderActions(*m_reader, this);
        for (auto* action : actions.all())
            addAction(action);
        actions.setEnabled(m_reader->readerActionsAvailable());
        connect(m_reader, &MessageViewContainer::readerActionsAvailabilityChanged, this,
                [actions](const bool available) { actions.setEnabled(available); });
        addAction(KStandardAction::close(this, &QWidget::close, this));

        m_responseActions = createMessageResponseActions(
            palette().color(QPalette::Active, QPalette::Text),
            [this](const javelin::jmap::submission::ComposeMode mode)
            { Q_EMIT responseRequested(mode); }, this);
        m_responseActions.setEnabled(false);
        auto* toolBar = addToolBar(i18nc("@title:window", "Message Actions"));
        toolBar->setObjectName(QStringLiteral("messageReaderToolBar"));
        toolBar->setMovable(false);
        toolBar->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
        for (auto* action : m_responseActions.all())
            toolBar->addAction(action);

        connect(m_reader, &MessageViewContainer::titleChanged, this,
                [this](const QString& title) { setWindowTitle(title); });
        connect(m_reader, &MessageViewContainer::hoveredLinkChanged, this,
                [this](const QString& url) { statusBar()->showMessage(url); });

        m_reader->setSelection(services.messageViewReader, std::move(target.accountId),
                               std::move(target.mailboxId), std::move(target.emailId),
                               std::move(target.junkMailboxId));
    }

    bool MessageReaderWindow::presents(const std::string_view accountId,
                                       const std::string_view emailId) const
    {
        return m_reader->accountId() == accountId && m_reader->emailId() == emailId;
    }

    MessageViewContainer& MessageReaderWindow::reader() const
    {
        return *m_reader;
    }

    MessageReaderContentBinding& MessageReaderWindow::content() const
    {
        return *m_content;
    }

    void MessageReaderWindow::setResponsesEnabled(const bool enabled)
    {
        m_responseActions.setEnabled(enabled);
    }

    void MessageReaderWindow::changeEvent(QEvent* event)
    {
        if (event->type() == QEvent::PaletteChange)
            m_responseActions.updateIcons(palette().color(QPalette::Active, QPalette::Text));
        QMainWindow::changeEvent(event);
    }

    void MessageReaderWindow::closeEvent(QCloseEvent* event)
    {
        Q_EMIT closing(size());
        QMainWindow::closeEvent(event);
    }
} // namespace javelin::gui::shell
