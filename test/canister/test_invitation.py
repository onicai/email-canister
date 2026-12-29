"""Calendar invitations by mail, on a local replica: an invitation that arrives
in the Inbox goes into the mailbox's calendar, its sender's updates and
cancellation follow it, and its feed has it once a member accepted it.

$ make build-test
$ icp network start -d
$ pytest --network=local --identity=$TEST_IDENTITY test/canister/test_invitation.py

Reinstalls the email-canister-test canister, which erases its mail.
"""

# pylint: disable=missing-function-docstring, redefined-outer-name, unused-argument

import base64
import itertools
import re
from typing import List, Optional, Tuple, Union

import pytest

from .support import (
    CANISTER_NAME,
    DOMAIN,
    OK,
    add_mailbox,
    blob_of,
    call,
    deliver,
    header_records,
    icp,
    mail,
    text,
    wait_until_drained,
)
from .test_calendar import FOREVER, feed, listed, put, token_of, uids_in, vevent
from .test_mailbox import USER_A, USER_B, found, principal_of, uids

MESSAGES = itertools.count(1)
ORGANIZER = "mailto:Org@Sender.example"

ZONE = [
    "BEGIN:VTIMEZONE",
    "TZID:America/New_York",
    "X-LIC-LOCATION:America/New_York",
    "BEGIN:DAYLIGHT",
    "DTSTART:19700308T020000",
    "TZOFFSETFROM:-0500",
    "TZOFFSETTO:-0400",
    "TZNAME:EDT",
    "RRULE:FREQ=YEARLY;BYMONTH=3;BYDAY=2SU",
    "END:DAYLIGHT",
    "BEGIN:STANDARD",
    "DTSTART:19701101T020000",
    "TZOFFSETFROM:-0400",
    "TZOFFSETTO:-0500",
    "TZNAME:EST",
    "RRULE:FREQ=YEARLY;BYMONTH=11;BYDAY=1SU",
    "END:STANDARD",
    "END:VTIMEZONE",
]
UTC = ["DTSTART:20261202T210000Z", "DTEND:20261202T220000Z"]
ZONED = [
    "DTSTART;TZID=America/New_York:20261202T160000",
    "DTEND;TZID=America/New_York:20261202T170000",
]


@pytest.fixture(scope="module", autouse=True)
def canister(network: str, identity: str) -> None:
    icp("deploy", CANISTER_NAME, "--mode", "reinstall", "--yes", identity=identity)
    icp("canister", "top-up", "--amount", "20t", CANISTER_NAME, identity=identity)
    call("admin_set_domain", f'("{DOMAIN}")')
    assert "error" not in add_mailbox("alice", principal_of(USER_A)).lower()
    assert "error" not in add_mailbox("bob", principal_of(USER_B)).lower()


@pytest.fixture(autouse=True)
def clean() -> None:
    call(
        "dev_file_exec",
        '("alice", "DELETE FROM events; DELETE FROM invitations; '
        "DELETE FROM invitation_zones; DELETE FROM blocked; "
        "DELETE FROM guest_answers; DELETE FROM event_zones; "
        'DELETE FROM zones")',
    )
    mail("mail_cal_feed_stop", "alice", "()", USER_A)


def ics(
    uid: str,
    summary: str = "Test invite",
    method: str = "REQUEST",
    sequence: int = 0,
    stamp: str = "20261202T152400Z",
    times: Optional[List[str]] = None,
    zones: Optional[List[str]] = None,
    extra: Optional[List[str]] = None,
    organizer: str = ORGANIZER,
) -> str:
    lines = [
        "BEGIN:VCALENDAR",
        "PRODID:-//Example//Calendar//EN",
        "VERSION:2.0",
        f"METHOD:{method}",
        *(zones or []),
        "BEGIN:VEVENT",
        f"UID:{uid}",
        f"DTSTAMP:{stamp}",
        f'ORGANIZER;CN="Org: anizer":{organizer}',
        f"ATTENDEE;PARTSTAT=NEEDS-ACTION;RSVP=TRUE:mailto:alice@{DOMAIN}",
        f"SEQUENCE:{sequence}",
        f"SUMMARY:{summary}",
        *(UTC if times is None else times),
        *(extra or []),
        "END:VEVENT",
        "END:VCALENDAR",
        "",
    ]
    return "\r\n".join(lines)


# Rules that may come to no next date, or to too many
REFUSED_RULES = [
    "FREQ=SECONDLY",
    "FREQ=HOURLY",
    "FREQ=DAILY;BYHOUR=1,2,3",
    "FREQ=DAILY;INTERVAL=7;BYDAY=TU",
    "FREQ=DAILY;INTERVAL=0",
    "FREQ=DAILY;COUNT=0",
    "FREQ=DAILY;COUNT=2;UNTIL=20270101T000000Z",
    "FREQ=WEEKLY;BYDAY=1MO",
    "FREQ=MONTHLY;BYMONTHDAY=31",
    "FREQ=MONTHLY;BYMONTHDAY=1,2",
    "FREQ=MONTHLY;BYDAY=MO,TU;BYSETPOS=9",
    "FREQ=MONTHLY;BYDAY=5MO",
    "FREQ=MONTHLY;INTERVAL=24;BYDAY=5MO",
    "FREQ=MONTHLY;INTERVAL=24;BYDAY=1MO,-5SU",
    "FREQ=YEARLY;BYMONTH=2;BYMONTHDAY=30",
    "FREQ=YEARLY;INTERVAL=2;BYMONTH=12;BYMONTHDAY=-1",
    "FREQ=DAILY;UNTIL=20270101",
    "FREQ=DAILY;UNTIL=20270101T000000",
    "FREQ=YEARLY;BYMONTH=3",
    "FREQ=YEARLY;BYDAY=MO",
    "FREQ=YEARLY;BYYEARDAY=366",
    "FREQ=WEEKLY;FREQ=DAILY",
    "BYDAY=MO",
]
TAKEN_RULES = [
    "FREQ=DAILY",
    "FREQ=DAILY;COUNT=10",
    "FREQ=DAILY;BYDAY=MO,TU,WE,TH,FR",
    "FREQ=WEEKLY;INTERVAL=2;BYDAY=MO,WE;WKST=SU",
    "FREQ=WEEKLY;UNTIL=20270101T000000Z",
    "FREQ=MONTHLY",
    "FREQ=MONTHLY;BYMONTHDAY=2",
    "FREQ=MONTHLY;BYMONTHDAY=-1",
    "FREQ=MONTHLY;BYDAY=1WE",
    "FREQ=MONTHLY;BYDAY=MO,TU,WE,TH,FR;BYSETPOS=-1",
    "FREQ=YEARLY",
    "FREQ=YEARLY;BYMONTH=12;BYMONTHDAY=2",
    "FREQ=YEARLY;BYDAY=1WE;BYMONTH=12",
]
DAILY = ["RRULE:FREQ=DAILY"]


CALENDAR_HEADERS = [
    ("MIME-Version", "1.0"),
    ("Content-Type", 'multipart/mixed; boundary="mixed"'),
]


def calendar_body(text: Union[str, bytes]) -> bytes:
    """As a calendar service sends it: an alternative to the mail's text, and
    the same again as an attachment, under CALENDAR_HEADERS"""
    data = text.encode() if isinstance(text, str) else text
    attached = base64.encodebytes(data).decode().replace("\n", "\r\n")
    return "\r\n".join(
        [
            "--mixed",
            'Content-Type: multipart/alternative; boundary="alt"',
            "",
            "--alt",
            'Content-Type: text/plain; charset="UTF-8"',
            "",
            "You are invited",
            "--alt",
            'Content-Type: text/html; charset="UTF-8"',
            "",
            "<p>You are invited</p>",
            "--alt",
            'Content-Type: text/calendar; charset="UTF-8"; method=REQUEST',
            "Content-Transfer-Encoding: base64",
            "",
            attached,
            "--alt--",
            "--mixed",
            'Content-Type: application/ics; name="invite.ics"',
            'Content-Disposition: attachment; filename="invite.ics"',
            "Content-Transfer-Encoding: base64",
            "",
            attached,
            "--mixed--",
            "",
        ]
    ).encode()


def send(
    text: Union[str, bytes],
    subject: str = "Invitation",
    sender: str = "org@sender.example",
    domain: str = "sender.example",
) -> None:
    header = header_records([(n, f" {v}\r\n") for n, v in CALENDAR_HEADERS])
    assert re.search(
        OK,
        deliver(
            subject,
            f"<invite{next(MESSAGES)}@sender.example>",
            body=calendar_body(text),
            extra_headers=header,
            from_address=sender,
            sender_domain=domain,
        ),
    )
    wait_until_drained()


def events() -> str:
    return listed(0, FOREVER, limit=200)


def only_event() -> str:
    names = uids_in(events())
    assert len(names) == 1, events()
    return names[0]


def accept(uid: str) -> str:
    return mail("mail_cal_accept", "alice", f'("{uid}")', USER_A)


def message_uid(subject: str) -> int:
    (uid,) = uids(found(USER_A, subject))
    return uid


def move(uid: int, folder: int) -> None:
    mail("mail_move", "alice", f"(vec {{ {uid} : nat64 }}, {folder} : nat64)", USER_A)


def add(uid: int) -> str:
    return mail("mail_cal_add", "alice", f"({uid} : nat64)", USER_A)


def address() -> str:
    return token_of(mail("mail_cal_feed_reset", "alice", "()", USER_A))


def test__an_invitation_is_added_and_accepted_into_the_feed() -> None:
    token = address()
    send(ics("one@sender.example"))
    output = events()
    uid = only_event()
    assert uid.startswith("invitation-")
    assert f"UID:{uid}" in output.replace("\\r\\n ", "")
    assert "DTSTART:20261202T210000Z" in output and "SUMMARY:Test invite" in output
    assert "STATUS:CONFIRMED" in output
    assert 'sender = "org@sender.example"' in output and "accepted = false" in output
    # In the calendar, but not in what its address gives out
    assert "SUMMARY:Test invite" not in feed(token)
    assert "(true)" in accept(uid)
    assert "accepted = true" in events()
    assert "SUMMARY:Test invite" in feed(token)
    # The mailbox's own answer as the feed gives it out: accepted
    body = feed(token).replace("\r\n ", "")
    assert f"ATTENDEE;PARTSTAT=ACCEPTED:mailto:alice@{DOMAIN}\r\n" in body
    assert "NEEDS-ACTION" not in body
    assert "(false)" in accept(uid)
    assert "(false)" in accept("no-such")


def test__a_member_event_is_no_invitation() -> None:
    assert put("mine") == "()"
    assert "invitation = null" in events()


def test__only_the_listed_properties_are_kept() -> None:
    send(
        ics(
            "kept@sender.example",
            "Caf\u00e9\x07 plan",
            extra=[
                "LOCATION;LANGUAGE=en:Room 1",
                "DESCRIPTION:" + "x" * 30_000,
                "URL:https://sender.example/",
                "ATTACH:https://sender.example/file",
                "X-SENDER:1",
                "BEGIN:VALARM",
                "ACTION:DISPLAY",
                "TRIGGER:-PT15M",
                "END:VALARM",
            ],
        )
    )
    output = events()
    assert "SUMMARY:Caf\u00e9  plan" in output and "LOCATION:Room 1" in output
    for left_out in ("URL:", "ATTACH", "X-SENDER", "VALARM", "LANGUAGE", "RSVP"):
        assert left_out not in output
    assert 7_000 < output.count("x") < 9_000


def conference_lines(output: str) -> List[str]:
    lines = output.replace("\\r\\n ", "").split("\\r\\n")
    return [l for l in lines if l.startswith("CONFERENCE")]


@pytest.mark.parametrize(
    "line",
    [
        # Not https, or not a URI
        "CONFERENCE;VALUE=URI:http://meet.example/room",
        "CONFERENCE;VALUE=URI:javascript:alert(1)",
        "CONFERENCE;VALUE=TEXT:https://meet.example/room",
        # A user name that makes one site's link look like another's
        "CONFERENCE;VALUE=URI:https://oc.app@evil.example/room",
        # Characters no URI has, a quote or a space
        'CONFERENCE;VALUE=URI:https://meet.example/"onmouseover=x',
        "CONFERENCE;VALUE=URI:https://meet.example/a b",
        "CONFERENCE;VALUE=URI:https://meet.example/<script>",
        "CONFERENCE;VALUE=URI:https://meet.example/é",
        "CONFERENCE;VALUE=URI:https:///room",
        # A port past 65535, or a host a browser cannot open
        "CONFERENCE;VALUE=URI:https://meet.example:99999/room",
        "CONFERENCE;VALUE=URI:https://a.123/room",
        "CONFERENCE;VALUE=URI:https://999.1.1.1/room",
        "CONFERENCE;VALUE=URI:https://1.2.3.4.5/room",
        "CONFERENCE;VALUE=URI:https://meet..example/room",
        "CONFERENCE;VALUE=URI:https://meet.0x1/room",
        "CONFERENCE;VALUE=URI:https://meet.example/" + "x" * 500,
    ],
)
def test__an_invitation_drops_a_meeting_link_a_guest_should_not_open(
    line: str,
) -> None:
    send(ics("bad-link@sender.example", extra=[line]))
    assert only_event() and conference_lines(events()) == []


def test__an_invitation_keeps_its_first_https_meeting_link() -> None:
    send(
        ics(
            "meeting@sender.example",
            extra=[
                "CONFERENCE;VALUE=URI:http://meet.example/plain",
                'CONFERENCE;VALUE=URI;FEATURE=VIDEO;LABEL="Join: here":'
                "HTTPS://oc.app/group/ryjl3-tyaaa-aaaaa-aaaba-cai?code=1a2b",
                "CONFERENCE;VALUE=URI;FEATURE=AUDIO:https://meet.example:8443/2",
            ],
        )
    )
    # The stranger's label and feature are left out
    assert conference_lines(events()) == [
        "CONFERENCE;VALUE=URI:https://oc.app/group/ryjl3-tyaaa-aaaaa-aaaba-cai"
        "?code=1a2b"
    ]


def guest_lines(output: str) -> List[str]:
    lines = output.replace("\\r\\n ", "").split("\\r\\n")
    return [l for l in lines if l.startswith(("ORGANIZER", "ATTENDEE"))]


def test__an_invitation_keeps_its_guests_and_organizer() -> None:
    send(
        ics(
            "guests@sender.example",
            extra=[
                "ATTENDEE;CN=Friend;PARTSTAT=accepted;ROLE=CHAIR:"
                "mailto:Friend@Example.org",
                "ATTENDEE;PARTSTAT=DECLINED:mailto:friend@example.org",
                "ATTENDEE;PARTSTAT=X-ODD:mailto:pal@example.org",
                "ATTENDEE;PARTSTAT=TENTATIVE:mailto:not an address",
                "ATTENDEE;CUTYPE=ROOM:room@example.org",
                # Shown turned around, or a URI with more than an address
                "ATTENDEE;PARTSTAT=ACCEPTED:mailto:ceo\u202egro.elpmaxe@x.org",
                "ATTENDEE:mailto:x?cc=victim@evil.example",
            ],
        )
    )
    assert guest_lines(events()) == [
        f"ORGANIZER:{ORGANIZER.lower()}",
        f"ATTENDEE;PARTSTAT=NEEDS-ACTION:mailto:alice@{DOMAIN}",
        "ATTENDEE;PARTSTAT=ACCEPTED:mailto:friend@example.org",
        "ATTENDEE:mailto:pal@example.org",
        "ATTENDEE:mailto:room@example.org",
    ]
    # An update brings its own list
    send(
        ics(
            "guests@sender.example",
            sequence=1,
            extra=["ATTENDEE;PARTSTAT=ACCEPTED:mailto:pal@example.org"],
        )
    )
    assert guest_lines(events())[2:] == [
        "ATTENDEE;PARTSTAT=ACCEPTED:mailto:pal@example.org"
    ]


@pytest.mark.parametrize("case", ["no organizer", "too many", "too long"])
def test__guests_that_cannot_be_kept_are_left_out(case: str) -> None:
    extra = {
        "no organizer": [],
        "too many": [f"ATTENDEE:mailto:g{i}@example.org" for i in range(50)],
        "too long": ["DESCRIPTION:" + "x" * 8_000, "LOCATION:" + "y" * 1_000]
        + [f"ATTENDEE:mailto:{'g' * 100}{i}@example.org" for i in range(48)],
    }[case]
    organizer = "" if case == "no organizer" else ORGANIZER
    send(
        ics(f"{case.replace(' ', '')}@sender.example", extra=extra, organizer=organizer)
    )
    output = events()
    assert "SUMMARY:Test invite" in output and guest_lines(output) == []


def test__the_organizer_listed_as_a_guest_is_not_counted() -> None:
    """The cap is a member's own event's, whose organizer is no guest"""
    extra = ["ATTENDEE:mailto:org@sender.example"] + [
        f"ATTENDEE:mailto:g{i}@example.org" for i in range(49)
    ]
    send(ics("organizerlisted@sender.example", extra=extra))
    assert len(guest_lines(events())) == 1 + 1 + 50


def test__a_time_zone_is_kept_with_its_event() -> None:
    send(ics("zoned@sender.example", times=ZONED, zones=ZONE))
    output = events()
    assert "DTSTART;TZID=America/New_York:20261202T160000" in output
    assert 'tzid = "America/New_York"' in output
    assert "RRULE:FREQ=YEARLY;BYMONTH=3;BYDAY=2SU" in output
    assert "X-LIC-LOCATION" not in output and "TZNAME" not in output
    # The span takes in any offset, so a window that has the time lists it
    at = 1_796_245_200  # 2026-12-02 21:00 UTC
    assert only_event() in uids_in(listed(at, at + 3600))


@pytest.mark.parametrize(
    "change,expected",
    [
        (("19700308T020000", "16010101T020000"), "DTSTART:19700308T020000"),
        (("BYDAY=1SU", "BYDAY=-1SU"), "RRULE:FREQ=YEARLY;BYMONTH=11;BYDAY=-1SU"),
        (("19701101T020000", "16010101T020000"), "DTSTART:19701101T020000"),
    ],
)
def test__a_zone_is_written_anew(change: Tuple[str, str], expected: str) -> None:
    """One that begins in 1601 begins in 1970, on the day its rule names"""
    zone = [line.replace(*change) for line in ZONE]
    send(ics(f"new{next(MESSAGES)}@sender.example", times=ZONED, zones=zone))
    assert expected in events() and "1601" not in events()


def test__a_zone_begins_on_the_last_weekday_of_a_month_in_1970() -> None:
    zone = [
        line.replace("BYDAY=1SU", "BYDAY=-1SU").replace("19701101", "16010101")
        for line in ZONE
    ]
    send(ics("last@sender.example", times=ZONED, zones=zone))
    assert "DTSTART:19701129T020000" in events()


def test__zones_of_the_same_name_are_kept_apart() -> None:
    token = address()
    other = [line.replace("-0500", "-0900") for line in ZONE]
    for n, zone in enumerate((ZONE, other, ZONE)):
        send(ics(f"apart{n}@sender.example", f"Apart {n}", times=ZONED, zones=zone))
    for uid in uids_in(events()):
        assert "(true)" in accept(uid)
    body = feed(token).replace("\r\n ", "")
    assert body.count("BEGIN:VTIMEZONE") == 2
    names = re.findall(r"^TZID:(\S+)", body, re.M)
    assert len(set(names)) == 2 and "America/New_York" in names
    renamed = next(name for name in names if name != "America/New_York")
    assert re.fullmatch(r"America/New_York-[0-9a-f]{8}", renamed)
    # Each event is in the zone its own sender sent
    blocks = re.findall(r"BEGIN:VEVENT.*?END:VEVENT", body, re.S)
    in_renamed = [b for b in blocks if f"DTSTART;TZID={renamed}:" in b]
    assert len(blocks) == 3 and len(in_renamed) in (1, 2)
    zone_of = {
        name: block
        for block in re.findall(r"BEGIN:VTIMEZONE.*?END:VTIMEZONE", body, re.S)
        for name in re.findall(r"^TZID:(\S+)", block, re.M)
    }
    for block in blocks:
        hit = re.search(r"DTSTART;TZID=([^:]+):", block)
        assert hit and f"DTEND;TZID={hit.group(1)}:" in block
        assert ("Apart 1" in block) == ("-0900" in zone_of[hit.group(1)])


def test__a_zone_made_up_to_have_anothers_new_name_is_not_served() -> None:
    token = address()
    other = [line.replace("-0500", "-0900") for line in ZONE]
    # The later one is served first, and keeps its zone's name
    later = [line.replace("20261202", "20261203") for line in ZONED]
    send(ics("first@sender.example", "First", times=later, zones=ZONE))
    first = only_event()
    send(ics("second@sender.example", "Second", times=ZONED, zones=other))
    (second,) = set(uids_in(events())) - {first}
    assert "(true)" in accept(first) and "(true)" in accept(second)
    (name,) = re.findall(r"^TZID:(America/New_York-\S+)", feed(token), re.M)
    mail("mail_cal_delete", "alice", f'("{second}")', USER_A)
    # `other` gets that name, which the same event has for another zone
    made_up = [line.replace("America/New_York", name) for line in ZONE]
    times = [ZONED[0], ZONED[1].replace("America/New_York", name)]
    send(ics("third@sender.example", "Third", times=times, zones=other + made_up))
    (third,) = set(uids_in(events())) - {first}
    assert "(true)" in accept(third)
    body = feed(token)
    assert "SUMMARY:First" in body and "SUMMARY:Third" not in body
    assert name not in body


def test__an_update_changes_the_event_and_an_older_one_does_not() -> None:
    send(ics("moved@sender.example", "First"))
    uid = only_event()
    assert "(true)" in accept(uid)
    send(ics("moved@sender.example", "Second", sequence=1))
    assert only_event() == uid
    assert "SUMMARY:Second" in events() and "accepted = true" in events()
    # An older one, as mail that was delayed
    send(ics("moved@sender.example", "First", sequence=0))
    assert only_event() == uid and "SUMMARY:Second" in events()
    # The same sequence, written later
    send(ics("moved@sender.example", "Third", sequence=1, stamp="20261203T000000Z"))
    assert only_event() == uid and "SUMMARY:Third" in events()


def test__a_member_does_not_change_an_invitation() -> None:
    send(ics("put@sender.example"))
    uid = only_event()
    refused = put(uid, vevent(uid, "Mine"), zones=[])
    assert "only its sender changes" in refused
    assert "SUMMARY:Test invite" in events()
    # Nor is one put where an invitation may come
    assert "only its sender changes" in put("invitation-later", zones=[])


@pytest.mark.parametrize(
    "sender,organizer,domain",
    [
        ("other@elsewhere.example", ORGANIZER, "sender.example"),
        ("org@sender.example", "mailto:other@elsewhere.example", "sender.example"),
        # A forged From address, delivered by another domain
        ("org@sender.example", ORGANIZER, "elsewhere.example"),
    ],
)
def test__another_sender_organizer_or_domain_changes_nothing(
    sender: str, organizer: str, domain: str
) -> None:
    send(ics("owned@sender.example", "Owned"))
    uid = only_event()
    assert "(true)" in accept(uid)
    text = ics("owned@sender.example", "Forged", sequence=9, organizer=organizer)
    send(text, sender=sender, domain=domain)
    output = events()
    if sender == "org@sender.example" and organizer == ORGANIZER:
        # Its sender's own: nothing, while the one its own domain delivered is
        # kept (docs/protocols.md, D34)
        assert uids_in(output) == [uid] and "SUMMARY:Forged" not in output
    else:
        # A separate one, not answered
        assert len(uids_in(output)) == 2 and uid in uids_in(output)
        assert "SUMMARY:Owned" in output and "accepted = false" in output
    send(
        ics("owned@sender.example", method="CANCEL", sequence=10, organizer=organizer),
        sender=sender,
        domain=domain,
    )
    token = address()
    assert "SUMMARY:Owned" in feed(token)
    assert "STATUS:CANCELLED" not in feed(token)


def test__an_empty_envelope_sender_brings_no_invitation() -> None:
    send(ics("none@sender.example", "Owned"))
    uid = only_event()
    send(ics("none@sender.example", "Forged", sequence=9), domain="")
    assert only_event() == uid and "SUMMARY:Owned" in events()
    send(ics("other@sender.example", "Unnamed"), subject="Unnamed", domain="")
    assert only_event() == uid
    assert "no invitation" in add(message_uid("Unnamed"))


def test__a_cancellation_deletes_the_event() -> None:
    token = address()
    send(ics("off@sender.example", "Called off"))
    uid = only_event()
    assert "(true)" in accept(uid)
    assert "SUMMARY:Called off" in feed(token)
    send(ics("off@sender.example", "Called off", "CANCEL", sequence=1))
    assert uids_in(events()) == []
    assert "Called off" not in feed(token)
    assert "(false)" in mail("mail_cal_delete", "alice", f'("{uid}")', USER_A)
    # An older copy brings it back no more; a later one does, not answered
    send(ics("off@sender.example", "Called off"))
    assert uids_in(events()) == []
    send(ics("off@sender.example", "Back on", sequence=2))
    assert only_event() == uid and "SUMMARY:Back on" in events()
    assert "accepted = false" in events()
    # Deleted, it stays deleted, whatever its sender sends
    assert "(true)" in mail("mail_cal_delete", "alice", f'("{uid}")', USER_A)
    send(ics("off@sender.example", "Back again", sequence=3))
    assert uids_in(events()) == []


def test__a_cancellation_of_no_event_adds_none() -> None:
    send(ics("unknown@sender.example", method="CANCEL"))
    assert uids_in(events()) == []


def test__a_message_adds_a_deleted_invitation_again() -> None:
    send(ics("again@sender.example", "Again"), subject="Addagain")
    uid = only_event()
    message = message_uid("Addagain")
    assert "(false)" in add(message)
    assert "(true)" in accept(uid)
    mail("mail_cal_delete", "alice", f'("{uid}")', USER_A)
    assert "(true)" in add(message)
    assert only_event() == uid and "accepted = false" in events()


@pytest.mark.parametrize("method", ["REQUEST", "CANCEL"])
def test__a_message_adds_no_outdated_invitation(method: str) -> None:
    name = f"Outdated{method.lower()}"
    send(ics(f"{name}@sender.example", "Before"), subject=name)
    mail("mail_cal_delete", "alice", f'("{only_event()}")', USER_A)
    # What its sender sends after the delete counts
    send(ics(f"{name}@sender.example", "After", method, sequence=1), subject="Later")
    assert "changed or canceled" in add(message_uid(name))
    assert uids_in(events()) == []


def test__mail_without_an_invitation_adds_none() -> None:
    assert re.search(OK, deliver("Plainmail", "<plain@sender.example>"))
    wait_until_drained()
    assert "no invitation" in add(message_uid("Plainmail"))
    assert "no such message" in add(999_999)
    send(ics("c@sender.example", method="CANCEL"), subject="Cancelmail")
    assert "no invitation" in add(message_uid("Cancelmail"))


def test__mail_in_spam_adds_none() -> None:
    mail("mail_block", "alice", '("org@sender.example")', USER_A)
    send(ics("spam@sender.example"), subject="Spammed")
    assert uids_in(events()) == []
    message = uids(found(USER_A, "Spammed", folder=2))[0]
    assert "in Spam" in add(message)
    # Not spam after all: added by the member
    move(message, 0)
    assert uids_in(events()) == []
    assert "(true)" in add(message)


def test__marking_mail_as_spam_removes_its_unanswered_event() -> None:
    send(ics("a@sender.example", "Unanswered"), subject="Spamone")
    unanswered = only_event()
    send(ics("b@sender.example", "Answered"), subject="Spamtwo")
    (answered,) = set(uids_in(events())) - {unanswered}
    assert "(true)" in accept(answered)
    move(message_uid("Spamone"), 1)  # Trash keeps it
    assert len(uids_in(events())) == 2
    move(uids(found(USER_A, "Spamone", folder=1))[0], 2)
    move(message_uid("Spamtwo"), 2)
    assert only_event() == answered


@pytest.mark.parametrize(
    "text",
    [
        ics("x", method="PUBLISH"),
        ics("x", method="REPLY"),
        ics("x").replace("METHOD:REQUEST\r\n", ""),
        *(ics("x", extra=[f"RRULE:{rule}"]) for rule in REFUSED_RULES),
        ics("x", extra=["RDATE:20261203T210000Z"]),
        ics("x", extra=["RRULE:FREQ=DAILY", "RRULE:FREQ=WEEKLY"]),
        ics("x", extra=["RRULE:FREQ=DAILY", "EXDATE:oops"]),
        ics("x", extra=["RRULE:FREQ=DAILY", "EXDATE;VALUE=DATE:20261203"]),
        ics(
            "x",
            times=["DTSTART;VALUE=DATE:20280229"],
            extra=["RRULE:FREQ=YEARLY"],
        ),
        ics("x", extra=["RECURRENCE-ID:20261202T210000Z", "RRULE:FREQ=DAILY"]),
        ics("x", extra=["RECURRENCE-ID;RANGE=THISANDFUTURE:20261202T210000Z"]),
        ics("x", times=[]),
        ics("x", times=["DTSTART:20261302T210000Z"]),
        ics("x", times=["DTSTART:99991202T210000Z"]),
        ics("x", times=["DTSTART:20261202T210000Z", "DTEND:20261202T200000Z"]),
        ics("x", times=["DTSTART:20261202T210000Z", "DTEND:20991202T210000Z"]),
        ics("x", times=["DTSTART:20261202T210000Z", "DURATION:-PT1H"]),
        ics("x", times=["DTSTART;VALUE=DATE:20261202", "DTEND:20261203T000000Z"]),
        ics("x", times=ZONED),  # in a zone it does not define
        ics("x", times=ZONED, zones=[l.replace("YEARLY", "SECONDLY") for l in ZONE]),
        ics("x", times=ZONED, zones=[l.replace("BYMONTH=3;", "") for l in ZONE]),
        ics("x", times=ZONED, zones=[l.replace("-0500", "oops") for l in ZONE]),
        # Farther from UTC than the span of an event allows for
        ics("x", times=ZONED, zones=[l.replace("-0500", "+1500") for l in ZONE]),
        ics("x", times=ZONED, zones=[l.replace("-0500", "+140030") for l in ZONE]),
        ics("x", times=ZONED, zones=[l.replace("-0500", "-140030") for l in ZONE]),
        # Not in UTC
        ics(
            "x",
            times=ZONED,
            zones=[l.replace("2SU", "2SU;UNTIL=20301202T210000") for l in ZONE],
        ),
        ics("x", extra=["END:VEVENT", "BEGIN:VEVENT", "UID:y", *UTC]),
        ics("x").replace("END:VEVENT", "END:VTODO"),
        ics("x").replace("UID:x\r\n", ""),
        ics("x").replace("SEQUENCE:0", "SEQUENCE:-1"),
        ics("x") + ics("x"),
        ics("x", extra=["X:" + "y" * 70_000]),
        "",
    ],
)
def test__anything_else_is_mail_like_any_other(text: str) -> None:
    subject = f"Other{next(MESSAGES)}"
    send(text, subject=subject)
    assert uids_in(events()) == []
    # Processed all the same
    assert message_uid(subject) > 0


@pytest.mark.parametrize("rule", TAKEN_RULES)
def test__a_repeat_is_kept(rule: str) -> None:
    send(ics(f"rule{next(MESSAGES)}@sender.example", extra=[f"RRULE:{rule}"]))
    assert set(re.findall(r"RRULE:([^\\]+)", events())) == {rule}
    # A month later it is still on the calendar
    late = listed(1_798_800_000, 1_798_800_000 + 60)  # 2027-01-01
    ends = "UNTIL" in rule or "COUNT" in rule
    assert (only_event() in uids_in(late)) != ends


def one_date(uid: str, hour: int, sequence: int = 1, method: str = "REQUEST") -> str:
    """The date 3 December 2026, 21:00 UTC, of a repeat, changed or cancelled"""
    return ics(
        uid,
        "Moved",
        method,
        sequence,
        times=[f"DTSTART:20261203T{hour}0000Z", f"DTEND:20261203T{hour}3000Z"],
        extra=["RECURRENCE-ID:20261203T210000Z"],
    )


def test__a_changed_date_is_an_event_of_its_own() -> None:
    token = address()
    send(ics("daily@sender.example", "Daily", extra=DAILY))
    uid = only_event()
    assert "(true)" in accept(uid)
    send(one_date("daily@sender.example", 23), subject="Movedate")
    output = events()
    (moved,) = set(uids_in(output)) - {uid}
    assert "EXDATE:20261203T210000Z" in output and "RRULE:FREQ=DAILY" in output
    # Accepted with its repeat
    assert "accepted = false" not in output
    assert "DTSTART:20261203T230000Z" in feed(token)
    # Not its sender's last word: it moves on
    send(one_date("daily@sender.example", 22, sequence=2))
    assert "DTSTART:20261203T220000Z" in events() and len(uids_in(events())) == 2
    # A new text of the repeat keeps the date, an end after it too, and a new
    # rule starts over
    send(ics("daily@sender.example", "Daily too", sequence=3, extra=DAILY))
    assert "EXDATE:20261203T210000Z" in events() and moved in uids_in(events())
    until = ["RRULE:FREQ=DAILY;INTERVAL=1;UNTIL=20261210T210000Z"]
    send(ics("daily@sender.example", "Until", sequence=4, extra=until))
    assert "EXDATE:20261203T210000Z" in events() and moved in uids_in(events())
    send(
        ics("daily@sender.example", "W", sequence=5, extra=["RRULE:FREQ=WEEKLY"]),
    )
    assert "EXDATE" not in events() and only_event() == uid


def test__a_repeat_that_ends_earlier_drops_the_dates_after_its_end() -> None:
    send(ics("short@sender.example", "Short", extra=DAILY))
    uid = only_event()
    send(one_date("short@sender.example", 23).replace("20261203", "20261205"))
    assert len(uids_in(events())) == 2
    until = ["RRULE:FREQ=DAILY;UNTIL=20261202T210000Z"]
    send(ics("short@sender.example", "Short", sequence=2, extra=until))
    assert only_event() == uid


def test__a_last_date_that_moved_stays_where_its_day_is_later_than_in_utc() -> None:
    zone = [
        "BEGIN:VTIMEZONE",
        "TZID:Asia/Tokyo",
        "BEGIN:STANDARD",
        "DTSTART:19700101T000000",
        "TZOFFSETFROM:+0900",
        "TZOFFSETTO:+0900",
        "END:STANDARD",
        "END:VTIMEZONE",
    ]
    start = "DTSTART;TZID=Asia/Tokyo:202612{}T{}0000"
    until = ["RRULE:FREQ=DAILY;UNTIL=20261209T230000Z"]
    times = [start.format("02", "08")]
    send(ics("east@sender.example", "East", times=times, zones=zone, extra=until))
    uid = only_event()
    date = "RECURRENCE-ID;TZID=Asia/Tokyo:20261210T080000"
    times = [start.format("10", "09")]
    send(
        ics(
            "east@sender.example",
            "Last",
            "REQUEST",
            1,
            "20261202T152400Z",
            times,
            zone,
            [date],
        )
    )
    assert len(uids_in(events())) == 2
    times = [start.format("02", "08")]
    send(
        ics(
            "east@sender.example",
            "East too",
            "REQUEST",
            2,
            "20261202T152400Z",
            times,
            zone,
            until,
        )
    )
    assert uid in uids_in(events()) and len(uids_in(events())) == 2
    assert "EXDATE;TZID=Asia/Tokyo:20261210T080000" in events()


def test__a_cancelled_date_leaves_the_repeat() -> None:
    send(ics("some@sender.example", "Some", extra=DAILY))
    uid = only_event()
    send(one_date("some@sender.example", 21, method="CANCEL"))
    assert only_event() == uid and "EXDATE:20261203T210000Z" in events()
    assert "STATUS:CONFIRMED" in events()
    # One its sender does not own changes nothing
    send(
        one_date("some@sender.example", 21, 5, "CANCEL").replace(
            "20261203", "20261204"
        ),
        sender="other@elsewhere.example",
    )
    assert "EXDATE:20261204" not in events()


def test__a_repeat_arrives_with_the_dates_that_differ() -> None:
    both = ics("both@sender.example", "Both", extra=DAILY)
    moved = one_date("both@sender.example", 23)
    start = moved.index("BEGIN:VEVENT")
    send(both)
    uid = only_event()
    send(both.replace("END:VCALENDAR", moved[start:].strip()))
    assert len(uids_in(events())) == 2 and "EXDATE:20261203T210000Z" in events()
    # Cancelled, all of it leaves the calendar, and none of it comes back
    # with an older copy
    send(ics("both@sender.example", method="CANCEL", sequence=9))
    assert uids_in(events()) == []
    assert "(false)" in mail("mail_cal_delete", "alice", f'("{uid}")', USER_A)
    send(both.replace("END:VCALENDAR", moved[start:].strip()))
    assert uids_in(events()) == []


def test__spam_takes_a_moved_date_back_to_its_repeat() -> None:
    send(ics("back@sender.example", "Back", extra=DAILY))
    uid = only_event()
    send(one_date("back@sender.example", 23), subject="Spamdate")
    assert len(uids_in(events())) == 2
    move(message_uid("Spamdate"), 2)
    assert only_event() == uid and "EXDATE" not in events()


def test__a_date_that_comes_before_its_repeat_is_out_of_it() -> None:
    send(one_date("early@sender.example", 23))
    send(ics("early@sender.example", "Early", extra=DAILY))
    assert len(uids_in(events())) == 2 and "EXDATE:20261203T210000Z" in events()


def test__a_deleted_date_stays_out_when_mail_goes_to_spam() -> None:
    send(ics("gone@sender.example", "Gone", extra=DAILY), subject="Gonemail")
    uid = only_event()
    send(one_date("gone@sender.example", 23))
    (moved,) = set(uids_in(events())) - {uid}
    mail("mail_cal_delete", "alice", f'("{moved}")', USER_A)
    message = message_uid("Gonemail")
    move(message, 2)
    assert uids_in(events()) == []
    # What its sender sends of the date adds nothing, also in the repeat
    send(one_date("gone@sender.example", 22, sequence=2))
    move(message, 0)
    assert "(true)" in add(message)
    assert only_event() == uid and "EXDATE:20261203T210000Z" in events()


def test__a_called_off_date_stays_called_off() -> None:
    send(ics("late@sender.example", "Late", extra=DAILY))
    uid = only_event()
    send(one_date("late@sender.example", 21, sequence=2, method="CANCEL"))
    # A change to it that was delayed
    send(one_date("late@sender.example", 23, sequence=1))
    assert only_event() == uid and "EXDATE:20261203T210000Z" in events()


def test__an_old_message_brings_no_date_back() -> None:
    old = ics("old@sender.example", "Old", extra=DAILY)
    moved = one_date("old@sender.example", 23)
    both = old.replace("END:VCALENDAR", moved[moved.index("BEGIN:VEVENT") :].strip())
    send(both)
    assert len(uids_in(events())) == 2
    weekly = ["RRULE:FREQ=WEEKLY"]
    send(ics("old@sender.example", "New", sequence=4, extra=weekly))
    uid = only_event()
    send(both)
    assert only_event() == uid and "EXDATE" not in events()


def test__a_one_off_lets_no_dates_into_the_feed() -> None:
    token = address()
    send(ics("once@sender.example", "Once"))
    assert "(true)" in accept(only_event())
    send(one_date("once@sender.example", 23))
    assert "accepted = false" in events()
    assert feed(token).count("BEGIN:VEVENT") == 1


def test__accepting_a_one_off_accepts_no_dates() -> None:
    token = address()
    send(one_date("first@sender.example", 23, sequence=0))
    (date,) = uids_in(events())
    send(ics("first@sender.example", "First"))
    (uid,) = set(uids_in(events())) - {date}
    assert "(true)" in accept(uid)
    assert feed(token).count("BEGIN:VEVENT") == 1
    assert "(true)" in accept(date)
    # Nor does deleting it delete them
    mail("mail_cal_delete", "alice", f'("{uid}")', USER_A)
    assert only_event() == date


def test__a_cancelled_repeat_deletes_the_one_date_that_is_here() -> None:
    send(one_date("alone@sender.example", 23))
    assert "(true)" in accept(only_event())
    send(ics("alone@sender.example", method="CANCEL", sequence=2))
    assert uids_in(events()) == []
    # The date sent again, as before the cancellation, stays out
    send(one_date("alone@sender.example", 23))
    assert uids_in(events()) == []


def test__a_deleted_repeat_added_again_lacks_its_deleted_dates() -> None:
    send(ics("again@sender.example", "Again", extra=DAILY), subject="Againmail")
    uid = only_event()
    send(one_date("again@sender.example", 23), subject="Againdate")
    mail("mail_cal_delete", "alice", f'("{uid}")', USER_A)
    assert uids_in(events()) == []
    assert "(true)" in add(message_uid("Againmail"))
    assert only_event() == uid and "EXDATE:20261203T210000Z" in events()
    # The date is in a message of its own
    assert "(true)" in add(message_uid("Againdate"))
    assert len(uids_in(events())) == 2


def test__an_older_cancel_keeps_the_dates_added_back_to_a_deleted_repeat() -> None:
    send(ics("back@sender.example", "Back", extra=DAILY, sequence=1), subject="Back")
    uid = only_event()
    send(one_date("back@sender.example", 23, sequence=2), subject="Backdate")
    mail("mail_cal_delete", "alice", f'("{uid}")', USER_A)
    assert uids_in(events()) == []
    assert "(true)" in add(message_uid("Backdate"))
    (date,) = uids_in(events())
    # Older than the repeat the member deleted, and as old: it calls nothing off
    for sequence in [0, 1]:
        send(ics("back@sender.example", method="CANCEL", sequence=sequence))
        assert only_event() == date
    # A later one does
    send(ics("back@sender.example", method="CANCEL", sequence=3))
    assert uids_in(events()) == []


def test__an_empty_uid_accepts_nothing() -> None:
    send(ics("empty@sender.example"))
    assert "(false)" in accept("")
    assert "accepted = false" in events()


def test__accepting_a_repeat_accepts_its_dates() -> None:
    token = address()
    send(ics("all@sender.example", "All", extra=DAILY))
    uid = only_event()
    send(one_date("all@sender.example", 23))
    assert "(true)" in accept(uid)
    assert "accepted = false" not in events()
    assert feed(token).count("BEGIN:VEVENT") == 2


def test__all_day_and_other_spans() -> None:
    send(ics("day@sender.example", "Day", times=["DTSTART;VALUE=DATE:20261202"]))
    assert "DTSTART;VALUE=DATE:20261202" in events()
    send(
        ics(
            "length@sender.example",
            "Length",
            times=["DTSTART:20261202T210000Z", "DURATION:P1DT1H"],
        )
    )
    assert "DURATION:P1DT3600S" in events()
    # A sender's zone name is written anew
    zone = [l.replace("TZID:America/New_York", "TZID:(UTC-05:00) East") for l in ZONE]
    send(
        ics(
            "named@sender.example",
            "Named",
            times=['DTSTART;TZID="(UTC-05:00) East":20261202T160000'],
            zones=zone,
        )
    )
    assert "DTSTART;TZID=_UTC-05_00__East:20261202T160000" in events()


def fill(at: int) -> None:
    """500 unanswered invitations, one a second from `at` on"""
    call(
        "dev_file_exec",
        '("alice", "DELETE FROM events; DELETE FROM invitations; WITH '
        "RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < "
        "500) INSERT INTO events(uid, vevent, starts, ends, modified_ns) "
        f"SELECT 'fill-' || i, '', {at} + i, {at} + i, 0 FROM n; "
        "INSERT INTO invitations SELECT uid, 's', '', '', 0, 0, 0, '', '' "
        'FROM events")',
    )


def test__unanswered_invitations_do_not_fill_the_calendar() -> None:
    fill(FOREVER)
    send(ics("full@sender.example", "Full"), subject="Fullmail")
    assert uids_in(events()) == []
    assert "calendar is full" in add(message_uid("Fullmail"))
    # One that is over makes room
    fill(1_000)
    send(ics("room@sender.example", "Room"))
    assert "SUMMARY:Room" in listed(2_000, FOREVER)
    assert uids_in(listed(1_001, 1_003)) == ["fill-2"]


def test__a_full_calendar_takes_a_changed_date_of_an_accepted_repeat() -> None:
    fill(FOREVER)
    call("dev_file_exec", '("alice", "DELETE FROM invitations WHERE uid = \'fill-1\'")')
    send(ics("busy@sender.example", "Busy", extra=DAILY))
    (uid,) = set(uids_in(listed(0, FOREVER, limit=200)))
    assert "(true)" in accept(uid)
    call(
        "dev_file_exec",
        '("alice", "INSERT INTO invitations '
        "VALUES('fill-1', 's', '', '', 0, 0, 0, '', '')\")",
    )
    send(one_date("busy@sender.example", 23))
    assert "DTSTART:20261203T230000Z" in listed(0, FOREVER, limit=200)


def test__a_date_that_makes_room_stays_out_of_its_repeat() -> None:
    send(ics("room@sender.example", "Long", extra=DAILY))
    uid = only_event()
    send(one_date("room@sender.example", 23))
    # The date is over, and the calendar full of others that are not
    call(
        "dev_file_exec",
        f'("alice", "UPDATE events SET starts = 1, ends = 1 WHERE uid != \'{uid}\'; '
        "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n "
        "WHERE i < 498) INSERT INTO invitations "
        "SELECT 'fill-' || i, 's', '', '', 0, 0, 0, '', '' FROM n\")",
    )
    send(ics("more@sender.example", "More"))
    assert "SUMMARY:More" in events() and "SUMMARY:Moved" not in events()
    assert "EXDATE:20261203T210000Z" in events()


def test__calendars_are_apart() -> None:
    send(ics("apart@sender.example"))
    uid = only_event()
    assert "(false)" in mail("mail_cal_accept", "bob", f'("{uid}")', USER_B)


# Answers by mail. The first test runs before any bridge is set: the canister is
# reinstalled for this module, and these tests run in the file's order.


def answer(uid: str, accept: bool = True) -> str:
    return mail("mail_cal_answer", "alice", f'("{uid}", {str(accept).lower()})', USER_A)


def answered(uid: str, accept: bool = True) -> Tuple[str, str]:
    """The answer's sent message, and its calendar, with each byte that is no
    UTF-8 as a surrogate"""
    return sent_calendar(answer(uid, accept))


def sent_calendar(output: str) -> Tuple[str, str]:
    """The sent message whose id a call replied, and its calendar"""
    found = re.search(r"\(([\d_]+)\s*(?::\s*nat64)?,?\s*\)", output)
    assert found, output
    sent = mail("mail_outbox_get", "alice", f"({found.group(1)} : nat64)", USER_A)
    assert 'filename = "invite.ics"' in sent
    return sent, blob_of(sent, "content").decode(errors="surrogateescape")


def test__a_refused_answer_leaves_the_invitation_unanswered() -> None:
    send(ics("nobridge@sender.example"))
    uid = only_event()
    assert "sending is not configured" in answer(uid)
    assert "accepted = false" in events()


@pytest.fixture
def bridge() -> None:
    # Nothing receives what it is sent: the message only waits in the outbox
    call("admin_set_bridge", '(principal "aaaaa-aa")')


def test__accepting_sends_the_answer_to_the_organizer(bridge: None) -> None:
    token = address()
    send(ics("yes@sender.example", "Lunch\\, then a walk"))
    uid = only_event()
    assert 'organizer = opt "org@sender.example"' in events()
    sent, reply = answered(uid)
    assert 'to = vec { "org@sender.example" }' in sent
    assert 'subject = "Accepted: Lunch, then a walk"' in sent
    assert f"alice@{DOMAIN} accepted this invitation." in sent
    lines = reply.replace("\r\n ", "").split("\r\n")
    assert lines[:5] == [
        "BEGIN:VCALENDAR",
        "PRODID:-//email-canister//calendar//EN",
        "VERSION:2.0",
        "METHOD:REPLY",
        "BEGIN:VEVENT",
    ]
    assert "UID:yes@sender.example" in lines and "SEQUENCE:0" in lines
    assert "ORGANIZER:mailto:org@sender.example" in lines
    assert f"ATTENDEE;PARTSTAT=ACCEPTED:mailto:alice@{DOMAIN}" in lines
    assert "SUMMARY:Lunch\\, then a walk" in lines
    # The organizer's calendar loads no event from an answer without its times
    assert lines[5:8] == ["UID:yes@sender.example", *UTC]
    assert re.fullmatch(r"DTSTAMP:\d{8}T\d{6}Z", lines[8]), lines
    assert reply.endswith("END:VEVENT\r\nEND:VCALENDAR\r\n")
    assert "accepted = true" in events() and "SUMMARY:Lunch" in feed(token)


def test__an_answer_carries_its_event_s_zone(bridge: None) -> None:
    send(ics("zoned-answer@sender.example", times=ZONED, zones=ZONE))
    _, reply = answered(only_event())
    lines = reply.replace("\r\n ", "").split("\r\n")
    zone, event = lines.index("BEGIN:VTIMEZONE"), lines.index("BEGIN:VEVENT")
    assert lines[:4] == [
        "BEGIN:VCALENDAR",
        "PRODID:-//email-canister//calendar//EN",
        "VERSION:2.0",
        "METHOD:REPLY",
    ]
    assert zone == 4 and lines.index("END:VTIMEZONE") < event
    assert "TZID:America/New_York" in lines[zone:event]
    assert lines[event + 2 : event + 4] == ZONED


def test__a_line_without_a_character_start_is_folded(bridge: None) -> None:
    send(ics("bytes@sender.example"))
    uid = only_event()
    # No mail brings these bytes: the text from mail is UTF-8
    junk = "80" * 100
    call(
        "dev_file_exec",
        '("alice", "UPDATE events SET vevent = replace(vevent, \'DTEND:\', '
        f"'DTEND;X-JUNK=' || CAST(X'{junk}' AS TEXT) || ':')\")",
    )
    reply = answered(uid)[1].encode(errors="surrogateescape")
    assert all(len(line) <= 75 for line in reply.split(b"\r\n"))
    lines = reply.replace(b"\r\n ", b"").split(b"\r\n")
    assert b"DTEND;X-JUNK=" + bytes.fromhex(junk) + b":20261202T220000Z" in lines


def test__declining_sends_the_answer_and_deletes_the_event(bridge: None) -> None:
    send(ics("no@sender.example", sequence=2))
    uid = only_event()
    sent, reply = answered(uid, accept=False)
    assert 'subject = "Declined: Test invite"' in sent
    assert f"ATTENDEE;PARTSTAT=DECLINED:mailto:alice@{DOMAIN}" in reply
    assert "SEQUENCE:2\r\n" in reply
    assert uids_in(events()) == []
    # It stays deleted when its sender changes it
    send(ics("no@sender.example", "Changed", sequence=3))
    assert uids_in(events()) == []
    assert "no such invitation" in answer(uid)


def test__a_date_of_a_repeat_is_answered_with_its_whole_event(bridge: None) -> None:
    send(ics("each@sender.example", "Each", extra=DAILY))
    whole = only_event()
    send(one_date("each@sender.example", 23))
    (date,) = set(uids_in(events())) - {whole}
    _, reply = answered(date)
    assert "UID:each@sender.example" in reply and "RECURRENCE-ID" not in reply
    assert "\r\nRRULE:FREQ=DAILY\r\n" in reply and "\r\nDTSTART:" in reply
    assert "SUMMARY:Each" in reply and "SEQUENCE:0" in reply
    assert "accepted = false" not in events()


def test__a_date_of_a_one_off_is_not_answered_as_the_one_off(bridge: None) -> None:
    send(ics("single@sender.example", "Single"))
    whole = only_event()
    send(one_date("single@sender.example", 23))
    (date,) = set(uids_in(events())) - {whole}
    assert "this date cannot be answered by mail" in answer(date)
    assert "accepted = true" not in events()


def test__a_date_of_a_deleted_repeat_is_not_answered(bridge: None) -> None:
    send(ics("gone@sender.example", "Gone", extra=DAILY))
    whole = only_event()
    send(one_date("gone@sender.example", 23))
    (date,) = set(uids_in(events())) - {whole}
    # As when the repeat is deleted and its sender sends the date again
    call(
        "dev_file_exec",
        f'("alice", "UPDATE invitations SET state = 2 WHERE uid = \'{whole}\'; '
        f"DELETE FROM events WHERE uid = '{whole}'\")",
    )
    assert "this date cannot be answered by mail" in answer(date)
    assert "accepted = false" in events()


def test__an_invitation_with_no_organizer_to_answer_is_accepted_alone(
    bridge: None,
) -> None:
    send(ics("noone@sender.example", organizer="mailto:nobody"))
    uid = only_event()
    assert "organizer = null" in events()
    assert "cannot be answered by mail" in answer(uid)
    assert "(true)" in accept(uid)


def test__a_cancelled_invitation_is_not_answered(bridge: None) -> None:
    send(ics("off@sender.example"))
    uid = only_event()
    send(ics("off@sender.example", method="CANCEL", sequence=1))
    assert "the invitation is canceled" in answer(uid)
    assert "no such invitation" in answer("no-such")


def test__an_invitation_from_before_answers_once_its_sender_updates_it(
    bridge: None,
) -> None:
    send(ics("old@sender.example"))
    uid = only_event()
    # As the schema's upgrade leaves it
    call(
        "dev_file_exec",
        "(\"alice\", \"UPDATE invitations SET organizer = '', source = ''\")",
    )
    assert "organizer = null" in events()
    assert "cannot be answered by mail" in answer(uid)
    send(ics("old@sender.example", "Moved", sequence=1))
    assert 'organizer = opt "org@sender.example"' in events()
    _, reply = answered(uid)
    assert "UID:old@sender.example" in reply and "SUMMARY:Moved" in reply


def test__a_long_title_makes_a_short_subject(bridge: None) -> None:
    send(ics("long@sender.example", "é" * 400))
    sent, reply = answered(only_event())
    subject = text(sent, "subject")
    assert subject == "Accepted: " + "é" * 95
    assert "é" * 400 in reply.replace("\r\n ", "")


# A member's events with guests: invitations and cancellations sent from the
# mailbox, and the guests' answers by mail

GUESTS = ("guest@guest.example", "two@guest.example")


def put_with_guests(
    uid: str = "party",
    sequence: int = 0,
    guests: Tuple[str, ...] = GUESTS,
    organizer: Optional[str] = f"alice@{DOMAIN}",
    extra: Optional[List[str]] = None,
    summary: Optional[str] = "Party",
) -> None:
    lines = [
        "BEGIN:VEVENT",
        f"UID:{uid}",
        "DTSTAMP:20261202T120000Z",
        f"SEQUENCE:{sequence}",
        "DTSTART:20261210T180000Z",
        "DTEND:20261210T190000Z",
        *([f"SUMMARY:{summary}"] if summary is not None else []),
        *([f"ORGANIZER:mailto:{organizer}"] if organizer else []),
        *(f"ATTENDEE;PARTSTAT=NEEDS-ACTION;RSVP=TRUE:mailto:{g}" for g in guests),
        *(extra or []),
        "END:VEVENT",
    ]
    assert put(uid, "\r\n".join(lines), zones=[]) == "()"


def to_guests(uid: str, guests: Tuple[str, ...], cancel: bool = False) -> str:
    method = "mail_cal_uninvite" if cancel else "mail_cal_invite"
    names = "; ".join(f'"{g}"' for g in guests)
    return mail(method, "alice", f'("{uid}", vec {{ {names} }})', USER_A)


def test__guests_are_sent_the_event_as_an_invitation(bridge: None) -> None:
    put_with_guests()
    sent, invite = sent_calendar(to_guests("party", ("guest@guest.example",)))
    assert 'to = vec { "guest@guest.example" }' in sent
    assert 'subject = "Invitation: Party"' in sent
    assert f"alice@{DOMAIN} invites you to this event: <b>Party</b>" in sent
    lines = invite.replace("\r\n ", "").split("\r\n")
    assert lines[:5] == [
        "BEGIN:VCALENDAR",
        "PRODID:-//email-canister//calendar//EN",
        "VERSION:2.0",
        "METHOD:REQUEST",
        "BEGIN:VEVENT",
    ]
    assert f"ORGANIZER:mailto:alice@{DOMAIN}" in lines
    assert "ATTENDEE;PARTSTAT=NEEDS-ACTION;RSVP=TRUE:mailto:two@guest.example" in lines
    assert invite.endswith("END:VEVENT\r\nEND:VCALENDAR\r\n")
    # A change is sent the same way: the guest's calendar tells it by its
    # SEQUENCE
    put_with_guests(sequence=1)
    sent, invite = sent_calendar(to_guests("party", GUESTS))
    assert 'subject = "Invitation: Party"' in sent and "SEQUENCE:1\r\n" in invite


def test__an_invitation_carries_its_event_s_zone(bridge: None) -> None:
    block = "\r\n".join(
        [
            "BEGIN:VEVENT",
            "UID:zoned-party",
            "DTSTAMP:20261202T120000Z",
            "DTSTART;TZID=Europe/Amsterdam:20261210T180000",
            "DTEND;TZID=Europe/Amsterdam:20261210T190000",
            f"ORGANIZER:mailto:alice@{DOMAIN}",
            "ATTENDEE:mailto:guest@guest.example",
            "END:VEVENT",
        ]
    )
    assert put("zoned-party", block) == "()"
    _, invite = sent_calendar(to_guests("zoned-party", ("guest@guest.example",)))
    lines = invite.replace("\r\n ", "").split("\r\n")
    assert lines[4] == "BEGIN:VTIMEZONE" and "TZID:Europe/Amsterdam" in lines
    assert lines.index("END:VTIMEZONE") < lines.index("BEGIN:VEVENT")


def test__an_invitation_goes_only_to_its_event_s_guests(bridge: None) -> None:
    put_with_guests()
    assert "is not a guest of the event" in to_guests(
        "party", ("stranger@guest.example",)
    )
    assert "the organizer is not one of the guests" in to_guests(
        "party", (f"alice@{DOMAIN}",)
    )
    assert "invalid address" in to_guests("party", ("no address",))
    assert "no guests" in to_guests("party", ())
    many = tuple(f"g{i}@guest.example" for i in range(51))
    assert "too many guests" in to_guests("party", many)
    assert "no such event" in to_guests("nothing", ("guest@guest.example",))
    # Only from the mailbox that organizes it, and an alarm's attendee is none
    put_with_guests("theirs", organizer="someone@else.example")
    assert "not organized from this mailbox" in to_guests(
        "theirs", ("guest@guest.example",)
    )
    put_with_guests("unorganized", organizer=None)
    assert "not organized from this mailbox" in to_guests(
        "unorganized", ("guest@guest.example",)
    )
    put_with_guests(
        "alarmed",
        guests=(),
        extra=[
            "BEGIN:VALARM",
            "ACTION:EMAIL",
            "ATTENDEE:mailto:guest@guest.example",
            "TRIGGER:-PT15M",
            "END:VALARM",
        ],
    )
    assert "is not a guest of the event" in to_guests(
        "alarmed", ("guest@guest.example",)
    )
    # An invitation is its sender's to send
    send(ics("theirs@sender.example"))
    (invited,) = [u for u in uids_in(events()) if u.startswith("invitation-")]
    assert "only its sender sends" in to_guests(invited, ("guest@guest.example",))


def test__guests_taken_off_are_told_it_is_cancelled(bridge: None) -> None:
    put_with_guests(sequence=3, guests=("guest@guest.example",))
    sent, cancel = sent_calendar(
        to_guests("party", ("two@guest.example",), cancel=True)
    )
    assert 'to = vec { "two@guest.example" }' in sent
    assert 'subject = "Canceled: Party"' in sent
    lines = cancel.replace("\r\n ", "").split("\r\n")
    assert lines[3] == "METHOD:CANCEL"
    event = lines[lines.index("BEGIN:VEVENT") : lines.index("END:VEVENT")]
    assert event[:3] == ["BEGIN:VEVENT", "UID:party", event[2]]
    assert re.fullmatch(r"DTSTAMP:\d{8}T\d{6}Z", event[2])
    # Later than the version the guest had
    assert "SEQUENCE:4" in event
    assert f"ORGANIZER:mailto:alice@{DOMAIN}" in event
    assert "ATTENDEE:mailto:two@guest.example" in event
    assert "ATTENDEE:mailto:guest@guest.example" not in "\r\n".join(event)
    assert "DTSTART:20261210T180000Z" in event
    # Taken off: the event goes on for the others
    assert "STATUS:CANCELLED" not in event
    # Before a delete, the guests still on it are told the event is called off
    _, whole = sent_calendar(to_guests("party", ("GUEST@guest.example",), cancel=True))
    assert "\r\nSTATUS:CANCELLED\r\n" in whole
    # Only from the mailbox that organizes it
    put_with_guests("theirs", organizer="someone@else.example")
    assert "not organized from this mailbox" in to_guests(
        "theirs", ("guest@guest.example",), cancel=True
    )


def reply(
    uid: str = "party",
    attendee: str = "guest@guest.example",
    partstat: str = "ACCEPTED",
    stamp: str = "20261203T120000Z",
    extra: Optional[List[str]] = None,
) -> str:
    """A guest's answer, as a calendar service writes it"""
    return "\r\n".join(
        [
            "BEGIN:VCALENDAR",
            "PRODID:-//Example//Calendar//EN",
            "VERSION:2.0",
            "METHOD:REPLY",
            "BEGIN:VEVENT",
            f"UID:{uid}",
            f"DTSTAMP:{stamp}",
            f"ORGANIZER:mailto:alice@{DOMAIN}",
            f'ATTENDEE;CN="A Guest";PARTSTAT={partstat}:mailto:{attendee}',
            "SEQUENCE:0",
            "DTSTART:20261210T180000Z",
            *(extra or []),
            "END:VEVENT",
            "END:VCALENDAR",
            "",
        ]
    )


def answer_from(
    ics_text: Union[str, bytes],
    sender: str = "guest@guest.example",
    domain: str = "guest.example",
) -> None:
    send(ics_text, "Accepted: Party", sender=sender, domain=domain)


def guest_line(guest: str = "guest@guest.example") -> str:
    lines = events().replace("\\r\\n ", "").split("\\r\\n")
    (line,) = [x for x in lines if x.endswith(f":mailto:{guest}")]
    return line


def test__a_guest_s_answer_marks_them_in_the_event() -> None:
    put_with_guests()
    answer_from(reply())
    assert guest_line() == (
        "ATTENDEE;RSVP=TRUE;PARTSTAT=ACCEPTED:mailto:guest@guest.example"
    )
    assert guest_line("two@guest.example").endswith(
        "PARTSTAT=NEEDS-ACTION;RSVP=TRUE:mailto:two@guest.example"
    )
    # An older answer that comes later changes nothing; a later one does
    answer_from(reply(partstat="DECLINED", stamp="20261203T110000Z"))
    assert "PARTSTAT=ACCEPTED" in guest_line()
    answer_from(reply(partstat="TENTATIVE", stamp="20261203T130000Z"))
    assert "PARTSTAT=TENTATIVE" in guest_line()
    # A member's save of a copy read before the answer came keeps it
    put_with_guests(sequence=1)
    assert "PARTSTAT=TENTATIVE" in guest_line()
    # In any case
    answer_from(
        reply(attendee="Two@Guest.Example", partstat="DECLINED"),
        sender="Two@Guest.Example",
        domain="GUEST.example",
    )
    assert "PARTSTAT=DECLINED" in guest_line("two@guest.example")


def test__an_answer_the_guest_did_not_send_changes_nothing() -> None:
    put_with_guests()
    put_with_guests("unorganized", organizer=None)
    for ics_text, sender, domain in [
        # For another guest
        (reply(), "two@guest.example", "guest.example"),
        # Delivered by a domain that is not the guest's
        (reply(), "guest@guest.example", "other.example"),
        (reply(), "guest@guest.example", "notguest.example"),
        # From someone the event does not invite
        (
            reply(attendee="stranger@guest.example"),
            "stranger@guest.example",
            "guest.example",
        ),
        # For one date of a repeat
        (
            reply(extra=["RECURRENCE-ID:20261210T180000Z"]),
            "guest@guest.example",
            "guest.example",
        ),
        # An answer that is none
        (reply(partstat="NEEDS-ACTION"), "guest@guest.example", "guest.example"),
        # For an event no member organizes
        (reply("unorganized"), "guest@guest.example", "guest.example"),
    ]:
        answer_from(ics_text, sender, domain)
    # Both events as they were put
    assert "RSVP=TRUE;PARTSTAT" not in events()
    assert events().count("PARTSTAT=NEEDS-ACTION;RSVP=TRUE") == 4


def test__a_deleted_event_forgets_its_answers() -> None:
    put_with_guests()
    answer_from(reply())
    assert "(true)" in mail("mail_cal_delete", "alice", '("party")', USER_A)
    put_with_guests()
    # The same answer again counts for the event added again
    answer_from(reply())
    assert "PARTSTAT=ACCEPTED" in guest_line()


def test__answers_that_do_not_fit_leave_the_event_as_saved() -> None:
    # One long line, which the answer's rewrite folds, so that it no longer fits
    notes = ["DESCRIPTION:" + "x" * 15_900]
    put_with_guests(guests=("guest@guest.example",), extra=notes)
    answer_from(reply())
    assert "PARTSTAT=ACCEPTED" not in events()
    # The member still saves it
    put_with_guests(sequence=1, guests=("guest@guest.example",), extra=notes)
    assert "SEQUENCE:1" in events()
