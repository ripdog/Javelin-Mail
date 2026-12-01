#include "jmap/sync/EventSourceLongPoll.h"

#include "jmap/api/Error.h"
#include "jmap/sync/PushActivityTracker.h"
#include "jmap/sync/PushProtocol.h"
#include "jmap/sync/PushStreamSession.h"

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wnon-virtual-dtor"
#endif
#include <QCoroNetworkReply>
#include <QCoroTimer>
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif

#include <QByteArray>
#include <QDebug>
#include <QLoggingCategory>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QScopeGuard>
#include <QStringList>
#include <QTimer>
#include <QUrl>
#include <QUrlQuery>

#include <algorithm>
#include <optional>
#include <string_view>
#include <utility>

namespace javelin::jmap::sync
{
    Q_LOGGING_CATEGORY(logEventSource, "jmap.push.http")

    namespace
    {
        [[nodiscard]] QByteArray summarizeBody(const QByteArray& body)
        {
            constexpr qsizetype maxBytes = 4096;
            if (body.size() <= maxBytes)
            {
                return body;
            }

            return body.first(maxBytes) + "...";
        }

        [[nodiscard]] javelin::jmap::api::TransportError
        makeTransportError(const javelin::jmap::api::TransportErrorCode code, std::string message,
                           const std::optional<int> httpStatus = std::nullopt)
        {
            return javelin::jmap::api::TransportError{
                .code = code,
                .message = std::move(message),
                .httpStatus = httpStatus,
            };
        }

        [[nodiscard]] javelin::jmap::api::TransportError mapReplyError(QNetworkReply& reply)
        {
            if (reply.error() == QNetworkReply::OperationCanceledError)
            {
                return makeTransportError(javelin::jmap::api::TransportErrorCode::Cancelled,
                                          reply.errorString().toStdString());
            }

            const auto statusCode = reply.attribute(QNetworkRequest::HttpStatusCodeAttribute);
            return makeTransportError(javelin::jmap::api::TransportErrorCode::NetworkFailure,
                                      reply.errorString().toStdString(),
                                      statusCode.isValid() ? std::optional{statusCode.toInt()}
                                                           : std::nullopt);
        }

        [[nodiscard]] QString encodeTemplateValue(const std::string_view value)
        {
            return QString::fromUtf8(
                QUrl::toPercentEncoding(QString::fromStdString(std::string{value})));
        }

        [[nodiscard]] std::optional<QUrl>
        buildEventSourceUrl(const std::string_view eventSourceUrl,
                            const StateChangeSubscription& subscription)
        {
            QString expanded = QString::fromStdString(std::string{eventSourceUrl});

            std::string types = "*";
            if (!subscription.types.empty())
            {
                types.clear();
                for (std::size_t index = 0; index < subscription.types.size(); ++index)
                {
                    if (index > 0)
                    {
                        types += ",";
                    }
                    types += subscription.types[index];
                }
            }

            const bool hadTemplateVariables =
                expanded.contains(QStringLiteral("{types}")) ||
                expanded.contains(QStringLiteral("{closeafter}")) ||
                expanded.contains(QStringLiteral("{ping}")) ||
                expanded.contains(QStringLiteral("{?types,closeafter,ping}"));

            expanded.replace(QStringLiteral("{?types,closeafter,ping}"),
                             QStringLiteral("?types=%1&closeafter=no&ping=%2")
                                 .arg(encodeTemplateValue(types))
                                 .arg(requestedPushPingInterval.count()));
            expanded.replace(QStringLiteral("{types}"), encodeTemplateValue(types));
            expanded.replace(QStringLiteral("{closeafter}"), QStringLiteral("no"));
            expanded.replace(QStringLiteral("{ping}"),
                             QString::number(requestedPushPingInterval.count()));

            QUrl url{expanded};
            if (!url.isValid() || url.isEmpty())
            {
                return std::nullopt;
            }

            if (!hadTemplateVariables)
            {
                QUrlQuery query{url};
                query.addQueryItem(QStringLiteral("types"), QString::fromStdString(types));
                query.addQueryItem(QStringLiteral("closeafter"), QStringLiteral("no"));
                query.addQueryItem(QStringLiteral("ping"),
                                   QString::number(requestedPushPingInterval.count()));
                url.setQuery(query);
            }

            return url;
        }

    } // namespace

} // namespace javelin::jmap::sync

namespace javelin::jmap::sync
{

    QtStateChangeSleeper::QtStateChangeSleeper()
    {
        m_timer.setSingleShot(true);
        QObject::connect(&m_timer, &QTimer::timeout, &m_timer, [this]() { resumeWaiter(); });
    }

    QtStateChangeSleeper::~QtStateChangeSleeper()
    {
        cancel();
    }

    QtStateChangeSleeper::WaitAwaiter::WaitAwaiter(QtStateChangeSleeper& sleeper,
                                                   const std::chrono::milliseconds delay)
        : m_sleeper(sleeper), m_delay(delay)
    {
    }

    bool QtStateChangeSleeper::WaitAwaiter::await_ready() const noexcept
    {
        return m_delay.count() <= 0;
    }

    void QtStateChangeSleeper::WaitAwaiter::await_suspend(const std::coroutine_handle<> handle)
    {
        m_sleeper.beginWait(handle, m_delay);
    }

    void QtStateChangeSleeper::WaitAwaiter::await_resume() const noexcept
    {
    }

    void QtStateChangeSleeper::beginWait(const std::coroutine_handle<> handle,
                                         const std::chrono::milliseconds delay)
    {
        Q_ASSERT(!m_waiter);
        m_waiter = handle;
        m_timer.start(delay);
    }

    void QtStateChangeSleeper::resumeWaiter()
    {
        if (!m_waiter)
            return;
        auto waiter = std::exchange(m_waiter, {});
        waiter.resume();
    }

    QCoro::Task<void> QtStateChangeSleeper::sleepFor(const std::chrono::milliseconds delay)
    {
        co_await WaitAwaiter{*this, delay};
    }

    void QtStateChangeSleeper::cancel()
    {
        if (!m_waiter)
            return;
        m_timer.stop();
        resumeWaiter();
    }

    EventSourceStateChangeSource::EventSourceStateChangeSource(
        QNetworkAccessManager& networkAccessManager, std::string eventSourceUrl,
        std::string accessToken, StateChangeStatusCallback statusCallback)
        : m_networkAccessManager(networkAccessManager), m_eventSourceUrl(std::move(eventSourceUrl)),
          m_accessToken(std::move(accessToken)), m_statusCallback(std::move(statusCallback))
    {
    }

    EventSourceStateChangeSource::~EventSourceStateChangeSource()
    {
        cancel();
    }

    void EventSourceStateChangeSource::cancel()
    {
        auto* activeReply = m_activeReply.data();
        if (activeReply == nullptr)
        {
            return;
        }

        qInfo() << "State-change source aborting active event-source request";
        activeReply->abort();
    }

    QCoro::Task<StateChangeSourceResult>
    EventSourceStateChangeSource::consume(StateChangeSubscription subscription,
                                          StateChangeConsumer& consumer,
                                          StateChangeCancellation& cancellation)
    {
        const auto url = buildEventSourceUrl(m_eventSourceUrl, subscription);
        if (!url.has_value())
        {
            qWarning().noquote() << "State-change source failed to build event-source URL"
                                 << QString::fromStdString(m_eventSourceUrl);
            co_return makeTransportError(
                javelin::jmap::api::TransportErrorCode::ResponseDecodingFailed,
                "Failed to expand the eventSourceUrl URI template.");
        }

        QNetworkRequest networkRequest{*url};
        networkRequest.setTransferTimeout(0);
        networkRequest.setAttribute(QNetworkRequest::Http2AllowedAttribute, false);
        networkRequest.setRawHeader("Accept", "text/event-stream");
        networkRequest.setRawHeader("Authorization", QByteArray{"Bearer "} +
                                                         QByteArray::fromStdString(m_accessToken));
        if (const auto lastEventId =
                resumeTokenFor(subscription.resumeToken, PushMechanism::EventSource))
        {
            networkRequest.setRawHeader("Last-Event-ID", QByteArray::fromStdString(*lastEventId));
        }

        QPointer<QNetworkReply> reply{m_networkAccessManager.get(networkRequest)};
        m_activeReply = reply;
        PushActivityTracker activity{m_statusCallback, *url, maximumPushActivityTimeout};
        const auto deleteReply = qScopeGuard(
            [this, reply]()
            {
                if (m_activeReply == reply)
                    m_activeReply.clear();
                if (reply == nullptr)
                    return;
                QObject::disconnect(reply.data(), nullptr, reply.data(), nullptr);
                reply->deleteLater();
            });

        QStringList subscribedTypes;
        for (const auto& type : subscription.types)
            subscribedTypes.push_back(QString::fromStdString(type));
        qCDebug(logEventSource).noquote()
            << "push subscription sent for" << subscribedTypes.join(QStringLiteral(", "))
            << activity.serverBaseUrl();

        QObject::connect(reply.data(), &QObject::destroyed, reply.data(),
                         [this, activeReply = reply.data()]()
                         {
                             if (m_activeReply == activeReply)
                                 m_activeReply.clear();
                         });
        QByteArray pendingBuffer;
        // The event-stream format strips one leading U+FEFF from the stream.
        bool byteOrderMarkChecked = false;
        std::string eventName;
        // The last event id buffer persists across blocks; a block without an id field keeps the
        // previous one.
        std::string eventId = resumeTokenFor(subscription.resumeToken, PushMechanism::EventSource)
                                  .value_or(std::string{});
        bool eventIdSeen = false;
        std::string eventData;

        const auto resetEvent = [&eventName, &eventIdSeen, &eventData]()
        {
            eventName.clear();
            eventIdSeen = false;
            eventData.clear();
        };

        PushStreamSession stream{std::move(subscription), consumer};
        bool responseHeadersValidated = false;
        bool protocolActivityReceived = false;
        QObject::connect(reply.data(), &QNetworkReply::metaDataChanged, reply.data(),
                         [reply, &activity, &responseHeadersValidated]()
                         {
                             if (responseHeadersValidated || reply == nullptr)
                                 return;

                             const auto statusAttribute =
                                 reply->attribute(QNetworkRequest::HttpStatusCodeAttribute);
                             if (!statusAttribute.isValid())
                                 return;

                             const int statusCode = statusAttribute.toInt();
                             if (statusCode < 200 || statusCode >= 300)
                                 return;

                             const auto contentType =
                                 reply->header(QNetworkRequest::ContentTypeHeader).toString();
                             if (!contentType.startsWith(QStringLiteral("text/event-stream"),
                                                         Qt::CaseInsensitive))
                             {
                                 return;
                             }

                             responseHeadersValidated = true;
                             activity.recordActivity();
                         });

        const auto finalizeEvent =
            [&]() -> QCoro::Task<std::optional<javelin::jmap::api::TransportError>>
        {
            if (eventName.empty() && !eventIdSeen && eventData.empty())
            {
                co_return std::nullopt;
            }

            auto parsed =
                parseEventSourcePushMessage(stream.subscription(), eventName, eventId, eventData);
            const bool parsedProtocolActivity = std::holds_alternative<PushPing>(parsed) ||
                                                std::holds_alternative<StateChangeEvent>(parsed) ||
                                                std::holds_alternative<CalendarAlertEvent>(parsed);
            const auto parsedEventName = eventName;
            const auto parsedEventId = eventId;
            const auto parsedEventData = eventData;
            resetEvent();

            auto outcome = co_await stream.accept(std::move(parsed));
            if (!std::holds_alternative<PushStreamProtocolFailure>(outcome))
                protocolActivityReceived = protocolActivityReceived || parsedProtocolActivity;
            // The block boundary sets the last event id even when nothing is dispatched.
            if (!parsedEventId.empty())
                stream.recordResumeToken(
                    {.mechanism = PushMechanism::EventSource, .value = parsedEventId});
            if (const auto* ping = std::get_if<PushStreamPing>(&outcome))
            {
                activity.setTimeout(pushActivityTimeout(ping->interval));
                qCDebug(logEventSource).noquote()
                    << "server ping interval" << ping->interval.count() << "seconds"
                    << activity.serverBaseUrl();
                co_return std::nullopt;
            }
            if (const auto* error = std::get_if<PushStreamProtocolFailure>(&outcome))
            {
                // A dropped push event is harmless (RFC 8620 §7): the next StateChange or the
                // reconnect catch-up refresh reconciles through /changes.
                qWarning().noquote() << "State-change source ignored an invalid event"
                                     << QString::fromStdString(parsedEventName)
                                     << QString::fromStdString(parsedEventId)
                                     << QString::fromStdString(error->message)
                                     << summarizeBody(QByteArray::fromStdString(parsedEventData));
            }

            co_return std::nullopt;
        };

        while (true)
        {
            if (cancellation.isCancelled())
                co_return stream.summary();
            auto* activeReply = reply.data();
            if (activeReply == nullptr)
            {
                co_return makeTransportError(javelin::jmap::api::TransportErrorCode::Cancelled,
                                             "Event-source reply was destroyed.");
            }

            if (activeReply->error() != QNetworkReply::NoError && activeReply->isFinished())
            {
                qWarning().noquote()
                    << "State-change source network error" << activeReply->url().toString()
                    << activeReply->error() << activeReply->errorString()
                    << activeReply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt()
                    << summarizeBody(activeReply->readAll());
                co_return mapReplyError(*activeReply);
            }

            const auto currentStatusAttribute =
                activeReply->attribute(QNetworkRequest::HttpStatusCodeAttribute);
            const int statusCode =
                currentStatusAttribute.isValid() ? currentStatusAttribute.toInt() : 0;
            if (!responseHeadersValidated && currentStatusAttribute.isValid())
            {
                if (statusCode < 200 || statusCode >= 300)
                {
                    const QByteArray responseBody = activeReply->readAll();
                    qWarning().noquote()
                        << "State-change source HTTP failure" << activeReply->url().toString()
                        << statusCode << summarizeBody(responseBody);
                    co_return makeTransportError(
                        javelin::jmap::api::TransportErrorCode::HttpFailure,
                        activeReply->errorString().toStdString(), statusCode);
                }

                const auto contentType =
                    activeReply->header(QNetworkRequest::ContentTypeHeader).toString();
                if (!contentType.startsWith(QStringLiteral("text/event-stream"),
                                            Qt::CaseInsensitive))
                {
                    co_return makeTransportError(
                        javelin::jmap::api::TransportErrorCode::ResponseDecodingFailed,
                        "Event-source response did not have a text/event-stream content type.",
                        statusCode);
                }
                responseHeadersValidated = true;
                activity.recordActivity();
            }

            if (!activeReply->isFinished() && activeReply->bytesAvailable() == 0)
            {
                const bool ready = co_await qCoro(activeReply).waitForReadyRead(activity.timeout());
                activeReply = reply.data();
                if (activeReply == nullptr)
                {
                    co_return makeTransportError(javelin::jmap::api::TransportErrorCode::Cancelled,
                                                 "Event-source reply was destroyed.");
                }
                if (!ready && !activeReply->isFinished())
                {
                    activeReply->abort();
                    qWarning().noquote()
                        << "State-change source timed out waiting for event-source activity"
                        << activeReply->url().toString();
                    co_return makeTransportError(
                        javelin::jmap::api::TransportErrorCode::NetworkFailure,
                        "Timed out waiting for event-source activity.");
                }

                if (!ready && activeReply->isFinished())
                {
                    const QByteArray chunk = activeReply->readAll();
                    if (!chunk.isEmpty() && responseHeadersValidated)
                        activity.recordActivity();
                    pendingBuffer += chunk;
                }
                else if (ready)
                {
                    const QByteArray chunk = activeReply->readAll();
                    if (!chunk.isEmpty() && responseHeadersValidated)
                        activity.recordActivity();
                    pendingBuffer += chunk;
                }
            }
            else
            {
                const QByteArray chunk = activeReply->readAll();
                if (!chunk.isEmpty() && responseHeadersValidated)
                    activity.recordActivity();
                pendingBuffer += chunk;
            }

            if (!byteOrderMarkChecked)
            {
                static constexpr char byteOrderMark[] = "\xEF\xBB\xBF";
                const QByteArrayView mark{byteOrderMark, 3};
                if (pendingBuffer.size() >= mark.size() || reply->isFinished())
                {
                    if (pendingBuffer.startsWith(mark))
                        pendingBuffer.remove(0, mark.size());
                    byteOrderMarkChecked = true;
                }
                else if (!mark.startsWith(QByteArrayView{pendingBuffer}))
                {
                    byteOrderMarkChecked = true;
                }
            }

            while (byteOrderMarkChecked)
            {
                // Lines end in CRLF, LF, or a lone CR. A CR at the end of the buffered data may be
                // the first half of a CRLF split across reads, so it waits for the next byte unless
                // the stream has ended.
                qsizetype lineEnd = -1;
                for (qsizetype index = 0; index < pendingBuffer.size(); ++index)
                {
                    const char character = pendingBuffer.at(index);
                    if (character == '\n' || character == '\r')
                    {
                        lineEnd = index;
                        break;
                    }
                }
                if (lineEnd < 0)
                {
                    break;
                }
                qsizetype terminatorLength = 1;
                if (pendingBuffer.at(lineEnd) == '\r')
                {
                    if (lineEnd + 1 >= pendingBuffer.size())
                    {
                        if (!reply->isFinished())
                            break;
                    }
                    else if (pendingBuffer.at(lineEnd + 1) == '\n')
                    {
                        terminatorLength = 2;
                    }
                }

                QByteArray line = pendingBuffer.left(lineEnd);
                pendingBuffer.remove(0, lineEnd + terminatorLength);

                if (line.isEmpty())
                {
                    if (const auto error = co_await finalizeEvent(); error.has_value())
                        co_return *error;
                    if (reply == nullptr)
                    {
                        co_return makeTransportError(
                            javelin::jmap::api::TransportErrorCode::Cancelled,
                            "Event-source reply was destroyed.");
                    }
                    continue;
                }

                if (line.startsWith(':'))
                {
                    continue;
                }

                const qsizetype separatorIndex = line.indexOf(':');
                const QByteArray field = separatorIndex >= 0 ? line.left(separatorIndex) : line;
                QByteArray value =
                    separatorIndex >= 0 ? line.mid(separatorIndex + 1) : QByteArray{};
                if (value.startsWith(' '))
                {
                    value.remove(0, 1);
                }

                if (field == "event")
                {
                    eventName = value.toStdString();
                }
                else if (field == "data")
                {
                    if (!eventData.empty())
                    {
                        eventData += '\n';
                    }
                    eventData += value.toStdString();
                }
                else if (field == "id")
                {
                    // An id containing NULL is ignored by the event-stream format.
                    if (!value.contains('\0'))
                    {
                        eventId = value.toStdString();
                        eventIdSeen = true;
                    }
                }
            }

            if (reply->isFinished())
            {
                // An event not terminated by a blank line before the stream ended is incomplete
                // and is discarded, as the event-stream format requires.
                if (!pendingBuffer.isEmpty() || !eventName.empty() || !eventData.empty())
                {
                    qCDebug(logEventSource).noquote()
                        << "discarding an unterminated event at end of stream"
                        << activity.serverBaseUrl();
                }
                pendingBuffer.clear();
                resetEvent();

                if (stream.summary().updateCount > 0 || protocolActivityReceived)
                {
                    qCDebug(logEventSource).noquote()
                        << "healthy event-source stream closed; reconnecting"
                        << activity.serverBaseUrl();
                    co_return stream.summary();
                }

                qWarning().noquote()
                    << "State-change source closed before protocol activity was received"
                    << reply->url().toString() << statusCode << summarizeBody(pendingBuffer);
                co_return makeTransportError(
                    javelin::jmap::api::TransportErrorCode::NetworkFailure,
                    "Event-source connection closed before protocol activity was received.",
                    statusCode > 0 ? std::optional{statusCode} : std::nullopt);
            }
        }
    }

} // namespace javelin::jmap::sync
