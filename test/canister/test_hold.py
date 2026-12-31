"""The hold that an upgrade can ask for, on a local replica: until it ends, no
mail comes in or goes out and nothing changes, only the mailboxes' files are
brought up to date.

$ make build-test
$ make build-relay-stub
$ icp network start -d
$ pytest --network=local --identity=$TEST_IDENTITY test/canister/test_hold.py

Reinstalls the email-canister-test and relay_stub canisters, which erases their state.
"""

# pylint: disable=missing-function-docstring, redefined-outer-name, unused-argument

import re
import struct
import time
from typing import Iterator

import pytest

from .support import (
    CANISTER_NAME,
    DOMAIN,
    OK,
    add_mailbox,
    call,
    deliver,
    fake_principal,
    icp,
    mail,
    number,
    request,
    search,
    stats,
    wait_until,
    wait_until_drained,
)
from .test_mailbox import ADMIN_CALLS, DID, MAILBOX_CALLS, USER_A, principal_of
from .test_outbox import (
    QUEUED,
    SENDING,
    SENT,
    STUB,
    crash,
    send,
    state,
    stub,
    timing,
    wait_for,
)
from .test_outbox import stats as bridge_stats
from .test_storage import upgrade

BUSY = "busy: the mail server is being upgraded"
LONG = 1800  # the longest a hold may last


def is_query(method: str) -> bool:
    return bool(re.search(rf'"{method}" : [^;]*\) query;', DID))


def held_argument(seconds: int) -> str:
    """(record { hold_seconds = <seconds> : nat64 }), encoded as Candid, in hex"""
    return "4449444c016c01bfe0ca810b780100" + struct.pack("<Q", seconds).hex()


def held_until() -> int:
    """When the hold ends by itself, or 0 without one"""
    found = re.search(
        r"held_until_ns = (?:opt \(?([\d_]+)|null)", call("upgrade_health")
    )
    assert found
    return int((found.group(1) or "0").replace("_", ""))


@pytest.fixture(scope="module", autouse=True)
def canister(network: str, identity: str) -> None:
    icp(
        "deploy", CANISTER_NAME, STUB, "--mode", "reinstall", "--yes", identity=identity
    )
    icp("canister", "top-up", "--amount", "20t", CANISTER_NAME, identity=identity)
    call("admin_set_domain", f'("{DOMAIN}")')
    assert "error" not in add_mailbox("alice", principal_of(USER_A)).lower()
    bridge = icp("canister", "status", STUB, "--id-only", identity=identity).strip()
    call("admin_set_bridge", f'(principal "{bridge}")')
    stub("stub_reset")


@pytest.fixture(autouse=True)
def released() -> Iterator[None]:
    yield
    call("upgrade_finish")


def test__a_held_deployment_refuses_mail_and_every_change(identity: str) -> None:
    before = time.time_ns()
    assert upgrade(identity, args=held_argument(LONG)) == ""
    assert before < held_until() <= time.time_ns() + LONG * 10**9
    # Refused for now, so that the sender's server tries again
    assert "code = 451" in deliver("Held heron", "<heron@sender.example>")
    asked = call("smtp_request_validate", request("Held heron"))
    assert "code = 451" in asked

    for method, argument in ADMIN_CALLS.items():
        if not is_query(method):
            assert BUSY in call(method, argument), method
    for method, argument in MAILBOX_CALLS.items():
        if not is_query(method):
            assert BUSY in mail(method, "alice", argument, USER_A), method
    for method, argument in (
        (
            "mail_background_set",
            '(record { kind = 0 : nat64; mime = ""; data = blob "" })',
        ),
        ("mail_theme_set", "(1 : nat64)"),
        ("mail_swipes_set", "(record { left = 0 : nat64; right = 0 : nat64 })"),
        ("mail_openchat_set", '("")'),
        ("mail_agent_rename", '(1 : nat64, "Helper")'),
        ("mail_agent_add_mailbox", '(1 : nat64, "alice")'),
        ("mail_agent_remove_mailbox", '(1 : nat64, "alice")'),
        ("mail_agent_remove", "(1 : nat64)"),
    ):
        assert BUSY in call(method, argument, USER_A), method

    # Mail can be read meanwhile
    listed = mail("mail_list", "alice", MAILBOX_CALLS["mail_list"], USER_A)
    assert "busy" not in listed and "record" in listed

    assert call("upgrade_finish") == "()"
    assert held_until() == 0
    assert re.search(OK, call("smtp_request_validate", request("Free heron")))
    assert re.search(OK, deliver("Free heron", "<heron@sender.example>"))
    assert call("mail_theme_set", "(1 : nat64)", USER_A) == "()"
    wait_until_drained()


def test__a_held_deployment_handles_no_mail_until_the_hold_ends(identity: str) -> None:
    call("dev_pause", "(true)")  # this and the crash end with the upgrade
    assert re.search(OK, deliver("Waiting egret", "<egret@sender.example>"))
    crash("before_call")
    message = send(subject="Waiting")
    assert upgrade(identity, args=held_argument(LONG)) == ""
    time.sleep(4)
    assert stats()["queued"] == 1 and search("egret") == []
    assert state(message) == QUEUED and bridge_stats()["calls"] == 0
    # The end of the hold is enough to go on: nothing else is called
    assert call("upgrade_finish") == "()"
    wait_until_drained()
    assert len(search("egret")) == 1
    wait_for(message, SENT)
    assert bridge_stats()["sends"] == 1


def test__a_timer_that_traps_stops_no_other_timer(identity: str) -> None:
    assert upgrade(identity, args=held_argument(20)) == ""
    crash("hold_end")
    try:
        wait_until(lambda: held_until() == 0, "the end of the hold")
        time.sleep(3)  # its timer has trapped by now
        # Another timer brings the mail in
        assert re.search(OK, deliver("Timely curlew", "<curlew@sender.example>"))
        wait_until_drained()
        assert len(search("curlew")) == 1
    finally:
        crash("")


@pytest.mark.parametrize("hold", ["", held_argument(LONG)], ids=["free", "held"])
def test__a_message_being_sent_keeps_its_time_for_retries(
    identity: str, hold: str
) -> None:
    stub("stub_set_mode", '("sending")')
    message = send(subject="Slow")
    wait_for(message, SENDING)
    # Its 15 minutes for retries ended while the upgrades kept it waiting, but
    # not the day after which it is given up
    earlier = f"SET first_attempt_ns = first_attempt_ns - {3600 * 10**9}"
    call("dev_file_exec", f'("alice", "UPDATE outbox {earlier} WHERE state = 1")')
    assert upgrade(identity, args=held_argument(LONG)) == ""
    assert upgrade(identity, args=hold) == ""
    asked = bridge_stats()["calls"]
    assert call("upgrade_finish") == "()"
    timing(10**9, 900 * 10**9)
    wait_until(lambda: bridge_stats()["calls"] > asked, "the next try")
    time.sleep(2)
    assert state(message) == SENDING
    stub("stub_finish", '("sent")')
    wait_for(message, SENT)
    stub("stub_set_mode", '("sent")')


def test__a_held_deployment_brings_its_files_up_to_date(identity: str) -> None:
    assert upgrade(identity, args=held_argument(LONG)) == ""
    call("dev_schema_step", '("CREATE TABLE held(x)")')
    wait_until(
        lambda: number(call("upgrade_health"), "waiting") == 0, "the files' upgrade"
    )
    assert held_until() > 0, "the hold ended first"
    health = call("upgrade_health")
    assert "problems = vec {}" in health and number(health, "mailboxes") == 1
    call("dev_file_exec", '("alice", "INSERT INTO held VALUES(1)")')


def test__a_registry_that_cannot_be_read_is_a_problem() -> None:
    call("dev_fail_statements", '("FROM mailboxes ORDER BY local")')
    try:
        health = call("upgrade_health")
    finally:
        call("dev_fail_statements", '("")')
    assert "the list of mailboxes cannot be read" in health
    assert "problems = vec {}" in call("upgrade_health")


def test__a_hold_ends_by_itself(identity: str) -> None:
    # The step above is on the heap: without it, alice's file is a newer
    # release's, and her mail waits
    call("dev_pause", "(true)")
    assert re.search(OK, deliver("Late bittern", "<bittern@sender.example>"))
    assert upgrade(identity, args=held_argument(20)) == ""
    call("dev_schema_step", '("CREATE TABLE held(x)")')
    assert "code = 451" in deliver("Early bittern", "<early@sender.example>")
    # Asks nothing that could end it: the mail comes in by the timer alone
    wait_until(lambda: len(search("bittern")) == 1, "the end of the hold")
    assert held_until() == 0
    assert re.search(OK, deliver("Free bittern", "<free@sender.example>"))


def test__an_upgrade_without_an_argument_holds_nothing(identity: str) -> None:
    assert upgrade(identity, args=held_argument(LONG)) == ""
    assert held_until() > 0
    for args in ("", "4449444c0000", held_argument(0)):
        assert upgrade(identity, args=args) == ""
        assert held_until() == 0
        call("dev_schema_step", '("CREATE TABLE held(x)")')
        assert re.search(OK, deliver("Plain stork", f"<stork{args}@sender.example>"))


def test__an_argument_it_does_not_know_refuses_the_upgrade(identity: str) -> None:
    assert "at most 1800 seconds" in upgrade(identity, args=held_argument(LONG + 1))
    assert upgrade(identity, args="4449444c00017105626f677573") != ""
    # The canister goes on as before
    assert held_until() == 0
    assert re.search(OK, deliver("Same grebe", "<grebe@sender.example>"))


def test__only_a_repair_needed_since_the_upgrade_is_a_problem(identity: str) -> None:
    add_mailbox("carol", fake_principal(1))
    add_mailbox("dave", fake_principal(2))
    broken = "UPDATE counters SET next_uid = next_uid + 5"
    call("dev_file_exec", f'("carol", "{broken}")')
    assert "next_uid" in call("admin_check", '("carol", null)')
    # The steps the tests add are on the heap: the upgrade brings none
    assert upgrade(identity, args=held_argument(LONG)) == ""
    call("dev_schema_step", '("CREATE TABLE held(x)")')
    wait_until(
        lambda: number(call("upgrade_health"), "waiting") == 0, "the files' upgrade"
    )
    health = call("upgrade_health")
    assert number(health, "need_repair") == 1 and "problems = vec {}" in health
    # One whose version is not its registry's is found by the upgrade
    call("dev_file_exec", '("dave", "PRAGMA user_version = 9999")')
    call("dev_schema_step", '("CREATE TABLE more(x)")')
    wait_until(
        lambda: number(call("upgrade_health"), "waiting") == 0, "the next upgrade"
    )
    health = call("upgrade_health")
    assert number(health, "need_repair") == 2
    assert "a mailbox: the file has schema version 9999" in health
    # Nor is one that was repaired meanwhile hidden by what it needed before,
    # even when the same is wrong with it again
    assert call("upgrade_finish") == "()"
    mended = broken.replace("+", "-")
    call("dev_file_exec", f'("carol", "{mended}")')
    assert 'result = "ok"' in call("admin_check", '("carol", null)')
    call("dev_file_exec", f'("carol", "{broken}")')
    assert "next_uid" in call("admin_check", '("carol", null)')
    assert "next_uid" in call("upgrade_health")
