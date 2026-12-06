#pragma once

#include "jmap/api/MethodEnvelope.h"
#include "jmap/api/RequestBuilder.h"
#include "jmap/domain/MailEntities.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <variant>
#include <vector>

namespace javelin::jmap::api
{

    struct GetRequest
    {
        struct ResultReference
        {
            std::string resultOf;
            std::string name;
            std::string path;
        };

        std::string accountId;
        std::optional<std::vector<std::string>> ids;
        std::optional<ResultReference> idsReference;
        std::optional<std::vector<std::string>> properties;
    };

    struct MailboxGetResponse
    {
        std::string accountId;
        std::string state;
        std::vector<javelin::jmap::domain::Mailbox> list;
        std::vector<std::string> notFound;
    };

    struct IdentityGetResponse
    {
        std::string accountId;
        std::string state;
        std::vector<javelin::jmap::domain::Identity> list;
        std::vector<std::string> notFound;
    };

    /// The shared /changes response (RFC 8620 §5.2). Each data type derives its own empty
    /// type so a method call names the response it expects.
    struct ChangesResponse
    {
        std::string accountId;
        std::string oldState;
        std::string newState;
        bool hasMoreChanges = false;
        std::vector<std::string> created;
        std::vector<std::string> updated;
        std::vector<std::string> destroyed;
    };

    struct IdentityChangesResponse : ChangesResponse
    {
    };

    struct SetError
    {
        std::string type;
        std::optional<std::string> description;
        std::vector<std::string> properties;
        std::optional<std::string> existingId;
        // RFC 8621 §7.5 EmailSubmission/set details: `invalidRecipients` accompanies
        // invalidRecipients, `maxRecipients` tooManyRecipients, and `maxSize` tooLarge.
        std::optional<std::vector<std::string>> invalidRecipients = std::nullopt;
        std::optional<std::uint64_t> maxRecipients = std::nullopt;
        std::optional<std::uint64_t> maxSize = std::nullopt;
    };

    using IdentitySetError = SetError;
    using MailboxSetError = SetError;

    struct MailboxSetCreate
    {
        std::string name;
        std::optional<std::string> parentId;
        std::uint64_t sortOrder = 0;
        bool isSubscribed = true;
    };

    struct MailboxSetUpdate
    {
        std::optional<bool> isSubscribed;
    };

    struct MailboxSetRequest
    {
        std::string accountId;
        std::optional<std::string> ifInState;
        std::unordered_map<std::string, MailboxSetCreate> create;
        std::unordered_map<std::string, MailboxSetUpdate> update;
        std::vector<std::string> destroy;
        bool onDestroyRemoveEmails = false;
    };

    struct MailboxSetResponse
    {
        std::string accountId;
        std::string oldState;
        std::optional<std::string> newState;
        std::unordered_map<std::string, std::string> created;
        std::vector<std::string> updated;
        std::vector<std::string> destroyed;
        std::unordered_map<std::string, MailboxSetError> notCreated;
        std::unordered_map<std::string, MailboxSetError> notUpdated;
        std::unordered_map<std::string, MailboxSetError> notDestroyed;
    };

    struct IdentitySetCreate
    {
        std::string name;
        std::string email;
        std::vector<javelin::jmap::domain::EmailAddress> replyTo;
        std::vector<javelin::jmap::domain::EmailAddress> bcc;
        std::string textSignature;
        std::string htmlSignature;
    };

    struct IdentitySetUpdate
    {
        std::optional<std::string> name;
        std::optional<std::vector<javelin::jmap::domain::EmailAddress>> replyTo;
        std::optional<std::vector<javelin::jmap::domain::EmailAddress>> bcc;
        std::optional<std::string> textSignature;
        std::optional<std::string> htmlSignature;
    };

    struct IdentitySetRequest
    {
        std::string accountId;
        std::optional<std::string> ifInState;
        std::unordered_map<std::string, IdentitySetCreate> create;
        std::unordered_map<std::string, IdentitySetUpdate> update;
        std::vector<std::string> destroy;
    };

    struct IdentitySetResponse
    {
        std::string accountId;
        std::string oldState;
        std::optional<std::string> newState;
        std::unordered_map<std::string, std::string> created;
        std::vector<std::string> updated;
        std::vector<std::string> destroyed;
        std::unordered_map<std::string, IdentitySetError> notCreated;
        std::unordered_map<std::string, IdentitySetError> notUpdated;
        std::unordered_map<std::string, IdentitySetError> notDestroyed;
    };

    struct ThreadGetResponse
    {
        std::string accountId;
        std::string state;
        std::vector<javelin::jmap::domain::Thread> list;
        std::vector<std::string> notFound;
    };

    struct ChangesRequest
    {
        std::string accountId;
        std::string sinceState;
        std::optional<std::uint64_t> maxChanges;
    };

    struct EmailQueryFilter
    {
        std::optional<std::string> operatorName = std::nullopt;
        std::vector<EmailQueryFilter> conditions = {};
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

    struct EmailQuerySort
    {
        std::string property;
        bool isAscending = false;
    };

    struct EmailQueryRequest
    {
        std::string accountId;
        std::optional<EmailQueryFilter> filter;
        std::vector<EmailQuerySort> sort;
        std::optional<std::uint64_t> position;
        std::optional<std::string> anchor;
        std::int64_t anchorOffset = 0;
        std::optional<std::uint64_t> limit;
        bool collapseThreads = false;
        bool calculateTotal = false;
    };

    struct EmailQueryResponse
    {
        std::string accountId;
        std::string queryState;
        bool canCalculateChanges = false;
        std::uint64_t position = 0;
        std::vector<std::string> ids;
        std::optional<std::uint64_t> total;
        std::optional<std::uint64_t> limit;
    };

    // Mailbox/query without a filter or sort (RFC 8621 §2.3), used to enumerate the Mailbox ids of
    // an account that has more Mailboxes than one `ids: null` Mailbox/get may return.
    struct MailboxQueryRequest
    {
        std::string accountId;
        std::uint64_t position = 0;
        std::optional<std::uint64_t> limit;
    };

    struct MailboxQueryResponse
    {
        std::string accountId;
        std::string queryState;
        std::uint64_t position = 0;
        std::vector<std::string> ids;
        std::optional<std::uint64_t> total;
    };

    struct EmailQueryChangesRequest
    {
        std::string accountId;
        std::string sinceQueryState;
        std::optional<std::uint64_t> maxChanges;
        std::optional<std::string> upToId;
        std::optional<EmailQueryFilter> filter;
        std::vector<EmailQuerySort> sort;
        bool collapseThreads = false;
        bool calculateTotal = false;
    };

    struct AddedItem
    {
        std::string id;
        std::uint64_t index = 0;
    };

    struct EmailQueryChangesResponse
    {
        std::string accountId;
        std::string oldQueryState;
        std::string newQueryState;
        std::vector<AddedItem> added;
        std::vector<std::string> removed;
        bool hasMoreChanges = false;
        std::optional<std::uint64_t> total;
    };

    struct EmailContentBodyPart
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

    struct EmailBodyValue
    {
        bool isEncodingProblem = false;
        bool isTruncated = false;
        std::string value;
    };

    struct EmailContent
    {
        std::string id;
        std::vector<EmailContentBodyPart> textBody;
        std::vector<EmailContentBodyPart> htmlBody;
        std::vector<EmailContentBodyPart> attachments;
        std::unordered_map<std::string, EmailBodyValue> bodyValues;
    };

    struct EmailGetResponse
    {
        std::string accountId;
        std::string state;
        std::vector<javelin::jmap::domain::Email> list;
        std::vector<std::string> notFound;
        std::vector<EmailContent> bodyContents = {};
    };

    struct EmailGetBodyOptions
    {
        std::vector<std::string> bodyProperties;
        bool fetchTextBodyValues = false;
        bool fetchHTMLBodyValues = false;
        bool fetchAllBodyValues = false;
        std::optional<std::uint64_t> maxBodyValueBytes;
    };

    struct EmailContentGetRequest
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

    struct EmailContentGetResponse
    {
        std::string accountId;
        std::string state;
        std::vector<EmailContent> list;
        std::vector<std::string> notFound;
    };

    using EmailPatchValue = std::variant<std::nullptr_t, bool>;

    struct EmailSetUpdate
    {
        std::unordered_map<std::string, EmailPatchValue> patch;
    };

    struct EmailBodyValueCreate
    {
        std::string value;
        bool isTruncated = false;
    };

    struct EmailBodyPartCreate
    {
        std::optional<std::string> partId;
        std::optional<std::string> blobId;
        std::string type;
        std::optional<std::string> name;
        std::optional<std::string> disposition;
        std::optional<std::string> cid;
        std::optional<std::vector<EmailBodyPartCreate>> subParts;
    };

    struct EmailSetCreate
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
        std::optional<EmailBodyPartCreate> bodyStructure;
        std::unordered_map<std::string, EmailBodyValueCreate> bodyValues;
    };

    struct EmailSetCreated
    {
        std::string id;
        std::string blobId;
        std::string threadId;
        std::uint64_t size = 0;
    };

    struct EmailSetRequest
    {
        std::string accountId;
        std::optional<std::string> ifInState;
        std::unordered_map<std::string, EmailSetCreate> create;
        std::unordered_map<std::string, EmailSetUpdate> update;
        std::vector<std::string> destroy;
    };

    struct EmailSetResponse
    {
        std::string accountId;
        std::string oldState;
        std::string newState;
        std::unordered_map<std::string, EmailSetCreated> created;
        std::vector<std::string> updated;
        // Updated ids whose `updated` value reported properties the server changed beyond the
        // requested patch (RFC 8620 §5.3).
        std::vector<std::string> updatedWithServerChanges;
        std::vector<std::string> destroyed;
        std::unordered_map<std::string, SetError> notCreated;
        std::unordered_map<std::string, SetError> notUpdated;
        std::unordered_map<std::string, SetError> notDestroyed;
    };

    struct EmailCopyCreate
    {
        std::string id;
        std::optional<std::unordered_map<std::string, bool>> mailboxIds;
        std::optional<std::unordered_map<std::string, bool>> keywords;
        std::optional<std::string> receivedAt;
    };

    struct EmailCopyRequest
    {
        std::string fromAccountId;
        std::optional<std::string> ifFromInState;
        std::string accountId;
        std::optional<std::string> ifInState;
        std::unordered_map<std::string, EmailCopyCreate> create;
        bool onSuccessDestroyOriginal = false;
        std::optional<std::string> destroyFromIfInState;
    };

    struct EmailCopyResponse
    {
        std::string fromAccountId;
        std::string accountId;
        std::optional<std::string> oldState;
        std::string newState;
        std::unordered_map<std::string, EmailSetCreated> created;
        std::unordered_map<std::string, SetError> notCreated;
    };

    struct EmailImport
    {
        std::string blobId;
        std::unordered_map<std::string, bool> mailboxIds;
        std::unordered_map<std::string, bool> keywords;
        std::optional<std::string> receivedAt;
    };

    struct EmailImportRequest
    {
        std::string accountId;
        std::optional<std::string> ifInState;
        std::unordered_map<std::string, EmailImport> emails;
    };

    struct EmailImportResponse
    {
        std::string accountId;
        std::optional<std::string> oldState;
        std::string newState;
        std::unordered_map<std::string, EmailSetCreated> created;
        std::unordered_map<std::string, SetError> notCreated;
    };

    struct EnvelopeAddress
    {
        std::string email;
        std::unordered_map<std::string, std::optional<std::string>> parameters;
    };

    struct EmailSubmissionEnvelope
    {
        std::optional<EnvelopeAddress> mailFrom;
        std::vector<EnvelopeAddress> rcptTo;
    };

    struct EmailSubmissionCreate
    {
        std::string identityId;
        std::string emailId;
        std::optional<EmailSubmissionEnvelope> envelope;
    };

    using EmailSubmissionPatchValue = EmailPatchValue;

    // RFC 8621 §7 EmailSubmission.undoStatus.
    enum class EmailSubmissionUndoStatus
    {
        Pending,
        Final,
        Canceled,
    };

    // The only client change RFC 8621 §7 allows: setting undoStatus from pending to canceled.
    struct EmailSubmissionCancel
    {
    };

    struct EmailSubmissionSetRequest
    {
        std::string accountId;
        std::unordered_map<std::string, EmailSubmissionCreate> create;
        std::unordered_map<std::string, EmailSubmissionCancel> cancel = {};
        std::unordered_map<std::string, std::unordered_map<std::string, EmailSubmissionPatchValue>>
            onSuccessUpdateEmail;
    };

    // The EmailSubmission properties Javelin reads (RFC 8621 §7).
    struct EmailSubmission
    {
        std::string id;
        std::string identityId;
        std::string emailId;
        std::string threadId;
        // UTCDate the message was or will be released for delivery.
        std::string sendAt;
        EmailSubmissionUndoStatus undoStatus = EmailSubmissionUndoStatus::Final;

        bool operator==(const EmailSubmission&) const = default;
    };

    struct EmailSubmissionGetResponse
    {
        std::string accountId;
        std::string state;
        std::vector<EmailSubmission> list;
        std::vector<std::string> notFound;
    };

    // EmailSubmission/query (RFC 8621 §7.3) filtered by undoStatus and/or emailIds, unsorted.
    struct EmailSubmissionQueryRequest
    {
        std::string accountId;
        std::optional<EmailSubmissionUndoStatus> undoStatus;
        std::optional<std::vector<std::string>> emailIds;
        std::uint64_t position = 0;
        std::optional<std::uint64_t> limit;
    };

    struct EmailSubmissionQueryResponse
    {
        std::string accountId;
        std::string queryState;
        std::uint64_t position = 0;
        std::vector<std::string> ids;
        std::optional<std::uint64_t> total;
    };

    // The properties EmailSubmission/get requests for an EmailSubmission.
    [[nodiscard]] std::vector<std::string> emailSubmissionProperties();

    struct EmailSubmissionCreated
    {
        std::string id;
    };

    struct EmailSubmissionSetResponse
    {
        std::string accountId;
        std::string oldState;
        std::string newState;
        std::unordered_map<std::string, EmailSubmissionCreated> created;
        std::unordered_map<std::string, SetError> notCreated;
        std::vector<std::string> updated = {};
        std::unordered_map<std::string, SetError> notUpdated = {};
    };

    struct MailboxChangesResponse : ChangesResponse
    {
    };

    struct EmailChangesResponse : ChangesResponse
    {
    };

    [[nodiscard]] std::optional<std::string> serializeGetRequest(const GetRequest& request);
    [[nodiscard]] std::optional<std::string> serializeChangesRequest(const ChangesRequest& request);
    [[nodiscard]] std::optional<std::string>
    serializeIdentitySetRequest(const IdentitySetRequest& request);
    [[nodiscard]] std::optional<std::string>
    serializeMailboxSetRequest(const MailboxSetRequest& request);
    [[nodiscard]] std::optional<std::string>
    serializeEmailQueryRequest(const EmailQueryRequest& request);
    [[nodiscard]] std::optional<std::string>
    serializeEmailQueryChangesRequest(const EmailQueryChangesRequest& request);
    [[nodiscard]] std::optional<std::string>
    serializeEmailContentGetRequest(const EmailContentGetRequest& request);
    [[nodiscard]] std::optional<std::string>
    serializeEmailSetRequest(const EmailSetRequest& request);
    [[nodiscard]] std::optional<std::string>
    serializeEmailCopyRequest(const EmailCopyRequest& request);
    [[nodiscard]] std::optional<std::string>
    serializeEmailImportRequest(const EmailImportRequest& request);
    [[nodiscard]] std::optional<std::string>
    serializeEmailSubmissionSetRequest(const EmailSubmissionSetRequest& request);

    [[nodiscard]] ParsedEnvelope<IdentityGetResponse>
    parseIdentityGetResponse(std::string_view json);
    [[nodiscard]] ParsedEnvelope<IdentityChangesResponse>
    parseIdentityChangesResponse(std::string_view json);
    [[nodiscard]] ParsedEnvelope<IdentitySetResponse>
    parseIdentitySetResponse(std::string_view json);
    [[nodiscard]] ParsedEnvelope<MailboxGetResponse> parseMailboxGetResponse(std::string_view json);
    [[nodiscard]] ParsedEnvelope<MailboxSetResponse> parseMailboxSetResponse(std::string_view json);
    [[nodiscard]] ParsedEnvelope<EmailGetResponse> parseEmailGetResponse(std::string_view json);
    [[nodiscard]] ParsedEnvelope<ThreadGetResponse> parseThreadGetResponse(std::string_view json);
    [[nodiscard]] ParsedEnvelope<EmailQueryResponse> parseEmailQueryResponse(std::string_view json);
    [[nodiscard]] ParsedEnvelope<MailboxQueryResponse>
    parseMailboxQueryResponse(std::string_view json);
    [[nodiscard]] ParsedEnvelope<EmailQueryChangesResponse>
    parseEmailQueryChangesResponse(std::string_view json);
    [[nodiscard]] ParsedEnvelope<EmailContentGetResponse>
    parseEmailContentGetResponse(std::string_view json);
    [[nodiscard]] ParsedEnvelope<EmailSetResponse> parseEmailSetResponse(std::string_view json);
    [[nodiscard]] ParsedEnvelope<EmailCopyResponse> parseEmailCopyResponse(std::string_view json);
    [[nodiscard]] ParsedEnvelope<EmailImportResponse>
    parseEmailImportResponse(std::string_view json);
    [[nodiscard]] ParsedEnvelope<EmailSubmissionSetResponse>
    parseEmailSubmissionSetResponse(std::string_view json);
    [[nodiscard]] ParsedEnvelope<EmailSubmissionGetResponse>
    parseEmailSubmissionGetResponse(std::string_view json);
    [[nodiscard]] ParsedEnvelope<EmailSubmissionQueryResponse>
    parseEmailSubmissionQueryResponse(std::string_view json);
    [[nodiscard]] ParsedEnvelope<ChangesResponse> parseChangesResponse(std::string_view json);
    [[nodiscard]] ParsedEnvelope<MailboxChangesResponse>
    parseMailboxChangesResponse(std::string_view json);
    [[nodiscard]] ParsedEnvelope<EmailChangesResponse>
    parseEmailChangesResponse(std::string_view json);

    [[nodiscard]] std::optional<MethodRequest<IdentityGetResponse>>
    identityGet(const GetRequest& request);
    [[nodiscard]] std::optional<MethodRequest<IdentityChangesResponse>>
    identityChanges(const ChangesRequest& request);
    [[nodiscard]] std::optional<MethodRequest<IdentitySetResponse>>
    identitySet(const IdentitySetRequest& request);
    [[nodiscard]] std::optional<MethodRequest<MailboxGetResponse>>
    mailboxGet(const GetRequest& request);
    [[nodiscard]] std::optional<MethodRequest<MailboxSetResponse>>
    mailboxSet(const MailboxSetRequest& request);
    [[nodiscard]] std::optional<MethodRequest<MailboxQueryResponse>>
    mailboxQuery(const MailboxQueryRequest& request);
    [[nodiscard]] std::optional<MethodRequest<EmailGetResponse>>
    emailGet(const GetRequest& request,
             std::optional<EmailGetBodyOptions> bodyOptions = std::nullopt);
    [[nodiscard]] std::optional<MethodRequest<ThreadGetResponse>>
    threadGet(const GetRequest& request);
    [[nodiscard]] std::optional<MethodRequest<EmailQueryResponse>>
    emailQuery(const EmailQueryRequest& request);
    [[nodiscard]] std::optional<MethodRequest<EmailQueryChangesResponse>>
    emailQueryChanges(const EmailQueryChangesRequest& request);
    [[nodiscard]] std::optional<MethodRequest<MailboxChangesResponse>>
    mailboxChanges(const ChangesRequest& request);
    [[nodiscard]] std::optional<MethodRequest<EmailChangesResponse>>
    emailChanges(const ChangesRequest& request);
    [[nodiscard]] std::optional<MethodRequest<EmailContentGetResponse>>
    emailContentGet(const EmailContentGetRequest& request);
    [[nodiscard]] std::optional<MethodRequest<EmailSetResponse>>
    emailSet(const EmailSetRequest& request);
    [[nodiscard]] std::optional<MethodRequest<EmailCopyResponse>>
    emailCopy(const EmailCopyRequest& request);
    [[nodiscard]] std::optional<MethodRequest<EmailImportResponse>>
    emailImport(const EmailImportRequest& request);
    [[nodiscard]] std::optional<MethodRequest<EmailSubmissionSetResponse>>
    emailSubmissionSet(const EmailSubmissionSetRequest& request);
    [[nodiscard]] std::optional<MethodRequest<EmailSubmissionGetResponse>>
    emailSubmissionGet(const GetRequest& request);
    [[nodiscard]] std::optional<MethodRequest<EmailSubmissionQueryResponse>>
    emailSubmissionQuery(const EmailSubmissionQueryRequest& request);

    // The function that parses the arguments of each response type. Only the specializations are
    // defined, so reading a response type that has none fails to link.
    template <typename Response>
    using ResponseParser = ParsedEnvelope<Response> (*)(std::string_view);
    template <typename Response> extern const ResponseParser<Response> responseParser;

    template <>
    inline constexpr ResponseParser<IdentityGetResponse> responseParser<IdentityGetResponse> =
        &parseIdentityGetResponse;

    template <>
    inline constexpr ResponseParser<IdentityChangesResponse>
        responseParser<IdentityChangesResponse> = &parseIdentityChangesResponse;
    template <>
    inline constexpr ResponseParser<IdentitySetResponse> responseParser<IdentitySetResponse> =
        &parseIdentitySetResponse;

    template <>
    inline constexpr ResponseParser<MailboxGetResponse> responseParser<MailboxGetResponse> =
        &parseMailboxGetResponse;

    template <>
    inline constexpr ResponseParser<MailboxQueryResponse> responseParser<MailboxQueryResponse> =
        &parseMailboxQueryResponse;

    template <>
    inline constexpr ResponseParser<MailboxSetResponse> responseParser<MailboxSetResponse> =
        &parseMailboxSetResponse;

    template <>
    inline constexpr ResponseParser<EmailGetResponse> responseParser<EmailGetResponse> =
        &parseEmailGetResponse;

    template <>
    inline constexpr ResponseParser<ThreadGetResponse> responseParser<ThreadGetResponse> =
        &parseThreadGetResponse;

    template <>
    inline constexpr ResponseParser<EmailQueryResponse> responseParser<EmailQueryResponse> =
        &parseEmailQueryResponse;

    template <>
    inline constexpr ResponseParser<EmailContentGetResponse>
        responseParser<EmailContentGetResponse> = &parseEmailContentGetResponse;
    template <>
    inline constexpr ResponseParser<EmailQueryChangesResponse>
        responseParser<EmailQueryChangesResponse> = &parseEmailQueryChangesResponse;
    template <>
    inline constexpr ResponseParser<EmailSetResponse> responseParser<EmailSetResponse> =
        &parseEmailSetResponse;

    template <>
    inline constexpr ResponseParser<EmailCopyResponse> responseParser<EmailCopyResponse> =
        &parseEmailCopyResponse;

    template <>
    inline constexpr ResponseParser<EmailImportResponse> responseParser<EmailImportResponse> =
        &parseEmailImportResponse;

    template <>
    inline constexpr ResponseParser<EmailSubmissionSetResponse>
        responseParser<EmailSubmissionSetResponse> = &parseEmailSubmissionSetResponse;
    template <>
    inline constexpr ResponseParser<EmailSubmissionGetResponse>
        responseParser<EmailSubmissionGetResponse> = &parseEmailSubmissionGetResponse;
    template <>
    inline constexpr ResponseParser<EmailSubmissionQueryResponse>
        responseParser<EmailSubmissionQueryResponse> = &parseEmailSubmissionQueryResponse;
    template <>
    inline constexpr ResponseParser<EmailChangesResponse> responseParser<EmailChangesResponse> =
        &parseEmailChangesResponse;

    template <>
    inline constexpr ResponseParser<MailboxChangesResponse> responseParser<MailboxChangesResponse> =
        &parseMailboxChangesResponse;

    template <typename Response>
    [[nodiscard]] GetRequest::ResultReference resultReference(const CallHandle<Response>& handle,
                                                              std::string path)
    {
        return GetRequest::ResultReference{
            .resultOf = handle.callId,
            .name = handle.name,
            .path = std::move(path),
        };
    }

    template <typename Response>
    [[nodiscard]] GetRequest
    getRequestFrom(std::string accountId, const CallHandle<Response>& handle, std::string path,
                   std::optional<std::vector<std::string>> properties = std::nullopt)
    {
        return GetRequest{
            .accountId = std::move(accountId),
            .ids = std::nullopt,
            .idsReference = resultReference(handle, std::move(path)),
            .properties = std::move(properties),
        };
    }

} // namespace javelin::jmap::api
