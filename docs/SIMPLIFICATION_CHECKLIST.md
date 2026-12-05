# Simplification Checklist

Working checklist for the `simplify/radical-cuts` branch. The goal is to cut complexity and total
line count by removing hand-written repetition, not by removing functionality. Delete this file
when the work is finished.

Baseline (2026-12-06): ~202k lines of production C++, ~89k lines of tests, a 2,644-line top-level
`CMakeLists.txt`, and ~8.5k lines of docs. Savings are estimates until an item is done.

Out of scope: the daemon/GUI process split, the optimistic-consistency core, and translation.

## 1. IPC: one serializer, each command defined once (~8.1k → ~2k lines)

- [x] Generic action dispatch: one compile-time-checked route table
      (`daemon/actions/DaemonRemoteActionRoutes.cpp`) forwards each action to its service member
      and replaces the ten `daemon/actions/*Handler.cpp` switch files; the routing-only
      `ActionDomain` is gone. Net ≈ −900 lines.
- [x] Generic client proxy: checked, nothing to cut. `client/RemoteApplicationPorts.cpp` already
      forwards through one generic `call<Action>`; what remains is the virtual override for each
      port method, which C++ cannot generate.
- [x] One serializer: the generic codec moved to `protocol/WireCodec.h` and now encodes every
      message after the handshake; the handshake, protocol errors, and activation header/reply keep
      a frozen byte layout (pinned by a test) so mismatched builds still get a typed
      incompatibility. The field-by-field reader/writer and the unused `estimatedEncodedSize` are
      gone; the protocol version is 6.0 in one place. Net ≈ −1,900 lines.
- [x] Exact build identity: each build is identified by its version plus `git describe --dirty`;
      a starting GUI replaces a daemon from another build, a reconnecting one reports it. The
      hand-bumped protocol version (a fixed layout marker keeps its slot in the frozen HELLO), the
      per-action schema versions, and the reserved action slot are gone. Aggregates keep their
      self-describing field names as a check for development builds that share a revision.

## 2. JMAP method layer: generic request/response templates (~3–5k lines)

- [x] Remove the `glz::meta` specializations that only restate a struct's members (≈120 across
      the method, session, push, contacts, and Sieve code); Glaze reflection produces the same
      JSON. Net ≈ −890 lines.
- [x] Mail `/set` responses: one `RawSetResponse<Created, State>` with the public `SetError`,
      `EmailSetCreated`, and `EmailSubmissionCreated` parsed directly. Net ≈ −260 lines.
- [x] Mail `/get` and `/changes`: one `RawGetResponse<Item>`; Identity and Email changes derive
      from `ChangesResponse` and parse it directly.
- [ ] Calendar `/set`: needs a Glaze reader for `CalendarSetErrorType` with an unknown fallback
      before it can share the template; small gain.
- [ ] Request mirrors (`Raw*SetRequest` and friends) omit empty maps, while the public requests
      would send `{}`; serializing the public types directly changes wire JSON, so leave them
      unless the wire change is accepted.

## 3. One mutation journal and generic object undo (~4.6k → ~1.5k, plus ~1.5–2k in undo)

- [x] One journal codec: `jmap/sync/TypedMutationRecord.h` converts typed records to and from the
      shared journal row, lists, and bulk-transitions them; each domain gives only its data type,
      mutation kind, and a Glaze field list. Stored payload keys are unchanged (pinned by a test).
      Net ≈ −780 lines.
- [x] Ported Identity, Sieve, ContactCard, AddressBook, and CalendarEvent.
- [ ] Mailbox journal: its hand-written QJson payload stores numbers as quoted strings and
      `domain::Mailbox` already has a JMAP-shaped Glaze meta, so porting it changes the stored
      format of pending mutations. Do it together with item 6 (migration baseline). Draft and
      Email already use Glaze with mixed-kind payloads and gain little.
- [x] Shared history result helpers (`historyConflict`, `historyFailure`, `historySuccess`).
      Net ≈ −160 lines.
- [x] Generic object history executor: evaluated and rejected. The five executors share a loop
      shape, but their matching, normalization, and request building differ (contact UID matching,
      address-book membership remapping, Sieve activation, calendar parsing); a generic version
      would be a set of hooks no shorter than the code it replaces.

## 4. One durable mail-job pipeline for transfer, import, and export (~4–6k lines)

- [ ] Shared job/item tables and runner: source (account selection or files) → raw RFC 5322 in
      the vault → sink (account mailbox or files).
- [ ] Express cross-account transfer as export-to-vault, import-to-account, and optional source
      removal, keeping deduplication and partial-failure undo semantics.

## 5. `WorkScheduler` owns network and authentication waits (~0.5–1k lines)

- [ ] `WorkScheduler` requeues `WaitingForNetwork` / `WaitingForAuth` jobs itself; services only
      declare what a job waits for, instead of each listening for reachability and auth signals.

## 6. Collapse the database migrations into one baseline (~2.4k lines)

- [ ] One current schema at the shipped version; anything older is rebuilt as a cache.
- [ ] Trim migration-chain tests accordingly.

## 7. CMake (~1.5–2k lines)

- [ ] Each library takes its sources from its own directories. Blocked on layout: `src/app`,
      `src/app/messages`, `src/app/runtime`, `src/client`, `jmap/api`, and `jmap/calendar` each
      feed more than one target, so globbing needs file moves or per-target exception lists.
- [x] Remove the hand-maintained `JAVELIN_FORMAT_FILES` list: nothing had read it since the
      format targets switched to a glob. Net −832 lines.
- [ ] Replace the multiple-owner guard with directory-level boundary checks.

## 8. Fewer pass-through service layers (judgement call)

- [ ] Evaluate merging the thin per-domain Client/Engine headers into one service object per
      domain, and splitting `MailApplicationService.cpp` by class.

## 9. Docs and developer tooling

- [ ] Remove implementation plans for shipped features: needs your call. The import, export,
      transfer, thread-materialization, and signature documents each state they are kept as the
      design record for invariants and failure policy; the roadmap and developer-options design
      are still live.
- [ ] Remove invariants that ARCHITECTURE.md duplicates from subsystem documents.
- [ ] Decide whether `UndoRedoAutonomousSuite` and `app/developer` still earn their keep.
