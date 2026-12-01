"""Fictional demonstration data for the Javelin demo server.

Every person, organisation and address here is invented. Mail domains use only the reserved
example.com / example.org / example.net names (RFC 2606), so nothing in a screenshot points at a
real mailbox. Times are offsets from the moment the profile is built, so a fresh build always looks
current.
"""

from __future__ import annotations

import dataclasses
from datetime import timedelta

OWNER_NAME = "Alex Rivera"
OWNER_LOCAL_PART = "alex"
OWNER_DOMAIN = "example.com"
OWNER_ADDRESS = f"{OWNER_LOCAL_PART}@{OWNER_DOMAIN}"


@dataclasses.dataclass(frozen=True)
class Person:
    given: str
    surname: str
    email: str
    organization: str = ""
    title: str = ""
    phone: str = ""
    city: str = ""
    country: str = ""
    note: str = ""

    @property
    def name(self) -> str:
        return f"{self.given} {self.surname}"


PEOPLE = {
    "maya": Person("Maya", "Okafor", "maya.okafor@example.org", "Northwind Design", "Design Lead",
                   "+1 555 0142", "Portland", "United States", "Prefers mornings for reviews."),
    "tom": Person("Tom", "Lindqvist", "tom@example.net", "Lindqvist Woodworks", "Owner",
                  "+46 555 0187", "Uppsala", "Sweden"),
    "priya": Person("Priya", "Raman", "priya.raman@example.com", "Javelin Labs", "Engineering Manager",
                    "+1 555 0109", "Toronto", "Canada"),
    "jonas": Person("Jonas", "Weber", "jonas.weber@example.com", "Javelin Labs", "Backend Engineer",
                    "+49 555 0133", "Berlin", "Germany"),
    "sofia": Person("Sofia", "Marquez", "sofia@example.org", "Harbour Street Books", "Bookseller",
                    "+34 555 0171", "Valencia", "Spain", "Book club organiser."),
    "kenji": Person("Kenji", "Tanaka", "kenji.tanaka@example.net", "Tanaka Travel", "Travel Consultant",
                    "+81 555 0164", "Kyoto", "Japan"),
    "ruth": Person("Ruth", "Abernathy", "ruth.abernathy@example.org", "", "", "+64 555 0120",
                   "Wellington", "New Zealand", "Neighbour — spare key holder."),
    "leo": Person("Leo", "Fontaine", "leo.fontaine@example.com", "Javelin Labs", "Product Designer",
                  "+33 555 0158", "Lyon", "France"),
    "amara": Person("Amara", "Nwosu", "amara@example.net", "Riverside Climbing Club", "Coordinator",
                    "+44 555 0196", "Bristol", "United Kingdom"),
    "hugo": Person("Hugo", "Bergström", "hugo.bergstrom@example.org", "Fjord Analytics", "Data Scientist",
                   "+47 555 0115", "Bergen", "Norway"),
}

# Senders that are organisations rather than contacts.
SERVICES = {
    "builds": ("Build Bot", "builds@ci.example.com"),
    "bank": ("Example Bank", "statements@bank.example.net"),
    "airline": ("Skyward Air", "itinerary@skyward.example.org"),
    "newsletter": ("The Weekly Compiler", "editor@compiler.example.org"),
    "store": ("Acme Outdoor", "orders@acme-outdoor.example.com"),
}

MAILBOXES = [
    # (key, name, parent key)
    ("projects", "Projects", None),
    ("javelin", "Javelin", "projects"),
    ("garden", "Garden Studio", "projects"),
    ("receipts", "Receipts", None),
    ("travel", "Travel", None),
    ("newsletters", "Newsletters", None),
]


@dataclasses.dataclass(frozen=True)
class Attachment:
    filename: str
    content_type: str
    content: bytes


@dataclasses.dataclass(frozen=True)
class Message:
    """One message of a thread. `sender` is a PEOPLE/SERVICES key or "me"."""

    sender: str
    age: timedelta
    text: str
    to: tuple[str, ...] = ("me",)
    cc: tuple[str, ...] = ()
    html: str | None = None
    attachments: tuple[Attachment, ...] = ()
    seen: bool = True
    flagged: bool = False
    answered: bool = False


@dataclasses.dataclass(frozen=True)
class Thread:
    subject: str
    mailbox: str  # "inbox", "sent", "drafts", "archive" or a MAILBOXES key
    messages: tuple[Message, ...]


def _ics_invite() -> bytes:
    return (
        "BEGIN:VCALENDAR\r\nVERSION:2.0\r\nPRODID:-//Example//Demo//EN\r\n"
        "BEGIN:VEVENT\r\nUID:demo-kickoff@example.org\r\nSUMMARY:Garden Studio kickoff\r\n"
        "DTSTART:20270115T100000Z\r\nDURATION:PT1H\r\nEND:VEVENT\r\nEND:VCALENDAR\r\n"
    ).encode()


def _csv_report() -> bytes:
    rows = ["week,sessions,crash_free_rate", "1,1204,99.2", "2,1388,99.4", "3,1502,99.7"]
    return ("\n".join(rows) + "\n").encode()


def _receipt_html(item: str, amount: str) -> str:
    return (
        "<html><body style=\"font-family:sans-serif\">"
        "<h2 style=\"color:#2b6e4f\">Thanks for your order!</h2>"
        f"<p>We have received your order for <b>{item}</b>.</p>"
        "<table style=\"border-collapse:collapse\">"
        f"<tr><td style=\"padding:4px 12px\">{item}</td><td style=\"padding:4px 12px\">{amount}</td></tr>"
        "<tr><td style=\"padding:4px 12px\">Shipping</td><td style=\"padding:4px 12px\">Free</td></tr>"
        "</table><p>It will be on its way within two business days.</p>"
        "<p style=\"color:#777\">Acme Outdoor · 1 Example Way</p></body></html>"
    )


def _newsletter_html(issue: int, headline: str) -> str:
    return (
        "<html><body style=\"font-family:Georgia,serif;max-width:640px\">"
        f"<h1 style=\"border-bottom:3px solid #c0392b\">The Weekly Compiler — Issue {issue}</h1>"
        f"<h2>{headline}</h2>"
        "<p>This week we look at incremental builds, a tour of modern C++ ranges, and a reader "
        "question about structuring daemon/GUI boundaries.</p>"
        "<ul><li>Faster linking with split DWARF</li><li>Ranges in practice</li>"
        "<li>Reader mailbag</li></ul>"
        "<p style=\"color:#888;font-size:small\">You are receiving this because you subscribed.</p>"
        "</body></html>"
    )


def hours(value: float) -> timedelta:
    return timedelta(hours=value)


def days(value: float) -> timedelta:
    return timedelta(days=value)


THREADS: tuple[Thread, ...] = (
    Thread("Garden Studio — first concepts", "inbox", (
        Message("maya", days(2) + hours(3),
                "Hi Alex,\n\nAttached are the first three concepts for the Garden Studio site. "
                "I leaned into the warm palette we discussed.\n\nCould you look before Thursday?\n\nMaya",
                attachments=(Attachment("kickoff.ics", "text/calendar", _ics_invite()),)),
        Message("me", days(2), "Thanks Maya — these look great. Concept B is my favourite so far. "
                "I'll send detailed notes tomorrow.\n\nAlex", to=("maya",)),
        Message("maya", hours(5), "Lovely! I'll refine B and send an updated mockup by Friday.\n\nMaya",
                seen=False, flagged=True),
    )),
    Thread("Garden Studio — planting list", "garden", (
        Message("maya", days(4),
                "Here's the client's planting list for the hero images:\n\n"
                "  - Lavender\n  - Japanese maple\n  - Olive tree\n  - Wild thyme\n\nMaya"),
        Message("me", days(3) + hours(21), "Perfect, thanks — I'll pass it to the photographer.\n\nAlex",
                to=("maya",)),
    )),
    Thread("Release 0.9 checklist", "javelin", (
        Message("priya", days(1) + hours(6),
                "Team,\n\nHere's the checklist for 0.9:\n\n"
                "  1. Freeze translations\n  2. Run the full sanitizer suite\n"
                "  3. Update screenshots\n  4. Tag and publish\n\nShout if anything is missing.\n\nPriya",
                to=("me", "jonas", "leo")),
        Message("jonas", days(1) + hours(2), "Sanitizer run is green on my side. I'll take item 4.\n\nJonas",
                to=("priya",), cc=("me", "leo")),
        Message("leo", hours(9), "I can handle the screenshots — the new demo data makes it easy.\n\nLeo",
                to=("priya",), cc=("me", "jonas"), seen=False),
    )),
    Thread("Weekly crash-free report", "javelin", (
        Message("hugo", hours(20),
                "Hi Alex,\n\nThe crash-free rate kept climbing this week. CSV attached.\n\nHugo",
                attachments=(Attachment("crash-free.csv", "text/csv", _csv_report()),), seen=False),
    )),
    Thread("Build #1482 passed", "javelin", (
        Message("builds", hours(1), "All 412 tests passed on master.\n\nDuration: 6m 12s",
                seen=False),
    )),
    Thread("Book club: next pick?", "inbox", (
        Message("sofia", days(3) + hours(4),
                "Hello everyone!\n\nWe finished the novel — what should we read next? "
                "I'm thinking something short for the holidays.\n\nSofia", to=("me", "ruth", "amara")),
        Message("ruth", days(3), "Something cosy, please! A mystery would be lovely.\n\nRuth",
                to=("sofia",), cc=("me", "amara")),
        Message("me", days(2) + hours(20), "+1 for a mystery. I can host in January.\n\nAlex",
                to=("sofia",), cc=("ruth", "amara")),
    )),
    Thread("Your trip to Kyoto", "travel", (
        Message("kenji", days(6),
                "Dear Alex,\n\nYour ryokan is confirmed for three nights. "
                "I've added a tea ceremony on the second afternoon.\n\nWarm regards,\nKenji"),
        Message("me", days(5) + hours(22), "Wonderful, thank you Kenji!\n\nAlex", to=("kenji",)),
    )),
    Thread("Itinerary: AKL → KIX", "travel", (
        Message("airline", days(4),
                "Booking reference XK7Q2P\n\nFlight SA 412, departs 09:40, arrives 18:15.\n"
                "Seat 23A · 1 checked bag"),
    )),
    Thread("Climbing night moved to Wednesday", "inbox", (
        Message("amara", hours(30),
                "Hi all — the wall is closed for maintenance on Tuesday, so we're moving to "
                "Wednesday 7pm. Same place.\n\nAmara", to=("me",), seen=False),
    )),
    Thread("Workbench quote", "inbox", (
        Message("tom", days(8),
                "Hi Alex,\n\nThe oak workbench would be ready in about four weeks. "
                "Happy to deliver if you're within the city.\n\nTom"),
        Message("me", days(7), "That sounds great — please go ahead.\n\nAlex", to=("tom",)),
        Message("tom", days(1), "Glued up and drying! Photos soon.\n\nTom", flagged=True),
    )),
    Thread("Order confirmed: trail backpack", "receipts", (
        Message("store", days(10), "Thanks for your order! Trail backpack 35L — $129.00",
                html=_receipt_html("Trail backpack 35L", "$129.00")),
    )),
    Thread("Your November statement is ready", "receipts", (
        Message("bank", days(1) + hours(1), "Your November statement is available in online banking.",
                seen=False),
    )),
    Thread("Issue 87: Linking faster", "newsletters", (
        Message("newsletter", days(5), "Issue 87 — Linking faster.",
                html=_newsletter_html(87, "Linking faster")),
    )),
    Thread("Issue 88: Ranges in practice", "newsletters", (
        Message("newsletter", hours(14), "Issue 88 — Ranges in practice.",
                html=_newsletter_html(88, "Ranges in practice"), seen=False),
    )),
    Thread("Design review notes", "sent", (
        Message("me", days(1) + hours(4),
                "Hi Leo,\n\nNotes from today's review:\n\n- Increase list density slightly\n"
                "- Keep the reading pane at 60%\n- Try the darker accent\n\nAlex", to=("leo",)),
    )),
    Thread("Spare key", "archive", (
        Message("ruth", days(14), "I've still got your spare key — just knock whenever you need it.\n\nRuth"),
    )),
    Thread("Quarterly planning", "drafts", (
        Message("me", hours(3), "Hi Priya,\n\nA few thoughts for next quarter:\n\n", to=("priya",)),
    )),
)


@dataclasses.dataclass(frozen=True)
class Event:
    title: str
    calendar: str  # "personal" or "work"
    day_offset: int
    start: str  # local wall-clock HH:MM, or None for an all-day event
    duration: str  # ISO 8601 duration
    location: str = ""
    description: str = ""
    participants: tuple[str, ...] = ()


CALENDARS = [
    # (key, name, colour)
    ("personal", "Personal", "#2e86de"),
    ("work", "Work", "#e17055"),
]

EVENTS: tuple[Event, ...] = (
    Event("Design review", "work", 0, "10:00", "PT1H", "Studio 2", "Review the Garden Studio concepts.",
          ("maya", "leo")),
    Event("1:1 with Priya", "work", 0, "14:30", "PT30M", "Video call", participants=("priya",)),
    Event("Climbing night", "personal", 2, "19:00", "PT2H", "Riverside climbing wall", participants=("amara",)),
    Event("Release 0.9 go/no-go", "work", 3, "11:00", "PT45M", "Main conference room",
          "Final check before tagging.", ("priya", "jonas", "leo")),
    Event("Book club", "personal", 4, "18:30", "PT2H", "Harbour Street Books", participants=("sofia", "ruth")),
    Event("Pick up workbench", "personal", 6, "09:30", "PT1H", "Lindqvist Woodworks"),
    Event("Sprint planning", "work", 7, "09:30", "PT1H30M", "Main conference room",
          participants=("priya", "jonas", "leo")),
    Event("Dentist", "personal", -2, "08:15", "PT45M", "Example Dental"),
    Event("Team lunch", "work", -1, "12:30", "PT1H30M", "The Corner Café", participants=("jonas", "leo")),
    Event("Flight to Kyoto", "personal", 12, "09:40", "PT11H35M", "Auckland Airport"),
    Event("Kyoto trip", "personal", 12, None, "P5D", "Kyoto"),
    Event("Data sync with Hugo", "work", 1, "16:00", "PT30M", "Video call", participants=("hugo",)),
)

SIEVE_SCRIPT = """require ["fileinto"];

# Keep newsletters out of the inbox.
if address :domain "from" "compiler.example.org" {
    fileinto "Newsletters";
    stop;
}

# File build notifications with the project.
if address :is "from" "builds@ci.example.com" {
    fileinto "Projects/Javelin";
}
"""
