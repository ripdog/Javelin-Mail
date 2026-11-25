#pragma once

#include "jmap/sync/PushProtocol.h"

#include <QCoroTask>

#include <chrono>
#include <string>
#include <variant>

namespace javelin::jmap::sync
{
    struct PushStreamIgnored
    {
    };

    struct PushStreamPing
    {
        std::chrono::seconds interval;
    };

    struct PushStreamProtocolFailure
    {
        std::string message;
    };

    struct PushStreamRequestRejected
    {
        std::string message;
    };

    using PushStreamOutcome = std::variant<PushStreamIgnored, PushStreamPing,
                                           PushStreamProtocolFailure, PushStreamRequestRejected>;

    class PushStreamSession
    {
      public:
        PushStreamSession(StateChangeSubscription subscription, StateChangeConsumer& consumer);

        [[nodiscard]] const StateChangeSubscription& subscription() const;
        [[nodiscard]] const StateChangeStreamSummary& summary() const;
        [[nodiscard]] QCoro::Task<PushStreamOutcome> accept(PushMessage message);
        // Records a resume token seen in a block that dispatched no event.
        void recordResumeToken(PushResumeToken token);

      private:
        StateChangeSubscription m_subscription;
        StateChangeConsumer& m_consumer;
        StateChangeStreamSummary m_summary;
    };

} // namespace javelin::jmap::sync
