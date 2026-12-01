#pragma once

#include <QModelIndex>
#include <QString>

#include <optional>

class QAbstractItemModel;

namespace javelin::gui::mailboxes
{
    [[nodiscard]] QModelIndex findMailboxIndexForSelection(const QAbstractItemModel& model,
                                                           const QString& accountId,
                                                           const std::optional<QString>& mailboxId,
                                                           const QModelIndex& parent = {});
    [[nodiscard]] QModelIndex findOutboxIndex(const QAbstractItemModel& model,
                                              const QString& accountId,
                                              const QModelIndex& parent = {});
    [[nodiscard]] QModelIndex findMailboxIndexForRole(const QAbstractItemModel& model,
                                                      const QString& accountId, const QString& role,
                                                      const QModelIndex& parent = {});
    /// Finds the Favourites group shortcut for a mailbox, if the mailbox is a favourite.
    [[nodiscard]] QModelIndex findFavouriteShortcutIndex(const QAbstractItemModel& model,
                                                         const QString& accountId,
                                                         const QString& mailboxId,
                                                         const QModelIndex& parent = {});
    /// True when the index already shows the selection, including a favourite shortcut row. Views
    /// keep such an index current instead of jumping to the canonical row.
    [[nodiscard]] bool indexRepresentsSelection(const QModelIndex& index, const QString& accountId,
                                                const std::optional<QString>& mailboxId);
} // namespace javelin::gui::mailboxes
