#pragma once

#include "app/MessageListSession.h"
#include "jmap/OperationError.h"

#include <QCoroTask>
#include <QString>

#include <cstdint>
#include <optional>
#include <string>

namespace javelin::app
{
    class MailApplicationEventsPort;

    // Asks the daemon to replace its cached scheduled sends with the server's.
    class ScheduledSendRefreshPort
    {
      public:
        virtual ~ScheduledSendRefreshPort() = default;

        [[nodiscard]] virtual QCoro::Task<std::optional<javelin::jmap::OperationError>>
        refreshScheduledSends(std::string accountId) = 0;
    };

    // The account's scheduled sends, earliest release first. The list is the cached pending
    // EmailSubmissions joined to their Emails, so a cancellation leaves it as soon as it is
    // projected.
    class OutboxSession final : public MessageListSession
    {
      public:
        OutboxSession(std::string accountId, QString title, QString databasePath,
                      ScheduledSendRefreshPort& refreshPort, MailApplicationEventsPort& events,
                      QObject* parent = nullptr);
        ~OutboxSession() override;

        [[nodiscard]] const std::string& accountId() const override;
        [[nodiscard]] QString title() const override;
        [[nodiscard]] const MessageListState& state() const override;
        void loadCachedState(bool forceReload = false) override;
        void refresh(MessageListRefreshMode mode = MessageListRefreshMode::Materialize) override;
        void markStale() override;
        // The Outbox is always ordered by release time.
        void setSort(javelin::jmap::query::EmailListSort sort) override;
        [[nodiscard]] bool canLoadMore() const override;
        [[nodiscard]] bool loadMore() override;
        void ensureThreadMaterialized(std::string threadId) override;

      private:
        void reloadCachedItems();

        std::string m_accountId;
        QString m_title;
        QString m_databasePath;
        ScheduledSendRefreshPort& m_refreshPort;
        MessageListState m_state;
        ProjectedReloadState m_reload = ProjectedReloadState::Idle;
        std::uint64_t m_refreshRequestId = 0;
    };
} // namespace javelin::app
