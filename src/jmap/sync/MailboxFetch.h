#pragma once

#include "jmap/OperationError.h"
#include "jmap/api/MailMethods.h"
#include "jmap/api/MethodCaller.h"
#include "jmap/api/ResponseReader.h"

#include <QCoroTask>

#include <string>
#include <variant>

namespace javelin::jmap::sync
{

    using MailboxFetchResult = std::variant<javelin::jmap::api::MailboxGetResponse, OperationError>;

    // Fetches every Mailbox of an account under one Mailbox state. `ids: null` is tried first; when
    // the server answers requestTooLarge (RFC 8620 §5.1), the ids are enumerated with Mailbox/query
    // and fetched in Mailbox/get chunks bounded by `maxObjectsInGet`.
    [[nodiscard]] QCoro::Task<MailboxFetchResult>
    fetchAllMailboxes(javelin::jmap::api::MethodCaller& methodCaller,
                      javelin::jmap::api::ApiRequestContext apiRequestContext,
                      std::string remoteAccountId);

    // The chunked path of fetchAllMailboxes, for callers whose `ids: null` Mailbox/get already
    // answered requestTooLarge.
    [[nodiscard]] QCoro::Task<MailboxFetchResult>
    fetchMailboxesInChunks(javelin::jmap::api::MethodCaller& methodCaller,
                           javelin::jmap::api::ApiRequestContext apiRequestContext,
                           std::string remoteAccountId);

    [[nodiscard]] bool isRequestTooLarge(const javelin::jmap::api::ResponseReaderError& error);

} // namespace javelin::jmap::sync
