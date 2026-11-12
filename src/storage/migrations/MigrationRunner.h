#pragma once

#include "storage/DatabaseError.h"

#include <QSqlDatabase>
#include <QString>

#include <optional>
#include <span>
#include <variant>
#include <vector>

namespace javelin::jmap::cache
{
    struct MigrationStep
    {
        int version = 0;
        QString name;
        std::vector<QString> statements;
    };

    class MigrationRunner
    {
      public:
        explicit MigrationRunner(std::vector<MigrationStep> steps);

        [[nodiscard]] std::optional<DatabaseError> migrate(QSqlDatabase& database) const;
        [[nodiscard]] int latestVersion() const;
        [[nodiscard]] std::span<const MigrationStep> steps() const;

      private:
        std::vector<MigrationStep> m_steps;
    };

    [[nodiscard]] MigrationRunner createDefaultMigrationRunner();

    // Highest applied migration version recorded in schema_migrations, or zero when none is.
    [[nodiscard]] std::variant<int, DatabaseError> readSchemaVersion(const QSqlDatabase& database);

} // namespace javelin::jmap::cache
