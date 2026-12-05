#include "jmap/contacts/ContactMutationJournal.h"

#include "jmap/contacts/ContactTypes.h"

#include "jmap/sync/TypedMutationRecord.h"

template <> struct glz::meta<javelin::jmap::contacts::ContactMutationKind>
{
    using enum javelin::jmap::contacts::ContactMutationKind;
    static constexpr auto value =
        glz::enumerate("create", Create, "update", Update, "destroy", Destroy);
};

template <> struct glz::meta<javelin::jmap::contacts::ContactMutationRecord>
{
    using T = javelin::jmap::contacts::ContactMutationRecord;
    static constexpr auto value = glz::object(
        "kind", &T::kind, "creationId", &T::creationId, "requestedDocument", &T::requestedDocument,
        "baseDocument", &T::baseDocument, "projectedDocument", &T::projectedDocument);
};

template <>
struct javelin::jmap::sync::MutationRecordTraits<javelin::jmap::contacts::ContactMutationRecord>
{
    static constexpr std::string_view dataType = "ContactCard";
    static constexpr std::string_view mutationKind = "contact_card_patch";
};

#include <algorithm>
#include <array>

namespace javelin::jmap::contacts
{
    ContactMutationJournal::ContactMutationJournal(cache::DatabaseConnection& connection,
                                                   cache::ContactRepository& contacts)
        : m_connection(connection), m_contacts(contacts), m_journal(connection)
    {
    }

    std::optional<cache::DatabaseError>
    ContactMutationJournal::queue(const std::vector<ContactMutationRecord>& records,
                                  const std::vector<ContactSummary>& projectedContacts,
                                  const std::span<const std::string> destroyedIds)
    {
        if (records.empty())
        {
            return cache::DatabaseError{
                .code = cache::DatabaseErrorCode::QueryFailed,
                .message = QStringLiteral("A ContactCard projection requires mutation records."),
            };
        }
        const std::array projections{ContactProjection{
            .accountId = records.front().accountId,
            .contacts = projectedContacts,
            .destroyedIds = {destroyedIds.begin(), destroyedIds.end()},
        }};
        return queueGroup(records, projections);
    }

    std::optional<cache::DatabaseError>
    ContactMutationJournal::queueGroup(const std::vector<ContactMutationRecord>& records,
                                       const std::span<const ContactProjection> projections)
    {
        if (records.empty())
        {
            return cache::DatabaseError{
                .code = cache::DatabaseErrorCode::QueryFailed,
                .message = QStringLiteral("A ContactCard projection requires mutation records."),
            };
        }
        if (projections.empty() ||
            std::ranges::any_of(records, [](const ContactMutationRecord& record)
                                { return record.accountId.empty(); }) ||
            std::ranges::any_of(projections, [](const ContactProjection& projection)
                                { return projection.accountId.empty(); }))
        {
            return cache::DatabaseError{
                .code = cache::DatabaseErrorCode::QueryFailed,
                .message = QStringLiteral("ContactCard projections require account ids."),
            };
        }
        auto transactionResult = sync::MutationProjectionTransaction::begin(
            m_connection, QStringLiteral("Project ContactCard mutations"));
        if (const auto* error = std::get_if<cache::DatabaseError>(&transactionResult))
        {
            return *error;
        }
        auto transaction =
            std::get<sync::MutationProjectionTransaction>(std::move(transactionResult));
        if (const auto error = sync::appendRecords<ContactMutationRecord>(transaction, records))
            return error;
        for (const auto& projection : projections)
        {
            if (const auto error =
                    m_contacts.projectContacts(transaction.cacheTransaction(), projection.accountId,
                                               projection.contacts, projection.destroyedIds))
            {
                return error;
            }
        }
        if (const auto error = transaction.commit())
        {
            return error;
        }
        for (const auto& projection : projections)
        {
            m_contacts.notifyChanged(projection.accountId);
        }
        return std::nullopt;
    }

    std::variant<std::vector<ContactMutationRecord>, cache::DatabaseError>
    ContactMutationJournal::listForContact(const std::string_view accountId,
                                           const std::string_view contactId) const
    {
        return sync::fromJournalRecords<ContactMutationRecord>(m_journal.listForObject(
            sync::journalDomain<ContactMutationRecord>(accountId), contactId));
    }

    std::variant<std::vector<ContactMutationRecord>, cache::DatabaseError>
    ContactMutationJournal::listActive(const std::string_view accountId) const
    {
        return sync::fromJournalRecords<ContactMutationRecord>(
            m_journal.listActive(sync::journalDomain<ContactMutationRecord>(accountId)));
    }

    std::optional<cache::DatabaseError>
    ContactMutationJournal::transition(const std::vector<ContactMutationRecord>& records,
                                       const sync::MutationStatus status,
                                       const std::optional<std::string_view> acceptedState,
                                       const std::optional<std::string_view> errorJson)
    {
        return sync::transitionRecords<ContactMutationRecord>(m_connection, records, status,
                                                              acceptedState, errorJson);
    }

    std::optional<cache::DatabaseError>
    ContactMutationJournal::restoreRejected(const std::vector<ContactMutationRecord>& records,
                                            const std::optional<std::string_view> errorJson)
    {
        if (records.empty())
        {
            return std::nullopt;
        }
        auto transactionResult = sync::MutationProjectionTransaction::begin(
            m_connection, QStringLiteral("Reject ContactCard mutations"));
        if (const auto* error = std::get_if<cache::DatabaseError>(&transactionResult))
        {
            return *error;
        }
        auto transaction =
            std::get<sync::MutationProjectionTransaction>(std::move(transactionResult));
        std::vector<ContactProjection> projections;
        const auto projectionFor =
            [&projections](const std::string& accountId) -> ContactProjection&
        {
            const auto found =
                std::ranges::find(projections, accountId, &ContactProjection::accountId);
            if (found != projections.end())
                return *found;
            return projections.emplace_back(ContactProjection{
                .accountId = accountId,
                .contacts = {},
                .destroyedIds = {},
            });
        };
        for (const auto& record : records)
        {
            if (const auto error = transaction.transition(
                    record.mutationId, sync::MutationStatus::Rejected, std::nullopt, errorJson))
            {
                return error;
            }
            if (record.baseDocument.has_value())
            {
                const auto summary =
                    summarizeContact(record.accountId, api::ContactCard{
                                                           .id = record.objectId,
                                                           .uid = {},
                                                           .kind = {},
                                                           .document = *record.baseDocument,
                                                       });
                if (!summary.has_value())
                {
                    return cache::DatabaseError{
                        .code = cache::DatabaseErrorCode::QueryFailed,
                        .message =
                            QStringLiteral("Unable to restore a rejected ContactCard mutation."),
                    };
                }
                projectionFor(record.accountId).contacts.push_back(*summary);
            }
            else if (record.kind == ContactMutationKind::Create)
            {
                projectionFor(record.accountId).destroyedIds.push_back(record.objectId);
            }
        }
        for (const auto& projection : projections)
        {
            if (const auto error =
                    m_contacts.projectContacts(transaction.cacheTransaction(), projection.accountId,
                                               projection.contacts, projection.destroyedIds))
            {
                return error;
            }
        }
        std::vector<sync::ConsistencyDomain> domains;
        domains.reserve(projections.size());
        for (const auto& projection : projections)
            domains.push_back(sync::journalDomain<ContactMutationRecord>(projection.accountId));
        if (const auto error = transaction.advance(domains))
            return error;
        if (const auto error = transaction.retireTerminal())
            return error;
        if (const auto error = transaction.commit())
        {
            return error;
        }
        for (const auto& projection : projections)
        {
            m_contacts.notifyChanged(projection.accountId);
        }
        return std::nullopt;
    }
} // namespace javelin::jmap::contacts
