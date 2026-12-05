#include "jmap/calendar/CalendarMutationJournal.h"

#include "jmap/sync/TypedMutationRecord.h"

#include <algorithm>

template <> struct glz::meta<javelin::jmap::calendar::CalendarMutationKind>
{
    using enum javelin::jmap::calendar::CalendarMutationKind;
    static constexpr auto value =
        glz::enumerate("create", Create, "update", Update, "destroy", Destroy);
};

template <> struct glz::meta<javelin::jmap::calendar::CalendarMutationRecord>
{
    using T = javelin::jmap::calendar::CalendarMutationRecord;
    static constexpr auto value = glz::object(
        "kind", &T::kind, "creationId", &T::creationId, "requestedDocument", &T::requestedDocument,
        "baseDocument", &T::baseDocument, "projectedDocument", &T::projectedDocument);
};

template <>
struct javelin::jmap::sync::MutationRecordTraits<javelin::jmap::calendar::CalendarMutationRecord>
{
    static constexpr std::string_view dataType = "CalendarEvent";
    static constexpr std::string_view mutationKind = "calendar_event_set";
};

namespace javelin::jmap::calendar
{
    CalendarMutationJournal::CalendarMutationJournal(cache::DatabaseConnection& connection,
                                                     cache::CalendarRepository& calendar)
        : m_connection(connection), m_calendar(calendar), m_journal(connection)
    {
    }

    std::optional<cache::DatabaseError>
    CalendarMutationJournal::queue(const std::vector<CalendarMutationRecord>& records,
                                   const std::string_view eventState,
                                   const std::vector<CalendarEvent>& projectedEvents,
                                   const std::vector<Occurrence>& nonRecurringOccurrences,
                                   const std::span<const std::string> destroyedIds,
                                   const std::span<const CalendarMutationRecord> superseded)
    {
        const auto account = sync::sharedAccount<CalendarMutationRecord>(records);
        if (const auto* error = std::get_if<cache::DatabaseError>(&account))
            return *error;
        const auto& accountId = std::get<std::string>(account);

        auto transactionResult = sync::MutationProjectionTransaction::begin(
            m_connection, QStringLiteral("Project CalendarEvent mutations"));
        if (const auto* error = std::get_if<cache::DatabaseError>(&transactionResult))
            return *error;
        auto transaction =
            std::get<sync::MutationProjectionTransaction>(std::move(transactionResult));
        std::vector<std::string> removedIds{destroyedIds.begin(), destroyedIds.end()};
        for (const auto& record : superseded)
        {
            if (const auto error = transaction.remove(record.mutationId))
                return error;
            // A superseded create projected its own local event, which the new attempt replaces.
            if (record.kind == CalendarMutationKind::Create)
                removedIds.push_back(record.objectId);
        }
        if (const auto error = sync::appendRecords<CalendarMutationRecord>(transaction, records))
            return error;
        // Destroying an event removes only that event's cached occurrences and window
        // memberships. Keep the owning query windows so unrelated events remain renderable while
        // the mutation is in flight.
        if (const auto error =
                m_calendar.projectEvents(transaction.cacheTransaction(), accountId, eventState,
                                         projectedEvents, nonRecurringOccurrences, removedIds,
                                         cache::CalendarEventStatePersistence::PreserveCursor))
            return error;
        return transaction.commit();
    }

    std::variant<std::vector<CalendarMutationRecord>, cache::DatabaseError>
    CalendarMutationJournal::listForEvent(const std::string_view accountId,
                                          const std::string_view eventId) const
    {
        return sync::fromJournalRecords<CalendarMutationRecord>(m_journal.listForObject(
            sync::journalDomain<CalendarMutationRecord>(accountId), eventId));
    }

    std::variant<std::vector<CalendarMutationRecord>, cache::DatabaseError>
    CalendarMutationJournal::listActive(const std::string_view accountId) const
    {
        return sync::fromJournalRecords<CalendarMutationRecord>(
            m_journal.listActive(sync::journalDomain<CalendarMutationRecord>(accountId)));
    }

    std::optional<cache::DatabaseError>
    CalendarMutationJournal::transition(const std::vector<CalendarMutationRecord>& records,
                                        const sync::MutationStatus status,
                                        const std::optional<std::string_view> acceptedState,
                                        const std::optional<std::string_view> errorJson)
    {
        return sync::transitionRecords<CalendarMutationRecord>(m_connection, records, status,
                                                               acceptedState, errorJson);
    }
} // namespace javelin::jmap::calendar
