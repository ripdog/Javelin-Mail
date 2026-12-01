#pragma once

#include "gui/shell/MessageResponseActions.h"
#include "jmap/submission/ComposeTypes.h"

#include <QMainWindow>
#include <QSize>

#include <optional>
#include <string>
#include <string_view>

class QCloseEvent;
class QEvent;

namespace javelin::app
{
    class MailApplicationEventsPort;
    class MessageContentPort;
} // namespace javelin::app
namespace javelin::gui::settings
{
    class GuiSettings;
}
namespace javelin::gui::translation
{
    class TranslationService;
}
namespace javelin::jmap::cache
{
    class MessageViewReader;
}
namespace javelin::jmap::contacts
{
    class ContactIdentityLookup;
}
namespace javelin::gui::messageview
{
    class MessageViewContainer;
}

namespace javelin::gui::shell
{
    class ComposeTabController;
    class MessageCommandController;
    class MessageFileController;
    class MessageReaderContentBinding;

    /// Everything a message reader needs, wherever it is hosted.
    struct MessageReaderServices
    {
        javelin::gui::settings::GuiSettings& settings;
        javelin::gui::translation::TranslationService& translationService;
        javelin::jmap::contacts::ContactIdentityLookup& contactIdentityLookup;
        javelin::jmap::cache::MessageViewReader& messageViewReader;
        javelin::app::MessageContentPort& contentPort;
        javelin::app::MailApplicationEventsPort& mailEvents;
        MessageFileController& files;
        MessageCommandController& commands;
        ComposeTabController& compose;
    };

    /// The message a standalone reader presents.
    struct MessageReaderTarget
    {
        std::string accountId;
        std::optional<std::string> mailboxId;
        std::string emailId;
        std::optional<std::string> junkMailboxId;
    };

    /// A top-level window presenting one message with the same reader the main window embeds.
    class MessageReaderWindow final : public QMainWindow
    {
        Q_OBJECT

      public:
        MessageReaderWindow(const MessageReaderServices& services, MessageReaderTarget target,
                            QWidget* parent);

        [[nodiscard]] bool presents(std::string_view accountId, std::string_view emailId) const;
        [[nodiscard]] javelin::gui::messageview::MessageViewContainer& reader() const;
        [[nodiscard]] MessageReaderContentBinding& content() const;
        /// Whether the presented message's account can send the response.
        void setResponsesEnabled(bool enabled);

      Q_SIGNALS:
        void closing(QSize size);
        /// Reply, Reply All or Forward to the presented message.
        void responseRequested(javelin::jmap::submission::ComposeMode mode);

      private:
        void closeEvent(QCloseEvent* event) override;
        void changeEvent(QEvent* event) override;

        javelin::gui::messageview::MessageViewContainer* m_reader = nullptr;
        MessageReaderContentBinding* m_content = nullptr;
        MessageResponseActions m_responseActions;
    };
} // namespace javelin::gui::shell
