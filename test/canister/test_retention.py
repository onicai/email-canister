"""How long each box keeps mail, on a local replica: the members' settings,
and the daily sweep that has the ingest pump move expired Inbox mail to Trash
and delete expired Trash mail. The rules in detail are in
native/test_retention.cpp.

$ make build-test
$ icp network start -d
$ pytest --network=local --identity=$TEST_IDENTITY test/canister/test_retention.py

Reinstalls the email-canister-test canister, which erases its mail.
"""

# pylint: disable=missing-function-docstring, redefined-outer-name, unused-argument

import re
from typing import Dict

import pytest

from .support import (
    CANISTER_NAME,
    DOMAIN,
    OK,
    add_mailbox,
    call,
    clean_due,
    deliver,
    icp,
    mail,
    purge,
    wait_until,
    wait_until_drained,
)
from .test_mailbox import NOBODY, USER_A, page, principal_of, uids
from .test_outbox import DAY_NS
from .test_storage import upgrade


@pytest.fixture(scope="module")
def users(network: str, identity: str) -> Dict[str, str]:
    return {name: principal_of(name) for name in (USER_A, NOBODY)}


@pytest.fixture(scope="module", autouse=True)
def canister(network: str, identity: str, users: Dict[str, str]) -> None:
    icp("deploy", CANISTER_NAME, "--mode", "reinstall", "--yes", identity=identity)
    icp("canister", "top-up", "--amount", "20t", CANISTER_NAME, identity=identity)
    call("admin_set_domain", f'("{DOMAIN}")')
    assert "error" not in add_mailbox("alice", users[USER_A]).lower()


def windows(inbox: int, sent: int, spam: int, trash: int) -> str:
    return (
        f"(record {{ inbox_days = {inbox} : nat64; sent_days = {sent} : nat64; "
        f"spam_days = {spam} : nat64; trash_days = {trash} : nat64 }})"
    )


def check_new_windows() -> None:
    reply = mail("mail_retention", "alice", "()", USER_A)
    for box, days in (("inbox", 0), ("sent", 0), ("spam", 30), ("trash", 30)):
        assert f"{box}_days = {days} : nat64" in reply


def test__a_new_mailbox_keeps_inbox_and_sent_mail_for_ever(
    users: Dict[str, str],
) -> None:
    check_new_windows()
    # So does an address given out again, whatever its last members had set
    mail("mail_retention_set", "alice", windows(7, 8, 9, 10), USER_A)
    purge("alice")
    assert "error" not in add_mailbox("alice", users[USER_A]).lower()
    check_new_windows()


def test__only_members_set_the_windows_and_each_is_at_most_3650_days() -> None:
    no_mailbox = "no such mailbox for this principal"
    assert no_mailbox in mail(
        "mail_retention_set", "alice", windows(1, 1, 1, 1), NOBODY
    )
    assert "at most 3650 days" in mail(
        "mail_retention_set", "alice", windows(30, 3651, 30, 30), USER_A
    )
    check_new_windows()


def test__the_sweep_moves_expired_inbox_mail_to_trash_and_the_list_says_when() -> None:
    for n in range(2):
        assert re.search(
            OK, deliver(f"Kept wren{n}", f"<wren{n}@sender.example>", to="alice")
        )
    wait_until_drained()
    old, young = uids(page(USER_A, local="alice"))
    assert "expires_ns = opt" not in page(USER_A, local="alice")

    # Backdated past a week once the cleanup of the deliveries has ended, so
    # that only the sweep finds it
    mail("mail_retention_set", "alice", windows(7, 30, 30, 30), USER_A)
    assert "expires_ns = opt" in page(USER_A, local="alice")
    wait_until(lambda: not clean_due("alice"), "the cleanup the setting asked for")
    call(
        "dev_file_exec",
        f'("alice", "UPDATE messages SET received_ns = received_ns - {8 * DAY_NS} '
        f'WHERE uid = {old}")',
    )
    assert old in uids(page(USER_A, local="alice"))

    call("dev_retention_sweep")
    wait_until(lambda: old in uids(page(USER_A, local="alice", folder=1)), "the move")
    assert young in uids(page(USER_A, local="alice"))
    assert old not in uids(page(USER_A, local="alice"))
    assert not clean_due("alice")


def test__an_upgrade_sweeps_at_once(identity: str) -> None:
    assert re.search(OK, deliver("Upgraded auk", "<auk@sender.example>", to="alice"))
    wait_until_drained()
    auk = uids(page(USER_A, local="alice"))[0]
    wait_until(lambda: not clean_due("alice"), "the cleanup of the delivery")
    call(
        "dev_file_exec",
        f'("alice", "UPDATE messages SET received_ns = received_ns - {8 * DAY_NS} '
        f'WHERE uid = {auk}")',
    )
    # The timer counts a day afresh from the upgrade, so the upgrade sweeps
    assert upgrade(identity) == ""
    wait_until(lambda: auk in uids(page(USER_A, local="alice", folder=1)), "the move")


def test__kept_inbox_mail_stays_past_its_window() -> None:
    assert re.search(OK, deliver("Kept puffin", "<puffin@sender.example>", to="alice"))
    wait_until_drained()
    puffin = uids(page(USER_A, local="alice"))[0]
    mail("mail_retention_set", "alice", windows(7, 30, 30, 30), USER_A)
    wait_until(lambda: not clean_due("alice"), "the cleanup the setting asked for")
    mail(
        "mail_keep",
        "alice",
        f"(vec {{ {puffin} : nat64 }}, true)",
        USER_A,
    )
    call(
        "dev_file_exec",
        f'("alice", "UPDATE messages SET received_ns = received_ns - {8 * DAY_NS} '
        f'WHERE uid = {puffin}")',
    )
    call("dev_retention_sweep")
    wait_until(lambda: not clean_due("alice"), "the sweep's cleanup")
    assert puffin in uids(page(USER_A, local="alice"))
    assert "expires_ns = null" in mail(
        "mail_get", "alice", f"({puffin} : nat64)", USER_A
    )

    # No longer kept, it goes at the next turn
    mail(
        "mail_keep",
        "alice",
        f"(vec {{ {puffin} : nat64 }}, false)",
        USER_A,
    )
    wait_until(
        lambda: puffin in uids(page(USER_A, local="alice", folder=1)), "the move"
    )


def test__a_box_kept_for_ever_says_so_in_the_list() -> None:
    mail("mail_retention_set", "alice", windows(0, 0, 30, 30), USER_A)
    listed = page(USER_A, local="alice")
    assert "expires_ns = null" in listed
    assert "expires_ns = opt" not in listed
    assert 'result = "ok"' in call("admin_check", '("alice", null)')
