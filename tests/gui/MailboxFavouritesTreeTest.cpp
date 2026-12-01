#include "gui/mailboxes/MailboxTreeModel.h"

#include <catch2/catch_test_macros.hpp>

#include <unordered_map>

namespace
{
    using javelin::gui::mailboxes::FavouriteMailbox;
    using javelin::gui::mailboxes::MailboxTreeModel;
    using javelin::jmap::cache::CachedAccount;
    using javelin::jmap::cache::MailboxTreeItem;

    [[nodiscard]] CachedAccount account(std::string id, std::string name)
    {
        return {
            .accountId = id,
            .connectionId = "connection-" + id,
            .remoteAccountId = id,
            .name = std::move(name),
            .isPersonal = true,
            .isReadOnly = false,
            .isPrimary = true,
            .hasMailCapability = true,
            .mayCreateTopLevelMailbox = true,
            .ownerAccountId = id,
            .hasSubmissionCapability = false,
            .scheduledSendWindowSeconds = std::nullopt,
        };
    }

    [[nodiscard]] MailboxTreeItem mailbox(std::string id, std::string name,
                                          std::optional<std::string> parentId = std::nullopt,
                                          std::optional<std::string> role = std::nullopt,
                                          const std::uint64_t unreadEmails = 0)
    {
        MailboxTreeItem item{
            .id = std::move(id),
            .name = std::move(name),
            .parentId = std::move(parentId),
            .role = std::move(role),
            .sortOrder = 0,
            .totalEmails = unreadEmails,
            .unreadEmails = unreadEmails,
            .totalThreads = unreadEmails,
            .unreadThreads = unreadEmails,
            .isSubscribed = true,
            .myRights = {},
            .hasChildren = false,
            .pendingCreate = false,
        };
        item.myRights.mayAddItems = true;
        return item;
    }

    class AccountReader final : public javelin::jmap::cache::AccountReader
    {
      public:
        std::vector<CachedAccount> accounts;

        [[nodiscard]] std::variant<std::vector<CachedAccount>, javelin::jmap::cache::DatabaseError>
        listAll() const override
        {
            return accounts;
        }

        [[nodiscard]] std::variant<std::vector<CachedAccount>, javelin::jmap::cache::DatabaseError>
        listOwnedBy(std::string_view) const override
        {
            return std::vector<CachedAccount>{};
        }

        [[nodiscard]] std::variant<std::optional<CachedAccount>,
                                   javelin::jmap::cache::DatabaseError>
        findById(std::string_view accountId) const override
        {
            for (const auto& value : accounts)
            {
                if (value.accountId == accountId)
                    return std::optional{value};
            }
            return std::optional<CachedAccount>{};
        }
    };

    class MailboxReader final : public javelin::jmap::cache::MailboxReader
    {
      public:
        std::unordered_map<std::string, std::vector<MailboxTreeItem>> trees;

        [[nodiscard]] std::variant<std::vector<MailboxTreeItem>,
                                   javelin::jmap::cache::DatabaseError>
        listMailboxTree(std::string_view accountId) const override
        {
            const auto found = trees.find(std::string{accountId});
            return found == trees.end() ? std::vector<MailboxTreeItem>{} : found->second;
        }
    };

    struct Fixture
    {
        AccountReader accounts;
        MailboxReader mailboxes;

        Fixture()
        {
            accounts.accounts = {account("account-1", "Personal")};
            mailboxes.trees["account-1"] = {
                mailbox("inbox", "Inbox", std::nullopt, "inbox", 3),
                mailbox("projects", "Projects"),
                mailbox("clients", "Clients", "projects"),
            };
        }

        [[nodiscard]] static MailboxTreeModel::Options
        options(std::set<FavouriteMailbox> favourites)
        {
            return {.accountId = std::nullopt,
                    .showAccount = true,
                    .checkable = false,
                    .checkedMailboxIds = {},
                    .preferenceColumns = false,
                    .includeHidden = false,
                    .showFavourites = true,
                    .favouriteMailboxes = std::move(favourites),
                    .accountDisplayName = {}};
        }
    };

    [[nodiscard]] QModelIndex childNamed(const QAbstractItemModel& model, const QModelIndex& parent,
                                         const QString& name)
    {
        for (int row = 0; row < model.rowCount(parent); ++row)
        {
            const auto index = model.index(row, 0, parent);
            if (index.data(MailboxTreeModel::MailboxNameRole).toString() == name)
                return index;
            if (const auto nested = childNamed(model, index, name); nested.isValid())
                return nested;
        }
        return {};
    }
} // namespace

TEST_CASE("favourite mailboxes appear as shortcuts above the account tree",
          "[gui][mailbox][favourite]")
{
    Fixture fixture;
    MailboxTreeModel model{fixture.accounts, fixture.mailboxes,
                           Fixture::options({{.accountId = "account-1", .mailboxId = "clients"},
                                             {.accountId = "account-1", .mailboxId = "inbox"}})};

    REQUIRE(model.rowCount() == 2);
    const auto group = model.index(0, 0);
    CHECK(group.data(Qt::DisplayRole).toString() == QStringLiteral("Favorites"));
    CHECK(group.data(MailboxTreeModel::AccountIdRole).toString().isEmpty());
    CHECK(group.data(MailboxTreeModel::MailboxIdRole).toString().isEmpty());
    CHECK(model.flags(group) == Qt::ItemIsEnabled);

    // Shortcuts follow the canonical presentation order: special-use first, then the hierarchy.
    REQUIRE(model.rowCount(group) == 2);
    const auto inboxShortcut = model.index(0, 0, group);
    const auto clientsShortcut = model.index(1, 0, group);
    CHECK(inboxShortcut.data(Qt::DisplayRole).toString() == QStringLiteral("Inbox (3)"));
    CHECK(inboxShortcut.data(MailboxTreeModel::AccountIdRole).toString() ==
          QStringLiteral("account-1"));
    CHECK(inboxShortcut.data(MailboxTreeModel::MailboxIdRole).toString() ==
          QStringLiteral("inbox"));
    CHECK(inboxShortcut.data(MailboxTreeModel::MailboxRoleRole).toString() ==
          QStringLiteral("inbox"));
    CHECK(inboxShortcut.data(MailboxTreeModel::FavouriteShortcutRole).toBool());
    CHECK(inboxShortcut.data(MailboxTreeModel::MailboxFavouriteRole).toBool());
    CHECK(model.rowCount(inboxShortcut) == 0);
    CHECK(model.flags(inboxShortcut).testFlag(Qt::ItemIsSelectable));
    CHECK(model.flags(inboxShortcut).testFlag(Qt::ItemIsDropEnabled));
    CHECK(clientsShortcut.data(Qt::DisplayRole).toString() == QStringLiteral("Clients"));
    CHECK(model.parent(clientsShortcut) == group);

    // The server hierarchy is presented unchanged below the favourites.
    const auto accountRoot = model.index(1, 0);
    CHECK(accountRoot.data(MailboxTreeModel::AccountIdRole).toString() ==
          QStringLiteral("account-1"));
    const auto canonicalClients = childNamed(model, accountRoot, QStringLiteral("Clients"));
    REQUIRE(canonicalClients.isValid());
    CHECK(canonicalClients.parent().data(MailboxTreeModel::MailboxIdRole).toString() ==
          QStringLiteral("projects"));
    CHECK(canonicalClients.data(MailboxTreeModel::MailboxFavouriteRole).toBool());
    CHECK_FALSE(canonicalClients.data(MailboxTreeModel::FavouriteShortcutRole).toBool());
    const auto projects = childNamed(model, accountRoot, QStringLiteral("Projects"));
    REQUIRE(projects.isValid());
    CHECK_FALSE(projects.data(MailboxTreeModel::MailboxFavouriteRole).toBool());
}

TEST_CASE("favourite shortcuts name their account when several accounts are shown",
          "[gui][mailbox][favourite]")
{
    Fixture fixture;
    fixture.accounts.accounts.push_back(account("account-2", "Work"));
    fixture.mailboxes.trees["account-2"] = {mailbox("work-inbox", "Inbox", std::nullopt, "inbox")};
    MailboxTreeModel model{fixture.accounts, fixture.mailboxes,
                           Fixture::options({{.accountId = "account-2", .mailboxId = "work-inbox"},
                                             {.accountId = "account-1", .mailboxId = "inbox"}})};

    REQUIRE(model.rowCount() == 3);
    const auto group = model.index(0, 0);
    REQUIRE(model.rowCount(group) == 2);
    CHECK(model.index(0, 0, group).data(Qt::DisplayRole).toString() ==
          QStringLiteral("Inbox (3) — Personal"));
    CHECK(model.index(1, 0, group).data(Qt::DisplayRole).toString() ==
          QStringLiteral("Inbox — Work"));
    // The account name is presentation only; the mailbox name role stays the real name.
    CHECK(model.index(1, 0, group).data(MailboxTreeModel::MailboxNameRole).toString() ==
          QStringLiteral("Inbox"));
}

TEST_CASE("favourite shortcuts refresh counts in place and follow mailbox visibility",
          "[gui][mailbox][favourite]")
{
    Fixture fixture;
    MailboxTreeModel model{fixture.accounts, fixture.mailboxes,
                           Fixture::options({{.accountId = "account-1", .mailboxId = "clients"},
                                             {.accountId = "account-1", .mailboxId = "inbox"}})};

    auto& tree = fixture.mailboxes.trees["account-1"];
    tree[0].unreadEmails = 7;
    CHECK_FALSE(model.refreshAccount(QStringLiteral("account-1")));
    const auto group = model.index(0, 0);
    CHECK(model.index(0, 0, group).data(Qt::DisplayRole).toString() == QStringLiteral("Inbox (7)"));
    CHECK(childNamed(model, model.index(1, 0), QStringLiteral("Inbox"))
              .data(Qt::DisplayRole)
              .toString() == QStringLiteral("Inbox (7)"));

    // Hiding a favourite removes its shortcut without forgetting the preference.
    tree[2].isSubscribed = false;
    CHECK(model.refreshAccount(QStringLiteral("account-1")));
    REQUIRE(model.rowCount(model.index(0, 0)) == 1);
    CHECK(model.index(0, 0, model.index(0, 0)).data(MailboxTreeModel::MailboxIdRole).toString() ==
          QStringLiteral("inbox"));

    tree[2].isSubscribed = true;
    CHECK(model.refreshAccount(QStringLiteral("account-1")));
    CHECK(model.rowCount(model.index(0, 0)) == 2);

    // Removing every favourite removes the group.
    model.setFavouriteMailboxes({});
    REQUIRE(model.rowCount() == 1);
    CHECK(model.index(0, 0).data(MailboxTreeModel::AccountIdRole).toString() ==
          QStringLiteral("account-1"));
}

TEST_CASE("favourites stay out of trees that do not present them", "[gui][mailbox][favourite]")
{
    Fixture fixture;
    auto options = Fixture::options({{.accountId = "account-1", .mailboxId = "inbox"}});
    options.showFavourites = false;
    MailboxTreeModel model{fixture.accounts, fixture.mailboxes, std::move(options)};

    REQUIRE(model.rowCount() == 1);
    const auto inbox = childNamed(model, model.index(0, 0), QStringLiteral("Inbox"));
    REQUIRE(inbox.isValid());
    CHECK_FALSE(inbox.data(MailboxTreeModel::MailboxFavouriteRole).toBool());
}
