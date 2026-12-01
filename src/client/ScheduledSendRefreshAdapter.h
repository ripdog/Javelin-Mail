#pragma once

#include "app/OutboxSession.h"

namespace javelin::gui::settings
{
    class GuiSettings;
}

namespace javelin::app
{
    class ComposeCommandPort;

    // Resolves the account's connection settings for an Outbox refresh and asks the daemon to
    // replace its cached scheduled sends.
    class ScheduledSendRefreshAdapter final : public ScheduledSendRefreshPort
    {
      public:
        ScheduledSendRefreshAdapter(const javelin::gui::settings::GuiSettings& settings,
                                    ComposeCommandPort& composeCommands);

        [[nodiscard]] QCoro::Task<std::optional<javelin::jmap::OperationError>>
        refreshScheduledSends(std::string accountId) override;

      private:
        const javelin::gui::settings::GuiSettings& m_settings;
        ComposeCommandPort& m_composeCommands;
    };
} // namespace javelin::app
