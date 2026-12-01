#include "jmap/api/Session.h"

#include <glaze/glaze.hpp>

#include <QDateTime>
#include <QString>

#include <algorithm>
#include <charconv>
#include <limits>
#include <ranges>
#include <system_error>
#include <utility>

namespace javelin::jmap::api::persisted
{
    struct StoredMailCapability
    {
        std::optional<std::uint64_t> maxMailboxesPerEmail;
        std::optional<std::uint64_t> maxMailboxDepth;
        std::optional<std::uint64_t> maxSizeMailboxName;
        std::optional<std::uint64_t> maxSizeAttachmentsPerEmail;
        std::vector<std::string> emailQuerySortOptions;
    };
} // namespace javelin::jmap::api::persisted

template <> struct glz::meta<javelin::jmap::api::persisted::StoredMailCapability>
{
    using T = javelin::jmap::api::persisted::StoredMailCapability;
    static constexpr auto value = glz::object(
        "maxMailboxesPerEmail", &T::maxMailboxesPerEmail, "maxMailboxDepth", &T::maxMailboxDepth,
        "maxSizeMailboxName", &T::maxSizeMailboxName, "maxSizeAttachmentsPerEmail",
        &T::maxSizeAttachmentsPerEmail, "emailQuerySortOptions", &T::emailQuerySortOptions);
};

namespace javelin::jmap::api
{

    bool supportsEmailQuerySort(const MailAccountCapability& capability,
                                const std::string_view property)
    {
        return property == "receivedAt" ||
               std::ranges::contains(capability.emailQuerySortOptions, property);
    }

    std::string serializeMailCapabilityDetails(const MailAccountCapability& capability)
    {
        const persisted::StoredMailCapability stored{
            .maxMailboxesPerEmail = capability.maxMailboxesPerEmail,
            .maxMailboxDepth = capability.maxMailboxDepth,
            .maxSizeMailboxName = capability.maxSizeMailboxName,
            .maxSizeAttachmentsPerEmail = capability.maxSizeAttachmentsPerEmail,
            .emailQuerySortOptions = capability.emailQuerySortOptions,
        };
        std::string json;
        if (glz::write_json(stored, json))
            return "{}";
        return json;
    }

    std::optional<MailAccountCapability>
    parseMailCapabilityDetails(const std::string_view json, const bool mayCreateTopLevelMailbox)
    {
        persisted::StoredMailCapability stored;
        std::string buffer{json};
        if (glz::read<glz::opts{.error_on_unknown_keys = false}>(stored, buffer))
            return std::nullopt;
        return MailAccountCapability{
            .maxMailboxesPerEmail = stored.maxMailboxesPerEmail,
            .maxMailboxDepth = stored.maxMailboxDepth,
            .maxSizeMailboxName = stored.maxSizeMailboxName,
            .maxSizeAttachmentsPerEmail = stored.maxSizeAttachmentsPerEmail,
            .emailQuerySortOptions = std::move(stored.emailQuerySortOptions),
            .mayCreateTopLevelMailbox = mayCreateTopLevelMailbox,
        };
    }

    std::optional<ScheduledSendLimits> scheduledSendLimits(const SubmissionCapability& capability)
    {
        const auto futureRelease = capability.submissionExtensions.find("FUTURERELEASE");
        if (capability.maxDelayedSend == 0 ||
            futureRelease == capability.submissionExtensions.end())
            return std::nullopt;

        // RFC 4865 §3: FUTURERELEASE max-future-release-interval max-future-release-date-time.
        const auto& arguments = futureRelease->second;
        auto maxDelay = std::min<std::uint64_t>(
            capability.maxDelayedSend,
            static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()));
        if (!arguments.empty())
        {
            const auto& text = arguments.front();
            std::uint64_t interval = 0;
            const auto [end, error] =
                std::from_chars(text.data(), text.data() + text.size(), interval);
            if (error == std::errc{} && end == text.data() + text.size())
            {
                if (interval == 0)
                    return std::nullopt;
                maxDelay = std::min(maxDelay, interval);
            }
        }
        ScheduledSendLimits limits{
            .maxDelay = std::chrono::seconds{static_cast<std::int64_t>(maxDelay)},
            .latest = std::nullopt,
        };
        if (arguments.size() > 1)
        {
            const auto latest =
                QDateTime::fromString(QString::fromStdString(arguments.at(1)), Qt::ISODate);
            if (latest.isValid())
                limits.latest =
                    std::chrono::sys_seconds{std::chrono::seconds{latest.toSecsSinceEpoch()}};
        }
        return limits;
    }

    std::optional<SubmissionExtensions> parseSubmissionExtensions(const std::string_view json)
    {
        SubmissionExtensions extensions;
        std::string buffer{json};
        if (glz::read_json(extensions, buffer))
            return std::nullopt;
        return extensions;
    }

    std::string serializeSubmissionExtensions(const SubmissionExtensions& extensions)
    {
        std::string json;
        if (glz::write_json(extensions, json))
            return "{}";
        return json;
    }

} // namespace javelin::jmap::api
