#include "gui/messageview/MessageReaderActions.h"

#include "gui/messageview/MessageViewContainer.h"

#include <KLocalizedString>
#include <KStandardAction>

#include <QAction>
#include <QKeySequence>

namespace javelin::gui::messageview
{
    std::array<QAction*, 5> MessageReaderActions::all() const
    {
        return {find, print, zoomIn, zoomOut, resetZoom};
    }

    void MessageReaderActions::setEnabled(const bool enabled) const
    {
        for (auto* action : all())
            action->setEnabled(enabled);
    }

    MessageReaderActions createMessageReaderActions(MessageViewContainer& reader, QObject* parent)
    {
        MessageReaderActions actions{
            .find = KStandardAction::find(&reader, &MessageViewContainer::showFindBar, parent),
            .print = KStandardAction::print(&reader, &MessageViewContainer::printMessage, parent),
            .zoomIn = KStandardAction::zoomIn(&reader, &MessageViewContainer::zoomIn, parent),
            .zoomOut = KStandardAction::zoomOut(&reader, &MessageViewContainer::zoomOut, parent),
            .resetZoom =
                KStandardAction::actualSize(&reader, &MessageViewContainer::resetZoom, parent),
        };
        actions.find->setText(i18nc("@action", "Find in Message…"));
        actions.print->setText(i18nc("@action", "Print Message…"));
        actions.resetZoom->setShortcut(QKeySequence{Qt::CTRL | Qt::Key_0});
        return actions;
    }
} // namespace javelin::gui::messageview
