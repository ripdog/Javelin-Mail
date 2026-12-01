#pragma once

#include "gui/shell/ThemeController.h"
#include "jmap/submission/ComposeTypes.h"

#include <array>
#include <functional>
#include <vector>

class QAction;
class QColor;
class QObject;

namespace javelin::gui::shell
{
    /// Reply, Reply All and Forward, shared by every window that responds to a message. Each
    /// host decides which message they respond to and when they are enabled.
    struct MessageResponseActions
    {
        QAction* reply = nullptr;
        QAction* replyAll = nullptr;
        QAction* forward = nullptr;

        [[nodiscard]] std::array<QAction*, 3> all() const;
        [[nodiscard]] std::vector<ThemedAction> themedActions() const;
        void setEnabled(bool enabled) const;
        void updateIcons(const QColor& iconColor) const;
    };

    using MessageResponseHandler = std::function<void(javelin::jmap::submission::ComposeMode)>;

    [[nodiscard]] MessageResponseActions
    createMessageResponseActions(const QColor& iconColor, const MessageResponseHandler& respond,
                                 QObject* parent);
} // namespace javelin::gui::shell
