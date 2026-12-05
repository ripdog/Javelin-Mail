# Mail jobs: transfer, export, and import

Cross-account Move/Copy, export to `.eml`/mboxrd files, and import from `.eml`/mbox files are
durable daemon jobs. The daemon owns enumeration, raw-message materialization, upload, mutation, and
filesystem access; the GUI collects the request and presents progress and outcomes. Account identity
is connection-qualified everywhere: a JMAP account id is never assumed unique across configured
connections. Source and tests are authoritative where they differ from this summary.

## Shared rules

- Every job fixes its scope durably before long-running work, so later server changes do not silently
  change what it covers. Mailbox and account scopes come from authoritative uncollapsed membership,
  never from visible or collapsed query windows; whole-Thread selections never narrow to a
  representative or cached subset.
- Messages move as raw RFC 5322 bytes. A message is never reconstructed from rendered or body-part
  data, bulk paths never hold whole messages or mailbox files in memory, and uploads stream from
  MailVault files within the negotiated upload limit. Sources already in MailVault are reused.
- Per-message outcomes are durable and survive restart; a partial job is never reported complete.
  Restart resumes from durable boundaries without duplicating output or server objects.
- An ambiguous server creation is recorded as unknown and is never blindly retried.
- A destination `alreadyExists` gives the existing Email the requested mailbox placement without
  overwriting its unrelated mutable state.
- Jobs write only their own journals; cache state changes only through synchronization transactions.
- Complete-offline mail is processed without network; online-only mail downloads raw source on
  demand. A job never changes offline preferences as a side effect.

## Transfer

- Same-account Move/Copy stays a mailbox-membership mutation and never round-trips MIME.
- A rejected destination creation leaves the source unchanged. A Move never begins source cleanup
  until the destination exists durably, and a confirmed destination is never deleted to compensate
  for failed or unknown cleanup.
- Source cleanup never leaves an Email without a mailbox; it destroys the Email when the final
  membership is the one being moved.
- Undo can recreate a source Email destroyed by Move from MailVault without relying on the old server
  retaining its blob.
- Context menus, toolbar menus, and drag and drop share the same destination and transfer semantics.

## Export

- `.eml` output is the authoritative raw bytes, unnormalized. mbox output is mboxrd with incremental
  `From_` escaping.
- An Email in several mailboxes appears in each exported mailbox; distinct Email objects are never
  merged because their content matches. Account export covers every readable mailbox regardless of
  hidden or unsubscribed state.
- A crash never publishes a partial file as complete, and export never overwrites or deletes unrelated
  files in the chosen destination. Filenames and mailbox paths are deterministic, path-safe, bounded,
  and collision-safe.

## Import

- Content reaches the server unchanged apart from removing mbox framing; `.eml` uploads are
  byte-identical to the file.
- mbox-derived messages keep their received time; `.eml` follows the server's Received-header rule.
- Restart, ambiguity, and retry never duplicate a message because of an uncertain earlier dispatch.
- Folder trees are recreated collision-safely with rights checks, and a failure is contained to its
  subtree.
