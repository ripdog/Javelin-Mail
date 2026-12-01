#pragma once

#include "app/WorkScheduler.h"
#include "jmap/sync/StateChangeSource.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace javelin::app
{
    struct StateChangeCapabilities
    {
        bool calendar = false;
        bool contacts = false;
        bool identities = false;
    };

    struct StateChangeRecoveryPolicy
    {
        std::size_t failedConnectionAttemptsBeforeIncident = 3;
    };

    [[nodiscard]] inline bool
    shouldReportStateChangeIncident(const StateChangeRecoveryPolicy policy,
                                    const std::size_t consecutiveTransientFailures)
    {
        const auto threshold =
            std::max<std::size_t>(1, policy.failedConnectionAttemptsBeforeIncident);
        // Every failure from the threshold on is reported: the first may fall inside the network
        // recovery grace, and ApplicationErrorCoordinator deduplicates an active service outage.
        return consecutiveTransientFailures >= threshold;
    }

    // A mailbox refresh is superseded when local commits land while its response is in flight.
    // Replacing it backs off exponentially and stops after a bounded number of attempts; the next
    // state change or synchronization reconciles the mailboxes after that.
    inline constexpr std::size_t maxSupersededMailboxRefreshRetries = 5;

    [[nodiscard]] inline std::optional<std::chrono::milliseconds>
    supersededMailboxRefreshDelay(const std::size_t retry,
                                  const std::chrono::milliseconds baseDelay)
    {
        if (retry == 0 || retry > maxSupersededMailboxRefreshRetries)
            return std::nullopt;
        return baseDelay * (std::int64_t{1} << (retry - 1));
    }

    struct RoutedStateChanges
    {
        std::unordered_map<std::string, std::string> mailStates;
        javelin::jmap::sync::AccountTypeStateMap calendarStates;
        javelin::jmap::sync::AccountTypeStateMap contactStates;
        javelin::jmap::sync::AccountTypeStateMap identityStates;
    };

    [[nodiscard]] inline std::vector<std::string>
    subscribedStateChangeTypes(const StateChangeCapabilities capabilities)
    {
        std::vector<std::string> types{"Email", "Mailbox"};
        if (capabilities.identities)
            types.emplace_back("Identity");
        if (capabilities.calendar)
        {
            types.emplace_back("Calendar");
            types.emplace_back("CalendarEvent");
            types.emplace_back("CalendarEventNotification");
            types.emplace_back("ParticipantIdentity");
            types.emplace_back("CalendarAlert");
        }
        if (capabilities.contacts)
        {
            types.emplace_back("AddressBook");
            types.emplace_back("ContactCard");
        }
        return types;
    }

    [[nodiscard]] inline bool shouldRestoreContactRefresh(const WorkStatus status)
    {
        return status == WorkStatus::Queued || status == WorkStatus::Paused ||
               status == WorkStatus::WaitingForNetwork || status == WorkStatus::WaitingForAuth;
    }

    [[nodiscard]] inline bool shouldDeferForActiveMutation(const std::string_view dataType)
    {
        return dataType != "AddressBook" && dataType != "ContactCard" &&
               dataType != "CalendarEventNotification" && dataType != "ParticipantIdentity";
    }

    [[nodiscard]] inline bool
    shouldRefreshMailboxWindow(const bool refreshEveryMailbox,
                               const std::span<const std::string> queryAffectedMailboxIds,
                               const std::span<const std::string> explicitlyRequestedMailboxIds,
                               const std::string_view mailboxId)
    {
        return refreshEveryMailbox ||
               std::ranges::find(queryAffectedMailboxIds, mailboxId) !=
                   queryAffectedMailboxIds.end() ||
               std::ranges::find(explicitlyRequestedMailboxIds, mailboxId) !=
                   explicitlyRequestedMailboxIds.end();
    }

    [[nodiscard]] inline bool
    shouldRefreshMailboxWindow(const bool refreshEveryMailbox,
                               const std::span<const std::string> queryAffectedMailboxIds,
                               const std::string_view mailboxId)
    {
        return shouldRefreshMailboxWindow(refreshEveryMailbox, queryAffectedMailboxIds,
                                          std::span<const std::string>{}, mailboxId);
    }

    [[nodiscard]] inline std::vector<std::pair<std::string, std::string>> mailboxRefreshTargets(
        const std::span<const std::pair<std::string, std::string>> watchedMailboxes,
        const std::span<const std::string> explicitlyRequestedMailboxIds)
    {
        std::vector<std::pair<std::string, std::string>> result{watchedMailboxes.begin(),
                                                                watchedMailboxes.end()};
        for (const auto& mailboxId : explicitlyRequestedMailboxIds)
        {
            if (std::ranges::none_of(result, [&](const auto& mailbox)
                                     { return mailbox.first == mailboxId; }))
                result.emplace_back(mailboxId, std::string{});
        }
        return result;
    }

    [[nodiscard]] inline std::vector<std::string>
    mailboxesToReconcile(const std::span<const std::pair<std::string, std::string>> targets,
                         const bool refreshEveryMailbox,
                         const std::span<const std::string> queryAffectedMailboxIds,
                         const std::span<const std::string> explicitlyRequestedMailboxIds)
    {
        std::vector<std::string> mailboxIds;
        for (const auto& target : targets)
        {
            if (shouldRefreshMailboxWindow(refreshEveryMailbox, queryAffectedMailboxIds,
                                           explicitlyRequestedMailboxIds, target.first))
                mailboxIds.push_back(target.first);
        }
        return mailboxIds;
    }

    [[nodiscard]] inline std::vector<std::string> newlyWatchedMailboxIds(
        const std::span<const std::pair<std::string, std::string>> previousMailboxes,
        const std::span<const std::pair<std::string, std::string>> updatedMailboxes)
    {
        std::vector<std::string> result;
        for (const auto& mailbox : updatedMailboxes)
        {
            if (std::ranges::none_of(previousMailboxes, [&mailbox](const auto& previousMailbox)
                                     { return previousMailbox.first == mailbox.first; }))
            {
                result.push_back(mailbox.first);
            }
        }
        return result;
    }

    [[nodiscard]] inline RoutedStateChanges
    routeStateChanges(javelin::jmap::sync::AccountTypeStateMap changedStates,
                      const std::string_view primaryAccountId)
    {
        RoutedStateChanges routed;
        for (auto& [accountId, states] : changedStates)
        {
            for (auto& [type, state] : states)
            {
                if (type == "Calendar" || type == "CalendarEvent" ||
                    type == "CalendarEventNotification" || type == "ParticipantIdentity")
                {
                    routed.calendarStates[accountId].insert_or_assign(std::move(type),
                                                                      std::move(state));
                    continue;
                }
                if (type == "AddressBook" || type == "ContactCard")
                {
                    routed.contactStates[accountId].insert_or_assign(std::move(type),
                                                                     std::move(state));
                    continue;
                }
                if (type == "Identity")
                {
                    routed.identityStates[accountId].insert_or_assign(std::move(type),
                                                                      std::move(state));
                    continue;
                }
                if (accountId == primaryAccountId)
                    routed.mailStates.insert_or_assign(std::move(type), std::move(state));
            }
        }
        return routed;
    }

} // namespace javelin::app
