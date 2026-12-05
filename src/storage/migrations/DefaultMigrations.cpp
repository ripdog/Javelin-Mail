#include "storage/migrations/DefaultMigrationSteps.h"

#include <QStringList>

namespace javelin::jmap::cache
{
    namespace
    {
        [[nodiscard]] QString unquoteNumbers(const QString& kind, const QStringList& paths)
        {
            QStringList assignments;
            for (const auto& path : paths)
            {
                assignments.append(
                    QStringLiteral("'%1',CAST(json_extract(payload_json,'%1') AS INTEGER)")
                        .arg(path));
            }
            return QStringLiteral("UPDATE mutation_journal SET payload_json=json_set(payload_json,"
                                  "%1) WHERE data_type='Mailbox' AND mutation_kind='%2'")
                .arg(assignments.join(QLatin1Char(',')), kind);
        }
    } // namespace

    MigrationRunner createDefaultMigrationRunner()
    {
        // Schema changes after the baseline are appended here as ordinary steps.
        return MigrationRunner{{
            migrations::baselineStep(),
            MigrationStep{
                .version = 83,
                .name = QStringLiteral("mailbox_journal_numeric_payloads"),
                .statements =
                    {
                        unquoteNumbers(QStringLiteral("mailbox_create"),
                                       {QStringLiteral("$.sortOrder")}),
                        unquoteNumbers(QStringLiteral("mailbox_destroy"),
                                       {QStringLiteral("$.beforeMailbox.sortOrder"),
                                        QStringLiteral("$.beforeMailbox.totalEmails"),
                                        QStringLiteral("$.beforeMailbox.unreadEmails"),
                                        QStringLiteral("$.beforeMailbox.totalThreads"),
                                        QStringLiteral("$.beforeMailbox.unreadThreads")}),
                    },
            },
        }};
    }
} // namespace javelin::jmap::cache
