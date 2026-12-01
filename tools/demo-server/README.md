# Demo server

A disposable JMAP server full of fictional mail, contacts, calendars and a Sieve script, for taking
screenshots of Javelin. It is a development aid only: nothing here is built into or shipped with
Javelin.

The JMAP protocol is served by an unmodified [Stalwart](https://stalw.art) binary. The
`demo_server.py` script (Python 3.11+, standard library only) provisions that server, fills it
with the data in `seed_data.py`, and runs it on a loopback port over plain HTTP.

## Running

```sh
tools/demo-server/demo_server.py --stalwart /path/to/stalwart
```

The Stalwart binary can also be given with `JAVELIN_DEMO_STALWART`, or found as `stalwart` on
`PATH`. Stalwart 1.x is required; when building from source, `cargo build --release` produces
`target/release/stalwart`.

The first run builds the demonstration profile, which takes a few seconds. Then the script prints
the account details and keeps the server running until Ctrl+C:

```text
  Email address : alex@example.com
  Session URL   : http://127.0.0.1:18080/jmap/session
  Access token  : API_…
```

## Signing in Javelin

To keep screenshots free of your real accounts, run Javelin in a profile of its own:

```sh
tools/demo-server/run_javelin.sh
```

It starts a development build (default `out/build/debug`) with separate settings, mail cache and
runtime socket, kept in `$XDG_STATE_HOME/javelin-demo-server/javelin-profile`. Pass a build
directory as an argument to use another build. It copies your desktop theme settings (colour scheme,
fonts, icons and widget style) into the profile at each start, so Javelin looks the way it does in
your normal session.

In the setup wizard, use the printed email address. Automatic discovery fails for the reserved
`example.com` domain, so continue to manual sign-in. Enter the session URL and access token, tick
**Allow unencrypted HTTP**, and accept the warning. The demo server has no TLS certificate. The
token stays the same across runs, so Javelin stays signed in until you run with `--rebuild`.

The access token is stored in your KWallet like any other account, in a separate entry for the
demo account. Remove the account in Javelin's preferences to delete that entry.

## Changes are discarded

Each run starts from a fresh copy of the pristine profile, and the copy is deleted when the server
stops. Anything done during a session (moving, deleting, sending, editing contacts or events) is
real while the server runs, so the UI behaves normally. The next run starts from the original data
again. Use `--keep-changes` to leave the modified copy on disk for inspection.

Javelin's cache in the demo profile still remembers the previous session. If it shows changes
that the restarted server no longer has, remove the account in Javelin's preferences, then start
again with a fresh profile and sign in again:

```sh
tools/demo-server/run_javelin.sh --reset
```

## Options

| Option | Purpose |
| --- | --- |
| `--port N` | Loopback port (default 18080). The profile is tied to its port; a different port rebuilds it. |
| `--rebuild` | Build a new profile: fresh dates relative to now, and a new access token. |
| `--time-zone ZONE` | IANA time zone for calendar events when building (default: the system's). |
| `--state-dir DIR` | Where profiles live (default `$XDG_STATE_HOME/javelin-demo-server`). |
| `--keep-changes` | Keep the modified live copy after stopping. |

Message and event times are offsets from the moment the profile is built. Run with `--rebuild`
before a screenshot session so that "today" in the data is today.

## How it works

1. **Recovery-mode boot.** Stalwart starts with a fresh RocksDB data store and a random recovery
   administrator. Through Stalwart's management JMAP API (`urn:stalwart:jmap`), the script creates
   a single plain-HTTP listener bound to `127.0.0.1:<port>`, the `example.com` domain, and the
   demo user with a random password. No SMTP, IMAP or TLS listener is ever configured.
2. **Normal boot.** The demo user mints an API key for itself, and the script seeds the account
   with ordinary JMAP calls: `Email/import`, `ContactCard/set`, `CalendarEvent/set` and
   `SieveScript/set`.
3. The finished data store, with a `manifest.json` holding the token, becomes the pristine profile.
   Each run copies it to a live directory and starts Stalwart there.

`STALWART_PUBLIC_URL` is set to the loopback URL, so the session object advertises `http://` API
endpoints and a `ws://` WebSocket endpoint. Those work only with the per-account unencrypted
transport option.

## Data

The mailbox holds plain-text conversations with attachments, and HTML mail: receipts, a bank
statement, a CI report, an airline itinerary and a bookshop newsletter, the last two with inline
`cid:` images. Those images are drawn by `seed_data.py` itself.

All people and organisations are invented. Addresses use only the reserved `example.com`,
`example.org` and `example.net` domains, so screenshots never show a real mailbox. To change the
data, edit `seed_data.py` and run with `--rebuild`.
