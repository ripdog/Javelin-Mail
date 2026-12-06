#include "jmap/api/MailMethods.h"

#include "jmap/api/SetArguments.h"
#include "jmap/domain/MailEntityParsers.h"

#include <glaze/glaze.hpp>

#include <concepts>
#include <ranges>

namespace
{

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

    // The shared shape of a /get response (RFC 8620 §5.1).
    template <typename Item> struct RawGetResponse
    {
        std::string accountId;
        std::string state;
        std::vector<Item> list;
        std::vector<std::string> notFound;
    };

    struct RawMailboxQueryRequest
    {
        std::string accountId;
        std::uint64_t position = 0;
        std::optional<std::uint64_t> limit;
        bool calculateTotal = true;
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

    struct RawEmailCopyResponse
    {
        std::string fromAccountId;
        std::string accountId;
        std::optional<std::string> oldState;
        std::string newState;
        std::optional<std::unordered_map<std::string, javelin::jmap::api::EmailSetCreated>> created;
        std::optional<std::unordered_map<std::string, javelin::jmap::api::SetError>> notCreated;
    };

    struct RawEmailImportResponse
    {
        std::string accountId;
        std::optional<std::string> oldState;
        std::string newState;
        std::optional<std::unordered_map<std::string, javelin::jmap::api::EmailSetCreated>> created;
        std::optional<std::unordered_map<std::string, javelin::jmap::api::SetError>> notCreated;
    };

    struct RawEmailSubmissionUpdate
    {
        std::string undoStatus;
    };

    struct RawEmailSubmissionSetRequest
    {
        std::string accountId;
        std::unordered_map<std::string, javelin::jmap::api::EmailSubmissionCreate> create;
        std::unordered_map<std::string, RawEmailSubmissionUpdate> update;
        std::unordered_map<
            std::string,
            std::unordered_map<std::string, javelin::jmap::api::EmailSubmissionPatchValue>>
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

} // namespace

template <> struct glz::meta<javelin::jmap::api::GetRequest>
{
    using T = javelin::jmap::api::GetRequest;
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

template <> struct glz::meta<javelin::jmap::api::EmailQueryFilter>
{
    using T = javelin::jmap::api::EmailQueryFilter;

    static constexpr auto value = glz::object(
        "operator", &T::operatorName, "conditions", &T::conditions, "inMailbox", &T::inMailbox,
        "text", &T::text, "from", &T::from, "to", &T::to, "cc", &T::cc, "bcc", &T::bcc, "subject",
        &T::subject, "body", &T::body, "hasKeyword", &T::hasKeyword, "notKeyword", &T::notKeyword,
        "hasAttachment", &T::hasAttachment);

    template <class Value>
    static constexpr bool skip_if(const Value& value, const std::string_view key,
                                  const glz::meta_context&)
    {
        if constexpr (requires { value.empty(); })
            return key == "conditions" && value.empty();
        else
            return false;
    }
};

// anchorOffset defaults to 0 and only applies with an anchor (RFC 8620 section 5.5).
template <> struct glz::meta<javelin::jmap::api::EmailQueryRequest>
{
    template <class Value>
    static constexpr bool skip_if(const Value& value, const std::string_view key,
                                  const glz::meta_context&)
    {
        if constexpr (std::is_same_v<Value, std::int64_t>)
            return key == "anchorOffset" && value == 0;
        else
            return false;
    }
};

template <>
struct glz::meta<javelin::jmap::api::MailboxSetRequest> : javelin::jmap::api::OmitEmptySetArguments
{
};
template <>
struct glz::meta<javelin::jmap::api::IdentitySetRequest> : javelin::jmap::api::OmitEmptySetArguments
{
};
template <>
struct glz::meta<javelin::jmap::api::EmailSetRequest> : javelin::jmap::api::OmitEmptySetArguments
{
};
template <>
struct glz::meta<RawEmailSubmissionSetRequest> : javelin::jmap::api::OmitEmptySetArguments
{
};
/// An Email update is its PatchObject.
template <> struct glz::meta<javelin::jmap::api::EmailSetUpdate>
{
    static constexpr auto value = &javelin::jmap::api::EmailSetUpdate::patch;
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

        template <std::derived_from<ChangesResponse> Response>
        [[nodiscard]] ParsedEnvelope<Response> parseChangesAs(std::string_view json)
        {
            auto parsed = parseMethod<ChangesResponse>(json);
            if (!parsed.ok())
                return {.value = std::nullopt, .error = parsed.error};
            return {.value = Response{std::move(*parsed.value)}, .error = std::nullopt};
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
        return serializeMethod(request);
    }

    std::optional<std::string> serializeChangesRequest(const ChangesRequest& request)
    {
        return serializeMethod(request);
    }

    std::optional<std::string> serializeMailboxSetRequest(const MailboxSetRequest& request)
    {
        return serializeMethod(request);
    }

    std::optional<std::string> serializeIdentitySetRequest(const IdentitySetRequest& request)
    {
        return serializeMethod(request);
    }

    std::optional<std::string> serializeEmailQueryRequest(const EmailQueryRequest& request)
    {
        return serializeMethod(request);
    }

    std::optional<std::string>
    serializeEmailQueryChangesRequest(const EmailQueryChangesRequest& request)
    {
        return serializeMethod(request);
    }

    std::optional<std::string>
    serializeEmailContentGetRequest(const EmailContentGetRequest& request)
    {
        return serializeMethod(request);
    }

    std::optional<std::string> serializeEmailSetRequest(const EmailSetRequest& request)
    {
        return serializeMethod(request);
    }

    std::optional<std::string> serializeEmailCopyRequest(const EmailCopyRequest& request)
    {
        return serializeMethod(request);
    }

    std::optional<std::string> serializeEmailImportRequest(const EmailImportRequest& request)
    {
        return serializeMethod(request);
    }

    std::optional<std::string>
    serializeEmailSubmissionSetRequest(const EmailSubmissionSetRequest& request)
    {
        // RFC 8621 §7: cancelling is the only update a client may make.
        std::unordered_map<std::string, RawEmailSubmissionUpdate> update;
        for (const auto& submissionId : request.cancel | std::views::keys)
            update.emplace(submissionId, RawEmailSubmissionUpdate{.undoStatus = "canceled"});
        return serializeMethod(RawEmailSubmissionSetRequest{
            .accountId = request.accountId,
            .create = request.create,
            .update = std::move(update),
            .onSuccessUpdateEmail = request.onSuccessUpdateEmail,
        });
    }

    ParsedEnvelope<IdentityGetResponse> parseIdentityGetResponse(std::string_view json)
    {
        const auto parsed = parseMethod<RawGetResponse<glz::generic>>(json);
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
        return parseChangesAs<IdentityChangesResponse>(json);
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
        const auto parsed = parseMethod<RawGetResponse<glz::generic>>(json);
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
        const auto parsed = parseMethod<RawGetResponse<glz::generic>>(json);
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
                auto content = parseMethod<EmailContent>(entityJson);
                if (!content.ok())
                    return javelin::jmap::domain::ParsedObject<javelin::jmap::domain::Email>{
                        .value = std::nullopt, .error = content.error};
                if (!content.value->textBody.empty())
                    bodyContents.push_back(std::move(*content.value));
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
        const auto parsed = parseMethod<RawGetResponse<glz::generic>>(json);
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
        return parseMethod<EmailQueryResponse>(json);
    }

    ParsedEnvelope<MailboxQueryResponse> parseMailboxQueryResponse(std::string_view json)
    {
        return parseMethod<MailboxQueryResponse>(json);
    }

    ParsedEnvelope<EmailQueryChangesResponse> parseEmailQueryChangesResponse(std::string_view json)
    {
        return parseMethod<EmailQueryChangesResponse>(json);
    }

    ParsedEnvelope<EmailContentGetResponse> parseEmailContentGetResponse(std::string_view json)
    {
        return parseMethod<EmailContentGetResponse>(json);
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
        const auto parsed = parseMethod<RawGetResponse<RawEmailSubmission>>(json);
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
        return parseMethod<EmailSubmissionQueryResponse>(json);
    }

    ParsedEnvelope<ChangesResponse> parseChangesResponse(std::string_view json)
    {
        return parseMethod<ChangesResponse>(json);
    }

    ParsedEnvelope<EmailChangesResponse> parseEmailChangesResponse(std::string_view json)
    {
        return parseChangesAs<EmailChangesResponse>(json);
    }

    ParsedEnvelope<MailboxChangesResponse> parseMailboxChangesResponse(std::string_view json)
    {
        return parseChangesAs<MailboxChangesResponse>(json);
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
