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
- [x] Request validation keeps the checks that guard stored or acted-on values and drops the
      per-string and per-list size caps, which the frame limit already covers and which rejected
      more than 256 trusted senders or favourites. Net ≈ −310 lines.

## 2. JMAP method layer: generic request/response templates (~3–5k lines)

- [x] Remove the `glz::meta` specializations that only restate a struct's members (≈120 across
      the method, session, push, contacts, and Sieve code); Glaze reflection produces the same
      JSON. Net ≈ −890 lines.
- [x] Mail `/set` responses: one `RawSetResponse<Created, State>` with the public `SetError`,
      `EmailSetCreated`, and `EmailSubmissionCreated` parsed directly. Net ≈ −260 lines.
- [x] Mail `/get` and `/changes`: one `RawGetResponse<Item>`; Identity and Email changes derive
      from `ChangesResponse` and parse it directly.
- [x] Calendar `/set`: evaluated and left alone. Sharing the mail template means moving it into a
      header and adding an enum reader with an unknown fallback, to save about 30 lines.
- [x] Request mirrors: the mail and contact /set, /copy, and import requests serialize their
      public types. `OmitEmptySetArguments` omits an empty `create`, `update`, `destroy`, or
      `onSuccessUpdateEmail` (RFC 8620 §3.5: null is their default) and writes every other
      argument; calendar requests, which still convert events and build patches, use the same
      rule. Contact /set no longer sends empty maps, Email/set no longer sends `"update":{}`, and
      Mailbox/set always states `onDestroyRemoveEmails`. Net ≈ −390 lines. Checked live against
      Stalwart with throwaway objects.
- [x] Remaining mirrors: the mail get, changes, query, and queryChanges requests, the query and
      Email content responses, calendar participant identities, rights, query responses, and
      result references, the cached session capabilities, blob upload responses, and method
      errors use their public types (wire and stored JSON unchanged). The mirrors that still
      convert dates, time zones, enums, nullable maps, or preserved JSON stay. Net ≈ −580 lines.
- [x] Response traits: a call handle carries its method name, and each response type names its
      parser in one line instead of a `MethodResponseTraits` block. Net ≈ −180 lines.

## 3. One mutation journal and generic object undo (~4.6k → ~1.5k, plus ~1.5–2k in undo)

- [x] One journal codec: `jmap/sync/TypedMutationRecord.h` converts typed records to and from the
      shared journal row, lists, and bulk-transitions them; each domain gives only its data type,
      mutation kind, and a Glaze field list. Stored payload keys are unchanged (pinned by a test).
      Net ≈ −780 lines.
- [x] Ported Identity, Sieve, ContactCard, AddressBook, and CalendarEvent.
- [x] Mailbox journal ported to the typed codec; migration 83 rewrites stored quoted numbers.
      Net ≈ −110 lines. Draft and Email already use Glaze with mixed-kind payloads.
- [x] Shared history result helpers (`historyConflict`, `historyFailure`, `historySuccess`).
      Net ≈ −160 lines.
- [x] Generic object history executor: evaluated and rejected. The five executors share a loop
      shape, but their matching, normalization, and request building differ (contact UID matching,
      address-book membership remapping, Sieve activation, calendar parsing); a generic version
      would be a set of hooks no shorter than the code it replaces.

## 4. One durable mail-job pipeline for transfer, import, and export

- [x] Evaluated and rejected. The item tables share almost nothing: transfer tracks source and
      destination Email state and undo recreation, export tracks file and mbox offsets, import
      tracks file offsets, upload, and creation phases. One table would trade typed,
      CHECK-constrained columns for a generic payload. Transfer cannot be export-to-vault plus
      import either: same-session transfer uses `Email/copy`, and Move cleanup and Undo have
      no import equivalent. The duplicated operation runner (pump, job sync, tracking) is about
      40 lines per service; extracting it would save about 60.

## 5. `WorkScheduler` owns network and authentication waits

- [x] The scheduler requeues jobs waiting for the network or sign-in when it returns; import,
      export, transfer, and tag deletion only pump queued jobs. Net ≈ −90 lines.

## 6. Collapse the database migrations into one baseline (~2.4k lines)

- [x] One baseline schema at version 82 (verified identical to the full chain and to a live
      cache); an older cache is discarded and rebuilt under a new instance identity.
- [x] Migration-chain tests removed. Net ≈ −2.1k lines.

## 7. CMake (~1.5–2k lines)

- [x] Each library takes its sources from its own directories. No file moves were needed: the
      small shared targets claim their files by name first, then the broad targets take the rest
      of their directories. Compiled and moc ownership is identical to the hand lists.
- [x] Remove the hand-maintained `JAVELIN_FORMAT_FILES` list: nothing had read it since the
      format targets switched to a glob. Net −832 lines.
- [x] Replace the multiple-owner guard with directory-level boundary checks. A second claim on a
      file now fails in the claim itself; the GUI checks collapse into one pattern list. A generic
      "includes must come from linked targets" rule was tried and rejected: header-only types
      legitimately cross target lines about 140 times. Net −967 lines with the item above.

## 8. Fewer pass-through service layers (judgement call)

- [x] Daemon-side command forwarders removed. Remote actions route straight to the application
      services; an asynchronous action may now name a member that completes without suspending,
      and `ForwardUserCommand` supplies the user undo origin. Mail, Compose, Calendar, Sieve,
      message content, Undo, and Account command services are gone; the calendar batch commands
      share one helper. The ports remain for the GUI side. Net ≈ −830 lines.
- [x] Per-domain protocol client, sync engine, and mutation engine headers: kept. Together they are
      about 500 lines of declarations over focused, separately tested classes; one object per
      domain would be a 5k-line class with the same code.
- [ ] Splitting `MailApplicationService.cpp` by class moves code without removing any; not done.

## 9. Docs and developer tooling

- [x] Removed the implementation plans for shipped features (transfer, export, import, thread
      materialization, signatures). Their acceptance invariants now live in `MAIL_JOBS.md` and a
      short signatures section of `ARCHITECTURE.md`. Net ≈ −3.8k lines.
- [x] Trimmed the design-era parts of `DAEMON_GUI_ARCHITECTURE.md` that `ARCHITECTURE.md` or the
      document's own invariants already state (target sketch, subsystem contract list, undecided
      choices). The roadmap, calendar plan, developer-options design, and UX checklist still carry
      open work and stay.
- [x] `UndoRedoAutonomousSuite` and `app/developer` stay: the suite is the only live-server
      Undo/Redo coverage, and `app/developer` backs the Developer Options dialog.
