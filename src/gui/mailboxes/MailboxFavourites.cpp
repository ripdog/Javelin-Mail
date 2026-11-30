#include "gui/mailboxes/MailboxFavourites.h"

#include <algorithm>
#include <utility>

namespace javelin::gui::mailboxes
{
    std::set<FavouriteMailbox>
    favouriteMailboxSet(const std::vector<javelin::protocol::MailboxSelectionSettings>& favourites)
    {
        std::set<FavouriteMailbox> result;
        for (const auto& selection : favourites)
        {
            for (const auto& mailboxId : selection.mailboxIds)
            {
                result.insert({.accountId = selection.accountId.toStdString(),
                               .mailboxId = mailboxId.toStdString()});
            }
        }
        return result;
    }

    std::vector<javelin::protocol::MailboxSelectionSettings>
    withFavouriteMailbox(std::vector<javelin::protocol::MailboxSelectionSettings> favourites,
                         const QString& accountId, const QString& mailboxId, const bool favourite)
    {
        if (accountId.isEmpty() || mailboxId.isEmpty())
            return favourites;

        auto selection = std::ranges::find(favourites, accountId,
                                           &javelin::protocol::MailboxSelectionSettings::accountId);
        if (favourite)
        {
            if (selection == favourites.end())
            {
                favourites.push_back({.accountId = accountId, .mailboxIds = {mailboxId}});
            }
            else if (!std::ranges::contains(selection->mailboxIds, mailboxId))
            {
                selection->mailboxIds.push_back(mailboxId);
                std::ranges::sort(selection->mailboxIds);
            }
        }
        else if (selection != favourites.end())
        {
            std::erase(selection->mailboxIds, mailboxId);
            if (selection->mailboxIds.empty())
                favourites.erase(selection);
        }
        std::ranges::sort(favourites, {}, &javelin::protocol::MailboxSelectionSettings::accountId);
        return favourites;
    }
} // namespace javelin::gui::mailboxes
