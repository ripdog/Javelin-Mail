#include "app/CalendarApplicationService.h"

#include <KLocalizedString>

#include <unordered_map>
#include <utility>

namespace javelin::app
{
    namespace
    {
        /// Applies each change in order. Once an owner account fails with an authentication or
        /// transient error, its remaining changes fail with the same error without a request.
        template <typename Result, typename Change, typename Apply, typename Describe>
        QCoro::Task<Result> applyChanges(std::vector<Change> changes, Apply apply,
                                         Describe describe)
        {
            Result summary{
                .requestedCount = changes.size(),
                .appliedCount = 0,
                .failures = {},
                .error = std::nullopt,
            };
            std::optional<javelin::jmap::OperationError> firstFailure;
            std::unordered_map<std::string, javelin::jmap::OperationError> unavailableOwners;

            for (const auto& change : changes)
            {
                if (const auto unavailable = unavailableOwners.find(change.ownerAccountId);
                    unavailable != unavailableOwners.end())
                {
                    summary.failures.push_back({.change = change, .error = unavailable->second});
                    continue;
                }

                auto result = co_await apply(change);
                if (std::holds_alternative<javelin::jmap::calendar::CommittedMutation>(result))
                {
                    ++summary.appliedCount;
                    continue;
                }

                const auto& error = std::get<javelin::jmap::OperationError>(result);
                summary.failures.push_back({.change = change, .error = error});
                if (!firstFailure.has_value())
                    firstFailure = error;
                if (javelin::jmap::isAuthenticationError(error) ||
                    javelin::jmap::isTransientError(error))
                    unavailableOwners.insert_or_assign(change.ownerAccountId, error);
            }

            if (firstFailure.has_value() &&
                (summary.appliedCount > 0 || summary.requestedCount > 1))
            {
                firstFailure->message = describe(static_cast<qulonglong>(summary.appliedCount),
                                                 static_cast<qulonglong>(summary.requestedCount),
                                                 firstFailure->message);
            }
            summary.error = std::move(firstFailure);
            co_return summary;
        }
    } // namespace

    QCoro::Task<CalendarColorBatchResult>
    CalendarApplicationService::setCalendarColors(std::vector<CalendarColorChange> changes)
    {
        return applyChanges<CalendarColorBatchResult>(
            std::move(changes),
            [this](const CalendarColorChange& change)
            {
                return setCalendarColor(change.ownerAccountId, change.accountId, change.calendarId,
                                        change.color);
            },
            [](const qulonglong applied, const qulonglong requested, const QString& detail)
            {
                return applied > 0 ? i18n("Changed %1 of %2 calendar colors. %3", applied,
                                          requested, detail)
                                   : i18n("Could not change any of %1 calendar colors. %2",
                                          requested, detail);
            });
    }

    QCoro::Task<CalendarDefaultAlertsBatchResult>
    CalendarApplicationService::setCalendarsDefaultAlerts(
        std::vector<CalendarDefaultAlertsChange> changes)
    {
        return applyChanges<CalendarDefaultAlertsBatchResult>(
            std::move(changes),
            [this](const CalendarDefaultAlertsChange& change)
            {
                return setCalendarDefaultAlerts(change.ownerAccountId, change.accountId,
                                                change.calendarId, change.withTime,
                                                change.withoutTime);
            },
            [](const qulonglong applied, const qulonglong requested, const QString& detail)
            {
                return applied > 0
                           ? i18n("Changed default notifications for %1 of %2 calendars. %3",
                                  applied, requested, detail)
                           : i18n("Could not change default notifications for any of %1 "
                                  "calendars. %2",
                                  requested, detail);
            });
    }
} // namespace javelin::app
