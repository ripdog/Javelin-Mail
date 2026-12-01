#pragma once

#include "app/AccountConnectionSettings.h"
#include "app/AccountRefreshApplicationPorts.h"
#include "app/CalendarInvitationAccountSource.h"
#include "app/MailApplicationTypes.h"
#include "app/account/AccountSyncCoordinator.h"
#include "app/account/EndpointRetryGate.h"
#include "storage/sqlite/DatabaseConnection.h"

#include <QObject>

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

class QNetworkAccessManager;

namespace javelin::jmap
{
    class AccountBootstrapClient;
    class SessionRefreshClient;
} // namespace javelin::jmap

namespace javelin::jmap::api
{
    class JmapMethodTransport;
    class WebSocketFailureCooldowns;
} // namespace javelin::jmap::api

namespace javelin::jmap::cache
{
    class AccountRepository;
    class MailboxReader;
} // namespace javelin::jmap::cache

namespace javelin::app
{
    class ApplicationErrorCoordinator;
    class MailQueryRefreshPort;
    class WorkScheduler;

    struct AccountSyncConfiguration
    {
        AccountConnectionSettings settings;
        std::string accountId;
        std::vector<std::string> mailboxIds;
        std::vector<std::string> fullSyncMailboxIds;
        std::vector<std::string> notificationMailboxIds;

        friend bool operator==(const AccountSyncConfiguration&,
                               const AccountSyncConfiguration&) = default;
    };

    struct AccountSyncConfigurationView
    {
        const AccountSyncConfiguration& second;
    };

    class AccountRuntimeManager final : public QObject, public CalendarInvitationAccountSource
    {
        Q_OBJECT

      public:
        AccountRuntimeManager(javelin::jmap::cache::DatabaseConnection& databaseConnection,
                              javelin::jmap::SessionRefreshClient& sessionRefreshClient,
                              javelin::jmap::AccountBootstrapClient& accountBootstrapClient,
                              javelin::jmap::api::JmapMethodTransport& methodTransport,
                              QNetworkAccessManager& networkAccessManager,
                              javelin::jmap::api::WebSocketFailureCooldowns& cooldowns,
                              javelin::jmap::cache::AccountRepository& accountRepository,
                              javelin::jmap::cache::MailboxReader& mailboxReader,
                              ApplicationErrorCoordinator& errorCoordinator,
                              WorkScheduler& workScheduler, QObject* parent = nullptr);

        void applySettings(std::vector<AccountSyncConfiguration> configurations);
        void
        setAuthenticationRefreshHandler(javelin::jmap::auth::AccessTokenRefreshHandler handler);
        void setMailQueryRefreshPort(MailQueryRefreshPort& port);
        void networkBecameUnavailable();
        void networkBecameReachable();
        [[nodiscard]] bool isNetworkReachable() const;
        void setObservedMailboxIds(std::string accountId, std::vector<std::string> mailboxIds);
        [[nodiscard]] std::unordered_map<std::string, AccountSyncCoordinator::Status>
        accountStatuses() const;
        [[nodiscard]] std::optional<AccountConnectionSettings>
        connectionSettingsFor(std::string_view ownerAccountId) const override;
        [[nodiscard]] std::optional<AccountSyncConfigurationView>
        configurationFor(std::string_view accountId) const;
        [[nodiscard]] bool requestAccountSynchronization(std::string_view accountId);
        [[nodiscard]] bool requestMailboxSynchronization(std::string_view accountId,
                                                         std::string_view mailboxId);
        [[nodiscard]] std::vector<std::string> configuredAccountIds() const override;
        void refreshAccountConfiguration(std::string_view accountId);
        // Refetches the Session of the accounts served by apiUrl when a method response reports a
        // sessionState other than the cached Session's (RFC 8620 §3.4).
        void observeSessionState(const std::string& apiUrl, const std::string& sessionState);
        [[nodiscard]] QCoro::Task<javelin::jmap::LiveRefreshResult>
        bootstrapAccount(AccountBootstrapIntent intent);

      Q_SIGNALS:
        void accountStatusChanged(const QString& accountId,
                                  javelin::app::AccountSyncCoordinator::Status status);
        void sessionCapabilitiesChanged(const QString& ownerAccountId);
        void senderIdentityStateChanged(const QString& ownerAccountId);
        void cacheCommitted(javelin::app::MailCacheChange change);
        void contactStateChanged(const QString& ownerAccountId);
        void calendarStateChanged(const QString& ownerAccountId,
                                  const javelin::jmap::sync::AccountTypeStateMap& changedStates);
        void calendarAlertReceived(const QString& ownerAccountId, const QString& accountId,
                                   const QString& eventId, const QString& uid,
                                   const QString& recurrenceId, const QString& alertId);
        void notificationEventsCommitted(const QString& accountId);
        void accountConfigured(const QString& accountId);
        void accountRemoved(const QString& accountId);
        void networkUnavailable();
        void networkReachable();
        void sessionRefreshed(const QString& ownerAccountId);
        void stateChangeCatchUpRequired(const QString& ownerAccountId);
        void configurationSetChanged();

      private:
        void applyAccountConfiguration(const std::string& accountId);
        void scheduleNotificationBaselineRetry(const std::string& accountId);
        void refreshConfiguredSessions();
        // Returns false when the refetch was skipped because one is already in flight or the
        // network is unreachable.
        bool startSessionRefresh(const std::string& ownerAccountId,
                                 const AccountConnectionSettings& settings);
        void connectCoordinator(const std::string& accountId, AccountSyncCoordinator& coordinator);

        javelin::jmap::cache::DatabaseConnection& m_databaseConnection;
        javelin::jmap::SessionRefreshClient& m_sessionRefreshClient;
        javelin::jmap::AccountBootstrapClient& m_accountBootstrapClient;
        javelin::jmap::api::JmapMethodTransport& m_methodTransport;
        QNetworkAccessManager& m_networkAccessManager;
        javelin::jmap::api::WebSocketFailureCooldowns& m_transportCooldowns;
        javelin::jmap::cache::AccountRepository& m_accountRepository;
        javelin::jmap::cache::MailboxReader& m_mailboxReader;
        ApplicationErrorCoordinator& m_errorCoordinator;
        WorkScheduler& m_workScheduler;
        MailQueryRefreshPort* m_mailQueryRefreshPort = nullptr;
        EndpointRetryGate m_endpointRetryGate;
        javelin::jmap::auth::AccessTokenRefreshHandler m_authenticationRefreshHandler;
        std::unordered_map<std::string, std::unique_ptr<AccountSyncCoordinator>> m_coordinators;
        std::unordered_map<std::string, AccountSyncConfiguration> m_configurations;
        std::unordered_map<std::string, std::vector<std::string>> m_observedMailboxIds;
        std::unordered_map<std::string, unsigned int> m_notificationBaselineRetryAttempts;
        std::unordered_set<std::string> m_notificationBaselineRetriesPending;
        std::unordered_set<std::string> m_sessionRefreshesInFlight;
        struct KnownSessionState
        {
            std::string apiUrl;
            // The state of the stored Session resource.
            std::string fetchedState;
            // The last response sessionState a refetch was started for. A Session resource
            // that lags behind its method responses keeps reporting an older fetchedState, so
            // this stays across refetches to refetch only once per observed state.
            std::optional<std::string> observedState;
        };
        std::unordered_map<std::string, KnownSessionState> m_knownSessionStates;
        bool m_networkReachable = true;
    };

} // namespace javelin::app
