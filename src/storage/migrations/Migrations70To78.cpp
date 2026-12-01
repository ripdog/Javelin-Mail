#include "storage/migrations/DefaultMigrationSteps.h"

namespace javelin::jmap::cache::migrations
{
    std::vector<MigrationStep> migrationSteps70To78()
    {
        return {
            MigrationStep{
                .version = 70,
                .name = QStringLiteral("calendar_window_event_state"),
                .statements =
                    {
                        QStringLiteral(
                            "ALTER TABLE calendar_query_windows ADD COLUMN event_state TEXT"),
                    },
            },
            MigrationStep{
                .version = 71,
                .name = QStringLiteral("durable_calendar_alert_push_queue"),
                .statements =
                    {
                        QStringLiteral(
                            "CREATE TABLE calendar_pushed_alerts (push_key TEXT PRIMARY KEY, "
                            "owner_account_id TEXT NOT NULL REFERENCES accounts(account_id) ON "
                            "DELETE CASCADE, account_id TEXT NOT NULL, event_id TEXT NOT NULL, uid "
                            "TEXT NOT NULL, recurrence_id TEXT, alert_id TEXT NOT NULL, "
                            "received_at "
                            "TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP) STRICT"),
                        QStringLiteral("CREATE INDEX idx_calendar_pushed_alerts_owner ON "
                                       "calendar_pushed_alerts(owner_account_id)"),
                    },
            },
            MigrationStep{
                .version = 72,
                .name = QStringLiteral("calendar_reminder_horizon"),
                .statements =
                    {
                        QStringLiteral(
                            "CREATE TABLE calendar_reminder_horizons (account_id TEXT PRIMARY KEY "
                            "REFERENCES accounts(account_id) ON DELETE CASCADE, range_start TEXT "
                            "NOT NULL, range_end TEXT NOT NULL, display_time_zone TEXT NOT NULL, "
                            "updated_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP) STRICT"),
                        QStringLiteral(
                            "CREATE TABLE calendar_reminder_occurrences (account_id TEXT NOT NULL, "
                            "occurrence_id TEXT NOT NULL, PRIMARY KEY(account_id,occurrence_id), "
                            "FOREIGN KEY(account_id) REFERENCES "
                            "calendar_reminder_horizons(account_id) "
                            "ON DELETE CASCADE, FOREIGN KEY(account_id,occurrence_id) REFERENCES "
                            "calendar_occurrences(account_id,occurrence_id) ON DELETE CASCADE) "
                            "STRICT"),
                    },
            },
            MigrationStep{
                .version = 73,
                .name = QStringLiteral("calendar_reminder_occurrence_timing"),
                .statements =
                    {
                        QStringLiteral(
                            "ALTER TABLE calendar_reminder_occurrences ADD COLUMN start_utc TEXT"),
                        QStringLiteral(
                            "ALTER TABLE calendar_reminder_occurrences ADD COLUMN end_utc TEXT"),
                    },
            },
            MigrationStep{
                .version = 74,
                .name = QStringLiteral("mail_cache_revision"),
                .statements =
                    {
                        QStringLiteral(
                            "CREATE TABLE mail_cache_revisions (account_id TEXT PRIMARY KEY "
                            "REFERENCES accounts(account_id) ON DELETE CASCADE, revision INTEGER "
                            "NOT NULL DEFAULT 0 CHECK(revision>=0), updated_at TEXT NOT NULL "
                            "DEFAULT "
                            "CURRENT_TIMESTAMP) STRICT"),
                        QStringLiteral(
                            "CREATE TRIGGER mail_cache_revision_email_insert AFTER INSERT ON "
                            "emails "
                            "BEGIN INSERT INTO mail_cache_revisions(account_id,revision) "
                            "VALUES(NEW.account_id,1) ON CONFLICT(account_id) DO UPDATE SET "
                            "revision=revision+1,updated_at=CURRENT_TIMESTAMP; END"),
                        QStringLiteral(
                            "CREATE TRIGGER mail_cache_revision_email_update AFTER UPDATE ON "
                            "emails "
                            "BEGIN INSERT INTO mail_cache_revisions(account_id,revision) "
                            "VALUES(NEW.account_id,1) ON CONFLICT(account_id) DO UPDATE SET "
                            "revision=revision+1,updated_at=CURRENT_TIMESTAMP; END"),
                        QStringLiteral(
                            "CREATE TRIGGER mail_cache_revision_email_delete AFTER DELETE ON "
                            "emails WHEN EXISTS(SELECT 1 FROM accounts WHERE "
                            "account_id=OLD.account_id) BEGIN INSERT INTO "
                            "mail_cache_revisions(account_id,revision) VALUES(OLD.account_id,1) ON "
                            "CONFLICT(account_id) DO UPDATE SET revision=revision+1,"
                            "updated_at=CURRENT_TIMESTAMP; END"),
                        QStringLiteral(
                            "CREATE TRIGGER mail_cache_revision_mailbox_window_insert AFTER INSERT "
                            "ON mailbox_query_windows BEGIN INSERT INTO "
                            "mail_cache_revisions(account_id,revision) VALUES(NEW.account_id,1) ON "
                            "CONFLICT(account_id) DO UPDATE SET revision=revision+1,"
                            "updated_at=CURRENT_TIMESTAMP; END"),
                        QStringLiteral(
                            "CREATE TRIGGER mail_cache_revision_mailbox_window_update AFTER UPDATE "
                            "ON mailbox_query_windows BEGIN INSERT INTO "
                            "mail_cache_revisions(account_id,revision) VALUES(NEW.account_id,1) ON "
                            "CONFLICT(account_id) DO UPDATE SET revision=revision+1,"
                            "updated_at=CURRENT_TIMESTAMP; END"),
                        QStringLiteral(
                            "CREATE TRIGGER mail_cache_revision_mailbox_window_delete AFTER DELETE "
                            "ON mailbox_query_windows WHEN EXISTS(SELECT 1 FROM accounts WHERE "
                            "account_id=OLD.account_id) BEGIN INSERT INTO "
                            "mail_cache_revisions(account_id,revision) VALUES(OLD.account_id,1) ON "
                            "CONFLICT(account_id) DO UPDATE SET revision=revision+1,"
                            "updated_at=CURRENT_TIMESTAMP; END"),
                        QStringLiteral(
                            "CREATE TRIGGER mail_cache_revision_search_window_insert AFTER INSERT "
                            "ON search_windows BEGIN INSERT INTO "
                            "mail_cache_revisions(account_id,revision) VALUES(NEW.account_id,1) ON "
                            "CONFLICT(account_id) DO UPDATE SET revision=revision+1,"
                            "updated_at=CURRENT_TIMESTAMP; END"),
                        QStringLiteral(
                            "CREATE TRIGGER mail_cache_revision_search_window_update AFTER UPDATE "
                            "ON search_windows BEGIN INSERT INTO "
                            "mail_cache_revisions(account_id,revision) VALUES(NEW.account_id,1) ON "
                            "CONFLICT(account_id) DO UPDATE SET revision=revision+1,"
                            "updated_at=CURRENT_TIMESTAMP; END"),
                        QStringLiteral(
                            "CREATE TRIGGER mail_cache_revision_search_window_delete AFTER DELETE "
                            "ON search_windows WHEN EXISTS(SELECT 1 FROM accounts WHERE "
                            "account_id=OLD.account_id) BEGIN INSERT INTO "
                            "mail_cache_revisions(account_id,revision) VALUES(OLD.account_id,1) ON "
                            "CONFLICT(account_id) DO UPDATE SET revision=revision+1,"
                            "updated_at=CURRENT_TIMESTAMP; END"),
                    },
            },
            MigrationStep{
                .version = 75,
                .name = QStringLiteral("mail_cache_revision_safe_delete_triggers"),
                .statements =
                    {
                        QStringLiteral("DROP TRIGGER IF EXISTS mail_cache_revision_email_delete"),
                        QStringLiteral(
                            "CREATE TRIGGER mail_cache_revision_email_delete AFTER DELETE ON "
                            "emails WHEN EXISTS(SELECT 1 FROM accounts WHERE "
                            "account_id=OLD.account_id) BEGIN INSERT INTO "
                            "mail_cache_revisions(account_id,revision) VALUES(OLD.account_id,1) ON "
                            "CONFLICT(account_id) DO UPDATE SET revision=revision+1,"
                            "updated_at=CURRENT_TIMESTAMP; END"),
                        QStringLiteral(
                            "DROP TRIGGER IF EXISTS mail_cache_revision_mailbox_window_delete"),
                        QStringLiteral(
                            "CREATE TRIGGER mail_cache_revision_mailbox_window_delete AFTER DELETE "
                            "ON mailbox_query_windows WHEN EXISTS(SELECT 1 FROM accounts WHERE "
                            "account_id=OLD.account_id) BEGIN INSERT INTO "
                            "mail_cache_revisions(account_id,revision) VALUES(OLD.account_id,1) ON "
                            "CONFLICT(account_id) DO UPDATE SET revision=revision+1,"
                            "updated_at=CURRENT_TIMESTAMP; END"),
                        QStringLiteral(
                            "DROP TRIGGER IF EXISTS mail_cache_revision_search_window_delete"),
                        QStringLiteral(
                            "CREATE TRIGGER mail_cache_revision_search_window_delete AFTER DELETE "
                            "ON search_windows WHEN EXISTS(SELECT 1 FROM accounts WHERE "
                            "account_id=OLD.account_id) BEGIN INSERT INTO "
                            "mail_cache_revisions(account_id,revision) VALUES(OLD.account_id,1) ON "
                            "CONFLICT(account_id) DO UPDATE SET revision=revision+1,"
                            "updated_at=CURRENT_TIMESTAMP; END"),
                    },
            },
            MigrationStep{
                .version = 76,
                .name = QStringLiteral("mail_notification_body_projection"),
                .statements =
                    {
                        QStringLiteral("ALTER TABLE mail_notification_event_outbox ADD COLUMN "
                                       "body_plain_text TEXT"),
                        QStringLiteral(
                            "ALTER TABLE mail_notification_event_outbox ADD COLUMN body_html TEXT"),
                    },
            },
            MigrationStep{
                .version = 77,
                .name = QStringLiteral("mailbox_query_window_origin"),
                .statements =
                    {
                        QStringLiteral(
                            "ALTER TABLE mailbox_query_windows ADD COLUMN origin TEXT NOT NULL "
                            "DEFAULT 'server_query' CHECK(origin IN "
                            "('server_query','offline_mirror'))"),
                        // Earlier versions did not record provenance. Windows of offline mailboxes
                        // may have been listed from the local mirror, so none of them is trusted
                        // as a query base until a server query replaces it.
                        QStringLiteral(
                            "UPDATE mailbox_query_windows SET origin='offline_mirror' WHERE "
                            "EXISTS(SELECT 1 FROM offline_mailbox_scopes s WHERE "
                            "s.account_id=mailbox_query_windows.account_id AND "
                            "s.mailbox_id=mailbox_query_windows.mailbox_id)"),
                    },
            },
            MigrationStep{
                .version = 78,
                .name = QStringLiteral("calendar_default_alert_unknown_trigger"),
                .statements =
                    {
                        // RFC 8984 §4.5.2 UnknownTrigger alerts are retained so that edits of other
                        // default alerts leave them in place on the server.
                        QStringLiteral("ALTER TABLE calendar_default_alerts RENAME TO "
                                       "calendar_default_alerts_v77"),
                        QStringLiteral(
                            "CREATE TABLE calendar_default_alerts (account_id TEXT NOT NULL,"
                            "calendar_id TEXT NOT NULL,alert_id TEXT NOT NULL,without_time "
                            "INTEGER NOT NULL CHECK(without_time IN (0,1)),action TEXT NOT "
                            "NULL,trigger_kind TEXT NOT NULL CHECK(trigger_kind IN "
                            "('offset','absolute','unknown')),relative_to TEXT NOT NULL,offset "
                            "TEXT,trigger_at TEXT,acknowledged TEXT,PRIMARY KEY(account_id,"
                            "calendar_id,alert_id,without_time),FOREIGN KEY(account_id,"
                            "calendar_id) REFERENCES calendars(account_id,calendar_id) ON "
                            "DELETE CASCADE) STRICT"),
                        QStringLiteral(
                            "INSERT INTO calendar_default_alerts(account_id,calendar_id,alert_id,"
                            "without_time,action,trigger_kind,relative_to,offset,trigger_at,"
                            "acknowledged) SELECT account_id,calendar_id,alert_id,without_time,"
                            "action,trigger_kind,relative_to,offset,trigger_at,acknowledged FROM "
                            "calendar_default_alerts_v77"),
                        QStringLiteral("DROP TABLE calendar_default_alerts_v77"),
                    },
            },
            MigrationStep{
                .version = 79,
                .name = QStringLiteral("sieve_confirmed_scripts"),
                .statements =
                    {
                        // The server's confirmed scripts at the cached SieveScript state. The
                        // effective sieve_scripts list is rebuilt from it plus active mutations.
                        QStringLiteral(
                            "CREATE TABLE sieve_confirmed_scripts ("
                            "account_id TEXT NOT NULL REFERENCES accounts(account_id) ON "
                            "DELETE CASCADE,script_id TEXT NOT NULL,name TEXT NOT NULL,"
                            "blob_id TEXT NOT NULL,is_active INTEGER NOT NULL DEFAULT 0 "
                            "CHECK(is_active IN (0,1)),"
                            "PRIMARY KEY(account_id,script_id)) STRICT"),
                        // Earlier versions kept only the effective list, which includes the
                        // projections of active mutations. Each active mutation recorded the
                        // whole effective list it was queued over, so the oldest one's base
                        // predates every active projection.
                        QStringLiteral(
                            "WITH oldest AS (SELECT account_id,payload_json,ROW_NUMBER() OVER "
                            "(PARTITION BY account_id ORDER BY sequence) AS position FROM "
                            "mutation_journal WHERE data_type='SieveScript' AND "
                            "mutation_kind='sieve_script_set' AND status IN "
                            "('pending','in_flight','unknown')) "
                            "INSERT INTO sieve_confirmed_scripts(account_id,script_id,name,blob_id,"
                            "is_active) SELECT oldest.account_id,json_extract(base.value,'$.id'),"
                            "COALESCE(json_extract(base.value,'$.name'),''),"
                            "json_extract(base.value,'$.blobId'),"
                            "CASE WHEN json_extract(base.value,'$.isActive') THEN 1 ELSE 0 END "
                            "FROM oldest,json_each(oldest.payload_json,'$.baseScripts') AS base "
                            "WHERE oldest.position=1"),
                        // Without an active mutation the effective list is the confirmed one.
                        QStringLiteral(
                            "INSERT INTO sieve_confirmed_scripts(account_id,script_id,name,blob_id,"
                            "is_active) SELECT account_id,script_id,name,blob_id,is_active FROM "
                            "sieve_scripts AS effective WHERE NOT EXISTS (SELECT 1 FROM "
                            "mutation_journal AS journal WHERE journal.account_id="
                            "effective.account_id AND journal.data_type='SieveScript' AND "
                            "journal.mutation_kind='sieve_script_set' AND journal.status IN "
                            "('pending','in_flight','unknown'))"),
                    },
            },
            MigrationStep{
                .version = 80,
                .name = QStringLiteral("account_capability_details"),
                .statements =
                    {
                        // RFC 8621 §1.3.2 submissionExtensions; scheduled sending requires
                        // FUTURERELEASE. Existing rows gain it at the next Session refresh.
                        QStringLiteral("ALTER TABLE accounts ADD COLUMN submission_extensions_json "
                                       "TEXT NOT NULL DEFAULT '{}'"),
                        // RFC 8621 §1.3.1 Mail limits and emailQuerySortOptions.
                        QStringLiteral("ALTER TABLE accounts ADD COLUMN mail_capabilities_json "
                                       "TEXT NOT NULL DEFAULT '{}'"),
                    },
            },
            MigrationStep{
                .version = 81,
                .name = QStringLiteral("sieve_script_nullable_name"),
                .statements =
                    {
                        // RFC 9661 §2.1: a SieveScript name is String|null.
                        QStringLiteral(
                            "CREATE TABLE sieve_scripts_nullable ("
                            "account_id TEXT NOT NULL REFERENCES accounts(account_id) ON "
                            "DELETE CASCADE,script_id TEXT NOT NULL,name TEXT,"
                            "blob_id TEXT NOT NULL,is_active INTEGER NOT NULL DEFAULT 0 "
                            "CHECK(is_active IN (0,1)),"
                            "PRIMARY KEY(account_id,script_id)) STRICT"),
                        QStringLiteral("INSERT INTO sieve_scripts_nullable(account_id,script_id,"
                                       "name,blob_id,is_active) SELECT account_id,script_id,name,"
                                       "blob_id,is_active FROM sieve_scripts"),
                        QStringLiteral("DROP TABLE sieve_scripts"),
                        QStringLiteral(
                            "ALTER TABLE sieve_scripts_nullable RENAME TO sieve_scripts"),
                        QStringLiteral("CREATE INDEX idx_sieve_scripts_name ON sieve_scripts "
                                       "(account_id,name COLLATE NOCASE)"),
                        QStringLiteral(
                            "CREATE TABLE sieve_confirmed_scripts_nullable ("
                            "account_id TEXT NOT NULL REFERENCES accounts(account_id) ON "
                            "DELETE CASCADE,script_id TEXT NOT NULL,name TEXT,"
                            "blob_id TEXT NOT NULL,is_active INTEGER NOT NULL DEFAULT 0 "
                            "CHECK(is_active IN (0,1)),"
                            "PRIMARY KEY(account_id,script_id)) STRICT"),
                        QStringLiteral(
                            "INSERT INTO sieve_confirmed_scripts_nullable(account_id,script_id,"
                            "name,blob_id,is_active) SELECT account_id,script_id,name,blob_id,"
                            "is_active FROM sieve_confirmed_scripts"),
                        QStringLiteral("DROP TABLE sieve_confirmed_scripts"),
                        QStringLiteral("ALTER TABLE sieve_confirmed_scripts_nullable RENAME TO "
                                       "sieve_confirmed_scripts"),
                    },
            },
            MigrationStep{
                .version = 82,
                .name = QStringLiteral("submission_schedule"),
                .statements =
                    {
                        // RFC 8621 §7 EmailSubmission.identityId and sendAt, so that pending
                        // (scheduled) submissions can be listed and cancelled.
                        QStringLiteral("ALTER TABLE submissions ADD COLUMN identity_id TEXT"),
                        QStringLiteral("ALTER TABLE submissions ADD COLUMN send_at TEXT"),
                        QStringLiteral("CREATE INDEX idx_submissions_email ON submissions "
                                       "(account_id,email_id)"),
                    },
            },
        };
    }
} // namespace javelin::jmap::cache::migrations
