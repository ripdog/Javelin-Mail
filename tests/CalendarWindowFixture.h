#pragma once

#include "jmap/cache/CalendarRepository.h"

#include <optional>
#include <string_view>
#include <utility>
#include <variant>

namespace javelin::test
{
    // The synchronization view of a cached window: present only when it matches the account's
    // CalendarEvent state, which is when range materialization may be skipped.
    [[nodiscard]] inline std::variant<std::optional<javelin::jmap::cache::CalendarWindow>,
                                      javelin::jmap::cache::DatabaseError>
    loadCurrentWindow(const javelin::jmap::cache::CalendarRepository& repository,
                      const std::string_view accountId,
                      const javelin::jmap::calendar::LocalDateTime& start,
                      const javelin::jmap::calendar::LocalDateTime& end,
                      const javelin::jmap::calendar::TimeZoneId& displayTimeZone)
    {
        auto loaded = repository.loadCachedWindow(accountId, start, end, displayTimeZone);
        if (auto* error = std::get_if<javelin::jmap::cache::DatabaseError>(&loaded))
            return std::move(*error);
        auto& cached = std::get<std::optional<javelin::jmap::cache::CachedCalendarWindow>>(loaded);
        if (!cached.has_value() ||
            cached->freshness != javelin::jmap::cache::CalendarWindowFreshness::Current)
            return std::optional<javelin::jmap::cache::CalendarWindow>{std::nullopt};
        return std::optional<javelin::jmap::cache::CalendarWindow>{std::move(cached->window)};
    }
} // namespace javelin::test
