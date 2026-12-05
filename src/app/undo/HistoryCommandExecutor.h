#pragma once

#include "app/undo/HistoryTypes.h"
#include "jmap/OperationError.h"

#include <QCoroTask>

#include <QStringList>

#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace javelin::app::undo
{

    enum class HistoryExecutionDirection
    {
        Undo,
        Redo,
        Recover,
    };

    enum class HistoryExecutionOutcome
    {
        Success,
        Conflict,
        DefinitiveFailure,
        Unknown,
        PartialFailure,
        Impossible,
        Expired,
    };

    struct HistoryRefreshScope
    {
        QStringList accountIds;
        QStringList objectTypes;
        QStringList views;
    };

    struct HistoryExecutionResult
    {
        HistoryExecutionOutcome outcome = HistoryExecutionOutcome::DefinitiveFailure;
        std::optional<HistoryPayload> updatedPayload;
        HistoryRefreshScope refreshScope;
        QString summary;
        std::vector<HistoryObjectFailure> objectFailures;
        bool mayRemoveFromHistory = false;
    };

    /// A history step the current state no longer allows; the entry leaves the history.
    [[nodiscard]] inline HistoryExecutionResult historyConflict(QString summary)
    {
        return {
            .outcome = HistoryExecutionOutcome::Conflict,
            .updatedPayload = std::nullopt,
            .refreshScope = {},
            .summary = std::move(summary),
            .objectFailures = {},
            .mayRemoveFromHistory = true,
        };
    }

    /// A history step whose server operation failed. Conflicts end the entry, transient errors
    /// leave its outcome unknown and keep it, and anything else is a definitive failure.
    [[nodiscard]] inline HistoryExecutionResult
    historyFailure(const javelin::jmap::OperationError& error)
    {
        using enum javelin::jmap::OperationErrorCode;
        const bool transient = javelin::jmap::isTransientError(error);
        const auto outcome =
            error.code == Conflict || error.code == PreconditionFailed || error.code == NotFound
                ? HistoryExecutionOutcome::Conflict
                : (transient ? HistoryExecutionOutcome::Unknown
                             : HistoryExecutionOutcome::DefinitiveFailure);
        return {
            .outcome = outcome,
            .updatedPayload = std::nullopt,
            .refreshScope = {},
            .summary = error.message,
            .objectFailures = {},
            .mayRemoveFromHistory = !transient,
        };
    }

    /// A completed history step, carrying the payload updated with the applied server state.
    [[nodiscard]] inline HistoryExecutionResult historySuccess(HistoryPayload payload,
                                                               const std::string_view accountId,
                                                               QStringList objectTypes,
                                                               QStringList views)
    {
        return {
            .outcome = HistoryExecutionOutcome::Success,
            .updatedPayload = std::move(payload),
            .refreshScope =
                {
                    .accountIds = {QString::fromUtf8(accountId.data(),
                                                     static_cast<qsizetype>(accountId.size()))},
                    .objectTypes = std::move(objectTypes),
                    .views = std::move(views),
                },
            .summary = {},
            .objectFailures = {},
            .mayRemoveFromHistory = false,
        };
    }

    class HistoryCommandExecutor
    {
      public:
        virtual ~HistoryCommandExecutor() = default;

        [[nodiscard]] virtual QCoro::Task<HistoryExecutionResult>
        execute(HistoryEntry entry, HistoryExecutionDirection direction) = 0;
    };

} // namespace javelin::app::undo

Q_DECLARE_METATYPE(javelin::app::undo::HistoryRefreshScope)
