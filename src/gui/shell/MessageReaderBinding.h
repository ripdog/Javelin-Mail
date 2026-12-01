#pragma once

#include "jmap/MessageContentClient.h"
#include "jmap/OperationError.h"

#include <QObject>
#include <QString>

namespace javelin::app
{
    class MailApplicationEventsPort;
    class MessageContentPort;
    struct MailCacheInvalidation;
} // namespace javelin::app
namespace javelin::jmap::cache
{
    class MessageViewReader;
}
namespace javelin::gui::messageview
{
    class MessageViewContainer;
}

namespace javelin::gui::shell
{
    class ComposeTabController;
    class MessageCommandController;
    class MessageContentController;
    class MessageFileController;

    /// Keeps one reader's message content current, wherever the reader is hosted. Each reader
    /// owns its content requests, so readers never supersede each other's downloads, and results
    /// apply only while the reader still presents the message they were requested for.
    class MessageReaderContentBinding final : public QObject
    {
        Q_OBJECT

      public:
        MessageReaderContentBinding(javelin::gui::messageview::MessageViewContainer& reader,
                                    javelin::jmap::cache::MessageViewReader& messageViewReader,
                                    javelin::app::MessageContentPort& contentPort,
                                    javelin::app::MailApplicationEventsPort& mailEvents,
                                    QObject* parent = nullptr);

      Q_SIGNALS:
        /// Downloaded content for the presented message is now in the cache and on screen.
        void contentRefreshed(const javelin::jmap::MessageContentRefreshSummary& summary);
        /// Content the presented message needs arrived through a cache change.
        void contentChanged();
        void contentUnavailable(const QString& message);
        void operationFailed(const javelin::jmap::OperationError& error);

      private:
        [[nodiscard]] bool presents(const std::string& accountId, const std::string& emailId) const;
        void applyCacheInvalidation(const javelin::app::MailCacheInvalidation& invalidation);

        javelin::gui::messageview::MessageViewContainer& m_reader;
        javelin::jmap::cache::MessageViewReader& m_messageViewReader;
        MessageContentController* m_contentController = nullptr;
    };

    /// Routes the commands a reader raises about its own message (attachments, source, junk,
    /// scheduled send) to the shared controllers that carry them out.
    void connectMessageReaderCommands(javelin::gui::messageview::MessageViewContainer& reader,
                                      MessageFileController& files,
                                      MessageCommandController& commands,
                                      ComposeTabController& compose);
} // namespace javelin::gui::shell
