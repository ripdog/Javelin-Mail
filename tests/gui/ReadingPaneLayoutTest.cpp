#include "gui/shell/ReadingPaneLayout.h"

#include <catch2/catch_test_macros.hpp>

using namespace javelin::gui::shell;

TEST_CASE("reading pane layouts round-trip through their persisted keys")
{
    for (const auto layout : readingPaneLayouts)
        CHECK(readingPaneLayoutFromKey(readingPaneLayoutKey(layout)) == layout);

    CHECK_FALSE(readingPaneLayoutFromKey(u"sideways").has_value());
    CHECK_FALSE(readingPaneLayoutFromKey(u"").has_value());
}

TEST_CASE("reading pane layouts arrange the reader relative to the message list")
{
    const auto wide = readingPaneArrangement(ReadingPaneLayout::Wide);
    CHECK(wide.readerVisible);
    CHECK(wide.readerBesideList);

    const auto classic = readingPaneArrangement(ReadingPaneLayout::Classic);
    CHECK(classic.readerVisible);
    CHECK_FALSE(classic.readerBesideList);

    CHECK_FALSE(readingPaneArrangement(ReadingPaneLayout::ListOnly).readerVisible);
}
