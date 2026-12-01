#include "gui/shell/MessageResponseActions.h"

#include "gui/IconUtils.h"

#include <KLocalizedString>

#include <QAction>
#include <QColor>
#include <QKeySequence>

namespace javelin::gui::shell
{
    namespace
    {
        using javelin::jmap::submission::ComposeMode;

        [[nodiscard]] QString iconPath(const ComposeMode mode)
        {
            switch (mode)
            {
            case ComposeMode::ReplyAll:
                return QStringLiteral(":/icons/thunderbird-icons/reply-all.svg");
            case ComposeMode::Forward:
                return QStringLiteral(":/icons/thunderbird-icons/forward.svg");
            case ComposeMode::Reply:
            case ComposeMode::NewMessage:
            case ComposeMode::EditDraft:
                break;
            }
            return QStringLiteral(":/icons/thunderbird-icons/reply.svg");
        }

        [[nodiscard]] QAction* createResponseAction(const ComposeMode mode, const QString& text,
                                                    const QColor& iconColor,
                                                    const MessageResponseHandler& respond,
                                                    QObject* parent)
        {
            auto* action =
                new QAction(javelin::gui::themedSvgIcon(iconPath(mode), iconColor), text, parent);
            QObject::connect(action, &QAction::triggered, parent,
                             [respond, mode] { respond(mode); });
            return action;
        }

        [[nodiscard]] ComposeMode modeOf(const MessageResponseActions& actions,
                                         const QAction* action)
        {
            if (action == actions.replyAll)
                return ComposeMode::ReplyAll;
            if (action == actions.forward)
                return ComposeMode::Forward;
            return ComposeMode::Reply;
        }
    } // namespace

    std::array<QAction*, 3> MessageResponseActions::all() const
    {
        return {reply, replyAll, forward};
    }

    std::vector<ThemedAction> MessageResponseActions::themedActions() const
    {
        std::vector<ThemedAction> themed;
        for (auto* action : all())
            themed.push_back({.action = action, .resourcePath = iconPath(modeOf(*this, action))});
        return themed;
    }

    void MessageResponseActions::setEnabled(const bool enabled) const
    {
        for (auto* action : all())
            action->setEnabled(enabled);
    }

    void MessageResponseActions::updateIcons(const QColor& iconColor) const
    {
        for (const auto& themed : themedActions())
            themed.action->setIcon(javelin::gui::themedSvgIcon(themed.resourcePath, iconColor));
    }

    MessageResponseActions createMessageResponseActions(const QColor& iconColor,
                                                        const MessageResponseHandler& respond,
                                                        QObject* parent)
    {
        MessageResponseActions actions{
            .reply = createResponseAction(ComposeMode::Reply, i18nc("@action", "&Reply"), iconColor,
                                          respond, parent),
            .replyAll = createResponseAction(ComposeMode::ReplyAll, i18nc("@action", "Reply &All"),
                                             iconColor, respond, parent),
            .forward = createResponseAction(ComposeMode::Forward, i18nc("@action", "&Forward"),
                                            iconColor, respond, parent),
        };
        actions.reply->setShortcut(QKeySequence{Qt::Key_R});
        return actions;
    }
} // namespace javelin::gui::shell
