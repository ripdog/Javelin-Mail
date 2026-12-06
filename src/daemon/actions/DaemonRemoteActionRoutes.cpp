#include "daemon/actions/DaemonRemoteActionDispatcher.h"

#include "app/AccountRefreshApplicationPorts.h"
#include "app/CalendarApplicationService.h"
#include "app/ComposeService.h"
#include "app/ContactApplicationPorts.h"
#include "app/DeveloperDiagnostics.h"
#include "app/DeveloperMaintenance.h"
#include "app/IdentityApplicationPorts.h"
#include "app/LogStore.h"
#include "app/MailMutationApplicationService.h"
#include "app/MailQueryApplicationService.h"
#include "app/MailTransferCommandService.h"
#include "app/MessageContentApplicationService.h"
#include "app/SieveApplicationService.h"
#include "app/WorkScheduler.h"
#include "app/undo/UndoManager.h"
#include "daemon/DaemonServices.h"
#include "jmap/auth/AccountOnboardingService.h"
#include "jmap/cache/AccountRepository.h"
#include "jmap/calendar/CalendarReader.h"

#include <algorithm>
#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <tuple>
#include <type_traits>
#include <utility>

namespace javelin::app
{
    namespace actions = javelin::protocol::actions;
    using javelin::protocol::CommandId;
    using javelin::protocol::CommandReply;
    using javelin::protocol::RemoteActionCommand;

    namespace
    {
        template <typename Value> constexpr bool isTask = false;
        template <typename Value> constexpr bool isTask<QCoro::Task<Value>> = true;
    } // namespace

    /// Routes every remote action to the daemon service that executes it.
    ///
    /// Most actions forward their decoded arguments directly to one service member function; the
    /// action's admission semantics decide whether the result is returned immediately or completes
    /// an asynchronous operation. Two boundary rules apply to every forwarded action: account
    /// connection settings and revocation requests received from the GUI are rehydrated with
    /// daemon-held credentials, and authentication results are staged before they are returned.
    /// Actions that need more than a forwarded call have explicit handlers below.
    struct DaemonRemoteActionRoutes
    {
        using Dispatcher = DaemonRemoteActionDispatcher;
        using Handler = CommandReply (*)(Dispatcher&, const CommandId&, const RemoteActionCommand&);

        template <typename Value>
        static bool assignHydrated(std::variant<Value, QString> hydrated, Value& value,
                                   QString& error)
        {
            if (auto* failure = std::get_if<QString>(&hydrated))
            {
                error = std::move(*failure);
                return false;
            }
            value = std::get<Value>(std::move(hydrated));
            return true;
        }

        template <typename Value>
        static bool hydrate(Dispatcher& dispatcher, Value& value, QString& error)
        {
            if constexpr (std::same_as<Value, AccountConnectionSettings>)
                return assignHydrated(dispatcher.m_connectionSettingsHydrator(std::move(value)),
                                      value, error);
            else if constexpr (std::same_as<Value, AccountBootstrapIntent>)
                return hydrate(dispatcher, value.settings, error);
            else if constexpr (std::same_as<Value, OAuthRevocationRequest>)
                return assignHydrated(dispatcher.m_revocationRequestHydrator(std::move(value)),
                                      value, error);
            else
                return true;
        }

        static QCoro::Task<AccountAuthenticationResult>
        staged(Dispatcher& dispatcher, QCoro::Task<AccountAuthenticationResult> task)
        {
            auto result = co_await std::move(task);
            co_return dispatcher.m_authenticationResultFilter(std::move(result));
        }

        template <typename Result>
        static QCoro::Task<Result> staged(Dispatcher&, QCoro::Task<Result> task)
        {
            return task;
        }

        /// Some services complete an asynchronously admitted action without suspending.
        template <typename Result> static QCoro::Task<Result> completed(Result result)
        {
            co_return result;
        }

        template <typename Action>
        static std::variant<typename Action::Request, CommandReply>
        decode(Dispatcher& dispatcher, const CommandId& id, const RemoteActionCommand& command)
        {
            auto decoded =
                javelin::protocol::wire::decodeTuple<typename Action::Request>(command.payload);
            if (const auto* error = std::get_if<javelin::protocol::wire::CodecError>(&decoded))
                return dispatcher.reject(id, error->message);
            auto arguments = std::get<typename Action::Request>(std::move(decoded));
            QString hydrationError;
            const bool hydrated = std::apply(
                [&](auto&... values)
                { return (hydrate(dispatcher, values, hydrationError) && ...); }, arguments);
            if (!hydrated)
                return dispatcher.reject(id, hydrationError);
            return arguments;
        }

        /// `UserOrigin` routes call a member whose last parameter is the command's undo origin;
        /// every command arriving from the GUI is the user's own.
        template <typename Action, auto Service, auto Method, bool UserOrigin = false>
        static CommandReply forwardCall(Dispatcher& dispatcher, const CommandId& id,
                                        const RemoteActionCommand& command)
        {
            auto decoded = decode<Action>(dispatcher, id, command);
            if (auto* reply = std::get_if<CommandReply>(&decoded))
                return std::move(*reply);
            auto& service = std::invoke(Service, dispatcher.m_services);
            auto invoke = [&service](auto&&... values)
            {
                if constexpr (UserOrigin)
                    return std::invoke(Method, service, std::move(values)...,
                                       undo::CommandOrigin::User);
                else
                    return std::invoke(Method, service, std::move(values)...);
            };
            auto arguments = std::get<typename Action::Request>(std::move(decoded));

            if constexpr (Action::admission == actions::AdmissionSemantics::Asynchronous)
            {
                auto result = std::apply(invoke, std::move(arguments));
                if constexpr (isTask<decltype(result)>)
                    return dispatcher.launchAction<Action>(id,
                                                           staged(dispatcher, std::move(result)));
                else
                    return dispatcher.launchAction<Action>(
                        id, staged(dispatcher, completed(std::move(result))));
            }
            else if constexpr (std::is_void_v<decltype(std::apply(invoke, std::move(arguments)))>)
            {
                std::apply(invoke, std::move(arguments));
                return dispatcher.acceptEmpty<Action>(id);
            }
            else
            {
                return dispatcher.acceptValue<Action>(id, std::apply(invoke, std::move(arguments)));
            }
        }

        static CommandReply reloadSettings(Dispatcher& dispatcher, const CommandId& id,
                                           const RemoteActionCommand&)
        {
            if (const auto error = dispatcher.m_reloadSettings())
                return dispatcher.reject(id, error->detail, error->code);
            return dispatcher.acceptEmpty<actions::ReloadSettings>(id);
        }

        static CommandReply setEmailFlagged(Dispatcher& dispatcher, const CommandId& id,
                                            const RemoteActionCommand& command)
        {
            return dispatcher.dispatchDecoded<actions::MailQueueSetFlagged>(
                id, command,
                [&](std::string accountId, std::string emailId, const bool flagged)
                {
                    MessageSelection selection;
                    selection.emplace_back(SelectedEmail{.emailId = std::move(emailId)});
                    return dispatcher.launchAction<actions::MailQueueSetFlagged>(
                        id, dispatcher.m_services.mailMutationApplicationService()
                                .queueSetMessagesFlagged(std::move(accountId), std::nullopt,
                                                         std::move(selection), flagged));
                });
        }

        static CommandReply observeMailbox(Dispatcher& dispatcher, const CommandId& id,
                                           const RemoteActionCommand& command)
        {
            return dispatcher.dispatchDecoded<actions::MailboxObserve>(
                id, command,
                [&](QString observationId, std::string accountId, std::string mailboxId)
                {
                    if (observationId.isEmpty() ||
                        dispatcher.m_mailboxObservations.contains(observationId))
                        return dispatcher.reject(
                            id, QStringLiteral("The mailbox observation identifier is invalid."));
                    dispatcher.m_mailboxObservations.emplace(
                        observationId,
                        std::make_unique<MailboxObservation>(
                            dispatcher.m_services.mailQueryApplicationService().observeMailbox(
                                std::move(accountId), std::move(mailboxId))));
                    return dispatcher.acceptEmpty<actions::MailboxObserve>(id);
                });
        }

        static CommandReply unobserveMailbox(Dispatcher& dispatcher, const CommandId& id,
                                             const RemoteActionCommand& command)
        {
            return dispatcher.dispatchDecoded<actions::MailboxUnobserve>(
                id, command,
                [&](const QString& observationId)
                {
                    dispatcher.m_mailboxObservations.erase(observationId);
                    return dispatcher.acceptEmpty<actions::MailboxUnobserve>(id);
                });
        }

        static CommandReply runUndo(Dispatcher& dispatcher, const CommandId& id,
                                    const RemoteActionCommand&)
        {
            return dispatcher.launchAction<actions::Undo>(id, dispatcher.performUndo(false));
        }

        static CommandReply runRedo(Dispatcher& dispatcher, const CommandId& id,
                                    const RemoteActionCommand&)
        {
            return dispatcher.launchAction<actions::Redo>(id, dispatcher.performUndo(true));
        }

        static CommandReply undoSnapshot(Dispatcher& dispatcher, const CommandId& id,
                                         const RemoteActionCommand&)
        {
            auto& manager = dispatcher.m_services.undoManager();
            return dispatcher.acceptValue<actions::UndoSnapshot>(
                id, std::tuple{manager.state(), manager.entries()});
        }

        static CommandReply setDaemonLogSubscribed(Dispatcher& dispatcher, const CommandId& id,
                                                   const RemoteActionCommand& command)
        {
            return dispatcher.dispatchDecoded<actions::DeveloperLogSetSubscribed>(
                id, command,
                [&](const bool subscribed)
                {
                    dispatcher.setDaemonLogSubscribed(subscribed);
                    return dispatcher.acceptEmpty<actions::DeveloperLogSetSubscribed>(id);
                });
        }

        static CommandReply clearDaemonLog(Dispatcher& dispatcher, const CommandId& id,
                                           const RemoteActionCommand&)
        {
            LogStore::instance().clear();
            return dispatcher.acceptEmpty<actions::DeveloperLogClear>(id);
        }

        /// Result acknowledgement is handled before replay bookkeeping and never reaches routing.
        static CommandReply unrouted(Dispatcher& dispatcher, const CommandId& id,
                                     const RemoteActionCommand&)
        {
            return dispatcher.reject(id, QStringLiteral("The remote action is unsupported."),
                                     javelin::protocol::BoundaryErrorCode::UnsupportedOperation);
        }

        template <typename Action, Handler Function> struct Route
        {
            static constexpr std::uint16_t id = Action::id.value;
            static constexpr Handler handler = Function;
        };

        template <typename Action, auto Service, auto Method>
        using Forward = Route<Action, &forwardCall<Action, Service, Method>>;
        template <typename Action, auto Service, auto Method>
        using ForwardUserCommand = Route<Action, &forwardCall<Action, Service, Method, true>>;

        using S = DaemonServices;
        using CalendarReader = javelin::jmap::calendar::CalendarReader;

        using Routes = std::tuple<
            // Account and onboarding
            Forward<actions::RemoveConfiguredAccount, &S::accountRepository,
                    &javelin::jmap::cache::AccountRepository::removeConfiguredAccount>,
            Forward<actions::AccountBootstrap, &S::accountRefreshPort,
                    &AccountRefreshPort::bootstrapAccount>,
            Route<actions::ReloadSettings, &reloadSettings>,
            Forward<actions::OnboardingDiscover, &S::onboardingService,
                    &javelin::jmap::auth::AccountOnboardingService::discover>,
            Forward<actions::OnboardingStartOAuth, &S::onboardingService,
                    &javelin::jmap::auth::AccountOnboardingService::startOAuth>,
            Forward<actions::OnboardingFinishOAuth, &S::onboardingService,
                    &javelin::jmap::auth::AccountOnboardingService::finishOAuth>,
            Forward<actions::OnboardingAuthenticateManually, &S::onboardingService,
                    &javelin::jmap::auth::AccountOnboardingService::authenticateManually>,
            Forward<actions::OnboardingRevokeOAuth, &S::onboardingService,
                    &javelin::jmap::auth::AccountOnboardingService::revokeOAuth>,
            Forward<actions::OnboardingCancelOAuth, &S::onboardingService,
                    &javelin::jmap::auth::AccountOnboardingService::cancelOAuth>,

            // Calendar
            Forward<actions::CalendarReadCached, &S::calendarReader, &CalendarReader::loadCached>,
            Forward<actions::CalendarReadAccounts, &S::calendarReader, &CalendarReader::accounts>,
            Forward<actions::CalendarReadCalendars, &S::calendarReader, &CalendarReader::calendars>,
            Forward<actions::CalendarReadPendingInvitations, &S::calendarReader,
                    &CalendarReader::pendingInvitations>,
            Forward<actions::CalendarReadEvent, &S::calendarReader, &CalendarReader::event>,
            Forward<actions::CalendarReadParticipantIdentities, &S::calendarReader,
                    &CalendarReader::participantIdentities>,
            Forward<actions::CalendarRequestRange, &S::calendarApplicationService,
                    &CalendarApplicationService::requestCalendarRange>,
            Forward<actions::CalendarCreateEvent, &S::calendarApplicationService,
                    &CalendarApplicationService::createCalendarEvent>,
            Forward<actions::CalendarUpdateEvent, &S::calendarApplicationService,
                    &CalendarApplicationService::updateCalendarEvent>,
            Forward<actions::CalendarDeleteEvent, &S::calendarApplicationService,
                    &CalendarApplicationService::deleteCalendarEvent>,
            Forward<actions::CalendarRespondEvent, &S::calendarApplicationService,
                    &CalendarApplicationService::respondToCalendarEvent>,
            ForwardUserCommand<actions::CalendarSetSubscribed, &S::calendarApplicationService,
                               &CalendarApplicationService::setCalendarSubscribed>,
            Forward<actions::CalendarSetDefault, &S::calendarApplicationService,
                    &CalendarApplicationService::setDefaultCalendar>,
            Forward<actions::CalendarSetColor, &S::calendarApplicationService,
                    &CalendarApplicationService::setCalendarColor>,
            Forward<actions::CalendarSetColors, &S::calendarApplicationService,
                    &CalendarApplicationService::setCalendarColors>,
            Forward<actions::CalendarSetDefaultAlerts, &S::calendarApplicationService,
                    &CalendarApplicationService::setCalendarsDefaultAlerts>,
            Forward<actions::CalendarCreate, &S::calendarApplicationService,
                    &CalendarApplicationService::createCalendar>,
            Forward<actions::CalendarDelete, &S::calendarApplicationService,
                    &CalendarApplicationService::deleteCalendar>,
            Forward<actions::CalendarSetVisible, &S::calendarApplicationService,
                    &CalendarApplicationService::setCalendarVisible>,

            // Compose
            Forward<actions::ComposeOpen, &S::composeService, &ComposeService::open>,
            Forward<actions::ComposeLoadSenderIdentities, &S::composeService,
                    &ComposeService::loadSenderIdentities>,
            ForwardUserCommand<actions::ComposeSaveDraft, &S::composeService,
                               &ComposeService::saveDraft>,
            Forward<actions::ComposeSend, &S::composeService, &ComposeService::send>,
            Forward<actions::ComposeScheduleSend, &S::composeService,
                    &ComposeService::scheduleSend>,
            Forward<actions::ComposeCancelDeferredSend, &S::composeService,
                    &ComposeService::cancelDeferredSend>,
            Forward<actions::ComposeRefreshScheduledSends, &S::composeService,
                    &ComposeService::refreshScheduledSends>,
            Forward<actions::ComposeCancelScheduledSend, &S::composeService,
                    &ComposeService::cancelScheduledSend>,
            Forward<actions::ComposeLoadWorkingCopy, &S::composeService,
                    &ComposeService::loadWorkingCopy>,
            Forward<actions::ComposeStoreWorkingCopy, &S::composeService,
                    &ComposeService::storeWorkingCopy>,
            Forward<actions::ComposeDiscard, &S::composeService, &ComposeService::discard>,

            // Contacts
            Forward<actions::ContactRequestRefresh, &S::accountRefreshPort,
                    &AccountRefreshPort::requestContacts>,
            Forward<actions::ContactMutateAddressBook, &S::contactCommandPort,
                    &ContactCommandPort::mutateAddressBook>,
            Forward<actions::ContactSave, &S::contactCommandPort, &ContactCommandPort::saveContact>,
            Forward<actions::ContactSetStarred, &S::contactCommandPort,
                    &ContactCommandPort::setContactsStarred>,
            Forward<actions::ContactDelete, &S::contactCommandPort,
                    &ContactCommandPort::deleteContacts>,
            Forward<actions::ContactCreateGroup, &S::contactCommandPort,
                    &ContactCommandPort::createContactGroup>,
            Forward<actions::ContactDeleteGroup, &S::contactCommandPort,
                    &ContactCommandPort::deleteContactGroup>,
            Forward<actions::ContactSetGroupMembership, &S::contactCommandPort,
                    &ContactCommandPort::setContactGroupMembership>,
            Forward<actions::ContactCopy, &S::contactCommandPort, &ContactCommandPort::copyContact>,
            Forward<actions::ContactImport, &S::contactCommandPort,
                    &ContactCommandPort::importContacts>,
            Forward<actions::ContactMerge, &S::contactCommandPort,
                    &ContactCommandPort::mergeContacts>,
            Forward<actions::ContactUploadMedia, &S::contactCommandPort,
                    &ContactCommandPort::uploadContactMedia>,
            Forward<actions::ContactDownloadMedia, &S::contactCommandPort,
                    &ContactCommandPort::downloadContactMedia>,

            // Mail
            Forward<actions::MailQueueMailboxMutation, &S::mailMutationApplicationService,
                    &MailMutationApplicationService::queueMailboxSelectionMutation>,
            Forward<actions::MailTransferAcrossAccounts, &S::mailTransferCommandService,
                    &MailTransferCommandService::transfer>,
            Forward<actions::MailQueueDestroy, &S::mailMutationApplicationService,
                    &MailMutationApplicationService::queueDestroyMessages>,
            Forward<actions::MailQueueMarkUnread, &S::mailMutationApplicationService,
                    &MailMutationApplicationService::queueMarkMessagesUnread>,
            Forward<actions::MailQueueMarkRead, &S::mailMutationApplicationService,
                    &MailMutationApplicationService::queueMarkEmailRead>,
            Route<actions::MailQueueSetFlagged, &setEmailFlagged>,
            Forward<actions::MailQueueSetSelectionFlagged, &S::mailMutationApplicationService,
                    &MailMutationApplicationService::queueSetMessagesFlagged>,
            Forward<actions::MailQueueSetTag, &S::mailMutationApplicationService,
                    &MailMutationApplicationService::queueSetMessagesTag>,
            Forward<actions::MailSaveTagDefinition, &S::mailMutationApplicationService,
                    &MailMutationApplicationService::saveTagDefinition>,
            Forward<actions::MailDeleteTag, &S::mailMutationApplicationService,
                    &MailMutationApplicationService::deleteTag>,
            Forward<actions::MailSetMailboxSubscribed, &S::mailMutationApplicationService,
                    &MailMutationApplicationService::setMailboxSubscribed>,
            Forward<actions::MailCreateMailbox, &S::mailMutationApplicationService,
                    &MailMutationApplicationService::createMailbox>,
            Forward<actions::MailDestroyMailbox, &S::mailMutationApplicationService,
                    &MailMutationApplicationService::destroyMailbox>,
            Forward<actions::MailSubmitPending, &S::mailMutationApplicationService,
                    &MailMutationApplicationService::submitPendingEmailMutations>,
            Forward<actions::MessageContent, &S::messageContentApplicationService,
                    &MessageContentApplicationService::requestMessageContent>,
            Forward<actions::AttachmentDownload, &S::messageContentApplicationService,
                    &MessageContentApplicationService::requestAttachment>,
            Forward<actions::MessageSource, &S::messageContentApplicationService,
                    &MessageContentApplicationService::requestMessageSource>,
            Forward<actions::SaveMessages, &S::messageContentApplicationService,
                    &MessageContentApplicationService::saveMessages>,
            Forward<actions::StartMailExport, &S::mailExportPort, &MailExportPort::startExport>,
            Forward<actions::StartMailImport, &S::mailImportPort, &MailImportPort::startImport>,
            Route<actions::MailboxObserve, &observeMailbox>,
            Route<actions::MailboxUnobserve, &unobserveMailbox>,
            Forward<actions::MailboxWindow, &S::mailQueryApplicationService,
                    &MailQueryApplicationService::requestMailboxWindow>,
            Forward<actions::SearchWindow, &S::mailQueryApplicationService,
                    &MailQueryApplicationService::requestSearchWindow>,
            Forward<actions::SearchRetire, &S::mailQueryApplicationService,
                    &MailQueryApplicationService::retireSearchWindow>,
            Forward<actions::ThreadEnsure, &S::mailQueryApplicationService,
                    &MailQueryApplicationService::ensureThread>,

            // Sieve and identities
            Forward<actions::SieveList, &S::sieveApplicationService,
                    &SieveApplicationService::requestSieveScripts>,
            Forward<actions::SieveGet, &S::sieveApplicationService,
                    &SieveApplicationService::requestSieveScript>,
            Forward<actions::SieveValidate, &S::sieveApplicationService,
                    &SieveApplicationService::validateSieveScript>,
            Forward<actions::SieveSave, &S::sieveApplicationService,
                    &SieveApplicationService::saveSieveScript>,
            Forward<actions::SieveDelete, &S::sieveApplicationService,
                    &SieveApplicationService::deleteSieveScript>,
            Forward<actions::SieveActivate, &S::sieveApplicationService,
                    &SieveApplicationService::setSieveScriptActive>,
            Forward<actions::IdentityList, &S::identityCommandPort,
                    &IdentityCommandPort::requestSenderIdentities>,
            Forward<actions::IdentitySave, &S::identityCommandPort,
                    &IdentityCommandPort::saveSenderIdentity>,
            Forward<actions::IdentityDelete, &S::identityCommandPort,
                    &IdentityCommandPort::deleteSenderIdentity>,

            // History, background work, and developer tools
            Route<actions::Undo, &runUndo>, Route<actions::Redo, &runRedo>,
            Forward<actions::UndoAcknowledgeRemove, &S::undoManager,
                    &undo::UndoManager::acknowledgeAndRemove>,
            Forward<actions::UndoForget, &S::undoManager, &undo::UndoManager::forget>,
            Route<actions::UndoSnapshot, &undoSnapshot>,
            Forward<actions::WorkPause, &S::workScheduler, &WorkScheduler::pause>,
            Forward<actions::WorkResume, &S::workScheduler, &WorkScheduler::resume>,
            Forward<actions::WorkRetry, &S::workScheduler, &WorkScheduler::retry>,
            Forward<actions::WorkList, &S::workScheduler, &WorkScheduler::list>,
            Forward<actions::WorkSummary, &S::workScheduler, &WorkScheduler::summary>,
            Forward<actions::DeveloperDiagnosticsSnapshot, &S::developerDiagnosticsPort,
                    &DeveloperDiagnosticsPort::snapshot>,
            Forward<actions::DeveloperMailboxClear, &S::developerMaintenancePort,
                    &DeveloperMaintenancePort::clearMailboxCache>,
            Route<actions::DeveloperLogSetSubscribed, &setDaemonLogSubscribed>,
            Route<actions::DeveloperLogClear, &clearDaemonLog>,
            Route<actions::AcknowledgeRemoteActionResult, &unrouted>>;

        template <std::size_t... Index>
        static consteval auto makeTable(std::index_sequence<Index...>)
        {
            std::array<Handler, actions::actionCatalog.size()> table{};
            ((table[std::tuple_element_t<Index, Routes>::id] =
                  std::tuple_element_t<Index, Routes>::handler),
             ...);
            return table;
        }

        // Checks ids rather than the table's handlers: sanitizer builds do not treat a function
        // pointer comparison as a constant expression.
        template <std::size_t... Index>
        static consteval bool routesEveryActionOnce(std::index_sequence<Index...>)
        {
            std::array<bool, actions::actionCatalog.size()> routed{};
            bool unique = true;
            ((unique =
                  unique && !std::exchange(routed[std::tuple_element_t<Index, Routes>::id], true)),
             ...);
            return unique && std::ranges::all_of(routed, std::identity{});
        }
    };

    namespace
    {
        constexpr auto routeTable = DaemonRemoteActionRoutes::makeTable(
            std::make_index_sequence<std::tuple_size_v<DaemonRemoteActionRoutes::Routes>>{});

        static_assert(
            DaemonRemoteActionRoutes::routesEveryActionOnce(
                std::make_index_sequence<std::tuple_size_v<DaemonRemoteActionRoutes::Routes>>{}),
            "Every remote action has exactly one route");
    } // namespace

    CommandReply DaemonRemoteActionDispatcher::dispatchRemote(const CommandId& id,
                                                              const RemoteActionCommand& command)
    {
        if (command.action.value >= routeTable.size())
            return reject(id, QStringLiteral("The remote action is unsupported."),
                          javelin::protocol::BoundaryErrorCode::UnsupportedOperation);
        return routeTable[command.action.value](*this, id, command);
    }
} // namespace javelin::app
