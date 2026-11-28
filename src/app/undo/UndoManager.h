#pragma once

#include "storage/DatabaseError.h"

#include "app/undo/HistoryCommandExecutor.h"
#include "app/undo/HistoryRepository.h"

#include <QCoroTask>

#include <QHash>
#include <QObject>

#include <array>
#include <optional>
#include <variant>
#include <vector>

namespace javelin::app::undo
{

    class UndoManager final : public QObject
    {
        Q_OBJECT

      public:
        explicit UndoManager(HistoryRepository& repository, QObject* parent = nullptr);

        void setExecutor(HistoryDomain domain, HistoryCommandExecutor* executor);
        void setExecutor(const QString& commandKind, HistoryCommandExecutor* executor);
        [[nodiscard]] std::optional<javelin::jmap::cache::DatabaseError> load();

        [[nodiscard]] std::variant<std::optional<HistoryEntry>, javelin::jmap::cache::DatabaseError>
        prepareNormal(QString label, HistoryDomain domain, HistoryPayload payload,
                      std::optional<QString> operationGroupId,
                      std::optional<QDateTime> expiresAt = std::nullopt,
                      CommandOrigin origin = CommandOrigin::User);
        [[nodiscard]] std::variant<HistoryEntry, javelin::jmap::cache::DatabaseError>
        commitNormal(HistoryEntry entry);
        [[nodiscard]] std::variant<HistoryEntry, javelin::jmap::cache::DatabaseError>
        commitNormalBlockedUnknown(HistoryEntry entry, QString failure);
        [[nodiscard]] std::variant<HistoryEntry, javelin::jmap::cache::DatabaseError>
        recordNormal(QString label, HistoryDomain domain, HistoryPayload payload,
                     std::optional<QString> operationGroupId = std::nullopt,
                     std::optional<QDateTime> expiresAt = std::nullopt,
                     CommandOrigin origin = CommandOrigin::User);
        [[nodiscard]] std::optional<javelin::jmap::cache::DatabaseError>
        discardNormal(const QString& entryId);
        [[nodiscard]] std::optional<javelin::jmap::cache::DatabaseError>
        replaceEntry(HistoryEntry entry);
        [[nodiscard]] std::optional<javelin::jmap::cache::DatabaseError>
        setEntryStatus(const QString& entryId, HistoryEntryStatus status,
                       std::optional<QString> failure = std::nullopt);
        [[nodiscard]] std::optional<javelin::jmap::cache::DatabaseError>
        settleAmbiguousOperation(const QString& operationGroupId);
        // Settles every entry blocked on an ambiguous operation whose mutations have all resolved.
        [[nodiscard]] std::optional<javelin::jmap::cache::DatabaseError> settleBlockedOperations();
        [[nodiscard]] std::variant<std::optional<HistoryEntry>, javelin::jmap::cache::DatabaseError>
        prepareImpossible(QString label, HistoryDomain domain, QString explanation,
                          std::optional<QString> operationGroupId = std::nullopt);
        [[nodiscard]] std::variant<HistoryEntry, javelin::jmap::cache::DatabaseError>
        commitImpossible(HistoryEntry entry);
        [[nodiscard]] std::variant<HistoryEntry, javelin::jmap::cache::DatabaseError>
        recordImpossible(QString label, HistoryDomain domain, QString explanation,
                         std::optional<QString> operationGroupId = std::nullopt);

        [[nodiscard]] QCoro::Task<bool> undo();
        [[nodiscard]] QCoro::Task<bool> redo();
        [[nodiscard]] std::optional<javelin::jmap::cache::DatabaseError>
        acknowledgeAndRemove(const QString& entryId);
        [[nodiscard]] std::optional<javelin::jmap::cache::DatabaseError>
        forget(const QString& entryId);
        [[nodiscard]] std::optional<javelin::jmap::cache::DatabaseError>
        forgetAndClearRedo(const QString& entryId);

        [[nodiscard]] const HistoryState& state() const;
        [[nodiscard]] const std::vector<HistoryEntry>& entries() const;

      Q_SIGNALS:
        void historyStateChanged(javelin::app::undo::HistoryState state);
        void executionCompleted(QString entryId,
                                javelin::app::undo::HistoryRefreshScope refreshScope);
        void executionFailed(javelin::app::undo::HistoryFailure failure);

      private:
        [[nodiscard]] QCoro::Task<bool> executeTop(HistoryStack stack);
        [[nodiscard]] HistoryCommandExecutor* executorFor(const HistoryEntry& entry) const;
        [[nodiscard]] std::optional<HistoryEntry> top(HistoryStack stack) const;
        [[nodiscard]] std::optional<javelin::jmap::cache::DatabaseError> reload();
        [[nodiscard]] std::optional<javelin::jmap::cache::DatabaseError>
        recoverInterruptedEntries();
        [[nodiscard]] std::optional<javelin::jmap::cache::DatabaseError> prune();
        void publishState();
        void publishRepositoryFailure(const HistoryEntry& entry, const QString& operation,
                                      const javelin::jmap::cache::DatabaseError& error);
        void publishExecutionFailure(const HistoryEntry& entry,
                                     const HistoryExecutionResult& result,
                                     bool acknowledgeAndRemove = false);

        static constexpr std::size_t maxEntryCount = 200;
        static constexpr qsizetype maxPayloadBytes = 32 * 1024 * 1024;

        HistoryRepository& m_repository;
        std::array<HistoryCommandExecutor*, 5> m_executors{};
        QHash<QString, HistoryCommandExecutor*> m_commandExecutors;
        std::vector<HistoryEntry> m_entries;
        HistoryState m_state;
        bool m_executing = false;
    };

} // namespace javelin::app::undo
