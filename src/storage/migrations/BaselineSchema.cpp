#include "storage/migrations/DefaultMigrationSteps.h"

namespace javelin::jmap::cache::migrations
{
    // The complete schema as of version 82, the oldest cache this build opens. An empty database
    // is created at this version; an older one is discarded and rebuilt by the daemon. Later
    // schema changes are appended as ordinary steps after it.
    MigrationStep baselineStep()
    {
        return MigrationStep{
            .version = baselineVersion,
            .name = QStringLiteral("baseline"),
            .statements =
                {
                    QStringLiteral(
                        "CREATE TABLE accounts (account_id TEXT PRIMARY KEY,email_address TEXT NOT "
                        "NULL,session_url TEXT NOT NULL,is_primary INTEGER NOT NULL DEFAULT "
                        "0,created_at "
                        "TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP,updated_at TEXT NOT NULL DEFAULT "
                        "CURRENT_TIMESTAMP, name TEXT NOT NULL DEFAULT '', is_personal INTEGER NOT "
                        "NULL "
                        "DEFAULT 0, is_read_only INTEGER NOT NULL DEFAULT 0, cap_mail INTEGER NOT "
                        "NULL "
                        "DEFAULT 0, cap_submission INTEGER NOT NULL DEFAULT 0, owner_account_id "
                        "TEXT, "
                        "cap_contacts INTEGER NOT NULL DEFAULT 0, contacts_capabilities_json TEXT "
                        "NOT "
                        "NULL DEFAULT 'null', cap_calendars INTEGER NOT NULL DEFAULT 0, "
                        "calendars_capabilities_json TEXT NOT NULL DEFAULT 'null', "
                        "submission_max_delayed_send INTEGER NOT NULL DEFAULT 0 "
                        "CHECK(submission_max_delayed_send>=0), mail_may_create_top_level_mailbox "
                        "INTEGER"
                        " NOT NULL DEFAULT 0 CHECK(mail_may_create_top_level_mailbox IN (0,1)), "
                        "connection_id TEXT, remote_account_id TEXT, submission_extensions_json "
                        "TEXT NOT "
                        "NULL DEFAULT '{}', mail_capabilities_json TEXT NOT NULL DEFAULT '{}') "
                        "STRICT"),
                    QStringLiteral(
                        "CREATE TABLE sessions (account_id TEXT PRIMARY KEY REFERENCES "
                        "accounts(account_id) ON DELETE CASCADE,api_url TEXT NOT NULL,download_url "
                        "TEXT,upload_url TEXT,event_source_url TEXT,state TEXT,username TEXT NOT "
                        "NULL, "
                        "has_core_capability INTEGER NOT NULL DEFAULT 0, has_mail_capability "
                        "INTEGER NOT "
                        "NULL DEFAULT 0, has_submission_capability INTEGER NOT NULL DEFAULT 0, "
                        "core_capabilities_json TEXT NOT NULL DEFAULT 'null', "
                        "primary_mail_account_id "
                        "TEXT, primary_submission_account_id TEXT, has_contacts_capability INTEGER "
                        "NOT "
                        "NULL DEFAULT 0, primary_contacts_account_id TEXT, websocket_url TEXT, "
                        "websocket_supports_push INTEGER NOT NULL DEFAULT 0, "
                        "has_calendars_capability "
                        "INTEGER NOT NULL DEFAULT 0, primary_calendars_account_id TEXT) STRICT"),
                    QStringLiteral(
                        "CREATE TABLE mailboxes (account_id TEXT NOT NULL REFERENCES "
                        "accounts(account_id)"
                        " ON DELETE CASCADE,mailbox_id TEXT NOT NULL,parent_mailbox_id TEXT,name "
                        "TEXT NOT"
                        " NULL,role TEXT,sort_order INTEGER NOT NULL DEFAULT 0,total_emails "
                        "INTEGER NOT "
                        "NULL DEFAULT 0,unread_emails INTEGER NOT NULL DEFAULT 0,total_threads "
                        "INTEGER "
                        "NOT NULL DEFAULT 0,unread_threads INTEGER NOT NULL DEFAULT 0,rights_json "
                        "TEXT "
                        "NOT NULL DEFAULT '{}',state TEXT, is_subscribed INTEGER NOT NULL DEFAULT "
                        "0,PRIMARY KEY (account_id, mailbox_id)) STRICT"),
                    QStringLiteral("CREATE TABLE threads (account_id TEXT NOT NULL REFERENCES "
                                   "accounts(account_id) "
                                   "ON DELETE CASCADE,thread_id TEXT NOT NULL,state TEXT, "
                                   "membership_freshness TEXT "
                                   "NOT NULL DEFAULT 'current' CHECK(membership_freshness IN "
                                   "('current','stale')), "
                                   "member_count INTEGER NOT NULL DEFAULT 0 "
                                   "CHECK(member_count>=0),PRIMARY KEY "
                                   "(account_id, thread_id)) STRICT"),
                    QStringLiteral(
                        "CREATE TABLE emails (account_id TEXT NOT NULL REFERENCES "
                        "accounts(account_id) ON"
                        " DELETE CASCADE,email_id TEXT NOT NULL,thread_id TEXT,blob_id "
                        "TEXT,received_at "
                        "TEXT,sent_at TEXT,subject TEXT NOT NULL DEFAULT '',preview TEXT NOT NULL "
                        "DEFAULT"
                        " '',mailbox_ids_json TEXT NOT NULL DEFAULT '[]',keywords_json TEXT NOT "
                        "NULL "
                        "DEFAULT '{}',has_attachment INTEGER NOT NULL DEFAULT 0,size INTEGER NOT "
                        "NULL "
                        "DEFAULT 0,state TEXT, message_id_json TEXT NOT NULL DEFAULT '[]', "
                        "in_reply_to_json TEXT NOT NULL DEFAULT '[]', references_json TEXT NOT "
                        "NULL "
                        "DEFAULT '[]',PRIMARY KEY (account_id, email_id)) STRICT"),
                    QStringLiteral(
                        "CREATE TABLE email_mailboxes (account_id TEXT NOT NULL REFERENCES "
                        "accounts(account_id) ON DELETE CASCADE,email_id TEXT NOT NULL,mailbox_id "
                        "TEXT "
                        "NOT NULL,PRIMARY KEY (account_id, email_id, mailbox_id)) STRICT"),
                    QStringLiteral(
                        "CREATE TABLE email_keywords (account_id TEXT NOT NULL REFERENCES "
                        "accounts(account_id) ON DELETE CASCADE,email_id TEXT NOT NULL,keyword "
                        "TEXT NOT "
                        "NULL,PRIMARY KEY (account_id, email_id, keyword)) STRICT"),
                    QStringLiteral(
                        "CREATE TABLE email_addresses (account_id TEXT NOT NULL REFERENCES "
                        "accounts(account_id) ON DELETE CASCADE,email_id TEXT NOT NULL,field_name "
                        "TEXT "
                        "NOT NULL,position INTEGER NOT NULL,display_name TEXT,address TEXT NOT "
                        "NULL,PRIMARY KEY (account_id, email_id, field_name, position)) STRICT"),
                    QStringLiteral("CREATE TABLE identities (account_id TEXT NOT NULL REFERENCES "
                                   "accounts(account_id) ON DELETE CASCADE,identity_id TEXT NOT "
                                   "NULL,email_address "
                                   "TEXT NOT NULL,name TEXT,reply_to_json TEXT NOT NULL DEFAULT "
                                   "'[]',bcc_json TEXT "
                                   "NOT NULL DEFAULT '[]',text_signature TEXT,html_signature "
                                   "TEXT,may_delete INTEGER"
                                   " NOT NULL DEFAULT 0,state TEXT,PRIMARY KEY (account_id, "
                                   "identity_id)) STRICT"),
                    QStringLiteral("CREATE TABLE submissions (account_id TEXT NOT NULL REFERENCES "
                                   "accounts(account_id) ON DELETE CASCADE,submission_id TEXT NOT "
                                   "NULL,email_id TEXT"
                                   " NOT NULL,thread_id TEXT,envelope_json TEXT NOT NULL DEFAULT "
                                   "'{}',undo_status "
                                   "TEXT,delivery_status TEXT,state TEXT, identity_id TEXT, "
                                   "send_at TEXT,PRIMARY KEY"
                                   " (account_id, submission_id)) STRICT"),
                    QStringLiteral("CREATE TABLE sync_state (account_id TEXT NOT NULL REFERENCES "
                                   "accounts(account_id) ON DELETE CASCADE,object_type TEXT NOT "
                                   "NULL,query_key TEXT "
                                   "NOT NULL DEFAULT '',state_token TEXT NOT NULL,updated_at TEXT "
                                   "NOT NULL DEFAULT "
                                   "CURRENT_TIMESTAMP,PRIMARY KEY (account_id, object_type, "
                                   "query_key)) STRICT"),
                    QStringLiteral(
                        "CREATE TABLE notifications (notification_id TEXT PRIMARY KEY,account_id "
                        "TEXT "
                        "REFERENCES accounts(account_id) ON DELETE CASCADE,kind TEXT NOT "
                        "NULL,payload_json TEXT NOT NULL,created_at TEXT NOT NULL DEFAULT "
                        "CURRENT_TIMESTAMP,read_at TEXT) STRICT"),
                    QStringLiteral("CREATE TABLE settings (scope TEXT NOT NULL,key TEXT NOT "
                                   "NULL,value_json TEXT NOT"
                                   " NULL,updated_at TEXT NOT NULL DEFAULT "
                                   "CURRENT_TIMESTAMP,PRIMARY KEY (scope, "
                                   "key)) STRICT"),
                    QStringLiteral(
                        "CREATE TABLE compose_sessions (compose_session_id TEXT PRIMARY "
                        "KEY,account_id "
                        "TEXT NOT NULL REFERENCES accounts(account_id) ON DELETE "
                        "CASCADE,draft_email_id "
                        "TEXT,mode TEXT NOT NULL,editor_mode TEXT NOT NULL,snapshot_json TEXT NOT "
                        "NULL,last_saved_at TEXT,updated_at TEXT NOT NULL DEFAULT "
                        "CURRENT_TIMESTAMP) "
                        "STRICT"),
                    QStringLiteral(
                        "CREATE TABLE raw_message_sources (account_id TEXT NOT NULL REFERENCES "
                        "accounts(account_id) ON DELETE CASCADE,email_id TEXT NOT NULL,blob_id "
                        "TEXT NOT "
                        "NULL,payload BLOB NOT NULL,fetched_at TEXT NOT NULL DEFAULT "
                        "CURRENT_TIMESTAMP,PRIMARY KEY (account_id, email_id)) STRICT"),
                    QStringLiteral(
                        "CREATE TABLE address_books (account_id TEXT NOT NULL REFERENCES "
                        "accounts(account_id) ON DELETE CASCADE, address_book_id TEXT NOT NULL, "
                        "name TEXT"
                        " NOT NULL, description TEXT, sort_order INTEGER NOT NULL, is_default "
                        "INTEGER NOT"
                        " NULL, is_subscribed INTEGER NOT NULL, share_with_json TEXT NOT NULL, "
                        "my_rights_json TEXT NOT NULL, state TEXT NOT NULL, PRIMARY "
                        "KEY(account_id,address_book_id)) STRICT"),
                    QStringLiteral(
                        "CREATE TABLE contact_cards (account_id TEXT NOT NULL REFERENCES "
                        "accounts(account_id) ON DELETE CASCADE, contact_id TEXT NOT NULL, uid "
                        "TEXT NOT "
                        "NULL, kind TEXT NOT NULL, display_name TEXT NOT NULL, organization TEXT, "
                        "document_json TEXT NOT NULL, PRIMARY KEY(account_id,contact_id), "
                        "UNIQUE(account_id,uid)) STRICT"),
                    QStringLiteral(
                        "CREATE TABLE contact_card_address_books (account_id TEXT NOT NULL, "
                        "contact_id "
                        "TEXT NOT NULL, address_book_id TEXT NOT NULL, PRIMARY "
                        "KEY(account_id,contact_id,address_book_id), FOREIGN "
                        "KEY(account_id,contact_id) "
                        "REFERENCES contact_cards(account_id,contact_id) ON DELETE CASCADE, "
                        "FOREIGN "
                        "KEY(account_id,address_book_id) REFERENCES "
                        "address_books(account_id,address_book_id) ON DELETE CASCADE) STRICT"),
                    QStringLiteral(
                        "CREATE TABLE contact_emails (account_id TEXT NOT NULL, contact_id TEXT "
                        "NOT NULL,"
                        " entry_key TEXT NOT NULL, address TEXT NOT NULL, normalized_address TEXT "
                        "NOT "
                        "NULL, label TEXT, preference INTEGER, PRIMARY "
                        "KEY(account_id,contact_id,entry_key), FOREIGN KEY(account_id,contact_id) "
                        "REFERENCES contact_cards(account_id,contact_id) ON DELETE CASCADE) "
                        "STRICT"),
                    QStringLiteral(
                        "CREATE TABLE search_windows (account_id TEXT NOT NULL REFERENCES "
                        "accounts(account_id) ON DELETE CASCADE, query_key TEXT NOT NULL, "
                        "window_offset "
                        "INTEGER NOT NULL, window_limit INTEGER NOT NULL, total INTEGER, "
                        "updated_at TEXT "
                        "NOT NULL DEFAULT CURRENT_TIMESTAMP, position INTEGER NOT NULL DEFAULT 0, "
                        "returned_limit INTEGER NOT NULL DEFAULT 0, query_state TEXT NOT NULL "
                        "DEFAULT '',"
                        " coverage TEXT NOT NULL DEFAULT 'server' CHECK(coverage IN "
                        "('server','locally_projected','stale')), materialization TEXT NOT NULL "
                        "DEFAULT "
                        "'complete' CHECK(materialization IN ('complete','partial')), PRIMARY "
                        "KEY(account_id,query_key,window_offset,window_limit)) STRICT"),
                    QStringLiteral(
                        "CREATE TABLE search_window_items (account_id TEXT NOT NULL, query_key "
                        "TEXT NOT "
                        "NULL, window_offset INTEGER NOT NULL, window_limit INTEGER NOT NULL, "
                        "position "
                        "INTEGER NOT NULL, email_id TEXT NOT NULL, PRIMARY "
                        "KEY(account_id,query_key,window_offset,window_limit,position), FOREIGN "
                        "KEY(account_id,query_key,window_offset,window_limit) REFERENCES "
                        "search_windows(account_id,query_key,window_offset,window_limit) ON DELETE "
                        "CASCADE) STRICT"),
                    QStringLiteral(
                        "CREATE TABLE jmap_transport_preferences (owner_account_id TEXT PRIMARY "
                        "KEY "
                        "REFERENCES accounts(account_id) ON DELETE CASCADE, websocket_url TEXT NOT "
                        "NULL, "
                        "mode TEXT NOT NULL CHECK(mode IN "
                        "('unknown','websocket','http_fallback')), "
                        "retry_after TEXT, last_error TEXT, updated_at TEXT NOT NULL DEFAULT "
                        "CURRENT_TIMESTAMP) STRICT"),
                    QStringLiteral("CREATE TABLE calendars (account_id TEXT NOT NULL REFERENCES "
                                   "accounts(account_id)"
                                   " ON DELETE CASCADE, calendar_id TEXT NOT NULL, name TEXT NOT "
                                   "NULL, description "
                                   "TEXT, color TEXT, sort_order INTEGER NOT NULL DEFAULT 0, "
                                   "is_subscribed INTEGER "
                                   "NOT NULL, is_visible INTEGER NOT NULL, is_default INTEGER NOT "
                                   "NULL, time_zone "
                                   "TEXT, rights_json TEXT NOT NULL, state TEXT, PRIMARY "
                                   "KEY(account_id,calendar_id)) STRICT"),
                    QStringLiteral(
                        "CREATE TABLE calendar_events (account_id TEXT NOT NULL REFERENCES "
                        "accounts(account_id) ON DELETE CASCADE, event_id TEXT NOT NULL, uid TEXT "
                        "NOT "
                        "NULL, title TEXT NOT NULL DEFAULT '', description TEXT, location TEXT, "
                        "document_json TEXT NOT NULL, state TEXT, PRIMARY "
                        "KEY(account_id,event_id)) "
                        "STRICT"),
                    QStringLiteral(
                        "CREATE TABLE calendar_event_calendars (account_id TEXT NOT NULL, event_id "
                        "TEXT "
                        "NOT NULL, calendar_id TEXT NOT NULL, PRIMARY "
                        "KEY(account_id,event_id,calendar_id), FOREIGN KEY(account_id,event_id) "
                        "REFERENCES calendar_events(account_id,event_id) ON DELETE CASCADE, "
                        "FOREIGN "
                        "KEY(account_id,calendar_id) REFERENCES calendars(account_id,calendar_id) "
                        "ON "
                        "DELETE CASCADE) STRICT"),
                    QStringLiteral("CREATE TABLE calendar_occurrences (account_id TEXT NOT NULL, "
                                   "occurrence_id TEXT "
                                   "NOT NULL, event_id TEXT NOT NULL, recurrence_id TEXT, "
                                   "start_utc TEXT, end_utc "
                                   "TEXT, local_start TEXT NOT NULL, local_end TEXT NOT NULL, "
                                   "is_all_day INTEGER NOT"
                                   " NULL, PRIMARY KEY(account_id,occurrence_id), FOREIGN "
                                   "KEY(account_id,event_id) "
                                   "REFERENCES calendar_events(account_id,event_id) ON DELETE "
                                   "CASCADE) STRICT"),
                    QStringLiteral(
                        "CREATE TABLE calendar_query_windows (account_id TEXT NOT NULL REFERENCES "
                        "accounts(account_id) ON DELETE CASCADE, range_start TEXT NOT NULL, "
                        "range_end "
                        "TEXT NOT NULL, display_time_zone TEXT NOT NULL, query_state TEXT NOT "
                        "NULL, "
                        "updated_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP, event_state TEXT, "
                        "PRIMARY "
                        "KEY(account_id,range_start,range_end,display_time_zone)) STRICT"),
                    QStringLiteral(
                        "CREATE TABLE calendar_window_occurrences (account_id TEXT NOT NULL, "
                        "range_start "
                        "TEXT NOT NULL, range_end TEXT NOT NULL, display_time_zone TEXT NOT NULL, "
                        "occurrence_id TEXT NOT NULL, PRIMARY "
                        "KEY(account_id,range_start,range_end,display_time_zone,occurrence_id), "
                        "FOREIGN "
                        "KEY(account_id,range_start,range_end,display_time_zone) REFERENCES "
                        "calendar_query_windows(account_id,range_start,range_end,display_time_zone)"
                        " ON "
                        "DELETE CASCADE, FOREIGN KEY(account_id,occurrence_id) REFERENCES "
                        "calendar_occurrences(account_id,occurrence_id) ON DELETE CASCADE) STRICT"),
                    QStringLiteral("CREATE TABLE calendar_preferences (account_id TEXT NOT NULL, "
                                   "calendar_id TEXT "
                                   "NOT NULL, is_visible INTEGER NOT NULL, PRIMARY "
                                   "KEY(account_id,calendar_id), "
                                   "FOREIGN KEY(account_id,calendar_id) REFERENCES "
                                   "calendars(account_id,calendar_id)"
                                   " ON DELETE CASCADE) STRICT"),
                    QStringLiteral(
                        "CREATE TABLE consistency_domains (account_id TEXT NOT NULL REFERENCES "
                        "accounts(account_id) ON DELETE CASCADE,data_type TEXT NOT "
                        "NULL,mutation_generation INTEGER NOT NULL DEFAULT 0 "
                        "CHECK(mutation_generation>=0),updated_at TEXT NOT NULL DEFAULT "
                        "CURRENT_TIMESTAMP,PRIMARY KEY(account_id,data_type)) STRICT"),
                    QStringLiteral(
                        "CREATE TABLE mutation_journal (mutation_id TEXT PRIMARY "
                        "KEY,operation_group_id "
                        "TEXT,account_id TEXT NOT NULL REFERENCES accounts(account_id) ON DELETE "
                        "CASCADE,data_type TEXT NOT NULL,object_id TEXT NOT NULL,mutation_kind "
                        "TEXT NOT "
                        "NULL,status TEXT NOT NULL CHECK(status IN "
                        "('pending','in_flight','accepted','rejected','unknown')),payload_json "
                        "TEXT NOT "
                        "NULL,base_state TEXT,accepted_state TEXT,error_json TEXT,created_at TEXT "
                        "NOT "
                        "NULL DEFAULT CURRENT_TIMESTAMP,updated_at TEXT NOT NULL DEFAULT "
                        "CURRENT_TIMESTAMP, sequence INTEGER NOT NULL DEFAULT 0) STRICT"),
                    QStringLiteral(
                        "CREATE TABLE mailbox_query_windows (account_id TEXT NOT NULL REFERENCES "
                        "accounts(account_id) ON DELETE CASCADE,mailbox_id TEXT NOT NULL,query_key "
                        "TEXT "
                        "NOT NULL,requested_offset INTEGER NOT NULL,requested_limit INTEGER NOT "
                        "NULL,position INTEGER NOT NULL,returned_limit INTEGER NOT NULL,total "
                        "INTEGER,query_state TEXT NOT NULL,updated_at TEXT NOT NULL DEFAULT "
                        "CURRENT_TIMESTAMP, coverage TEXT NOT NULL DEFAULT 'server' CHECK(coverage "
                        "IN "
                        "('server','locally_projected','stale')), materialization TEXT NOT NULL "
                        "DEFAULT "
                        "'complete' CHECK(materialization IN ('complete','partial')), origin TEXT "
                        "NOT "
                        "NULL DEFAULT 'server_query' CHECK(origin IN "
                        "('server_query','offline_mirror')),PRIMARY "
                        "KEY(account_id,query_key,requested_offset,requested_limit)) STRICT"),
                    QStringLiteral(
                        "CREATE TABLE mailbox_query_window_items (account_id TEXT NOT "
                        "NULL,query_key TEXT"
                        " NOT NULL,requested_offset INTEGER NOT NULL,requested_limit INTEGER NOT "
                        "NULL,position INTEGER NOT NULL,email_id TEXT NOT NULL,PRIMARY "
                        "KEY(account_id,query_key,requested_offset,requested_limit,position),"
                        "FOREIGN "
                        "KEY(account_id,query_key,requested_offset,requested_limit) REFERENCES "
                        "mailbox_query_windows(account_id,query_key,requested_offset,requested_"
                        "limit) ON "
                        "DELETE CASCADE) STRICT"),
                    QStringLiteral(
                        "CREATE TABLE calendar_notification_state (notification_key TEXT PRIMARY "
                        "KEY,status TEXT NOT NULL CHECK(status IN "
                        "('notified','dismissed','snoozed')),notified_at TEXT NOT "
                        "NULL,snoozed_until "
                        "TEXT) STRICT"),
                    QStringLiteral(
                        "CREATE TABLE offline_mailbox_scopes (account_id TEXT NOT NULL REFERENCES "
                        "accounts(account_id) ON DELETE CASCADE,mailbox_id TEXT NOT NULL,desired "
                        "INTEGER "
                        "NOT NULL DEFAULT 1 CHECK(desired IN (0,1)),status TEXT NOT NULL DEFAULT "
                        "'pending' CHECK(status IN "
                        "('pending','enumerating','fetching','reconciling','complete','paused','"
                        "waiting_for_space','failed')),query_state"
                        " TEXT,email_state TEXT,anchor_email_id TEXT,expected_total "
                        "INTEGER,completed_total INTEGER NOT NULL DEFAULT 0,completed_bytes "
                        "INTEGER NOT "
                        "NULL DEFAULT 0,estimated_bytes INTEGER,generation INTEGER NOT NULL "
                        "DEFAULT "
                        "0,completed_generation INTEGER,latest_error TEXT,updated_at TEXT NOT NULL "
                        "DEFAULT CURRENT_TIMESTAMP,PRIMARY KEY(account_id,mailbox_id)) STRICT"),
                    QStringLiteral(
                        "CREATE TABLE offline_mailbox_membership (account_id TEXT NOT "
                        "NULL,mailbox_id "
                        "TEXT NOT NULL,email_id TEXT NOT NULL,generation INTEGER NOT NULL,position "
                        "INTEGER NOT NULL,PRIMARY "
                        "KEY(account_id,mailbox_id,generation,email_id),FOREIGN "
                        "KEY(account_id,mailbox_id) REFERENCES "
                        "offline_mailbox_scopes(account_id,mailbox_id) ON DELETE CASCADE) STRICT"),
                    QStringLiteral("CREATE TABLE mail_vault_objects (content_hash TEXT PRIMARY "
                                   "KEY,relative_path "
                                   "TEXT NOT NULL UNIQUE,size INTEGER NOT NULL "
                                   "CHECK(size>=0),created_at TEXT NOT "
                                   "NULL DEFAULT CURRENT_TIMESTAMP) STRICT"),
                    QStringLiteral(
                        "CREATE TABLE mail_vault_email_refs (account_id TEXT NOT NULL REFERENCES "
                        "accounts(account_id) ON DELETE CASCADE,email_id TEXT NOT NULL,blob_id "
                        "TEXT NOT "
                        "NULL,content_hash TEXT NOT NULL REFERENCES "
                        "mail_vault_objects(content_hash),retention TEXT NOT NULL CHECK(retention "
                        "IN "
                        "('full_sync','evictable')),indexed_hash TEXT,updated_at TEXT NOT NULL "
                        "DEFAULT "
                        "CURRENT_TIMESTAMP, body_preview TEXT,PRIMARY KEY(account_id,email_id)) "
                        "STRICT"),
                    QStringLiteral(
                        "CREATE TABLE mail_vault_projection_jobs (job_id INTEGER PRIMARY "
                        "KEY,account_id "
                        "TEXT NOT NULL,email_id TEXT NOT NULL,mailbox_id TEXT,content_hash "
                        "TEXT,operation"
                        " TEXT NOT NULL CHECK(operation IN "
                        "('link','unlink','metadata','gc')),status TEXT"
                        " NOT NULL DEFAULT 'pending' CHECK(status IN "
                        "('pending','complete','failed')),last_error TEXT,created_at TEXT NOT NULL "
                        "DEFAULT CURRENT_TIMESTAMP,updated_at TEXT NOT NULL DEFAULT "
                        "CURRENT_TIMESTAMP) "
                        "STRICT"),
                    QStringLiteral(
                        "CREATE TABLE background_jobs (job_id TEXT PRIMARY KEY,parent_job_id TEXT "
                        "REFERENCES background_jobs(job_id) ON DELETE CASCADE,account_id TEXT,kind "
                        "TEXT "
                        "NOT NULL,priority INTEGER NOT NULL,status TEXT NOT NULL CHECK(status IN "
                        "('queued','running','paused','waiting_for_space','waiting_for_network','"
                        "waiting_for_auth','failed','complete')),title"
                        " TEXT NOT NULL,detail TEXT NOT NULL DEFAULT '',completed_units INTEGER "
                        "NOT NULL "
                        "DEFAULT 0,total_units INTEGER,completed_bytes INTEGER NOT NULL DEFAULT "
                        "0,total_bytes INTEGER,checkpoint_json TEXT NOT NULL DEFAULT "
                        "'{}',error_text "
                        "TEXT,pause_requested INTEGER NOT NULL DEFAULT 0 CHECK(pause_requested IN "
                        "(0,1)),created_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP,updated_at TEXT "
                        "NOT "
                        "NULL DEFAULT CURRENT_TIMESTAMP) STRICT"),
                    QStringLiteral(
                        "CREATE TABLE background_job_dependencies (job_id TEXT NOT NULL REFERENCES "
                        "background_jobs(job_id) ON DELETE CASCADE,depends_on_job_id TEXT NOT NULL "
                        "REFERENCES background_jobs(job_id) ON DELETE CASCADE,PRIMARY "
                        "KEY(job_id,depends_on_job_id)) STRICT"),
                    QStringLiteral("CREATE TABLE local_data_migrations (migration_key TEXT PRIMARY "
                                   "KEY,status TEXT "
                                   "NOT NULL CHECK(status IN "
                                   "('pending','running','complete','failed')),checkpoint "
                                   "TEXT,latest_error TEXT,updated_at TEXT NOT NULL DEFAULT "
                                   "CURRENT_TIMESTAMP) "
                                   "STRICT"),
                    QStringLiteral(
                        "CREATE TABLE operation_history (entry_id TEXT PRIMARY KEY,stack TEXT NOT "
                        "NULL "
                        "CHECK(stack IN ('undo','redo')),stack_order INTEGER NOT NULL,domain TEXT "
                        "NOT "
                        "NULL,command_kind TEXT NOT NULL,label TEXT NOT NULL,payload_version "
                        "INTEGER NOT "
                        "NULL,payload_json TEXT NOT NULL,status TEXT NOT NULL CHECK(status IN "
                        "('preparing','executing_forward','ready','executing_undo','executing_redo'"
                        ",'blocked_unknown','blocked_partial','impossible','expired')),operation_"
                        "group_id"
                        " TEXT,expires_at TEXT,explanation TEXT,failure_json TEXT,created_at TEXT "
                        "NOT "
                        "NULL DEFAULT CURRENT_TIMESTAMP,updated_at TEXT NOT NULL DEFAULT "
                        "CURRENT_TIMESTAMP) STRICT"),
                    QStringLiteral(
                        "CREATE TABLE operation_history_sequence (singleton INTEGER PRIMARY KEY "
                        "CHECK(singleton=1),next_value INTEGER NOT NULL) STRICT"),
                    QStringLiteral(
                        "CREATE TABLE pending_sends (send_id TEXT PRIMARY KEY,history_entry_id "
                        "TEXT NOT "
                        "NULL UNIQUE,connection_id TEXT NOT NULL,account_id TEXT NOT "
                        "NULL,compose_session_id TEXT NOT NULL,draft_email_id TEXT NOT "
                        "NULL,subject "
                        "TEXT,status TEXT NOT NULL CHECK(status IN "
                        "('scheduled','waiting_for_network','waiting_for_auth','dispatching','"
                        "submitted','cancelled','failed','unknown')),due_at"
                        " TEXT NOT NULL,dispatch_started_at TEXT,submission_id TEXT,last_error "
                        "TEXT,created_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP,updated_at TEXT "
                        "NOT NULL"
                        " DEFAULT CURRENT_TIMESTAMP,FOREIGN KEY(history_entry_id) REFERENCES "
                        "operation_history(entry_id) ON DELETE CASCADE) STRICT"),
                    QStringLiteral("CREATE TABLE calendar_deletion_projections (account_id TEXT "
                                   "NOT NULL,calendar_id"
                                   " TEXT NOT NULL,mutation_id TEXT NOT NULL UNIQUE,PRIMARY "
                                   "KEY(account_id,calendar_id),FOREIGN "
                                   "KEY(account_id,calendar_id) REFERENCES "
                                   "calendars(account_id,calendar_id) ON DELETE CASCADE) STRICT"),
                    QStringLiteral(
                        "CREATE TABLE mutation_journal_sequence (singleton INTEGER PRIMARY KEY "
                        "CHECK(singleton=1),next_value INTEGER NOT NULL CHECK(next_value>0)) "
                        "STRICT"),
                    QStringLiteral(
                        "CREATE TABLE mail_vault_mailbox_refs (account_id TEXT NOT NULL,email_id "
                        "TEXT NOT"
                        " NULL,mailbox_id TEXT NOT NULL,PRIMARY "
                        "KEY(account_id,email_id,mailbox_id),FOREIGN KEY(account_id,email_id) "
                        "REFERENCES "
                        "mail_vault_email_refs(account_id,email_id) ON DELETE CASCADE) STRICT"),
                    QStringLiteral(
                        "CREATE TABLE identity_create_projections (account_id TEXT NOT NULL "
                        "REFERENCES "
                        "accounts(account_id) ON DELETE CASCADE,creation_id TEXT NOT "
                        "NULL,mutation_id "
                        "TEXT NOT NULL UNIQUE,email_address TEXT NOT NULL,name TEXT NOT NULL "
                        "DEFAULT "
                        "'',reply_to_json TEXT NOT NULL DEFAULT '[]',bcc_json TEXT NOT NULL "
                        "DEFAULT "
                        "'[]',text_signature TEXT,html_signature TEXT,PRIMARY "
                        "KEY(account_id,creation_id),FOREIGN KEY(mutation_id) REFERENCES "
                        "mutation_journal(mutation_id) ON DELETE CASCADE) STRICT"),
                    QStringLiteral(
                        "CREATE TABLE mail_tag_definitions (account_id TEXT NOT NULL REFERENCES "
                        "accounts(account_id) ON DELETE CASCADE,keyword TEXT NOT NULL COLLATE "
                        "NOCASE,display_name TEXT NOT NULL,color TEXT NOT NULL DEFAULT "
                        "'',sort_order "
                        "INTEGER NOT NULL DEFAULT 0,PRIMARY KEY(account_id,keyword)) STRICT"),
                    QStringLiteral(
                        "CREATE TABLE mailbox_create_projections (account_id TEXT NOT NULL "
                        "REFERENCES "
                        "accounts(account_id) ON DELETE CASCADE,creation_id TEXT NOT "
                        "NULL,mutation_id "
                        "TEXT NOT NULL UNIQUE,name TEXT NOT NULL,parent_mailbox_id TEXT,sort_order "
                        "INTEGER NOT NULL DEFAULT 0,is_subscribed INTEGER NOT NULL DEFAULT 1 "
                        "CHECK(is_subscribed IN (0,1)),PRIMARY KEY(account_id,creation_id),FOREIGN "
                        "KEY(mutation_id) REFERENCES mutation_journal(mutation_id) ON DELETE "
                        "CASCADE) "
                        "STRICT"),
                    QStringLiteral("CREATE TABLE thread_email_members (account_id TEXT NOT "
                                   "NULL,thread_id TEXT NOT "
                                   "NULL,position INTEGER NOT NULL CHECK(position>=0),email_id "
                                   "TEXT NOT NULL,PRIMARY"
                                   " KEY(account_id,thread_id,email_id),FOREIGN "
                                   "KEY(account_id,thread_id) REFERENCES"
                                   " threads(account_id,thread_id) ON DELETE CASCADE) STRICT"),
                    QStringLiteral("CREATE TABLE email_summary_refresh_requests (account_id TEXT "
                                   "NOT NULL REFERENCES"
                                   " accounts(account_id) ON DELETE CASCADE,email_id TEXT NOT "
                                   "NULL,requested_at TEXT"
                                   " NOT NULL DEFAULT CURRENT_TIMESTAMP,PRIMARY "
                                   "KEY(account_id,email_id)) STRICT"),
                    QStringLiteral(
                        "CREATE TABLE notification_dispatch_claims (kind TEXT NOT NULL CHECK(kind "
                        "IN "
                        "('mail','calendar','invitation')),claim_key TEXT NOT NULL,claimed_at TEXT "
                        "NOT "
                        "NULL DEFAULT CURRENT_TIMESTAMP,PRIMARY KEY(kind,claim_key)) STRICT"),
                    QStringLiteral(
                        "CREATE TABLE calendar_event_notifications (account_id TEXT NOT NULL "
                        "REFERENCES "
                        "accounts(account_id) ON DELETE CASCADE,notification_id TEXT NOT "
                        "NULL,created "
                        "TEXT,changed_by_name TEXT,changed_by_email TEXT,changed_by_principal_id "
                        "TEXT,changed_by_calendar_address TEXT,comment TEXT,type TEXT CHECK(type "
                        "IS NULL "
                        "OR type IN ('created','updated','destroyed')),calendar_event_id "
                        "TEXT,is_draft "
                        "INTEGER CHECK(is_draft IS NULL OR is_draft IN (0,1)),event_document_json "
                        "TEXT,event_patch_json TEXT,is_deleted INTEGER NOT NULL DEFAULT 0 "
                        "CHECK(is_deleted IN (0,1)),PRIMARY KEY(account_id,notification_id)) "
                        "STRICT"),
                    QStringLiteral(
                        "CREATE TABLE calendar_participant_identities (account_id TEXT NOT NULL "
                        "REFERENCES accounts(account_id) ON DELETE CASCADE,identity_id TEXT NOT "
                        "NULL,name"
                        " TEXT NOT NULL DEFAULT '',calendar_address TEXT NOT NULL,is_default "
                        "INTEGER NOT "
                        "NULL DEFAULT 0 CHECK(is_default IN (0,1)),PRIMARY "
                        "KEY(account_id,identity_id)) "
                        "STRICT"),
                    QStringLiteral(
                        "CREATE TABLE calendar_invitation_outbox (invitation_key TEXT PRIMARY "
                        "KEY,account_id TEXT NOT NULL REFERENCES accounts(account_id) ON DELETE "
                        "CASCADE,event_id TEXT NOT NULL,recurrence_id TEXT NOT NULL DEFAULT "
                        "'',self_participant_id TEXT NOT NULL,source_notification_id "
                        "TEXT,discovered_at "
                        "TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP,status TEXT NOT NULL DEFAULT "
                        "'pending' "
                        "CHECK(status IN ('pending','delivered','resolved')),created_at TEXT NOT "
                        "NULL "
                        "DEFAULT CURRENT_TIMESTAMP,delivered_at TEXT,resolved_at "
                        "TEXT,UNIQUE(account_id,event_id,recurrence_id)) STRICT"),
                    QStringLiteral(
                        "CREATE TABLE mail_transfer_operations (operation_id TEXT PRIMARY "
                        "KEY,operation_group_id TEXT,source_account_id TEXT NOT "
                        "NULL,source_mailbox_id "
                        "TEXT,destination_account_id TEXT NOT NULL,destination_mailbox_id TEXT NOT "
                        "NULL,operation TEXT NOT NULL CHECK(operation IN ('copy','move')),topology "
                        "TEXT "
                        "NOT NULL CHECK(topology IN "
                        "('same_session_copy','cross_server_import')),status "
                        "TEXT NOT NULL CHECK(status IN "
                        "('preparing','running','waiting_for_network','waiting_for_auth','waiting_"
                        "for_space','blocked_unknown','partial','failed','cancelled','complete')),"
                        "title"
                        " TEXT NOT NULL DEFAULT '',last_error TEXT,created_at TEXT NOT NULL "
                        "DEFAULT "
                        "CURRENT_TIMESTAMP,updated_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP, "
                        "history_entry_id TEXT) STRICT"),
                    QStringLiteral(
                        "CREATE TABLE mail_transfer_items (item_id TEXT PRIMARY KEY,operation_id "
                        "TEXT NOT"
                        " NULL REFERENCES mail_transfer_operations(operation_id) ON DELETE "
                        "CASCADE,ordinal INTEGER NOT NULL,source_email_id TEXT NOT "
                        "NULL,source_blob_id "
                        "TEXT NOT NULL,source_email_state TEXT,source_mailbox_ids_json TEXT NOT "
                        "NULL,source_keywords_json TEXT NOT NULL,source_received_at "
                        "TEXT,source_size "
                        "INTEGER NOT NULL,source_remove_mailbox_ids_json TEXT NOT "
                        "NULL,source_destroy "
                        "INTEGER NOT NULL CHECK(source_destroy IN (0,1)),raw_content_hash "
                        "TEXT,destination_creation_id TEXT NOT NULL,destination_upload_blob_id "
                        "TEXT,destination_email_id TEXT,destination_blob_id "
                        "TEXT,destination_thread_id "
                        "TEXT,destination_size INTEGER,reused_existing INTEGER NOT NULL DEFAULT 0 "
                        "CHECK(reused_existing IN (0,1)),destination_prior_mailbox_ids_json "
                        "TEXT,phase "
                        "TEXT NOT NULL CHECK(phase IN "
                        "('prepared','acquiring_source','source_ready','uploading','uploaded','"
                        "creating_destination','destination_unknown','destination_confirmed','"
                        "removing_source','source_cleanup_unknown','partial_source_retained','"
                        "failed','cancelled','complete')),last_error"
                        " TEXT,created_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP,updated_at TEXT "
                        "NOT "
                        "NULL DEFAULT CURRENT_TIMESTAMP, destination_pre_state TEXT, "
                        "source_message_ids_json TEXT NOT NULL DEFAULT "
                        "'[]',UNIQUE(operation_id,ordinal),UNIQUE(operation_id,source_email_id)) "
                        "STRICT"),
                    QStringLiteral(
                        "CREATE TABLE mail_vault_pins (owner_kind TEXT NOT NULL,owner_id TEXT NOT "
                        "NULL,content_hash TEXT NOT NULL REFERENCES "
                        "mail_vault_objects(content_hash) ON "
                        "DELETE CASCADE,created_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP,PRIMARY "
                        "KEY(owner_kind,owner_id,content_hash)) STRICT"),
                    QStringLiteral(
                        "CREATE TABLE mail_transfer_history_recreations (history_entry_id TEXT NOT "
                        "NULL "
                        "REFERENCES operation_history(entry_id) ON DELETE CASCADE,content_hash "
                        "TEXT NOT "
                        "NULL,account_id TEXT NOT NULL,creation_id TEXT NOT NULL,uploaded_blob_id "
                        "TEXT,pre_state TEXT,email_id TEXT,phase TEXT NOT NULL CHECK(phase IN "
                        "('prepared','uploaded','creating','unknown','complete')),last_error "
                        "TEXT,created_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP,updated_at TEXT "
                        "NOT NULL"
                        " DEFAULT CURRENT_TIMESTAMP,PRIMARY KEY(history_entry_id,content_hash)) "
                        "STRICT"),
                    QStringLiteral(
                        "CREATE TABLE mail_transfer_history_redos (history_entry_id TEXT NOT NULL "
                        "REFERENCES operation_history(entry_id) ON DELETE CASCADE,redo_generation "
                        "INTEGER"
                        " NOT NULL,source_email_id TEXT NOT NULL,destination_account_id TEXT NOT "
                        "NULL,destination_mailbox_id TEXT NOT NULL,operation TEXT NOT NULL "
                        "CHECK(operation IN ('copy','move')),transfer_operation_id TEXT NOT NULL "
                        "REFERENCES mail_transfer_operations(operation_id) ON DELETE "
                        "CASCADE,created_at "
                        "TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP,PRIMARY "
                        "KEY(history_entry_id,redo_generation,source_email_id,destination_account_"
                        "id,destination_mailbox_id,operation))"
                        " STRICT"),
                    QStringLiteral(
                        "CREATE TABLE calendar_state_tokens (account_id TEXT NOT NULL REFERENCES "
                        "accounts(account_id) ON DELETE CASCADE,data_type TEXT NOT NULL "
                        "CHECK(data_type "
                        "IN "
                        "('Calendar','CalendarEvent','CalendarEventNotification','"
                        "ParticipantIdentity')),state"
                        " TEXT NOT NULL,PRIMARY KEY(account_id,data_type)) STRICT"),
                    QStringLiteral(
                        "CREATE TABLE mail_export_operations (operation_id TEXT PRIMARY "
                        "KEY,account_id "
                        "TEXT NOT NULL REFERENCES accounts(account_id) ON DELETE "
                        "CASCADE,scope_kind TEXT "
                        "NOT NULL CHECK(scope_kind IN ('mailbox','account')),mailbox_id "
                        "TEXT,format TEXT "
                        "NOT NULL CHECK(format IN ('eml','mboxrd')),destination_directory TEXT NOT "
                        "NULL,status TEXT NOT NULL CHECK(status IN "
                        "('preparing','running','waiting_network','waiting_auth','waiting_space','"
                        "partial','failed','complete')),manifest_sealed"
                        " INTEGER NOT NULL DEFAULT 0 CHECK(manifest_sealed IN "
                        "(0,1)),manifest_email_state"
                        " TEXT,title TEXT NOT NULL,created_at TEXT NOT NULL,last_error TEXT) "
                        "STRICT"),
                    QStringLiteral(
                        "CREATE TABLE mail_export_mailboxes (operation_id TEXT NOT NULL REFERENCES "
                        "mail_export_operations(operation_id) ON DELETE CASCADE,ordinal INTEGER "
                        "NOT "
                        "NULL,mailbox_id TEXT NOT NULL,display_name TEXT NOT NULL,relative_path "
                        "TEXT NOT "
                        "NULL,PRIMARY KEY(operation_id,mailbox_id),UNIQUE(operation_id,ordinal)) "
                        "STRICT"),
                    QStringLiteral(
                        "CREATE TABLE mail_export_items (item_id TEXT PRIMARY KEY,operation_id "
                        "TEXT NOT "
                        "NULL REFERENCES mail_export_operations(operation_id) ON DELETE "
                        "CASCADE,ordinal "
                        "INTEGER NOT NULL,mailbox_id TEXT NOT NULL,email_id TEXT NOT NULL,blob_id "
                        "TEXT "
                        "NOT NULL,size INTEGER NOT NULL,subject TEXT,received_at TEXT NOT "
                        "NULL,sender_name TEXT,sender_email TEXT,phase TEXT NOT NULL CHECK(phase "
                        "IN "
                        "('pending','source_ready','writing','complete','failed')),output_relative_"
                        "path "
                        "TEXT,raw_content_hash TEXT,mbox_start_offset INTEGER,mbox_end_offset "
                        "INTEGER,last_error "
                        "TEXT,UNIQUE(operation_id,mailbox_id,email_id),UNIQUE(operation_id,ordinal)"
                        ") "
                        "STRICT"),
                    QStringLiteral(
                        "CREATE TABLE mail_import_operations (operation_id TEXT PRIMARY "
                        "KEY,account_id "
                        "TEXT NOT NULL REFERENCES accounts(account_id) ON DELETE "
                        "CASCADE,mailbox_id "
                        "TEXT,source_paths_json TEXT NOT NULL,recreate_hierarchy INTEGER NOT NULL "
                        "DEFAULT"
                        " 0 CHECK(recreate_hierarchy IN (0,1)),status TEXT NOT NULL CHECK(status "
                        "IN "
                        "('preparing','running','waiting_network','waiting_auth','waiting_space','"
                        "blocked_unknown','partial','failed','complete')),scan_sealed"
                        " INTEGER NOT NULL DEFAULT 0 CHECK(scan_sealed IN (0,1)),title TEXT NOT "
                        "NULL,created_at TEXT NOT NULL,last_error TEXT) STRICT"),
                    QStringLiteral(
                        "CREATE TABLE mail_import_mailboxes (operation_id TEXT NOT NULL REFERENCES "
                        "mail_import_operations(operation_id) ON DELETE CASCADE,ordinal INTEGER "
                        "NOT "
                        "NULL,relative_path TEXT NOT NULL,parent_relative_path TEXT,display_name "
                        "TEXT NOT"
                        " NULL,phase TEXT NOT NULL CHECK(phase IN "
                        "('pending','reused','created','failed')),resolved_mailbox_id "
                        "TEXT,last_error "
                        "TEXT,PRIMARY "
                        "KEY(operation_id,relative_path),UNIQUE(operation_id,ordinal)) "
                        "STRICT"),
                    QStringLiteral(
                        "CREATE TABLE mail_import_items (item_id TEXT PRIMARY KEY,operation_id "
                        "TEXT NOT "
                        "NULL REFERENCES mail_import_operations(operation_id) ON DELETE "
                        "CASCADE,ordinal "
                        "INTEGER NOT NULL,source_path TEXT NOT NULL,source_relative_path "
                        "TEXT,source_kind"
                        " TEXT NOT NULL CHECK(source_kind IN ('eml','mbox')),content_offset "
                        "INTEGER,content_end INTEGER,decoded_size INTEGER NOT "
                        "NULL,source_canonical_path "
                        "TEXT NOT NULL,source_size INTEGER NOT NULL,source_mtime_ms INTEGER NOT "
                        "NULL,received_at TEXT,destination_relative_path TEXT,resolved_mailbox_id "
                        "TEXT,phase TEXT NOT NULL CHECK(phase IN "
                        "('pending','uploading','uploaded','creating','unknown','created','reused',"
                        "'no_destination','failed')),source_sha256"
                        " TEXT,uploaded_blob_id TEXT,pre_state TEXT,created_email_id "
                        "TEXT,existing_email_id TEXT,last_error TEXT,UNIQUE(operation_id,ordinal)) "
                        "STRICT"),
                    QStringLiteral(
                        "CREATE TABLE mail_notification_state (account_id TEXT NOT NULL,email_id "
                        "TEXT NOT"
                        " NULL,notified_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP,PRIMARY "
                        "KEY(account_id,email_id),FOREIGN KEY(account_id,email_id) REFERENCES "
                        "emails(account_id,email_id) ON DELETE CASCADE) STRICT"),
                    QStringLiteral(
                        "CREATE TABLE mail_notification_event_outbox (account_id TEXT NOT "
                        "NULL,email_id "
                        "TEXT NOT NULL,mailbox_id TEXT NOT NULL,thread_id TEXT NOT NULL,subject "
                        "TEXT,received_at TEXT NOT NULL,created_at TEXT NOT NULL DEFAULT "
                        "CURRENT_TIMESTAMP, body_plain_text TEXT, body_html TEXT,PRIMARY "
                        "KEY(account_id,email_id),FOREIGN KEY(account_id,email_id) REFERENCES "
                        "mail_notification_state(account_id,email_id) ON DELETE CASCADE) STRICT"),
                    QStringLiteral(
                        "CREATE TABLE mail_notification_mailboxes (account_id TEXT NOT NULL "
                        "REFERENCES "
                        "accounts(account_id) ON DELETE CASCADE,mailbox_id TEXT NOT NULL,PRIMARY "
                        "KEY(account_id,mailbox_id)) STRICT"),
                    QStringLiteral(
                        "CREATE TABLE calendar_pending_invitations (account_id TEXT NOT NULL "
                        "REFERENCES "
                        "accounts(account_id) ON DELETE CASCADE,event_id TEXT NOT "
                        "NULL,recurrence_id TEXT"
                        " NOT NULL DEFAULT '',self_participant_id TEXT NOT "
                        "NULL,source_notification_id "
                        "TEXT,event_document_json TEXT NOT NULL,display_recurrence_id "
                        "TEXT,display_start "
                        "TEXT,display_utc_start TEXT,discovered_at TEXT NOT NULL DEFAULT "
                        "CURRENT_TIMESTAMP,last_seen_at TEXT NOT NULL DEFAULT "
                        "CURRENT_TIMESTAMP,PRIMARY "
                        "KEY(account_id,event_id,recurrence_id)) STRICT"),
                    QStringLiteral("CREATE TABLE calendar_pushed_alerts (push_key TEXT PRIMARY "
                                   "KEY, owner_account_id"
                                   " TEXT NOT NULL REFERENCES accounts(account_id) ON DELETE "
                                   "CASCADE, account_id "
                                   "TEXT NOT NULL, event_id TEXT NOT NULL, uid TEXT NOT NULL, "
                                   "recurrence_id TEXT, "
                                   "alert_id TEXT NOT NULL, received_at TEXT NOT NULL DEFAULT "
                                   "CURRENT_TIMESTAMP) "
                                   "STRICT"),
                    QStringLiteral("CREATE TABLE calendar_reminder_horizons (account_id TEXT "
                                   "PRIMARY KEY REFERENCES "
                                   "accounts(account_id) ON DELETE CASCADE, range_start TEXT NOT "
                                   "NULL, range_end "
                                   "TEXT NOT NULL, display_time_zone TEXT NOT NULL, updated_at "
                                   "TEXT NOT NULL DEFAULT"
                                   " CURRENT_TIMESTAMP) STRICT"),
                    QStringLiteral(
                        "CREATE TABLE calendar_reminder_occurrences (account_id TEXT NOT NULL, "
                        "occurrence_id TEXT NOT NULL, start_utc TEXT, end_utc TEXT, PRIMARY "
                        "KEY(account_id,occurrence_id), FOREIGN KEY(account_id) REFERENCES "
                        "calendar_reminder_horizons(account_id) ON DELETE CASCADE, FOREIGN "
                        "KEY(account_id,occurrence_id) REFERENCES "
                        "calendar_occurrences(account_id,occurrence_id) ON DELETE CASCADE) STRICT"),
                    QStringLiteral(
                        "CREATE TABLE mail_cache_revisions (account_id TEXT PRIMARY KEY REFERENCES "
                        "accounts(account_id) ON DELETE CASCADE, revision INTEGER NOT NULL DEFAULT "
                        "0 "
                        "CHECK(revision>=0), updated_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP) "
                        "STRICT"),
                    QStringLiteral(
                        "CREATE TABLE calendar_default_alerts (account_id TEXT NOT "
                        "NULL,calendar_id TEXT "
                        "NOT NULL,alert_id TEXT NOT NULL,without_time INTEGER NOT NULL "
                        "CHECK(without_time"
                        " IN (0,1)),action TEXT NOT NULL,trigger_kind TEXT NOT NULL "
                        "CHECK(trigger_kind IN"
                        " ('offset','absolute','unknown')),relative_to TEXT NOT NULL,offset "
                        "TEXT,trigger_at TEXT,acknowledged TEXT,PRIMARY "
                        "KEY(account_id,calendar_id,alert_id,without_time),FOREIGN "
                        "KEY(account_id,calendar_id) REFERENCES calendars(account_id,calendar_id) "
                        "ON "
                        "DELETE CASCADE) STRICT"),
                    QStringLiteral(
                        "CREATE TABLE \"sieve_scripts\" (account_id TEXT NOT NULL REFERENCES "
                        "accounts(account_id) ON DELETE CASCADE,script_id TEXT NOT NULL,name "
                        "TEXT,blob_id"
                        " TEXT NOT NULL,is_active INTEGER NOT NULL DEFAULT 0 CHECK(is_active IN "
                        "(0,1)),PRIMARY KEY(account_id,script_id)) STRICT"),
                    QStringLiteral(
                        "CREATE TABLE \"sieve_confirmed_scripts\" (account_id TEXT NOT NULL "
                        "REFERENCES "
                        "accounts(account_id) ON DELETE CASCADE,script_id TEXT NOT NULL,name "
                        "TEXT,blob_id"
                        " TEXT NOT NULL,is_active INTEGER NOT NULL DEFAULT 0 CHECK(is_active IN "
                        "(0,1)),PRIMARY KEY(account_id,script_id)) STRICT"),
                    QStringLiteral("CREATE INDEX idx_mailboxes_parent ON mailboxes (account_id, "
                                   "parent_mailbox_id, "
                                   "sort_order, mailbox_id)"),
                    QStringLiteral(
                        "CREATE INDEX idx_emails_thread ON emails (account_id, thread_id)"),
                    QStringLiteral(
                        "CREATE INDEX idx_emails_received ON emails (account_id, received_at DESC, "
                        "email_id)"),
                    QStringLiteral(
                        "CREATE INDEX idx_email_mailboxes_mailbox ON email_mailboxes (account_id, "
                        "mailbox_id, email_id)"),
                    QStringLiteral("CREATE INDEX idx_email_keywords_keyword ON email_keywords "
                                   "(account_id, keyword, "
                                   "email_id)"),
                    QStringLiteral("CREATE INDEX idx_sync_state_object ON sync_state (account_id, "
                                   "object_type, "
                                   "query_key)"),
                    QStringLiteral("CREATE INDEX idx_compose_sessions_account ON compose_sessions "
                                   "(account_id, "
                                   "updated_at DESC)"),
                    QStringLiteral("CREATE INDEX idx_raw_message_sources_blob ON "
                                   "raw_message_sources (account_id, "
                                   "blob_id)"),
                    QStringLiteral("CREATE INDEX idx_accounts_owner ON accounts (owner_account_id, "
                                   "account_id)"),
                    QStringLiteral("CREATE INDEX idx_contact_cards_name ON "
                                   "contact_cards(account_id,display_name "
                                   "COLLATE NOCASE,contact_id)"),
                    QStringLiteral("CREATE INDEX idx_contact_emails_address ON "
                                   "contact_emails(normalized_address,account_id,contact_id)"),
                    QStringLiteral(
                        "CREATE INDEX idx_contact_books_membership ON "
                        "contact_card_address_books(account_id,address_book_id,contact_id)"),
                    QStringLiteral("CREATE INDEX idx_search_window_items_email ON "
                                   "search_window_items(account_id,email_id)"),
                    QStringLiteral("CREATE INDEX idx_calendar_occurrences_range ON "
                                   "calendar_occurrences(account_id,local_start,local_end)"),
                    QStringLiteral("CREATE INDEX idx_calendar_membership_calendar ON "
                                   "calendar_event_calendars(account_id,calendar_id,event_id)"),
                    QStringLiteral("CREATE INDEX idx_mutation_journal_status ON mutation_journal "
                                   "(account_id,data_type,status,created_at)"),
                    QStringLiteral("CREATE INDEX idx_mutation_journal_object ON mutation_journal "
                                   "(account_id,data_type,object_id,created_at)"),
                    QStringLiteral("CREATE INDEX idx_mutation_journal_group ON mutation_journal "
                                   "(operation_group_id)"
                                   " WHERE operation_group_id IS NOT NULL"),
                    QStringLiteral("CREATE INDEX idx_mailbox_query_windows_mailbox ON "
                                   "mailbox_query_windows(account_id,mailbox_id,updated_at)"),
                    QStringLiteral("CREATE INDEX idx_calendar_notification_snooze ON "
                                   "calendar_notification_state(status,snoozed_until)"),
                    QStringLiteral(
                        "CREATE UNIQUE INDEX idx_offline_membership_position ON "
                        "offline_mailbox_membership(account_id,mailbox_id,generation,position)"),
                    QStringLiteral("CREATE INDEX idx_mail_vault_refs_hash ON "
                                   "mail_vault_email_refs(content_hash)"),
                    QStringLiteral("CREATE INDEX idx_mail_vault_projection_pending ON "
                                   "mail_vault_projection_jobs(status,job_id)"),
                    QStringLiteral("CREATE INDEX idx_background_jobs_dispatch ON "
                                   "background_jobs(status,priority,created_at)"),
                    QStringLiteral("CREATE UNIQUE INDEX idx_operation_history_stack_order ON "
                                   "operation_history(stack,stack_order)"),
                    QStringLiteral("CREATE INDEX idx_operation_history_operation_group ON "
                                   "operation_history(operation_group_id)"),
                    QStringLiteral("CREATE INDEX idx_pending_sends_status_due ON "
                                   "pending_sends(status,due_at)"),
                    QStringLiteral("CREATE INDEX idx_pending_sends_compose_session ON "
                                   "pending_sends(compose_session_id)"),
                    QStringLiteral("CREATE UNIQUE INDEX idx_mutation_journal_sequence ON "
                                   "mutation_journal(sequence)"),
                    QStringLiteral("CREATE INDEX idx_mail_vault_mailbox_refs_mailbox ON "
                                   "mail_vault_mailbox_refs(account_id,mailbox_id,email_id)"),
                    QStringLiteral("CREATE INDEX idx_identity_create_projection_account ON "
                                   "identity_create_projections(account_id,creation_id)"),
                    QStringLiteral("CREATE INDEX idx_mail_vault_projection_content_hash ON "
                                   "mail_vault_projection_jobs(content_hash,status)"),
                    QStringLiteral(
                        "CREATE INDEX idx_mail_vault_projection_target_pending ON "
                        "mail_vault_projection_jobs(status,account_id,mailbox_id,job_id)"),
                    QStringLiteral("CREATE INDEX idx_mail_tag_definitions_order ON "
                                   "mail_tag_definitions(account_id,sort_order,display_name)"),
                    QStringLiteral("CREATE INDEX idx_mailbox_create_projection_account ON "
                                   "mailbox_create_projections(account_id,creation_id)"),
                    QStringLiteral("CREATE UNIQUE INDEX idx_thread_email_members_position ON "
                                   "thread_email_members(account_id,thread_id,position)"),
                    QStringLiteral("CREATE INDEX idx_thread_email_members_email ON "
                                   "thread_email_members(account_id,email_id)"),
                    QStringLiteral("CREATE INDEX idx_mailbox_query_window_items_email ON "
                                   "mailbox_query_window_items(account_id,email_id)"),
                    QStringLiteral(
                        "CREATE INDEX idx_calendar_event_notifications_event ON "
                        "calendar_event_notifications(account_id,calendar_event_id,created)"),
                    QStringLiteral("CREATE INDEX idx_calendar_participant_identities_address ON "
                                   "calendar_participant_identities(account_id,calendar_address)"),
                    QStringLiteral("CREATE INDEX idx_calendar_invitation_outbox_status ON "
                                   "calendar_invitation_outbox(status,created_at,invitation_key)"),
                    QStringLiteral("CREATE UNIQUE INDEX idx_accounts_connection_remote ON "
                                   "accounts(connection_id,remote_account_id) WHERE connection_id "
                                   "IS NOT NULL AND "
                                   "remote_account_id IS NOT NULL"),
                    QStringLiteral("CREATE INDEX idx_accounts_remote_id ON "
                                   "accounts(remote_account_id,account_id)"),
                    QStringLiteral("CREATE INDEX idx_mail_transfer_operations_recoverable ON "
                                   "mail_transfer_operations(status,created_at)"),
                    QStringLiteral("CREATE INDEX idx_mail_transfer_items_phase ON "
                                   "mail_transfer_items(operation_id,phase,ordinal)"),
                    QStringLiteral(
                        "CREATE INDEX idx_mail_vault_pins_hash ON mail_vault_pins(content_hash)"),
                    QStringLiteral("CREATE INDEX idx_mail_transfer_history_recreations_phase ON "
                                   "mail_transfer_history_recreations(phase,updated_at)"),
                    QStringLiteral(
                        "CREATE UNIQUE INDEX idx_mail_transfer_history_redos_operation ON "
                        "mail_transfer_history_redos(transfer_operation_id)"),
                    QStringLiteral("CREATE INDEX idx_mail_export_operations_recoverable ON "
                                   "mail_export_operations(status,created_at)"),
                    QStringLiteral("CREATE INDEX idx_mail_export_items_next ON "
                                   "mail_export_items(operation_id,phase,ordinal)"),
                    QStringLiteral("CREATE INDEX idx_mail_import_operations_recoverable ON "
                                   "mail_import_operations(status,created_at)"),
                    QStringLiteral("CREATE INDEX idx_mail_import_items_next ON "
                                   "mail_import_items(operation_id,phase,ordinal)"),
                    QStringLiteral(
                        "CREATE INDEX idx_mail_notification_event_outbox_pending ON "
                        "mail_notification_event_outbox(account_id,mailbox_id,created_at)"),
                    QStringLiteral("CREATE INDEX idx_calendar_pending_invitations_discovered ON "
                                   "calendar_pending_invitations(discovered_at,account_id,event_id,"
                                   "recurrence_id)"),
                    QStringLiteral("CREATE INDEX idx_calendar_pushed_alerts_owner ON "
                                   "calendar_pushed_alerts(owner_account_id)"),
                    QStringLiteral("CREATE INDEX idx_sieve_scripts_name ON sieve_scripts "
                                   "(account_id,name COLLATE "
                                   "NOCASE)"),
                    QStringLiteral(
                        "CREATE INDEX idx_submissions_email ON submissions (account_id,email_id)"),
                    QStringLiteral(
                        "CREATE VIEW mutation_journal_retireable_terminal AS SELECT m.mutation_id "
                        "FROM "
                        "mutation_journal m WHERE m.status IN ('accepted','rejected') AND NOT "
                        "EXISTS(SELECT 1 FROM mutation_journal a WHERE a.account_id=m.account_id "
                        "AND "
                        "a.data_type=m.data_type AND a.object_id=m.object_id AND a.status IN "
                        "('pending','in_flight','unknown')) AND (m.operation_group_id IS NULL OR "
                        "NOT "
                        "EXISTS(SELECT 1 FROM mutation_journal g WHERE "
                        "g.operation_group_id=m.operation_group_id AND g.status IN "
                        "('pending','in_flight','unknown'))) AND (m.operation_group_id IS NULL OR "
                        "(NOT "
                        "EXISTS(SELECT 1 FROM operation_history h WHERE "
                        "h.operation_group_id=m.operation_group_id AND h.status IN "
                        "('preparing','executing_forward','executing_undo','executing_redo','"
                        "blocked_unknown','blocked_partial'))"
                        " AND NOT EXISTS(SELECT 1 FROM background_jobs j WHERE "
                        "j.job_id=m.operation_group_id AND j.status IN "
                        "('queued','running','paused','waiting_for_space','waiting_for_network','"
                        "waiting_for_auth'))"
                        " AND NOT EXISTS(SELECT 1 FROM mail_transfer_operations t WHERE "
                        "(t.operation_group_id=m.operation_group_id OR "
                        "t.operation_id=m.operation_group_id) AND t.status IN "
                        "('preparing','running','waiting_for_network','waiting_for_auth','waiting_"
                        "for_space','blocked_unknown','partial'))))"),
                    QStringLiteral(
                        "CREATE TRIGGER operation_history_release_mail_vault_pins AFTER DELETE ON "
                        "operation_history BEGIN DELETE FROM mail_vault_pins WHERE "
                        "owner_kind='history_entry' AND owner_id=OLD.entry_id; END"),
                    QStringLiteral("CREATE TRIGGER mutation_journal_release_history_owner AFTER "
                                   "UPDATE OF status ON "
                                   "operation_history WHEN OLD.status IN "
                                   "('preparing','executing_forward','executing_undo','executing_"
                                   "redo','blocked_unknown','blocked_partial')"
                                   " AND NEW.status NOT IN "
                                   "('preparing','executing_forward','executing_undo','executing_"
                                   "redo','blocked_unknown','blocked_partial')"
                                   " BEGIN DELETE FROM mutation_journal WHERE mutation_id IN "
                                   "(SELECT mutation_id "
                                   "FROM mutation_journal_retireable_terminal); END"),
                    QStringLiteral(
                        "CREATE TRIGGER mutation_journal_release_history_delete AFTER DELETE ON "
                        "operation_history BEGIN DELETE FROM mutation_journal WHERE mutation_id IN "
                        "(SELECT mutation_id FROM mutation_journal_retireable_terminal); END"),
                    QStringLiteral(
                        "CREATE TRIGGER mutation_journal_release_job_owner AFTER UPDATE OF status "
                        "ON "
                        "background_jobs WHEN OLD.status NOT IN ('failed','complete') AND "
                        "NEW.status IN "
                        "('failed','complete') BEGIN DELETE FROM mutation_journal WHERE "
                        "mutation_id IN "
                        "(SELECT mutation_id FROM mutation_journal_retireable_terminal); END"),
                    QStringLiteral(
                        "CREATE TRIGGER mutation_journal_release_job_delete AFTER DELETE ON "
                        "background_jobs BEGIN DELETE FROM mutation_journal WHERE mutation_id IN "
                        "(SELECT "
                        "mutation_id FROM mutation_journal_retireable_terminal); END"),
                    QStringLiteral("CREATE TRIGGER mutation_journal_release_transfer_owner AFTER "
                                   "UPDATE OF status ON"
                                   " mail_transfer_operations WHEN OLD.status NOT IN "
                                   "('failed','cancelled','complete') AND NEW.status IN "
                                   "('failed','cancelled','complete') BEGIN DELETE FROM "
                                   "mutation_journal WHERE "
                                   "mutation_id IN (SELECT mutation_id FROM "
                                   "mutation_journal_retireable_terminal); "
                                   "END"),
                    QStringLiteral(
                        "CREATE TRIGGER mutation_journal_release_transfer_delete AFTER DELETE ON "
                        "mail_transfer_operations BEGIN DELETE FROM mutation_journal WHERE "
                        "mutation_id IN"
                        " (SELECT mutation_id FROM mutation_journal_retireable_terminal); END"),
                    QStringLiteral("CREATE TRIGGER mail_cache_revision_email_insert AFTER INSERT "
                                   "ON emails BEGIN "
                                   "INSERT INTO mail_cache_revisions(account_id,revision) "
                                   "VALUES(NEW.account_id,1) "
                                   "ON CONFLICT(account_id) DO UPDATE SET "
                                   "revision=revision+1,updated_at=CURRENT_TIMESTAMP; END"),
                    QStringLiteral("CREATE TRIGGER mail_cache_revision_email_update AFTER UPDATE "
                                   "ON emails BEGIN "
                                   "INSERT INTO mail_cache_revisions(account_id,revision) "
                                   "VALUES(NEW.account_id,1) "
                                   "ON CONFLICT(account_id) DO UPDATE SET "
                                   "revision=revision+1,updated_at=CURRENT_TIMESTAMP; END"),
                    QStringLiteral(
                        "CREATE TRIGGER mail_cache_revision_mailbox_window_insert AFTER INSERT ON "
                        "mailbox_query_windows BEGIN INSERT INTO "
                        "mail_cache_revisions(account_id,revision) VALUES(NEW.account_id,1) ON "
                        "CONFLICT(account_id) DO UPDATE SET "
                        "revision=revision+1,updated_at=CURRENT_TIMESTAMP; END"),
                    QStringLiteral(
                        "CREATE TRIGGER mail_cache_revision_mailbox_window_update AFTER UPDATE ON "
                        "mailbox_query_windows BEGIN INSERT INTO "
                        "mail_cache_revisions(account_id,revision) VALUES(NEW.account_id,1) ON "
                        "CONFLICT(account_id) DO UPDATE SET "
                        "revision=revision+1,updated_at=CURRENT_TIMESTAMP; END"),
                    QStringLiteral(
                        "CREATE TRIGGER mail_cache_revision_search_window_insert AFTER INSERT ON "
                        "search_windows BEGIN INSERT INTO "
                        "mail_cache_revisions(account_id,revision) "
                        "VALUES(NEW.account_id,1) ON CONFLICT(account_id) DO UPDATE SET "
                        "revision=revision+1,updated_at=CURRENT_TIMESTAMP; END"),
                    QStringLiteral(
                        "CREATE TRIGGER mail_cache_revision_search_window_update AFTER UPDATE ON "
                        "search_windows BEGIN INSERT INTO "
                        "mail_cache_revisions(account_id,revision) "
                        "VALUES(NEW.account_id,1) ON CONFLICT(account_id) DO UPDATE SET "
                        "revision=revision+1,updated_at=CURRENT_TIMESTAMP; END"),
                    QStringLiteral(
                        "CREATE TRIGGER mail_cache_revision_email_delete AFTER DELETE ON emails "
                        "WHEN "
                        "EXISTS(SELECT 1 FROM accounts WHERE account_id=OLD.account_id) BEGIN "
                        "INSERT INTO"
                        " mail_cache_revisions(account_id,revision) VALUES(OLD.account_id,1) ON "
                        "CONFLICT(account_id) DO UPDATE SET "
                        "revision=revision+1,updated_at=CURRENT_TIMESTAMP; END"),
                    QStringLiteral(
                        "CREATE TRIGGER mail_cache_revision_mailbox_window_delete AFTER DELETE ON "
                        "mailbox_query_windows WHEN EXISTS(SELECT 1 FROM accounts WHERE "
                        "account_id=OLD.account_id) BEGIN INSERT INTO "
                        "mail_cache_revisions(account_id,revision) VALUES(OLD.account_id,1) ON "
                        "CONFLICT(account_id) DO UPDATE SET "
                        "revision=revision+1,updated_at=CURRENT_TIMESTAMP; END"),
                    QStringLiteral(
                        "CREATE TRIGGER mail_cache_revision_search_window_delete AFTER DELETE ON "
                        "search_windows WHEN EXISTS(SELECT 1 FROM accounts WHERE "
                        "account_id=OLD.account_id) BEGIN INSERT INTO "
                        "mail_cache_revisions(account_id,revision) VALUES(OLD.account_id,1) ON "
                        "CONFLICT(account_id) DO UPDATE SET "
                        "revision=revision+1,updated_at=CURRENT_TIMESTAMP; END"),
                    QStringLiteral("INSERT INTO local_data_migrations(migration_key,status) "
                                   "VALUES('raw_message_sources_to_vault','pending')"),
                    QStringLiteral(
                        "INSERT INTO operation_history_sequence(singleton,next_value) VALUES(1,1)"),
                    QStringLiteral(
                        "INSERT INTO mutation_journal_sequence(singleton,next_value) VALUES(1,1)"),
                },
        };
    }
} // namespace javelin::jmap::cache::migrations
