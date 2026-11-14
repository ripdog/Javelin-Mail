#pragma once

#include "jmap/OperationError.h"
#include "jmap/api/MethodCaller.h"
#include "jmap/sync/MailCommitEffects.h"
#include "jmap/sync/MutationJournal.h"
#include "storage/sqlite/DatabaseConnection.h"

#include <QCoroTask>

#include <QString>

#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace javelin::jmap::sync
{

    struct MailboxRefreshWindowSummary
    {
        std::size_t position = 0;
        std::size_t returnedLimit = 0;
        std::optional<std::size_t> total;
        std::string queryState;
        std::size_t representativeCount = 0;
    };

    struct MailboxRefreshSummary
    {
        std::size_t representativeCount = 0;
        std::optional<MailboxRefreshWindowSummary> canonicalWindow;
        bool usedIncrementalRefresh = false;
        bool canonicalWindowMaterialized = false;
        bool superseded = false;
        std::vector<std::string> insertedEmailIds;
        std::vector<std::string> removedEmailIds;
        MailCommitEffects effects;
    };

    struct MailboxRefreshTarget
    {
        std::string mailboxId;
        bool forceFullRefresh = false;
    };

    struct MailboxRefreshOutcome
    {
        std::string mailboxId;
        MailboxRefreshWindowSummary canonicalWindow;
        std::size_t representativeCount = 0;
        bool usedIncrementalRefresh = false;
        std::vector<std::string> insertedEmailIds;
        std::vector<std::string> removedEmailIds;
    };

    struct MailboxRefreshFailure
    {
        std::string mailboxId;
        OperationError error;
    };

    // Every reconciled mailbox commits in one transaction. A superseded batch committed nothing;
    // a failed mailbox keeps its previous windows while the others commit.
    struct MailboxBatchRefreshSummary
    {
        bool superseded = false;
        std::vector<MailboxRefreshOutcome> mailboxes;
        std::vector<MailboxRefreshFailure> failures;
        MailCommitEffects effects;
    };

    using MailboxBatchRefreshResult = std::variant<MailboxBatchRefreshSummary, OperationError>;

    using MailboxRefreshResult = std::variant<MailboxRefreshSummary, OperationError>;

    [[nodiscard]] std::optional<OperationError>
    rebaseActiveEmailProjections(javelin::jmap::cache::DatabaseConnection& databaseConnection,
                                 std::string_view accountId, std::vector<std::string> emailIds,
                                 std::string_view serverState,
                                 MailCommitEffects* reconciliationEffects = nullptr);
    [[nodiscard]] std::optional<OperationError>
    rebaseActiveEmailProjections(MutationProjectionTransaction& transaction,
                                 javelin::jmap::cache::DatabaseConnection& databaseConnection,
                                 std::string_view accountId, std::vector<std::string> emailIds,
                                 std::string_view serverState,
                                 MailCommitEffects* reconciliationEffects = nullptr);

    // Owns mailbox query/window state only: Email/queryChanges, ordered membership and bounded
    // materialization. Email/get state observed while filling a window is not authority for the
    // account-wide Email sync token and must never advance that cursor.
    class MailboxRefreshExecutor
    {
      public:
        MailboxRefreshExecutor(javelin::jmap::cache::DatabaseConnection& databaseConnection,
                               javelin::jmap::api::MethodCaller& methodCaller,
                               javelin::jmap::api::ApiRequestContext apiRequestContext);

        [[nodiscard]] QCoro::Task<MailboxRefreshResult>
        refreshCollapsedMailbox(std::string accountId, std::string mailboxId,
                                std::function<void(const QString&)> reportProgress,
                                bool forceFullRefresh = false,
                                std::string remoteAccountId = {}) const;
        // Reconciles the canonical windows of several mailboxes in as few JMAP requests as the
        // negotiated limits allow. A window whose query state is still tracked is rebased with
        // Email/queryChanges; a mailbox the server cannot rebase, or whose rebased window would be
        // incomplete, falls back to Email/query. Only objects missing from the cache are fetched.
        [[nodiscard]] QCoro::Task<MailboxBatchRefreshResult>
        refreshCollapsedMailboxes(std::string accountId, std::vector<MailboxRefreshTarget> targets,
                                  std::function<void(const QString&)> reportProgress,
                                  std::string remoteAccountId = {}) const;

      private:
        javelin::jmap::cache::DatabaseConnection& m_databaseConnection;
        javelin::jmap::api::MethodCaller& m_methodCaller;
        javelin::jmap::api::ApiRequestContext m_apiRequestContext;
    };

} // namespace javelin::jmap::sync
