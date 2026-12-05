#include "jmap/contacts/AddressBookMutationJournal.h"

#include "jmap/sync/TypedMutationRecord.h"

template <> struct glz::meta<javelin::jmap::contacts::AddressBookMutationKind>
{
    using enum javelin::jmap::contacts::AddressBookMutationKind;
    static constexpr auto value =
        glz::enumerate("create", Create, "update", Update, "destroy", Destroy);
};

template <> struct glz::meta<javelin::jmap::contacts::AddressBookMutationRecord>
{
    using T = javelin::jmap::contacts::AddressBookMutationRecord;
    static constexpr auto value = glz::object(
        "kind", &T::kind, "creationId", &T::creationId, "requestedDocument", &T::requestedDocument,
        "baseDocument", &T::baseDocument, "projectedDocument", &T::projectedDocument);
};

template <>
struct javelin::jmap::sync::MutationRecordTraits<javelin::jmap::contacts::AddressBookMutationRecord>
{
    static constexpr std::string_view dataType = "AddressBook";
    static constexpr std::string_view mutationKind = "address_book_set";
};

namespace javelin::jmap::contacts
{
    AddressBookMutationJournal::AddressBookMutationJournal(cache::DatabaseConnection& connection,
                                                           cache::ContactRepository& contacts)
        : m_connection(connection), m_contacts(contacts), m_journal(connection)
    {
    }

    std::optional<cache::DatabaseError>
    AddressBookMutationJournal::queue(const std::vector<AddressBookMutationRecord>& records,
                                      const std::vector<api::AddressBook>& projectedBooks,
                                      const std::string_view state)
    {
        const auto account = sync::sharedAccount<AddressBookMutationRecord>(records);
        if (const auto* error = std::get_if<cache::DatabaseError>(&account))
            return *error;
        const auto& accountId = std::get<std::string>(account);
        auto transactionResult = sync::MutationProjectionTransaction::begin(
            m_connection, QStringLiteral("Project AddressBook mutations"));
        if (const auto* error = std::get_if<cache::DatabaseError>(&transactionResult))
            return *error;
        auto transaction =
            std::get<sync::MutationProjectionTransaction>(std::move(transactionResult));
        if (const auto error = sync::appendRecords<AddressBookMutationRecord>(transaction, records))
            return error;
        if (const auto error = m_contacts.replaceAddressBooks(transaction.cacheTransaction(),
                                                              accountId, projectedBooks, state))
            return error;
        if (const auto error = transaction.commit())
            return error;
        m_contacts.notifyChanged(accountId);
        return std::nullopt;
    }

    std::variant<std::vector<AddressBookMutationRecord>, cache::DatabaseError>
    AddressBookMutationJournal::listForAddressBook(const std::string_view accountId,
                                                   const std::string_view addressBookId) const
    {
        return sync::fromJournalRecords<AddressBookMutationRecord>(m_journal.listForObject(
            sync::journalDomain<AddressBookMutationRecord>(accountId), addressBookId));
    }

    std::variant<std::vector<AddressBookMutationRecord>, cache::DatabaseError>
    AddressBookMutationJournal::listActive(const std::string_view accountId) const
    {
        return sync::fromJournalRecords<AddressBookMutationRecord>(
            m_journal.listActive(sync::journalDomain<AddressBookMutationRecord>(accountId)));
    }

    std::optional<cache::DatabaseError>
    AddressBookMutationJournal::transition(const std::vector<AddressBookMutationRecord>& records,
                                           const sync::MutationStatus status,
                                           const std::optional<std::string_view> acceptedState,
                                           const std::optional<std::string_view> errorJson)
    {
        return sync::transitionRecords<AddressBookMutationRecord>(m_connection, records, status,
                                                                  acceptedState, errorJson);
    }
} // namespace javelin::jmap::contacts
