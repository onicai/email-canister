"""An upgrade from a past release keeps the mail, on a local replica: the
release's wasm, from GitHub and checked by its sha256, takes mail, and is then
upgraded to this build.

From v0.5.0, this build takes control.db to its schema, and its pump takes each
mailbox file to its schema, 13. The mail, its folders and flags, and the blocks stay,
the pump cleans out expired mail with the upgraded registry, the mailbox
gains a calendar, and a member can set a background, a theme, swipe
actions and meeting rooms.

From v1.0.0, for as long as 1.x lasts, and from the last final release with a
backend of its own, v1.2.4: an upgrade within 1.x keeps all mail, also when it
skips releases, and its Candid interface breaks no caller, as icp checks. The
mailbox files go from schema 11 or 12 to 13, which adds the drafts. control.db
goes to version 11: 10 adds the members' AI agents, of which there are none, and
AI access is off until an admin turns it on; 11 numbers the drafts. v1.2.4's
comes from version 9: whoever was given the admin role there keeps it. v1.0.0's
comes from version 8, and 9 adds that role: the controllers are admins as
before, nobody else is, and it can be given. v1.0.0 cannot take that control.db
back: its upgrade is refused, and this build goes on with the mail. The mail,
the calendar and its secret address stay, and so do an accepted invitation and
the organizer an answer goes to, which its sender's update still finds, a
cancelled invitation's event, which stays deleted, a guest's answer, which an
answer to a later version follows, a member's background, theme and swipe
actions, which they can then change, the meeting rooms of the deployment and of
the mailbox, a member's OpenChat user id and the mailbox's preset, which
deleting its room then sets to none, the windows a member set and the mail a
member keeps for ever, which the first cleanup after the upgrade leaves in the
Inbox while it moves the rest of the old Inbox mail to Trash.

From v1.2.4 also as a canister that upgrades others does it: with a snapshot, a
hold and the deployment's settings in the upgrade's argument. During the hold
the mail can be read, and the snapshot brings v1.2.4 back with its mail, which
goes on by itself and can be upgraded again. So does a snapshot of this build.
The same from v1.3.0rc2, the last release candidate.

An invitation that an aligned DKIM signature keys by its From domain stores
that domain where an envelope's goes. Such an invitation is not made or
checked here, as the release's wasm has no hook to give it a key and a local
replica fetches none.

v0.5.0 exports over 2000 items. A replica with the IC's limit of 1100 exports
refuses it, and its test then fails.

$ make build-test
$ icp network start -d
$ pytest --network=local --identity=$TEST_IDENTITY test/canister/test_release_upgrade.py

Needs the gh CLI, signed in or with GH_TOKEN. Reinstalls the
email-canister-test canister, which erases its mail.
"""

# pylint: disable=missing-function-docstring, redefined-outer-name, unused-argument

import hashlib
import re
import subprocess
from pathlib import Path
from typing import Tuple

import pytest

from .support import (
    CANISTER_NAME,
    DOMAIN,
    OK,
    add_mailbox,
    call,
    clean_due,
    deliver,
    fake_principal,
    icp,
    mail,
    number,
    run_icp,
    text,
    wait_until,
    wait_until_drained,
)
from .test_calendar import listed, uids_in
from .test_invitation import (
    DAILY,
    answer_from,
    guest_line,
    ics,
    one_date,
    put_with_guests,
    reply,
)
from .test_invitation import events as all_events
from .test_invitation import send as send_invitation
from .test_mailbox import (
    USER_A,
    USER_B,
    found,
    page,
    principal_of,
    uids,
    unread,
)
from .test_outbox import DAY_NS
from .test_retention import windows
from .test_storage import upgrade

# Each release and its wasm's sha256
SCHEMA_RELEASE = (
    "v0.5.0",
    "093dee53a3c369bd4b345f74f2d5d141bc4882b05a1d73183a27d076e7b39882",
)
# The first production release, which stays here through 1.x: a deployment may
# skip every release between it and this build
FIRST_PRODUCTION_RELEASE = (
    "v1.0.0",
    "dfd6004f4afab9fa5e5908ddcb2083332989d758075ed25e929519f5c8997a7c",
)
# The last final release with a backend of its own, moved to each such
# release once it is published
LAST_RELEASE = (
    "v1.2.4",
    "25a9fd13dbc8ee719621176161cdd63c9295924047999b02a464f83e174b5165",
)
# The last release candidate after it, while deployments run it
LAST_CANDIDATE = (
    "v1.3.0rc2",
    "8c8157c83736b3ab31428cd4704ce501a94097243d2e03daf589d569336557e4",
)
REPO = "onicai/email-canister"

GROUP = "https://oc.app/group/ryjl3-tyaaa-aaaaa-aaaba-cai"
OPENCHAT_USER = "3skqk-iqaaa-aaaaf-aaa3q-cai"


def add_meeting_rooms() -> int:
    """A room of the deployment's and one of the mailbox's, and the member's own
    OpenChat user id; returns the mailbox room's id"""
    room = f'(record {{ id = 0 : nat64; name = "Team"; link = "{GROUP}" }})'
    assert re.search(r"\(\d[\d_]* : nat64\)", call("admin_meeting_room_put", room))
    room = room.replace('"Team"', '"Box"')
    added = mail("mail_meeting_room_put", "alice", room, USER_A)
    room_id = re.search(r"\((\d[\d_]*) : nat64\)", added)
    assert room_id, added
    assert call("mail_openchat_set", f'("{OPENCHAT_USER}")', USER_A) == "()"
    rooms = mail("mail_meeting_rooms", "alice", "()", USER_A)
    assert '"Team"' in rooms and '"Box"' in rooms and OPENCHAT_USER in rooms
    return int(room_id.group(1).replace("_", ""))


def check_meeting_rooms() -> None:
    """control.db's version 8, which the schema release lacks: no rooms and no
    preset at first, then the rooms and the member's own OpenChat user id"""
    rooms = mail("mail_meeting_rooms", "alice", "()", USER_A)
    assert number(rooms, "kind") == 0 and 'openchat = ""' in rooms
    assert "oc.app" not in rooms
    add_meeting_rooms()


def check_admins(given: bool = False) -> None:
    """control.db's version 9: after the upgrade USER_B has the admin role if it
    was `given` before, and nobody else has it, a member is no admin, and the
    role can be given and taken"""
    assert "is_admin = true" in call("mail_me")
    assert ("is_admin = true" in call("mail_me", "()", USER_B)) == given
    assert "is_admin = false" in call("mail_me", "()", USER_A)
    people = call("admin_people")
    assert principal_of(USER_A) in people
    assert people.count("admin_role = true") == given
    role = f'(principal "{principal_of(USER_A)}")'
    assert call("admin_add_admin", role) == "()"
    assert "is_admin = true" in call("mail_me", "()", USER_A)
    assert principal_of(USER_A) in call("admin_people", "()", USER_A)
    assert call("admin_remove_admin", role) == "()"
    assert "admins only" in call("admin_people", "()", USER_A)


def check_agents() -> None:
    """control.db's version 10: AI access is off after the upgrade, and an agent
    can be connected once an admin turned it on"""
    connect = '("Helper", vec { "alice" }, 7 : nat64)'
    assert "on = false" in call("mail_agents", "()", USER_A)
    assert "turned off" in call("dev_agent_connect", connect, USER_A)
    assert call("admin_set_agents", "(true)") == "()"
    token = re.search(r'"(eca_\w+)"', call("dev_agent_connect", connect, USER_A))
    assert token
    # Mail from before the upgrade
    first = f'("{token.group(1)}", "alice", 1 : nat64, 1 : nat64)'
    read = call("dev_agent_read", first, "anonymous")
    assert "pages = 1" in read and "sender.example" in read, read
    agents = call("mail_agents", "()", USER_A)
    assert 'name = "Helper"' in agents and '"alice"' in agents
    assert call("admin_set_agents", "(false)") == "()"
    assert "agents = vec {}" in call("mail_agents", "()", USER_A)


def check_drafts() -> None:
    """Schema 13: a mailbox from before has no drafts, and takes one"""
    assert "(vec {})" in mail("mail_drafts", "alice", "()", USER_A)
    draft = (
        "(record { id = null; revision = 0 : nat64; to = vec {}; cc = vec {}; "
        'bcc = vec {}; subject = "Drafted"; body = "b" })'
    )
    assert number(mail("mail_draft_put", "alice", draft, USER_A), "revision") == 1
    assert "Drafted" in mail("mail_drafts", "alice", "()", USER_A)


def download(
    folder: Path, release: Tuple[str, str], name: str = "email-canister.wasm"
) -> Path:
    tag, sha256 = release
    subprocess.run(
        ["gh", "release", "download", tag, "--repo", REPO]
        + ["--pattern", name, "--dir", str(folder)],
        check=True,
    )
    wasm = folder / name
    assert hashlib.sha256(wasm.read_bytes()).hexdigest() == sha256
    return wasm


@pytest.fixture(scope="module", autouse=True)
def canister(network: str, identity: str) -> None:
    """There to be reinstalled, also when this module runs alone, with the cycles
    for a snapshot"""
    icp("deploy", CANISTER_NAME, "--mode", "reinstall", "--yes", identity=identity)
    icp("canister", "top-up", "--amount", "20t", CANISTER_NAME, identity=identity)


@pytest.fixture(scope="module")
def release_wasm(tmp_path_factory: pytest.TempPathFactory) -> Path:
    return download(tmp_path_factory.mktemp("release"), SCHEMA_RELEASE)


# Each once, also while both are the same release
@pytest.fixture(
    scope="module",
    params=sorted({FIRST_PRODUCTION_RELEASE, LAST_RELEASE}),
    ids=lambda release: release[0],
)
def production_wasm(
    request: pytest.FixtureRequest, tmp_path_factory: pytest.TempPathFactory
) -> Path:
    return download(tmp_path_factory.mktemp("production"), request.param)


def reinstall(identity: str, wasm: Path) -> None:
    done = run_icp(
        "canister",
        "install",
        CANISTER_NAME,
        "--mode",
        "reinstall",
        "--yes",
        "--wasm",
        str(wasm),
        identity=identity,
    )
    # A replica with the IC's export limit refuses the release's wasm, and the
    # test fails: the wasm would first need its exports stripped
    assert done.returncode == 0, done.stdout + done.stderr
    call("admin_set_domain", f'("{DOMAIN}")')
    assert "error" not in add_mailbox("alice", principal_of(USER_A)).lower()


def busy() -> bool:
    return "busy:" in page(USER_A)


def test__an_upgrade_from_the_schema_release_keeps_the_mail(
    identity: str, release_wasm: Path
) -> None:
    reinstall(identity, release_wasm)
    for n, bird in enumerate(("puffin", "gannet", "shag", "skua")):
        assert re.search(OK, deliver(f"Kept {bird}", f"<kept{n}@sender.example>"))
    wait_until_drained()
    # Filed, read and blocked under the release
    shag = uids(found(USER_A, "shag"))[0]
    mail("mail_move", "alice", f"(vec {{ {shag} : nat64 }}, 1 : nat64)", USER_A)
    skua = uids(found(USER_A, "skua"))[0]
    mail("mail_move", "alice", f"(vec {{ {skua} : nat64 }}, 2 : nat64)", USER_A)
    first = min(uids(page(USER_A)))
    mail(
        "mail_set_flags",
        "alice",
        f"(vec {{ {first} : nat64 }}, 1 : nat64, 0 : nat64)",
        USER_A,
    )
    mail("mail_block", "alice", '("tern@birds.example")', USER_A)
    assert unread(USER_A, "alice") == 1

    # This build: the pump takes alice's file to its schema, meanwhile her
    # calls answer busy
    assert upgrade(identity) == ""
    wait_until(lambda: not busy(), "alice's upgrade")
    # Schema 4's index of the Inbox
    assert "index messages_inbox already exists" in call(
        "dev_file_exec", '("alice", "CREATE INDEX messages_inbox ON messages(uid)")'
    )
    inbox = page(USER_A)
    assert "Kept puffin" in inbox and "Kept gannet" in inbox
    assert "Kept shag" in page(USER_A, folder=1)
    assert "Kept skua" in page(USER_A, folder=2)
    assert unread(USER_A, "alice") == 1
    assert "tern@birds.example" in mail("mail_blocked", "alice", "()", USER_A)
    assert 'result = "ok"' in call("admin_check", '("alice", null)')
    # Schema 5's calendar, and control.db's version 3: its feed
    event = (
        "BEGIN:VEVENT\\r\\nUID:kept\\r\\nDTSTAMP:19700101T000000Z\\r\\n"
        "DTSTART:19700101T000000Z\\r\\nSUMMARY:Kept tern\\r\\nEND:VEVENT"
    )
    assert (
        mail(
            "mail_cal_put",
            "alice",
            f'(record {{ uid = "kept"; vevent = "{event}"; starts = 0 : nat64; '
            "ends = 1 : nat64; vtimezones = vec {} })",
            USER_A,
        )
        == "()"
    )
    assert "Kept tern" in mail(
        "mail_cal_list",
        "alice",
        "(record { from = 0 : nat64; to = 2 : nat64; cursor = null; "
        "limit = 10 : nat64 })",
        USER_A,
    )
    assert re.search(
        r'"[0-9a-f]{32}"', mail("mail_cal_feed_reset", "alice", "()", USER_A)
    )
    # control.db's version 5: a member's background
    assert (
        call(
            "mail_background_set",
            '(record { kind = 1 : nat64; mime = ""; data = blob "" })',
            USER_A,
        )
        == "()"
    )
    assert number(call("mail_background", "()", USER_A), "kind") == 1
    # control.db's version 6: a member's theme
    assert re.search(r"\(0 : nat64\)", call("mail_theme", "()", USER_A))
    assert call("mail_theme_set", "(2 : nat64)", USER_A) == "()"
    assert re.search(r"\(2 : nat64\)", call("mail_theme", "()", USER_A))
    # control.db's version 7: a member's swipe actions
    swipes = call("mail_swipes", "()", USER_A)
    assert (number(swipes, "left"), number(swipes, "right")) == (0, 1)
    assert (
        call(
            "mail_swipes_set",
            "(record { left = 2 : nat64; right = 4 : nat64 })",
            USER_A,
        )
        == "()"
    )
    swipes = call("mail_swipes", "()", USER_A)
    assert (number(swipes, "left"), number(swipes, "right")) == (2, 4)
    check_meeting_rooms()
    check_admins()
    check_agents()
    check_drafts()

    # control.db's version 2: new mail finds the mail past its 30 days in
    # Trash, and has the pump delete it. The block still holds.
    call(
        "dev_file_exec",
        f'("alice", "UPDATE messages SET folder_ns = 1 WHERE uid = {shag}")',
    )
    assert re.search(
        OK,
        deliver(
            "Blocked tern",
            "<tern@birds.example>",
            from_address="tern@birds.example",
        ),
    )
    wait_until_drained()
    wait_until(lambda: "Kept shag" not in page(USER_A, folder=1), "the cleanup")
    spam = page(USER_A, folder=2)
    assert "Blocked tern" in spam and "Kept skua" in spam
    assert unread(USER_A, "alice") == 1
    assert 'result = "ok"' in call("admin_check", '("alice", null)')


def invitations() -> str:
    return listed(1_796_245_200, 1_796_245_200 + 60)  # when ics() has them


def test__an_upgrade_from_a_production_release_keeps_the_mail_and_the_calendar(
    identity: str, production_wasm: Path
) -> None:
    reinstall(identity, production_wasm)
    for n, bird in enumerate(("razorbill", "fulmar")):
        assert re.search(OK, deliver(f"Kept {bird}", f"<last{n}@sender.example>"))
    assert re.search(OK, deliver("Lapsed gannet", "<last2@sender.example>"))
    send_invitation(ics("before@sender.example", "Before"))
    (invited,) = [u for u in uids_in(invitations()) if u.startswith("invitation-")]
    assert "(true)" in mail("mail_cal_accept", "alice", f'("{invited}")', USER_A)
    # Cancelled on the old release, which deletes it, and a repeat with a
    # moved date
    send_invitation(ics("gone@sender.example", "Gone"))
    assert "SUMMARY:Gone" in invitations()
    send_invitation(ics("gone@sender.example", method="CANCEL", sequence=1))
    assert "SUMMARY:Gone" not in invitations()
    before_series = set(uids_in(all_events()))
    send_invitation(ics("series@sender.example", "Series", extra=DAILY))
    send_invitation(one_date("series@sender.example", 23))
    series = set(uids_in(all_events())) - before_series
    assert len(series) == 2
    send_invitation(ics("series@sender.example", method="CANCEL", sequence=2))
    # The repeat and its moved date
    assert not series & set(uids_in(all_events()))
    fulmar = uids(found(USER_A, "fulmar"))[0]
    mail("mail_move", "alice", f"(vec {{ {fulmar} : nat64 }}, 1 : nat64)", USER_A)
    # A member's windows and keep, set on the old release
    razorbill = uids(found(USER_A, "razorbill"))[0]
    gannet = uids(found(USER_A, "gannet"))[0]
    mail("mail_retention_set", "alice", windows(7, 30, 30, 30), USER_A)
    # A mailbox whose windows nobody set, so they are the old release's own
    assert "error" not in add_mailbox("bob", principal_of(USER_B)).lower()
    untouched = mail("mail_retention", "bob", "()", USER_B)
    assert "inbox_days = " in untouched
    mail("mail_keep", "alice", f"(vec {{ {razorbill} : nat64 }}, true)", USER_A)
    event = (
        "BEGIN:VEVENT\\r\\nUID:kept\\r\\nDTSTAMP:19700101T000000Z\\r\\n"
        "DTSTART:19700101T000000Z\\r\\nSUMMARY:Kept kittiwake\\r\\nEND:VEVENT"
    )
    put = (
        f'(record {{ uid = "kept"; vevent = "{event}"; starts = 0 : nat64; '
        "ends = 1 : nat64; vtimezones = vec {} })"
    )
    assert mail("mail_cal_put", "alice", put, USER_A) == "()"
    address = mail("mail_cal_feed_reset", "alice", "()", USER_A)
    assert re.search(r'"[0-9a-f]{32}"', address)
    # A guest's answer to a member's event, to SEQUENCE 0
    put_with_guests(sequence=1)
    answer_from(reply())
    assert "PARTSTAT=ACCEPTED" in guest_line()
    # A member's background, set on the old release
    assert (
        call(
            "mail_background_set",
            '(record { kind = 2 : nat64; mime = "image/jpeg"; '
            'data = blob "\\ff\\d8\\ff upgraded" })',
            USER_A,
        )
        == "()"
    )
    # A member's theme, set on the old release
    assert call("mail_theme_set", "(2 : nat64)", USER_A) == "()"
    # A member's swipe actions, set on the old release
    assert (
        call(
            "mail_swipes_set",
            "(record { left = 2 : nat64; right = 4 : nat64 })",
            USER_A,
        )
        == "()"
    )
    swipes = call("mail_swipes", "()", USER_A)
    assert (number(swipes, "left"), number(swipes, "right")) == (2, 4)
    # Meeting rooms, an OpenChat user id and a preset, set on the old release
    box = add_meeting_rooms()
    preset = f"(record {{ kind = 3 : nat64; room = {box} : nat64 }})"
    assert mail("mail_meeting_preset_set", "alice", preset, USER_A) == "()"

    # The admin role, given on the old release, if that has it
    has_role = "is_admin" in call("mail_me")
    if has_role:
        role = f'(principal "{principal_of(USER_B)}")'
        assert call("admin_add_admin", role) == "()"

    assert upgrade(identity, accept_breaking=False) == ""
    wait_until(lambda: not busy(), "alice's mailbox")
    assert "Kept razorbill" in page(USER_A)
    # The background stays
    stored = call("mail_background", "()", USER_A)
    assert number(stored, "kind") == 2
    assert text(stored, "mime") == "image/jpeg"
    # The bytes as text, spaced hex or hex escapes, as the printer shows them
    assert (
        "upgraded" in stored
        or "75 70 67 72 61 64 65 64" in stored
        or "\\75\\70\\67\\72\\61\\64\\65\\64" in stored
    )
    # The theme stays
    assert re.search(r"\(2 : nat64\)", call("mail_theme", "()", USER_A))
    # The swipe actions stay, and the member can change them
    swipes = call("mail_swipes", "()", USER_A)
    assert (number(swipes, "left"), number(swipes, "right")) == (2, 4)
    assert (
        call(
            "mail_swipes_set",
            "(record { left = 3 : nat64; right = 0 : nat64 })",
            USER_A,
        )
        == "()"
    )
    swipes = call("mail_swipes", "()", USER_A)
    assert (number(swipes, "left"), number(swipes, "right")) == (3, 0)
    # The meeting rooms, the OpenChat user id and the preset stay, and the
    # member can change them: deleting the preset's room sets it to none
    rooms = mail("mail_meeting_rooms", "alice", "()", USER_A)
    assert '"Team"' in rooms and '"Box"' in rooms and OPENCHAT_USER in rooms
    assert number(rooms, "kind") == 3 and number(rooms, "room") == box
    assert mail("mail_meeting_room_delete", "alice", f"({box} : nat64)", USER_A) == "()"
    rooms = mail("mail_meeting_rooms", "alice", "()", USER_A)
    assert '"Team"' in rooms and '"Box"' not in rooms and number(rooms, "kind") == 1
    # The windows stay, those of the old release's default too. Only a mailbox
    # made now keeps Inbox and sent mail for ever.
    assert re.search(r"inbox_days = 7 :", mail("mail_retention", "alice", "()", USER_A))
    assert mail("mail_retention", "bob", "()", USER_B) == untouched
    assert "error" not in add_mailbox("carol", principal_of(USER_B)).lower()
    made_now = mail("mail_retention", "carol", "()", USER_B)
    for folder, days in (("inbox", 0), ("sent", 0), ("spam", 30), ("trash", 30)):
        assert f"{folder}_days = {days} : nat64" in made_now
    # Past the member's 7 days, not the default 30: the kept mail stays, the
    # rest moves to Trash
    call(
        "dev_file_exec",
        f'("alice", "UPDATE messages SET received_ns = received_ns - {8 * DAY_NS} '
        f'WHERE uid IN ({razorbill}, {gannet})")',
    )
    call("dev_retention_sweep")
    wait_until(lambda: not clean_due("alice"), "the cleanup")
    assert "Kept razorbill" in page(USER_A)
    trash = page(USER_A, folder=1)
    assert "Kept fulmar" in trash and "Lapsed gannet" in trash
    assert "Kept kittiwake" in mail(
        "mail_cal_list",
        "alice",
        "(record { from = 0 : nat64; to = 2 : nat64; cursor = null; "
        "limit = 10 : nat64 })",
        USER_A,
    )
    # The invitation accepted before is still accepted, with the organizer an
    # answer goes to, and its sender's update finds it
    assert "accepted = true" in invitations()
    assert 'organizer = opt "org@sender.example"' in invitations()
    send_invitation(ics("before@sender.example", "Moved", sequence=1))
    assert 'organizer = opt "org@sender.example"' in invitations()
    assert invited in uids_in(invitations())
    assert "SUMMARY:Moved" in invitations() and "SUMMARY:Before" not in invitations()
    assert "accepted = true" in invitations()
    send_invitation(ics("since@sender.example", "Since"))
    assert "SUMMARY:Since" in invitations()
    # The cancelled event is gone, and an older copy brings it back no more; a
    # later one does
    assert "SUMMARY:Gone" not in invitations()
    assert "STATUS:CANCELLED" not in invitations()
    send_invitation(ics("gone@sender.example", "Gone"))
    assert "SUMMARY:Gone" not in invitations()
    send_invitation(ics("gone@sender.example", "Gone again", sequence=2))
    assert "SUMMARY:Gone again" in invitations()
    # The repeat, sent again later without its moved date, has all its dates
    assert "Series" not in all_events()
    assert not series & set(uids_in(all_events()))
    send_invitation(
        ics("series@sender.example", "Series again", sequence=3, extra=DAILY)
    )
    assert "SUMMARY:Series again" in all_events() and "EXDATE" not in all_events()
    # The answer recorded before stays, one to SEQUENCE 0: an answer to the
    # event's SEQUENCE 1 follows it, though its DTSTAMP is earlier, and one
    # to SEQUENCE 0 written later no longer does (docs/protocols.md, D7)
    assert "PARTSTAT=ACCEPTED" in guest_line()
    later = reply(partstat="DECLINED", stamp="20261203T110000Z")
    answer_from(later.replace("SEQUENCE:0", "SEQUENCE:1"))
    assert "PARTSTAT=DECLINED" in guest_line()
    answer_from(reply(partstat="TENTATIVE", stamp="20261203T130000Z"))
    assert "PARTSTAT=DECLINED" in guest_line()
    # The secret address is the one from before the upgrade
    token = re.search(r'"([0-9a-f]{32})"', address)
    assert token and token.group(1) in mail("mail_cal_feed", "alice", "()", USER_A)
    assert 'result = "ok"' in call("admin_check", '("alice", null)')
    check_admins(given=has_role)
    check_agents()
    check_drafts()
    if has_role:
        return

    # Back to v1.0.0: refused, as it does not know control.db's version 11, and
    # this build goes on with the mail
    icp("canister", "stop", CANISTER_NAME, identity=identity)
    refused = run_icp(
        "canister",
        "install",
        CANISTER_NAME,
        "--mode",
        "upgrade",
        "--yes",
        "--wasm",
        str(production_wasm),
        identity=identity,
    )
    icp("canister", "start", CANISTER_NAME, identity=identity)
    assert refused.returncode != 0
    assert "control.db is from a newer release" in refused.stdout + refused.stderr
    assert "Kept razorbill" in page(USER_A)
    assert "is_admin = true" in call("mail_me")


@pytest.mark.parametrize(
    "release", [LAST_RELEASE, LAST_CANDIDATE], ids=lambda release: release[0]
)
def test__a_held_upgrade_from_the_last_release_can_be_taken_back(
    release: Tuple[str, str], identity: str, tmp_path: Path
) -> None:
    def health() -> str:
        return " ".join(call("upgrade_health").split())

    def birds() -> int:
        return len(uids(found(USER_A, "lapwing")))

    def brought(number_of: str) -> None:
        mail_in = deliver(f"{number_of} lapwing", f"<{number_of}@sender.example>")
        assert re.search(OK, mail_in)
        # By the canister's own timers
        wait_until_drained()

    bridge, payer = fake_principal(257), fake_principal(513)
    argument = (
        "(record { hold_seconds = 1800 : nat64; managed = opt true; "
        f'bridge = opt principal "{bridge}"; payer = opt principal "{payer}" }})'
    )

    def upgraded(mails: int) -> None:
        """Held, with the settings, and all mail is there"""
        assert upgrade(identity, args=argument, args_format="candid") == ""
        wait_until(lambda: "waiting = 0 :" in health(), "the files' upgrade")
        assert "held_until_ns = opt" in health() and "problems = vec {}" in health()
        settings = call("admin_settings")
        assert bridge in settings and "managed = true" in settings
        assert birds() == mails
        assert "code = 451" in deliver("Held lapwing", "<held@sender.example>")

    def snapshot() -> str:
        icp("canister", "stop", CANISTER_NAME, identity=identity)
        taken = icp(
            *("canister", "snapshot", "create", CANISTER_NAME, "--quiet"),
            identity=identity,
        )
        icp("canister", "start", CANISTER_NAME, identity=identity)
        return taken.strip()

    def restored(taken: str) -> None:
        icp("canister", "stop", CANISTER_NAME, identity=identity)
        for step in ("restore", "delete"):
            icp("canister", "snapshot", step, CANISTER_NAME, taken, identity=identity)
        icp("canister", "start", CANISTER_NAME, identity=identity)

    reinstall(identity, download(tmp_path, release))
    brought("First")
    assert birds() == 1
    before = snapshot()
    upgraded(1)

    # Back to the release and the mail from before, without anything else
    restored(before)
    status = icp("canister", "status", CANISTER_NAME, identity=identity)
    assert release[1] in status
    assert bridge not in call("admin_settings")
    assert birds() == 1
    # What the sender's server tries again comes in, and new mail
    brought("Held")
    brought("Second")
    assert birds() == 3

    upgraded(3)
    assert call("upgrade_finish") == "()"
    assert "held_until_ns = null" in health()
    brought("Third")
    assert birds() == 4
    check_agents()
    check_drafts()
    # Null without a payer
    assert "(null)" not in call("admin_cycles")

    # Back from a later upgrade to this build, which goes on by itself too
    before = snapshot()
    upgraded(4)
    restored(before)
    assert "held_until_ns = null" in health()
    assert birds() == 4
    brought("Fourth")
    assert birds() == 5
