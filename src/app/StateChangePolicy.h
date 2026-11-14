#pragma once

#include "app/WorkScheduler.h"
#include "jmap/sync/StateChangeSource.h"

#include <algorithm>
#include <cstddef>
#include <iterator>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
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
        return consecutiveTransientFailures == threshold;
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

    struct MailboxRefreshOrder
    {
        // Notification mailboxes come first so new-mail delivery can be released as soon as
        // their windows are current, without waiting for the remaining mailboxes.
        std::vector<std::string> mailboxIds;
        std::size_t notificationMailboxCount = 0;
    };

    [[nodiscard]] inline MailboxRefreshOrder
    mailboxRefreshOrder(const std::span<const std::pair<std::string, std::string>> targets,
                        const bool refreshEveryMailbox,
                        const std::span<const std::string> queryAffectedMailboxIds,
                        const std::span<const std::string> explicitlyRequestedMailboxIds,
                        const std::unordered_set<std::string>& notificationMailboxIds)
    {
        MailboxRefreshOrder order;
        std::vector<std::string> remaining;
        for (const auto& target : targets)
        {
            const auto& mailboxId = target.first;
            if (!shouldRefreshMailboxWindow(refreshEveryMailbox, queryAffectedMailboxIds,
                                            explicitlyRequestedMailboxIds, mailboxId))
                continue;
            if (notificationMailboxIds.contains(mailboxId))
                order.mailboxIds.push_back(mailboxId);
            else
                remaining.push_back(mailboxId);
        }
        order.notificationMailboxCount = order.mailboxIds.size();
        std::ranges::move(remaining, std::back_inserter(order.mailboxIds));
        return order;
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
