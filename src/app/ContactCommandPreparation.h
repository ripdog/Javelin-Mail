#pragma once

#include "app/ContactCommands.h"
#include "jmap/OperationError.h"
#include "jmap/api/ContactsMethods.h"

#include <optional>
#include <string_view>
#include <variant>

namespace javelin::app
{
    using PreparedAddressBookSetRequest =
        std::variant<javelin::jmap::api::AddressBookSetRequest, javelin::jmap::OperationError>;
    using PreparedContactSetRequest =
        std::variant<javelin::jmap::api::ContactCardSetRequest, javelin::jmap::OperationError>;
    using PreparedContactCopyRequest =
        std::variant<javelin::jmap::api::ContactCardCopyRequest, javelin::jmap::OperationError>;

    [[nodiscard]] PreparedAddressBookSetRequest
    prepareAddressBookMutation(AddressBookCommand command);
    // Updates are diffed against the cached document the daemon currently presents, not against
    // the editor's working document, because the working document already carries edits such as
    // photo changes and raw JSON changes that must reach the server.
    [[nodiscard]] PreparedContactSetRequest
    prepareSaveContact(SaveContactCommand command, std::optional<std::string_view> currentDocument);
    [[nodiscard]] PreparedContactSetRequest
    prepareSetContactsStarred(SetContactsStarredCommand command);
    [[nodiscard]] PreparedContactSetRequest prepareDeleteContacts(DeleteContactsCommand command);
    [[nodiscard]] PreparedContactSetRequest
    prepareDeleteContactGroup(DeleteContactGroupCommand command);
    [[nodiscard]] PreparedContactCopyRequest prepareCopyContact(CopyContactCommand command);
    [[nodiscard]] PreparedContactSetRequest prepareCrossConnectionCopy(CopyContactCommand command);
    [[nodiscard]] PreparedContactSetRequest prepareImportContacts(ImportContactsCommand command);
    [[nodiscard]] PreparedContactSetRequest prepareMergeContacts(MergeContactsCommand command);
} // namespace javelin::app
