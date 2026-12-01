#include "jmap/sync/LongPollWorker.h"

#include <QDebug>

#include <algorithm>

namespace javelin::jmap::sync
{
    namespace
    {
        // Forwards to the real consumer and keeps the latest resume token, so a stream that ends
        // in a transport error still reconnects from the last token it delivered.
        class ResumeTrackingConsumer final : public StateChangeConsumer
        {
          public:
            ResumeTrackingConsumer(StateChangeConsumer& consumer,
                                   std::optional<PushResumeToken>& resumeToken)
                : m_consumer(consumer), m_resumeToken(resumeToken)
            {
            }

            [[nodiscard]] QCoro::Task<void> onStateChange(StateChangeEvent event) override
            {
                return m_consumer.onStateChange(std::move(event));
            }

            [[nodiscard]] QCoro::Task<void> onCalendarAlert(CalendarAlertEvent event) override
            {
                return m_consumer.onCalendarAlert(std::move(event));
            }

            void onResumeToken(const PushResumeToken& token) override
            {
                m_resumeToken = token;
                m_consumer.onResumeToken(token);
            }

          private:
            StateChangeConsumer& m_consumer;
            std::optional<PushResumeToken>& m_resumeToken;
        };
    } // namespace

    void StateChangeCancellation::cancel()
    {
        m_source.cancel();
    }

    bool StateChangeCancellation::isCancelled() const
    {
        return m_source.token().isCancellationRequested();
    }

    javelin::jmap::api::CancellationRegistration
    StateChangeCancellation::registerCallback(std::function<void()> callback) const
    {
        return m_source.token().registerCallback(std::move(callback));
    }

    std::chrono::milliseconds
    BackoffPolicy::delayForAttempt(const std::size_t consecutiveFailures) const
    {
        if (consecutiveFailures == 0)
        {
            return std::chrono::milliseconds{0};
        }

        auto delay = initialDelay;
        for (std::size_t attempt = 1; attempt < consecutiveFailures; ++attempt)
        {
            delay = std::min(delay * 2, maxDelay);
        }

        return std::min(delay, maxDelay);
    }

    StateChangeWorker::StateChangeWorker(StateChangeSource& source, StateChangeConsumer& consumer,
                                         StateChangeSleeper& sleeper,
                                         const BackoffPolicy backoffPolicy,
                                         StateChangeStatusCallback statusCallback,
                                         StateChangeErrorCallback errorCallback)
        : m_source(source), m_consumer(consumer), m_sleeper(sleeper),
          m_backoffPolicy(backoffPolicy), m_statusCallback(std::move(statusCallback)),
          m_errorCallback(std::move(errorCallback))
    {
    }

    QCoro::Task<StateChangeRunSummary>
    StateChangeWorker::run(StateChangeSubscription subscription,
                           StateChangeCancellation& cancellation) const
    {
        StateChangeRunSummary summary{
            .resumeToken = subscription.resumeToken,
            .successfulSubscriptions = 0,
            .transientFailures = 0,
            .cancelled = false,
            .terminalError = std::nullopt,
        };

        std::size_t consecutiveFailures = 0;
        std::size_t consecutiveShortStreams = 0;
        while (!cancellation.isCancelled())
        {
            if (m_statusCallback)
            {
                m_statusCallback(StateChangeConnectionStatus::Connecting);
            }

            const auto streamStartedAt = std::chrono::steady_clock::now();
            ResumeTrackingConsumer consumer{m_consumer, subscription.resumeToken};
            const auto result = co_await m_source.consume(subscription, consumer, cancellation);
            summary.resumeToken = subscription.resumeToken;
            if (std::holds_alternative<javelin::jmap::api::TransportError>(result))
            {
                const auto& error = std::get<javelin::jmap::api::TransportError>(result);
                qWarning().noquote()
                    << "State-change source transport error" << static_cast<int>(error.code)
                    << QString::fromStdString(error.message) << error.httpStatus.value_or(0);
                if (error.code == javelin::jmap::api::TransportErrorCode::Cancelled)
                {
                    if (m_statusCallback)
                    {
                        m_statusCallback(StateChangeConnectionStatus::Disconnected);
                    }
                    summary.cancelled = true;
                    break;
                }

                const auto classified = javelin::jmap::operationError(error);
                if (!javelin::jmap::isTransientError(classified))
                {
                    if (m_errorCallback)
                        m_errorCallback(classified, 0);
                    if (m_statusCallback)
                        m_statusCallback(StateChangeConnectionStatus::Disconnected);
                    summary.terminalError = classified;
                    break;
                }

                ++summary.transientFailures;
                ++consecutiveFailures;
                if (m_errorCallback)
                    m_errorCallback(classified, consecutiveFailures);
                if (m_statusCallback)
                    m_statusCallback(StateChangeConnectionStatus::Disconnected);

                const auto delay = m_backoffPolicy.delayForAttempt(consecutiveFailures);
                if (delay.count() > 0)
                {
                    co_await m_sleeper.sleepFor(delay);
                }
                continue;
            }

            consecutiveFailures = 0;
            const auto& streamSummary = std::get<StateChangeStreamSummary>(result);
            if (streamSummary.resumeToken.has_value())
                subscription.resumeToken = streamSummary.resumeToken;
            summary.resumeToken = subscription.resumeToken;
            summary.successfulSubscriptions += streamSummary.updateCount;
            if (cancellation.isCancelled())
                break;

            const auto lifetime = std::chrono::steady_clock::now() - streamStartedAt;
            if (lifetime >= m_backoffPolicy.minimumHealthyStreamLifetime)
            {
                consecutiveShortStreams = 0;
                continue;
            }
            const auto delay = m_backoffPolicy.delayForAttempt(++consecutiveShortStreams);
            qDebug().noquote()
                << "State-change stream closed after"
                << std::chrono::duration_cast<std::chrono::milliseconds>(lifetime).count()
                << "ms; reconnecting after" << delay.count() << "ms";
            if (delay.count() > 0)
                co_await m_sleeper.sleepFor(delay);
        }

        if (cancellation.isCancelled())
        {
            if (m_statusCallback)
            {
                m_statusCallback(StateChangeConnectionStatus::Disconnected);
            }
            summary.cancelled = true;
        }

        co_return summary;
    }

} // namespace javelin::jmap::sync
