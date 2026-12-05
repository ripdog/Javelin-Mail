#pragma once

#include "storage/migrations/MigrationRunner.h"

namespace javelin::jmap::cache::migrations
{
    /// The version the baseline creates. A database older than this is not migrated: the daemon
    /// discards it and builds a new cache.
    inline constexpr int baselineVersion = 82;

    [[nodiscard]] MigrationStep baselineStep();
} // namespace javelin::jmap::cache::migrations
