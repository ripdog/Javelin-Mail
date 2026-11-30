#pragma once

#include <QString>
#include <QStringView>

#include <array>
#include <optional>

namespace javelin::gui::shell
{
    /// How the mail workspace arranges the message list and the reading pane. The mailbox tree
    /// always stays on the left.
    enum class ReadingPaneLayout
    {
        /// Mailboxes, message list and reader side by side.
        Wide,
        /// Message list above the reader.
        Classic,
        /// No reading pane; messages open in their own reader windows.
        ListOnly,
    };

    inline constexpr std::array readingPaneLayouts{
        ReadingPaneLayout::Wide, ReadingPaneLayout::Classic, ReadingPaneLayout::ListOnly};

    struct ReadingPaneArrangement
    {
        bool readerVisible = true;
        /// Whether the reader sits beside the message list (horizontal) or below it.
        bool readerBesideList = true;
    };

    [[nodiscard]] ReadingPaneArrangement readingPaneArrangement(ReadingPaneLayout layout);
    [[nodiscard]] QString readingPaneLayoutKey(ReadingPaneLayout layout);
    [[nodiscard]] std::optional<ReadingPaneLayout> readingPaneLayoutFromKey(QStringView key);
} // namespace javelin::gui::shell
