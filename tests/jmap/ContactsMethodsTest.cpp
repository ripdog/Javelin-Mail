#include "jmap/api/ContactsMethods.h"
#include "jmap/api/PatchObject.h"
#include "jmap/contacts/ContactInterchange.h"
#include "jmap/contacts/ContactTypes.h"

#include <catch2/catch_test_macros.hpp>

TEST_CASE("contacts methods parse address books and preserve complete contact cards",
          "[jmap][contacts][protocol]")
{
    const auto books = javelin::jmap::api::parseAddressBookGetResponse(
        R"({"accountId":"a0x9","state":"~4144","list":[{"id":"book-1","name":"Personal","description":null,"sortOrder":0,"isDefault":true,"isSubscribed":true,"shareWith":null,"myRights":{"mayRead":true,"mayWrite":true,"mayShare":false,"mayDelete":false}}],"notFound":[]})");
    REQUIRE(books.ok());
    REQUIRE(books.value->list.size() == 1);
    CHECK(books.value->list.front().isDefault);
    CHECK(books.value->list.front().myRights.mayWrite);
    const auto bookDocument =
        javelin::jmap::api::serializeAddressBookDocument(books.value->list.front());
    REQUIRE(bookDocument.has_value());
    const auto parsedBook =
        javelin::jmap::api::parseAddressBookDocument("book-projected", *bookDocument);
    REQUIRE(parsedBook.ok());
    CHECK(parsedBook.value->id == "book-projected");
    CHECK(parsedBook.value->name == "Personal");
    CHECK(parsedBook.value->myRights.mayWrite);

    const auto cards = javelin::jmap::api::parseContactCardGetResponse(
        R"({"accountId":"a0x9","state":"c1","list":[{"id":"3","uid":"urn:uuid:3","kind":"individual","addressBookIds":{"book-1":true},"name":{"full":"Joe Bloggs"},"x-company-extension":{"value":42}}],"notFound":[]})");
    REQUIRE(cards.ok());
    REQUIRE(cards.value->list.size() == 1);
    CHECK(cards.value->list.front().uid == "urn:uuid:3");
    CHECK(cards.value->list.front().document.find("x-company-extension") != std::string::npos);
}

TEST_CASE("contacts query supports RFC 9610 filter properties", "[jmap][contacts][protocol]")
{
    javelin::jmap::api::ContactCardQueryFilter filter;
    filter.inAddressBook = "book-1";
    filter.nameGiven = "Joe";
    filter.nameSurname = "Bloggs";
    filter.nameSurname2 = "Smith";
    filter.onlineService = "example";
    javelin::jmap::api::ContactCardQueryRequest request;
    request.accountId = "a0x9";
    request.filter = std::move(filter);
    request.sort.push_back(
        {.property = "name/surname", .isAscending = true, .collation = std::nullopt});
    request.calculateTotal = true;
    const auto json = javelin::jmap::api::serializeContactCardQueryRequest(request);
    REQUIRE(json.has_value());
    CHECK(json->find(R"("name/given":"Joe")") != std::string::npos);
    CHECK(json->find(R"("name/surname2":"Smith")") != std::string::npos);
    CHECK(json->find(R"("onlineService":"example")") != std::string::npos);
}

TEST_CASE("contacts set and copy embed JSContact documents", "[jmap][contacts][protocol]")
{
    javelin::jmap::api::ContactCardSetRequest setRequest;
    setRequest.accountId = "a0x9";
    setRequest.create.emplace("new-1",
                              javelin::jmap::api::ContactDocument{
                                  .json = R"({"uid":"u1","kind":"group","members":{"u2":true}})"});
    const auto setJson = javelin::jmap::api::serializeContactCardSetRequest(setRequest);
    REQUIRE(setJson.has_value());
    CHECK(setJson->find(R"("new-1":{"uid":"u1")") != std::string::npos);
    CHECK(setJson->find(R"("new-1":"{")") == std::string::npos);

    javelin::jmap::api::ContactCardCopyRequest copyRequest;
    copyRequest.fromAccountId = "source";
    copyRequest.accountId = "destination";
    copyRequest.create.emplace("copy-1",
                               javelin::jmap::api::ContactDocument{.json = R"({"id":"card-1"})"});
    copyRequest.onSuccessDestroyOriginal = true;
    copyRequest.destroyFromIfInState = "source-state";
    const auto copyJson = javelin::jmap::api::serializeContactCardCopyRequest(copyRequest);
    REQUIRE(copyJson.has_value());
    CHECK(copyJson->find(R"("onSuccessDestroyOriginal":true)") != std::string::npos);
    CHECK(copyJson->find(R"("destroyFromIfInState":"source-state")") != std::string::npos);
}

TEST_CASE("contacts set responses preserve values, null updates, and errors",
          "[jmap][contacts][protocol]")
{
    const auto response = javelin::jmap::api::parseContactsSetResponse(
        R"({"accountId":"a0x9","oldState":"1","newState":"2","created":{"c1":{"id":"card-1"}},"updated":{"card-2":{"updated":"2026-07-10T00:00:00Z"},"card-3":null},"destroyed":["card-4"],"notCreated":{},"notUpdated":{},"notDestroyed":{"book-1":{"type":"addressBookHasContents","description":"Not empty"}}})");
    REQUIRE(response.ok());
    CHECK(response.value->created.at("c1").json.find("card-1") != std::string::npos);
    REQUIRE(response.value->updated.at("card-2").has_value());
    CHECK(response.value->updated.at("card-2")->json.find("2026-07-10") != std::string::npos);
    CHECK_FALSE(response.value->updated.at("card-3").has_value());
    CHECK(response.value->notDestroyed.at("book-1").json.find("addressBookHasContents") !=
          std::string::npos);
}

TEST_CASE("contact document editing removes immutable ids and retains extensions",
          "[jmap][contacts][document]")
{
    const auto prepared = javelin::jmap::contacts::prepareContactDocument(
        R"({"id":"server-id","uid":"u1","kind":"individual","addressBookIds":{"b1":true},"x-extension":{"answer":42}})",
        false);
    REQUIRE(std::holds_alternative<std::string>(prepared));
    const auto& json = std::get<std::string>(prepared);
    CHECK(json.find("server-id") == std::string::npos);
    CHECK(json.find("x-extension") != std::string::npos);
    CHECK(json.find(R"("@type":"Card")") != std::string::npos);
    CHECK(json.find(R"("version":"1.0")") != std::string::npos);

    const auto defaultKind = javelin::jmap::contacts::prepareContactDocument(
        R"({"@type":"Card","id":"server-id","version":"1.0","uid":"u1","updated":"2026-07-27T03:40:33Z","addressBookIds":{"b1":true},"name":{"full":"Alice"}})",
        true);
    REQUIRE(std::holds_alternative<std::string>(defaultKind));
    const auto& recreatedJson = std::get<std::string>(defaultKind);
    CHECK(recreatedJson.find("server-id") == std::string::npos);
    CHECK(recreatedJson.find(R"("kind":"individual")") != std::string::npos);
    CHECK(recreatedJson.find(R"("version":"1.0")") != std::string::npos);
    CHECK(recreatedJson.find(R"("updated":"2026-07-27T03:40:33Z")") != std::string::npos);

    const auto titleDefault = javelin::jmap::contacts::prepareContactDocument(
        R"({"uid":"u1","addressBookIds":{"b1":true},"titles":{"javelin-1":{"name":"Engineer"}}})",
        false);
    REQUIRE(std::holds_alternative<std::string>(titleDefault));
    CHECK(std::get<std::string>(titleDefault)
              .find(R"("javelin-1":{"kind":"title","name":"Engineer"})") != std::string::npos);

    const auto photo = javelin::jmap::contacts::setContactPhoto(json, "blob-1", "image/png");
    REQUIRE(std::holds_alternative<std::string>(photo));
    CHECK(std::get<std::string>(photo).find("blob-1") != std::string::npos);
    const auto parsedPhoto = javelin::jmap::contacts::contactPhoto(std::get<std::string>(photo));
    REQUIRE(parsedPhoto.has_value());
    CHECK(parsedPhoto->blobId == std::optional<std::string>{"blob-1"});

    const auto replacedPhoto = javelin::jmap::contacts::setContactPhoto(
        R"({"media":{"server-photo":{"kind":"photo","blobId":"old"},"sound":{"kind":"sound","uri":"data:audio/wav;base64,AA=="}}})",
        "blob-2", "image/jpeg");
    REQUIRE(std::holds_alternative<std::string>(replacedPhoto));
    CHECK(std::get<std::string>(replacedPhoto).find("server-photo") != std::string::npos);
    CHECK(std::get<std::string>(replacedPhoto).find("javelin-photo") == std::string::npos);
    CHECK(std::get<std::string>(replacedPhoto).find("sound") != std::string::npos);
    const auto removedPhoto =
        javelin::jmap::contacts::removeContactPhoto(std::get<std::string>(replacedPhoto));
    REQUIRE(std::holds_alternative<std::string>(removedPhoto));
    CHECK(std::get<std::string>(removedPhoto).find("server-photo") == std::string::npos);
    CHECK(std::get<std::string>(removedPhoto).find("sound") != std::string::npos);

    const auto editor = javelin::jmap::contacts::contactEditorData(json);
    REQUIRE(std::holds_alternative<javelin::jmap::contacts::ContactEditorData>(editor));
    auto fields = std::get<javelin::jmap::contacts::ContactEditorData>(editor);
    fields.fullName = "Joe Bloggs";
    fields.organization = "Example Ltd";
    fields.emails = {{.key = {},
                      .value = "joe@example.test",
                      .label = std::nullopt,
                      .preference = std::nullopt,
                      .contexts = {}}};
    fields.phones = {{.key = {},
                      .value = "+64 21 555 0100",
                      .label = std::nullopt,
                      .preference = std::nullopt,
                      .contexts = {}}};
    fields.addresses = {{.key = {},
                         .value = "1 Example Street, Auckland",
                         .label = std::nullopt,
                         .preference = std::nullopt,
                         .contexts = {}}};
    fields.birthday = "--04-15";
    fields.notes = "Met at the JMAP conference.";
    const auto edited = javelin::jmap::contacts::applyContactEditorData(fields, false);
    REQUIRE(std::holds_alternative<std::string>(edited));
    CHECK(std::get<std::string>(edited).find("Joe Bloggs") != std::string::npos);
    CHECK(std::get<std::string>(edited).find("x-extension") != std::string::npos);
    CHECK(std::get<std::string>(edited).find("javelin-birthday") != std::string::npos);
    const auto reparsed = javelin::jmap::contacts::contactEditorData(std::get<std::string>(edited));
    REQUIRE(std::holds_alternative<javelin::jmap::contacts::ContactEditorData>(reparsed));
    CHECK(std::get<javelin::jmap::contacts::ContactEditorData>(reparsed).birthday == "--04-15");
}

TEST_CASE("structured contact fields and unresolved group members survive editing",
          "[jmap][contacts][document]")
{
    const std::string document =
        R"({"id":"g1","uid":"group-uid","kind":"group","addressBookIds":{"b1":true},"name":{"full":"Friends"},"emails":{"email-work":{"address":"old@example.test","label":"Office","pref":7,"contexts":{"work":true},"x-field":"preserved"}},"phones":{"phone-home":{"number":"123","contexts":{"private":true,"voice":true}}},"addresses":{"address-home":{"components":[{"kind":"street","value":"1 Example Street"},{"kind":"locality","value":"Auckland"}],"label":"Home"}},"members":{"known-uid":true,"temporarily-unavailable-uid":true},"x-card":"preserved"})";
    const auto parsed = javelin::jmap::contacts::contactEditorData(document);
    REQUIRE(std::holds_alternative<javelin::jmap::contacts::ContactEditorData>(parsed));
    auto fields = std::get<javelin::jmap::contacts::ContactEditorData>(parsed);
    REQUIRE(fields.emails.size() == 1);
    CHECK(fields.emails.front().key == "email-work");
    CHECK(fields.emails.front().label == std::optional<std::string>{"Office"});
    CHECK(fields.emails.front().preference == std::optional<std::uint32_t>{7});
    CHECK(fields.emails.front().contexts.at("work"));
    REQUIRE(fields.addresses.size() == 1);
    CHECK(fields.addresses.front().value == "1 Example Street, Auckland");
    REQUIRE(fields.members.size() == 2);

    fields.emails.front().value = "new@example.test";
    fields.emails.front().preference = 1;
    fields.members.erase(fields.members.begin());
    const auto edited = javelin::jmap::contacts::applyContactEditorData(fields, false);
    REQUIRE(std::holds_alternative<std::string>(edited));
    const auto& json = std::get<std::string>(edited);
    CHECK(json.find("new@example.test") != std::string::npos);
    CHECK(json.find(R"("pref":1)") != std::string::npos);
    CHECK(json.find("x-field") != std::string::npos);
    CHECK(json.find("x-card") != std::string::npos);
    CHECK(json.find("temporarily-unavailable-uid") != std::string::npos);
    CHECK(json.find("known-uid") == std::string::npos);
}

TEST_CASE("new contact editor documents include the supplied uid", "[jmap][contacts][document]")
{
    const javelin::jmap::contacts::ContactEditorData contact{
        .uid = "fixture-uid",
        .kind = "individual",
        .fullName = "Fixture Contact",
        .organization = {},
        .title = {},
        .emails = {},
        .phones = {},
        .addresses = {},
        .members = {},
        .birthday = {},
        .notes = {},
        .addressBookIds = {"book-1"},
        .document = "{}",
    };
    const auto created = javelin::jmap::contacts::applyContactEditorData(contact, true);
    REQUIRE(std::holds_alternative<std::string>(created));
    CHECK(std::get<std::string>(created).find(R"("uid":"fixture-uid")") != std::string::npos);
}

TEST_CASE("clearing structured contact fields removes their map entries",
          "[jmap][contacts][document]")
{
    const std::string document =
        R"({"id":"c1","uid":"contact-uid","kind":"individual","addressBookIds":{"b1":true},"name":{"full":"Fixture"},"emails":{"work":{"address":"old@example.test"}},"phones":{"mobile":{"number":"123"}},"addresses":{"home":{"full":"1 Test Street"}}})";
    const auto parsed = javelin::jmap::contacts::contactEditorData(document);
    REQUIRE(std::holds_alternative<javelin::jmap::contacts::ContactEditorData>(parsed));
    auto fields = std::get<javelin::jmap::contacts::ContactEditorData>(parsed);
    REQUIRE(fields.emails.size() == 1);
    REQUIRE(fields.phones.size() == 1);
    REQUIRE(fields.addresses.size() == 1);
    fields.emails.front().value.clear();
    fields.phones.front().value.clear();
    fields.addresses.front().value.clear();

    const auto edited = javelin::jmap::contacts::applyContactEditorData(fields, false);
    REQUIRE(std::holds_alternative<std::string>(edited));
    const auto& editedJson = std::get<std::string>(edited);
    CHECK(editedJson.find(R"("emails")") == std::string::npos);
    CHECK(editedJson.find(R"("phones")") == std::string::npos);
    CHECK(editedJson.find(R"("addresses")") == std::string::npos);

    const auto patch = javelin::jmap::api::makePatchObject(document, editedJson);
    REQUIRE(std::holds_alternative<std::string>(patch));
    const auto projected =
        javelin::jmap::api::applyPatchObject(document, std::get<std::string>(patch));
    REQUIRE(std::holds_alternative<std::string>(projected));
    CHECK(std::get<std::string>(projected) == editedJson);
}

TEST_CASE("saving an unchanged contact editor keeps data the editor does not show",
          "[jmap][contacts][document]")
{
    const std::string document =
        R"({"uid":"u","kind":"individual","addressBookIds":{"b":true},"name":{"full":"A"},"organizations":{"o1":{"name":"X"},"o2":{"name":"Y"}},"notes":{"n1":{"note":"a"},"n2":{"note":"b"}},"anniversaries":{"w":{"kind":"wedding","date":{"@type":"PartialDate","year":2001,"month":6,"day":1}}},"addresses":{"home":{"components":[{"kind":"locality","value":"Auckland"}]}}})";
    const auto parsed = javelin::jmap::contacts::contactEditorData(document);
    REQUIRE(std::holds_alternative<javelin::jmap::contacts::ContactEditorData>(parsed));
    auto fields = std::get<javelin::jmap::contacts::ContactEditorData>(parsed);

    const auto unchanged = javelin::jmap::contacts::applyContactEditorData(fields, false);
    REQUIRE(std::holds_alternative<std::string>(unchanged));
    const auto unchangedPatch =
        javelin::jmap::api::makePatchObject(document, std::get<std::string>(unchanged));
    REQUIRE(std::holds_alternative<std::string>(unchangedPatch));
    CHECK(std::get<std::string>(unchangedPatch) == "{}");

    // Editing the shown note and adding a birthday leaves the second note and the wedding date.
    fields.notes = "edited";
    fields.birthday = "1985-04-12";
    const auto edited = javelin::jmap::contacts::applyContactEditorData(fields, false);
    REQUIRE(std::holds_alternative<std::string>(edited));
    const auto patch = javelin::jmap::api::makePatchObject(document, std::get<std::string>(edited));
    REQUIRE(std::holds_alternative<std::string>(patch));
    const auto& patchJson = std::get<std::string>(patch);
    CHECK(patchJson.find("notes/n1/note") != std::string::npos);
    CHECK(patchJson.find("n2") == std::string::npos);
    CHECK(patchJson.find("o2") == std::string::npos);
    CHECK(patchJson.find("anniversaries/w") == std::string::npos);
    CHECK(patchJson.find(R"("anniversaries":null)") == std::string::npos);

    // Clearing the shown organization removes that entry alone.
    fields.organization.clear();
    const auto cleared = javelin::jmap::contacts::applyContactEditorData(fields, false);
    REQUIRE(std::holds_alternative<std::string>(cleared));
    const auto& clearedJson = std::get<std::string>(cleared);
    CHECK(clearedJson.find(R"("o1")") == std::string::npos);
    CHECK(clearedJson.find(R"("o2":{"name":"Y"})") != std::string::npos);
}

TEST_CASE("contacts with a timestamp birth date remain editable", "[jmap][contacts][document]")
{
    const std::string document =
        R"({"uid":"u","kind":"individual","addressBookIds":{"b":true},"name":{"full":"A"},"anniversaries":{"b":{"kind":"birth","date":{"@type":"Timestamp","utc":"1985-04-12T00:00:00Z"}}}})";
    const auto parsed = javelin::jmap::contacts::contactEditorData(document);
    REQUIRE(std::holds_alternative<javelin::jmap::contacts::ContactEditorData>(parsed));
    auto fields = std::get<javelin::jmap::contacts::ContactEditorData>(parsed);
    fields.fullName = "B";
    const auto edited = javelin::jmap::contacts::applyContactEditorData(fields, false);
    REQUIRE(std::holds_alternative<std::string>(edited));
    CHECK(std::get<std::string>(edited).find("1985-04-12T00:00:00Z") != std::string::npos);
}

TEST_CASE("renaming a contact replaces stale name components", "[jmap][contacts][document]")
{
    const std::string document =
        R"({"uid":"u","addressBookIds":{"b":true},"name":{"components":[{"kind":"given","value":"Joe"},{"kind":"surname","value":"Bloggs"}],"isOrdered":true}})";
    const auto parsed = javelin::jmap::contacts::contactEditorData(document);
    REQUIRE(std::holds_alternative<javelin::jmap::contacts::ContactEditorData>(parsed));
    auto fields = std::get<javelin::jmap::contacts::ContactEditorData>(parsed);
    CHECK(fields.fullName == "Joe Bloggs");

    const auto unchanged = javelin::jmap::contacts::applyContactEditorData(fields, false);
    REQUIRE(std::holds_alternative<std::string>(unchanged));
    CHECK(std::get<std::string>(unchanged).find("Bloggs") != std::string::npos);
    CHECK(std::get<std::string>(unchanged).find(R"("full")") == std::string::npos);

    fields.fullName = "Joe Smith";
    const auto renamed = javelin::jmap::contacts::applyContactEditorData(fields, false);
    REQUIRE(std::holds_alternative<std::string>(renamed));
    CHECK(std::get<std::string>(renamed).find("Bloggs") == std::string::npos);
    CHECK(std::get<std::string>(renamed).find(R"("full":"Joe Smith")") != std::string::npos);
}

TEST_CASE("contact group documents and membership patches preserve RFC paths",
          "[jmap][contacts][groups]")
{
    const auto document =
        javelin::jmap::contacts::createContactGroupDocument("Project Team", "group-uid", "book-1");
    REQUIRE(std::holds_alternative<std::string>(document));
    const auto& json = std::get<std::string>(document);
    CHECK(json.find(R"("kind":"group")") != std::string::npos);
    CHECK(json.find(R"("members":{})") != std::string::npos);
    CHECK(json.find(R"("@type":"Card")") != std::string::npos);
    CHECK(json.find(R"("version":"1.0")") != std::string::npos);

    const auto add = javelin::jmap::contacts::contactGroupMembershipPatch("member/with~path", true);
    REQUIRE(std::holds_alternative<std::string>(add));
    CHECK(std::get<std::string>(add).find(R"("members/member~1with~0path":true)") !=
          std::string::npos);
    const auto projected = javelin::jmap::api::applyPatchObject(json, std::get<std::string>(add));
    REQUIRE(std::holds_alternative<std::string>(projected));
    CHECK(std::get<std::string>(projected).find(R"("member/with~path":true)") != std::string::npos);

    const auto remove =
        javelin::jmap::contacts::contactGroupMembershipPatch("member/with~path", false);
    REQUIRE(std::holds_alternative<std::string>(remove));
    const auto removed = javelin::jmap::api::applyPatchObject(std::get<std::string>(projected),
                                                              std::get<std::string>(remove));
    REQUIRE(std::holds_alternative<std::string>(removed));
    CHECK(std::get<std::string>(removed).find("member/with~path") == std::string::npos);

    const std::vector<std::string> members{"one", "two/with~path"};
    const auto addMany = javelin::jmap::contacts::contactGroupMembershipPatch(members, true);
    REQUIRE(std::holds_alternative<std::string>(addMany));
    CHECK(std::get<std::string>(addMany).find(R"("members/one":true)") != std::string::npos);
    CHECK(std::get<std::string>(addMany).find(R"("members/two~1with~0path":true)") !=
          std::string::npos);

    // A group created elsewhere may have no members map; a members/<uid> path would be invalid.
    const std::string withoutMembers =
        R"({"uid":"uid-group-1","kind":"group","addressBookIds":{"book-1":true},"name":{"full":"Friends"}})";
    const std::vector<std::string> first{"uid-card-1"};
    const auto initial =
        javelin::jmap::contacts::contactGroupMembershipPatch(withoutMembers, first, true);
    REQUIRE(std::holds_alternative<std::string>(initial));
    CHECK(std::get<std::string>(initial) == R"({"members":{"uid-card-1":true}})");
    const auto withMembers =
        javelin::jmap::contacts::contactGroupMembershipPatch(json, first, true);
    REQUIRE(std::holds_alternative<std::string>(withMembers));
    CHECK(std::get<std::string>(withMembers) == R"({"members/uid-card-1":true})");
}

TEST_CASE("contact action rights require every membership to be writable",
          "[jmap][contacts][rights]")
{
    const std::vector books{
        javelin::jmap::api::AddressBook{
            .id = "writable",
            .name = "Writable",
            .description = std::nullopt,
            .sortOrder = 0,
            .isDefault = true,
            .isSubscribed = true,
            .shareWith = std::nullopt,
            .myRights = {.mayRead = true, .mayWrite = true, .mayShare = false, .mayDelete = false}},
        javelin::jmap::api::AddressBook{.id = "shared-read-only",
                                        .name = "Shared",
                                        .description = std::nullopt,
                                        .sortOrder = 1,
                                        .isDefault = false,
                                        .isSubscribed = true,
                                        .shareWith = std::nullopt,
                                        .myRights = {.mayRead = true,
                                                     .mayWrite = false,
                                                     .mayShare = false,
                                                     .mayDelete = false}},
    };
    const std::vector writableMembership{std::string{"writable"}};
    const auto writable =
        javelin::jmap::contacts::contactActionRights(false, books, writableMembership);
    CHECK(writable.mayCreate);
    CHECK(writable.mayModify);
    CHECK(writable.mayDestroy);

    const std::vector mixedMembership{std::string{"writable"}, std::string{"shared-read-only"}};
    const auto mixed = javelin::jmap::contacts::contactActionRights(false, books, mixedMembership);
    CHECK(mixed.mayCreate);
    CHECK_FALSE(mixed.mayModify);
    CHECK_FALSE(mixed.mayDestroy);

    const auto readOnlyAccount =
        javelin::jmap::contacts::contactActionRights(true, books, writableMembership);
    CHECK_FALSE(readOnlyAccount.mayCreate);
    CHECK_FALSE(readOnlyAccount.mayModify);
    CHECK_FALSE(readOnlyAccount.mayDestroy);
}

TEST_CASE("duplicate detection links contacts by normalized email or phone",
          "[jmap][contacts][duplicates]")
{
    const auto contact = [](std::string id, std::string email, std::string phone)
    {
        return javelin::jmap::contacts::ContactSummary{
            .accountId = "a1",
            .id = id,
            .uid = "uid-" + id,
            .kind = "individual",
            .displayName = id,
            .organization = std::nullopt,
            .emails = {{.key = "email",
                        .address = email,
                        .label = std::nullopt,
                        .preference = std::nullopt,
                        .contexts = {}}},
            .addressBookIds = {"book"},
            .isImportant = false,
            .document = R"({"uid":"uid-)" + id +
                        R"(","kind":"individual","phones":{"phone":{"number":")" + phone +
                        R"("}}})"};
    };
    const std::vector contacts{contact("one", "Same@Example.test", "021 111 111"),
                               contact("two", "same@example.test", "+64 22 222 222"),
                               contact("three", "other@example.test", "(021) 111-111")};
    const auto groups = javelin::jmap::contacts::findDuplicateContacts(contacts);
    REQUIRE(groups.size() == 1);
    CHECK(groups.front().contactIds.size() == 3);
}

TEST_CASE("contact merge preserves primary identity and both contacts' data",
          "[jmap][contacts][duplicates]")
{
    const auto merged = javelin::jmap::contacts::mergeContactDocuments(
        R"({"id":"primary-id","uid":"primary-uid","kind":"individual","name":{"full":"Primary"},"addressBookIds":{"one":true},"emails":{"email":{"address":"primary@example.test"}},"x-primary":true})",
        R"({"id":"duplicate-id","uid":"duplicate-uid","kind":"individual","name":{"full":"Duplicate"},"addressBookIds":{"one":true,"two":true},"emails":{"email":{"address":"duplicate@example.test"}},"phones":{"phone":{"number":"123"}},"x-duplicate":true})");
    REQUIRE(std::holds_alternative<std::string>(merged));
    const auto& json = std::get<std::string>(merged);
    CHECK(json.find("primary-id") == std::string::npos);
    CHECK(json.find("primary-uid") != std::string::npos);
    CHECK(json.find("duplicate-uid") == std::string::npos);
    CHECK(json.find("primary@example.test") != std::string::npos);
    CHECK(json.find("duplicate@example.test") != std::string::npos);
    CHECK(json.find(R"("one":true)") != std::string::npos);
    CHECK(json.find(R"("two":true)") != std::string::npos);
    CHECK(json.find("one-merged") == std::string::npos);
    CHECK(json.find("x-primary") != std::string::npos);
    CHECK(json.find("x-duplicate") != std::string::npos);
}

TEST_CASE("vCard import and export preserve typed contact fields", "[jmap][contacts][vcard]")
{
    const auto imported = javelin::jmap::contacts::importVCards(
        "BEGIN:VCARD\r\nVERSION:4.0\r\nUID:u1\r\nFN:Joe Bloggs\r\nORG:Example Ltd\r\n"
        "EMAIL;TYPE=work;PREF=1;LABEL=Office:joe@example.test\r\n"
        "TEL;TYPE=home:+64 21 555 0100\r\nADR;TYPE=home;LABEL=1 Example Street:;;;;;;\r\n"
        "MEMBER:urn:uuid:member-uid\r\nNOTE:Line one\\nLine two\r\nEND:VCARD\r\n");
    REQUIRE(
        std::holds_alternative<std::vector<javelin::jmap::contacts::ContactEditorData>>(imported));
    const auto& contact =
        std::get<std::vector<javelin::jmap::contacts::ContactEditorData>>(imported).front();
    CHECK(contact.uid == "u1");
    CHECK(contact.organization == "Example Ltd");
    REQUIRE(contact.emails.size() == 1);
    CHECK(contact.emails.front().preference == std::optional<std::uint32_t>{1});
    CHECK(contact.emails.front().contexts.at("work"));
    CHECK(contact.emails.front().label == std::optional<std::string>{"Office"});
    CHECK(contact.notes == "Line one\nLine two");
    REQUIRE(contact.addresses.size() == 1);
    CHECK(contact.addresses.front().value == "1 Example Street");
    CHECK(contact.members == std::vector<std::string>{"member-uid"});
    const auto exported = javelin::jmap::contacts::exportVCard(contact);
    CHECK(exported.find("VERSION:4.0") != std::string::npos);
    CHECK(exported.find("EMAIL;TYPE=work;PREF=1;LABEL=Office:joe@example.test") !=
          std::string::npos);
    const auto document =
        javelin::jmap::contacts::importedContactDocument(contact, "book-1", "fallback-uid");
    REQUIRE(std::holds_alternative<std::string>(document));
    CHECK(std::get<std::string>(document).find(R"("uid":"u1")") != std::string::npos);
    CHECK(std::get<std::string>(document).find(R"("book-1":true)") != std::string::npos);
}

TEST_CASE("contact starring preserves document extensions and removes legacy importance",
          "[jmap][contacts][document]")
{
    const auto starred = javelin::jmap::contacts::setContactStarred(
        R"({"id":"server-id","uid":"u1","kind":"individual","keywords":{"important":true,"other":true},"x-extension":{"answer":42}})",
        true);
    REQUIRE(std::holds_alternative<std::string>(starred));
    const auto& starredJson = std::get<std::string>(starred);
    CHECK(starredJson.find("server-id") == std::string::npos);
    CHECK(starredJson.find(R"("starred":true)") != std::string::npos);
    CHECK(starredJson.find("x-extension") != std::string::npos);

    const auto unstarred = javelin::jmap::contacts::setContactStarred(starredJson, false);
    REQUIRE(std::holds_alternative<std::string>(unstarred));
    const auto& unstarredJson = std::get<std::string>(unstarred);
    CHECK(unstarredJson.find("starred") == std::string::npos);
    CHECK(unstarredJson.find("important") == std::string::npos);
    CHECK(unstarredJson.find(R"("other":true)") != std::string::npos);
}

TEST_CASE("contact set and copy requests keep their wire JSON", "[jmap][contacts][protocol][wire]")
{
    using namespace javelin::jmap::api;
    AddressBookSetRequest addressBooks;
    addressBooks.accountId = "a1";
    addressBooks.ifInState = "book-state";
    addressBooks.update.emplace("b1", ContactDocument{.json = R"({"name":"Work"})"});
    addressBooks.destroy = {"b2"};
    addressBooks.onDestroyRemoveContents = true;
    addressBooks.onSuccessSetIsDefault = "b1";
    const auto addressBooksJson = serializeAddressBookSetRequest(addressBooks);
    REQUIRE(addressBooksJson.has_value());
    CHECK(
        *addressBooksJson ==
        R"({"accountId":"a1","ifInState":"book-state","create":{},"update":{"b1":{"name":"Work"}},"destroy":["b2"],"onDestroyRemoveContents":true,"onSuccessSetIsDefault":"b1"})");

    ContactCardSetRequest cards;
    cards.accountId = "a1";
    cards.create.emplace("new-1", ContactDocument{.json = R"({"uid":"u1"})"});
    const auto cardsJson = serializeContactCardSetRequest(cards);
    REQUIRE(cardsJson.has_value());
    CHECK(*cardsJson ==
          R"({"accountId":"a1","create":{"new-1":{"uid":"u1"}},"update":{},"destroy":[]})");

    ContactCardCopyRequest copy;
    copy.fromAccountId = "a1";
    copy.accountId = "a2";
    copy.ifInState = "card-state";
    copy.create.emplace("c1", ContactDocument{.json = R"({"id":"card-1"})"});
    const auto copyJson = serializeContactCardCopyRequest(copy);
    REQUIRE(copyJson.has_value());
    CHECK(
        *copyJson ==
        R"({"fromAccountId":"a1","accountId":"a2","ifInState":"card-state","create":{"c1":{"id":"card-1"}},"onSuccessDestroyOriginal":false})");
}
