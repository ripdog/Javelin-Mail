#include "jmap/api/MailMethods.h"

#include "jmap/domain/MailEntityParsers.h"

#include <glaze/glaze.hpp>

namespace
{

    struct RawGetRequest
    {
        std::string accountId;
        std::optional<std::vector<std::string>> ids;
        std::optional<javelin::jmap::api::GetRequest::ResultReference> idsReference;
        std::optional<std::vector<std::string>> properties;
    };

    struct RawEmailGetRequest
    {
        std::string accountId;
        std::optional<std::vector<std::string>> ids;
        std::optional<javelin::jmap::api::GetRequest::ResultReference> idsReference;
        std::optional<std::vector<std::string>> properties;
        std::optional<std::vector<std::string>> bodyProperties;
        std::optional<bool> fetchTextBodyValues;
        std::optional<bool> fetchHTMLBodyValues;
        std::optional<bool> fetchAllBodyValues;
        std::optional<std::uint64_t> maxBodyValueBytes;
    };

    struct RawMailboxGetResponse
    {
        std::string accountId;
        std::string state;
        std::vector<glz::generic> list;
        std::vector<std::string> notFound;
    };

    struct RawMailboxSetCreate
    {
        std::string name;
        std::optional<std::string> parentId;
        std::uint64_t sortOrder = 0;
        bool isSubscribed = true;
    };

    struct RawMailboxSetUpdate
    {
        std::optional<bool> isSubscribed;
    };

    struct RawMailboxSetRequest
    {
        std::string accountId;
        std::optional<std::string> ifInState;
        std::optional<std::unordered_map<std::string, RawMailboxSetCreate>> create;
        std::optional<std::unordered_map<std::string, RawMailboxSetUpdate>> update;
        std::optional<std::vector<std::string>> destroy;
        std::optional<bool> onDestroyRemoveEmails;
    };

    struct RawIdentityGetResponse
    {
        std::string accountId;
        std::string state;
        std::vector<glz::generic> list;
        std::vector<std::string> notFound;
    };

    struct RawIdentitySetCreate
    {
        std::string name;
        std::string email;
        std::vector<javelin::jmap::domain::EmailAddress> replyTo;
        std::vector<javelin::jmap::domain::EmailAddress> bcc;
        std::string textSignature;
        std::string htmlSignature;
    };

    struct RawIdentitySetUpdate
    {
        std::optional<std::string> name;
        std::optional<std::vector<javelin::jmap::domain::EmailAddress>> replyTo;
        std::optional<std::vector<javelin::jmap::domain::EmailAddress>> bcc;
        std::optional<std::string> textSignature;
        std::optional<std::string> htmlSignature;
    };

    struct RawIdentitySetRequest
    {
        std::string accountId;
        std::optional<std::string> ifInState;
        std::optional<std::unordered_map<std::string, RawIdentitySetCreate>> create;
        std::optional<std::unordered_map<std::string, RawIdentitySetUpdate>> update;
        std::optional<std::vector<std::string>> destroy;
    };

    struct RawEmailGetResponse
    {
        std::string accountId;
        std::string state;
        std::vector<glz::generic> list;
        std::vector<std::string> notFound;
    };

    struct RawThreadGetResponse
    {
        std::string accountId;
        std::string state;
        std::vector<glz::generic> list;
        std::vector<std::string> notFound;
    };

    struct RawChangesRequest
    {
        std::string accountId;
        std::string sinceState;
        std::optional<std::uint64_t> maxChanges;
    };

    struct RawEmailQueryFilter
    {
        std::optional<std::string> operatorName = std::nullopt;
        std::optional<std::vector<RawEmailQueryFilter>> conditions = std::nullopt;
        std::optional<std::string> inMailbox = std::nullopt;
        std::optional<std::string> text = std::nullopt;
        std::optional<std::string> from = std::nullopt;
        std::optional<std::string> to = std::nullopt;
        std::optional<std::string> cc = std::nullopt;
        std::optional<std::string> bcc = std::nullopt;
        std::optional<std::string> subject = std::nullopt;
        std::optional<std::string> body = std::nullopt;
        std::optional<std::string> hasKeyword = std::nullopt;
        std::optional<std::string> notKeyword = std::nullopt;
        std::optional<bool> hasAttachment = std::nullopt;
    };

    struct RawEmailQuerySort
    {
        std::string property;
        bool isAscending = false;
    };

    struct RawEmailQueryRequest
    {
        std::string accountId;
        std::optional<RawEmailQueryFilter> filter;
        std::vector<RawEmailQuerySort> sort;
        std::optional<std::uint64_t> position;
        std::optional<std::string> anchor;
        std::optional<std::int64_t> anchorOffset;
        std::optional<std::uint64_t> limit;
        bool collapseThreads = false;
        bool calculateTotal = false;
    };

    struct RawMailboxQueryRequest
    {
        std::string accountId;
        std::uint64_t position = 0;
        std::optional<std::uint64_t> limit;
        bool calculateTotal = true;
    };

    struct RawEmailQueryChangesRequest
    {
        std::string accountId;
        std::string sinceQueryState;
        std::optional<std::uint64_t> maxChanges;
        std::optional<std::string> upToId;
        std::optional<RawEmailQueryFilter> filter;
        std::vector<RawEmailQuerySort> sort;
        bool collapseThreads = false;
        bool calculateTotal = false;
    };

    struct RawEmailContentBodyPart
    {
        std::optional<std::string> partId;
        std::optional<std::string> blobId;
        std::uint64_t size = 0;
        std::optional<std::string> name;
        std::string type;
        std::optional<std::string> charset;
        std::optional<std::string> disposition;
        std::optional<std::string> cid;
    };

    struct RawEmailBodyValue
    {
        bool isEncodingProblem = false;
        bool isTruncated = false;
        std::string value;
    };

    struct RawEmailContent
    {
        std::string id;
        std::vector<RawEmailContentBodyPart> textBody;
        std::vector<RawEmailContentBodyPart> htmlBody;
        std::vector<RawEmailContentBodyPart> attachments;
        std::unordered_map<std::string, RawEmailBodyValue> bodyValues;
    };

    struct RawEmailContentGetRequest
    {
        std::string accountId;
        std::vector<std::string> ids;
        std::vector<std::string> properties;
        std::vector<std::string> bodyProperties;
        bool fetchTextBodyValues = false;
        bool fetchHTMLBodyValues = false;
        bool fetchAllBodyValues = false;
        std::optional<std::uint64_t> maxBodyValueBytes;
    };

    struct RawEmailContentGetResponse
    {
        std::string accountId;
        std::string state;
        std::vector<RawEmailContent> list;
        std::vector<std::string> notFound;
    };

    struct RawEmailBodyValueCreate
    {
        std::string value;
        bool isTruncated = false;
    };

    struct RawEmailBodyPartCreate
    {
        std::optional<std::string> partId;
        std::optional<std::string> blobId;
        std::string type;
        std::optional<std::string> name;
        std::optional<std::string> disposition;
        std::optional<std::string> cid;
        std::optional<std::vector<RawEmailBodyPartCreate>> subParts;
    };

    struct RawEmailSetCreate
    {
        std::unordered_map<std::string, bool> mailboxIds;
        std::unordered_map<std::string, bool> keywords;
        std::optional<std::vector<javelin::jmap::domain::EmailAddress>> from;
        std::optional<std::vector<javelin::jmap::domain::EmailAddress>> to;
        std::optional<std::vector<javelin::jmap::domain::EmailAddress>> cc;
        std::optional<std::vector<javelin::jmap::domain::EmailAddress>> bcc;
        std::optional<std::vector<javelin::jmap::domain::EmailAddress>> replyTo;
        std::optional<std::string> subject;
        std::optional<std::string> receivedAt;
        std::optional<std::string> sentAt;
        std::optional<std::vector<std::string>> messageId;
        std::optional<std::vector<std::string>> inReplyTo;
        std::optional<std::vector<std::string>> references;
        std::optional<RawEmailBodyPartCreate> bodyStructure;
        std::unordered_map<std::string, RawEmailBodyValueCreate> bodyValues;
    };

    struct RawEmailSetRequest
    {
        std::string accountId;
        std::optional<std::string> ifInState;
        std::optional<std::unordered_map<std::string, RawEmailSetCreate>> create;
        std::unordered_map<std::string,
                           std::unordered_map<std::string, javelin::jmap::api::EmailPatchValue>>
            update;
        std::optional<std::vector<std::string>> destroy;
    };

    struct RawCreatedId
    {
        std::string id;
    };

    // The shared shape of a /set response (RFC 8620 §5.3). The maps are optional because servers
    // send null for an empty one; `State` is optional where servers are known to send a null
    // newState.
    template <typename Created, typename State = std::optional<std::string>> struct RawSetResponse
    {
        std::string accountId;
        std::optional<std::string> oldState;
        State newState;
        std::optional<std::unordered_map<std::string, Created>> created;
        std::optional<std::unordered_map<std::string, glz::generic>> updated;
        std::optional<std::vector<std::string>> destroyed;
        std::optional<std::unordered_map<std::string, javelin::jmap::api::SetError>> notCreated;
        std::optional<std::unordered_map<std::string, javelin::jmap::api::SetError>> notUpdated;
        std::optional<std::unordered_map<std::string, javelin::jmap::api::SetError>> notDestroyed;
    };

    struct RawEmailCopyCreate
    {
        std::string id;
        std::optional<std::unordered_map<std::string, bool>> mailboxIds;
        std::optional<std::unordered_map<std::string, bool>> keywords;
        std::optional<std::string> receivedAt;
    };

    struct RawEmailCopyRequest
    {
        std::string fromAccountId;
        std::optional<std::string> ifFromInState;
        std::string accountId;
        std::optional<std::string> ifInState;
        std::unordered_map<std::string, RawEmailCopyCreate> create;
        bool onSuccessDestroyOriginal = false;
        std::optional<std::string> destroyFromIfInState;
    };

    struct RawEmailCopyResponse
    {
        std::string fromAccountId;
        std::string accountId;
        std::optional<std::string> oldState;
        std::string newState;
        std::optional<std::unordered_map<std::string, javelin::jmap::api::EmailSetCreated>> created;
        std::optional<std::unordered_map<std::string, javelin::jmap::api::SetError>> notCreated;
    };

    struct RawEmailImport
    {
        std::string blobId;
        std::unordered_map<std::string, bool> mailboxIds;
        std::unordered_map<std::string, bool> keywords;
        std::optional<std::string> receivedAt;
    };

    struct RawEmailImportRequest
    {
        std::string accountId;
        std::optional<std::string> ifInState;
        std::unordered_map<std::string, RawEmailImport> emails;
    };

    struct RawEmailImportResponse
    {
        std::string accountId;
        std::optional<std::string> oldState;
        std::string newState;
        std::optional<std::unordered_map<std::string, javelin::jmap::api::EmailSetCreated>> created;
        std::optional<std::unordered_map<std::string, javelin::jmap::api::SetError>> notCreated;
    };

    struct RawEnvelopeAddress
    {
        std::string email;
        std::unordered_map<std::string, std::optional<std::string>> parameters;
    };

    struct RawEmailSubmissionEnvelope
    {
        std::optional<RawEnvelopeAddress> mailFrom;
        std::vector<RawEnvelopeAddress> rcptTo;
    };

    struct RawEmailSubmissionCreate
    {
        std::string identityId;
        std::string emailId;
        std::optional<RawEmailSubmissionEnvelope> envelope;
    };

    struct RawEmailSubmissionUpdate
    {
        std::string undoStatus;
    };

    struct RawEmailSubmissionSetRequest
    {
        std::string accountId;
        std::optional<std::unordered_map<std::string, RawEmailSubmissionCreate>> create;
        std::optional<std::unordered_map<std::string, RawEmailSubmissionUpdate>> update;
        std::optional<std::unordered_map<
            std::string,
            std::unordered_map<std::string, javelin::jmap::api::EmailSubmissionPatchValue>>>
            onSuccessUpdateEmail;
    };

    struct RawEmailSubmission
    {
        std::string id;
        std::string identityId;
        std::string emailId;
        std::string threadId;
        std::string sendAt;
        std::string undoStatus;
    };

    struct RawEmailSubmissionGetResponse
    {
        std::string accountId;
        std::string state;
        std::vector<RawEmailSubmission> list;
        std::vector<std::string> notFound;
    };

    struct RawEmailSubmissionQueryFilter
    {
        std::optional<std::string> undoStatus;
        std::optional<std::vector<std::string>> emailIds;
    };

    struct RawEmailSubmissionQueryRequest
    {
        std::string accountId;
        RawEmailSubmissionQueryFilter filter;
        std::uint64_t position = 0;
        std::optional<std::uint64_t> limit;
        bool calculateTotal = true;
    };

    struct RawChangesResponse
    {
        std::string accountId;
        std::string oldState;
        std::string newState;
        bool hasMoreChanges = false;
        std::vector<std::string> created;
        std::vector<std::string> updated;
        std::vector<std::string> destroyed;
    };

    struct RawEmailQueryResponse
    {
        std::string accountId;
        std::string queryState;
        bool canCalculateChanges = false;
        std::uint64_t position = 0;
        std::vector<std::string> ids;
        std::optional<std::uint64_t> total;
        std::optional<std::uint64_t> limit;
    };

    struct RawAddedItem
    {
        std::string id;
        std::uint64_t index = 0;
    };

    struct RawEmailQueryChangesResponse
    {
        std::string accountId;
        std::string oldQueryState;
        std::string newQueryState;
        std::vector<RawAddedItem> added;
        std::vector<std::string> removed;
        bool hasMoreChanges = false;
        std::optional<std::uint64_t> total;
    };

} // namespace

template <> struct glz::meta<RawGetRequest>
{
    using T = RawGetRequest;

    static constexpr auto value = glz::object("accountId", &T::accountId, "ids", &T::ids, "#ids",
                                              &T::idsReference, "properties", &T::properties);
};

template <> struct glz::meta<RawEmailGetRequest>
{
    using T = RawEmailGetRequest;
    static constexpr auto value = glz::object(
        "accountId", &T::accountId, "ids", &T::ids, "#ids", &T::idsReference, "properties",
        &T::properties, "bodyProperties", &T::bodyProperties, "fetchTextBodyValues",
        &T::fetchTextBodyValues, "fetchHTMLBodyValues", &T::fetchHTMLBodyValues,
        "fetchAllBodyValues", &T::fetchAllBodyValues, "maxBodyValueBytes", &T::maxBodyValueBytes);
};

template <> struct glz::meta<RawEmailQueryFilter>
{
    using T = RawEmailQueryFilter;

    static constexpr auto value = glz::object(
        "operator", &T::operatorName, "conditions", &T::conditions, "inMailbox", &T::inMailbox,
        "text", &T::text, "from", &T::from, "to", &T::to, "cc", &T::cc, "bcc", &T::bcc, "subject",
        &T::subject, "body", &T::body, "hasKeyword", &T::hasKeyword, "notKeyword", &T::notKeyword,
        "hasAttachment", &T::hasAttachment);
};

namespace javelin::jmap::api
{

    namespace
    {

        template <typename T> [[nodiscard]] std::optional<std::string> serializeMethod(const T& raw)
        {
            std::string buffer;
            const auto writeError = glz::write_json(raw, buffer);
            if (writeError)
            {
                return std::nullopt;
            }

            return buffer;
        }

        template <typename T> [[nodiscard]] ParsedEnvelope<T> parseMethod(std::string_view json)
        {
            std::string buffer{json};
            T raw{};
            const auto readError =
                glz::read<glz::opts{.error_on_unknown_keys = false}>(raw, buffer);
            if (readError)
            {
                return {
                    .value = std::nullopt,
                    .error = glz::format_error(readError, buffer),
                };
            }

            return {
                .value = std::move(raw),
                .error = std::nullopt,
            };
        }

        template <typename Entity, typename Convert>
        [[nodiscard]] ParsedEnvelope<std::vector<Entity>>
        convertEntities(const std::vector<glz::generic>& rawEntities, Convert&& convert)
        {
            std::vector<Entity> entities;
            entities.reserve(rawEntities.size());

            for (const auto& rawEntity : rawEntities)
            {
                std::string encoded;
                const auto writeError = glz::write_json(rawEntity, encoded);
                if (writeError)
                {
                    return {
                        .value = std::nullopt,
                        .error = "Failed to serialize typed JMAP entity",
                    };
                }

                const auto parsed = std::forward<Convert>(convert)(encoded);
                if (!parsed.ok())
                {
                    return {
                        .value = std::nullopt,
                        .error = parsed.error,
                    };
                }

                entities.push_back(std::move(*parsed.value));
            }

            return {
                .value = std::move(entities),
                .error = std::nullopt,
            };
        }

        [[nodiscard]] EmailContentBodyPart convertBodyPart(const RawEmailContentBodyPart& part)
        {
            return EmailContentBodyPart{
                .partId = part.partId,
                .blobId = part.blobId,
                .size = part.size,
                .name = part.name,
                .type = part.type,
                .charset = part.charset,
                .disposition = part.disposition,
                .cid = part.cid,
            };
        }

        [[nodiscard]] EmailContent convertEmailContent(RawEmailContent raw)
        {
            EmailContent content{
                .id = std::move(raw.id),
                .textBody = {},
                .htmlBody = {},
                .attachments = {},
                .bodyValues = {},
            };

            content.textBody.reserve(raw.textBody.size());
            for (const auto& part : raw.textBody)
            {
                content.textBody.push_back(convertBodyPart(part));
            }

            content.htmlBody.reserve(raw.htmlBody.size());
            for (const auto& part : raw.htmlBody)
            {
                content.htmlBody.push_back(convertBodyPart(part));
            }

            content.attachments.reserve(raw.attachments.size());
            for (const auto& part : raw.attachments)
            {
                content.attachments.push_back(convertBodyPart(part));
            }

            for (auto& [partId, bodyValue] : raw.bodyValues)
            {
                content.bodyValues.emplace(std::move(partId),
                                           EmailBodyValue{
                                               .isEncodingProblem = bodyValue.isEncodingProblem,
                                               .isTruncated = bodyValue.isTruncated,
                                               .value = std::move(bodyValue.value),
                                           });
            }

            return content;
        }

        [[nodiscard]] RawEmailBodyPartCreate
        convertEmailBodyPartCreate(const EmailBodyPartCreate& part)
        {
            std::optional<std::vector<RawEmailBodyPartCreate>> subParts = std::nullopt;
            if (part.subParts.has_value())
            {
                std::vector<RawEmailBodyPartCreate> converted;
                converted.reserve(part.subParts->size());
                for (const auto& subPart : *part.subParts)
                {
                    converted.push_back(convertEmailBodyPartCreate(subPart));
                }
                subParts = std::move(converted);
            }

            return RawEmailBodyPartCreate{
                .partId = part.partId,
                .blobId = part.blobId,
                .type = part.type,
                .name = part.name,
                .disposition = part.disposition,
                .cid = part.cid,
                .subParts = std::move(subParts),
            };
        }

        template <typename Value>
        [[nodiscard]] std::unordered_map<std::string, Value>
        orEmpty(std::optional<std::unordered_map<std::string, Value>> values)
        {
            return std::move(values).value_or(std::unordered_map<std::string, Value>{});
        }

        [[nodiscard]] std::unordered_map<std::string, std::string>
        createdIds(std::optional<std::unordered_map<std::string, RawCreatedId>> created)
        {
            std::unordered_map<std::string, std::string> ids;
            for (auto& [creationId, value] : orEmpty(std::move(created)))
                ids.emplace(creationId, std::move(value.id));
            return ids;
        }

        [[nodiscard]] std::vector<std::string>
        updatedIds(const std::optional<std::unordered_map<std::string, glz::generic>>& updated)
        {
            std::vector<std::string> ids;
            if (updated.has_value())
                for (const auto& [id, serverChanges] : *updated)
                    ids.push_back(id);
            return ids;
        }

    } // namespace

    std::optional<std::string> serializeGetRequest(const GetRequest& request)
    {
        return serializeMethod(RawGetRequest{
            .accountId = request.accountId,
            .ids = request.ids,
            .idsReference = request.idsReference,
            .properties = request.properties,
        });
    }

    std::optional<std::string> serializeChangesRequest(const ChangesRequest& request)
    {
        return serializeMethod(RawChangesRequest{
            .accountId = request.accountId,
            .sinceState = request.sinceState,
            .maxChanges = request.maxChanges,
        });
    }

    std::optional<std::string> serializeMailboxSetRequest(const MailboxSetRequest& request)
    {
        std::optional<std::unordered_map<std::string, RawMailboxSetCreate>> create;
        if (!request.create.empty())
        {
            std::unordered_map<std::string, RawMailboxSetCreate> values;
            values.reserve(request.create.size());
            for (const auto& [creationId, mailbox] : request.create)
            {
                values.emplace(creationId, RawMailboxSetCreate{
                                               .name = mailbox.name,
                                               .parentId = mailbox.parentId,
                                               .sortOrder = mailbox.sortOrder,
                                               .isSubscribed = mailbox.isSubscribed,
                                           });
            }
            create = std::move(values);
        }

        std::optional<std::unordered_map<std::string, RawMailboxSetUpdate>> update;
        if (!request.update.empty())
        {
            std::unordered_map<std::string, RawMailboxSetUpdate> values;
            values.reserve(request.update.size());
            for (const auto& [mailboxId, patch] : request.update)
            {
                values.emplace(mailboxId, RawMailboxSetUpdate{.isSubscribed = patch.isSubscribed});
            }
            update = std::move(values);
        }
        return serializeMethod(RawMailboxSetRequest{
            .accountId = request.accountId,
            .ifInState = request.ifInState,
            .create = std::move(create),
            .update = std::move(update),
            .destroy = request.destroy.empty()
                           ? std::nullopt
                           : std::optional<std::vector<std::string>>{request.destroy},
            .onDestroyRemoveEmails = request.destroy.empty()
                                         ? std::nullopt
                                         : std::optional<bool>{request.onDestroyRemoveEmails},
        });
    }

    std::optional<std::string> serializeIdentitySetRequest(const IdentitySetRequest& request)
    {
        std::optional<std::unordered_map<std::string, RawIdentitySetCreate>> create;
        if (!request.create.empty())
        {
            std::unordered_map<std::string, RawIdentitySetCreate> values;
            values.reserve(request.create.size());
            for (const auto& [creationId, identity] : request.create)
            {
                values.emplace(creationId, RawIdentitySetCreate{
                                               .name = identity.name,
                                               .email = identity.email,
                                               .replyTo = identity.replyTo,
                                               .bcc = identity.bcc,
                                               .textSignature = identity.textSignature,
                                               .htmlSignature = identity.htmlSignature,
                                           });
            }
            create = std::move(values);
        }

        std::optional<std::unordered_map<std::string, RawIdentitySetUpdate>> update;
        if (!request.update.empty())
        {
            std::unordered_map<std::string, RawIdentitySetUpdate> values;
            values.reserve(request.update.size());
            for (const auto& [identityId, identity] : request.update)
            {
                values.emplace(identityId, RawIdentitySetUpdate{
                                               .name = identity.name,
                                               .replyTo = identity.replyTo,
                                               .bcc = identity.bcc,
                                               .textSignature = identity.textSignature,
                                               .htmlSignature = identity.htmlSignature,
                                           });
            }
            update = std::move(values);
        }

        return serializeMethod(RawIdentitySetRequest{
            .accountId = request.accountId,
            .ifInState = request.ifInState,
            .create = std::move(create),
            .update = std::move(update),
            .destroy = request.destroy.empty()
                           ? std::nullopt
                           : std::optional<std::vector<std::string>>{request.destroy},
        });
    }

    [[nodiscard]] RawEmailQueryFilter toRawEmailQueryFilter(const EmailQueryFilter& filter)
    {
        std::vector<RawEmailQueryFilter> conditions;
        conditions.reserve(filter.conditions.size());
        for (const auto& condition : filter.conditions)
        {
            conditions.push_back(toRawEmailQueryFilter(condition));
        }

        return RawEmailQueryFilter{
            .operatorName = filter.operatorName,
            .conditions = conditions.empty() ? std::nullopt : std::optional{std::move(conditions)},
            .inMailbox = filter.inMailbox,
            .text = filter.text,
            .from = filter.from,
            .to = filter.to,
            .cc = filter.cc,
            .bcc = filter.bcc,
            .subject = filter.subject,
            .body = filter.body,
            .hasKeyword = filter.hasKeyword,
            .notKeyword = filter.notKeyword,
            .hasAttachment = filter.hasAttachment,
        };
    }

    std::optional<std::string> serializeEmailQueryRequest(const EmailQueryRequest& request)
    {
        std::vector<RawEmailQuerySort> sort;
        sort.reserve(request.sort.size());
        for (const auto& comparator : request.sort)
        {
            sort.push_back(RawEmailQuerySort{
                .property = comparator.property,
                .isAscending = comparator.isAscending,
            });
        }

        return serializeMethod(RawEmailQueryRequest{
            .accountId = request.accountId,
            .filter =
                request.filter.has_value()
                    ? std::optional<RawEmailQueryFilter>{toRawEmailQueryFilter(*request.filter)}
                    : std::nullopt,
            .sort = std::move(sort),
            .position = request.position,
            .anchor = request.anchor,
            .anchorOffset = request.anchor.has_value()
                                ? std::optional<std::int64_t>{request.anchorOffset}
                                : std::nullopt,
            .limit = request.limit,
            .collapseThreads = request.collapseThreads,
            .calculateTotal = request.calculateTotal,
        });
    }

    std::optional<std::string>
    serializeEmailQueryChangesRequest(const EmailQueryChangesRequest& request)
    {
        std::vector<RawEmailQuerySort> sort;
        sort.reserve(request.sort.size());
        for (const auto& comparator : request.sort)
        {
            sort.push_back(RawEmailQuerySort{
                .property = comparator.property,
                .isAscending = comparator.isAscending,
            });
        }

        return serializeMethod(RawEmailQueryChangesRequest{
            .accountId = request.accountId,
            .sinceQueryState = request.sinceQueryState,
            .maxChanges = request.maxChanges,
            .upToId = request.upToId,
            .filter =
                request.filter.has_value()
                    ? std::optional<RawEmailQueryFilter>{toRawEmailQueryFilter(*request.filter)}
                    : std::nullopt,
            .sort = std::move(sort),
            .collapseThreads = request.collapseThreads,
            .calculateTotal = request.calculateTotal,
        });
    }

    std::optional<std::string>
    serializeEmailContentGetRequest(const EmailContentGetRequest& request)
    {
        return serializeMethod(RawEmailContentGetRequest{
            .accountId = request.accountId,
            .ids = request.ids,
            .properties = request.properties,
            .bodyProperties = request.bodyProperties,
            .fetchTextBodyValues = request.fetchTextBodyValues,
            .fetchHTMLBodyValues = request.fetchHTMLBodyValues,
            .fetchAllBodyValues = request.fetchAllBodyValues,
            .maxBodyValueBytes = request.maxBodyValueBytes,
        });
    }

    std::optional<std::string> serializeEmailSetRequest(const EmailSetRequest& request)
    {
        std::optional<std::unordered_map<std::string, RawEmailSetCreate>> rawCreate = std::nullopt;
        if (!request.create.empty())
        {
            std::unordered_map<std::string, RawEmailSetCreate> converted;
            converted.reserve(request.create.size());
            for (const auto& [creationId, create] : request.create)
            {
                std::unordered_map<std::string, RawEmailBodyValueCreate> bodyValues;
                bodyValues.reserve(create.bodyValues.size());
                for (const auto& [partId, bodyValue] : create.bodyValues)
                {
                    bodyValues.emplace(partId, RawEmailBodyValueCreate{
                                                   .value = bodyValue.value,
                                                   .isTruncated = bodyValue.isTruncated,
                                               });
                }

                converted.emplace(
                    creationId,
                    RawEmailSetCreate{
                        .mailboxIds = create.mailboxIds,
                        .keywords = create.keywords,
                        .from = create.from,
                        .to = create.to,
                        .cc = create.cc,
                        .bcc = create.bcc,
                        .replyTo = create.replyTo,
                        .subject = create.subject,
                        .receivedAt = create.receivedAt,
                        .sentAt = create.sentAt,
                        .messageId = create.messageId,
                        .inReplyTo = create.inReplyTo,
                        .references = create.references,
                        .bodyStructure =
                            create.bodyStructure.has_value()
                                ? std::optional<RawEmailBodyPartCreate>{convertEmailBodyPartCreate(
                                      *create.bodyStructure)}
                                : std::nullopt,
                        .bodyValues = std::move(bodyValues),
                    });
            }
            rawCreate = std::move(converted);
        }

        std::unordered_map<std::string,
                           std::unordered_map<std::string, javelin::jmap::api::EmailPatchValue>>
            rawUpdates;
        rawUpdates.reserve(request.update.size());
        for (const auto& [emailId, update] : request.update)
        {
            rawUpdates.emplace(emailId, update.patch);
        }

        return serializeMethod(RawEmailSetRequest{
            .accountId = request.accountId,
            .ifInState = request.ifInState,
            .create = std::move(rawCreate),
            .update = std::move(rawUpdates),
            .destroy = request.destroy.empty()
                           ? std::nullopt
                           : std::optional<std::vector<std::string>>{request.destroy},
        });
    }

    std::optional<std::string> serializeEmailCopyRequest(const EmailCopyRequest& request)
    {
        std::unordered_map<std::string, RawEmailCopyCreate> create;
        create.reserve(request.create.size());
        for (const auto& [creationId, value] : request.create)
        {
            create.emplace(creationId, RawEmailCopyCreate{
                                           .id = value.id,
                                           .mailboxIds = value.mailboxIds,
                                           .keywords = value.keywords,
                                           .receivedAt = value.receivedAt,
                                       });
        }

        return serializeMethod(RawEmailCopyRequest{
            .fromAccountId = request.fromAccountId,
            .ifFromInState = request.ifFromInState,
            .accountId = request.accountId,
            .ifInState = request.ifInState,
            .create = std::move(create),
            .onSuccessDestroyOriginal = request.onSuccessDestroyOriginal,
            .destroyFromIfInState = request.destroyFromIfInState,
        });
    }

    std::optional<std::string> serializeEmailImportRequest(const EmailImportRequest& request)
    {
        std::unordered_map<std::string, RawEmailImport> emails;
        emails.reserve(request.emails.size());
        for (const auto& [creationId, value] : request.emails)
        {
            emails.emplace(creationId, RawEmailImport{
                                           .blobId = value.blobId,
                                           .mailboxIds = value.mailboxIds,
                                           .keywords = value.keywords,
                                           .receivedAt = value.receivedAt,
                                       });
        }

        return serializeMethod(RawEmailImportRequest{
            .accountId = request.accountId,
            .ifInState = request.ifInState,
            .emails = std::move(emails),
        });
    }

    std::optional<std::string>
    serializeEmailSubmissionSetRequest(const EmailSubmissionSetRequest& request)
    {
        std::unordered_map<std::string, RawEmailSubmissionCreate> create;
        create.reserve(request.create.size());
        for (const auto& [creationId, submission] : request.create)
        {
            create.emplace(
                creationId,
                RawEmailSubmissionCreate{
                    .identityId = submission.identityId,
                    .emailId = submission.emailId,
                    .envelope =
                        submission.envelope.has_value()
                            ? std::optional<RawEmailSubmissionEnvelope>{RawEmailSubmissionEnvelope{
                                  .mailFrom =
                                      submission.envelope->mailFrom.has_value()
                                          ? std::optional<RawEnvelopeAddress>{RawEnvelopeAddress{
                                                .email = submission.envelope->mailFrom->email,
                                                .parameters =
                                                    submission.envelope->mailFrom->parameters,
                                            }}
                                          : std::nullopt,
                                  .rcptTo =
                                      [&submission]()
                                  {
                                      std::vector<RawEnvelopeAddress> recipients;
                                      recipients.reserve(submission.envelope->rcptTo.size());
                                      for (const auto& recipient : submission.envelope->rcptTo)
                                      {
                                          recipients.push_back(RawEnvelopeAddress{
                                              .email = recipient.email,
                                              .parameters = recipient.parameters,
                                          });
                                      }
                                      return recipients;
                                  }(),
                              }}
                            : std::nullopt,
                });
        }

        std::unordered_map<std::string, RawEmailSubmissionUpdate> update;
        for (const auto& [submissionId, cancel] : request.cancel)
        {
            static_cast<void>(cancel);
            update.emplace(submissionId, RawEmailSubmissionUpdate{.undoStatus = "canceled"});
        }

        return serializeMethod(RawEmailSubmissionSetRequest{
            .accountId = request.accountId,
            .create = create.empty() ? std::nullopt : std::optional{std::move(create)},
            .update = update.empty() ? std::nullopt : std::optional{std::move(update)},
            .onSuccessUpdateEmail =
                request.onSuccessUpdateEmail.empty()
                    ? std::nullopt
                    : std::optional<std::unordered_map<
                          std::string,
                          std::unordered_map<
                              std::string, EmailSubmissionPatchValue>>>{request
                                                                            .onSuccessUpdateEmail},
        });
    }

    ParsedEnvelope<IdentityGetResponse> parseIdentityGetResponse(std::string_view json)
    {
        const auto parsed = parseMethod<RawIdentityGetResponse>(json);
        if (!parsed.ok())
        {
            return {
                .value = std::nullopt,
                .error = parsed.error,
            };
        }

        const auto list = convertEntities<javelin::jmap::domain::Identity>(
            parsed.value->list, [](const std::string& entityJson)
            { return javelin::jmap::domain::parseIdentity(entityJson); });
        if (!list.ok())
        {
            return {
                .value = std::nullopt,
                .error = list.error,
            };
        }

        return {
            .value =
                IdentityGetResponse{
                    .accountId = std::move(parsed.value->accountId),
                    .state = std::move(parsed.value->state),
                    .list = std::move(*list.value),
                    .notFound = std::move(parsed.value->notFound),
                },
            .error = std::nullopt,
        };
    }

    ParsedEnvelope<IdentityChangesResponse> parseIdentityChangesResponse(std::string_view json)
    {
        const auto parsed = parseMethod<RawChangesResponse>(json);
        if (!parsed.ok())
        {
            return {.value = std::nullopt, .error = parsed.error};
        }

        return {
            .value =
                IdentityChangesResponse{
                    .accountId = std::move(parsed.value->accountId),
                    .oldState = std::move(parsed.value->oldState),
                    .newState = std::move(parsed.value->newState),
                    .hasMoreChanges = parsed.value->hasMoreChanges,
                    .created = std::move(parsed.value->created),
                    .updated = std::move(parsed.value->updated),
                    .destroyed = std::move(parsed.value->destroyed),
                },
            .error = std::nullopt,
        };
    }

    ParsedEnvelope<IdentitySetResponse> parseIdentitySetResponse(std::string_view json)
    {
        auto parsed = parseMethod<RawSetResponse<RawCreatedId>>(json);
        if (!parsed.ok())
            return {.value = std::nullopt, .error = parsed.error};
        auto& raw = *parsed.value;
        return {
            .value =
                IdentitySetResponse{
                    .accountId = std::move(raw.accountId),
                    .oldState = raw.oldState.value_or(std::string{}),
                    .newState = std::move(raw.newState),
                    .created = createdIds(std::move(raw.created)),
                    .updated = updatedIds(raw.updated),
                    .destroyed = std::move(raw.destroyed).value_or(std::vector<std::string>{}),
                    .notCreated = orEmpty(std::move(raw.notCreated)),
                    .notUpdated = orEmpty(std::move(raw.notUpdated)),
                    .notDestroyed = orEmpty(std::move(raw.notDestroyed)),
                },
            .error = std::nullopt,
        };
    }

    ParsedEnvelope<MailboxGetResponse> parseMailboxGetResponse(std::string_view json)
    {
        const auto parsed = parseMethod<RawMailboxGetResponse>(json);
        if (!parsed.ok())
        {
            return {
                .value = std::nullopt,
                .error = parsed.error,
            };
        }

        const auto list = convertEntities<javelin::jmap::domain::Mailbox>(
            parsed.value->list, [](const std::string& entityJson)
            { return javelin::jmap::domain::parseMailbox(entityJson); });
        if (!list.ok())
        {
            return {
                .value = std::nullopt,
                .error = list.error,
            };
        }

        return {
            .value =
                MailboxGetResponse{
                    .accountId = std::move(parsed.value->accountId),
                    .state = std::move(parsed.value->state),
                    .list = std::move(*list.value),
                    .notFound = std::move(parsed.value->notFound),
                },
            .error = std::nullopt,
        };
    }

    ParsedEnvelope<MailboxSetResponse> parseMailboxSetResponse(std::string_view json)
    {
        auto parsed = parseMethod<RawSetResponse<RawCreatedId>>(json);
        if (!parsed.ok())
            return {.value = std::nullopt, .error = parsed.error};
        auto& raw = *parsed.value;
        return {
            .value =
                MailboxSetResponse{
                    .accountId = std::move(raw.accountId),
                    .oldState = raw.oldState.value_or(std::string{}),
                    .newState = std::move(raw.newState),
                    .created = createdIds(std::move(raw.created)),
                    .updated = updatedIds(raw.updated),
                    .destroyed = std::move(raw.destroyed).value_or(std::vector<std::string>{}),
                    .notCreated = orEmpty(std::move(raw.notCreated)),
                    .notUpdated = orEmpty(std::move(raw.notUpdated)),
                    .notDestroyed = orEmpty(std::move(raw.notDestroyed)),
                },
            .error = std::nullopt,
        };
    }

    ParsedEnvelope<EmailGetResponse> parseEmailGetResponse(std::string_view json)
    {
        const auto parsed = parseMethod<RawEmailGetResponse>(json);
        if (!parsed.ok())
        {
            return {
                .value = std::nullopt,
                .error = parsed.error,
            };
        }

        std::vector<EmailContent> bodyContents;
        auto list = convertEntities<javelin::jmap::domain::Email>(
            parsed.value->list,
            [&bodyContents](const std::string& entityJson)
            {
                auto email = javelin::jmap::domain::parseEmail(entityJson);
                if (!email.ok())
                    return email;
                const auto content = parseMethod<RawEmailContent>(entityJson);
                if (!content.ok())
                    return javelin::jmap::domain::ParsedObject<javelin::jmap::domain::Email>{
                        .value = std::nullopt, .error = content.error};
                if (!content.value->textBody.empty())
                    bodyContents.push_back(convertEmailContent(*content.value));
                return email;
            });
        if (!list.ok())
        {
            return {
                .value = std::nullopt,
                .error = list.error,
            };
        }

        return {
            .value =
                EmailGetResponse{
                    .accountId = std::move(parsed.value->accountId),
                    .state = std::move(parsed.value->state),
                    .list = std::move(*list.value),
                    .notFound = std::move(parsed.value->notFound),
                    .bodyContents = std::move(bodyContents),
                },
            .error = std::nullopt,
        };
    }

    ParsedEnvelope<ThreadGetResponse> parseThreadGetResponse(std::string_view json)
    {
        const auto parsed = parseMethod<RawThreadGetResponse>(json);
        if (!parsed.ok())
        {
            return {
                .value = std::nullopt,
                .error = parsed.error,
            };
        }

        const auto list = convertEntities<javelin::jmap::domain::Thread>(
            parsed.value->list, [](const std::string& entityJson)
            { return javelin::jmap::domain::parseThread(entityJson); });
        if (!list.ok())
        {
            return {
                .value = std::nullopt,
                .error = list.error,
            };
        }

        return {
            .value =
                ThreadGetResponse{
                    .accountId = std::move(parsed.value->accountId),
                    .state = std::move(parsed.value->state),
                    .list = std::move(*list.value),
                    .notFound = std::move(parsed.value->notFound),
                },
            .error = std::nullopt,
        };
    }

    ParsedEnvelope<EmailQueryResponse> parseEmailQueryResponse(std::string_view json)
    {
        const auto parsed = parseMethod<RawEmailQueryResponse>(json);
        if (!parsed.ok())
        {
            return {
                .value = std::nullopt,
                .error = parsed.error,
            };
        }

        return {
            .value =
                EmailQueryResponse{
                    .accountId = std::move(parsed.value->accountId),
                    .queryState = std::move(parsed.value->queryState),
                    .canCalculateChanges = parsed.value->canCalculateChanges,
                    .position = parsed.value->position,
                    .ids = std::move(parsed.value->ids),
                    .total = parsed.value->total,
                    .limit = parsed.value->limit,
                },
            .error = std::nullopt,
        };
    }

    ParsedEnvelope<MailboxQueryResponse> parseMailboxQueryResponse(std::string_view json)
    {
        const auto parsed = parseMethod<RawEmailQueryResponse>(json);
        if (!parsed.ok())
            return {.value = std::nullopt, .error = parsed.error};
        return {
            .value =
                MailboxQueryResponse{
                    .accountId = std::move(parsed.value->accountId),
                    .queryState = std::move(parsed.value->queryState),
                    .position = parsed.value->position,
                    .ids = std::move(parsed.value->ids),
                    .total = parsed.value->total,
                },
            .error = std::nullopt,
        };
    }

    ParsedEnvelope<EmailQueryChangesResponse> parseEmailQueryChangesResponse(std::string_view json)
    {
        const auto parsed = parseMethod<RawEmailQueryChangesResponse>(json);
        if (!parsed.ok())
        {
            return {
                .value = std::nullopt,
                .error = parsed.error,
            };
        }

        std::vector<AddedItem> added;
        added.reserve(parsed.value->added.size());
        for (const auto& item : parsed.value->added)
        {
            added.push_back(AddedItem{
                .id = item.id,
                .index = item.index,
            });
        }

        return {
            .value =
                EmailQueryChangesResponse{
                    .accountId = std::move(parsed.value->accountId),
                    .oldQueryState = std::move(parsed.value->oldQueryState),
                    .newQueryState = std::move(parsed.value->newQueryState),
                    .added = std::move(added),
                    .removed = std::move(parsed.value->removed),
                    .hasMoreChanges = parsed.value->hasMoreChanges,
                    .total = parsed.value->total,
                },
            .error = std::nullopt,
        };
    }

    ParsedEnvelope<EmailContentGetResponse> parseEmailContentGetResponse(std::string_view json)
    {
        const auto parsed = parseMethod<RawEmailContentGetResponse>(json);
        if (!parsed.ok())
        {
            return {
                .value = std::nullopt,
                .error = parsed.error,
            };
        }

        EmailContentGetResponse response{
            .accountId = std::move(parsed.value->accountId),
            .state = std::move(parsed.value->state),
            .list = {},
            .notFound = std::move(parsed.value->notFound),
        };
        response.list.reserve(parsed.value->list.size());
        for (auto& rawContent : parsed.value->list)
        {
            response.list.push_back(convertEmailContent(rawContent));
        }

        return {
            .value = std::move(response),
            .error = std::nullopt,
        };
    }

    ParsedEnvelope<EmailSetResponse> parseEmailSetResponse(std::string_view json)
    {
        auto parsed = parseMethod<RawSetResponse<EmailSetCreated, std::string>>(json);
        if (!parsed.ok())
            return {.value = std::nullopt, .error = parsed.error};
        auto& raw = *parsed.value;
        std::vector<std::string> updatedWithServerChanges;
        if (raw.updated.has_value())
            for (const auto& [emailId, serverChanges] : *raw.updated)
                if (serverChanges.is_object() && !serverChanges.get_object().empty())
                    updatedWithServerChanges.push_back(emailId);
        return {
            .value =
                EmailSetResponse{
                    .accountId = std::move(raw.accountId),
                    .oldState = raw.oldState.value_or(std::string{}),
                    .newState = std::move(raw.newState),
                    .created = orEmpty(std::move(raw.created)),
                    .updated = updatedIds(raw.updated),
                    .updatedWithServerChanges = std::move(updatedWithServerChanges),
                    .destroyed = std::move(raw.destroyed).value_or(std::vector<std::string>{}),
                    .notCreated = orEmpty(std::move(raw.notCreated)),
                    .notUpdated = orEmpty(std::move(raw.notUpdated)),
                    .notDestroyed = orEmpty(std::move(raw.notDestroyed)),
                },
            .error = std::nullopt,
        };
    }

    ParsedEnvelope<EmailCopyResponse> parseEmailCopyResponse(std::string_view json)
    {
        auto parsed = parseMethod<RawEmailCopyResponse>(json);
        if (!parsed.ok())
        {
            return {
                .value = std::nullopt,
                .error = parsed.error,
            };
        }

        return {
            .value =
                EmailCopyResponse{
                    .fromAccountId = std::move(parsed.value->fromAccountId),
                    .accountId = std::move(parsed.value->accountId),
                    .oldState = std::move(parsed.value->oldState),
                    .newState = std::move(parsed.value->newState),
                    .created = orEmpty(std::move(parsed.value->created)),
                    .notCreated = orEmpty(std::move(parsed.value->notCreated)),
                },
            .error = std::nullopt,
        };
    }

    ParsedEnvelope<EmailImportResponse> parseEmailImportResponse(std::string_view json)
    {
        auto parsed = parseMethod<RawEmailImportResponse>(json);
        if (!parsed.ok())
        {
            return {
                .value = std::nullopt,
                .error = parsed.error,
            };
        }

        return {
            .value =
                EmailImportResponse{
                    .accountId = std::move(parsed.value->accountId),
                    .oldState = std::move(parsed.value->oldState),
                    .newState = std::move(parsed.value->newState),
                    .created = orEmpty(std::move(parsed.value->created)),
                    .notCreated = orEmpty(std::move(parsed.value->notCreated)),
                },
            .error = std::nullopt,
        };
    }

    ParsedEnvelope<EmailSubmissionSetResponse>
    parseEmailSubmissionSetResponse(std::string_view json)
    {
        auto parsed = parseMethod<RawSetResponse<EmailSubmissionCreated, std::string>>(json);
        if (!parsed.ok())
            return {.value = std::nullopt, .error = parsed.error};
        auto& raw = *parsed.value;
        return {
            .value =
                EmailSubmissionSetResponse{
                    .accountId = std::move(raw.accountId),
                    .oldState = raw.oldState.value_or(std::string{}),
                    .newState = std::move(raw.newState),
                    .created = orEmpty(std::move(raw.created)),
                    .notCreated = orEmpty(std::move(raw.notCreated)),
                    .updated = updatedIds(raw.updated),
                    .notUpdated = orEmpty(std::move(raw.notUpdated)),
                },
            .error = std::nullopt,
        };
    }

    std::vector<std::string> emailSubmissionProperties()
    {
        return {"id", "identityId", "emailId", "threadId", "sendAt", "undoStatus"};
    }

    ParsedEnvelope<EmailSubmissionGetResponse>
    parseEmailSubmissionGetResponse(std::string_view json)
    {
        const auto parsed = parseMethod<RawEmailSubmissionGetResponse>(json);
        if (!parsed.ok())
            return {.value = std::nullopt, .error = parsed.error};
        std::vector<EmailSubmission> list;
        list.reserve(parsed.value->list.size());
        for (auto& raw : parsed.value->list)
        {
            EmailSubmissionUndoStatus undoStatus = EmailSubmissionUndoStatus::Final;
            if (raw.undoStatus == "pending")
                undoStatus = EmailSubmissionUndoStatus::Pending;
            else if (raw.undoStatus == "canceled")
                undoStatus = EmailSubmissionUndoStatus::Canceled;
            else if (raw.undoStatus != "final")
                return {
                    .value = std::nullopt,
                    .error = "EmailSubmission " + raw.id + " has an unknown undoStatus \"" +
                             raw.undoStatus + "\"",
                };
            list.push_back(EmailSubmission{
                .id = std::move(raw.id),
                .identityId = std::move(raw.identityId),
                .emailId = std::move(raw.emailId),
                .threadId = std::move(raw.threadId),
                .sendAt = std::move(raw.sendAt),
                .undoStatus = undoStatus,
            });
        }
        return {
            .value =
                EmailSubmissionGetResponse{
                    .accountId = std::move(parsed.value->accountId),
                    .state = std::move(parsed.value->state),
                    .list = std::move(list),
                    .notFound = std::move(parsed.value->notFound),
                },
            .error = std::nullopt,
        };
    }

    ParsedEnvelope<EmailSubmissionQueryResponse>
    parseEmailSubmissionQueryResponse(std::string_view json)
    {
        const auto parsed = parseMethod<RawEmailQueryResponse>(json);
        if (!parsed.ok())
            return {.value = std::nullopt, .error = parsed.error};
        return {
            .value =
                EmailSubmissionQueryResponse{
                    .accountId = std::move(parsed.value->accountId),
                    .queryState = std::move(parsed.value->queryState),
                    .position = parsed.value->position,
                    .ids = std::move(parsed.value->ids),
                    .total = parsed.value->total,
                },
            .error = std::nullopt,
        };
    }

    ParsedEnvelope<ChangesResponse> parseChangesResponse(std::string_view json)
    {
        const auto parsed = parseMethod<RawChangesResponse>(json);
        if (!parsed.ok())
        {
            return {
                .value = std::nullopt,
                .error = parsed.error,
            };
        }

        return {
            .value =
                ChangesResponse{
                    .accountId = std::move(parsed.value->accountId),
                    .oldState = std::move(parsed.value->oldState),
                    .newState = std::move(parsed.value->newState),
                    .hasMoreChanges = parsed.value->hasMoreChanges,
                    .created = std::move(parsed.value->created),
                    .updated = std::move(parsed.value->updated),
                    .destroyed = std::move(parsed.value->destroyed),
                },
            .error = std::nullopt,
        };
    }

    ParsedEnvelope<EmailChangesResponse> parseEmailChangesResponse(std::string_view json)
    {
        const auto parsed = parseChangesResponse(json);
        if (!parsed.ok() || !parsed.value.has_value())
        {
            return {
                .value = std::nullopt,
                .error = parsed.error,
            };
        }

        return {
            .value =
                EmailChangesResponse{
                    .accountId = std::move(parsed.value->accountId),
                    .oldState = std::move(parsed.value->oldState),
                    .newState = std::move(parsed.value->newState),
                    .hasMoreChanges = parsed.value->hasMoreChanges,
                    .created = std::move(parsed.value->created),
                    .updated = std::move(parsed.value->updated),
                    .destroyed = std::move(parsed.value->destroyed),
                },
            .error = std::nullopt,
        };
    }

    ParsedEnvelope<MailboxChangesResponse> parseMailboxChangesResponse(std::string_view json)
    {
        const auto parsed = parseChangesResponse(json);
        if (!parsed.ok() || !parsed.value.has_value())
        {
            return {
                .value = std::nullopt,
                .error = parsed.error,
            };
        }

        return {
            .value =
                MailboxChangesResponse{
                    ChangesResponse{
                        .accountId = std::move(parsed.value->accountId),
                        .oldState = std::move(parsed.value->oldState),
                        .newState = std::move(parsed.value->newState),
                        .hasMoreChanges = parsed.value->hasMoreChanges,
                        .created = std::move(parsed.value->created),
                        .updated = std::move(parsed.value->updated),
                        .destroyed = std::move(parsed.value->destroyed),
                    },
                },
            .error = std::nullopt,
        };
    }

    std::optional<MethodRequest<IdentityGetResponse>> identityGet(const GetRequest& request)
    {
        const auto arguments = serializeGetRequest(request);
        if (!arguments.has_value())
        {
            return std::nullopt;
        }

        return MethodRequest<IdentityGetResponse>{
            .name = "Identity/get",
            .arguments = *arguments,
        };
    }

    std::optional<MethodRequest<IdentityChangesResponse>>
    identityChanges(const ChangesRequest& request)
    {
        const auto arguments = serializeChangesRequest(request);
        if (!arguments.has_value())
            return std::nullopt;
        return MethodRequest<IdentityChangesResponse>{
            .name = "Identity/changes",
            .arguments = *arguments,
        };
    }

    std::optional<MethodRequest<IdentitySetResponse>> identitySet(const IdentitySetRequest& request)
    {
        const auto arguments = serializeIdentitySetRequest(request);
        if (!arguments.has_value())
            return std::nullopt;
        return MethodRequest<IdentitySetResponse>{
            .name = "Identity/set",
            .arguments = *arguments,
        };
    }

    std::optional<MethodRequest<MailboxGetResponse>> mailboxGet(const GetRequest& request)
    {
        const auto arguments = serializeGetRequest(request);
        if (!arguments.has_value())
        {
            return std::nullopt;
        }

        return MethodRequest<MailboxGetResponse>{
            .name = "Mailbox/get",
            .arguments = *arguments,
        };
    }

    std::optional<MethodRequest<MailboxSetResponse>> mailboxSet(const MailboxSetRequest& request)
    {
        const auto arguments = serializeMailboxSetRequest(request);
        if (!arguments.has_value())
            return std::nullopt;
        return MethodRequest<MailboxSetResponse>{
            .name = "Mailbox/set",
            .arguments = *arguments,
        };
    }

    std::optional<MethodRequest<MailboxQueryResponse>>
    mailboxQuery(const MailboxQueryRequest& request)
    {
        const auto arguments = serializeMethod(RawMailboxQueryRequest{
            .accountId = request.accountId,
            .position = request.position,
            .limit = request.limit,
        });
        if (!arguments.has_value())
            return std::nullopt;
        return MethodRequest<MailboxQueryResponse>{
            .name = "Mailbox/query",
            .arguments = *arguments,
        };
    }

    std::optional<MethodRequest<EmailGetResponse>>
    emailGet(const GetRequest& request, std::optional<EmailGetBodyOptions> bodyOptions)
    {
        const auto arguments = serializeMethod(RawEmailGetRequest{
            .accountId = request.accountId,
            .ids = request.ids,
            .idsReference = request.idsReference,
            .properties = request.properties,
            .bodyProperties =
                bodyOptions ? std::optional{bodyOptions->bodyProperties} : std::nullopt,
            .fetchTextBodyValues =
                bodyOptions ? std::optional{bodyOptions->fetchTextBodyValues} : std::nullopt,
            .fetchHTMLBodyValues =
                bodyOptions ? std::optional{bodyOptions->fetchHTMLBodyValues} : std::nullopt,
            .fetchAllBodyValues =
                bodyOptions ? std::optional{bodyOptions->fetchAllBodyValues} : std::nullopt,
            .maxBodyValueBytes = bodyOptions ? bodyOptions->maxBodyValueBytes : std::nullopt,
        });
        if (!arguments.has_value())
        {
            return std::nullopt;
        }

        return MethodRequest<EmailGetResponse>{
            .name = "Email/get",
            .arguments = *arguments,
        };
    }

    std::optional<MethodRequest<ThreadGetResponse>> threadGet(const GetRequest& request)
    {
        const auto arguments = serializeGetRequest(request);
        if (!arguments.has_value())
        {
            return std::nullopt;
        }

        return MethodRequest<ThreadGetResponse>{
            .name = "Thread/get",
            .arguments = *arguments,
        };
    }

    std::optional<MethodRequest<EmailQueryResponse>> emailQuery(const EmailQueryRequest& request)
    {
        const auto arguments = serializeEmailQueryRequest(request);
        if (!arguments.has_value())
        {
            return std::nullopt;
        }

        return MethodRequest<EmailQueryResponse>{
            .name = "Email/query",
            .arguments = *arguments,
        };
    }

    std::optional<MethodRequest<EmailQueryChangesResponse>>
    emailQueryChanges(const EmailQueryChangesRequest& request)
    {
        const auto arguments = serializeEmailQueryChangesRequest(request);
        if (!arguments.has_value())
        {
            return std::nullopt;
        }

        return MethodRequest<EmailQueryChangesResponse>{
            .name = "Email/queryChanges",
            .arguments = *arguments,
        };
    }

    std::optional<MethodRequest<EmailChangesResponse>> emailChanges(const ChangesRequest& request)
    {
        const auto arguments = serializeChangesRequest(request);
        if (!arguments.has_value())
        {
            return std::nullopt;
        }

        return MethodRequest<EmailChangesResponse>{
            .name = "Email/changes",
            .arguments = *arguments,
        };
    }

    std::optional<MethodRequest<MailboxChangesResponse>>
    mailboxChanges(const ChangesRequest& request)
    {
        const auto arguments = serializeChangesRequest(request);
        if (!arguments.has_value())
        {
            return std::nullopt;
        }

        return MethodRequest<MailboxChangesResponse>{
            .name = "Mailbox/changes",
            .arguments = *arguments,
        };
    }

    std::optional<MethodRequest<EmailContentGetResponse>>
    emailContentGet(const EmailContentGetRequest& request)
    {
        const auto arguments = serializeEmailContentGetRequest(request);
        if (!arguments.has_value())
        {
            return std::nullopt;
        }

        return MethodRequest<EmailContentGetResponse>{
            .name = "Email/get",
            .arguments = *arguments,
        };
    }

    std::optional<MethodRequest<EmailSetResponse>> emailSet(const EmailSetRequest& request)
    {
        const auto arguments = serializeEmailSetRequest(request);
        if (!arguments.has_value())
        {
            return std::nullopt;
        }

        return MethodRequest<EmailSetResponse>{
            .name = "Email/set",
            .arguments = *arguments,
        };
    }

    std::optional<MethodRequest<EmailCopyResponse>> emailCopy(const EmailCopyRequest& request)
    {
        const auto arguments = serializeEmailCopyRequest(request);
        if (!arguments.has_value())
            return std::nullopt;

        return MethodRequest<EmailCopyResponse>{
            .name = "Email/copy",
            .arguments = *arguments,
        };
    }

    std::optional<MethodRequest<EmailImportResponse>> emailImport(const EmailImportRequest& request)
    {
        const auto arguments = serializeEmailImportRequest(request);
        if (!arguments.has_value())
            return std::nullopt;

        return MethodRequest<EmailImportResponse>{
            .name = "Email/import",
            .arguments = *arguments,
        };
    }

    std::optional<MethodRequest<EmailSubmissionGetResponse>>
    emailSubmissionGet(const GetRequest& request)
    {
        const auto arguments = serializeGetRequest(request);
        if (!arguments.has_value())
            return std::nullopt;
        return MethodRequest<EmailSubmissionGetResponse>{
            .name = "EmailSubmission/get",
            .arguments = *arguments,
        };
    }

    std::optional<MethodRequest<EmailSubmissionQueryResponse>>
    emailSubmissionQuery(const EmailSubmissionQueryRequest& request)
    {
        std::optional<std::string> undoStatus;
        if (request.undoStatus.has_value())
        {
            switch (*request.undoStatus)
            {
            case EmailSubmissionUndoStatus::Pending:
                undoStatus = "pending";
                break;
            case EmailSubmissionUndoStatus::Final:
                undoStatus = "final";
                break;
            case EmailSubmissionUndoStatus::Canceled:
                undoStatus = "canceled";
                break;
            }
        }
        const auto arguments = serializeMethod(RawEmailSubmissionQueryRequest{
            .accountId = request.accountId,
            .filter = {.undoStatus = std::move(undoStatus), .emailIds = request.emailIds},
            .position = request.position,
            .limit = request.limit,
        });
        if (!arguments.has_value())
            return std::nullopt;
        return MethodRequest<EmailSubmissionQueryResponse>{
            .name = "EmailSubmission/query",
            .arguments = *arguments,
        };
    }

    std::optional<MethodRequest<EmailSubmissionSetResponse>>
    emailSubmissionSet(const EmailSubmissionSetRequest& request)
    {
        const auto arguments = serializeEmailSubmissionSetRequest(request);
        if (!arguments.has_value())
        {
            return std::nullopt;
        }

        return MethodRequest<EmailSubmissionSetResponse>{
            .name = "EmailSubmission/set",
            .arguments = *arguments,
        };
    }

} // namespace javelin::jmap::api
