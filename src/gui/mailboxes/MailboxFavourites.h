#pragma once

#include "protocol/SettingsContract.h"

#include <QString>

#include <set>
#include <string>
#include <vector>

namespace javelin::gui::mailboxes
{
    /// Identifies a mailbox pinned to the Favourites group of the mailbox tree. Favourites are a
    /// local presentation preference; they never alter the server mailbox hierarchy.
    struct FavouriteMailbox
    {
        std::string accountId;
        std::string mailboxId;

        friend auto operator<=>(const FavouriteMailbox&, const FavouriteMailbox&) = default;
    };

    [[nodiscard]] std::set<FavouriteMailbox>
    favouriteMailboxSet(const std::vector<javelin::protocol::MailboxSelectionSettings>& favourites);

    /// Returns the persisted favourites with one mailbox added or removed. The result keeps
    /// selections ordered by account id with sorted mailbox ids and omits accounts left empty.
    [[nodiscard]] std::vector<javelin::protocol::MailboxSelectionSettings>
    withFavouriteMailbox(std::vector<javelin::protocol::MailboxSelectionSettings> favourites,
                         const QString& accountId, const QString& mailboxId, bool favourite);
} // namespace javelin::gui::mailboxes
