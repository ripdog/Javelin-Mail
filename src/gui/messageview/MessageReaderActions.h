#pragma once

#include <array>

class QAction;
class QObject;

namespace javelin::gui::messageview
{
    class MessageViewContainer;

    /// The commands every message reader offers, bound to one reader. The main window registers
    /// them in its action collection; a standalone reader window installs them on itself. Each
    /// host decides when they are enabled.
    struct MessageReaderActions
    {
        QAction* find = nullptr;
        QAction* print = nullptr;
        QAction* zoomIn = nullptr;
        QAction* zoomOut = nullptr;
        QAction* resetZoom = nullptr;

        [[nodiscard]] std::array<QAction*, 5> all() const;
        void setEnabled(bool enabled) const;
    };

    [[nodiscard]] MessageReaderActions createMessageReaderActions(MessageViewContainer& reader,
                                                                  QObject* parent);
} // namespace javelin::gui::messageview
