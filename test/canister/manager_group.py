"""The manager and the deployments under it, on a local network of their own
with two subnets: the manager and one deployment on the first, two others on the
second. Each has a backend and a webmail, and one a domain canister as well.
For the tests of the manager's upgrades and restores."""

# pylint: disable=missing-function-docstring, redefined-outer-name, unused-argument

import hashlib
import json
import re
import subprocess
import time
import urllib.request
from pathlib import Path
from typing import Any, Dict, Iterator, List, Optional, Sequence, Set

import pytest

from .fake_backend import (
    health,
    module,
    unsigned,
    webmail_module,
    webmail_settings,
)
from .support import ROOT, number, outer, records, text, wait_until
from .test_manager import deployment, level, new_id, release_action, settings
from .toolchain import call_canister_api

MIB = 1 << 20
MANAGER, NEAR, FAR, MAILS, SLEEPER = "manager", "near", "far", "mails", "sleeper"
# The other parts of each deployment, which is named after its backend
WEBMAIL = {NEAR: "near-web", FAR: "far-web", MAILS: "mails-web"}
DOMAIN_OF = {FAR: "far-domain"}
WEBSITE = "https://www.example.com"
PARTS = {
    name: [name, WEBMAIL[name]] + ([DOMAIN_OF[name]] if name in DOMAIN_OF else [])
    for name in (NEAR, FAR, MAILS)
}
CREATOR = "creator"  # only the tests of new deployments make it
ALL_CANISTERS = [
    MANAGER,
    *(part for parts in PARTS.values() for part in parts),
    SLEEPER,
]
ICP_YAML = (
    "canisters:\n"
    + "".join(
        f"  - name: {name}\n    build:\n      steps:\n"
        f"        - type: pre-built\n          path: {name}.wasm\n"
        for name in [*ALL_CANISTERS, CREATOR]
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


def one_approver(me: str, keep: int = 3600, look_again: int = 1, **more: Any) -> str:
    """Settings where one person decides everything at once"""
    names = ("routine", "release", "urgent", "restore", "settings")
    return settings(
        [me],
        **{name: level(1, 0) for name in names},
        look_again_seconds=f"{look_again} : nat64",
        keep_seconds=f"{keep} : nat64",
        **more,
    )


class Group:  # pylint: disable=too-many-public-methods
    """The manager and the deployments under it"""

    def __init__(self, folder: Path, identity: str) -> None:
        self.folder, self.identity = folder, identity
        self.ids: Dict[str, str] = {}
        self.releases = 0
        self.apps: List[str] = []  # the two subnets
        self.present: Dict[str, Any] = {}  # what the settings have of their own
        self.me = self.run("identity", "principal").strip().splitlines()[-1]

    def run(self, *args: str, ok: bool = True, who: str = "") -> str:
        local = ("--environment", "local") if args[0] != "identity" else ()
        as_whom = ("--identity", who or self.identity) if args[0] != "network" else ()
        done = subprocess.run(
            ["icp", *args, *local, *as_whom],
            cwd=self.folder,
            capture_output=True,
            text=True,
            check=False,
            timeout=400,
        )
        assert done.returncode == 0 or not ok, f"{args}: {done.stdout}{done.stderr}"
        return done.stdout + done.stderr

    def call(
        self, canister: str, method: str, argument: str = "()", who: str = ""
    ) -> str:
        """Calls it by its name in icp.yaml, or by its id when it has none"""
        if canister.endswith("-cai"):
            try:
                return self.run("canister", "call", canister, method, argument, who=who)
            except AssertionError as refused:
                return f"Failed call: {refused}"
        return call_canister_api(
            icp_yaml_path=self.folder / "icp.yaml",
            canister_name=canister,
            canister_method=method,
            canister_argument=argument,
            network="local",
            identity=who or self.identity,
        )

    def ask(self, method: str, argument: str = "()") -> str:
        output = self.call(MANAGER, method, argument)
        assert "Failed call" not in output and "Timed out" not in output, output
        return output

    def deployment(self, canister: str) -> str:
        """The action that adds it"""
        return deployment(*(self.ids[part] for part in PARTS[canister]))

    def add(self, canister: str) -> None:
        """Gives the manager control of all parts, and adds the deployment"""
        for part in PARTS[canister]:
            self.run(
                *("canister", "settings", "update", part),
                *("--add-controller", self.ids[MANAGER], "-f"),
            )
        self.settle(self.deployment(canister))

    def install_webmail(self, canister: str, wasm: bytes) -> None:
        """On a deployment's webmail, and on its domain canister"""
        for part in PARTS[canister][1:]:
            website = WEBSITE if part in DOMAIN_OF.values() else None
            path = self.folder / f"{part}.args"
            path.write_bytes(webmail_settings(self.ids[canister], website))
            self.install(part, wasm, args=path)

    def install_all(self, canister: str, wasm: bytes, version: str) -> None:
        """All parts of a release, by hand"""
        self.install(canister, wasm)
        self.install_webmail(canister, webmail_module(version))

    def install(
        self,
        canister: str,
        wasm: bytes,
        mode: str = "reinstall",
        args: Optional[Path] = None,
        form: str = "bin",
    ) -> None:
        path = self.folder / f"{canister}.wasm"
        path.write_bytes(wasm)
        self.run("canister", "start", canister, ok=False)
        # The IC keeps at most 10 of them
        for snapshot in self.snapshots(canister):
            self.run("canister", "snapshot", "delete", canister, snapshot)

        given = ("--args-file", str(args), "--args-format", form) if args else ()

        def installed() -> bool:
            # The IC refuses it for a while after many installs
            told = self.run(
                *("canister", "install", canister, "--mode", mode),
                *("--wasm", str(path), "--yes"),
                *given,
                ok=False,
            )
            assert "rate limited" in told or "rror" not in told, told
            return "rate limited" not in told

        wait_until(installed, f"the install of {canister}", 400)

    def upgrade_by_hand(self, wasm: bytes, canister: str = NEAR) -> None:
        """As another controller, whatever the manager is doing"""
        path = self.folder / "by-hand.wasm"
        path.write_bytes(wasm)
        self.run(
            *("canister", "install", canister, "--mode", "upgrade"),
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
        self.agree(wanted)
        return wanted

    def agree(self, wanted: int) -> None:
        """Approves the proposal, by this test's identity"""
        page = f"(record {{ before = opt ({wanted + 1} : nat64); limit = 1 : nat64 }})"
        told = text(self.ask("proposals", page), "hash")
        self.ask("approve", f'({wanted} : nat64, "{told}")')

    def upload(self, program: str, wasm: bytes) -> None:
        self.ask("upload_start", f'("{program}", {len(wasm)} : nat64)')
        for n, at in enumerate(range(0, len(wasm), MIB)):
            piece = wasm[at : at + MIB]
            # Too long for a command line: (text, nat64, vec nat8), encoded here
            path = self.folder / "piece.bin"
            path.write_bytes(
                b"DIDL\x01\x6d\x7b\x03\x71\x78\x00"
                + unsigned(len(program))
                + program.encode()
                + n.to_bytes(8, "little")
                + unsigned(len(piece))
                + piece
            )
            self.run(
                *("canister", "call", MANAGER, "upload_chunk"),
                *("--args-file", str(path), "--args-format", "bin"),
            )

    def approve(
        self,
        wasm: bytes,
        version: str,
        webmail: Optional[bytes] = None,
        urgent: bool = False,
    ) -> None:
        """Approves this backend as a release, with a good webmail or this one"""
        webmail = webmail or webmail_module(version)
        self.upload("backend", wasm)
        self.upload("webmail", webmail)
        self.settle(release_action(version, sha(wasm), sha(webmail), urgent))

    def next_version(self) -> str:
        self.releases += 1
        return f"2.0.{self.releases}"

    def change(self, **changed: Any) -> None:
        """New settings: those named here change, the others stay"""
        wanted = {**self.present, **changed}
        if wanted != self.present:
            self.settle(f"settings = {one_approver(self.me, **wanted)}")
            self.present = wanted

    def groups(self, first: Sequence[str] = (), second: Sequence[str] = ()) -> None:
        """Who is in group 1 and 2; all others are in group 3"""

        def named(canisters: Sequence[str]) -> str:
            who = "; ".join(f'principal "{self.ids[c]}"' for c in canisters)
            return f"vec {{ {who} }}"

        self.change(group_1=named(first), group_2=named(second))

    def group_reached(self) -> int:
        """The last group that the release may go to"""
        return number(self.ask("status"), "group")

    def confirm(self, version: str, group: int) -> None:
        self.ask("confirm_check", f'("{version}", {group} : nat64)')

    def start(self, version: str, *canisters: str, begins: bool = True) -> None:
        """Lets the release go to these alone: they are group 2, and it waits
        for a check of group 1, which is empty in these tests"""
        before = self.newest()
        self.groups(second=canisters)
        if self.group_reached() == 1:
            self.confirm(version, 1)
        if begins:
            self.began(before + 1)

    def began(self, job: int) -> None:
        def there() -> bool:
            self.ask("wake")
            return self.newest() >= job

        wait_until(there, f"job {job}")

    def ended_at(self, canister: str) -> bool:
        """Whether the manager gives it no more releases"""
        return "ended_ns = opt" in self.listed(canister)

    def listed(self, canister: str) -> str:
        """What the manager says of the deployment, without its parts"""
        told = [outer(each) for each in records(self.ask("deployments"))]
        [found] = [each for each in told if self.ids[canister] in each]
        return found

    def nothing_begins(self) -> None:
        before = self.newest()
        self.ask("wake")
        time.sleep(3)
        assert self.newest() == before

    def try_again(self, canister: str, begins: bool = True) -> None:
        before = self.newest()
        self.ask("try_again", f'(principal "{self.ids[canister]}")')
        if begins:
            self.began(before + 1)

    def reserve(self, canister: str) -> int:
        """Its freezing threshold, in seconds"""
        status = self.run("canister", "status", canister)
        found = re.search(r"reezing threshold: ([\d_,]+)", status)
        assert found, status
        return int(re.sub("[_,]", "", found.group(1)))

    def set_reserve(self, canister: str, days: int) -> None:
        self.run(
            *("canister", "settings", "update", canister),
            *("--freezing-threshold", f"{days}d", "-f"),
        )

    def withdraw(self) -> None:
        """The newest release"""
        proposal = number(self.ask("releases"), "proposal")
        self.ask("cancel", f"({proposal} : nat64)")

    def job(self, back: int = 0) -> str:
        """The newest job, or an earlier one, without its snapshots"""
        return outer(self.whole_job(back))

    def whole_job(self, back: int = 0) -> str:
        page = "(record { before = null; limit = 5 : nat64 })"
        return records(self.ask("upgrades", page))[back]

    def snapshot(self, canister: str = NEAR, back: int = 0) -> str:
        """That the job took of this canister, or empty"""
        for told in re.findall(r"\{([^{}]*)\}", self.whole_job(back)):
            if self.ids[canister] in told:
                return text(told, "snapshot")
        return ""

    def at(self, step: str) -> bool:
        """Whether the newest job is at this step; looks for work at once"""
        self.ask("wake")
        return text(self.job(), "step") == step

    def newest(self) -> int:
        """The id of the newest job, 0 before the first"""
        output = self.ask("upgrades", PAGE)
        return number(output, "id") if "id = " in output else 0

    def ended(self, back: int = 0, seconds: float = 420) -> str:
        """How the newest job ended"""

        def over() -> bool:
            # Looks again at once, instead of within the minute
            self.ask("wake")
            return "ended_ns = opt" in self.job(back)

        wait_until(over, f"the job's end: {self.job(back)}", seconds)
        return text(self.job(back), "step")

    def went(self, how: str, back: int = 0) -> None:
        """The job ended like this; else the test shows why it did not. The IC
        refuses an install for some minutes after many of them, which the manager
        reports as a failure: then the same once more, after a while."""
        for _ in range(20):
            self.ended(back)
            if back or how == "failed" or "rate limited" not in self.note():
                break
            canister = re.search(r'canister = opt principal "([^"]+)"', self.job())
            assert canister and self.paused()
            self.settle("resume")
            time.sleep(20)
            [name] = [n for n, i in self.ids.items() if i == canister.group(1)]
            self.try_again(name)
        assert self.ended(back) == how, f"{self.job(back)} {self.events()[:6000]}"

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


PRESENT = (ROOT / "version.txt").read_text().strip()


def as_long(version: str) -> str:
    """This version, made as long as the build's: 3.0.1 is 3.0.1001 in a build
    of 1.3.0rc1"""
    start, last = version.rsplit(".", 1)
    longer = len(PRESENT) - len(version)
    return f"{start}.{10**longer + int(last)}" if longer else version


def in_wasm(version: str) -> List[bytes]:
    """As the compiler writes it: a text, and where it copies 8 characters at
    once, such as 1.3.0rc1, the number of an i64.const (0x42), in signed LEB128.
    One build can have both"""
    written = version.encode() + b"\0"
    if len(version) != 8:
        return [written]
    rest = int.from_bytes(version.encode(), "little")
    code = [0x42]
    while rest >= 0x40:
        code.append(rest & 0x7F | 0x80)
        rest >>= 7
    return [written, bytes([*code, rest])]


def as_version(wasm: bytes, version: str) -> bytes:
    """This build, under another version, which as_long gave"""
    assert len(PRESENT) == len(version)
    renamed = wasm
    for present, other in zip(in_wasm(PRESENT), in_wasm(version)):
        assert len(present) == len(other)
        renamed = renamed.replace(present, other)
    assert renamed != wasm
    return renamed


def real(program: str, version: str) -> bytes:
    name = {"backend": "email-canister-test", "webmail": "webmail"}[program]
    return as_version((ROOT / f"build/{name}.wasm").read_bytes(), version)


def listed(group: Group, backend_id: str) -> str:
    """What the manager says of the deployment that this canister is part of"""
    return group.ask("deployment", f'(principal "{backend_id}")')


def passed(group: Group, backend_id: str, wasm: bytes) -> None:
    """The normal last look lets it pass, as every other deployment"""

    def there() -> bool:
        group.ask("wake")
        return f'passed = opt "{sha(wasm)}"' in listed(group, backend_id)

    wait_until(there, "the last look at the new deployment", 300)


def hand_back_of(group: Group, canister: str) -> str:
    """The action that hands it back, to this test's identity"""
    return (
        f'hand_back = record {{ canister = principal "{canister}"; '
        f'controllers = vec {{ principal "{group.me}" }} }}'
    )


def given_to_me(group: Group, backend_id: str) -> None:
    """Hands the deployment back, as only a controller may ask its parts"""
    before = group.newest()
    group.settle(hand_back_of(group, backend_id))

    def over() -> bool:
        group.ask("wake")
        job = group.job()
        return number(job, "id") > before and 'step = "done"' in job

    wait_until(over, "the hand-back", 300)


def controllers(group: Group, canister: str) -> Set[str]:
    told = group.run("canister", "status", canister, "--json")
    found = re.search(r'"controllers":\s*\[(.*?)\]', told, re.S)
    assert found, told
    return set(re.findall(r'"([^"]+)"', found[1]))


def called(
    group: Group, canister: str, method: str, argument: str = "()", who: str = ""
) -> str:
    """A call that has to work"""
    told = group.call(canister, method, argument, who)
    assert "Failed call" not in told and "Timed out" not in told, told
    return told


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
        the.apps = apps
        for canister in ALL_CANISTERS:
            subnet = apps[canister in PARTS[FAR] + PARTS[MAILS]]
            the.run("canister", "create", canister, "--subnet", subnet)
            the.run("canister", "top-up", "--amount", "20t", canister)
            status_text = the.run("canister", "status", canister, "--id-only")
            the.ids[canister] = status_text.strip().splitlines()[-1]
        the.install_manager("install", "--args", f"({one_approver(the.me)})")
        for canister in PARTS:
            the.add(canister)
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
    """Installs a release that the manager knows, but that goes out no more"""
    version = group.next_version()
    wasm = backend(version)
    group.approve(wasm, version)
    group.withdraw()
    group.install_all(canister, wasm, version)
    return wasm


def while_it_sends(group: Group, version: str) -> None:
    """Starts the upgrade, and comes back while it waits to send again"""
    group.fail("send", "refuse")
    group.start(version, NEAR)
    wait_until(lambda: "send: " in group.note(), "the first try to send")


def while_it_checks(group: Group, version: str) -> None:
    """Starts the upgrade, to a version whose mailboxes still wait"""
    group.start(version, NEAR)
    wait_until(lambda: text(group.job(), "step") == "check", "the check")
    time.sleep(5)  # it answers once, so the manager knows of the hold
