#pragma once

#include "jmap/OperationError.h"

#include <QCoroTask>

#include <string>
#include <variant>
#include <vector>

namespace javelin::app
{
    struct CanonicalMailboxRefreshSummary
    {
        bool cacheChanged = false;
    };

    // A local cache commit landed while the server response was in flight, so the whole response
    // was discarded. The server and cache remain consistent; the caller owes a replacement refresh.
    struct CanonicalMailboxRefreshSuperseded
    {
    };

    using CanonicalMailboxRefreshResult =
        std::variant<CanonicalMailboxRefreshSummary, CanonicalMailboxRefreshSuperseded,
                     javelin::jmap::OperationError>;

    struct CanonicalMailboxRefreshOutcome
    {
        std::string mailboxId;
        CanonicalMailboxRefreshResult result;
    };

    class MailQueryRefreshPort
    {
      public:
        virtual ~MailQueryRefreshPort() = default;

        // Reconciles the canonical windows of the mailboxes together, reporting one outcome per
        // distinct mailbox.
        [[nodiscard]] virtual QCoro::Task<std::vector<CanonicalMailboxRefreshOutcome>>
        refreshCanonicalMailboxes(std::string accountId, std::vector<std::string> mailboxIds) = 0;
    };
} // namespace javelin::app
