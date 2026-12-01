#include "gui/shell/MessageReaderBinding.h"

#include "app/MailApplicationEventsPorts.h"
#include "gui/messageview/MessageViewContainer.h"
#include "gui/shell/ComposeTabController.h"
#include "gui/shell/MessageCommandController.h"
#include "gui/shell/MessageContentController.h"
#include "gui/shell/MessageFileController.h"

#include <KLocalizedString>

#include <algorithm>
#include <optional>
#include <string>

namespace javelin::gui::shell
{
    using javelin::gui::messageview::MessageViewContainer;

    MessageReaderContentBinding::MessageReaderContentBinding(
        MessageViewContainer& reader, javelin::jmap::cache::MessageViewReader& messageViewReader,
        javelin::app::MessageContentPort& contentPort,
        javelin::app::MailApplicationEventsPort& mailEvents, QObject* parent)
        : QObject(parent), m_reader(reader), m_messageViewReader(messageViewReader),
          m_contentController(new MessageContentController(contentPort, this))
    {
        connect(&m_reader, &MessageViewContainer::contentRequired, m_contentController,
                [this](const QString& accountId, const QString& emailId)
                { m_contentController->request(accountId.toStdString(), emailId.toStdString()); });
        connect(m_contentController, &MessageContentController::contentUnavailable, this,
                [this](const javelin::jmap::MessageContentUnavailable& unavailable)
                {
                    if (!presents(unavailable.accountId, unavailable.emailId))
                        return;
                    const auto message =
                        i18n("%1 Refreshing the current view…", unavailable.message);
                    m_reader.setErrorState(message);
                    Q_EMIT contentUnavailable(message);
                });
        connect(m_contentController, &MessageContentController::operationFailed, this,
                [this](const javelin::jmap::OperationError& error)
                {
                    m_reader.setErrorState(error.message);
                    Q_EMIT operationFailed(error);
                });
        connect(m_contentController, &MessageContentController::contentRefreshed, this,
                [this](const javelin::jmap::MessageContentRefreshSummary& summary)
                {
                    if (!presents(summary.accountId, summary.emailId))
                        return;
                    m_reader.refresh(m_messageViewReader);
                    Q_EMIT contentRefreshed(summary);
                });
        connect(&mailEvents, &javelin::app::MailApplicationEventsPort::cacheInvalidated, this,
                &MessageReaderContentBinding::applyCacheInvalidation);
    }

    bool MessageReaderContentBinding::presents(const std::string& accountId,
                                               const std::string& emailId) const
    {
        return m_reader.accountId() == std::optional<std::string>{accountId} &&
               m_reader.emailId() == std::optional<std::string>{emailId};
    }

    void MessageReaderContentBinding::applyCacheInvalidation(
        const javelin::app::MailCacheInvalidation& invalidation)
    {
        const auto& change = invalidation.change;
        const auto& emailId = m_reader.emailId();
        if (!emailId.has_value() || change.messageContentEmailIds.isEmpty() ||
            m_reader.accountId() != std::optional<std::string>{change.accountId.toStdString()})
            return;
        const auto presentedEmailId = QString::fromStdString(*emailId);
        if (!std::ranges::contains(change.messageContentEmailIds, presentedEmailId))
            return;
        m_reader.refresh(m_messageViewReader);
        Q_EMIT contentChanged();
    }

    void connectMessageReaderCommands(MessageViewContainer& reader, MessageFileController& files,
                                      MessageCommandController& commands,
                                      ComposeTabController& compose)
    {
        QObject::connect(
            &reader, &MessageViewContainer::saveAttachmentRequested, &files,
            [&files](const QString& accountId, const QString& emailId, const QString& partId)
            {
                files.saveAttachment(accountId.toStdString(), emailId.toStdString(),
                                     partId.toStdString());
            });
        QObject::connect(
            &reader, &MessageViewContainer::saveAllAttachmentsRequested, &files,
            [&files](const QString& accountId, const QString& emailId)
            { files.saveAllAttachments(accountId.toStdString(), emailId.toStdString()); });
        QObject::connect(
            &reader, &MessageViewContainer::openAttachmentRequested, &files,
            [&files](const QString& accountId, const QString& emailId, const QString& partId)
            {
                files.openAttachment(accountId.toStdString(), emailId.toStdString(),
                                     partId.toStdString());
            });
        QObject::connect(
            &reader, &MessageViewContainer::openAttachmentWithRequested, &files,
            [&files](const QString& accountId, const QString& emailId, const QString& partId)
            {
                files.openAttachmentWith(accountId.toStdString(), emailId.toStdString(),
                                         partId.toStdString());
            });
        QObject::connect(&reader, &MessageViewContainer::dragAttachmentRequested, &files,
                         &MessageFileController::dragAttachment);
        QObject::connect(&reader, &MessageViewContainer::viewSourceRequested, &files,
                         [&reader, &files]
                         {
                             const auto& accountId = reader.accountId();
                             const auto& emailId = reader.emailId();
                             if (accountId.has_value() && emailId.has_value())
                                 files.viewMessageSource(*accountId, *emailId);
                         });
        QObject::connect(
            &reader, &MessageViewContainer::notJunkRequested, &commands,
            [&commands](const QString& accountId, const QString& mailboxId, const QString& emailId)
            {
                commands.setEmailJunk(accountId.toStdString(),
                                      mailboxId.isEmpty()
                                          ? std::optional<std::string>{std::nullopt}
                                          : std::optional<std::string>{mailboxId.toStdString()},
                                      emailId.toStdString(), false);
            });
        QObject::connect(
            &reader, &MessageViewContainer::cancelScheduledSendRequested, &compose,
            [&compose](const QString& accountId, const QString& submissionId)
            { compose.cancelScheduledSend(accountId.toStdString(), submissionId.toStdString()); });
    }
} // namespace javelin::gui::shell
