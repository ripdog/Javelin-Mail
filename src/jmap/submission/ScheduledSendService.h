#pragma once

#include "storage/sqlite/DatabaseConnection.h"

#include "jmap/OperationError.h"
#include "jmap/api/LiveConnectionSettings.h"
#include "jmap/submission/ComposeTypes.h"

#include <QCoroTask>

#include <string>
#include <variant>

namespace javelin::jmap::api
{
    class JmapMethodTransport;
}

namespace javelin::jmap::submission
{
    // Lists and cancels pending (scheduled) RFC 8621 §7 EmailSubmissions, and settles
    // submission creates and cancellations whose outcome was lost in transit.
    class ScheduledSendService
    {
      public:
        ScheduledSendService(javelin::jmap::cache::DatabaseConnection& connection,
                             javelin::jmap::api::JmapMethodTransport& methodTransport);

        // Replaces the cached pending submissions with the server's, then reconciles unknown
        // submission creates and cancellations against the server's EmailSubmissions.
        [[nodiscard]] QCoro::Task<
            std::variant<ScheduledSendRefreshSummary, javelin::jmap::OperationError>>
        refresh(javelin::jmap::LiveConnectionSettings settings, std::string accountId);
        // Sets a pending submission's undoStatus to canceled and returns its Email to Drafts.
        [[nodiscard]] QCoro::Task<
            std::variant<CancelScheduledSendSummary, javelin::jmap::OperationError>>
        cancel(javelin::jmap::LiveConnectionSettings settings, CancelScheduledSendRequest request);

      private:
        javelin::jmap::cache::DatabaseConnection& m_connection;
        javelin::jmap::api::JmapMethodTransport& m_methodTransport;
    };
} // namespace javelin::jmap::submission
