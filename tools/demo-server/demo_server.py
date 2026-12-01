#!/usr/bin/env python3
"""Run a disposable Stalwart JMAP server filled with fictional demonstration data.

The server speaks plain HTTP on a loopback port. The first run builds a pristine profile (a
Stalwart data store with one account, mail, contacts, calendars and a Sieve script). Every run
starts from a fresh copy of that profile, so changes made while taking screenshots are discarded
when the server stops and the next run looks exactly the same.

Only the Python standard library is used. JMAP itself is served by Stalwart; this script only
provisions it and fills it with data.
"""

from __future__ import annotations

import argparse
import base64
import email.policy
import email.utils
import json
import os
import secrets
import shutil
import signal
import socket
import subprocess
import sys
import time
import urllib.error
import urllib.parse
import urllib.request
import uuid
from datetime import datetime, timedelta, timezone
from email.message import EmailMessage
from pathlib import Path
from zoneinfo import ZoneInfo, ZoneInfoNotFoundError

import seed_data as seed

DEFAULT_PORT = 18080
ADMIN_USER = "admin"
MANIFEST_NAME = "manifest.json"
MANIFEST_VERSION = 1
CORE = "urn:ietf:params:jmap:core"
MAIL = "urn:ietf:params:jmap:mail"
SUBMISSION = "urn:ietf:params:jmap:submission"
CONTACTS = "urn:ietf:params:jmap:contacts"
CALENDARS = "urn:ietf:params:jmap:calendars"
SIEVE = "urn:ietf:params:jmap:sieve"
STALWART_MANAGEMENT = "urn:stalwart:jmap"


class HarnessError(RuntimeError):
    pass


def log(message: str) -> None:
    print(f"[demo-server] {message}", file=sys.stderr, flush=True)


# --------------------------------------------------------------------------------------------
# JMAP client


class JmapClient:
    def __init__(self, base_url: str, authorization: str):
        self.base_url = base_url.rstrip("/")
        self.authorization = authorization
        self.session = self._request("GET", f"{self.base_url}/jmap/session")
        # Recovery mode advertises relative URLs.
        self.api_url = urllib.parse.urljoin(self.base_url, self.session["apiUrl"])
        self.upload_url = urllib.parse.urljoin(self.base_url, self.session["uploadUrl"])

    @staticmethod
    def basic(base_url: str, user: str, password: str) -> "JmapClient":
        token = base64.b64encode(f"{user}:{password}".encode()).decode()
        return JmapClient(base_url, f"Basic {token}")

    @staticmethod
    def bearer(base_url: str, token: str) -> "JmapClient":
        return JmapClient(base_url, f"Bearer {token}")

    def primary_account(self, capability: str = MAIL) -> str:
        return self.session["primaryAccounts"][capability]

    def _request(self, method: str, url: str, body: bytes | None = None,
                 content_type: str = "application/json") -> dict:
        request = urllib.request.Request(url, data=body, method=method)
        request.add_header("Authorization", self.authorization)
        request.add_header("Accept", "application/json")
        if body is not None:
            request.add_header("Content-Type", content_type)
        try:
            with urllib.request.urlopen(request, timeout=60) as response:
                return json.load(response)
        except urllib.error.HTTPError as error:
            detail = error.read().decode(errors="replace")
            raise HarnessError(f"{method} {url} failed with HTTP {error.code}: {detail}") from error

    def call(self, using: list[str], method: str, arguments: dict) -> dict:
        body = json.dumps({"using": [CORE, *using], "methodCalls": [[method, arguments, "0"]]})
        response = self._request("POST", self.api_url, body.encode())
        name, result, _ = response["methodResponses"][0]
        if name == "error":
            raise HarnessError(f"{method} failed: {json.dumps(result)}")
        return result

    def set(self, using: list[str], method: str, arguments: dict) -> dict:
        """Calls a /set method and fails on any per-object error."""
        result = self.call(using, method, arguments)
        for key in ("notCreated", "notUpdated", "notDestroyed"):
            if result.get(key):
                raise HarnessError(f"{method} {key}: {json.dumps(result[key])}")
        return result

    def upload(self, account_id: str, data: bytes, content_type: str) -> str:
        url = self.upload_url.replace("{accountId}", account_id)
        return self._request("POST", url, data, content_type)["blobId"]


# --------------------------------------------------------------------------------------------
# Stalwart process management


class StalwartProcess:
    def __init__(self, binary: Path, profile: Path, port: int, log_path: Path,
                 recovery_admin_password: str | None = None):
        self.port = port
        self.base_url = f"http://127.0.0.1:{port}"
        config = profile / "config.json"
        config.write_text(json.dumps({"@type": "RocksDb", "path": str(profile / "data")}))
        environment = dict(os.environ)
        environment["STALWART_PUBLIC_URL"] = self.base_url
        environment["STALWART_HOSTNAME"] = "localhost"
        if recovery_admin_password is not None:
            environment["STALWART_RECOVERY_MODE"] = "1"
            environment["STALWART_RECOVERY_MODE_PORT"] = str(port)
            environment["STALWART_RECOVERY_ADMIN"] = f"{ADMIN_USER}:{recovery_admin_password}"
        else:
            for name in ("STALWART_RECOVERY_MODE", "STALWART_RECOVERY_MODE_PORT",
                         "STALWART_RECOVERY_ADMIN"):
                environment.pop(name, None)
        ensure_port_free(port)
        self._log = log_path.open("ab")
        self.process = subprocess.Popen([str(binary), "--config", str(config)], cwd=profile,
                                        env=environment, stdout=self._log, stderr=subprocess.STDOUT,
                                        stdin=subprocess.DEVNULL, start_new_session=True)
        self._wait_until_ready(log_path)

    def _wait_until_ready(self, log_path: Path) -> None:
        deadline = time.monotonic() + 30
        while time.monotonic() < deadline:
            if self.process.poll() is not None:
                raise HarnessError(f"Stalwart exited with status {self.process.returncode}; "
                                   f"see {log_path}")
            try:
                urllib.request.urlopen(f"{self.base_url}/jmap/session", timeout=2).close()
                return
            except urllib.error.HTTPError:
                return  # Any HTTP answer (normally 401) means the listener is up.
            except OSError:
                time.sleep(0.2)
        self.stop()
        raise HarnessError(f"Stalwart did not start listening on port {self.port}; see {log_path}")

    def wait(self) -> int:
        return self.process.wait()

    def stop(self) -> None:
        if self.process.poll() is None:
            self.process.send_signal(signal.SIGTERM)
            try:
                self.process.wait(timeout=20)
            except subprocess.TimeoutExpired:
                self.process.kill()
                self.process.wait()
        self._log.close()


def ensure_port_free(port: int) -> None:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as probe:
        # Connections left in TIME_WAIT by a server that just stopped must not count as in use.
        probe.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        try:
            probe.bind(("127.0.0.1", port))
        except OSError as error:
            raise HarnessError(f"Port {port} is already in use; choose another with --port") from error


# --------------------------------------------------------------------------------------------
# Provisioning


def provision_server(binary: Path, profile: Path, port: int, log_path: Path,
                     time_zone: str) -> dict:
    """Creates the listener, domain and demo account, and mints an API key for it."""
    admin_password = secrets.token_urlsafe(24)
    user_password = secrets.token_urlsafe(24)

    log("configuring the server in recovery mode")
    server = StalwartProcess(binary, profile, port, log_path, recovery_admin_password=admin_password)
    try:
        admin = JmapClient.basic(server.base_url, ADMIN_USER, admin_password)
        management = [STALWART_MANAGEMENT]
        # Only a plain-HTTP loopback listener: nothing else (SMTP, IMAP, TLS) is opened.
        admin.set(management, "x:NetworkListener/set", {"create": {"http": {
            "name": "http", "bind": {f"127.0.0.1:{port}": True}, "protocol": "http",
            "useTls": False, "implicitTls": False}}})
        domain = admin.set(management, "x:Domain/set",
                           {"create": {"domain": {"name": seed.OWNER_DOMAIN}}})
        domain_id = domain["created"]["domain"]["id"]
        admin.set(management, "x:Account/set", {"create": {"user": {
            "@type": "User", "name": seed.OWNER_LOCAL_PART, "domainId": domain_id,
            "description": seed.OWNER_NAME,
            "credentials": {"0": {"@type": "Password", "secret": user_password}}}}})
    finally:
        server.stop()

    log("minting an API key for the demo account")
    server = StalwartProcess(binary, profile, port, log_path)
    try:
        user = JmapClient.basic(server.base_url, seed.OWNER_ADDRESS, user_password)
        created = user.set([STALWART_MANAGEMENT], "x:ApiKey/set", {
            "accountId": user.primary_account(),
            "create": {"key": {"description": "Javelin demo"}}})
        token = created["created"]["key"]["secret"]
        client = JmapClient.bearer(server.base_url, token)
        seed_account(client, time_zone)
    finally:
        server.stop()
    return {"version": MANIFEST_VERSION, "port": port, "email": seed.OWNER_ADDRESS,
            "token": token, "sessionUrl": f"http://127.0.0.1:{port}/jmap/session",
            "timeZone": time_zone, "builtAt": datetime.now(timezone.utc).isoformat(timespec="seconds")}


def seed_account(client: JmapClient, time_zone: str) -> None:
    account_id = client.primary_account()
    now = datetime.now(timezone.utc).replace(microsecond=0)
    log("creating mailboxes")
    mailboxes = seed_mailboxes(client, account_id)
    log("updating the sending identity")
    seed_identity(client, account_id)
    log("importing messages")
    seed_messages(client, account_id, mailboxes, now)
    log("creating contacts")
    seed_contacts(client, account_id)
    log("creating calendar events")
    seed_calendars(client, account_id, time_zone)
    log("installing a Sieve script")
    seed_sieve(client, account_id)


def seed_mailboxes(client: JmapClient, account_id: str) -> dict[str, str]:
    existing = client.call([MAIL], "Mailbox/get",
                           {"accountId": account_id, "properties": ["name", "role"]})["list"]
    by_role = {mailbox["role"]: mailbox["id"] for mailbox in existing if mailbox.get("role")}
    # Present the standard folders with their familiar names.
    renames = {"trash": "Trash", "junk": "Junk", "sent": "Sent"}
    client.set([MAIL], "Mailbox/set", {"accountId": account_id, "update": {
        by_role[role]: {"name": name} for role, name in renames.items() if role in by_role}})
    create: dict[str, dict] = {}
    if "archive" not in by_role:
        create["archive"] = {"name": "Archive", "role": "archive"}
    for key, name, parent in seed.MAILBOXES:
        create[key] = {"name": name, "parentId": f"#{parent}" if parent else None}
    created = client.set([MAIL], "Mailbox/set", {"accountId": account_id, "create": create})
    ids = {key: value["id"] for key, value in created["created"].items()}
    ids.update(by_role)
    return ids


def seed_identity(client: JmapClient, account_id: str) -> None:
    identities = client.call([MAIL, SUBMISSION], "Identity/get", {"accountId": account_id})["list"]
    signature = f"{seed.OWNER_NAME}\nJavelin Labs"
    if identities:
        client.set([MAIL, SUBMISSION], "Identity/set", {"accountId": account_id, "update": {
            identities[0]["id"]: {"name": seed.OWNER_NAME, "textSignature": signature}}})
    else:
        client.set([MAIL, SUBMISSION], "Identity/set", {"accountId": account_id, "create": {
            "me": {"name": seed.OWNER_NAME, "email": seed.OWNER_ADDRESS,
                   "textSignature": signature}}})


def mailbox_address(key: str) -> tuple[str, str]:
    if key == "me":
        return seed.OWNER_NAME, seed.OWNER_ADDRESS
    if key in seed.PEOPLE:
        person = seed.PEOPLE[key]
        return person.name, person.email
    return seed.SERVICES[key]


def format_addresses(keys: tuple[str, ...]) -> str:
    return ", ".join(email.utils.formataddr(mailbox_address(key)) for key in keys)


def build_message(thread: seed.Thread, index: int, sent_at: datetime,
                  message_ids: list[str]) -> bytes:
    message = thread.messages[index]
    mime = EmailMessage(policy=email.policy.SMTP)
    mime["From"] = email.utils.formataddr(mailbox_address(message.sender))
    mime["To"] = format_addresses(message.to)
    if message.cc:
        mime["Cc"] = format_addresses(message.cc)
    mime["Subject"] = thread.subject if index == 0 else f"Re: {thread.subject}"
    mime["Date"] = email.utils.format_datetime(sent_at)
    mime["Message-ID"] = message_ids[index]
    if index > 0:
        mime["In-Reply-To"] = message_ids[index - 1]
        mime["References"] = " ".join(message_ids[:index])
    mime.set_content(message.text)
    if message.html is not None:
        mime.add_alternative(message.html, subtype="html")
        html_part = mime.get_payload()[-1]
        for image in message.inline_images:
            # Turns the HTML part into multipart/related holding the images it refers to.
            html_part.add_related(image.content, maintype="image", subtype="png",
                                  cid=f"<{image.content_id}>", filename=image.filename)
    for attachment in message.attachments:
        main_type, sub_type = attachment.content_type.split("/", 1)
        mime.add_attachment(attachment.content, maintype=main_type, subtype=sub_type,
                            filename=attachment.filename)
    return mime.as_bytes()


def seed_messages(client: JmapClient, account_id: str, mailboxes: dict[str, str],
                  now: datetime) -> None:
    imports: dict[str, dict] = {}
    for thread_index, thread in enumerate(seed.THREADS):
        message_ids = [f"<demo-{thread_index}-{index}@{seed.OWNER_DOMAIN}>"
                       for index in range(len(thread.messages))]
        for index, message in enumerate(thread.messages):
            sent_at = now - message.age
            raw = build_message(thread, index, sent_at, message_ids)
            blob_id = client.upload(account_id, raw, "message/rfc822")
            if thread.mailbox == "drafts":
                mailbox = mailboxes["drafts"]
            elif message.sender == "me":
                mailbox = mailboxes["sent"]
            else:
                mailbox = mailboxes[thread.mailbox]
            keywords = {}
            if message.seen or message.sender == "me":
                keywords["$seen"] = True
            if message.flagged:
                keywords["$flagged"] = True
            if thread.mailbox == "drafts":
                keywords["$draft"] = True
            replied = any(later.sender == "me" for later in thread.messages[index + 1:])
            if message.sender != "me" and (message.answered or replied):
                keywords["$answered"] = True
            imports[f"m{thread_index}-{index}"] = {
                "blobId": blob_id, "mailboxIds": {mailbox: True}, "keywords": keywords,
                "receivedAt": sent_at.strftime("%Y-%m-%dT%H:%M:%SZ")}
    result = client.call([MAIL], "Email/import", {"accountId": account_id, "emails": imports})
    if result.get("notCreated"):
        raise HarnessError(f"Email/import notCreated: {json.dumps(result['notCreated'])}")


def contact_uid(key: str) -> str:
    return f"urn:uuid:{uuid.uuid5(uuid.NAMESPACE_URL, f'javelin-demo:{key}')}"


def seed_contacts(client: JmapClient, account_id: str) -> None:
    books = client.call([CONTACTS], "AddressBook/get", {"accountId": account_id})["list"]
    if books:
        book_id = books[0]["id"]
        client.set([CONTACTS], "AddressBook/set",
                   {"accountId": account_id, "update": {book_id: {"name": "Contacts"}}})
    else:
        created = client.set([CONTACTS], "AddressBook/set",
                             {"accountId": account_id, "create": {"book": {"name": "Contacts"}}})
        book_id = created["created"]["book"]["id"]
    cards: dict[str, dict] = {}
    for key, person in seed.PEOPLE.items():
        card: dict = {
            "@type": "Card", "version": "1.0", "uid": contact_uid(key), "kind": "individual",
            "addressBookIds": {book_id: True},
            "name": {"components": [{"kind": "given", "value": person.given},
                                    {"kind": "surname", "value": person.surname}],
                     "isOrdered": True},
            "emails": {"e1": {"address": person.email}},
        }
        if person.phone:
            card["phones"] = {"p1": {"number": person.phone, "features": {"mobile": True}}}
        if person.organization:
            card["organizations"] = {"o1": {"name": person.organization}}
        if person.title:
            card["titles"] = {"t1": {"name": person.title}}
        if person.city or person.country:
            components = []
            if person.city:
                components.append({"kind": "locality", "value": person.city})
            if person.country:
                components.append({"kind": "country", "value": person.country})
            card["addresses"] = {"a1": {"components": components}}
        if person.note:
            card["notes"] = {"n1": {"note": person.note}}
        cards[key] = card
    cards["book-club"] = {
        "@type": "Card", "version": "1.0", "uid": contact_uid("book-club"), "kind": "group",
        "addressBookIds": {book_id: True}, "name": {"full": "Book club"},
        "members": {contact_uid(key): True for key in ("sofia", "ruth", "amara")}}
    client.set([CONTACTS], "ContactCard/set", {"accountId": account_id, "create": cards})


def local_time_zone(requested: str | None) -> str:
    candidates = [requested, os.environ.get("TZ", "").lstrip(":") or None]
    try:
        link = os.readlink("/etc/localtime")
        candidates.append(link.split("zoneinfo/", 1)[1] if "zoneinfo/" in link else None)
    except OSError:
        pass
    for candidate in candidates:
        if not candidate:
            continue
        try:
            ZoneInfo(candidate)
            return candidate
        except (ZoneInfoNotFoundError, ValueError):
            if candidate == requested:
                raise HarnessError(f"Unknown time zone {requested!r}") from None
    return "Etc/UTC"


def seed_calendars(client: JmapClient, account_id: str, time_zone: str) -> None:
    existing = client.call([CALENDARS], "Calendar/get", {"accountId": account_id})["list"]
    calendars: dict[str, str] = {}
    create: dict[str, dict] = {}
    update: dict[str, dict] = {}
    for index, (key, name, color) in enumerate(seed.CALENDARS):
        if index < len(existing):
            calendars[key] = existing[index]["id"]
            update[existing[index]["id"]] = {"name": name, "color": color}
        else:
            create[key] = {"name": name, "color": color}
    created = client.set([CALENDARS], "Calendar/set",
                         {"accountId": account_id, "create": create, "update": update})
    calendars.update({key: value["id"] for key, value in created.get("created", {}).items()})

    zone = ZoneInfo(time_zone)
    today = datetime.now(zone).date()
    events: dict[str, dict] = {}
    for index, event in enumerate(seed.EVENTS):
        day = today + timedelta(days=event.day_offset)
        value: dict = {
            "@type": "Event", "calendarIds": {calendars[event.calendar]: True},
            "uid": f"demo-event-{index}@{seed.OWNER_DOMAIN}", "title": event.title,
            "duration": event.duration,
        }
        if event.start is None:
            value["start"] = f"{day.isoformat()}T00:00:00"
            value["showWithoutTime"] = True
        else:
            value["start"] = f"{day.isoformat()}T{event.start}:00"
            value["timeZone"] = time_zone
        if event.location:
            value["locations"] = {"l1": {"@type": "Location", "name": event.location}}
        if event.description:
            value["description"] = event.description
        if event.participants:
            participants = {"owner": {
                "@type": "Participant", "name": seed.OWNER_NAME,
                "calendarAddress": f"mailto:{seed.OWNER_ADDRESS}",
                "roles": {"owner": True, "attendee": True}, "participationStatus": "accepted"}}
            for key in event.participants:
                person = seed.PEOPLE[key]
                participants[key] = {
                    "@type": "Participant", "name": person.name,
                    "calendarAddress": f"mailto:{person.email}", "roles": {"attendee": True},
                    "participationStatus": "accepted"}
            value["participants"] = participants
        events[f"e{index}"] = value
    client.set([CALENDARS], "CalendarEvent/set",
               {"accountId": account_id, "create": events, "sendSchedulingMessages": False})


def seed_sieve(client: JmapClient, account_id: str) -> None:
    blob_id = client.upload(account_id, seed.SIEVE_SCRIPT.encode(), "application/sieve")
    client.set([SIEVE], "SieveScript/set", {
        "accountId": account_id,
        "create": {"filters": {"name": "Filters", "blobId": blob_id}},
        "onSuccessActivateScript": "#filters"})


# --------------------------------------------------------------------------------------------
# Profiles


def default_state_directory() -> Path:
    base = os.environ.get("XDG_STATE_HOME") or str(Path.home() / ".local" / "state")
    return Path(base) / "javelin-demo-server"


def resolve_stalwart(requested: str | None) -> Path:
    candidate = requested or os.environ.get("JAVELIN_DEMO_STALWART") or shutil.which("stalwart")
    if not candidate:
        raise HarnessError("Stalwart was not found; pass --stalwart PATH or set "
                           "JAVELIN_DEMO_STALWART")
    path = Path(candidate).expanduser()
    if not os.access(path, os.X_OK):
        raise HarnessError(f"{path} is not an executable Stalwart binary")
    return path


def read_manifest(pristine: Path) -> dict | None:
    try:
        manifest = json.loads((pristine / MANIFEST_NAME).read_text())
    except (OSError, ValueError):
        return None
    return manifest if manifest.get("version") == MANIFEST_VERSION else None


def build_pristine(binary: Path, state: Path, port: int, time_zone: str) -> dict:
    staging = state / "staging"
    shutil.rmtree(staging, ignore_errors=True)
    (staging / "data").mkdir(parents=True)
    manifest = provision_server(binary, staging, port, state / "build.log", time_zone)
    (staging / MANIFEST_NAME).write_text(json.dumps(manifest, indent=2) + "\n")
    (staging / MANIFEST_NAME).chmod(0o600)
    pristine = state / "pristine"
    shutil.rmtree(pristine, ignore_errors=True)
    staging.rename(pristine)
    return manifest


def run(arguments: argparse.Namespace) -> int:
    binary = resolve_stalwart(arguments.stalwart)
    state = Path(arguments.state_dir).expanduser() if arguments.state_dir else default_state_directory()
    state.mkdir(parents=True, exist_ok=True, mode=0o700)
    pristine = state / "pristine"
    manifest = None if arguments.rebuild else read_manifest(pristine)
    port = arguments.port or (manifest["port"] if manifest else DEFAULT_PORT)
    if manifest is not None and manifest["port"] != port:
        log(f"the saved profile listens on port {manifest['port']}; rebuilding for port {port}")
        manifest = None
    if manifest is None:
        log(f"building the demonstration profile in {pristine}")
        manifest = build_pristine(binary, state, port, local_time_zone(arguments.time_zone))

    live = state / "live"
    shutil.rmtree(live, ignore_errors=True)
    live.mkdir()
    shutil.copytree(pristine / "data", live / "data")
    server = StalwartProcess(binary, live, port, live / "stalwart.log")

    print(f"""
Javelin demo server is running (plain HTTP, loopback only).

  Email address : {manifest['email']}
  Session URL   : {manifest['sessionUrl']}
  Access token  : {manifest['token']}

Start Javelin in a separate profile with tools/demo-server/run_javelin.sh, sign in with
"Manual JMAP sign-in", and tick "Allow unencrypted HTTP".
Changes are discarded when the server stops. Press Ctrl+C to stop.
""", flush=True)

    def stop(_signal: int, _frame: object) -> None:
        raise KeyboardInterrupt

    signal.signal(signal.SIGTERM, stop)
    try:
        status = server.wait()
        log(f"Stalwart exited with status {status}; see {live / 'stalwart.log'}")
        return 1
    except KeyboardInterrupt:
        log("stopping")
        return 0
    finally:
        server.stop()
        if not arguments.keep_changes:
            shutil.rmtree(live, ignore_errors=True)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--stalwart", help="Stalwart binary (default: $JAVELIN_DEMO_STALWART, then "
                                           "`stalwart` on PATH)")
    parser.add_argument("--port", type=int, help=f"loopback port (default: {DEFAULT_PORT}, or the "
                                                  "port the saved profile was built for)")
    parser.add_argument("--state-dir", help="where profiles are kept (default: "
                                            "$XDG_STATE_HOME/javelin-demo-server)")
    parser.add_argument("--rebuild", action="store_true",
                        help="discard the saved profile and build a new one (new token and dates)")
    parser.add_argument("--time-zone", help="IANA time zone for calendar events when building "
                                            "(default: the system time zone)")
    parser.add_argument("--keep-changes", action="store_true",
                        help="leave the modified live copy on disk for inspection after stopping")
    try:
        return run(parser.parse_args())
    except HarnessError as error:
        log(f"error: {error}")
        return 1


if __name__ == "__main__":
    sys.exit(main())
