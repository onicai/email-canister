"""How the manager goes back to a snapshot, and when it does not, on a local
network of its own (manager_group.py).

$ make build-manager-test
$ pytest --network=local --identity=$TEST_IDENTITY test/canister/test_manager_restores.py
"""

# pylint: disable=missing-function-docstring, redefined-outer-name, unused-import

import time
from functools import partial
from typing import Any, Dict

import pytest

from .fake_backend import module
from .manager_group import (
    FAR,
    MANAGER,
    NEAR,
    PAGE,
    Group,
    backend,
    going_on,
    group,
    put_old,
    sha,
    while_it_checks,
    while_it_sends,
)
from .support import number, text, wait_until
from .test_mailbox import USER_A, principal_of
from .test_manager import new_id, principals


@pytest.mark.parametrize("how", ["", "lose"])
def test__only_its_own_snapshot_is_restored(group: Group, how: str) -> None:
    old = put_old(group)
    version = group.next_version()
    group.approve(backend(version, problems=["a table is broken"]), version)
    while_it_sends(group, version)
    # Mail can still come in after this one
    group.run("canister", "stop", NEAR)
    group.run("canister", "snapshot", "create", NEAR)
    group.run("canister", "start", NEAR)
    [theirs] = group.snapshots(NEAR)
    group.fail("snapshot", how)
    assert group.ended() == "restored" and sha(old) in group.runs(NEAR)
    [taken] = set(group.snapshots(NEAR)) - {theirs}
    assert group.snapshot() == taken


def test__a_wasm_that_somebody_else_installed_is_not_undone(group: Group) -> None:
    put_old(group)
    version = group.next_version()
    group.approve(backend(version, waiting=3), version)
    while_it_checks(group, version)
    theirs = module(f"theirs after {version}", {})
    group.upgrade_by_hand(theirs)
    assert group.ended() == "failed"
    assert "installed another wasm" in group.note()
    assert sha(theirs) in group.runs(NEAR)


def test__a_restore_that_fails_keeps_the_snapshot(group: Group) -> None:
    old = put_old(group)
    version = group.next_version()
    group.approve(backend(version, held_until_ns=None), version)
    group.start(version, NEAR)
    group.went("failed")
    taken = group.snapshot()
    group.change(keep=1)
    try:
        # The old wasm is back, but not the mail
        group.upgrade_by_hand(old)
        # A lost answer counts for many refusals, so it gives up sooner
        group.fail("undo_load", " ".join(["vanish"] * 500), grace=5)
        group.settle(f"restore = {group.newest()} : nat64")
        group.went("failed")
        for _ in range(5):
            group.ask("wake")
            time.sleep(2)
        assert taken in group.snapshots(NEAR)
    finally:
        group.change(keep=3600)


def test__a_version_that_gives_no_answer_any_more_is_undone(group: Group) -> None:
    old = put_old(group)
    version = group.next_version()
    group.approve(backend(version, waiting=3), version)
    while_it_checks(group, version)
    # Its status cannot be had for a while: that says nothing about the version
    group.fail("status", " ".join(["vanish"] * 6), grace=5)
    wait_until(group.paused, "the alarm")
    for _ in range(5):
        group.ask("wake")
        time.sleep(3)
    assert "ended_ns = null" in group.job()
    group.run("canister", "stop", NEAR)
    assert group.ended() == "restored" and "no answer any more" in group.note()
    assert sha(old) in group.runs(NEAR)


def test__a_restore_is_one_also_when_the_old_wasm_runs(group: Group) -> None:
    put_old(group)
    version = group.next_version()
    group.approve(backend(version), version)
    group.fail("install", "refuse")
    group.start(version, NEAR)
    assert group.ended() == "failed"
    group.fail("undo_load", "refuse refuse")
    group.settle(f"restore = {group.newest()} : nat64")
    wait_until(lambda: "undo_load: " in group.note(), "the first try")
    # Another change of the canister is no sign that the snapshot was loaded
    limit = ("--freezing-threshold", "31d", "-f")
    group.run("canister", "settings", "update", NEAR, *limit)
    assert group.ended() == "restored"
    since = group.events().split(f"restore of {group.ids[NEAR]}: undo_load")[0]
    # The second refusal: the first one is in the note, and so in the pause
    assert since.count(f'"{group.ids[NEAR]}: undo_load: ') == 1


def test__an_upgrade_can_be_undone_before_its_last_look(group: Group) -> None:
    old = put_old(group)
    put_old(group, FAR)
    group.change(look_again=3600)
    version = group.next_version()
    group.approve(backend(version), version)
    group.start(version, NEAR, FAR)
    wait_until(lambda: text(group.job(), "step") == "watch", "the watch")
    group.change(look_again=1)
    # The other one waits for that look
    undone = group.newest()
    group.nothing_begins()
    assert group.newest() == undone
    group.settle(f"restore = {undone} : nat64")
    assert group.ended() == "restored"
    assert sha(old) in group.runs(NEAR)
    assert text(group.job(1), "step") == "cancelled"
    # Nor does it get what people just undid, until they say so
    group.nothing_begins()
    assert group.paused() and group.newest() == undone + 1
    group.settle("resume")
    group.began(undone + 2)
    assert group.ended() == "done" and group.ids[FAR] in group.job()
    # The one that was undone stays as people left it
    group.nothing_begins()
    assert group.newest() == undone + 2 and sha(old) in group.runs(NEAR)


@pytest.mark.parametrize("snapshot", ["there", "gone"])
def test__going_back_further_ends_the_newest_upgrades_watch(
    group: Group, snapshot: str
) -> None:
    old = put_old(group)
    # The snapshot of an upgrade that failed is kept when the next one begins
    for answer, step in (({"held_until_ns": None}, "failed"), ({}, "watch")):
        group.change(look_again=3600)
        version = group.next_version()
        group.approve(backend(version, **answer), version)
        group.start(version, NEAR)
        wait_until(partial(group.at, step), step)
        if group.paused():
            group.settle("resume")
    group.change(look_again=1)
    if snapshot == "gone":
        theirs = group.snapshot(back=1)
        group.run("canister", "snapshot", "delete", NEAR, theirs)
    group.settle(f"restore = {group.newest() - 1} : nat64")
    if snapshot == "gone":
        # The newest version stays, and so does the last look at it
        assert group.ended() == "failed" and "snapshot is gone" in group.note()
        assert text(group.job(1), "step") == "watch"
        group.settle(f"restore = {group.newest() - 1} : nat64")
        assert group.ended() == "restored"
    else:
        assert group.ended() == "restored" and sha(old) in group.runs(NEAR)
    assert text(group.job(2 if snapshot == "gone" else 1), "step") == "cancelled"


def test__a_failure_during_a_pause_needs_its_own_going_on(group: Group) -> None:
    put_old(group)
    version = group.next_version()
    group.approve(backend(version, problems=["a table is broken"]), version)
    while_it_sends(group, version)
    # Four bytes each: the text that is kept ends after a whole one
    group.ask("pause", f'("a holiday {"🎄" * 120}")')
    waits = new_id(group.ask("propose", "(variant { resume })"))
    assert group.ended() == "restored" and group.state(waits) == "void"
    paused = group.ask("status")
    assert "a table is broken" in paused and "a holiday" in paused


@pytest.mark.parametrize("how", ["refuse refuse refuse", "vanish"])
def test__a_wasm_installed_during_a_restore_stays(group: Group, how: str) -> None:
    put_old(group)
    version = group.next_version()
    group.approve(backend(version, problems=["a table is broken"]), version)
    group.fail("undo_load", how, grace=60)
    group.start(version, NEAR)
    wait_until(lambda: group.at("undo_load"), "the restore")
    theirs = module(f"theirs during {version}", {})
    group.upgrade_by_hand(theirs)
    if how == "vanish":
        # The load could still land: only after that it is decided
        time.sleep(12)
        assert group.at("undo_load")
    assert group.ended() == "failed" and sha(theirs) in group.runs(NEAR)
    assert "installed another wasm" in group.note()


def test__mailboxes_that_are_never_converted_undo_the_upgrade(group: Group) -> None:
    old = put_old(group)
    version = group.next_version()
    # Four minutes before the hold ends, it is time to go back
    until = time.time_ns() + 310 * 10**9
    group.approve(backend(version, waiting=3, held_until_ns=until), version)
    group.start(version, NEAR)
    # It says so meanwhile too, so also when the time is over between two looks
    waits = "wait for their conversion: 3"

    def says_so_while_it_checks() -> bool:
        told = group.job()
        return text(told, "step") == "check" and waits in told

    wait_until(says_so_while_it_checks, "the wait")
    assert group.ended() == "restored" and waits in group.note()
    assert sha(old) in group.runs(NEAR)


@pytest.mark.parametrize(
    "step, how",
    [
        ("", ""),
        ("undo_stop", "lose"),
        ("undo_load", "lose"),
        ("undo_start", "lose"),
        ("undo_stop", "refuse refuse"),
        ("undo_stop", "vanish"),
        ("undo_start", "refuse refuse"),
    ],
)
def test__a_failed_check_restores_the_snapshot(
    group: Group, step: str, how: str
) -> None:
    old = put_old(group, FAR)
    version = group.next_version()
    group.approve(backend(version, problems=["a table is broken"]), version)
    group.fail(step, how, grace=5)
    group.start(version, FAR)
    assert group.ended() == "restored"
    assert sha(old) in group.runs(FAR)
    assert "a table is broken" in group.note() and group.paused()


def test__a_wrong_version_restores_the_snapshot(group: Group) -> None:
    old = put_old(group)
    version = group.next_version()
    group.approve(backend("9.9.9"), version)
    # As the IC does for a while after a big install
    group.fail("undo_load", " ".join(["refuse"] * 6))
    group.start(version, NEAR)
    wait_until(lambda: text(group.job(), "step") == "undo_load", "the restore")
    # Nor does it matter that somebody starts it meanwhile
    group.run("canister", "start", NEAR)
    assert group.ended() == "restored"
    assert sha(old) in group.runs(NEAR) and "version 9.9.9" in group.note()


@pytest.mark.parametrize(
    "answer, why",
    [
        ({"held_until_ns": None}, "mail came in"),
        ({"held_until_ns": 1}, "mail came in"),
        # Less than two minutes are left
        ({"held_until_ns": 100}, "too late to restore by itself"),
        ({"held_until_ns": 40, "problems": [], "waiting": 3}, "too late to restore"),
    ],
)
def test__nothing_is_restored_once_mail_can_have_come_in(
    group: Group, answer: Dict[str, Any], why: str
) -> None:
    put_old(group)
    version = group.next_version()
    told: Dict[str, Any] = {"problems": ["a table is broken"], **answer}
    if told["held_until_ns"]:
        told["held_until_ns"] = time.time_ns() + told["held_until_ns"] * 10**9
    new = backend(version, **told)
    group.approve(new, version)
    group.start(version, NEAR)
    assert group.ended() == "failed"
    assert why in group.note()
    # The new version stays, and people decide
    assert sha(new) in group.runs(NEAR) and group.paused()


@pytest.mark.parametrize("answer", [None, b"DIDL\0\1\x71\2no", b"no Candid"])
def test__a_release_that_gives_no_answer_stays_for_people(
    group: Group, answer: Any
) -> None:
    old = put_old(group)
    version = group.next_version()
    replies = {} if answer is None else {"upgrade_health": answer}
    new = module(version, replies)
    group.approve(new, version)
    group.fail("", "", run=5)  # an answer it cannot read traps
    group.start(version, NEAR)
    assert group.ended() == "failed"
    assert "gives no answer" in group.note()
    assert sha(new) in group.runs(NEAR) and group.paused()

    # Three people, here one, can decide to go back all the same
    undone = group.newest()
    action = f"restore = {undone} : nat64"
    twice = new_id(group.ask("propose", f"(variant {{ {action} }})"))
    group.settle(action)
    assert group.ended() == "restored"
    # Once: a second time would lose what came in since
    assert group.state(twice) == "void"
    assert number(group.ask("upgrades", PAGE), "id") == undone + 1
    assert sha(old) in group.runs(NEAR)


def test__a_stop_that_lands_late_does_not_leave_it_down(group: Group) -> None:
    put_old(group)
    version = group.next_version()
    begun = time.time()
    # Too late to go back from 45 seconds after this
    until = time.time_ns() + 165 * 10**9
    broken = ["a table is broken"]
    new = backend(version, problems=broken, held_until_ns=until)
    group.approve(new, version)
    group.fail("undo_stop", "vanish", grace=60)
    group.start(version, NEAR)
    wait_until(lambda: group.at("undo_stop"), "the stop")
    time.sleep(max(0.0, begun + 50 - time.time()))
    group.ask("wake")
    group.run("canister", "stop", NEAR)
    assert group.ended() == "failed" and "too late to restore" in group.note()
    assert sha(new) in group.runs(NEAR)


def test__an_approved_restore_can_be_called_off_until_it_begins(group: Group) -> None:
    put_old(group)
    put_old(group, FAR)
    version = group.next_version()
    new = backend(version)
    group.approve(new, version)
    group.start(version, FAR)
    assert group.ended() == "done"
    undone = group.newest()
    while_it_sends(group, version)
    wanted = group.settle(f"restore = {undone} : nat64")
    assert text(group.job(), "step") == "queued"
    assert group.ask("cancel", f"({wanted} : nat64)") == "()"
    assert group.state(wanted) == "cancelled"
    assert text(group.job(), "step") == "cancelled"
    assert group.ended(1) == "done" and sha(new) in group.runs(FAR)
    assert "the proposal is cancelled" in group.call(
        MANAGER, "cancel", f"({wanted} : nat64)"
    )


def test__an_operators_proposal_keeps_no_snapshot(group: Group) -> None:
    """Else an operator could fill a deployment up with them, unapproved"""
    put_old(group)
    group.change(keep=60, operators=principals([principal_of(USER_A)]))
    version = group.next_version()
    group.approve(backend(version), version)
    group.start(version, NEAR)
    assert group.ended() == "done"
    taken = group.snapshot()
    assert taken in group.snapshots(NEAR)
    restore = f"(variant {{ restore = {group.newest()} : nat64 }})"
    wanted = new_id(group.call(MANAGER, "propose", restore, USER_A))

    def gone() -> bool:
        group.ask("wake")
        return taken not in group.snapshots(NEAR)

    wait_until(gone, "the end of the snapshot", 180)
    assert group.state(wanted) == "open"
    # Too late, and that is no failure that pauses everything
    before = group.newest()
    group.agree(wanted)
    assert group.state(wanted) == "void" and group.newest() == before
    assert not group.paused()
    group.change(keep=3600, operators="vec {}")
