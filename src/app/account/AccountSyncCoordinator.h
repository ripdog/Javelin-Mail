#pragma once

#include "app/AccountConnectionSettings.h"
#include "app/MailApplicationTypes.h"
#include "app/MailQueryRefreshPort.h"
#include "app/StateChangePolicy.h"
#include "app/account/EndpointRetryGate.h"
#include "jmap/api/JmapMethodTransport.h"
#include "jmap/api/MethodCaller.h"
#include "jmap/api/Session.h"
#include "jmap/cache/AccountRepository.h"
#include "jmap/cache/MailboxReadRepository.h"
#include "jmap/sync/EventSourceLongPoll.h"
#include "jmap/sync/LongPollWorker.h"
#include "jmap/sync/WebSocketPushChannel.h"
#include "storage/sqlite/DatabaseConnection.h"

#include <QCoroTask>

#include <QElapsedTimer>
#include <QObject>
#include <QStringList>
#include <QTimer>

#include <chrono>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <ranges>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <variant>
#include <vector>

class QNetworkAccessManager;

namespace javelin::app
{
    class WorkScheduler;

    class AccountSyncCoordinator final : public QObject,
                                         public javelin::jmap::sync::StateChangeConsumer
    {
        Q_OBJECT

      public:
        enum class Status
        {
            Disconnected,
            Connecting,
            Connected,
            AuthenticationPaused,
        };
        Q_ENUM(Status)

        AccountSyncCoordinator(
            javelin::jmap::cache::DatabaseConnection& databaseConnection,
            javelin::jmap::api::JmapMethodTransport& methodTransport,
            QNetworkAccessManager& networkAccessManager,
            javelin::jmap::api::WebSocketFailureCooldowns& cooldowns,
            javelin::jmap::cache::AccountRepository& accountRepository,
            javelin::jmap::cache::MailboxReader& mailboxReader, WorkScheduler& workScheduler,
            MailQueryRefreshPort& mailQueryRefreshPort, EndpointRetryGate& endpointRetryGate,
            javelin::jmap::auth::AccessTokenRefreshHandler authenticationRefreshHandler = {},
            StateChangeRecoveryPolicy stateChangeRecoveryPolicy = {}, QObject* parent = nullptr);
        ~AccountSyncCoordinator() override;

        void applySettings(AccountConnectionSettings settings, std::string accountId,
                           std::vector<std::string> mailboxIds,
                           std::vector<std::string> notificationMailboxIds);
        [[nodiscard]] std::optional<javelin::jmap::cache::DatabaseError>
        requestNotificationBaseline(std::vector<std::string> mailboxIds);
        [[nodiscard]] std::optional<javelin::jmap::cache::DatabaseError>
        cancelNotificationBaseline();
        void stop();
        void pauseForAuthentication();
        void networkBecameUnavailable();
        void networkBecameReachable();
        [[nodiscard]] bool requestSynchronization();
        [[nodiscard]] bool requestMailboxSynchronization(std::string_view mailboxId);
        [[nodiscard]] Status status() const;

        [[nodiscard]] QCoro::Task<void>
        onStateChange(javelin::jmap::sync::StateChangeEvent event) override;
        [[nodiscard]] QCoro::Task<void>
        onCalendarAlert(javelin::jmap::sync::CalendarAlertEvent event) override;
        void onResumeToken(const javelin::jmap::sync::PushResumeToken& token) override;

      Q_SIGNALS:
        void statusChanged(javelin::app::AccountSyncCoordinator::Status status);
        void cacheCommitted(javelin::app::MailCacheChange change);
        void calendarStateChanged(const QString& ownerAccountId,
                                  const javelin::jmap::sync::AccountTypeStateMap& changedStates);
        void calendarAlertReceived(const QString& ownerAccountId, const QString& accountId,
                                   const QString& eventId, const QString& uid,
                                   const QString& recurrenceId, const QString& alertId);
        void contactStateChanged(const QString& ownerAccountId,
                                 const javelin::jmap::sync::AccountTypeStateMap& changedStates);
        void identityStateChanged(const QString& ownerAccountId,
                                  const javelin::jmap::sync::AccountTypeStateMap& changedStates);
        void notificationEventsCommitted(const QString& accountId);
        void operationFailed(const QString& operation, javelin::jmap::OperationError error);
        void operationSucceeded();
        void stateChangeCatchUpRequired();

      private:
        struct RunConfiguration
        {
            AccountConnectionSettings settings;
            std::string accountId;
            std::string remoteAccountId;
            std::vector<std::pair<std::string, std::string>> mailboxes;
            std::unordered_set<std::string> notificationMailboxIds;
            std::string apiUrl;
            javelin::jmap::api::CoreRequestLimits requestLimits;
            std::string eventSourceUrl;
            std::optional<javelin::jmap::api::WebSocketCapability> websocket;
            std::vector<std::string> groupwareAccountIds;
            bool calendarCapable = false;
            bool contactsCapable = false;
            bool identitiesCapable = false;
        };

        struct RunContext
        {
            std::size_t generation = 0;
            RunConfiguration configuration;
            javelin::jmap::sync::StateChangeCancellation cancellation;
            javelin::jmap::sync::QtStateChangeSleeper sleeper;
            std::unique_ptr<javelin::jmap::sync::StateChangeSource> source;
            std::unique_ptr<javelin::jmap::sync::StateChangeWorker> worker;
        };

        struct MailRefreshDemand
        {
            bool mailboxState = false;
            bool emailState = false;
            bool allMailboxes = false;
            std::vector<std::string> mailboxIds;

            [[nodiscard]] bool empty() const
            {
                return !mailboxState && !emailState && !allMailboxes && mailboxIds.empty();
            }

            void merge(const MailRefreshDemand& other)
            {
                mailboxState = mailboxState || other.mailboxState;
                emailState = emailState || other.emailState;
                allMailboxes = allMailboxes || other.allMailboxes;
                for (const auto& mailboxId : other.mailboxIds)
                {
                    if (std::ranges::find(mailboxIds, mailboxId) == mailboxIds.end())
                        mailboxIds.push_back(mailboxId);
                }
            }

            [[nodiscard]] static MailRefreshDemand full()
            {
                return {.mailboxState = true,
                        .emailState = true,
                        .allMailboxes = true,
                        .mailboxIds = {}};
            }
        };

        // A refreshed access token is being fetched after the state-change source was rejected.
        struct AuthenticationRecoveryInFlight
        {
        };
        // The source reconnects with this refreshed token; rejecting it too is reported, not
        // retried, so a server that refuses every token cannot loop through refreshes.
        struct AuthenticationRetryingRefreshedToken
        {
            std::string accessToken;
        };
        using AuthenticationRecovery = std::variant<std::monostate, AuthenticationRecoveryInFlight,
                                                    AuthenticationRetryingRefreshedToken>;

        [[nodiscard]] bool hasValidSettings() const;
        [[nodiscard]] bool isCurrentRun(const RunContext& runContext) const;
        [[nodiscard]] static javelin::jmap::api::ApiRequestContext
        requestContext(const RunConfiguration& configuration);
        void completeNotificationBaseline(
            const std::optional<std::vector<std::string>>& requestedMailboxIds);
        void handleMailDeltaFailure(const QString& operation,
                                    const javelin::jmap::OperationError& error,
                                    EndpointRetryGate::Lease& retryLease,
                                    bool notificationBaselineRequested);
        [[nodiscard]] std::optional<RunConfiguration> resolveConfiguration() const;
        [[nodiscard]] QCoro::Task<void> runLoop(std::shared_ptr<RunContext> runContext);
        [[nodiscard]] QCoro::Task<void> refreshWatchedMailbox(MailRefreshDemand demand,
                                                              EndpointRetryGate::Lease retryLease);
        [[nodiscard]] QCoro::Task<void>
        refreshWatchedMailboxOnce(std::shared_ptr<RunContext> runContext, MailRefreshDemand demand,
                                  EndpointRetryGate::Lease& retryLease);
        [[nodiscard]] QCoro::Task<std::optional<bool>>
        refreshMailboxStateOnce(std::shared_ptr<RunContext> runContext,
                                EndpointRetryGate::Lease& retryLease);
        void handleResumeWatchdogTimeout();
        void scheduleDebouncedRefresh(bool forceEmailRefresh = false,
                                      std::vector<std::string> mailboxIds = {});
        [[nodiscard]] bool scheduleDelayedMailboxRefresh(std::vector<std::string> mailboxIds,
                                                         std::chrono::milliseconds delay);
        void armRefreshTimer();
        void scheduleEndpointRetry(MailRefreshDemand demand, std::chrono::milliseconds retryAfter);
        void scheduleGroupwareStateProcessing();
        void scheduleNotificationBaselineRetry();
        void scheduleNotificationBaselineRefresh();
        void scheduleCatchUpRefresh();
        void processGroupwareStateChanges();
        [[nodiscard]] bool domainHasActiveMutation(std::string_view accountId,
                                                   std::string_view type) const;
        [[nodiscard]] bool stateChangeAlreadyApplied(std::string_view accountId,
                                                     std::string_view type,
                                                     std::string_view state) const;
        [[nodiscard]] bool pendingStateChangeAlreadyApplied(std::string_view type,
                                                            std::string_view state) const;
        [[nodiscard]] bool pendingStateChangesAlreadyApplied() const;
        void restartForCatchUp();
        void restart();
        void setStatus(Status status);
        void handleStateChangeStatus(javelin::jmap::sync::StateChangeConnectionStatus status);
        void handleStateChangeError(const QString& operation,
                                    const javelin::jmap::OperationError& error,
                                    std::size_t consecutiveTransientFailures);
        [[nodiscard]] QCoro::Task<void>
        recoverStateChangeAuthentication(QString operation, javelin::jmap::OperationError error,
                                         std::size_t generation, std::string accountId,
                                         std::string rejectedAccessToken);
        void publishOperationError(const QString& operation,
                                   const javelin::jmap::OperationError& error);
        void recordRefreshFailure(EndpointRetryGate::Lease& retryLease,
                                  const javelin::jmap::OperationError& error);
        void recordRefreshSuccess(EndpointRetryGate::Lease& retryLease);
        [[nodiscard]] static bool usesEndpointBackoff(const javelin::jmap::OperationError& error);

        javelin::jmap::cache::DatabaseConnection& m_databaseConnection;
        javelin::jmap::api::JmapMethodTransport& m_methodTransport;
        QNetworkAccessManager& m_networkAccessManager;
        javelin::jmap::api::WebSocketFailureCooldowns& m_transportCooldowns;
        javelin::jmap::cache::AccountRepository& m_accountRepository;
        javelin::jmap::cache::MailboxReader& m_mailboxReader;
        WorkScheduler& m_workScheduler;
        MailQueryRefreshPort& m_mailQueryRefreshPort;
        EndpointRetryGate& m_endpointRetryGate;
        javelin::jmap::auth::AccessTokenRefreshHandler m_authenticationRefreshHandler;
        StateChangeRecoveryPolicy m_stateChangeRecoveryPolicy;
        std::optional<AccountConnectionSettings> m_settings;
        std::string m_accountId;
        std::vector<std::string> m_mailboxIds;
        std::shared_ptr<RunContext> m_runContext;
        std::optional<javelin::jmap::sync::PushResumeToken> m_pushResumeToken;
        std::vector<std::string> m_notificationMailboxIds;
        std::unordered_map<std::string, std::string> m_pendingStateChanges;
        javelin::jmap::sync::AccountTypeStateMap m_pendingCalendarStateChanges;
        javelin::jmap::sync::AccountTypeStateMap m_pendingContactStateChanges;
        javelin::jmap::sync::AccountTypeStateMap m_pendingIdentityStateChanges;
        std::size_t m_generation = 0;
        Status m_status = Status::Disconnected;
        bool m_shouldCatchUpRefreshOnReconnect = false;
        // Consecutive superseded mailbox refreshes, and whether new-mail notifications wait for
        // the replacement refresh to show the mail.
        std::size_t m_supersededMailboxRefreshRetries = 0;
        bool m_notificationDeliveryHeld = false;
        // Set while a refresh loop for that run generation is draining queued demand.
        std::optional<std::size_t> m_refreshInFlightGeneration;
        AuthenticationRecovery m_authenticationRecovery;
        MailRefreshDemand m_queuedRefreshDemand;
        MailRefreshDemand m_debouncedRefreshDemand;
        QElapsedTimer m_refreshClock;
        std::optional<qint64> m_pendingRefreshDeadlineMs;
        std::optional<qint64> m_endpointEligibleAtMs;
        QTimer m_refreshDebounceTimer;
        QTimer m_groupwareRetryTimer;
        QTimer m_notificationBaselineRetryTimer;
        QTimer m_resumeWatchdogTimer;
        QTimer m_resumeRecoveryTimer;
        std::optional<std::vector<std::string>> m_pendingNotificationBaselineMailboxIds;
        unsigned int m_notificationBaselineRetryAttempts = 0;
        qint64 m_lastResumeWatchdogTickMs = 0;
        bool m_networkReachable = true;
    };

} // namespace javelin::app
