"""The manager's upgrades, on a local replica of its own with two subnets: the
manager and one deployment on the first, another deployment on the second.

Small wasms made here stand for the releases, good and bad ones, so that every
step can fail; the last tests upgrade real mail backends.

$ make build-test build-manager-test build-relay-stub
$ pytest --network=local --identity=$TEST_IDENTITY test/canister/test_manager_upgrades.py

Needs the gh CLI, signed in or with GH_TOKEN, for a past release's wasm. Uses a
network of its own, not the one of the other tests.
"""

# pylint: disable=missing-function-docstring, redefined-outer-name, unused-argument

import hashlib
import json
import re
import subprocess
import time
import urllib.request
from functools import partial
from pathlib import Path
from typing import Any, Dict, Iterator, List

import pytest

from . import support
from .fake_backend import health, module, unsigned
from .support import (
    DOMAIN,
    ROOT,
    add_mailbox,
    deliver,
    mail,
    number,
    text,
    wait_until,
    wait_until_drained,
)
from .test_manager import level, new_id, settings
from .test_release_upgrade import LAST_RELEASE, download
from .toolchain import call_canister_api

MIB = 1 << 20
MANAGER, NEAR, FAR, MAILS, SLEEPER = "manager", "near", "far", "mails", "sleeper"
ICP_YAML = (
    "canisters:\n"
    + "".join(
        f"  - name: {name}\n    build:\n      steps:\n"
        f"        - type: pre-built\n          path: {name}.wasm\n"
        for name in (MANAGER, NEAR, FAR, MAILS, SLEEPER)
    )
    + """
networks:
  - name: local
    mode: managed
    gateway:
      port: 0
    subnets:
      - application
      - application
environments:
  - name: local
    network: local
"""
)
HELD = 1800  # seconds
NONE = b"DIDL\0\0"  # an empty answer
PAGE = "(record { before = null; limit = 1 : nat64 })"


def sha(wasm: bytes) -> str:
    return hashlib.sha256(wasm).hexdigest()


def one_approver(me: str, keep: int = 3600, look_again: int = 1) -> str:
    """Settings where one person decides everything at once"""
    names = ("routine", "release", "urgent", "restore", "settings")
    return settings(
        [me],
        **{name: level(1, 0) for name in names},
        look_again_seconds=f"{look_again} : nat64",
        keep_seconds=f"{keep} : nat64",
    )


class Group:  # pylint: disable=too-many-public-methods
    """The manager and the deployments under it"""

    def __init__(self, folder: Path, identity: str) -> None:
        self.folder, self.identity = folder, identity
        self.ids: Dict[str, str] = {}
        self.releases = 0
        self.me = self.run("identity", "principal").strip().splitlines()[-1]

    def run(self, *args: str, ok: bool = True) -> str:
        local = ("--environment", "local") if args[0] != "identity" else ()
        who = ("--identity", self.identity) if args[0] != "network" else ()
        done = subprocess.run(
            ["icp", *args, *local, *who],
            cwd=self.folder,
            capture_output=True,
            text=True,
            check=False,
            timeout=400,
        )
        assert done.returncode == 0 or not ok, f"{args}: {done.stdout}{done.stderr}"
        return done.stdout + done.stderr

    def call(self, canister: str, method: str, argument: str = "()") -> str:
        return call_canister_api(
            icp_yaml_path=self.folder / "icp.yaml",
            canister_name=canister,
            canister_method=method,
            canister_argument=argument,
            network="local",
            identity=self.identity,
        )

    def ask(self, method: str, argument: str = "()") -> str:
        output = self.call(MANAGER, method, argument)
        assert "Failed call" not in output and "Timed out" not in output, output
        return output

    def install(self, canister: str, wasm: bytes, mode: str = "reinstall") -> None:
        path = self.folder / f"{canister}.wasm"
        path.write_bytes(wasm)
        self.run("canister", "start", canister, ok=False)
        # The IC keeps at most 10 of them
        for snapshot in self.snapshots(canister):
            self.run("canister", "snapshot", "delete", canister, snapshot)

        def installed() -> bool:
            # The IC refuses it for a while after many installs
            told = self.run(
                *("canister", "install", canister, "--mode", mode),
                *("--wasm", str(path), "--yes"),
                ok=False,
            )
            assert "rate limited" in told or "rror" not in told, told
            return "rate limited" not in told

        wait_until(installed, f"the install of {canister}", 400)

    def upgrade_by_hand(self, wasm: bytes) -> None:
        """As another controller, whatever the manager is doing"""
        path = self.folder / "by-hand.wasm"
        path.write_bytes(wasm)
        self.run(
            *("canister", "install", NEAR, "--mode", "upgrade"),
            *("--wasm", str(path), "--yes"),
        )

    def state(self, proposal: int) -> str:
        page = (
            f"(record {{ before = opt ({proposal + 1} : nat64); limit = 1 : nat64 }})"
        )
        return text(self.ask("proposals", page), "state")

    def settle(self, action: str) -> int:
        """Proposes and approves: one approval is enough here, without a wait"""
        wanted = new_id(self.ask("propose", f"(variant {{ {action} }})"))
        page = f"(record {{ before = opt ({wanted + 1} : nat64); limit = 1 : nat64 }})"
        told = text(self.ask("proposals", page), "hash")
        self.ask("approve", f'({wanted} : nat64, "{told}")')
        return wanted

    def approve(self, wasm: bytes, version: str) -> None:
        self.ask("upload_start", f"({len(wasm)} : nat64)")
        for n, at in enumerate(range(0, len(wasm), MIB)):
            piece = wasm[at : at + MIB]
            # Too long for a command line: (nat64, vec nat8), encoded here
            path = self.folder / "piece.bin"
            path.write_bytes(
                b"DIDL\x01\x6d\x7b\x02\x78\x00"
                + n.to_bytes(8, "little")
                + unsigned(len(piece))
                + piece
            )
            self.run(
                *("canister", "call", MANAGER, "upload_chunk"),
                *("--args-file", str(path), "--args-format", "bin"),
            )
        self.settle(
            f'release = record {{ version = "{version}"; sha256 = "{sha(wasm)}"; '
            "urgent = false }"
        )

    def next_version(self) -> str:
        self.releases += 1
        return f"2.0.{self.releases}"

    def start(self, version: str, *canisters: str) -> None:
        named = "; ".join(f'principal "{self.ids[c]}"' for c in canisters)
        self.ask("start_upgrades", f'("{version}", vec {{ {named} }})')

    def job(self, back: int = 0) -> str:
        """The newest job, or an earlier one"""
        page = "(record { before = null; limit = 5 : nat64 })"
        return self.ask("upgrades", page).split("record {")[1 + back]

    def at(self, step: str) -> bool:
        """Whether the newest job is at this step; looks for work at once"""
        self.ask("wake")
        return text(self.job(), "step") == step

    def newest(self) -> int:
        return number(self.ask("upgrades", PAGE), "id")

    def ended(self, back: int = 0, seconds: float = 240) -> str:
        """How the newest job ended"""

        def over() -> bool:
            # Looks again at once, instead of within the minute
            self.ask("wake")
            return "ended_ns = opt" in self.job(back)

        wait_until(over, f"the job's end: {self.job(back)}", seconds)
        return text(self.job(back), "step")

    def note(self, back: int = 0) -> str:
        return text(self.job(back), "note")

    def events(self) -> str:
        return self.ask("events", "(record { before = null; limit = 100 : nat64 })")

    def paused(self) -> bool:
        return "paused = opt" in self.ask("status")

    def fail(self, step: str, how: str, grace: int = 600, run: int = 400) -> None:
        self.ask("dev_fail", f'("{step}", "{how}", {grace} : nat64, {run} : nat64)')

    def upgrade_manager(self) -> None:
        self.run("canister", "stop", MANAGER)
        self.install_manager("upgrade")
        self.run("canister", "start", MANAGER)

    def install_manager(self, mode: str, *args: str) -> None:
        self.run(
            *("canister", "install", MANAGER, "--mode", mode, "--yes"),
            *("--wasm", str(ROOT / "build" / "manager-test.wasm"), *args),
        )

    def runs(self, canister: str) -> str:
        """Its status, once it runs"""
        status = self.run("canister", "status", canister)
        assert "Status: Running" in status, status
        return status

    def snapshots(self, canister: str) -> List[str]:
        listed = self.run("canister", "snapshot", "list", canister, "--json")
        found = re.findall(r"\b[0-9a-f]{20,}\b", listed)
        return sorted(set(found) - {self.ids[canister]})


@pytest.fixture(scope="module")
def group(
    network: str, identity: str, tmp_path_factory: pytest.TempPathFactory
) -> Iterator[Group]:
    folder = tmp_path_factory.mktemp("group")
    (folder / "icp.yaml").write_text(ICP_YAML, encoding="utf-8")
    the = Group(folder, identity)
    command = ["icp", "network", "start", "-d"]
    try:
        subprocess.run(command, cwd=folder, check=True, timeout=300)
        status = json.loads(the.run("network", "status", "--json"))
        gateway = (status.get("gateway_url") or status["api_url"]).rstrip("/")
        with urllib.request.urlopen(f"{gateway}/_/topology") as answer:
            subnets = json.load(answer)["subnet_configs"]
        apps = [k for k, v in subnets.items() if v["subnet_kind"] == "Application"]
        assert len(apps) == 2
        for canister in (MANAGER, NEAR, FAR, MAILS, SLEEPER):
            subnet = apps[canister in (FAR, MAILS)]
            the.run("canister", "create", canister, "--subnet", subnet)
            the.run("canister", "top-up", "--amount", "20t", canister)
            status_text = the.run("canister", "status", canister, "--id-only")
            the.ids[canister] = status_text.strip().splitlines()[-1]
        the.install_manager("install", "--args", f"({one_approver(the.me)})")
        for canister in (NEAR, FAR, MAILS):
            the.run(
                *("canister", "settings", "update", canister),
                *("--add-controller", the.ids[MANAGER], "-f"),
            )
            the.settle(f'add_deployment = principal "{the.ids[canister]}"')
        yield the
    finally:
        subprocess.run(["icp", "network", "stop"], cwd=folder, check=False)


@pytest.fixture(autouse=True)
def going_on(group: Group) -> Iterator[None]:
    """Every test begins without injected failures and without a pause"""
    group.fail("", "")
    if group.paused():
        group.settle("resume")
    yield


def backend(says: str, **changed: Any) -> bytes:
    """A good release, or one that answers otherwise"""
    told = {
        "version": says,
        "held_until_ns": time.time_ns() + HELD * 10**9,
        **changed,
    }
    return module(says, {"upgrade_health": health(**told), "upgrade_finish": NONE})


def put_old(group: Group, canister: str = NEAR) -> bytes:
    """Installs a release that the manager knows"""
    version = group.next_version()
    wasm = backend(version)
    group.approve(wasm, version)
    group.install(canister, wasm)
    return wasm


def test__a_group_is_upgraded_on_both_subnets(group: Group) -> None:
    old = {canister: put_old(group, canister) for canister in (NEAR, FAR)}
    version = group.next_version()
    new = backend(version)
    group.approve(new, version)
    named = f'principal "{group.ids[NEAR]}"'
    twice = group.call(
        MANAGER, "start_upgrades", f'("{version}", vec {{ {named}; {named} }})'
    )
    assert "in the queue already" in twice
    group.start(version, NEAR, FAR)
    assert group.ended() == "done" and group.ended(1) == "done"
    for canister in (NEAR, FAR):
        assert sha(new) in group.runs(canister)
        assert sha(old[canister]) not in group.runs(canister)
        assert len(group.snapshots(canister)) == 1
    log = group.events()
    # One after the other, and each step written down
    order = [log.index(f"upgrade of {group.ids[c]}: look") for c in (NEAR, FAR)]
    assert order == sorted(order, reverse=True)  # newest first
    done = log.index(f"upgrade of {group.ids[NEAR]}: done")
    assert order[1] < done < order[0]
    assert "idle = true" in group.ask("status") and not group.paused()


@pytest.mark.parametrize(
    "step, how, ends",
    [
        # Nothing was touched yet: it tries again
        ("look", "refuse", "done"),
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
    else:
        assert sha(old) in status and group.paused()
        assert f"{step}: " in group.note()
        # The queue waits for people
        refused = f'("{version}", vec {{ principal "{group.ids[FAR]}" }})'
        assert "upgrades are paused" in group.call(MANAGER, "start_upgrades", refused)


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


def test__a_start_without_an_answer_is_soon_repeated(group: Group) -> None:
    put_old(group)
    version = group.next_version()
    group.approve(backend(version), version)
    # As long as in use: a stop would wait for ten minutes
    group.fail("start", "vanish", grace=600)
    group.start(version, NEAR)
    assert group.ended() == "done" and not group.paused()


def test__a_deployment_whose_snapshots_cannot_be_listed_goes_on(group: Group) -> None:
    old = put_old(group)
    version = group.next_version()
    group.approve(backend(version), version)
    group.fail("list", " ".join(["refuse"] * 5), grace=5)
    group.start(version, NEAR)
    assert group.ended() == "failed" and "its snapshots: " in group.note()
    assert sha(old) in group.runs(NEAR) and group.paused()


# What others do to a deployment, or decide, while an upgrade of it is under way


def while_it_sends(group: Group, version: str) -> None:
    """Starts the upgrade, and comes back while it waits to send again"""
    group.fail("send", "refuse")
    group.start(version, NEAR)
    wait_until(lambda: "send: " in group.note(), "the first try to send")


def while_it_checks(group: Group, version: str) -> None:
    """Starts the upgrade, to a version whose mailboxes still wait"""
    group.start(version, NEAR)
    wait_until(lambda: text(group.job(), "step") == "check", "the check")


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
    assert text(group.job(), "snapshot") == taken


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
        listed = group.ask("releases")
        group.ask("cancel", f"({number(listed, 'proposal')} : nat64)")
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
    listed = group.ask("releases")
    group.ask("cancel", f"({number(listed, 'proposal')} : nat64)")
    assert group.ended() == "cancelled" and not group.paused()
    assert sha(old) in group.runs(NEAR) and group.snapshots(NEAR) == []


@pytest.mark.parametrize("status", ["controllers", "public"])
def test__a_deployment_taken_from_the_manager_does_not_block_it(
    group: Group, status: str
) -> None:
    put_old(group)
    version = group.next_version()
    group.approve(backend(version, waiting=3), version)
    while_it_checks(group, version)
    group.fail("", "", grace=5)
    controllers = ("canister", "settings", "update", NEAR)
    group.run(*controllers, "--status-visibility", status, "-f")
    group.run(*controllers, "--remove-controller", group.ids[MANAGER], "-f")
    try:
        assert group.ended() == "failed" and "its status: " in group.note()
        # The next one goes on once people say so
        group.settle("resume")
        put_old(group, FAR)
        group.start(version, FAR)
        wait_until(lambda: text(group.job(), "step") == "check", "the next one")
        group.run("canister", "stop", FAR)  # it then gives no answer any more
        assert group.ended() == "restored"
        group.run("canister", "start", FAR)
    finally:
        group.run(*controllers, "--status-visibility", "controllers", "-f")
        group.run(*controllers, "--add-controller", group.ids[MANAGER], "-f")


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


def test__a_check_outlasts_a_busy_ic(group: Group) -> None:
    put_old(group)
    version = group.next_version()
    group.approve(backend(version), version)
    group.fail("health", " ".join(["vanish"] * 7), grace=5)
    group.start(version, NEAR)
    assert group.ended() == "done" and not group.paused()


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
    assert since.count("undo_load: ") == 1  # the first one is in the note


def test__an_upgrade_can_be_undone_before_its_last_look(group: Group) -> None:
    old = put_old(group)
    put_old(group, FAR)
    group.settle(f"settings = {one_approver(group.me, look_again=3600)}")
    version = group.next_version()
    group.approve(backend(version), version)
    group.start(version, NEAR, FAR)
    wait_until(lambda: text(group.job(1), "step") == "watch", "the watch")
    group.settle(f"settings = {one_approver(group.me)}")
    # The other one waits for that look
    group.ask("wake")
    time.sleep(3)
    assert text(group.job(), "step") == "queued"
    group.settle(f"restore = {group.newest() - 1} : nat64")
    assert group.ended() == "restored"
    assert sha(old) in group.runs(NEAR)
    assert text(group.job(2), "step") == "cancelled"
    # Nor does it get what people just undid, until they say so
    assert group.paused() and text(group.job(1), "step") == "queued"
    group.settle("resume")
    assert group.ended(1) == "done"


@pytest.mark.parametrize("snapshot", ["there", "gone"])
def test__going_back_further_ends_the_newest_upgrades_watch(
    group: Group, snapshot: str
) -> None:
    old = put_old(group)
    for look_again, step in ((1, "done"), (3600, "watch")):
        group.settle(f"settings = {one_approver(group.me, look_again=look_again)}")
        version = group.next_version()
        group.approve(backend(version), version)
        group.start(version, NEAR)
        wait_until(partial(group.at, step), step)
    group.settle(f"settings = {one_approver(group.me)}")
    if snapshot == "gone":
        theirs = text(group.job(1), "snapshot")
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
    group.fail("undo_load", how, grace=30)
    group.start(version, NEAR)
    wait_until(lambda: group.at("undo_load"), "the restore")
    theirs = module(f"theirs during {version}", {})
    group.upgrade_by_hand(theirs)
    if how == "vanish":
        # The load could still land: only after that it is decided
        assert group.at("undo_load")
    assert group.ended() == "failed" and sha(theirs) in group.runs(NEAR)
    assert "installed another wasm" in group.note()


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


def test__mailboxes_that_are_never_converted_undo_the_upgrade(group: Group) -> None:
    old = put_old(group)
    version = group.next_version()
    # Four minutes before the hold ends, it is time to go back
    until = time.time_ns() + 285 * 10**9
    group.approve(backend(version, waiting=3, held_until_ns=until), version)
    group.start(version, NEAR)
    assert group.ended() == "restored"
    assert "wait for their conversion: 3" in group.note()
    assert sha(old) in group.runs(NEAR)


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


def test__a_release_that_refuses_the_upgrade_changes_nothing(group: Group) -> None:
    old = put_old(group)
    version = group.next_version()
    group.approve(module(version, {}, refuses_upgrades=True), version)
    group.start(version, NEAR, FAR)
    assert group.ended(1) == "failed"
    assert "install: " in group.note(1)
    assert sha(old) in group.runs(NEAR)
    # The next deployment is not touched
    group.ask("wake")
    time.sleep(3)
    assert text(group.job(), "step") == "queued" and group.paused()
    # Withdrawing the release takes it out of the queue
    listed = group.ask("releases")
    group.ask("cancel", f"({number(listed, 'proposal')} : nat64)")
    group.settle("resume")
    assert group.ended() == "cancelled" and not group.paused()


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


def test__only_a_known_older_release_is_upgraded(group: Group) -> None:
    put_old(group)
    version = group.next_version()
    new = backend(version)
    group.approve(new, version)

    def refused(why: str) -> None:
        group.start(version, NEAR)
        assert group.ended() == "failed"
        assert why in group.note()
        group.settle("resume")

    unknown = module("unknown", {})
    group.install(NEAR, unknown)
    refused("no approved release")
    assert sha(unknown) in group.runs(NEAR)
    group.install(NEAR, new)
    refused("it runs this release already")
    later = group.next_version()
    newer = backend(later)
    group.approve(newer, later)
    group.install(NEAR, newer)
    refused("which is not older")
    # Readable by everyone, a snapshot would give the mail away
    old = put_old(group)
    version = group.next_version()
    group.approve(backend(version), version)
    visible = ("canister", "settings", "update", NEAR, "--snapshot-visibility")
    if "unexpected argument" not in group.run(*visible, "public", "-f", ok=False):
        refused("can read its snapshots")
        group.run(*visible, "controllers", "-f")
    group.run("canister", "stop", NEAR)
    refused("it is not running")
    group.run("canister", "start", NEAR)
    assert sha(old) in group.runs(NEAR)


def test__only_approved_releases_and_known_deployments(group: Group) -> None:
    put_old(group)
    version = group.next_version()

    def start(wanted: str, canister: str) -> str:
        argument = f'("{wanted}", vec {{ principal "{canister}" }})'
        return group.call(MANAGER, "start_upgrades", argument)

    assert "no approved release" in start(version, group.ids[NEAR])
    group.approve(backend(version), version)
    assert "not one of the deployments" in start(version, group.ids[SLEEPER])
    empty = group.call(MANAGER, "start_upgrades", f'("{version}", vec {{}})')
    assert "name 1 to 100" in empty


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
    group.settle(f"settings = {one_approver(group.me, keep=20)}")
    version = group.next_version()
    group.approve(backend(version), version)
    group.start(version, NEAR)
    assert group.ended() == "done"
    [taken] = set(group.snapshots(NEAR)) - before
    assert text(group.job(), "snapshot") == taken

    def gone() -> bool:
        group.ask("wake")
        return taken not in group.snapshots(NEAR)

    wait_until(gone, "the deletion")
    wait_until(lambda: text(group.job(), "snapshot") == "", "its record")
    refused = f"(variant {{ restore = {group.newest()} : nat64 }})"
    assert "has no snapshot" in group.call(MANAGER, "propose", refused)
    group.settle(f"settings = {one_approver(group.me)}")


def test__a_deployment_is_handed_back(group: Group) -> None:
    put_old(group)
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
    group.fail("hand_back", "lose", grace=2)
    group.settle(action(me))
    assert group.ended() == "done"
    assert group.ids[MANAGER] not in group.runs(NEAR) and me in group.runs(NEAR)
    assert canister not in group.ask("deployments")
    assert group.state(waits) == "void"
    # And back again, for the tests after this one
    group.run(*controllers, "--add-controller", group.ids[MANAGER], "-f")
    group.settle(f'add_deployment = principal "{canister}"')


@pytest.fixture
def mails(group: Group, monkeypatch: pytest.MonkeyPatch) -> str:
    """The helpers of the mail tests then call this group's mail backend"""
    monkeypatch.setattr(support, "ICP_YAML_PATH", group.folder / "icp.yaml")
    monkeypatch.setattr(support, "CANISTER_NAME", MAILS)
    return MAILS


def as_version(wasm: bytes, version: str) -> bytes:
    """This build, under another version of the same length"""
    present = (ROOT / "version.txt").read_text().strip().encode()
    assert len(present) == len(version) and wasm.count(present + b"\0") >= 1
    return wasm.replace(present + b"\0", version.encode() + b"\0")


def test__real_mail_backends_keep_their_mail(
    group: Group, mails: str, tmp_path: Path
) -> None:
    released = download(tmp_path, LAST_RELEASE).read_bytes()
    group.approve(released, LAST_RELEASE[0][1:])
    group.install(mails, released)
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
    build = (ROOT / "build/email-canister-test.wasm").read_bytes()

    # From the past release to this build, and from that to a later one
    for version, subject in (("3.0.1", "Second"), ("3.0.2", "Third")):
        new = as_version(build, version)
        group.approve(new, version)
        group.start(version, mails)
        assert group.ended() == "done", group.job()
        assert sha(new) in group.runs(mails)
        assert f'version = "{version}"' in support.call("upgrade_health")
        assert "held_until_ns = null" in support.call("upgrade_health")
        # Mail comes in again, next to the mail from before
        assert "Ok" in deliver(f"{subject} lapwing", f"<{subject}@sender.example>")
        wait_until_drained()
    assert found("lapwing") == 3

    # A release that says it is another one: back to the mail from before, and
    # the restored version goes on by itself
    group.approve(as_version(build, "3.0.4"), "3.0.3")
    group.start("3.0.3", mails)
    assert group.ended() == "restored" and "3.0.4" in group.note()
    assert 'version = "3.0.2"' in support.call("upgrade_health")
    assert found("lapwing") == 3
    assert "Ok" in deliver("Fourth lapwing", "<fourth@sender.example>")
    wait_until_drained()
    assert found("lapwing") == 4
