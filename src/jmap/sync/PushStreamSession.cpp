#include "jmap/sync/PushStreamSession.h"

#include <QLoggingCategory>
#include <QStringList>

#include <utility>

Q_LOGGING_CATEGORY(logPushStream, "jmap.push")

namespace javelin::jmap::sync
{
    PushStreamSession::PushStreamSession(StateChangeSubscription subscription,
                                         StateChangeConsumer& consumer)
        : m_subscription(std::move(subscription)), m_consumer(consumer),
          m_summary{.resumeToken = m_subscription.resumeToken, .updateCount = 0}
    {
    }

    const StateChangeSubscription& PushStreamSession::subscription() const
    {
        return m_subscription;
    }

    const StateChangeStreamSummary& PushStreamSession::summary() const
    {
        return m_summary;
    }

    QCoro::Task<PushStreamOutcome> PushStreamSession::accept(PushMessage message)
    {
        if (std::holds_alternative<PushMessageIgnored>(message))
            co_return PushStreamIgnored{};
        if (const auto* ping = std::get_if<PushPing>(&message))
            co_return PushStreamPing{.interval = ping->interval};
        if (auto* error = std::get_if<PushProtocolError>(&message))
            co_return PushStreamProtocolFailure{.message = std::move(error->message)};
        if (auto* rejected = std::get_if<PushRequestRejected>(&message))
            co_return PushStreamRequestRejected{.message = std::move(rejected->message)};
        if (auto* alert = std::get_if<CalendarAlertEvent>(&message))
        {
            ++m_summary.updateCount;
            co_await m_consumer.onCalendarAlert(std::move(*alert));
            co_return PushStreamIgnored{};
        }

        auto event = std::get<StateChangeEvent>(std::move(message));
        if (event.resumeToken.has_value())
            recordResumeToken(*event.resumeToken);
        QStringList changedDomains;
        for (const auto& [accountId, states] : event.changedStates)
        {
            for (const auto& [type, state] : states)
            {
                static_cast<void>(state);
                changedDomains.append(QStringLiteral("%1:%2").arg(QString::fromStdString(accountId),
                                                                  QString::fromStdString(type)));
            }
        }
        changedDomains.sort();
        if (!changedDomains.isEmpty())
            qCInfo(logPushStream).noquote()
                << "state change" << changedDomains.join(QLatin1Char(','));
        if (!event.notifyConsumer)
            co_return PushStreamIgnored{};

        ++m_summary.updateCount;
        co_await m_consumer.onStateChange(std::move(event));
        co_return PushStreamIgnored{};
    }

    void PushStreamSession::recordResumeToken(PushResumeToken token)
    {
        if (token.value.empty() || m_summary.resumeToken == token)
            return;
        m_subscription.resumeToken = token;
        m_summary.resumeToken = token;
        m_consumer.onResumeToken(token);
    }

} // namespace javelin::jmap::sync
