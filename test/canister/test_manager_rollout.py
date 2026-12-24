"""How an approved release goes from group to group, on a local network of its
own (manager_group.py).

The two tests that add a deployment again are last: it then comes after the others.

$ make build-manager-test
$ pytest --network=local --identity=$TEST_IDENTITY test/canister/test_manager_rollout.py
"""

# pylint: disable=missing-function-docstring, redefined-outer-name
# pylint: disable=unused-import, unused-argument

import time
from typing import Iterator

import pytest

from .manager_group import (
    FAR,
    MAILS,
    MANAGER,
    NEAR,
    Group,
    backend,
    going_on,
    group,
    put_old,
    sha,
)
from .support import text, wait_until

ALL = (NEAR, FAR, MAILS)


@pytest.fixture(autouse=True)
def alone(group: Group, going_on: None) -> Iterator[None]:
    """No release goes out by itself while a test prepares, nor after it"""
    group.groups()
    yield
    group.fail("", "")
    group.groups()


def waits(group: Group) -> bool:
    return "waits_since_ns = opt" in group.ask("status")


def refused(group: Group, version: str, checked: int) -> str:
    argument = f'("{group.hashes[version]}", {checked} : nat64)'
    return group.call(MANAGER, "confirm_check", argument)


def test__a_release_waits_for_a_check_of_each_group(group: Group) -> None:
    olds = {canister: put_old(group, canister) for canister in ALL}
    group.groups([NEAR], [FAR])
    version = group.next_version()
    new = backend(version)
    before = group.newest()
    group.approve(new, version)

    # Group 1 gets it by itself, and nobody else
    group.began(before + 1)
    assert group.ended() == "done" and sha(new) in group.runs(NEAR)
    assert waits(group)
    group.nothing_begins()
    # Also when the manager itself is upgraded
    group.upgrade_manager()
    group.nothing_begins()
    assert sha(olds[FAR]) in group.runs(FAR)
    assert "not the release that goes out" in refused(group, "9.9.9", 1)
    assert "no check of this group" in refused(group, version, 2)
    early = group.call(MANAGER, "try_again", f'(principal "{group.ids[FAR]}")')
    assert "not sent to it yet" in early
    group.confirm(version, 1)

    group.began(before + 2)
    assert group.ended() == "done" and sha(new) in group.runs(FAR)
    # A second click for group 1 is none for group 2
    assert "no check of this group" in refused(group, version, 1)
    group.nothing_begins()
    assert waits(group) and sha(olds[MAILS]) in group.runs(MAILS)
    # Nor does it go on while people paused it
    group.ask("pause", '("a holiday")')
    assert "upgrades are paused" in refused(group, version, 2)
    group.settle("resume")
    group.confirm(version, 2)
    group.began(before + 3)
    assert group.ended() == "done" and sha(new) in group.runs(MAILS)
    assert "no check of this group" in refused(group, version, 3)
    assert not waits(group)


def test__it_also_stops_at_empty_groups(group: Group) -> None:
    for canister in ALL:
        put_old(group, canister)
    version = group.next_version()
    before = group.newest()
    group.approve(backend(version), version)
    for empty in (1, 2):
        wait_until(lambda: waits(group), "the check")
        assert group.group_reached() == empty
        group.nothing_begins()
        group.confirm(version, empty)
    group.began(before + 3)
    for back in range(3):
        assert group.ended(back) == "done"


def test__a_newer_release_takes_the_place_of_the_one_before(group: Group) -> None:
    put_old(group)
    old = put_old(group, FAR)
    group.groups([NEAR], [FAR])
    first, second = group.next_version(), group.next_version()
    before = group.newest()
    group.approve(backend(first), first)
    group.began(before + 1)
    assert group.ended() == "done"
    new = backend(second)
    group.approve(new, second)
    # A late click for the first one lets nothing go on
    assert "not the release that goes out" in refused(group, first, 1)
    group.began(before + 2)
    assert group.ended() == "done" and sha(new) in group.runs(NEAR)
    assert group.group_reached() == 1 and sha(old) in group.runs(FAR)
    # One that is approved after a newer one goes nowhere
    group.approve(backend("1.0.0"), "1.0.0")
    assert f'version = opt "{second}"' in group.ask("status")
    assert "release 1.0.0 goes to no deployment" in group.events()


def test__a_failure_is_only_repeated_when_asked(group: Group) -> None:
    for canister in (NEAR, FAR):
        put_old(group, canister)
    group.groups([NEAR, FAR])
    version = group.next_version()
    new = backend(version)
    group.fail(f"install {group.ids[NEAR]}", "refuse")
    before = group.newest()
    group.approve(new, version)
    group.began(before + 1)
    assert group.ended() == "failed" and group.paused()
    group.nothing_begins()
    group.settle("resume")
    group.began(before + 2)
    assert group.ended() == "done" and sha(new) in group.runs(FAR)
    group.nothing_begins()
    # Without it, the group is not done
    assert not waits(group)
    assert "does not have the release yet" in refused(group, version, 1)
    group.try_again(NEAR)
    assert group.ended() == "done" and sha(new) in group.runs(NEAR)
    again = group.call(MANAGER, "try_again", f'(principal "{group.ids[NEAR]}")')
    assert "has the release already" in again
    assert waits(group)


def test__trying_again_checks_what_runs_there(group: Group) -> None:
    put_old(group)
    group.groups([NEAR])
    version = group.next_version()
    # Mail came in before the check, so it stays though it is broken
    new = backend(version, held_until_ns=None, problems=["a table is broken"])
    before = group.newest()
    group.approve(new, version)
    group.began(before + 1)
    assert group.ended() == "failed" and sha(new) in group.runs(NEAR)
    taken = text(group.job(), "snapshot")
    group.settle("resume")
    group.try_again(NEAR)
    assert group.ended() == "failed" and "a table is broken" in group.note()
    assert group.paused() and not waits(group)
    assert taken in group.snapshots(NEAR)
    # Nor is it well because the same wasm is approved once more
    group.withdraw()
    group.settle("resume")
    before = group.newest()
    group.approve(new, version)
    group.began(before + 1)
    assert group.ended() == "failed" and "a table is broken" in group.note()


def test__a_corrected_release_can_have_the_same_version(group: Group) -> None:
    put_old(group)
    group.groups([NEAR])
    version = group.next_version()
    before = group.newest()
    withdrawn = backend(version)
    group.approve(withdrawn, version)
    group.began(before + 1)
    group.went("done")
    group.withdraw()
    corrected = backend(version)  # another end of the hold: another wasm
    group.approve(corrected, version)
    group.began(before + 2)
    group.went("done")
    assert sha(corrected) in group.runs(NEAR) and waits(group)
    # A late click for the one that was withdrawn
    late = f'("{sha(withdrawn)}", 1 : nat64)'
    said = group.call(MANAGER, "confirm_check", late)
    assert "not the release that goes out" in said and group.group_reached() == 1


def again_in_the_queue(group: Group) -> str:
    """Group 1 is NEAR, where the install failed, and FAR, whose last look is
    an hour away. NEAR's second try waits for that."""
    group.groups([NEAR, FAR])
    group.change(look_again=3600)
    version = group.next_version()
    group.fail(f"install {group.ids[NEAR]}", "refuse")
    before = group.newest()
    group.approve(backend(version), version)
    group.began(before + 1)
    group.went("failed")
    group.settle("resume")
    group.began(before + 2)
    wait_until(lambda: group.at("watch"), "the watch of the other one")
    group.try_again(NEAR)
    group.nothing_begins()
    assert text(group.job(), "step") == "queued"
    return version


def test__a_restore_ends_the_upgrade_in_the_queue(group: Group) -> None:
    old = put_old(group)
    put_old(group, FAR)
    group.groups([NEAR])
    version = group.next_version()
    before = group.newest()
    group.approve(backend(version, held_until_ns=None), version)
    group.began(before + 1)
    group.went("failed")
    undone = group.newest()
    group.settle("resume")
    again_in_the_queue(group)
    group.settle(f"restore = {undone} : nat64")
    group.went("restored")
    assert text(group.job(1), "step") == "cancelled"
    group.change(look_again=1)
    group.settle("resume")
    group.nothing_begins()
    assert sha(old) in group.runs(NEAR)
    group.settle(f"restore = {undone + 2} : nat64")  # FAR's look is far away
    group.went("restored")


def test__an_upgrade_in_the_queue_obeys_the_new_groups(group: Group) -> None:
    old = put_old(group)
    put_old(group, FAR)
    put_old(group, MAILS)
    version = again_in_the_queue(group)
    waiting = group.newest()
    group.groups([FAR])
    group.settle(f"restore = {waiting - 1} : nat64")  # ends FAR's watch
    group.went("restored")
    group.change(look_again=1)
    group.settle("resume")
    # NEAR is in group 3 now, which the release has not reached
    group.went("skipped", 1)
    assert "not reached its group" in group.note(1) and sha(old) in group.runs(NEAR)
    group.try_again(FAR)
    group.went("done")
    before = group.newest()
    group.confirm(version, 1)
    group.nothing_begins()
    group.confirm(version, 2)
    # MAILS is in group 3 as well
    group.began(before + 2)
    for back in range(2):
        group.went("done", back)
    assert sha(old) not in group.runs(NEAR)


def test__one_that_is_back_is_in_hand_again(group: Group) -> None:
    put_old(group)
    group.groups([NEAR])
    version = group.next_version()
    group.fail("undo_load", " ".join(["refuse"] * 100), grace=5)
    before = group.newest()
    broken = ["a table is broken"]
    group.approve(backend(version, problems=broken), version)
    group.began(before + 1)
    refused_once = f"{group.ids[NEAR]}: undo_load: "
    wait_until(lambda: refused_once in group.events(), "the refusal")
    group.fail("status", " ".join(["vanish"] * 500), grace=5)

    def aside() -> bool:
        group.ask("wake")
        return "aside = true" in group.job()

    wait_until(aside, "that it is set aside")
    group.fail("status", "", grace=5)
    # It is in the middle of a restore, which goes before all others
    wait_until(lambda: not aside(), "that it is in hand")
    assert "ended_ns = null" in group.job()
    assert "idle = false" in group.ask("status")
    group.fail("", "")
    assert group.ended() == "restored"


def test__a_restore_that_changed_nothing_takes_nothing_away(group: Group) -> None:
    put_old(group)
    group.groups([NEAR])
    version = group.next_version()
    before = group.newest()
    group.approve(backend(version), version)
    group.began(before + 1)
    assert group.ended() == "done" and waits(group)
    taken = text(group.job(), "snapshot")
    group.run("canister", "snapshot", "delete", NEAR, taken)
    group.settle(f"restore = {group.newest()} : nat64")
    assert group.ended() == "failed" and "snapshot is gone" in group.note()
    assert waits(group)


def test__the_last_group_does_not_wait_for_the_last_looks(group: Group) -> None:
    for canister in ALL:
        put_old(group, canister)
    group.change(look_again=120)
    version = group.next_version()
    group.approve(backend(version), version)
    before = group.newest()
    group.confirm(version, 1)
    group.confirm(version, 2)
    group.began(before + 3)
    assert text(group.job(1), "step") == text(group.job(2), "step") == "watch"
    group.change(look_again=1)
    for back in range(3):
        assert group.ended(back) == "done"


def test__one_without_cycles_is_caught_up_with_later(group: Group) -> None:
    old = put_old(group, FAR)
    put_old(group)
    group.set_reserve(FAR, 30)
    group.set_reserve(NEAR, 90)
    memory = ("canister", "settings", "update")
    # 21 T of cycles for memory at 27 G a day for each GiB: enough for 39 days
    # here, and for 110 there. Both need 60, and 90 would need 180.
    group.run(*memory, FAR, "--memory-allocation", "20gib", "-f")
    group.run(*memory, NEAR, "--memory-allocation", "7gib", "-f")
    group.groups([NEAR, FAR])
    version = group.next_version()
    new = backend(version)
    before = group.newest()
    try:
        group.approve(new, version)
        group.began(before + 2)
        assert group.ended(1) == "done" and sha(new) in group.runs(NEAR)
        assert group.ended() == "skipped"
        assert "too few cycles" in group.note()
        # That is no failure
        assert not group.paused() and sha(old) in group.runs(FAR)
        assert group.snapshots(FAR) == [] and not waits(group)
        group.nothing_begins()  # the next look is tomorrow
    finally:
        for canister in (NEAR, FAR):
            group.run(*memory, canister, "--memory-allocation", "0", "-f")
    group.try_again(FAR)
    assert group.ended() == "done" and sha(new) in group.runs(FAR)
    assert waits(group)


def test__one_that_does_not_start_is_set_aside(group: Group) -> None:
    put_old(group)
    put_old(group, FAR)
    group.groups([NEAR, FAR])
    version = group.next_version()
    new = backend(version)
    # It is set aside after 5 seconds here
    group.fail(f"start {group.ids[NEAR]}", " ".join(["refuse"] * 500), grace=5)
    before = group.newest()
    group.approve(new, version)
    group.began(before + 1)

    def aside() -> bool:
        group.ask("wake")
        return "aside = true" in group.job()

    wait_until(aside, "that it is set aside")
    assert group.paused()
    group.nothing_begins()
    # The others go on once people say so
    group.settle("resume")
    group.began(before + 2)
    assert group.ended() == "done" and sha(new) in group.runs(FAR)
    assert "ended_ns = null" in group.job(1) and not waits(group)
    assert "idle = true" in group.ask("status")
    # Nor when its status cannot be had for a moment
    group.fail(f"status {group.ids[NEAR]}", "vanish", grace=5)
    for _ in range(10):
        group.ask("wake")
        time.sleep(3)
    assert "idle = true" in group.ask("status") and not group.paused()
    # The manager still tries that one
    group.fail("", "", grace=5)
    assert group.ended(1) == "done" and sha(new) in group.runs(NEAR)
    assert "aside = false" in group.job(1) and not group.paused()
    assert waits(group)


def test__one_that_lost_its_program_is_left_alone(group: Group) -> None:
    put_old(group)
    put_old(group, FAR)
    group.groups([NEAR, FAR])
    version = group.next_version()
    new = backend(version)
    # As the IC does when the cycles are gone
    group.run("canister", "uninstall", NEAR)
    before = group.newest()
    group.approve(new, version)
    group.began(before + 2)
    assert group.ended(1) == "skipped" and "no program" in group.note(1)
    assert group.ended() == "done" and sha(new) in group.runs(FAR)
    assert group.ended_at(NEAR)
    # The others do not wait for it, and it gets nothing any more
    assert not group.paused() and waits(group)
    again = group.call(MANAGER, "try_again", f'(principal "{group.ids[NEAR]}")')
    assert "not one of the deployments" in again
    # Added again, it begins anew
    group.groups()
    put_old(group)
    group.settle(f'add_deployment = principal "{group.ids[NEAR]}"')
    assert not group.ended_at(NEAR)
    group.groups([NEAR, FAR])
    version = group.next_version()
    before = group.newest()
    group.approve(backend(version), version)
    group.began(before + 2)
    assert group.ended() == "done" and group.ended(1) == "done"


def test__one_that_is_added_again_is_still_checked(group: Group) -> None:
    put_old(group)
    group.groups([NEAR])
    version = group.next_version()
    new = backend(version, held_until_ns=None, problems=["a table is broken"])
    before = group.newest()
    group.approve(new, version)
    group.began(before + 1)
    assert group.ended() == "failed"
    group.settle("resume")
    controllers = ("canister", "settings", "update", NEAR)
    group.run(*controllers, "--remove-controller", group.ids[MANAGER], "-f")
    group.fail("", "", grace=5)
    group.try_again(NEAR)
    assert group.ended() == "failed" and group.ended_at(NEAR)
    group.run(*controllers, "--add-controller", group.ids[MANAGER], "-f")
    group.settle(f'add_deployment = principal "{group.ids[NEAR]}"')
    group.settle("resume")
    group.began(before + 3)
    assert group.ended() == "failed" and "a table is broken" in group.note()
    assert not waits(group)
