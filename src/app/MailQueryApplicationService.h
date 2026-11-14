#pragma once

#include "app/MailApplicationPorts.h"
#include "app/MailQueryRefreshPort.h"
#include "app/MessageListMaterializationPort.h"
#include "jmap/sync/MailboxInterestRegistry.h"
#include "storage/sqlite/DatabaseConnection.h"

#include <QFuture>
#include <QObject>
#include <QPointer>
#include <QPromise>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <variant>
#include <vector>

namespace javelin::jmap
{
    class MailQueryMaterializer;
}

namespace javelin::jmap::api
{
    class JmapMethodTransport;
}
namespace javelin::jmap::sync
{
    struct MailCommitEffects;
}

namespace javelin::jmap::cache
{
    class AccountRepository;
    class ContactReader;
    class MailTagReader;
    class MailboxFilterReader;
    class MailboxMessageReader;
    class MailboxStatisticsReader;
} // namespace javelin::jmap::cache

namespace javelin::jmap::sync
{
    struct MailboxRefreshTarget;
} // namespace javelin::jmap::sync

namespace javelin::app
{
    class AccountRuntimeManager;
    class ApplicationErrorCoordinator;
    class MailboxMaintenanceRegistry;
    class ThreadMaterializationCoordinator;
    class WorkScheduler;
    class MailQueryApplicationService;

    class MailboxObservation final
    {
      public:
        MailboxObservation() = default;
        ~MailboxObservation();

        MailboxObservation(const MailboxObservation&) = delete;
        MailboxObservation& operator=(const MailboxObservation&) = delete;
        MailboxObservation(MailboxObservation&& other) noexcept;
        MailboxObservation& operator=(MailboxObservation&& other) noexcept;

        void reset();
        [[nodiscard]] explicit operator bool() const;

      private:
        friend class MailQueryApplicationService;

        MailboxObservation(
            MailQueryApplicationService& service,
            javelin::jmap::sync::MailboxInterestRegistry::ObservationId observationId);

        QPointer<MailQueryApplicationService> m_service;
        javelin::jmap::sync::MailboxInterestRegistry::ObservationId m_observationId = 0;
    };

    class MailQueryApplicationService final : public QObject,
                                              public MessageListMaterializationPort,
                                              public MailCacheChangePublisher,
                                              public MailQueryRefreshPort
    {
        Q_OBJECT

      public:
        MailQueryApplicationService(
            javelin::jmap::cache::DatabaseConnection& databaseConnection,
            javelin::jmap::MailQueryMaterializer& queryMaterializer,
            javelin::jmap::api::JmapMethodTransport& methodTransport,
            javelin::jmap::cache::AccountRepository& accountRepository,
            javelin::jmap::cache::ContactReader& contactReader,
            javelin::jmap::cache::MailTagReader& mailTagReader,
            javelin::jmap::cache::MailboxStatisticsReader& mailboxStatisticsReader,
            javelin::jmap::cache::MailboxMessageReader& mailboxMessageReader,
            javelin::jmap::cache::MailboxFilterReader& mailboxFilterReader,
            AccountRuntimeManager& accountRuntime, ApplicationErrorCoordinator& errorCoordinator,
            WorkScheduler& workScheduler, MailboxMaintenanceRegistry& mailboxMaintenanceRegistry,
            QObject* parent = nullptr);

        void setThreadMaterializationCoordinator(ThreadMaterializationCoordinator* coordinator);
        [[nodiscard]] MailboxObservation observeMailbox(std::string accountId,
                                                        std::string mailboxId);
        [[nodiscard]] MailboxObservationLease
        beginMailboxObservation(std::string accountId, std::string mailboxId) override;
        [[nodiscard]] QCoro::Task<MailboxWindowResult>
        requestMailboxWindow(MailboxWindowIntent intent) override;
        [[nodiscard]] QCoro::Task<SearchWindowResult>
        requestSearchWindow(SearchWindowIntent intent) override;
        [[nodiscard]] QCoro::Task<std::vector<CanonicalMailboxRefreshOutcome>>
        refreshCanonicalMailboxes(std::string accountId,
                                  std::vector<std::string> mailboxIds) override;
        void ensureThread(ThreadMaterializationIntent intent) override;
        void retireSearchWindow(std::string accountId, std::string windowKey) override;
        void publishCacheChange(MailCacheChange change) override;
        void publishMailboxWindowCommitted(QString accountId, QString mailboxId, QString queryKey,
                                           std::size_t offset, std::size_t limit);
        void
        publishMailCommitEffectsCommitted(QString accountId,
                                          const javelin::jmap::sync::MailCommitEffects& effects);
        void publishThreadMaterializationCommitted(QString accountId, const QStringList& threadIds,
                                                   MailBackgroundEffects background = {});
        void
        publishThreadChildEmailsCommitted(QString accountId, const QStringList& threadIds,
                                          const javelin::jmap::sync::MailCommitEffects& effects);

      Q_SIGNALS:
        void cacheCommitted(javelin::app::MailCacheChange change);
        void threadMaterializationProgress(javelin::app::ThreadMaterializationProgress progress);

      private:
        friend class MailboxObservation;
        void releaseMailboxObservation(
            javelin::jmap::sync::MailboxInterestRegistry::ObservationId observationId);
        [[nodiscard]] bool beginSearchWindowRequest(const std::string& leaseKey);
        void finishSearchWindowRequest(const std::string& leaseKey);
        [[nodiscard]] bool searchWindowRetired(const std::string& leaseKey) const;
        void publishObservedMailboxIds(const std::string& accountId);

        struct QueryAdmissionSuperseded
        {
        };
        using AdmittedMailboxResult = std::variant<MailboxWindowSummary, QueryAdmissionSuperseded,
                                                   javelin::jmap::OperationError>;
        using AdmittedSearchResult = std::variant<SearchWindowSummary, QueryAdmissionSuperseded,
                                                  javelin::jmap::OperationError>;
        [[nodiscard]] QCoro::Task<AdmittedMailboxResult>
        requestMailboxWindowAdmitted(MailboxWindowIntent intent, std::uint64_t requiredSerial);
        [[nodiscard]] QCoro::Task<AdmittedMailboxResult>
        executeMailboxWindowNetwork(MailboxWindowIntent intent);
        struct CanonicalMailboxAdmission
        {
            std::string mailboxId;
            AdmittedMailboxResult result;
        };
        [[nodiscard]] QCoro::Task<std::vector<CanonicalMailboxAdmission>>
        executeCanonicalMailboxRefresh(
            std::string accountId, std::vector<javelin::jmap::sync::MailboxRefreshTarget> targets);
        [[nodiscard]] QCoro::Task<SearchWindowResult>
        requestSearchWindowAdmitted(SearchWindowIntent intent, std::string leaseKey);
        [[nodiscard]] QCoro::Task<AdmittedSearchResult>
        executeSearchWindowNetwork(SearchWindowIntent intent, std::string leaseKey);
        void completeMailboxAdmission(const std::string& key, std::uint64_t generation,
                                      AdmittedMailboxResult result);
        void completeSearchAdmission(const std::string& key, std::uint64_t generation,
                                     SearchWindowResult result);

        javelin::jmap::cache::DatabaseConnection& m_databaseConnection;
        javelin::jmap::MailQueryMaterializer& m_queryMaterializer;
        javelin::jmap::api::JmapMethodTransport& m_methodTransport;
        javelin::jmap::cache::AccountRepository& m_accountRepository;
        javelin::jmap::cache::ContactReader& m_contactReader;
        javelin::jmap::cache::MailTagReader& m_mailTagReader;
        javelin::jmap::cache::MailboxStatisticsReader& m_mailboxStatisticsReader;
        javelin::jmap::cache::MailboxMessageReader& m_mailboxMessageReader;
        javelin::jmap::cache::MailboxFilterReader& m_mailboxFilterReader;
        AccountRuntimeManager& m_accountRuntime;
        ApplicationErrorCoordinator& m_errorCoordinator;
        WorkScheduler& m_workScheduler;
        MailboxMaintenanceRegistry& m_mailboxMaintenanceRegistry;
        ThreadMaterializationCoordinator* m_threadMaterializationCoordinator = nullptr;
        struct SearchWindowRequestState
        {
            std::size_t activeRequests = 0;
            bool retired = false;
        };
        struct MailboxAdmissionState
        {
            std::uint64_t generation = 0;
            std::uint64_t dispatchSerial = 0;
            QFuture<AdmittedMailboxResult> future;
            std::shared_ptr<QPromise<AdmittedMailboxResult>> promise;
        };
        struct SearchAdmissionState
        {
            std::uint64_t generation = 0;
            QFuture<SearchWindowResult> future;
            std::shared_ptr<QPromise<SearchWindowResult>> promise;
        };
        std::unordered_map<std::string, SearchWindowRequestState> m_searchWindowRequests;
        std::unordered_map<std::string, MailboxAdmissionState> m_mailboxAdmissions;
        std::unordered_map<std::string, SearchAdmissionState> m_searchAdmissions;
        std::uint64_t m_admissionGeneration = 0;
        std::uint64_t m_mailboxRefreshSerial = 0;
        javelin::jmap::sync::MailboxInterestRegistry m_mailboxInterests;
    };

} // namespace javelin::app
