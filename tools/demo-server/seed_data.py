"""Fictional demonstration data for the Javelin demo server.

Every person, organisation and address here is invented. Mail domains use only the reserved
example.com / example.org / example.net names (RFC 2606), so nothing in a screenshot points at a
real mailbox. Times are offsets from the moment the profile is built, so a fresh build always looks
current.
"""

from __future__ import annotations

import dataclasses
import math
import struct
import zlib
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
    "bookshop": ("Harbour Street Books", "events@harbourstreet.example.org"),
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
class InlineImage:
    """An image the HTML body shows through a `cid:` URL (RFC 2392)."""

    content_id: str
    filename: str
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
    inline_images: tuple[InlineImage, ...] = ()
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


# --------------------------------------------------------------------------------------------
# Generated images. Drawn here rather than shipped as files, so every pixel is known to be ours.


def _png(width: int, height: int, pixel) -> bytes:
    """Encodes an RGB image; `pixel(x, y)` returns an (r, g, b) tuple."""
    rows = bytearray()
    for y in range(height):
        rows.append(0)
        for x in range(width):
            rows.extend(pixel(x, y))

    def chunk(kind: bytes, data: bytes) -> bytes:
        return (struct.pack(">I", len(data)) + kind + data
                + struct.pack(">I", zlib.crc32(kind + data) & 0xFFFFFFFF))

    header = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header)
            + chunk(b"IDAT", zlib.compress(bytes(rows), 9)) + chunk(b"IEND", b""))


def _mix(a: tuple[int, int, int], b: tuple[int, int, int], t: float) -> tuple[int, int, int]:
    t = min(max(t, 0.0), 1.0)
    return tuple(round(a[i] + (b[i] - a[i]) * t) for i in range(3))


def _sunset_banner() -> bytes:
    width, height = 600, 160
    horizon = 112

    def pixel(x: int, y: int) -> tuple[int, int, int]:
        if y >= horizon:
            # Sea: darker towards the bottom, with a band reflecting the sun.
            sea = _mix((233, 120, 95), (38, 52, 99), (y - horizon) / (height - horizon) * 1.6)
            if abs(x - 420) < 46 - (y - horizon) * 0.6 and (y // 4) % 2 == 0:
                return _mix(sea, (255, 214, 150), 0.55)
            return sea
        if math.hypot(x - 420, y - 96) < 34:
            return (255, 222, 160)
        return _mix((52, 61, 120), (246, 150, 104), y / horizon)

    return _png(width, height, pixel)


def _bookshelf_banner() -> bytes:
    width, height = 600, 140
    palette = [(122, 46, 50), (37, 78, 112), (207, 160, 72), (61, 104, 77), (162, 87, 48),
               (88, 70, 124), (196, 186, 160)]
    spines: list[tuple[int, int, int, tuple[int, int, int]]] = []
    x, index = 24, 0
    while x < width - 24:
        spine_width = 14 + (index * 7) % 19
        top = 28 + (index * 13) % 34
        spines.append((x, x + spine_width, top, palette[index % len(palette)]))
        x += spine_width + 2
        index += 1

    def pixel(px: int, py: int) -> tuple[int, int, int]:
        if py >= 118:
            return (92, 62, 40) if py < 128 else (60, 40, 27)
        for left, right, top, colour in spines:
            if left <= px < right and py >= top:
                if py - top in (10, 11) or py in (104, 105):
                    return _mix(colour, (240, 220, 170), 0.6)
                return colour
        return (243, 236, 222)

    return _png(width, height, pixel)


SUNSET_BANNER = InlineImage("sunset-banner@skyward.example.org", "skyward.png", _sunset_banner())
BOOKSHELF_BANNER = InlineImage("bookshelf@harbourstreet.example.org", "harbour-street.png",
                               _bookshelf_banner())


# --------------------------------------------------------------------------------------------
# HTML bodies, written the way real senders write them: table layouts and inline styles.


def _itinerary_html() -> str:
    return f"""<html><body style="margin:0;background:#eef1f6;font-family:Helvetica,Arial,sans-serif">
<table width="100%" cellpadding="0" cellspacing="0"><tr><td align="center" style="padding:24px">
<table width="600" cellpadding="0" cellspacing="0" style="background:#ffffff;border-radius:8px">
<tr><td><img src="cid:{SUNSET_BANNER.content_id}" width="600" height="160" alt="Skyward Air"
  style="display:block;border-radius:8px 8px 0 0"></td></tr>
<tr><td style="padding:24px 32px 8px;color:#1d2540">
  <p style="margin:0;font-size:13px;color:#6b7393;letter-spacing:1px">BOOKING REFERENCE</p>
  <p style="margin:4px 0 16px;font-size:28px;font-weight:bold;letter-spacing:4px">XK7Q2P</p>
  <p style="margin:0 0 20px">Kia ora Alex, your trip is confirmed. Online check-in opens
  24 hours before departure.</p>
</td></tr>
<tr><td style="padding:0 32px">
<table width="100%" cellpadding="0" cellspacing="0" style="border:1px solid #dde2ee;border-radius:6px">
<tr>
  <td style="padding:16px;width:40%"><p style="margin:0;font-size:30px;font-weight:bold;color:#1d2540">AKL</p>
  <p style="margin:0;color:#6b7393">Auckland · 09:40</p></td>
  <td style="padding:16px;text-align:center;color:#e2774f;font-size:22px">✈</td>
  <td style="padding:16px;width:40%;text-align:right"><p style="margin:0;font-size:30px;font-weight:bold;color:#1d2540">KIX</p>
  <p style="margin:0;color:#6b7393">Osaka Kansai · 18:15</p></td>
</tr>
<tr><td colspan="3" style="padding:12px 16px;background:#f6f8fc;border-top:1px solid #dde2ee;color:#1d2540;font-size:14px">
  Flight <b>SA 412</b> &nbsp;·&nbsp; Seat <b>23A</b> &nbsp;·&nbsp; 1 checked bag &nbsp;·&nbsp; Economy</td></tr>
</table></td></tr>
<tr><td style="padding:24px 32px" align="center">
  <a href="https://skyward.example.org/manage/XK7Q2P" style="display:inline-block;background:#e2774f;color:#ffffff;
  text-decoration:none;font-weight:bold;padding:12px 28px;border-radius:24px">Manage booking</a></td></tr>
<tr><td style="padding:0 32px 24px;font-size:12px;color:#8a90a8">Skyward Air · This is a demonstration
  message; Skyward Air is a fictional airline.</td></tr>
</table></td></tr></table></body></html>"""


def _statement_html() -> str:
    rows = [("Opening balance", "", "$4,182.40"), ("Salary — Javelin Labs", "+$6,250.00", ""),
            ("Acme Outdoor", "−$129.00", ""), ("Harbour Street Books", "−$46.50", ""),
            ("Rent", "−$2,100.00", ""), ("Closing balance", "", "$8,156.90")]
    body = "".join(
        f'<tr><td style="padding:8px 12px;border-bottom:1px solid #e6e9ef">{label}</td>'
        f'<td style="padding:8px 12px;border-bottom:1px solid #e6e9ef;text-align:right;'
        f'color:{"#2b7a4b" if amount.startswith("+") else "#333"}">{amount}</td>'
        f'<td style="padding:8px 12px;border-bottom:1px solid #e6e9ef;text-align:right;'
        f'font-weight:bold">{balance}</td></tr>'
        for label, amount, balance in rows)
    return f"""<html><body style="font-family:Arial,sans-serif;color:#222;max-width:620px">
<div style="background:#16324f;color:#fff;padding:18px 24px;font-size:20px;font-weight:bold">Example Bank</div>
<div style="padding:20px 24px">
<p>Hello Alex,</p>
<p>Your <b>November statement</b> for Everyday Account ··· 4821 is ready.</p>
<table cellpadding="0" cellspacing="0" style="border-collapse:collapse;width:100%;font-size:14px">
<tr style="background:#f1f4f8"><th style="padding:8px 12px;text-align:left">Summary</th>
<th style="padding:8px 12px;text-align:right">Amount</th><th style="padding:8px 12px;text-align:right">Balance</th></tr>
{body}</table>
<p style="font-size:12px;color:#777;margin-top:24px">We will never ask for your password by email.
Example Bank is fictional.</p></div></body></html>"""


def _build_report_html() -> str:
    jobs = [("Linux · GCC · Debug", "412 passed", "6m 12s"), ("Linux · Clang · ASan+UBSan", "412 passed", "9m 48s"),
            ("clang-format", "clean", "14s"), ("clang-tidy", "0 warnings", "4m 02s")]
    body = "".join(
        f'<tr><td style="padding:6px 10px"><span style="color:#1f9d55">●</span> {name}</td>'
        f'<td style="padding:6px 10px">{result}</td>'
        f'<td style="padding:6px 10px;color:#888;text-align:right">{duration}</td></tr>'
        for name, result, duration in jobs)
    return f"""<html><body style="font-family:-apple-system,Segoe UI,sans-serif;font-size:14px">
<div style="border-left:4px solid #1f9d55;padding:4px 14px;margin-bottom:12px">
<div style="font-size:18px;font-weight:600">Build #1482 passed</div>
<div style="color:#666">master · <code style="background:#f2f2f2;padding:1px 4px">3f9c2e1</code>
· “Keep message translation state across cache refreshes”</div></div>
<table cellspacing="0" style="border-collapse:collapse;min-width:420px">{body}</table>
<p style="color:#888;font-size:12px">Total duration 6m 12s ·
<a href="https://ci.example.com/javelin/builds/1482">View build</a></p></body></html>"""


def _shipping_html() -> str:
    steps = ["Ordered", "Packed", "Shipped", "Delivered"]
    progress = "".join(
        f'<td style="text-align:center;padding:8px;font-size:12px;'
        f'color:{"#2b6e4f" if index <= 2 else "#999"}">'
        f'<div style="font-size:18px">{"●" if index <= 2 else "○"}</div>{step}</td>'
        for index, step in enumerate(steps))
    return f"""<html><body style="font-family:Verdana,sans-serif;background:#f4f1ea;margin:0">
<table width="100%" cellpadding="0" cellspacing="0"><tr><td align="center" style="padding:20px">
<table width="560" cellpadding="0" cellspacing="0" style="background:#fff;border:1px solid #e2dccd">
<tr><td style="background:#2b6e4f;color:#fff;padding:16px 24px;font-size:18px;font-weight:bold">
Acme Outdoor</td></tr>
<tr><td style="padding:24px">
<h2 style="margin:0 0 8px;color:#2b6e4f">Your backpack is on its way</h2>
<p style="margin:0 0 16px;color:#444">Order #A-30417 left our warehouse this morning and should
arrive in 2–3 business days.</p>
<table width="100%" cellpadding="0" cellspacing="0" style="border-top:2px solid #2b6e4f">
<tr>{progress}</tr></table>
<table width="100%" cellpadding="0" cellspacing="0" style="margin-top:16px;font-size:14px;color:#333">
<tr><td style="padding:6px 0">Trail backpack 35L · Slate</td><td style="text-align:right">$129.00</td></tr>
<tr><td style="padding:6px 0">Carrier</td><td style="text-align:right">Example Freight</td></tr>
<tr><td style="padding:6px 0">Tracking number</td><td style="text-align:right"><b>EF 4471 9902 31</b></td></tr>
</table>
<p style="text-align:center;margin:24px 0 0"><a href="https://acme-outdoor.example.com/track/A-30417"
style="background:#e0a63a;color:#1e1e1e;text-decoration:none;padding:10px 24px;font-weight:bold">
Track parcel</a></p>
</td></tr></table></td></tr></table></body></html>"""


def _bookshop_html() -> str:
    events = [("Thu 11 Dec, 6:30pm", "Author evening: <i>The Lighthouse Keeper’s Ledger</i>",
               "A reading and Q&amp;A with the author, with mulled wine."),
              ("Sat 13 Dec, 10am", "Children’s story morning", "Winter tales for ages 4–8."),
              ("Wed 17 Dec, 7pm", "Book club: cosy mysteries", "This month’s pick is chosen by you!")]
    rows = "".join(
        f'<tr><td style="padding:12px 0;border-bottom:1px dashed #d8cdb8;vertical-align:top;'
        f'width:150px;color:#7a2e32;font-weight:bold">{when}</td>'
        f'<td style="padding:12px 0 12px 12px;border-bottom:1px dashed #d8cdb8">'
        f'<div style="font-size:16px">{title}</div><div style="color:#6d6250">{detail}</div></td></tr>'
        for when, title, detail in events)
    return f"""<html><body style="margin:0;background:#f3ecde;font-family:Georgia,serif;color:#2e2a24">
<table width="100%" cellpadding="0" cellspacing="0"><tr><td align="center" style="padding:20px">
<table width="600" cellpadding="0" cellspacing="0" style="background:#fffaf0">
<tr><td><img src="cid:{BOOKSHELF_BANNER.content_id}" width="600" height="140"
  alt="Harbour Street Books" style="display:block"></td></tr>
<tr><td style="padding:20px 32px">
<h1 style="margin:0;font-weight:normal;font-size:28px">December at Harbour Street</h1>
<p style="color:#6d6250">Long evenings, good books, and a warm shop. Here’s what’s on this month.</p>
<table width="100%" cellpadding="0" cellspacing="0">{rows}</table>
<blockquote style="margin:24px 0;padding:8px 16px;border-left:3px solid #7a2e32;font-style:italic;color:#5a5040">
“A bookshop is the best kind of shelter on a winter night.”</blockquote>
<p>See you soon,<br>Sofia &amp; the Harbour Street team</p>
<p style="font-size:11px;color:#9a8f7c">Harbour Street Books · 12 Example Quay ·
<a href="https://harbourstreet.example.org/unsubscribe" style="color:#9a8f7c">Unsubscribe</a></p>
</td></tr></table></td></tr></table></body></html>"""


def _mockup_notes_html() -> str:
    swatches = "".join(
        f'<td style="padding:4px 8px 4px 0"><div style="width:72px;height:40px;background:{colour};'
        f'border-radius:4px"></div><div style="font-size:12px;color:#555;font-family:monospace">'
        f'{colour}</div></td>'
        for colour in ("#1e1e2e", "#313244", "#89b4fa", "#f5c2e7", "#a6e3a1"))
    return f"""<html><body style="font-family:sans-serif;font-size:14px">
<p>Hi Alex,</p>
<p>I tried a few directions for the <b>reading pane</b> after yesterday’s review:</p>
<ol>
<li><b>Denser list</b> — 4px less padding per row, which fits two extra conversations.</li>
<li><b>Accent colour</b> — the darker blue reads better on both themes.</li>
<li><b>Thread badges</b> — reply counts move next to the subject.</li>
</ol>
<p>Proposed palette:</p>
<table cellspacing="0" cellpadding="0"><tr>{swatches}</tr></table>
<p>Prototype is here: <a href="https://design.example.com/javelin/reading-pane">reading pane
prototype</a>. Let me know which one you prefer and I’ll polish it.</p>
<p>Cheers,<br>Leo</p>
<blockquote style="margin:16px 0 0;padding-left:12px;border-left:2px solid #89b4fa;color:#666">
On Monday, Alex Rivera wrote:<br>Keep the reading pane at 60% and try the darker accent.
</blockquote>
</body></html>"""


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
                html=_build_report_html(), seen=False),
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
                "Seat 23A · 1 checked bag",
                html=_itinerary_html(), inline_images=(SUNSET_BANNER,)),
    )),
    Thread("Reading pane mockups", "inbox", (
        Message("leo", hours(2),
                "Hi Alex,\n\nI tried a few directions for the reading pane: a denser list, a "
                "darker accent, and reply counts next to the subject. Prototype: "
                "https://design.example.com/javelin/reading-pane\n\nCheers,\nLeo",
                html=_mockup_notes_html(), seen=False),
    )),
    Thread("Your order has shipped", "inbox", (
        Message("store", hours(6),
                "Your backpack is on its way. Order #A-30417, tracking number EF 4471 9902 31.",
                html=_shipping_html(), seen=False),
    )),
    Thread("December at Harbour Street Books", "inbox", (
        Message("bookshop", hours(26),
                "December at Harbour Street: an author evening on Thursday 11 December, a "
                "children's story morning on Saturday 13 December, and book club on Wednesday "
                "17 December.",
                html=_bookshop_html(), inline_images=(BOOKSHELF_BANNER,)),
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
                html=_statement_html(), seen=False),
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
