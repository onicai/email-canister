"""The upgrade commands of docs/upgrade-guide.md install the newly vendored
release: run as they stand, for the local network instead of the IC, in a
deployment repository with a local network of its own. An empty wasm stands in
for each release.

$ icp network start -d
$ pytest --network=local --identity=$TEST_IDENTITY test/canister/test_upgrade_guide.py

The replica of the first command is only what every test here asks for: this one
starts and stops its own.
"""

# pylint: disable=missing-function-docstring

import hashlib
import re
import shlex
import subprocess
from pathlib import Path
from typing import Iterator, List

import pytest

from .support import ROOT

CANISTER = "email-canister"

ICP_YAML = """\
canisters:
  - name: email-canister
    recipe:
      type: '@dfinity/prebuilt@v2.0.0'
      configuration:
        path: email-canister.wasm
        sha256: {sha256}
networks:
  - name: local
    mode: managed
    gateway:
      port: 0
"""


def upgrade_commands() -> List[List[str]]:
    guide = (ROOT / "docs" / "upgrade-guide.md").read_text(encoding="utf-8")
    block = re.search(
        r"^## 4\. Upgrade the backend.*?```bash\n(.*?)```", guide, re.M | re.S
    )
    assert block, "no upgrade commands in the upgrade guide"
    commands = block.group(1).splitlines()
    # One without it would reach the local network, not the IC
    assert all(line.endswith(" --environment ic") for line in commands), commands
    return [shlex.split(line.removesuffix(" ic") + " local") for line in commands]


def run(folder: Path, *command: str) -> str:
    done = subprocess.run(
        command,
        cwd=folder,
        capture_output=True,
        text=True,
        check=False,
        timeout=300,
    )
    assert done.returncode == 0, f"{command}: {done.stdout}{done.stderr}"
    return done.stdout


def vendor(folder: Path, release: int) -> str:
    """Puts a release's wasm and its pin in place, and returns its sha256"""
    # An empty module, with a custom section named by the release
    wasm = b"\0asm\1\0\0\0" + bytes([0, 2, 1]) + str(release).encode()
    (folder / "email-canister.wasm").write_bytes(wasm)
    sha256 = hashlib.sha256(wasm).hexdigest()
    (folder / "icp.yaml").write_text(ICP_YAML.format(sha256=sha256), encoding="utf-8")
    return sha256


@pytest.fixture(name="deployment")
def deployment_fixture(tmp_path: Path) -> Iterator[Path]:
    vendor(tmp_path, 1)
    try:
        run(tmp_path, "icp", "network", "start", "-d")
        yield tmp_path
    finally:
        run(tmp_path, "icp", "network", "stop")


def test__the_guides_upgrade_installs_the_new_release(
    deployment: Path, identity: str
) -> None:
    on_local = ("--environment", "local", "--identity", identity)
    run(deployment, "icp", "deploy", CANISTER, *on_local)

    second = vendor(deployment, 2)
    for command in upgrade_commands():
        # A build takes no identity
        run(deployment, *command, *(on_local[2:] if "canister" in command else ()))
    status = run(deployment, "icp", "canister", "status", CANISTER, *on_local)
    assert second in status, status
    assert "Status: Running" in status
