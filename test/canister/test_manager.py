"""The manager's rules, on a local replica: who may decide what, how many
approvals it takes and how long it waits, and what the manager keeps.

$ make build-manager build-relay-stub
$ icp network start -d
$ pytest --network=local --identity=$TEST_IDENTITY test/canister/test_manager.py

Reinstalls the manager and relay_stub canisters. The waits are settings, so
the tests install the manager with short ones: it has no test build.
"""

# pylint: disable=missing-function-docstring, redefined-outer-name, unused-argument

import hashlib
import re
import sqlite3
import time
import zlib
from functools import partial
from pathlib import Path
from typing import Any, Dict, List, Optional

import pytest

from .support import (
    ICP_YAML_PATH,
    ROOT,
    blob_of,
    call,
    candid_blob,
    canister_id,
    fake_principal,
    icp,
    icp_any,
    number,
    outer,
    records,
    text,
    wait_until,
)
from .test_mailbox import NOBODY, USER_A, USER_B, USER_C, principal_of
from .test_release_upgrade import download
from .toolchain import call_canister_api

MANAGER, STUB = "manager", "relay_stub"
# The first release with a manager
FIRST_MANAGER = (
    "v1.3.0rc1",
    "0e73a6d71cb7dfcbea0e91f6cb83e723853709542e66b75709f31943a6bb98a1",
)
APPROVERS_ONLY = "approvers only"
MEMBERS_ONLY = "approvers and operators only"
MIB = 1 << 20
WASM = b"\0asm\1\0\0\0"

# The methods of approvers and operators, each with an argument it takes
MEMBER_CALLS = {
    "upload_start": '("backend", 8 : nat64)',
    "upload_chunk": '("backend", 0 : nat64, blob "x")',
    "propose": "(variant { resume })",
    "try_again": '(principal "aaaaa-aa")',
    "wake": "()",
}
# And those of approvers alone
APPROVER_CALLS = {
    "approve": '(1 : nat64, "x")',
    "confirm_check": '("1.3.0", 1 : nat64)',
    "cancel": "(1 : nat64)",
    "pause": '("x")',
    "backup": "(record { offset = 0 : nat64; mark = null })",
}


ask = partial(call, canister=MANAGER)


def level(approvals: int, seconds: int) -> str:
    return (
        f"record {{ approvals = {approvals} : nat64; "
        f"wait_seconds = {seconds} : nat64 }}"
    )


def canisters(*seeds: int) -> str:
    named = "; ".join(f'principal "{fake_principal(seed)}"' for seed in seeds)
    return f"vec {{ {named} }}"


def principals(ids: List[str]) -> str:
    return "vec { " + "; ".join(f'principal "{each}"' for each in ids) + " }"


def settings(approvers: List[str], **changed: Any) -> str:
    values = {
        "group_1": "vec {}",
        "group_2": "vec {}",
        "routine": level(2, 0),
        "release": level(2, 12),
        "urgent": level(3, 3),
        "restore": level(3, 0),
        "settings": level(3, 12),
        "expire_seconds": "3600 : nat64",
        "hold_seconds": "1800 : nat64",
        "look_again_seconds": "300 : nat64",
        "keep_seconds": "604800 : nat64",
        "operators": "vec {}",
        "creator": "null",
        "new_per_day": "0 : nat64",
        "sender": "null",
        "payer": "null",
        "excess_to": "null",
        **changed,
    }
    who = "; ".join(f'principal "{approver}"' for approver in approvers)
    fields = "; ".join(f"{name} = {value}" for name, value in values.items())
    return f"record {{ approvers = vec {{ {who} }}; {fields} }}"


@pytest.fixture(scope="module")
def four(network: str, identity: str) -> Dict[str, str]:
    """The four approvers, by identity"""
    return {who: principal_of(who) for who in (identity, USER_A, USER_B, USER_C)}


def install(identity: str, argument: str, ok: bool = True) -> str:
    return (icp if ok else icp_any)(
        "deploy",
        MANAGER,
        "--mode",
        "reinstall",
        "--yes",
        "--args",
        f"({argument})",
        identity=identity,
    )


@pytest.fixture(autouse=True)
def fresh(identity: str, four: Dict[str, str]) -> None:
    """A new manager for every test"""
    install(identity, settings(list(four.values())))
    assert 'version = "0.1.0"' in ask("status")


def new_id(output: str) -> int:
    found = re.fullmatch(r"\s*\(([\d_]+)\s*:\s*nat64\)\s*", output)
    assert found, output
    return int(found.group(1).replace("_", ""))


def propose(action: str, identity: str = USER_A) -> int:
    return new_id(ask("propose", f"(variant {{ {action} }})", identity))


def proposal(wanted: int) -> str:
    """The proposal, as Candid text"""
    page = f"(record {{ before = opt ({wanted + 1} : nat64); limit = 1 : nat64 }})"
    output = ask("proposals", page)
    assert number(output, "id") == wanted
    return output


def state(wanted: int) -> str:
    return text(proposal(wanted), "state")


def approve(wanted: int, *identities: str) -> None:
    told = text(proposal(wanted), "hash")
    for who in identities:
        assert ask("approve", f'({wanted} : nat64, "{told}")', who) == "()", who


def events() -> str:
    return ask("events", "(record { before = null; limit = 100 : nat64 })")


def deployment(backend: str, webmail: str = "", domain: str = "") -> str:
    """The action that adds it, with a webmail of its own"""
    number_of = zlib.crc32(backend.encode())
    last = f'opt principal "{domain}"' if domain else "null"
    return (
        f'add_deployment = record {{ backend = principal "{backend}"; '
        f'webmail = principal "{webmail or fake_principal(number_of)}"; '
        f"domain = {last} }}"
    )


def upload(data: bytes = WASM, identity: str = USER_A, program: str = "backend") -> str:
    """Uploads the wasm, and returns its sha256"""
    begin = f'("{program}", {len(data)} : nat64)'
    assert ask("upload_start", begin, identity) == "()"
    for n, at in enumerate(range(0, len(data), MIB)):
        piece = candid_blob(data[at : at + MIB])
        argument = f'("{program}", {n} : nat64, blob "{piece}")'
        left = new_id(ask("upload_chunk", argument, identity))
        assert left == (len(data) - 1) // MIB - n
    return hashlib.sha256(data).hexdigest()


def webmail_of(data: bytes) -> bytes:
    """Another small wasm, that goes with this backend"""
    return WASM + b"\0\x05\4" + hashlib.sha256(data).digest()[:4]


def release_action(
    version: str, sha256: str, webmail_sha256: str, urgent: bool = False
) -> str:
    return (
        f'release = record {{ version = "{version}"; backend_sha256 = "{sha256}"; '
        f'webmail_sha256 = "{webmail_sha256}"; urgent = {str(urgent).lower()} }}'
    )


def release(
    version: str = "1.3.0", urgent: bool = False, data: bytes = WASM, by: str = USER_A
) -> int:
    sha256 = upload(data, by)
    webmail = upload(webmail_of(data), by, "webmail")
    return propose(release_action(version, sha256, webmail, urgent), by)


def approved() -> bool:
    """Whether the one release there is is approved"""
    output = ask("releases")
    assert output.count("version = ") == 1, output
    return "approved_ns = null" not in output


def due_or_none(wanted: int) -> Optional[int]:
    """When the proposal takes effect, in ns, once it has its approvals"""
    found = re.search(r"due_ns = opt \(([\d_]+)", proposal(wanted))
    return int(found.group(1).replace("_", "")) if found else None


def due(wanted: int) -> int:
    found = due_or_none(wanted)
    assert found, proposal(wanted)
    return found


def wait_for(wanted: int, ended: str = "done", seconds: float = 30) -> None:
    """Until the proposal has that state, asking the manager to look"""

    def there() -> bool:
        ask("wake", "()", USER_A)
        return state(wanted) == ended

    wait_until(there, f"proposal {wanted} {ended}", seconds)


def refused_to_others(method: str) -> str:
    """What a stranger is told. A query is not looked at before it runs."""
    return APPROVERS_ONLY if method == "backup" else MEMBERS_ONLY


def test__only_approvers_may_use_it(identity: str) -> None:
    principal_of(NOBODY)  # makes sure that this identity exists
    for method, argument in {**MEMBER_CALLS, **APPROVER_CALLS}.items():
        for who in (NOBODY, "anonymous"):
            assert refused_to_others(method) in ask(method, argument, who), method
    assert MEMBERS_ONLY in ask("__icpp_timer", "()", NOBODY)
    # Another canister's call is not inspected: each method checks it itself
    icp("deploy", STUB, "--mode", "reinstall", "--yes", identity=identity)
    this = canister_id(MANAGER, identity)

    def forwarded(method: str) -> str:
        return call_canister_api(
            icp_yaml_path=ICP_YAML_PATH,
            canister_name=STUB,
            canister_method="stub_forward",
            canister_argument=f'(principal "{this}", "{method}")',
            network="local",
        )

    for method in APPROVER_CALLS:
        assert APPROVERS_ONLY in forwarded(method), method
    for method in MEMBER_CALLS:
        assert MEMBERS_ONLY in forwarded(method), method
    for method in ("set_up", "new_link"):
        assert "the creator only" in forwarded(method), method
    # The toolchain's method that runs a timer's callback
    assert "only the canister itself" in forwarded("__icpp_timer")
    # Everyone reads the rest
    for method in ("status", "releases"):
        assert "Failed" not in ask(method, "()", "anonymous")
    assert MEMBERS_ONLY in ask("deployments", "()", "anonymous")
    assert "installed" in events()


def test__operators_prepare_and_decide_nothing(four: Dict[str, str]) -> None:
    operator, everyone = principal_of(NOBODY), list(four.values())
    sender, payer, receiver = (fake_principal(n) for n in (257, 513, 769))
    ready = settings(
        everyone,
        operators=principals([operator]),
        sender=f'opt principal "{sender}"',
        payer=f'opt principal "{payer}"',
        excess_to=f'opt principal "{receiver}"',
    )
    wanted = propose(f"settings = {ready}")
    assert f"; operators: {operator}; creator: none; " in proposal(wanted)
    named = f"; sending canister: {sender}; payer: {payer}; excess to: {receiver}"
    assert f"{named}; group 1: " in proposal(wanted)
    approve(wanted, USER_A, USER_B, USER_C)
    wait_for(wanted)
    # Who acts under the manager is public
    page = "(record { before = null; limit = 100 : nat64 })"
    assert named in ask("events", page, "anonymous")
    for method, argument in APPROVER_CALLS.items():
        assert APPROVERS_ONLY in ask(method, argument, NOBODY), method
    canister = fake_principal(7)
    added = propose(deployment(canister), NOBODY)
    approve(added, USER_A, USER_B)
    assert canister in ask("deployments", "()", NOBODY)
    assert ask("wake", "()", NOBODY) == "()"
    assert MEMBERS_ONLY not in ask("try_again", f'(principal "{canister}")', NOBODY)
    # New settings leave an upload alone, as long as they keep the operator
    sha256 = upload(identity=NOBODY)
    webmail = upload(webmail_of(WASM), NOBODY, "webmail")
    more = ready.replace("604800", "604801")
    kept = propose(f"settings = {more}")
    approve(kept, USER_A, USER_B, USER_C)
    wait_for(kept)
    release_of_theirs = propose(release_action("1.3.0", sha256, webmail), NOBODY)
    approve(release_of_theirs, USER_A)
    assert due_or_none(release_of_theirs) is None, "proposing counts for nothing"
    upload(identity=NOBODY)
    gone = propose(f"settings = {settings(everyone)}")
    approve(gone, USER_A, USER_B, USER_C)
    wait_for(gone)
    for method, argument in MEMBER_CALLS.items():
        assert MEMBERS_ONLY in ask(method, argument, NOBODY), method


def test__others_see_no_deployment(four: Dict[str, str]) -> None:
    """Which canisters are under it, and whose they are, is for the members"""
    first, webmail, second = (fake_principal(seed) for seed in (7, 8, 9))
    approve(propose(deployment(first, webmail)), USER_A, USER_B)
    named = propose(f"settings = {settings(list(four.values()), group_1=canisters(7))}")
    approve(named, USER_A, USER_B, USER_C)
    wait_for(named)
    others = propose(deployment(second))
    snapshot, wasm = "00000000000000070000000000d000010101", "ab" * 32
    going_on = "ask jan@example.com about mail.example.com, not aaaaa-aa"
    going_on += f", {snapshot}, {wasm}, beispiel.中国. Größe.de"
    ask("pause", f'("{going_on}, {first}. Then wait")', USER_A)
    resumes = propose("resume")

    def seen(who: str) -> str:
        page = "(record { before = null; limit = 100 : nat64 })"
        return "".join(
            [ask("status", "()", who)]
            + [ask(method, page, who) for method in ("proposals", "events", "upgrades")]
        )

    mine, theirs = seen(USER_A), seen("anonymous")
    for secret in (first, webmail, second, "example.com", "jan@", snapshot, "beispiel"):
        assert secret in mine and secret not in theirs, secret
    said = "ask (hidden) about (hidden), not aaaaa-aa, (hidden), "
    said += f"{wasm}, (hidden). (hidden), (hidden). Then wait"
    assert f'paused = opt "{said}"' in theirs
    assert f"paused: {said}" in theirs
    # Who acted is public
    assert four[USER_A] in theirs and four[USER_B] in theirs
    # A hash of a text with a gap would tell what fits in it
    before = "(record { before = null; limit = 2 : nat64 })"
    told_of = records(ask("proposals", before, "anonymous"))
    newest, one_before = told_of[0], told_of[1]
    assert number(newest, "id") == resumes and len(text(newest, "hash")) == 64
    assert number(one_before, "id") == others and text(one_before, "hash") == ""
    assert "add the deployment (hidden) with the webmail (hidden)" in one_before
    # Whoever knows one can ask about it, by any of its parts
    for part in (first, webmail):
        told = ask("deployment", f'(principal "{part}")', "anonymous")
        assert first in told and "group = 1" in told
    unknown = ask("deployment", f'(principal "{second}")', "anonymous")
    assert "canister" not in unknown


def test__every_method_is_listed() -> None:
    did = (ROOT / "manager" / "manager.did").read_text()
    public = {"status", "releases", "proposals", "upgrades", "deployment", "events"}
    assert set(re.findall(r'^    "(\w+)" :', did, re.M)) == (
        set(APPROVER_CALLS)
        | set(MEMBER_CALLS)
        | public
        | {"set_up", "new_link", "deployments"}
    )


def test__a_release_takes_two_approvals_and_the_wait(identity: str) -> None:
    wanted = release()
    # The proposer's own approval is one like any other
    assert "approvals = vec {}" in proposal(wanted)
    assert number(proposal(wanted), "needed") == 2
    approve(wanted, USER_A)
    assert "you approved it already" in ask(
        "approve", f'({wanted} : nat64, "{text(proposal(wanted), "hash")}")', USER_A
    )
    ask("wake", "()", USER_A)
    assert "due_ns = null" in proposal(wanted) and not approved()
    before = time.time()
    approve(wanted, USER_B)
    due = number(proposal(wanted).replace("opt (", "").replace("opt ", ""), "due_ns")
    assert due >= (before + 10) * 10**9
    # Still waiting a moment before it is due
    while time.time() < before + 8:
        ask("wake", "()", USER_A)
        assert state(wanted) == "open" and not approved()
    wait_for(wanted)
    assert approved()
    assert number(ask("releases"), "backend_size") == len(WASM)


def test__an_approval_names_the_proposals_hash(identity: str) -> None:
    first, second = release(), release("1.4.0", data=WASM + b"\0")
    told = text(proposal(second), "hash")
    # An approver can work it out from what they read
    lines = [
        canister_id(MANAGER, identity),
        str(second),
        text(proposal(second), "text"),
    ]
    assert told == hashlib.sha256("\n".join(lines).encode()).hexdigest()
    assert "another hash" in ask("approve", f'({first} : nat64, "{told}")', USER_B)
    assert "approvals = vec {}" in proposal(first)
    assert "no such proposal" in ask("approve", '(99 : nat64, "x")', USER_B)


def test__a_release_is_the_two_wasms_that_were_uploaded() -> None:
    other = hashlib.sha256(b"other").hexdigest()

    def said(version: str, one: str, two: str, by: str = USER_A) -> str:
        action = release_action(version, one, two)
        return ask("propose", f"(variant {{ {action} }})", by)

    assert "whole wasm of the backend first" in said("1.3.0", other, "x")
    sha256 = upload()
    wrong = f"upload of the backend has the sha256 {sha256}"
    assert wrong in said("1.3.0", other, "x")
    assert "whole wasm of the webmail first" in said("1.3.0", sha256, other)
    webmail = upload(webmail_of(WASM), program="webmail")
    wrong = f"upload of the webmail has the sha256 {webmail}"
    assert wrong in said("1.3.0", sha256, other)
    assert "are two wasms" in said("1.3.0", sha256, sha256)
    # Nor may another approver propose them as theirs
    assert "upload the whole wasm" in said("1.3.0", sha256, webmail, USER_B)
    for version in ("1.3", "1.3.0.1", "1.3.x", "01.3.0", "", "1..3"):
        assert "a version is X.Y.Z" in said(version, sha256, webmail), version
    wanted = new_id(said("1.3.0", sha256, webmail))
    # Approvers compare both with the release's notes
    told = text(proposal(wanted), "text")
    assert told == (f"release 1.3.0, backend sha256 {sha256}, webmail sha256 {webmail}")
    assert "is a release already" in said("1.3.0", other, "x", USER_B)
    # Neither wasm under another version, nor as the other program
    for one, two in ((sha256, other), (other, webmail), (webmail, sha256)):
        assert "is a release already" in said("1.4.0", one, two, USER_B)


def test__an_upload_comes_in_whole_pieces() -> None:
    data = WASM + bytes(range(256)) * 4096  # 1 MiB and 8 bytes
    assert "start the upload first" in ask(
        "upload_chunk", '("backend", 0 : nat64, blob "x")', USER_A
    )
    assert "1 byte to 20 MiB" in ask("upload_start", '("backend", 0 : nat64)', USER_A)
    large = f'("backend", {20 * MIB + 1} : nat64)'
    assert "1 byte to 20 MiB" in ask("upload_start", large, USER_A)
    ask("upload_start", f'("backend", {len(data)} : nat64)', USER_A)
    assert "the next piece is number 0" in ask(
        "upload_chunk", '("backend", 1 : nat64, blob "x")', USER_A
    )
    assert f"piece 0 has {MIB} bytes" in ask(
        "upload_chunk", '("backend", 0 : nat64, blob "x")', USER_A
    )
    assert "a backend and a webmail" in ask(
        "upload_start", '("bridge", 8 : nat64)', USER_A
    )
    release(data=data)
    assert number(ask("releases"), "backend_size") == len(data)
    assert number(ask("releases"), "webmail_size") == len(webmail_of(data))


def test__an_urgent_release_takes_three_approvals() -> None:
    wanted = release(urgent=True)
    approve(wanted, USER_A, USER_B)
    time.sleep(5)
    ask("wake", "()", USER_A)
    assert state(wanted) == "open" and "due_ns = null" in proposal(wanted)
    approve(wanted, USER_C)
    assert not approved()
    wait_for(wanted)
    assert approved()


def test__one_approver_cancels_or_withdraws_a_release() -> None:
    wanted = release()
    approve(wanted, USER_A, USER_B)
    assert ask("cancel", f"({wanted} : nat64)", USER_C) == "()"
    assert state(wanted) == "cancelled" and "version" not in ask("releases")
    told = text(proposal(wanted), "hash")
    assert "the proposal is cancelled" in ask(
        "approve", f'({wanted} : nat64, "{told}")', USER_C
    )
    # Its version is free again
    again = release(urgent=True)
    approve(again, USER_A, USER_B, USER_C)
    wait_for(again)
    assert ask("cancel", f"({again} : nat64)", USER_B) == "()"
    assert state(again) == "cancelled" and "version" not in ask("releases")
    assert "the proposal is cancelled" in ask("cancel", f"({again} : nat64)", USER_B)
    # Not any more once it was approved: neither its version nor its wasm
    old, webmail = (
        hashlib.sha256(data).hexdigest() for data in (WASM, webmail_of(WASM))
    )
    for version, one, two in (
        ("1.3.0", "x", "y"),
        ("1.4.0", old, "y"),
        ("1.4.0", "x", webmail),
    ):
        action = release_action(version, one, two)
        said = ask("propose", f"(variant {{ {action} }})", USER_A)
        assert "was approved before" in said, (version, one, two)


def test__pausing_takes_one_and_going_on_two() -> None:
    assert "nothing is paused" in ask("propose", "(variant { resume })", USER_A)
    assert "say why" in ask("pause", '("")', USER_A)
    assert ask("pause", '("a bad release")', USER_A) == "()"
    assert 'paused = opt "a bad release"' in ask("status")
    assert "paused already" in ask("pause", '("again")', USER_B)
    wanted = propose("resume")
    other = propose("resume")
    approve(other, USER_A)
    approve(wanted, USER_A)
    assert "paused = opt" in ask("status")
    approve(wanted, USER_B)
    assert "paused = null" in ask("status") and state(wanted) == "done"
    # An approval from before does not count for the next pause
    assert ask("pause", '("another bad release")', USER_A) == "()"
    told = text(proposal(other), "hash")
    assert "the proposal is void" in ask(
        "approve", f'({other} : nat64, "{told}")', USER_B
    )
    assert "another bad release" in ask("status")
    approve(propose("resume"), USER_A, USER_B)
    assert "paused = null" in ask("status")


def test__the_settings_name_the_groups(four: Dict[str, str]) -> None:
    first, second, other = (fake_principal(seed) for seed in (5, 6, 7))
    for canister in (first, second, other):
        approve(propose(deployment(canister)), USER_A, USER_B)
    assert ask("deployments").count("group = 3") == 3
    groups = {"group_1": canisters(5), "group_2": canisters(6)}
    wanted = propose(f"settings = {settings(list(four.values()), **groups)}")
    assert f"; group 1: {first}; group 2: {second}; " in proposal(wanted)
    approve(wanted, USER_A, USER_B, USER_C)
    wait_for(wanted)
    listed = [outer(each) for each in records(ask("deployments"))]
    found = {
        text(d.replace("principal ", ""), "canister"): number(d, "group")
        for d in listed
    }
    assert found == {first: 1, second: 2, other: 3}


def test__adding_a_deployment_takes_two(identity: str) -> None:
    canister = fake_principal(7)
    wanted = propose(deployment(canister))
    approve(wanted, USER_A)
    assert canister not in ask("deployments")
    approve(wanted, USER_B)
    assert canister in ask("deployments")
    assert "are void" not in events(), "there was no other proposal"
    again = f"(variant {{ {deployment(canister)} }})"
    assert "has this deployment already" in ask("propose", again, USER_A)
    this = canister_id(MANAGER, identity)
    itself = f"(variant {{ {deployment(this)} }})"
    assert "is no deployment's" in ask("propose", itself, USER_A)

    def refused(why: str, *parts: str) -> None:
        action = f"(variant {{ {deployment(*parts)} }})"
        assert why in ask("propose", action, USER_A), parts

    webmail, domain, new = (fake_principal(seed) for seed in (8, 9, 10))
    refused("is named twice", new, new)
    refused("is named twice", new, webmail, webmail)
    refused("is no deployment's", new, this)
    # A canister is part of one deployment only
    refused("part of another deployment", new, canister)
    refused("part of another deployment", new, webmail, canister)
    first = propose(deployment(new, webmail, domain))
    assert text(proposal(first), "text") == (
        f"add the deployment {new} with the webmail {webmail} and the domain "
        f"canister {domain}"
    )
    # Two at once: the one that takes effect first has it
    second = propose(deployment(fake_principal(11), webmail))
    for each in (first, second):
        approve(each, USER_A, USER_B)
    listed = ask("deployments")
    assert domain in listed and fake_principal(11) not in listed
    assert "is not added" in events()
    assert state(first) == "done" and state(second) == "void"
    # Nor does a deployment change its webmail that way
    first, second = (
        propose(deployment(fake_principal(12), fake_principal(seed)))
        for seed in (13, 14)
    )
    approve(second, USER_A)
    approve(first, USER_A, USER_B)
    assert f"open proposals for {fake_principal(12)} are void" in events()
    assert fake_principal(14) not in ask("deployments")
    assert state(first) == "done" and state(second) == "void"


def test__new_settings_replace_the_approvers(
    identity: str, four: Dict[str, str]
) -> None:
    lost, others = four[USER_C], [p for who, p in four.items() if who != USER_C]
    pending, once = release(), propose(deployment(fake_principal(5)))
    approve(once, USER_C)
    upload(WASM + b"\1", USER_C)

    removal = propose(f"settings = {settings(others, release=level(2, 1))}")
    stale = propose(f"settings = {settings(list(four.values()))}", USER_C)
    assert "takes you off the approvers" in ask(
        "cancel", f"({removal} : nat64)", USER_C
    )
    approve(removal, USER_A, USER_B)
    assert "due_ns = null" in proposal(removal), "two approvals change the settings"
    # The one to be removed can approve what others proposed, but not stop it
    approve(removal, USER_C)
    # Approvals that count until their approver leaves, which is before the
    # release's wait is over
    approve(pending, USER_B, USER_C)
    assert "due_ns = opt" in proposal(pending)
    wait_for(removal)

    assert lost not in ask("status")
    for method, argument in {**MEMBER_CALLS, **APPROVER_CALLS}.items():
        assert refused_to_others(method) in ask(method, argument, USER_C), method
    assert state(stale) == "void", "it would bring back who was removed"
    # One approval is left, so the wait is off until there are two again
    assert "due_ns = null" in proposal(pending) and lost not in proposal(pending)
    time.sleep(2)
    ask("wake", "()", USER_A)
    assert state(pending) == "open" and not approved()
    approve(pending, USER_A)
    wait_for(pending)

    # An approver again, but not with the approvals from before
    stricter = settings(list(four.values()), settings=level(4, 12))
    back = propose(f"settings = {stricter}")
    approve(back, USER_A, USER_B, identity)
    wait_for(back)
    # It keeps the number that decided it
    assert number(proposal(back), "needed") == 3
    approve(once, USER_A)
    assert state(once) == "open"
    approve(once, USER_C)
    assert state(once) == "done"


def test__settings_that_would_lock_everyone_out_are_refused(
    identity: str, four: Dict[str, str]
) -> None:
    everyone = list(four.values())
    one = f'principal "{everyone[0]}"'
    canister = f'opt principal "{fake_principal(257)}"'
    wrong = {
        settings([]): "1 to 20 approvers",
        settings(everyone + everyone[:1]): "is named twice",
        settings(everyone + ["2vxsx-fae"]): "cannot be an approver",
        settings(everyone, settings=level(5, 12)): "up to every approver",
        settings(everyone, routine=level(0, 1)): "an action needs 1 approval",
        settings(everyone, settings=level(3, 31 * 86_400)): "at most 30 days",
        settings(everyone, urgent=level(1, 1)): "at least the approvals of a release",
        settings(everyone, restore=level(1, 1)): "at least the approvals of a release",
        settings(
            everyone, settings=level(2, 12)
        ): "approvals and the wait of every other",
        settings(
            everyone, settings=level(3, 11)
        ): "approvals and the wait of every other",
        settings(everyone, group_1=canisters(5, 5)): "is in two groups",
        settings(
            everyone, group_1=canisters(5), group_2=canisters(5)
        ): "is in two groups",
        settings(everyone, group_2=canisters(*range(5, 106))): "at most 100",
        settings(everyone, group_1='vec { principal "aaaaa-aa" }'): "is no deployment",
        settings(everyone, hold_seconds="1801 : nat64"): "10 to 30 minutes",
        settings(everyone, hold_seconds="599 : nat64"): "10 to 30 minutes",
        settings(everyone, expire_seconds="0 : nat64"): "expires after a minute",
        settings(everyone, operators=principals(everyone[:1])): "is named twice",
        settings(everyone, operators=principals(["2vxsx-fae"])): "be an operator",
        settings(everyone, creator=f"opt {one}"): "cannot be the creator",
        settings(everyone, new_per_day="101 : nat64"): "at most 100 new",
        settings(everyone, sender=f"opt {one}"): "cannot be the sending canister",
        settings(
            everyone, sender='opt principal "aaaaa-aa"'
        ): "cannot be the sending canister",
        settings(
            everyone, creator=canister, sender=canister
        ): "cannot be the sending canister",
        settings(everyone, payer=f"opt {one}"): "cannot be the payer",
        settings(everyone, payer='opt principal "aaaaa-aa"'): "cannot be the payer",
        settings(
            everyone, payer=canister, excess_to=f"opt {one}"
        ): "cannot be the canister that gets the excess",
        settings(everyone, excess_to=canister): "without a payer there is no excess",
    }
    for argument, why in wrong.items():
        action = f"(variant {{ settings = {argument} }})"
        assert why in ask("propose", action, USER_A), why
    too_long = settings(everyone, routine=level(1, 31 * 86_400))
    assert "at most 30 days" in install(identity, too_long, ok=False)


def test__a_proposal_without_enough_approvals_expires(
    identity: str, four: Dict[str, str]
) -> None:
    times = {
        "routine": level(2, 66),
        "settings": level(3, 66),
        "expire_seconds": "60 : nat64",
    }
    everyone = list(four.values())
    install(identity, settings(everyone, **times))
    others = [p for who, p in four.items() if who != USER_C]
    wanted = release()
    approve(wanted, USER_A)
    removal = propose(f"settings = {settings(others, **times)}")
    approve(removal, USER_A, USER_B, USER_C)
    short, enough = (propose(deployment(fake_principal(n))) for n in (8, 9))
    approve(short, USER_B, USER_C)
    approve(enough, USER_B, USER_C)
    before = due(enough)
    time.sleep(25)
    approve(enough, USER_A)
    assert state(wanted) == "open"
    wait_for(wanted, "expired", 60)
    assert "version" not in ask("releases")
    # USER_C leaves, and their approvals with them. What waited on one neither
    # expires at once nor takes effect as if the others had been there before.
    wait_for(removal)
    assert state(short) == "open" and "due_ns = null" in proposal(short)
    assert state(enough) == "open" and due(enough) - before > 40 * 10**9
    install(identity, settings(everyone))


def test__an_approver_has_at_most_five_open() -> None:
    for n in range(5):
        propose(deployment(fake_principal(20 + n)))
    sixth = f"(variant {{ {deployment(fake_principal(30))} }})"
    assert "5 proposals open" in ask("propose", sixth, USER_A)
    new_id(ask("propose", sixth, USER_B))


def test__the_first_releases_manager_can_be_upgraded(
    identity: str, four: Dict[str, str], tmp_path: Path
) -> None:
    wasm = download(tmp_path, FIRST_MANAGER, "manager.wasm")
    argument = settings(list(four.values()))
    before = argument.replace("; sender = null; payer = null; excess_to = null", "")
    assert before != argument
    icp(
        *("canister", "install", MANAGER, "--mode", "reinstall", "--yes"),
        *("--wasm", str(wasm), "--args", f"({before})"),
        identity=identity,
    )
    added = propose(deployment(fake_principal(8)))
    icp("canister", "stop", MANAGER, identity=identity)
    icp("deploy", MANAGER, "--mode", "upgrade", "--yes", identity=identity)
    icp("canister", "start", MANAGER, identity=identity)
    told = ask("status")
    for new in ("sender", "payer", "excess_to"):
        assert f"{new} = null" in told
    assert state(added) == "open"
    # And the new settings can be stored. New deployments need a new manager: a
    # setup has other columns since.
    named = {
        new: fake_principal(n)
        for new, n in (("sender", 257), ("payer", 513), ("excess_to", 769))
    }
    ready = settings(
        list(four.values()),
        **{new: f'opt principal "{who}"' for new, who in named.items()},
    )
    wanted = propose(f"settings = {ready}")
    approve(wanted, USER_A, USER_B, USER_C)
    wait_for(wanted)
    told = ask("status")
    for new, who in named.items():
        assert f'{new} = opt principal "{who}"' in told


def test__the_timer_carries_out_what_is_due(identity: str) -> None:
    wanted = release()
    approve(wanted, USER_A, USER_B)
    # The timer is the installation's, and the upgrade's after an upgrade
    wait_until(lambda: state(wanted) == "done", "the timer", 100)
    icp("canister", "stop", MANAGER, identity=identity)
    icp("deploy", MANAGER, "--mode", "upgrade", "--yes", identity=identity)
    icp("canister", "start", MANAGER, identity=identity)
    assert approved(), "the upgrade kept the release"
    assert "the manager was upgraded" in events() and "installed" in events()
    later = release("1.4.0", data=WASM + b"\2")
    approve(later, USER_A, USER_B)
    wait_until(lambda: state(later) == "done", "the timer after the upgrade", 100)


def test__a_backup_is_the_whole_database(tmp_path: Path) -> None:
    data = WASM + bytes(range(256)) * 8192  # the file then takes several pieces
    wanted = release(data=data)
    approve(wanted, USER_A)
    found, mark, size = b"", "null", 1
    while len(found) < size:
        piece = ask(
            "backup",
            f"(record {{ offset = {len(found)} : nat64; mark = {mark} }})",
            USER_B,
        )
        size, mark = number(piece, "size"), f'opt "{text(piece, "mark")}"'
        found += blob_of(piece, "data")
    assert len(found) == size > 2 * MIB
    file = tmp_path / "manager.db"
    file.write_bytes(found)
    with sqlite3.connect(file) as copy:
        assert copy.execute("PRAGMA integrity_check").fetchall() == [("ok",)]
        pieces = copy.execute(
            "SELECT data FROM release_pieces WHERE program = 'backend' "
            "ORDER BY number"
        )
        assert b"".join(row[0] for row in pieces) == data
        assert copy.execute("SELECT count(*) FROM approvals").fetchone() == (1,)
        # The log only grows, whatever a later release's code asks of it
        for change in ("DELETE FROM events", "UPDATE events SET what = ''"):
            with pytest.raises(sqlite3.IntegrityError):
                copy.execute(change)
    # A piece of the state before a change does not go with one after it
    ask("pause", '("a change")', USER_A)
    rest = f"(record {{ offset = 1 : nat64; mark = {mark} }})"
    assert "start the backup again" in ask("backup", rest, USER_B)
    unnamed = "(record { offset = 1 : nat64; mark = null })"
    assert "name the mark" in ask("backup", unnamed, USER_B)


def test__what_happened_is_public() -> None:
    wanted = release()
    approve(wanted, USER_A)
    ask("cancel", f"({wanted} : nat64)", USER_B)
    ask("pause", '("because")', USER_C)
    log = events()
    for what in ("proposed", "approved", "cancelled", "paused: because", "installed"):
        assert what in log, what
    for who in (USER_A, USER_B, USER_C):
        assert principal_of(who) in log
    newest = number(log, "id")
    page = f"(record {{ before = opt ({newest} : nat64); limit = 1 : nat64 }})"
    assert number(ask("events", page), "id") == newest - 1
