#pragma once

#include "gui/calendar/CalendarViewMode.h"
#include "gui/contacts/ContactsViewState.h"
#include "gui/search/SearchSessionPersistence.h"
#include "gui/shell/ReadingPaneLayout.h"
#include "jmap/query/EmailListSort.h"

#include <QByteArray>
#include <QDate>
#include <QSize>
#include <QString>

#include <cstddef>
#include <map>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace javelin::gui::shell
{
    struct PersistedTabSelection
    {
        std::optional<std::string> threadId;
        std::optional<std::string> emailId;
    };

    struct PersistedTabCommon
    {
        QString title;
        PersistedTabSelection selection;
    };

    struct PersistedMailboxTab
    {
        PersistedTabCommon common;
        std::string accountId;
        std::string mailboxId;
        std::optional<std::string> mailboxRole;
        std::vector<javelin::app::MessageListWindowRequest> windows;
    };

    struct PersistedSearchTab
    {
        PersistedTabCommon common;
        std::string accountId;
        javelin::gui::search::PersistedSearchState search;
    };

    struct PersistedOutboxTab
    {
        PersistedTabCommon common;
        std::string accountId;
    };

    struct PersistedComposeTab
    {
        PersistedTabCommon common;
        std::string accountId;
        std::string composeSessionId;
        bool hasUnsavedChanges = false;
    };

    struct PersistedContactsTab
    {
        PersistedTabCommon common;
        javelin::gui::contacts::ContactsViewState view;
    };

    struct PersistedCalendarTab
    {
        PersistedTabCommon common;
        javelin::gui::calendar::CalendarViewPosition position;
    };

    using PersistedTab =
        std::variant<PersistedMailboxTab, PersistedSearchTab, PersistedOutboxTab,
                     PersistedComposeTab, PersistedContactsTab, PersistedCalendarTab>;

    struct PersistedMainWindowState
    {
        QByteArray geometry;
        /// Splitter between the mailbox tree and the message area, shared by every layout.
        QByteArray navigationSplitterState;
        ReadingPaneLayout readingPaneLayout = ReadingPaneLayout::Wide;
        /// Splitter between the message list and the reader, kept per layout that shows one.
        std::map<ReadingPaneLayout, QByteArray> readerSplitterStates;
        /// Size of the last closed standalone reader window; invalid when none was closed yet.
        QSize readerWindowSize;
        int activeTabIndex = 0;
        javelin::jmap::query::EmailListSort emailListSort;
        std::vector<PersistedTab> tabs;
    };

    [[nodiscard]] QByteArray serializeMainWindowState(const PersistedMainWindowState& state);
    [[nodiscard]] PersistedMainWindowState
    deserializeMainWindowState(const QByteArray& encoded,
                               javelin::jmap::query::EmailListSort defaultSort);
} // namespace javelin::gui::shell
