#include "client/ScheduledSendRefreshAdapter.h"

#include "app/ComposeApplicationPorts.h"
#include "gui/settings/ConnectionSettingsAdapter.h"
#include "gui/settings/GuiSettings.h"

#include <KLocalizedString>

#include <utility>
#include <variant>

namespace javelin::app
{
    ScheduledSendRefreshAdapter::ScheduledSendRefreshAdapter(
        const javelin::gui::settings::GuiSettings& settings, ComposeCommandPort& composeCommands)
        : m_settings(settings), m_composeCommands(composeCommands)
    {
    }

    QCoro::Task<std::optional<javelin::jmap::OperationError>>
    ScheduledSendRefreshAdapter::refreshScheduledSends(std::string accountId)
    {
        const auto settings = m_settings.accountForCachedId(QString::fromStdString(accountId));
        if (settings.sessionUrl.isEmpty() || settings.loginEmail.isEmpty() ||
            !settings.hasCredentials)
        {
            co_return javelin::jmap::OperationError{
                .code = javelin::jmap::OperationErrorCode::AuthenticationRequired,
                .message = i18n("Sign in to this account in Preferences first."),
            };
        }
        auto result = co_await m_composeCommands.refreshScheduledSends(
            javelin::gui::settings::toAccountConnectionSettings(settings), std::move(accountId));
        if (auto* error = std::get_if<javelin::jmap::OperationError>(&result))
            co_return std::move(*error);
        co_return std::nullopt;
    }
} // namespace javelin::app
