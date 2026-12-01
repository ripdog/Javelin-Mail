#pragma once

#include "jmap/cache/MessageAuthActionDetector.h"
#include "jmap/cache/MessageListReadTypes.h"
#include "jmap/domain/MailEntities.h"
#include "jmap/render/HtmlMessageDocumentBuilder.h"
#include "storage/DatabaseError.h"

#include <QFuture>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace javelin::jmap::cache
{

    enum class MessageBodyKind
    {
        PlainText,
        Html,
    };

    struct MessageBody
    {
        MessageBodyKind kind = MessageBodyKind::PlainText;
        std::string partId;
        bool isTruncated = false;
        std::string value;
    };

    struct MessageAttachment
    {
        std::string partId;
        std::optional<std::string> blobId;
        std::string mediaType;
        std::optional<std::string> name;
        std::optional<std::string> disposition;
        std::optional<std::string> cid;
        std::uint64_t size = 0;
        bool isInlineRenderable = false;
    };

    struct MessageViewSnapshot
    {
        javelin::jmap::domain::Email email;
        std::optional<MessageBody> plainTextBody;
        std::optional<MessageBody> htmlBody;
        std::optional<javelin::jmap::render::HtmlRenderDocument> htmlRenderDocument;
        MessageAuthActionDetection authActionDetection;
        std::optional<std::string> unsubscribeUrl;
        std::vector<MessageAttachment> attachments;
        std::optional<ScheduledSend> scheduledSend = std::nullopt;
    };

    using MessageViewResult = std::variant<std::optional<MessageViewSnapshot>, DatabaseError>;

    class MessageViewReader
    {
      public:
        virtual ~MessageViewReader() = default;

        [[nodiscard]] virtual MessageViewResult load(std::string_view accountId,
                                                     std::string_view emailId) const = 0;
        [[nodiscard]] virtual QFuture<MessageViewResult> loadAsync(std::string accountId,
                                                                   std::string emailId) const = 0;
    };

} // namespace javelin::jmap::cache
