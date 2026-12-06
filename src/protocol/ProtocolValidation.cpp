#include "protocol/ProtocolValidation.h"

#include <span>
#include <type_traits>

namespace javelin::protocol
{
    namespace
    {
        // Message size is bounded by the frame limit; these checks keep values the daemon would
        // otherwise store or act on meaningful.
        using Result = std::optional<BoundaryError>;

        [[nodiscard]] BoundaryError invalid(QString field, QString detail)
        {
            return BoundaryError{.code = BoundaryErrorCode::InvalidRequest,
                                 .field = std::move(field),
                                 .detail = std::move(detail)};
        }

        [[nodiscard]] Result required(const QString& value, const QString& field)
        {
            if (value.isEmpty())
                return invalid(field, QStringLiteral("value is required"));
            return std::nullopt;
        }

        [[nodiscard]] Result requiredEach(const std::vector<QString>& values, const QString& field)
        {
            for (const auto& value : values)
            {
                if (auto error = required(value, field))
                    return error;
            }
            return std::nullopt;
        }

        [[nodiscard]] Result identifier(const QUuid& value, const QString& field)
        {
            if (value.isNull())
            {
                return BoundaryError{.code = BoundaryErrorCode::InvalidIdentifier,
                                     .field = field,
                                     .detail = QStringLiteral("identifier must not be null")};
            }
            return std::nullopt;
        }

        [[nodiscard]] Result selections(const std::vector<MailboxSelectionSettings>& values,
                                        const QString& field)
        {
            for (const auto& selection : values)
            {
                if (auto error =
                        required(selection.accountId, field + QStringLiteral(".accountId")))
                    return error;
                if (auto error =
                        requiredEach(selection.mailboxIds, field + QStringLiteral(".mailboxIds")))
                    return error;
            }
            return std::nullopt;
        }

        [[nodiscard]] Result validateCommand(const CommandRequest& request)
        {
            if (auto error = identifier(request.id.value, QStringLiteral("command.id")))
                return error;
            if (const auto* refresh = std::get_if<RefreshAccountCommand>(&request.command))
                return required(refresh->accountId, QStringLiteral("command.accountId"));
            return std::nullopt;
        }

        [[nodiscard]] Result validateMaterialization(const MaterializationRequest& request,
                                                     const BoundaryLimits& limits)
        {
            if (auto error = identifier(request.id.value, QStringLiteral("request.id")))
                return error;
            if (auto error = identifier(request.scope.value, QStringLiteral("request.scope")))
                return error;
            const auto* window = std::get_if<MailboxWindowMaterialization>(&request.request);
            if (window == nullptr)
                return std::nullopt;
            if (auto error = required(window->accountId, QStringLiteral("request.accountId")))
                return error;
            if (auto error = required(window->mailboxId, QStringLiteral("request.mailboxId")))
                return error;
            if (window->limit == 0 || window->limit > limits.maximumMaterializationItems)
            {
                return invalid(QStringLiteral("request.limit"),
                               QStringLiteral("limit is outside the allowed range"));
            }
            return std::nullopt;
        }

        [[nodiscard]] Result validateWorkspace(const WorkspaceSettings& workspace)
        {
            if (workspace.formatVersion != 1)
            {
                return invalid(QStringLiteral("update.workspace.formatVersion"),
                               QStringLiteral("workspace format is unsupported"));
            }
            const auto& destination = workspace.defaultCalendarDestination;
            if (!destination.ownerAccountId.isEmpty() || !destination.accountId.isEmpty() ||
                !destination.calendarId.isEmpty())
            {
                const QString field = QStringLiteral("update.workspace.defaultCalendarDestination");
                if (auto error = required(destination.ownerAccountId,
                                          field + QStringLiteral(".ownerAccountId")))
                    return error;
                if (auto error =
                        required(destination.accountId, field + QStringLiteral(".accountId")))
                    return error;
                if (auto error =
                        required(destination.calendarId, field + QStringLiteral(".calendarId")))
                    return error;
            }
            if (auto error = requiredEach(
                    workspace.emailContextMenuLayout,
                    QStringLiteral("update.workspace.emailContextMenuLayout.actionId")))
                return error;
            if (auto error = requiredEach(
                    workspace.calendarEventContextMenuLayout,
                    QStringLiteral("update.workspace.calendarEventContextMenuLayout.actionId")))
                return error;
            return selections(workspace.favouriteMailboxes,
                              QStringLiteral("update.workspace.favouriteMailboxes"));
        }

        [[nodiscard]] Result validateSettingsUpdate(const UpdateSettingsRequest& request)
        {
            const auto& update = request.update;
            const auto accounts = update.accounts.has_value()
                                      ? std::span<const AccountSettings>{*update.accounts}
                                      : std::span<const AccountSettings>{};
            for (const auto& account : accounts)
            {
                if (auto error = required(account.id, QStringLiteral("update.accounts.id")))
                    return error;
                if (account.tokenExpiresAtEpochSeconds < 0)
                {
                    return invalid(QStringLiteral("update.accounts.tokenExpiresAtEpochSeconds"),
                                   QStringLiteral("token expiry must not be negative"));
                }
                if (auto error = requiredEach(account.cachedAccountIds,
                                              QStringLiteral("update.accounts.cachedAccountIds")))
                    return error;
            }
            if (update.syncedMailboxSelections.has_value())
            {
                if (auto error = selections(*update.syncedMailboxSelections,
                                            QStringLiteral("update.syncedMailboxSelections")))
                    return error;
            }
            if (update.notificationMailboxSelections.has_value())
            {
                if (auto error = selections(*update.notificationMailboxSelections,
                                            QStringLiteral("update.notificationMailboxSelections")))
                    return error;
            }
            if (update.remoteContentSenders.has_value())
            {
                if (auto error = requiredEach(*update.remoteContentSenders,
                                              QStringLiteral("update.remoteContentSenders")))
                    return error;
            }
            if (update.remoteContentDomains.has_value())
            {
                if (auto error = requiredEach(*update.remoteContentDomains,
                                              QStringLiteral("update.remoteContentDomains")))
                    return error;
            }
            if (update.appearance.has_value() && (update.appearance->messageColorMode < 0 ||
                                                  update.appearance->messageColorMode > 2))
            {
                return invalid(QStringLiteral("update.appearance.messageColorMode"),
                               QStringLiteral("color mode is outside the allowed range"));
            }
            if (update.undoSendDelaySeconds.has_value() &&
                (*update.undoSendDelaySeconds < 1 || *update.undoSendDelaySeconds > 120))
            {
                return invalid(QStringLiteral("update.undoSendDelaySeconds"),
                               QStringLiteral("delay is outside the allowed range"));
            }
            if (update.workspace.has_value())
                return validateWorkspace(*update.workspace);
            return std::nullopt;
        }

        [[nodiscard]] Result validateHello(const HelloRequest& request)
        {
            if (auto error =
                    required(request.build.application, QStringLiteral("build.application")))
                return error;
            return required(request.build.revision, QStringLiteral("build.revision"));
        }
    } // namespace

    std::optional<BoundaryError> validate(const ClientRequest& request,
                                          const BoundaryLimits& limits)
    {
        return std::visit(
            [&limits](const auto& value) -> Result
            {
                using Request = std::decay_t<decltype(value)>;
                if constexpr (std::is_same_v<Request, HelloRequest>)
                    return validateHello(value);
                else if constexpr (std::is_same_v<Request, CommandRequest>)
                    return validateCommand(value);
                else if constexpr (std::is_same_v<Request, MaterializationRequest>)
                    return validateMaterialization(value, limits);
                else if constexpr (std::is_same_v<Request, UpdateSettingsRequest>)
                    return validateSettingsUpdate(value);
                else if constexpr (std::is_same_v<Request, CancelMaterializationScopeRequest>)
                    return identifier(value.scope.value, QStringLiteral("scope"));
                else if constexpr (std::is_same_v<Request, CacheAccessSuspendedAcknowledgement>)
                    return identifier(value.instance.value, QStringLiteral("cache.instance"));
                else
                    return std::nullopt;
            },
            request);
    }

} // namespace javelin::protocol
