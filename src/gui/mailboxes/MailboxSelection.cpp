#include "gui/mailboxes/MailboxSelection.h"

#include "gui/mailboxes/MailboxTreeModel.h"

#include <QAbstractItemModel>

namespace javelin::gui::mailboxes
{
    QModelIndex findMailboxIndexForSelection(const QAbstractItemModel& model,
                                             const QString& accountId,
                                             const std::optional<QString>& mailboxId,
                                             const QModelIndex& parent)
    {
        const int rowCount = model.rowCount(parent);
        for (int row = 0; row < rowCount; ++row)
        {
            const QModelIndex index = model.index(row, 0, parent);
            if (!index.isValid())
                continue;

            if (index.data(MailboxTreeModel::OutboxRole).toBool())
                continue;
            const QString indexAccountId = index.data(MailboxTreeModel::AccountIdRole).toString();
            const QString indexMailboxId = index.data(MailboxTreeModel::MailboxIdRole).toString();
            // Favourite shortcuts duplicate canonical rows; lookups resolve to the canonical row.
            const bool shortcut = index.data(MailboxTreeModel::FavouriteShortcutRole).toBool();
            const bool accountMatches = !shortcut && indexAccountId == accountId;
            const bool mailboxMatches =
                mailboxId.has_value() ? indexMailboxId == *mailboxId : indexMailboxId.isEmpty();
            if (accountMatches && mailboxMatches)
                return index;

            const QModelIndex childMatch =
                findMailboxIndexForSelection(model, accountId, mailboxId, index);
            if (childMatch.isValid())
                return childMatch;
        }

        return {};
    }

    QModelIndex findOutboxIndex(const QAbstractItemModel& model, const QString& accountId,
                                const QModelIndex& parent)
    {
        const int rowCount = model.rowCount(parent);
        for (int row = 0; row < rowCount; ++row)
        {
            const QModelIndex index = model.index(row, 0, parent);
            if (!index.isValid())
                continue;
            if (index.data(MailboxTreeModel::OutboxRole).toBool() &&
                index.data(MailboxTreeModel::AccountIdRole).toString() == accountId)
                return index;
            const QModelIndex childMatch = findOutboxIndex(model, accountId, index);
            if (childMatch.isValid())
                return childMatch;
        }
        return {};
    }

    QModelIndex findMailboxIndexForRole(const QAbstractItemModel& model, const QString& accountId,
                                        const QString& role, const QModelIndex& parent)
    {
        const int rowCount = model.rowCount(parent);
        for (int row = 0; row < rowCount; ++row)
        {
            const QModelIndex index = model.index(row, 0, parent);
            if (!index.isValid())
                continue;

            const QString indexAccountId = index.data(MailboxTreeModel::AccountIdRole).toString();
            const QString indexMailboxId = index.data(MailboxTreeModel::MailboxIdRole).toString();
            const QString indexRole = index.data(MailboxTreeModel::MailboxRoleRole).toString();
            const bool shortcut = index.data(MailboxTreeModel::FavouriteShortcutRole).toBool();
            if (!shortcut && indexAccountId == accountId && !indexMailboxId.isEmpty() &&
                indexRole == role)
                return index;

            const QModelIndex childMatch = findMailboxIndexForRole(model, accountId, role, index);
            if (childMatch.isValid())
                return childMatch;
        }

        return {};
    }

    QModelIndex findFavouriteShortcutIndex(const QAbstractItemModel& model,
                                           const QString& accountId, const QString& mailboxId,
                                           const QModelIndex& parent)
    {
        const int rowCount = model.rowCount(parent);
        for (int row = 0; row < rowCount; ++row)
        {
            const QModelIndex index = model.index(row, 0, parent);
            if (!index.isValid())
                continue;
            if (index.data(MailboxTreeModel::FavouriteShortcutRole).toBool() &&
                index.data(MailboxTreeModel::AccountIdRole).toString() == accountId &&
                index.data(MailboxTreeModel::MailboxIdRole).toString() == mailboxId)
                return index;
            const QModelIndex childMatch =
                findFavouriteShortcutIndex(model, accountId, mailboxId, index);
            if (childMatch.isValid())
                return childMatch;
        }
        return {};
    }

    bool indexRepresentsSelection(const QModelIndex& index, const QString& accountId,
                                  const std::optional<QString>& mailboxId)
    {
        if (!index.isValid() || index.data(MailboxTreeModel::AccountIdRole).toString() != accountId)
            return false;
        const QString indexMailboxId = index.data(MailboxTreeModel::MailboxIdRole).toString();
        return mailboxId.has_value() ? indexMailboxId == *mailboxId : indexMailboxId.isEmpty();
    }
} // namespace javelin::gui::mailboxes
