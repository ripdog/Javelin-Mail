#include "app/OutboxSession.h"

#include "app/MailApplicationEventsPorts.h"
#include "jmap/cache/MessageSummaryReadRepository.h"
#include "jmap/cache/ScheduledSendReadRepository.h"
#include "storage/sqlite/DatabaseConnection.h"

#include <QCoroTask>

#include <QFutureWatcher>
#include <QtConcurrentRun>

#include <utility>
#include <variant>
#include <vector>

namespace javelin::app
{
    namespace
    {
        using OutboxItemsResult = std::variant<std::vector<javelin::jmap::cache::MessageListItem>,
                                               javelin::jmap::cache::DatabaseError>;

        [[nodiscard]] OutboxItemsResult loadOutboxItems(const QString& databasePath,
                                                        const std::string& accountId)
        {
            const javelin::jmap::cache::ReadOnlyThreadConnectionFactory factory{
                {.connectionNamePrefix = QStringLiteral("javelin-outbox"),
                 .databasePath = databasePath}};
            auto connectionResult = factory.openForCurrentThread("outbox");
            if (const auto* error =
                    std::get_if<javelin::jmap::cache::DatabaseError>(&connectionResult))
                return *error;
            const auto connection = std::get<javelin::jmap::cache::ReadOnlyDatabaseConnection>(
                std::move(connectionResult));
            const javelin::jmap::cache::ScheduledSendReadRepository scheduledSends{
                javelin::jmap::cache::DatabaseReadView{connection}};
            auto emailIdsResult = scheduledSends.listScheduledEmailIds(accountId);
            if (const auto* error =
                    std::get_if<javelin::jmap::cache::DatabaseError>(&emailIdsResult))
                return *error;
            const auto& emailIds = std::get<std::vector<std::string>>(emailIdsResult);
            if (emailIds.empty())
                return std::vector<javelin::jmap::cache::MessageListItem>{};
            const javelin::jmap::cache::MessageSummaryReadRepository summaries{
                javelin::jmap::cache::DatabaseReadView{connection}};
            auto items = summaries.listMessagesByEmailIds(accountId, emailIds);
            if (auto* listed =
                    std::get_if<std::vector<javelin::jmap::cache::MessageListItem>>(&items))
            {
                // Each scheduled send is its own row; its thread's other messages are not queued.
                for (auto& item : *listed)
                {
                    item.mailboxThreadMessageCount.reset();
                    item.globalThreadMessageCount.reset();
                }
            }
            return items;
        }
    } // namespace

    OutboxSession::OutboxSession(std::string accountId, QString title, QString databasePath,
                                 ScheduledSendRefreshPort& refreshPort,
                                 MailApplicationEventsPort& events, QObject* parent)
        : MessageListSession(parent), m_accountId(std::move(accountId)), m_title(std::move(title)),
          m_databasePath(std::move(databasePath)), m_refreshPort(refreshPort)
    {
        connect(&events, &MailApplicationEventsPort::cacheInvalidated, this,
                [this](const MailCacheInvalidation& invalidation)
                {
                    const auto& change = invalidation.change;
                    if (change.accountId.toStdString() != m_accountId)
                        return;
                    // Scheduled sends change with Email rows: a send records its submission, and
                    // a cancellation moves its Email back to Drafts.
                    if (change.emailObjectsChanged || change.optimisticProjection ||
                        !change.mailboxIds.isEmpty() || !change.messageContentEmailIds.isEmpty())
                        reloadCachedItems();
                });
    }

    OutboxSession::~OutboxSession() = default;

    const std::string& OutboxSession::accountId() const
    {
        return m_accountId;
    }

    QString OutboxSession::title() const
    {
        return m_title;
    }

    const MessageListState& OutboxSession::state() const
    {
        return m_state;
    }

    void OutboxSession::loadCachedState(const bool forceReload)
    {
        if (m_state.cacheLoaded && !forceReload)
            return;
        reloadCachedItems();
    }

    void OutboxSession::refresh(MessageListRefreshMode)
    {
        if (m_state.refreshInFlight)
            return;
        m_state.refreshInFlight = true;
        const auto requestId = ++m_refreshRequestId;
        Q_EMIT stateChanged();
        auto task = m_refreshPort.refreshScheduledSends(m_accountId);
        QCoro::connect(std::move(task), this,
                       [this, requestId](std::optional<javelin::jmap::OperationError> error)
                       {
                           if (requestId != m_refreshRequestId)
                               return;
                           m_state.refreshInFlight = false;
                           m_state.stale = false;
                           m_state.refreshError = error.has_value() ? error->message : QString{};
                           Q_EMIT stateChanged();
                           if (error.has_value())
                               Q_EMIT refreshFailed(*error);
                           reloadCachedItems();
                       });
    }

    void OutboxSession::markStale()
    {
        m_state.stale = true;
    }

    void OutboxSession::setSort(javelin::jmap::query::EmailListSort)
    {
    }

    bool OutboxSession::canLoadMore() const
    {
        return false;
    }

    bool OutboxSession::loadMore()
    {
        return false;
    }

    void OutboxSession::ensureThreadMaterialized(std::string)
    {
    }

    void OutboxSession::reloadCachedItems()
    {
        if (m_reload != ProjectedReloadState::Idle)
        {
            m_reload = ProjectedReloadState::InFlightRerunRequested;
            return;
        }
        m_reload = ProjectedReloadState::InFlight;
        auto* watcher = new QFutureWatcher<OutboxItemsResult>(this);
        connect(watcher, &QFutureWatcher<OutboxItemsResult>::finished, this,
                [this, watcher]
                {
                    auto result = watcher->result();
                    watcher->deleteLater();
                    const bool rerunRequested =
                        std::exchange(m_reload, ProjectedReloadState::Idle) ==
                        ProjectedReloadState::InFlightRerunRequested;
                    if (auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&result))
                    {
                        // Keep the last items drawn; the cache read failure is reported in place.
                        m_state.refreshError = error->message;
                    }
                    else
                    {
                        m_state.items =
                            std::get<std::vector<javelin::jmap::cache::MessageListItem>>(
                                std::move(result));
                        ++m_state.itemsRevision;
                        m_state.total = m_state.items.size();
                        m_state.cacheLoaded = true;
                    }
                    Q_EMIT stateChanged();
                    if (rerunRequested)
                        reloadCachedItems();
                });
        watcher->setFuture(QtConcurrent::run(loadOutboxItems, m_databasePath, m_accountId));
    }
} // namespace javelin::app
