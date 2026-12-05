#include "app/undo/CalendarHistoryExecutor.h"

#include "jmap/api/CalendarMethods.h"

#include <utility>

namespace javelin::app::undo
{
    namespace
    {
        [[nodiscard]] HistoryExecutionResult success(CalendarEventHistory history)
        {
            const auto accountId = history.accountId;
            return historySuccess(std::move(history), accountId, {QStringLiteral("CalendarEvent")},
                                  {QStringLiteral("calendar")});
        }

        [[nodiscard]] std::optional<javelin::jmap::calendar::CalendarEvent>
        parseEvent(const CalendarEventHistory& history, const std::optional<std::string>& document)
        {
            if (!document.has_value())
                return std::nullopt;
            const auto parsed =
                javelin::jmap::api::parseCalendarEventDocument(history.accountId, *document);
            return parsed.value;
        }

        [[nodiscard]] std::vector<std::string>
        calendarIds(const javelin::jmap::calendar::CalendarEvent& event)
        {
            std::vector<std::string> result;
            for (const auto& [calendarId, present] : event.calendarIds)
                if (present)
                    result.push_back(calendarId);
            return result;
        }
    } // namespace

    CalendarHistoryExecutor::CalendarHistoryExecutor(CalendarHistoryPort& calendarService)
        : m_calendarService(calendarService)
    {
    }

    QCoro::Task<HistoryExecutionResult>
    CalendarHistoryExecutor::execute(HistoryEntry entry, const HistoryExecutionDirection direction)
    {
        auto* history = std::get_if<CalendarEventHistory>(&entry.payload);
        if (history == nullptr || direction == HistoryExecutionDirection::Recover)
            co_return historyConflict(
                QStringLiteral("The calendar operation requires authoritative reconciliation."));

        const bool undo = direction == HistoryExecutionDirection::Undo;
        const auto operationGroupId = entry.operationGroupId.transform(
            [](const QString& value) { return value.toStdString(); });
        const auto expected =
            parseEvent(*history, undo ? history->afterDocumentJson : history->beforeDocumentJson);
        auto desired =
            parseEvent(*history, undo ? history->beforeDocumentJson : history->afterDocumentJson);
        if ((undo ? history->afterDocumentJson : history->beforeDocumentJson).has_value() !=
                expected.has_value() ||
            (undo ? history->beforeDocumentJson : history->afterDocumentJson).has_value() !=
                desired.has_value())
            co_return historyConflict(QStringLiteral("The calendar history payload is invalid."));

        javelin::jmap::calendar::AuthoritativeCalendarEvent authoritative{
            .state = {},
            .event = std::nullopt,
        };
        auto loaded = m_calendarService.getEffectiveCalendarEvent(history->accountId,
                                                                  history->currentEventId);
        if (const auto* error = std::get_if<javelin::jmap::OperationError>(&loaded))
            co_return historyFailure(*error);
        authoritative =
            std::get<javelin::jmap::calendar::AuthoritativeCalendarEvent>(std::move(loaded));

        if (expected.has_value())
        {
            if (!authoritative.event.has_value() || !history->currentEventId.has_value())
                co_return historyConflict(
                    QStringLiteral("The calendar event is no longer available on the server."));
            if (!javelin::jmap::api::calendarEventWritablePropertiesEqual(*authoritative.event,
                                                                          *expected))
                co_return historyConflict(
                    QStringLiteral("The calendar event changed on another client."));
        }
        else if (authoritative.event.has_value())
            co_return historyConflict(
                QStringLiteral("A calendar event exists where this history expected none."));

        const auto origin = undo ? CommandOrigin::Undo : CommandOrigin::Redo;
        if (!desired.has_value())
        {
            if (!history->currentEventId.has_value())
                co_return historyConflict(
                    QStringLiteral("The calendar event identity is unavailable."));
            auto removed = co_await m_calendarService.deleteCalendarEvent(
                history->connectionId,
                {
                    .accountId = history->accountId,
                    .eventId = *history->currentEventId,
                    .calendarIds = calendarIds(*expected),
                    .operationGroupId = operationGroupId,
                    .ifInState = authoritative.state,
                },
                origin);
            if (const auto* error = std::get_if<javelin::jmap::OperationError>(&removed))
                co_return historyFailure(*error);
            history->currentEventId = std::nullopt;
            co_return success(*history);
        }

        desired->accountId = history->accountId;
        auto acceptedEvent = *desired;
        if (authoritative.event.has_value())
        {
            desired->id = *history->currentEventId;
            acceptedEvent.id = *history->currentEventId;
            auto updated = co_await m_calendarService.updateCalendarEvent(
                history->connectionId,
                {
                    .accountId = history->accountId,
                    .event = std::move(*desired),
                    .base = *authoritative.event,
                    .operationGroupId = operationGroupId,
                    .ifInState = authoritative.state,
                    .materialization = std::nullopt,
                },
                origin);
            if (const auto* error = std::get_if<javelin::jmap::OperationError>(&updated))
                co_return historyFailure(*error);
        }
        else
        {
            desired->id.clear();
            auto created = co_await m_calendarService.createCalendarEvent(
                history->connectionId,
                {
                    .accountId = history->accountId,
                    .event = std::move(*desired),
                    .operationGroupId = operationGroupId,
                    .ifInState = authoritative.state.empty() ? std::nullopt
                                                             : std::optional{authoritative.state},
                    .materialization = std::nullopt,
                },
                origin);
            if (const auto* error = std::get_if<javelin::jmap::OperationError>(&created))
                co_return historyFailure(*error);
            const auto& summary = std::get<javelin::jmap::calendar::CommittedMutation>(created);
            if (!summary.createdId.has_value())
                co_return historyConflict(
                    QStringLiteral("The recreated calendar event has no server identity."));
            history->currentEventId = summary.createdId;
            acceptedEvent.id = *summary.createdId;
        }
        const auto acceptedDocument =
            javelin::jmap::api::serializeCalendarEventDocument(acceptedEvent);
        if (!acceptedDocument.has_value())
            co_return historyConflict(
                QStringLiteral("The accepted calendar event could not be serialized."));
        if (undo)
            history->beforeDocumentJson = *acceptedDocument;
        else
            history->afterDocumentJson = *acceptedDocument;
        co_return success(*history);
    }
} // namespace javelin::app::undo
