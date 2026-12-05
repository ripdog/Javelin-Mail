#pragma once

#include "jmap/sync/MutationJournal.h"

#include <QString>
#include <glaze/glaze.hpp>

#include <algorithm>
#include <concepts>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace javelin::jmap::sync
{
    /// Declares how a domain stores its typed mutation record in the shared journal.
    ///
    /// A specialization provides `static constexpr std::string_view dataType` and `mutationKind`,
    /// and may provide `static bool complete(const Record&)` to reject a payload that lacks data
    /// its kind needs, and `static constexpr auto objectId` naming the member that holds the
    /// journal object id when it is not `objectId`. The record's `glz::meta` lists only its domain
    /// payload; the shared journal columns come from the record's common members.
    template <typename Record> struct MutationRecordTraits;

    namespace detail
    {
        template <typename Record> [[nodiscard]] constexpr auto objectIdMember()
        {
            if constexpr (requires { MutationRecordTraits<Record>::objectId; })
                return MutationRecordTraits<Record>::objectId;
            else
                return &Record::objectId;
        }
    } // namespace detail

    template <typename Record>
    concept TypedMutationRecord = requires(Record record) {
        { MutationRecordTraits<Record>::dataType } -> std::convertible_to<std::string_view>;
        { MutationRecordTraits<Record>::mutationKind } -> std::convertible_to<std::string_view>;
        record.mutationId;
        record.operationGroupId;
        record.accountId;
        { record.*detail::objectIdMember<Record>() } -> std::convertible_to<std::string>;
        record.status;
        record.baseState;
        record.acceptedState;
        record.errorJson;
    };

    template <TypedMutationRecord Record>
    [[nodiscard]] ConsistencyDomain journalDomain(const std::string_view accountId)
    {
        return {
            .accountId = std::string{accountId},
            .dataType = std::string{MutationRecordTraits<Record>::dataType},
        };
    }

    namespace detail
    {
        [[nodiscard]] inline cache::DatabaseError journalError(const std::string_view dataType,
                                                               const QString& message)
        {
            return {
                .code = cache::DatabaseErrorCode::QueryFailed,
                .message = message.arg(
                    QString::fromLatin1(dataType.data(), static_cast<qsizetype>(dataType.size()))),
            };
        }
    } // namespace detail

    template <TypedMutationRecord Record>
    [[nodiscard]] std::variant<MutationRecord, cache::DatabaseError>
    toJournalRecord(const Record& record)
    {
        using Traits = MutationRecordTraits<Record>;
        std::string payload;
        if (glz::write_json(record, payload))
            return detail::journalError(Traits::dataType,
                                        QStringLiteral("Unable to serialize a %1 mutation."));
        return MutationRecord{
            .mutationId = record.mutationId,
            .operationGroupId = record.operationGroupId,
            .domain = journalDomain<Record>(record.accountId),
            .objectId = record.*detail::objectIdMember<Record>(),
            .mutationKind = std::string{Traits::mutationKind},
            .status = record.status,
            .payloadJson = std::move(payload),
            .baseState = record.baseState,
            .acceptedState = record.acceptedState,
            .errorJson = record.errorJson,
        };
    }

    template <TypedMutationRecord Record>
    [[nodiscard]] std::variant<Record, cache::DatabaseError>
    fromJournalRecord(MutationRecord generic)
    {
        using Traits = MutationRecordTraits<Record>;
        Record record{};
        if (generic.mutationKind != Traits::mutationKind ||
            glz::read<glz::opts{.error_on_unknown_keys = false}>(record, generic.payloadJson))
            return detail::journalError(Traits::dataType,
                                        QStringLiteral("Invalid %1 mutation journal payload."));
        if constexpr (requires { Traits::complete(record); })
        {
            if (!Traits::complete(record))
                return detail::journalError(Traits::dataType,
                                            QStringLiteral("Incomplete %1 mutation payload."));
        }
        record.mutationId = std::move(generic.mutationId);
        record.operationGroupId = std::move(generic.operationGroupId);
        record.accountId = std::move(generic.domain.accountId);
        record.*detail::objectIdMember<Record>() = std::move(generic.objectId);
        record.status = generic.status;
        record.baseState = std::move(generic.baseState);
        record.acceptedState = std::move(generic.acceptedState);
        record.errorJson = std::move(generic.errorJson);
        return record;
    }

    /// Converts a journal listing into typed records; any unreadable record fails the listing.
    /// With `OtherKinds::Skip`, records of another mutation kind sharing the data type are left
    /// out rather than treated as unreadable.
    enum class OtherKinds
    {
        Reject,
        Skip,
    };

    template <TypedMutationRecord Record, OtherKinds Others = OtherKinds::Reject>
    [[nodiscard]] std::variant<std::vector<Record>, cache::DatabaseError>
    fromJournalRecords(std::variant<std::vector<MutationRecord>, cache::DatabaseError> listing)
    {
        if (auto* error = std::get_if<cache::DatabaseError>(&listing))
            return std::move(*error);
        std::vector<Record> records;
        for (auto& generic : std::get<std::vector<MutationRecord>>(listing))
        {
            if (Others == OtherKinds::Skip &&
                generic.mutationKind != MutationRecordTraits<Record>::mutationKind)
                continue;
            auto typed = fromJournalRecord<Record>(std::move(generic));
            if (auto* error = std::get_if<cache::DatabaseError>(&typed))
                return std::move(*error);
            records.push_back(std::get<Record>(std::move(typed)));
        }
        return records;
    }

    template <TypedMutationRecord Record>
    [[nodiscard]] std::optional<cache::DatabaseError>
    appendRecords(MutationProjectionTransaction& transaction, const std::span<const Record> records)
    {
        for (const auto& record : records)
        {
            const auto generic = toJournalRecord(record);
            if (const auto* error = std::get_if<cache::DatabaseError>(&generic))
                return *error;
            if (const auto error = transaction.append(std::get<MutationRecord>(generic)))
                return error;
        }
        return std::nullopt;
    }

    /// Returns the one account every record belongs to, or an error naming the data type.
    template <TypedMutationRecord Record>
    [[nodiscard]] std::variant<std::string, cache::DatabaseError>
    sharedAccount(const std::span<const Record> records)
    {
        using Traits = MutationRecordTraits<Record>;
        if (records.empty())
            return detail::journalError(
                Traits::dataType, QStringLiteral("A %1 projection requires mutation records."));
        const auto& accountId = records.front().accountId;
        if (accountId.empty() || std::ranges::any_of(records, [&accountId](const Record& record)
                                                     { return record.accountId != accountId; }))
            return detail::journalError(
                Traits::dataType, QStringLiteral("%1 projections must belong to one account."));
        return accountId;
    }

    /// Moves every record to `status` in one transaction.
    template <TypedMutationRecord Record>
    [[nodiscard]] std::optional<cache::DatabaseError>
    transitionRecords(cache::DatabaseConnection& connection, const std::span<const Record> records,
                      const MutationStatus status,
                      const std::optional<std::string_view> acceptedState = std::nullopt,
                      const std::optional<std::string_view> errorJson = std::nullopt)
    {
        if (records.empty())
            return std::nullopt;
        auto transactionResult = MutationProjectionTransaction::begin(
            connection,
            QStringLiteral("Transition %1 mutations")
                .arg(QString::fromLatin1(
                    MutationRecordTraits<Record>::dataType.data(),
                    static_cast<qsizetype>(MutationRecordTraits<Record>::dataType.size()))));
        if (const auto* error = std::get_if<cache::DatabaseError>(&transactionResult))
            return *error;
        auto transaction = std::get<MutationProjectionTransaction>(std::move(transactionResult));
        for (const auto& record : records)
        {
            if (const auto error =
                    transaction.transition(record.mutationId, status, acceptedState, errorJson))
                return error;
        }
        return transaction.commit();
    }
} // namespace javelin::jmap::sync
