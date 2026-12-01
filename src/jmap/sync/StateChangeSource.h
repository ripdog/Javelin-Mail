#pragma once

#include "jmap/api/Cancellation.h"
#include "jmap/api/Error.h"

#include <QCoroTask>

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <variant>
#include <vector>

namespace javelin::jmap::sync
{

    enum class PushMechanism
    {
        EventSource,
        WebSocket,
    };

    // A push resume token is meaningful only to the mechanism that issued it: an EventSource event
    // id is sent back as Last-Event-ID (RFC 8620 §7.3), a WebSocket pushState as the pushState of
    // WebSocketPushEnable (RFC 8887 §4.3.5.2).
    struct PushResumeToken
    {
        PushMechanism mechanism = PushMechanism::EventSource;
        std::string value;

        friend bool operator==(const PushResumeToken&, const PushResumeToken&) = default;
    };

    [[nodiscard]] inline std::optional<std::string>
    resumeTokenFor(const std::optional<PushResumeToken>& token, const PushMechanism mechanism)
    {
        if (!token.has_value() || token->mechanism != mechanism || token->value.empty())
            return std::nullopt;
        return token->value;
    }

    struct StateChangeSubscription
    {
        std::string accountId;
        std::optional<PushResumeToken> resumeToken;
        std::vector<std::string> types;
        std::vector<std::string> groupwareAccountIds;
    };

    using TypeStateMap = std::unordered_map<std::string, std::string>;
    using AccountTypeStateMap = std::unordered_map<std::string, TypeStateMap>;

    [[nodiscard]] inline bool isGroupwareStateType(const std::string_view type)
    {
        // Every non-mail type the account subscribes to; shared accounts carry no mail state.
        return type == "Calendar" || type == "CalendarEvent" ||
               type == "CalendarEventNotification" || type == "ParticipantIdentity" ||
               type == "AddressBook" || type == "ContactCard" || type == "Identity";
    }

    [[nodiscard]] inline AccountTypeStateMap
    subscribedStateChanges(const StateChangeSubscription& subscription,
                           const AccountTypeStateMap& changed)
    {
        AccountTypeStateMap result;
        if (const auto primary = changed.find(subscription.accountId); primary != changed.end())
            result.emplace(primary->first, primary->second);

        for (const auto& accountId : subscription.groupwareAccountIds)
        {
            if (accountId == subscription.accountId)
                continue;
            const auto account = changed.find(accountId);
            if (account == changed.end())
                continue;
            TypeStateMap groupware;
            for (const auto& [type, state] : account->second)
                if (isGroupwareStateType(type))
                    groupware.insert_or_assign(type, state);
            if (!groupware.empty())
                result.insert_or_assign(accountId, std::move(groupware));
        }
        return result;
    }

    struct StateChangeEvent
    {
        std::optional<PushResumeToken> resumeToken;
        std::vector<std::string> changedTypes;
        AccountTypeStateMap changedStates;
        bool notifyConsumer = true;
    };

    struct CalendarAlertEvent
    {
        std::string accountId;
        std::string calendarEventId;
        std::string uid;
        std::optional<std::string> recurrenceId;
        std::string alertId;
    };

    struct StateChangeStreamSummary
    {
        std::optional<PushResumeToken> resumeToken;
        std::size_t updateCount = 0;
    };

    class StateChangeCancellation
    {
      public:
        void cancel();
        [[nodiscard]] bool isCancelled() const;
        // Runs callback when cancel() is called; the registration unregisters it on destruction.
        [[nodiscard]] javelin::jmap::api::CancellationRegistration
        registerCallback(std::function<void()> callback) const;

      private:
        javelin::jmap::api::CancellationSource m_source;
    };

    using StateChangeSourceResult =
        std::variant<StateChangeStreamSummary, javelin::jmap::api::TransportError>;

    enum class StateChangeConnectionStatus
    {
        Disconnected,
        Connecting,
        Connected,
    };

    using StateChangeStatusCallback = std::function<void(StateChangeConnectionStatus)>;

    class StateChangeConsumer
    {
      public:
        virtual ~StateChangeConsumer() = default;

        [[nodiscard]] virtual QCoro::Task<void> onStateChange(StateChangeEvent event) = 0;
        [[nodiscard]] virtual QCoro::Task<void> onCalendarAlert(CalendarAlertEvent event)
        {
            static_cast<void>(event);
            co_return;
        }
        // Called whenever the stream advances its resume token, including for events that are
        // not dispatched, so a reconnect after a failed stream resumes from the latest token.
        virtual void onResumeToken(const PushResumeToken& token)
        {
            static_cast<void>(token);
        }
    };

    class StateChangeSource
    {
      public:
        virtual ~StateChangeSource() = default;
        virtual void cancel()
        {
        }

        [[nodiscard]] virtual QCoro::Task<StateChangeSourceResult>
        consume(StateChangeSubscription subscription, StateChangeConsumer& consumer,
                StateChangeCancellation& cancellation) = 0;
    };

} // namespace javelin::jmap::sync
