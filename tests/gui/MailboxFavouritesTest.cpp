#include "gui/mailboxes/MailboxFavourites.h"
#include "gui/mailboxes/MailboxSelection.h"
#include "gui/mailboxes/MailboxTreeModel.h"

#include <catch2/catch_test_macros.hpp>

#include <QStandardItem>
#include <QStandardItemModel>

using javelin::gui::mailboxes::FavouriteMailbox;
using javelin::protocol::MailboxSelectionSettings;

TEST_CASE("adding favourites keeps the persisted selection normalized", "[gui][mailbox][favourite]")
{
    std::vector<MailboxSelectionSettings> favourites;
    favourites = javelin::gui::mailboxes::withFavouriteMailbox(
        std::move(favourites), QStringLiteral("account-2"), QStringLiteral("receipts"), true);
    favourites = javelin::gui::mailboxes::withFavouriteMailbox(
        std::move(favourites), QStringLiteral("account-1"), QStringLiteral("projects"), true);
    favourites = javelin::gui::mailboxes::withFavouriteMailbox(
        std::move(favourites), QStringLiteral("account-1"), QStringLiteral("inbox"), true);
    favourites = javelin::gui::mailboxes::withFavouriteMailbox(
        std::move(favourites), QStringLiteral("account-1"), QStringLiteral("inbox"), true);

    CHECK(favourites == std::vector<MailboxSelectionSettings>{
                            {.accountId = QStringLiteral("account-1"),
                             .mailboxIds = {QStringLiteral("inbox"), QStringLiteral("projects")}},
                            {.accountId = QStringLiteral("account-2"),
                             .mailboxIds = {QStringLiteral("receipts")}}});
    CHECK(javelin::gui::mailboxes::favouriteMailboxSet(favourites) ==
          std::set<FavouriteMailbox>{{.accountId = "account-1", .mailboxId = "inbox"},
                                     {.accountId = "account-1", .mailboxId = "projects"},
                                     {.accountId = "account-2", .mailboxId = "receipts"}});
}

TEST_CASE("removing the last favourite of an account drops its selection",
          "[gui][mailbox][favourite]")
{
    std::vector<MailboxSelectionSettings> favourites{
        {.accountId = QStringLiteral("account-1"), .mailboxIds = {QStringLiteral("inbox")}},
        {.accountId = QStringLiteral("account-2"), .mailboxIds = {QStringLiteral("receipts")}}};

    favourites = javelin::gui::mailboxes::withFavouriteMailbox(
        std::move(favourites), QStringLiteral("account-1"), QStringLiteral("inbox"), false);
    CHECK(favourites ==
          std::vector<MailboxSelectionSettings>{{.accountId = QStringLiteral("account-2"),
                                                 .mailboxIds = {QStringLiteral("receipts")}}});

    const auto unchanged = javelin::gui::mailboxes::withFavouriteMailbox(
        favourites, QStringLiteral("account-3"), QStringLiteral("inbox"), false);
    CHECK(unchanged == favourites);
}

TEST_CASE("favourite shortcuts never satisfy canonical mailbox lookups",
          "[gui][mailbox][favourite]")
{
    using Model = javelin::gui::mailboxes::MailboxTreeModel;
    QStandardItemModel model;
    auto* favourites = new QStandardItem(QStringLiteral("Favorites"));
    favourites->setData(QString{}, Model::AccountIdRole);
    auto* shortcut = new QStandardItem(QStringLiteral("Inbox"));
    shortcut->setData(QStringLiteral("account"), Model::AccountIdRole);
    shortcut->setData(QStringLiteral("inbox"), Model::MailboxIdRole);
    shortcut->setData(QStringLiteral("inbox"), Model::MailboxRoleRole);
    shortcut->setData(true, Model::FavouriteShortcutRole);
    favourites->appendRow(shortcut);
    model.appendRow(favourites);

    auto* account = new QStandardItem(QStringLiteral("Account"));
    account->setData(QStringLiteral("account"), Model::AccountIdRole);
    account->setData(QString{}, Model::MailboxIdRole);
    auto* inbox = new QStandardItem(QStringLiteral("Inbox"));
    inbox->setData(QStringLiteral("account"), Model::AccountIdRole);
    inbox->setData(QStringLiteral("inbox"), Model::MailboxIdRole);
    inbox->setData(QStringLiteral("inbox"), Model::MailboxRoleRole);
    account->appendRow(inbox);
    model.appendRow(account);

    const std::optional<QString> inboxId{QStringLiteral("inbox")};
    const auto found = javelin::gui::mailboxes::findMailboxIndexForSelection(
        model, QStringLiteral("account"), inboxId);
    CHECK(found == model.indexFromItem(inbox));
    CHECK(javelin::gui::mailboxes::findMailboxIndexForRole(model, QStringLiteral("account"),
                                                           QStringLiteral("inbox")) ==
          model.indexFromItem(inbox));

    // A shortcut the user activated still represents the selection, so views keep it current.
    CHECK(javelin::gui::mailboxes::indexRepresentsSelection(model.indexFromItem(shortcut),
                                                            QStringLiteral("account"), inboxId));
    CHECK_FALSE(javelin::gui::mailboxes::indexRepresentsSelection(
        model.indexFromItem(shortcut), QStringLiteral("other-account"), inboxId));
    CHECK_FALSE(javelin::gui::mailboxes::indexRepresentsSelection(
        model.indexFromItem(account), QStringLiteral("account"), inboxId));
    CHECK(javelin::gui::mailboxes::indexRepresentsSelection(
        model.indexFromItem(account), QStringLiteral("account"), std::nullopt));
}
