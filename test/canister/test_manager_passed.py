"""The two rules of how a release goes out, after every change that a deployment
can go through, on a local network of its own (manager_group.py):

- No release reaches a group before it passed at every deployment of the group
  before, and people confirmed that.
- Nothing counts as passed without a check of the program that runs there, made
  after the last install or restore.

$ make build-manager-test
$ pytest --network=local --identity=$TEST_IDENTITY test/canister/test_manager_passed.py
"""

# pylint: disable=missing-function-docstring, redefined-outer-name, unused-import

import re

from .manager_group import (
    FAR,
    MANAGER,
    NEAR,
    Group,
    backend,
    going_on,
    group,
    put_old,
    sha,
)
from .support import wait_until


def passed(group: Group, canister: str) -> str:
    """The wasm that the manager says passed there"""
    listed = group.ask("deployments").split("record {")
    [told] = [each for each in listed if group.ids[canister] in each]
    found = re.search(r'passed = opt "(\w+)"', told)
    return found.group(1) if found else ""


class Rules:
    """The release at NEAR, which is group 1. FAR is group 2, and must not get
    anything as long as nobody confirms the check of group 1."""

    def __init__(self, group: Group) -> None:
        self.group = group
        put_old(group)
        self.far = put_old(group, FAR)
        group.groups([NEAR], [FAR])
        self.version, self.wasm = "", b""

    def goes_out(self, wasm: bytes, version: str) -> None:
        """Approves it, and waits until its job at NEAR begins"""
        self.version, self.wasm = version, wasm
        before = self.group.newest()
        self.group.approve(wasm, version)
        self.group.began(before + 1)

    def confirm(self) -> str:
        argument = f'("{sha(self.wasm)}", 1 : nat64)'
        return self.group.call(MANAGER, "confirm_check", argument)

    def hold(self, after: str, well: bool) -> None:
        """Checks both rules. Only a release that is well can be confirmed, and
        that is not done here: it would send it on."""
        group = self.group
        told = passed(group, NEAR)
        assert (told == sha(self.wasm)) == well, f"{after}: {told}"
        assert ("waits_since_ns = opt" in group.ask("status")) == well, after
        if not well:
            if group.paused():
                assert "upgrades are paused" in self.confirm(), after
                group.settle("resume")
            assert "does not have the release yet" in self.confirm(), after
        assert group.group_reached() == 1, after
        assert sha(self.far) in group.runs(FAR), after


def test__nothing_passes_without_its_own_check(group: Group) -> None:
    rules = Rules(group)
    controllers = ("canister", "settings", "update", NEAR)

    # A release that is broken, and stays as mail came in
    version = group.next_version()
    broken = backend(version, held_until_ns=None, problems=["a table is broken"])
    rules.goes_out(broken, version)
    group.went("failed")
    assert sha(broken) in group.runs(NEAR)
    rules.hold("a failed check", False)
    group.try_again(NEAR)
    group.went("failed")
    rules.hold("another try", False)
    group.upgrade_manager()
    rules.hold("an upgrade of the manager", False)
    group.withdraw()
    rules.goes_out(broken, version)
    group.went("failed")
    rules.hold("the same wasm approved again", False)

    # Out of the manager's hands, and added again
    group.run(*controllers, "--remove-controller", group.ids[MANAGER], "-f")
    group.fail("", "", grace=5)
    group.try_again(NEAR)
    group.went("failed")
    assert group.ended_at(NEAR)
    group.run(*controllers, "--add-controller", group.ids[MANAGER], "-f")
    before = group.newest()
    group.settle(f'add_deployment = principal "{group.ids[NEAR]}"')
    group.settle("resume")
    group.began(before + 1)
    group.went("failed")
    rules.hold("added again", False)
    group.fail("", "")

    # A corrected one with the same number
    group.withdraw()
    good = backend(version)
    rules.goes_out(good, version)
    group.went("done")
    rules.hold("a good release", True)
    upgrade = group.newest()
    group.upgrade_manager()
    rules.hold("an upgrade of the manager, once well", True)

    # Undone, sent again, withdrawn and approved again
    group.settle(f"restore = {upgrade} : nat64")
    group.went("restored")
    assert sha(good) not in group.runs(NEAR)
    rules.hold("a restore", False)
    group.try_again(NEAR)
    group.went("done")
    rules.hold("another try after the restore", True)
    group.withdraw()
    assert "not the release that goes out" in rules.confirm()
    rules.goes_out(good, version)
    group.went("done")
    rules.hold("a good wasm approved again", True)

    # Approved again while it is stopped: the pass of before is no answer
    group.withdraw()
    group.run("canister", "stop", NEAR)
    rules.goes_out(good, version)
    group.went("failed")
    rules.hold("one that is stopped", False)
    group.run("canister", "start", NEAR)
    group.try_again(NEAR)
    group.went("done")
    rules.hold("once it runs again", True)

    # Its databases are only looked at once all mailboxes are converted
    group.withdraw()
    version = group.next_version()
    slow = backend(version, held_until_ns=None, waiting=3)
    rules.goes_out(slow, version)
    group.went("failed")
    rules.hold("mailboxes that wait", False)
    group.fail("", "", grace=5)
    group.try_again(NEAR)
    group.went("failed")
    assert "still wait for their conversion" in group.note()
    rules.hold("mailboxes that wait for ever", False)
    group.withdraw()

    # Set aside, and back
    older, version = group.next_version(), group.next_version()
    group.fail(f"start {group.ids[NEAR]}", " ".join(["refuse"] * 500), grace=5)
    newest = backend(version)
    rules.goes_out(newest, version)

    def aside() -> bool:
        group.ask("wake")
        return "aside = true" in group.job()

    wait_until(aside, "that it is set aside")
    rules.hold("set aside", False)
    group.fail("", "")
    group.went("done")
    rules.hold("no longer aside", True)

    # An older release than the one that runs there
    group.withdraw()
    rules.goes_out(backend(older), older)
    group.went("cancelled")
    assert sha(newest) in group.runs(NEAR)
    rules.hold("an older release", False)

    # Only now it goes on
    group.withdraw()
    rules.goes_out(newest, version)
    group.went("done")
    rules.hold("the end", True)
    before = group.newest()
    group.confirm(version, 1)
    group.began(before + 1)
    group.went("done")
    assert sha(newest) in group.runs(FAR)
    assert passed(group, FAR) == sha(newest)
