"""The manager and the deployments under it, on a local network of their own
with two subnets: the manager and one deployment on the first, another on the
second. For the tests of the manager's upgrades and restores."""

# pylint: disable=missing-function-docstring, redefined-outer-name, unused-argument

import hashlib
import json
import re
import subprocess
import time
import urllib.request
from pathlib import Path
from typing import Any, Dict, Iterator, List

import pytest

from .fake_backend import health, module, unsigned
from .support import ROOT, number, text, wait_until
from .test_manager import level, new_id, settings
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


def while_it_sends(group: Group, version: str) -> None:
    """Starts the upgrade, and comes back while it waits to send again"""
    group.fail("send", "refuse")
    group.start(version, NEAR)
    wait_until(lambda: "send: " in group.note(), "the first try to send")


def while_it_checks(group: Group, version: str) -> None:
    """Starts the upgrade, to a version whose mailboxes still wait"""
    group.start(version, NEAR)
    wait_until(lambda: text(group.job(), "step") == "check", "the check")
