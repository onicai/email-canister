"""How an approved release goes from group to group, on a local network of its
own (manager_group.py).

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


def nothing_begins(group: Group) -> None:
    before = group.newest()
    group.ask("wake")
    time.sleep(3)
    group.ask("wake")
    time.sleep(2)
    assert group.newest() == before


def refused(group: Group, version: str, checked: int) -> str:
    return group.call(MANAGER, "confirm_check", f'("{version}", {checked} : nat64)')


def deployment(group: Group, canister: str) -> str:
    """What the manager tells of it"""
    listed = group.ask("deployments").split("record {")
    [found] = [told for told in listed if group.ids[canister] in told]
    return found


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
    nothing_begins(group)
    # Also when the manager itself is upgraded
    group.upgrade_manager()
    nothing_begins(group)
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
    nothing_begins(group)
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
    group.groups()
    version = group.next_version()
    before = group.newest()
    group.approve(backend(version), version)
    for empty in (1, 2):
        wait_until(lambda: waits(group), "the check")
        assert group.group_reached() == empty
        nothing_begins(group)
        group.confirm(version, empty)
    group.began(before + 1)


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
    nothing_begins(group)
    group.settle("resume")
    group.began(before + 2)
    assert group.ended() == "done" and sha(new) in group.runs(FAR)
    nothing_begins(group)
    # Without it, the group is not done
    assert not waits(group)
    assert "does not have the release yet" in refused(group, version, 1)
    group.try_again(NEAR)
    assert group.ended() == "done" and sha(new) in group.runs(NEAR)
    again = group.call(MANAGER, "try_again", f'(principal "{group.ids[NEAR]}")')
    assert "has the release already" in again
    assert waits(group)


def test__the_last_group_does_not_wait_for_the_last_looks(group: Group) -> None:
    for canister in ALL:
        put_old(group, canister)
    group.groups()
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
    # 20 T of cycles for memory at 11 G a day for each GiB: enough for 45 days
    # here, and for about 100 there. Both need 60, and 90 would need 180.
    group.run(*memory, FAR, "--memory-allocation", "40gib", "-f")
    group.run(*memory, NEAR, "--memory-allocation", "18gib", "-f")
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
        nothing_begins(group)  # the next look is tomorrow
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
    nothing_begins(group)
    # The others go on once people say so
    group.settle("resume")
    group.began(before + 2)
    assert group.ended() == "done" and sha(new) in group.runs(FAR)
    assert "ended_ns = null" in group.job(1) and not waits(group)
    assert "idle = true" in group.ask("status")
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
    assert "ended_ns = opt" in deployment(group, NEAR)
    # The others do not wait for it, and it gets nothing any more
    assert not group.paused() and waits(group)
    again = group.call(MANAGER, "try_again", f'(principal "{group.ids[NEAR]}")')
    assert "not one of the deployments" in again
    # Handed back and added, it begins anew
    group.settle(
        f'hand_back = record {{ canister = principal "{group.ids[NEAR]}"; '
        f'controllers = vec {{ principal "{group.me}" }} }}'
    )
    assert group.ended() == "done"
    group.run(
        *("canister", "settings", "update", NEAR),
        *("--add-controller", group.ids[MANAGER], "-f"),
    )
    group.groups()
    put_old(group)
    group.settle(f'add_deployment = principal "{group.ids[NEAR]}"')
    assert "ended_ns = null" in deployment(group, NEAR)
