"""The manager's upgrades, on a local network of its own (manager_group.py).

Small wasms made here stand for the releases, good and bad ones, so that every
step can fail; the last test upgrades real mail backends. What goes back to a
snapshot is in test_manager_restores.py.

$ make build-test build-manager-test build-relay-stub
$ pytest --network=local --identity=$TEST_IDENTITY test/canister/test_manager_upgrades.py

Needs the gh CLI, signed in or with GH_TOKEN, for a past release's wasm.
"""

# pylint: disable=missing-function-docstring, redefined-outer-name, unused-import

import re
import subprocess
import time
from pathlib import Path

import pytest

from . import support
from .fake_backend import module
from .manager_group import (
    as_long,
    as_version,
    FAR,
    MAILS,
    MANAGER,
    NEAR,
    SLEEPER,
    WEBMAIL,
    Group,
    backend,
    controllers,
    going_on,
    group,
    put_old,
    sha,
    while_it_checks,
    while_it_sends,
)
from .support import (
    DOMAIN,
    ROOT,
    add_mailbox,
    deliver,
    fake_principal,
    mail,
    number,
    text,
    wait_until,
    wait_until_drained,
)
from .test_manager import new_id
from .test_release_upgrade import LAST_RELEASE, download

DAY = 86_400


def test__a_group_is_upgraded_on_both_subnets(group: Group) -> None:
    old = {canister: put_old(group, canister) for canister in (NEAR, FAR)}
    version = group.next_version()
    new = backend(version)
    group.approve(new, version)
    before = group.newest()
    group.start(version, NEAR, FAR)
    group.began(before + 2)
    assert group.ended() == "done" and group.ended(1) == "done"
    for canister in (NEAR, FAR):
        assert sha(new) in group.runs(canister)
        assert sha(old[canister]) not in group.runs(canister)
        assert len(group.snapshots(canister)) == 1
    log = group.events()
    # One after the other, and each step written down
    order = [log.index(f"upgrade of {group.ids[c]}: look") for c in (NEAR, FAR)]
    assert order == sorted(order, reverse=True)  # newest first
    done = log.index(f"upgrade of {group.ids[NEAR]}, its webmail: done")
    assert order[1] < done < order[0]
    assert "idle = true" in group.ask("status") and not group.paused()


@pytest.mark.parametrize(
    "step, how, ends",
    [
        # Nothing was touched yet: it tries again
        ("look", "refuse", "done"),
        ("reserve", "refuse", "done"),
        ("reserve", "lose", "done"),
        ("reserve", "trap", "done"),
        ("send", "refuse", "done"),
        ("send", "lose", "done"),
        ("send", "trap", "done"),
        # The IC refused it, or it did not happen: the old version starts again
        ("stop", "refuse", "failed"),
        ("stop", "vanish", "failed"),
        ("snapshot", "refuse", "failed"),
        ("snapshot", "vanish", "failed"),
        ("install", "refuse", "failed"),
        ("install", "vanish", "failed"),
        # It happened, whatever became of the answer
        ("stop", "lose", "done"),
        ("snapshot", "lose", "done"),
        ("install", "lose", "done"),
        ("start", "lose", "done"),
        # The manager is upgraded between the call and its answer
        ("stop", "trap", "done"),
        ("snapshot", "trap", "done"),
        ("install", "trap", "done"),
        ("start", "trap", "done"),
        # It is started until it runs
        ("start", "refuse", "done"),
        ("start", "vanish", "done"),
    ],
)
def test__a_step_that_fails(group: Group, step: str, how: str, ends: str) -> None:
    old = put_old(group)
    version = group.next_version()
    new = backend(version)
    group.approve(new, version)
    if step == "reserve":
        group.set_reserve(NEAR, 90)
    # What it waits before it decides that a command did not happen
    group.fail(step, how, grace=5)
    group.start(version, NEAR)
    if how == "trap":
        # The run that trapped blocks the next one: only the upgrade ends that
        wait_until(lambda: text(group.job(), "step") == step, step)
        time.sleep(3)
        assert text(group.job(), "step") == step
        group.upgrade_manager()
    assert group.ended() == ends, group.job()
    status = group.runs(NEAR)
    if ends == "done":
        assert sha(new) in status and not group.paused()
        assert len(group.snapshots(NEAR)) >= 1
        assert group.reserve(NEAR) == 30 * DAY
    else:
        assert sha(old) in status and group.paused()
        assert f"{step}: " in group.note()
        # The queue waits for people
        refused = f'(principal "{group.ids[NEAR]}")'
        assert "upgrades are paused" in group.call(MANAGER, "try_again", refused)


def test__a_deployment_without_room_for_a_snapshot_is_not_touched(
    group: Group,
) -> None:
    old = put_old(group)
    group.run("canister", "stop", NEAR)
    for _ in range(10):
        group.run("canister", "snapshot", "create", NEAR)
    group.run("canister", "start", NEAR)
    version = group.next_version()
    group.approve(backend(version), version)
    group.start(version, NEAR)
    assert group.ended() == "failed" and "no room for a snapshot" in group.note()
    assert sha(old) in group.runs(NEAR) and len(group.snapshots(NEAR)) == 10


def test__the_managers_own_old_snapshots_leave_room(group: Group) -> None:
    put_old(group)
    # The snapshot of an upgrade that failed goes with that of the next one
    for answer in ({"held_until_ns": None}, {}, {}):
        version = group.next_version()
        group.approve(backend(version, **answer), version)
        group.start(version, NEAR)
        assert group.ended() == ("failed" if answer else "done"), group.note()
        if answer:
            group.settle("resume")
            continue
        if len(group.snapshots(NEAR)) == 2:
            gone = group.snapshot(back=1)
            assert gone in group.snapshots(NEAR)
            group.run("canister", "snapshot", "delete", NEAR, gone)
        group.run("canister", "stop", NEAR)
        for _ in range(10 - len(group.snapshots(NEAR))):
            group.run("canister", "snapshot", "create", NEAR)
        group.run("canister", "start", NEAR)
        assert len(group.snapshots(NEAR)) == 10


def test__a_start_without_an_answer_is_soon_repeated(group: Group) -> None:
    put_old(group)
    version = group.next_version()
    group.approve(backend(version), version)
    # As long as in use: a stop would wait for ten minutes
    group.fail("start", "vanish", grace=600)
    group.start(version, NEAR)
    assert group.ended() == "done" and not group.paused()


def test__slow_calls_do_not_stop_a_step_from_ending(group: Group) -> None:
    put_old(group)
    version = group.next_version()
    group.approve(backend(version), version)
    group.fail("look", " ".join(["late"] * 1000))
    group.start(version, NEAR)
    # Starting over each time takes minutes
    assert group.ended(seconds=60) == "done"


def test__somebody_elses_snapshot_is_not_taken_over(group: Group) -> None:
    old = put_old(group)
    version = group.next_version()
    group.approve(backend(version), version)
    group.fail("snapshot", "deny")
    group.start(version, NEAR)
    assert group.ended() == "failed" and "snapshot: " in group.note()
    assert sha(old) in group.runs(NEAR)
    assert group.snapshot() == ""


def test__a_deployment_whose_snapshots_cannot_be_listed_goes_on(group: Group) -> None:
    old = put_old(group)
    version = group.next_version()
    group.approve(backend(version), version)
    group.fail("list", " ".join(["refuse"] * 5), grace=5)
    group.start(version, NEAR)
    assert group.ended() == "failed" and "its snapshots: " in group.note()
    assert sha(old) in group.runs(NEAR) and group.paused()


def test__a_wasm_that_somebody_else_installed_stays(group: Group) -> None:
    put_old(group)
    version = group.next_version()
    group.approve(backend(version), version)
    while_it_sends(group, version)
    theirs = module(f"theirs before {version}", {})
    group.install(NEAR, theirs)
    assert group.ended() == "failed"
    assert "installed another wasm" in group.note()
    assert sha(theirs) in group.runs(NEAR) and group.snapshots(NEAR) == []


@pytest.mark.parametrize("what", ["started", "withdrawn"])
def test__nothing_is_installed_once_that_changed(group: Group, what: str) -> None:
    old = put_old(group)
    version = group.next_version()
    group.approve(backend(version), version)
    group.fail("snapshot", "trap", run=30)
    group.start(version, NEAR)
    wait_until(lambda: group.snapshots(NEAR) != [], "the snapshot")
    if what == "started":
        group.run("canister", "start", NEAR)
    else:
        group.withdraw()
    group.fail("", "")
    # Withdrawing is no failure
    ends, why = {
        "started": ("failed", "somebody else started it"),
        "withdrawn": ("cancelled", "the release was withdrawn"),
    }[what]
    assert group.ended() == ends and why in group.note()
    assert group.paused() == (what == "started")
    assert sha(old) in group.runs(NEAR)


def test__a_release_withdrawn_while_it_is_sent_stops_nothing(group: Group) -> None:
    old = put_old(group)
    version = group.next_version()
    group.approve(backend(version), version)
    while_it_sends(group, version)
    group.withdraw()
    assert group.ended() == "cancelled" and not group.paused()
    assert sha(old) in group.runs(NEAR) and group.snapshots(NEAR) == []


@pytest.mark.parametrize("status", ["controllers", "public"])
def test__a_deployment_taken_from_the_manager_does_not_block_it(
    group: Group, status: str
) -> None:
    put_old(group)
    put_old(group, FAR)
    version = group.next_version()
    group.approve(backend(version, waiting=3), version)
    while_it_checks(group, version)
    group.fail("", "", grace=5)
    controllers = ("canister", "settings", "update", NEAR)
    group.run(*controllers, "--status-visibility", status, "-f")
    group.run(*controllers, "--remove-controller", group.ids[MANAGER], "-f")
    try:
        assert group.ended() == "failed" and "its status: " in group.note()
        assert group.ended_at(NEAR)
        # The next one goes on once people say so
        group.settle("resume")
        group.start(version, FAR)
        wait_until(lambda: text(group.job(), "step") == "check", "the next one")
        time.sleep(5)  # it answers once, so the manager knows of the hold
        group.run("canister", "stop", FAR)  # it then gives no answer any more
        group.went("restored")
        group.run("canister", "start", FAR)
    finally:
        group.run(*controllers, "--status-visibility", "controllers", "-f")
        group.run(*controllers, "--add-controller", group.ids[MANAGER], "-f")
    group.settle(group.deployment(NEAR))
    assert not group.ended_at(NEAR)


def test__a_check_outlasts_a_busy_ic(group: Group) -> None:
    put_old(group)
    version = group.next_version()
    group.approve(backend(version), version)
    group.fail("health", " ".join(["vanish"] * 7), grace=5)
    group.start(version, NEAR)
    assert group.ended() == "done" and not group.paused()


def test__a_last_look_counts_only_answers_that_stay_away(group: Group) -> None:
    put_old(group)
    version = group.next_version()
    group.approve(backend(version), version)
    # It has its answer each time, and traps after that
    group.fail("watch", "trap", run=1)
    group.start(version, NEAR)
    wait_until(lambda: group.at("watch"), "the watch")
    for _ in range(8):
        group.ask("wake")
        time.sleep(3)
    group.fail("", "")
    assert group.ended() == "done" and not group.paused()


def test__a_run_that_trapped_is_taken_up_again(group: Group) -> None:
    put_old(group)
    version = group.next_version()
    new = backend(version)
    group.approve(new, version)
    group.fail("install", "trap", run=5)
    group.start(version, NEAR)
    wait_until(lambda: text(group.job(), "step") == "install", "the install")
    time.sleep(3)
    group.fail("", "")
    assert group.ended() == "done"
    assert sha(new) in group.runs(NEAR)


def test__a_timer_that_traps_does_not_stop_the_timers(group: Group) -> None:
    put_old(group)
    version = group.next_version()
    new = backend(version)
    group.approve(new, version)
    group.fail("timer", "trap")
    before = group.newest()
    group.start(version, NEAR, begins=False)
    time.sleep(10)
    assert group.newest() == before  # each run traps
    group.fail("", "")
    # Nothing sets a timer here: the one of each minute has to go on
    wait_until(lambda: group.newest() > before, "the upgrade", 240)
    wait_until(lambda: "ended_ns = opt" in group.job(), "its end", 240)
    assert text(group.job(), "step") == "done"
    assert sha(new) in group.runs(NEAR)


def test__a_release_that_refuses_the_upgrade_changes_nothing(group: Group) -> None:
    old = put_old(group)
    version = group.next_version()
    group.approve(module(version, {}, refuses_upgrades=True), version)
    group.start(version, NEAR, FAR)
    assert group.ended() == "failed"
    assert "install: " in group.note()
    assert sha(old) in group.runs(NEAR)
    # The next deployment is not touched
    last = group.newest()
    group.nothing_begins()
    assert group.newest() == last and group.paused()
    # Nor is it once the release is withdrawn
    group.withdraw()
    group.settle("resume")
    group.nothing_begins()
    assert group.newest() == last and not group.paused()


def test__only_a_known_older_release_is_upgraded(group: Group) -> None:
    put_old(group)
    version, later = group.next_version(), group.next_version()
    new, newer = backend(version), backend(later)
    # Known, though withdrawn
    group.approve(newer, later)
    group.withdraw()
    group.approve(new, version)

    def refused(why: str) -> None:
        assert group.ended() == "failed"
        assert why in group.note()
        group.settle("resume")

    unknown = module("unknown", {})
    group.install(NEAR, unknown)
    group.start(version, NEAR)
    refused("no approved release")
    assert sha(unknown) in group.runs(NEAR)
    group.install(NEAR, newer)
    group.try_again(NEAR)
    assert group.ended() == "cancelled" and "which is newer" in group.note()
    assert sha(newer) in group.runs(NEAR) and not group.paused()

    old = put_old(group)
    version = group.next_version()
    new = backend(version)
    group.approve(new, version)
    group.run("canister", "stop", NEAR)
    group.start(version, NEAR)
    refused("it is not running")
    group.run("canister", "start", NEAR)
    # Readable by everyone, a snapshot would give the mail away
    visible = ("canister", "settings", "update", NEAR, "--snapshot-visibility")
    if "unexpected argument" not in group.run(*visible, "public", "-f", ok=False):
        group.try_again(NEAR)
        refused("can read its snapshots")
        group.run(*visible, "controllers", "-f")
    assert sha(old) in group.runs(NEAR)
    group.install(NEAR, new)
    group.try_again(NEAR)
    assert group.ended() == "done"
    # Nobody sent this one
    version = group.next_version()
    new = backend(version)
    group.approve(new, version)
    group.install_all(NEAR, new, version)
    group.start(version, NEAR)
    assert group.ended() == "done" and not group.snapshot()
    # Nor does one that is too old for the check pause the others
    version = group.next_version()
    silent = module(version, {})
    group.approve(silent, version)
    group.install_all(NEAR, silent, version)
    group.fail("", "", grace=5)  # it asks ten times
    group.start(version, NEAR)
    assert group.ended() == "cancelled" and "gives no answer" in group.note()
    assert not group.paused()
    assert "waits_since_ns = null" in group.ask("status")


def test__an_upgrade_that_installed_nothing_leaves_nothing(group: Group) -> None:
    old = put_old(group)
    group.set_reserve(NEAR, 90)
    group.change(keep=1)
    version = group.next_version()
    group.approve(backend(version), version)
    group.fail("install", "refuse", grace=5)
    group.start(version, NEAR)
    group.went("failed")
    assert sha(old) in group.runs(NEAR)

    def tidy() -> bool:
        group.ask("wake")
        return not group.snapshots(NEAR) and group.reserve(NEAR) == 90 * DAY

    wait_until(tidy, "its own reserve, without the snapshot")
    group.change(keep=3600)


def test__a_deployment_that_does_not_stop_goes_on(group: Group) -> None:
    stub = (ROOT / "test/relay_stub/build/relay_stub.wasm").read_bytes()
    known = group.next_version()
    group.approve(stub, known)
    group.install(SLEEPER, stub)
    group.install(NEAR, stub)
    version = group.next_version()
    group.approve(backend(version), version)
    # A call it waits for keeps it from stopping
    with subprocess.Popen(
        ["icp", "canister", "call", NEAR, "stub_forward"]
        + [f'(principal "{group.ids[SLEEPER]}", "stub_sleep")']
        + ["--environment", "local", "--identity", group.identity],
        cwd=group.folder,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    ) as waiting:
        try:
            time.sleep(5)
            group.fail("", "", grace=5, run=5)
            group.start(version, NEAR)
            assert group.ended() == "failed"
            assert sha(stub) in group.runs(NEAR) and group.paused()
        finally:
            group.call(SLEEPER, "stub_wake")
            waiting.kill()


def test__a_snapshot_is_deleted_once_its_time_is_over(group: Group) -> None:
    put_old(group)
    before = set(group.snapshots(NEAR))
    group.set_reserve(NEAR, 90)
    group.change(keep=20)
    version = group.next_version()
    group.approve(backend(version), version)
    group.start(version, NEAR)
    assert group.ended() == "done"
    [taken] = set(group.snapshots(NEAR)) - before
    assert group.snapshot() == taken
    # A snapshot counts double at the reserve of a deployment
    assert group.reserve(NEAR) == 30 * DAY
    assert "lowered_from_seconds = opt (7_776_000" in group.ask("deployments")
    # It is put back in the end, whatever the first tries come to
    group.fail("raise", "refuse deny", grace=5)

    def gone() -> bool:
        group.ask("wake")
        return taken not in group.snapshots(NEAR)

    wait_until(gone, "the deletion")
    wait_until(lambda: group.snapshot() == "", "its record")
    refused = f"(variant {{ restore = {group.newest()} : nat64 }})"
    assert "has no snapshot" in group.call(MANAGER, "propose", refused)
    group.change(keep=3600)

    def raised() -> bool:
        group.ask("wake")
        return "lowered_from_seconds = opt" not in group.ask("deployments")

    wait_until(raised, "the reserve")
    assert group.reserve(NEAR) == 90 * DAY


def test__the_snapshot_before_makes_room_for_the_next(group: Group) -> None:
    put_old(group)
    taken = []
    for _ in range(2):
        version = group.next_version()
        group.approve(backend(version), version)
        group.start(version, NEAR)
        assert group.ended() == "done"
        taken.append(group.snapshot())
    assert group.snapshots(NEAR) == [taken[1]]
    assert group.snapshot(back=1) == ""


def test__a_deployment_is_handed_back(group: Group) -> None:
    put_old(group)
    group.set_reserve(NEAR, 90)
    me = group.me
    canister = group.ids[NEAR]
    version = group.next_version()
    group.approve(backend(version), version)
    group.start(version, NEAR)
    assert group.ended() == "done"
    # Without an approval yet, when the deployment is no longer the manager's
    restore = f"(variant {{ restore = {group.newest()} : nat64 }})"
    waits = new_id(group.ask("propose", restore))

    def action(*controllers: str) -> str:
        named = "; ".join(f'principal "{c}"' for c in controllers)
        return (
            f'hand_back = record {{ canister = principal "{canister}"; '
            f"controllers = vec {{ {named} }} }}"
        )

    def refused(*controllers: str) -> str:
        return group.call(MANAGER, "propose", f"(variant {{ {action(*controllers)} }})")

    assert "1 to 10 controllers" in refused()
    assert "cannot be its controller" in refused(me, group.ids[MANAGER])
    # Somebody took the manager off: that is no hand-back to the named ones
    controllers = ("canister", "settings", "update", NEAR)
    group.run(*controllers, "--remove-controller", group.ids[MANAGER], "-f")
    group.fail("", "", grace=5)
    group.settle(action(me))
    assert group.ended() == "failed" and canister in group.ask("deployments")
    group.run(*controllers, "--add-controller", group.ids[MANAGER], "-f")
    group.settle("resume")
    # Its answer is lost: that it took effect shows by the refusal after it
    assert group.reserve(NEAR) == 30 * DAY
    group.fail("hand_back", "lose", grace=2)
    group.settle(action(me))
    assert group.ended() == "done"
    # The manager was no controller of the webmail any more: people must know
    assert (
        "not handed back" in group.note() and group.ids[WEBMAIL[NEAR]] in group.note()
    )
    assert group.ids[MANAGER] not in group.runs(NEAR) and me in group.runs(NEAR)
    assert group.reserve(NEAR) == 90 * DAY  # its own again
    # Its webmail was already
    webmail = group.runs(WEBMAIL[NEAR])
    assert group.ids[MANAGER] not in webmail and me in webmail
    assert canister not in group.ask("deployments")
    assert group.state(waits) == "void"
    # And back again, for the tests after this one
    group.add(NEAR)


@pytest.mark.parametrize("what", ["another reserve", "too few cycles"])
def test__a_hand_back_leaves_the_reserve_as_it_has_to(group: Group, what: str) -> None:
    put_old(group)
    group.set_reserve(NEAR, 90)
    version = group.next_version()
    group.approve(backend(version), version)
    group.start(version, NEAR)
    assert group.ended() == "done" and group.reserve(NEAR) == 30 * DAY
    memory = ("canister", "settings", "update", NEAR, "--memory-allocation")
    if what == "another reserve":
        group.set_reserve(NEAR, 40)
    else:
        group.run(*memory, "15gib", "-f")  # 90 days of that take 37 T
    group.settle(
        f'hand_back = record {{ canister = principal "{group.ids[NEAR]}"; '
        f'controllers = vec {{ principal "{group.me}" }} }}'
    )
    assert group.ended() == "done"
    days = 40 if what == "another reserve" else 30
    assert group.reserve(NEAR) == days * DAY
    group.run(*memory, "0", "-f")
    group.add(NEAR)


@pytest.fixture
def mails(group: Group, monkeypatch: pytest.MonkeyPatch) -> str:
    """The helpers of the mail tests then call this group's mail backend"""
    monkeypatch.setattr(support, "ICP_YAML_PATH", group.folder / "icp.yaml")
    monkeypatch.setattr(support, "CANISTER_NAME", MAILS)
    return MAILS


def test__real_mail_backends_keep_their_mail(
    group: Group, mails: str, tmp_path: Path
) -> None:
    released = download(tmp_path, LAST_RELEASE).read_bytes()
    version = LAST_RELEASE[0][1:]
    group.approve(released, version)
    group.install_all(mails, released, version)
    reader = group.identity
    support.call("admin_set_domain", f'("{DOMAIN}")')
    assert "error" not in add_mailbox("alice", group.me).lower()
    assert "Ok" in deliver("First lapwing", "<first@sender.example>")
    wait_until_drained()

    def found(word: str) -> int:
        page = (
            f'(record {{ "query" = "{word}"; folder = 0 : nat64; cursor = null; '
            "limit = 10 : nat64 })"
        )
        return mail("mail_search", "alice", page, reader).count("uid = ")

    assert found("lapwing") == 1
    own, sender = fake_principal(257), fake_principal(513)
    support.call("admin_set_bridge", f'(principal "{own}")')
    build = (ROOT / "build/email-canister-test.wasm").read_bytes()

    # From the past release to this build, and from that to a later one
    first, second, third, other = (as_long(f"3.0.{n}") for n in range(1, 5))
    for version, subject, bridge in (
        (first, "Second", own),
        (second, "Third", sender),
    ):
        # Without a sending canister in the settings, it keeps its own bridge,
        # and without a payer it has none
        if bridge == sender:
            named = f'opt principal "{sender}"'
            group.change(sender=named, payer=named)
        new = as_version(build, version)
        group.approve(new, version)
        group.start(version, mails)
        assert group.ended() == "done", group.job()
        assert sha(new) in group.runs(mails)
        assert f'version = "{version}"' in support.call("upgrade_health")
        assert "held_until_ns = null" in support.call("upgrade_health")
        assert bridge in support.call("admin_settings")
        assert ("(null)" in support.call("admin_cycles")) == (bridge == own)
        # Mail comes in again, next to the mail from before
        assert "Ok" in deliver(f"{subject} lapwing", f"<{subject}@sender.example>")
        wait_until_drained()
    assert found("lapwing") == 3
    # People control it too, so they decide whether it controls itself
    assert controllers(group, group.ids[mails]) == {group.me, group.ids[MANAGER]}
    group.change(sender="null", payer="null")

    # A release that says it is another one: back to the mail from before, and
    # the restored version goes on by itself
    group.approve(as_version(build, other), third)
    group.start(third, mails)
    assert group.ended() == "restored" and other in group.note()
    assert f'version = "{second}"' in support.call("upgrade_health")
    assert found("lapwing") == 3
    assert "Ok" in deliver("Fourth lapwing", "<fourth@sender.example>")
    wait_until_drained()
    assert found("lapwing") == 4
