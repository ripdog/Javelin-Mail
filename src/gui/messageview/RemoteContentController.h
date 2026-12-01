#pragma once

#include "jmap/cache/MessageViewReader.h"

#include <QString>

#include <optional>

namespace javelin::gui::settings
{
    class GuiSettings;
}

namespace javelin::gui::messageview
{
    class HtmlMessageView;

    class RemoteContentController final
    {
      public:
        explicit RemoteContentController(javelin::gui::settings::GuiSettings& settings);

        [[nodiscard]] QString senderAddress(
            const std::optional<javelin::jmap::cache::MessageViewSnapshot>& snapshot) const;
        [[nodiscard]] QString senderDomain(
            const std::optional<javelin::jmap::cache::MessageViewSnapshot>& snapshot) const;
        [[nodiscard]] bool savedPermitAllows(
            const std::optional<javelin::jmap::cache::MessageViewSnapshot>& snapshot) const;
        // Loads remote content when a saved permit or the reader's choice for the displayed
        // message allows it. Cache refreshes reapply this, so it must not forget that choice.
        void applyPolicy(const std::optional<javelin::jmap::cache::MessageViewSnapshot>& snapshot,
                         HtmlMessageView& view) const;
        void setLoadForDisplayedMessage(bool load);
        void displayedMessageChanged();
        void permitSender(const std::optional<javelin::jmap::cache::MessageViewSnapshot>& snapshot);
        void permitDomain(const std::optional<javelin::jmap::cache::MessageViewSnapshot>& snapshot);

      private:
        void addPermit(bool sender, QString value);

        javelin::gui::settings::GuiSettings& m_settings;
        bool m_loadForDisplayedMessage = false;
    };
} // namespace javelin::gui::messageview
