#pragma once

#include "gui/settings/GuiSettings.h"
#include "gui/translation/GoogleTranslationBackend.h"
#include "gui/translation/TranslationCache.h"
#include "gui/translation/TranslationService.h"
#include "gui/translation/TranslationSettingsStore.h"
#include "jmap/cache/ContactReader.h"
#include "jmap/cache/MessageViewReader.h"
#include "jmap/contacts/ContactIdentityLookup.h"

#include <QByteArray>
#include <QNetworkAccessManager>
#include <QPromise>
#include <QTemporaryDir>

#include <map>
#include <string>

namespace javelin::tests
{
    class EmptyContactReader final : public javelin::jmap::cache::ContactReader
    {
      public:
        QMetaObject::Connection connectChanged(QObject*,
                                               std::function<void(const QString&)>) override
        {
            return {};
        }

        std::variant<std::vector<javelin::jmap::api::AddressBook>,
                     javelin::jmap::cache::DatabaseError>
        listAddressBooks(std::string_view, bool) const override
        {
            return std::vector<javelin::jmap::api::AddressBook>{};
        }

        std::variant<std::optional<std::string>, javelin::jmap::cache::DatabaseError>
        addressBookState(std::string_view) const override
        {
            return std::optional<std::string>{std::nullopt};
        }

        std::variant<std::optional<std::string>, javelin::jmap::cache::DatabaseError>
        contactState(std::string_view) const override
        {
            return std::optional<std::string>{std::nullopt};
        }

        std::variant<std::vector<javelin::jmap::cache::ContactAccount>,
                     javelin::jmap::cache::DatabaseError>
        listAccounts(std::optional<std::string_view>) const override
        {
            return std::vector<javelin::jmap::cache::ContactAccount>{};
        }

        std::variant<std::vector<javelin::jmap::contacts::ContactSummary>,
                     javelin::jmap::cache::DatabaseError>
        listContacts(std::string_view, std::optional<std::string_view>,
                     std::string_view) const override
        {
            return std::vector<javelin::jmap::contacts::ContactSummary>{};
        }

        std::variant<std::optional<javelin::jmap::contacts::ContactSummary>,
                     javelin::jmap::cache::DatabaseError>
        findContact(std::string_view, std::string_view) const override
        {
            return std::optional<javelin::jmap::contacts::ContactSummary>{std::nullopt};
        }

        std::variant<std::optional<javelin::jmap::contacts::ContactSummary>,
                     javelin::jmap::cache::DatabaseError>
        findByEmail(std::string_view, std::optional<std::string_view>) const override
        {
            return std::optional<javelin::jmap::contacts::ContactSummary>{std::nullopt};
        }

        std::variant<std::vector<std::string>, javelin::jmap::cache::DatabaseError>
        listEmailAddresses() const override
        {
            return std::vector<std::string>{};
        }
    };

    /// A message cache keyed by email id whose contents tests change as they go.
    class FakeMessageViewReader final : public javelin::jmap::cache::MessageViewReader
    {
      public:
        void store(javelin::jmap::cache::MessageViewSnapshot snapshot)
        {
            auto emailId = snapshot.email.id;
            m_snapshots.insert_or_assign(std::move(emailId), std::move(snapshot));
        }

        [[nodiscard]] javelin::jmap::cache::MessageViewResult
        load(std::string_view, std::string_view emailId) const override
        {
            const auto found = m_snapshots.find(std::string{emailId});
            if (found == m_snapshots.end())
                return std::optional<javelin::jmap::cache::MessageViewSnapshot>{std::nullopt};
            return std::optional<javelin::jmap::cache::MessageViewSnapshot>{found->second};
        }

        [[nodiscard]] QFuture<javelin::jmap::cache::MessageViewResult>
        loadAsync(std::string accountId, std::string emailId) const override
        {
            QPromise<javelin::jmap::cache::MessageViewResult> promise;
            promise.start();
            auto future = promise.future();
            promise.addResult(load(accountId, emailId));
            promise.finish();
            return future;
        }

      private:
        std::map<std::string, javelin::jmap::cache::MessageViewSnapshot> m_snapshots;
    };

    [[nodiscard]] inline javelin::jmap::cache::MessageViewSnapshot
    plainTextMessage(std::string emailId, std::string subject, std::string body)
    {
        javelin::jmap::cache::MessageViewSnapshot snapshot;
        snapshot.email.id = std::move(emailId);
        snapshot.email.receivedAt = "2026-09-29T08:00:00Z";
        snapshot.email.subject = std::move(subject);
        snapshot.plainTextBody = javelin::jmap::cache::MessageBody{
            .kind = javelin::jmap::cache::MessageBodyKind::PlainText,
            .partId = "1",
            .isTruncated = false,
            .value = std::move(body),
        };
        return snapshot;
    }

    /// The services a MessageViewContainer needs, with configuration isolated in a temporary
    /// XDG config home for the environment's lifetime. Members are declared in construction
    /// order: the config home is redirected before any settings store reads it.
    struct MessageReaderTestEnvironment
    {
        MessageReaderTestEnvironment() = default;
        MessageReaderTestEnvironment(const MessageReaderTestEnvironment&) = delete;
        MessageReaderTestEnvironment& operator=(const MessageReaderTestEnvironment&) = delete;

        ~MessageReaderTestEnvironment()
        {
            if (previousConfigHome.isNull())
                qunsetenv("XDG_CONFIG_HOME");
            else
                qputenv("XDG_CONFIG_HOME", previousConfigHome);
        }

        QTemporaryDir temporaryDirectory;
        QByteArray previousConfigHome = qgetenv("XDG_CONFIG_HOME");
        bool configHomeSet = qputenv("XDG_CONFIG_HOME", temporaryDirectory.path().toUtf8());
        javelin::gui::settings::GuiSettings settings{javelin::protocol::SettingsSnapshot{}};
        javelin::gui::translation::TranslationSettingsStore translationSettings;
        javelin::gui::translation::TranslationCache translationCache{
            temporaryDirectory.filePath(QStringLiteral("translations.sqlite"))};
        QNetworkAccessManager networkAccessManager;
        javelin::gui::translation::GoogleTranslationBackend googleBackend{networkAccessManager};
        javelin::gui::translation::TranslationService translationService{
            translationSettings, translationCache, googleBackend, std::string{}};
        EmptyContactReader contactReader;
        javelin::jmap::contacts::ContactIdentityLookup contactIdentityLookup{contactReader};
    };
} // namespace javelin::tests
