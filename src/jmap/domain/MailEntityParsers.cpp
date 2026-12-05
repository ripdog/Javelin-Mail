#include "jmap/domain/MailEntityParsers.h"

#include <glaze/glaze.hpp>

#include <string>
#include <unordered_map>
#include <utility>

namespace
{

    template <typename T> struct RawParsedObject
    {
        std::optional<T> value;
        std::optional<std::string> error;
    };

    struct RawEmail
    {
        std::string id;
        std::optional<std::string> blobId;
        std::optional<std::string> threadId;
        std::optional<std::unordered_map<std::string, bool>> mailboxIds;
        std::optional<std::unordered_map<std::string, bool>> keywords;
        std::optional<std::uint64_t> size;
        std::optional<std::string> receivedAt;
        std::optional<std::string> sentAt;
        std::optional<std::vector<std::string>> messageId;
        std::optional<std::vector<std::string>> inReplyTo;
        std::optional<std::vector<std::string>> references;
        std::optional<bool> hasAttachment;
        std::optional<std::string> subject;
        std::optional<std::vector<javelin::jmap::domain::EmailAddress>> from;
        std::optional<std::vector<javelin::jmap::domain::EmailAddress>> to;
        std::optional<std::vector<javelin::jmap::domain::EmailAddress>> cc;
        std::optional<std::vector<javelin::jmap::domain::EmailAddress>> bcc;
        std::optional<std::vector<javelin::jmap::domain::EmailAddress>> replyTo;
        std::optional<std::string> preview;
    };

    struct RawIdentity
    {
        std::string id;
        std::string name;
        std::string email;
        std::optional<std::vector<javelin::jmap::domain::EmailAddress>> replyTo;
        std::optional<std::vector<javelin::jmap::domain::EmailAddress>> bcc;
        std::optional<std::string> textSignature;
        std::optional<std::string> htmlSignature;
        bool mayDelete = false;
    };

    [[nodiscard]] std::vector<std::string>
    enabledKeys(const std::unordered_map<std::string, bool>& values)
    {
        std::vector<std::string> keys;
        keys.reserve(values.size());

        for (const auto& [key, enabled] : values)
        {
            if (enabled)
            {
                keys.push_back(key);
            }
        }

        return keys;
    }

    template <typename RawType, typename DomainType, typename Convert>
    [[nodiscard]] javelin::jmap::domain::ParsedObject<DomainType>
    parseWithGlaze(std::string_view json, Convert&& convert)
    {
        std::string buffer{json};
        RawType raw{};
        const auto readError = glz::read<glz::opts{.error_on_unknown_keys = false}>(raw, buffer);
        if (readError)
        {
            return {
                .value = std::nullopt,
                .error = glz::format_error(readError, buffer),
            };
        }

        return {
            .value = std::forward<Convert>(convert)(std::move(raw)),
            .error = std::nullopt,
        };
    }

} // namespace

namespace javelin::jmap::domain
{

    ParsedObject<Mailbox> parseMailbox(std::string_view json)
    {
        return parseWithGlaze<Mailbox, Mailbox>(json, [](Mailbox mailbox) { return mailbox; });
    }

    ParsedObject<Thread> parseThread(std::string_view json)
    {
        return parseWithGlaze<Thread, Thread>(json, [](Thread thread) { return thread; });
    }

    ParsedObject<Email> parseEmail(std::string_view json)
    {
        return parseWithGlaze<RawEmail, Email>(
            json,
            [](RawEmail rawEmail)
            {
                return Email{
                    .id = std::move(rawEmail.id),
                    .blobId = rawEmail.blobId.value_or(std::string{}),
                    .threadId = rawEmail.threadId.value_or(std::string{}),
                    .mailboxIds = enabledKeys(
                        rawEmail.mailboxIds.value_or(std::unordered_map<std::string, bool>{})),
                    .keywords = enabledKeys(
                        rawEmail.keywords.value_or(std::unordered_map<std::string, bool>{})),
                    .size = rawEmail.size.value_or(0),
                    .receivedAt = rawEmail.receivedAt.value_or(std::string{}),
                    .sentAt = std::move(rawEmail.sentAt),
                    .messageId = rawEmail.messageId.value_or(std::vector<std::string>{}),
                    .inReplyTo = rawEmail.inReplyTo.value_or(std::vector<std::string>{}),
                    .references = rawEmail.references.value_or(std::vector<std::string>{}),
                    .hasAttachment = rawEmail.hasAttachment.value_or(false),
                    .subject = std::move(rawEmail.subject),
                    .from =
                        rawEmail.from.value_or(std::vector<javelin::jmap::domain::EmailAddress>{}),
                    .to = rawEmail.to.value_or(std::vector<javelin::jmap::domain::EmailAddress>{}),
                    .cc = rawEmail.cc.value_or(std::vector<javelin::jmap::domain::EmailAddress>{}),
                    .bcc =
                        rawEmail.bcc.value_or(std::vector<javelin::jmap::domain::EmailAddress>{}),
                    .replyTo = rawEmail.replyTo.value_or(
                        std::vector<javelin::jmap::domain::EmailAddress>{}),
                    .preview = std::move(rawEmail.preview),
                };
            });
    }

    std::optional<std::string> serializeEmail(const Email& email)
    {
        const auto enabledMap = [](const std::vector<std::string>& values)
        {
            std::unordered_map<std::string, bool> result;
            for (const auto& value : values)
                result.emplace(value, true);
            return result;
        };
        std::string json;
        if (glz::write_json(
                RawEmail{
                    .id = email.id,
                    .blobId = email.blobId,
                    .threadId = email.threadId,
                    .mailboxIds = enabledMap(email.mailboxIds),
                    .keywords = enabledMap(email.keywords),
                    .size = email.size,
                    .receivedAt = email.receivedAt,
                    .sentAt = email.sentAt,
                    .messageId = email.messageId,
                    .inReplyTo = email.inReplyTo,
                    .references = email.references,
                    .hasAttachment = email.hasAttachment,
                    .subject = email.subject,
                    .from = email.from,
                    .to = email.to,
                    .cc = email.cc,
                    .bcc = email.bcc,
                    .replyTo = email.replyTo,
                    .preview = email.preview,
                },
                json))
            return std::nullopt;
        return json;
    }

    ParsedObject<Identity> parseIdentity(std::string_view json)
    {
        return parseWithGlaze<RawIdentity, Identity>(
            json,
            [](RawIdentity identity)
            {
                return Identity{
                    .id = std::move(identity.id),
                    .name = std::move(identity.name),
                    .email = std::move(identity.email),
                    .replyTo = identity.replyTo.value_or(std::vector<EmailAddress>{}),
                    .bcc = identity.bcc.value_or(std::vector<EmailAddress>{}),
                    .textSignature = std::move(identity.textSignature),
                    .htmlSignature = std::move(identity.htmlSignature),
                    .mayDelete = identity.mayDelete,
                };
            });
    }

} // namespace javelin::jmap::domain
