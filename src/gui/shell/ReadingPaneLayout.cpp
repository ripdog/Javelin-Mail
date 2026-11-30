#include "gui/shell/ReadingPaneLayout.h"

namespace javelin::gui::shell
{
    ReadingPaneArrangement readingPaneArrangement(const ReadingPaneLayout layout)
    {
        switch (layout)
        {
        case ReadingPaneLayout::Wide:
            return {.readerVisible = true, .readerBesideList = true};
        case ReadingPaneLayout::Classic:
            return {.readerVisible = true, .readerBesideList = false};
        case ReadingPaneLayout::ListOnly:
            return {.readerVisible = false, .readerBesideList = true};
        }
        return {};
    }

    QString readingPaneLayoutKey(const ReadingPaneLayout layout)
    {
        switch (layout)
        {
        case ReadingPaneLayout::Wide:
            return QStringLiteral("wide");
        case ReadingPaneLayout::Classic:
            return QStringLiteral("classic");
        case ReadingPaneLayout::ListOnly:
            return QStringLiteral("listOnly");
        }
        return {};
    }

    std::optional<ReadingPaneLayout> readingPaneLayoutFromKey(const QStringView key)
    {
        for (const auto layout : readingPaneLayouts)
        {
            if (key == readingPaneLayoutKey(layout))
                return layout;
        }
        return std::nullopt;
    }
} // namespace javelin::gui::shell
