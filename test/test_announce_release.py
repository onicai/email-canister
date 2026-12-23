"""A published release is announced to the deployments, and a release candidate
is not: scripts/announce-release.sh, against a remote in a folder.

$ pytest test/test_announce_release.py
"""

import subprocess
from pathlib import Path

import pytest

# pylint: disable=missing-function-docstring,redefined-outer-name

ROOT = Path(__file__).parent.parent
SCRIPT = ROOT / "scripts" / "announce-release.sh"


def git(folder: Path, *args: str) -> str:
    return subprocess.run(
        ["git", "-C", str(folder), *args], check=True, capture_output=True, text=True
    ).stdout


@pytest.fixture
def clone(tmp_path: Path) -> Path:
    git(tmp_path, "init", "-q", "--bare", "remote")
    git(tmp_path, "init", "-q", "clone")
    folder = tmp_path / "clone"
    git(folder, "remote", "add", "origin", str(tmp_path / "remote"))
    return folder


def announce(clone: Path, tag: str) -> int:
    return subprocess.run(
        [str(SCRIPT), tag], cwd=clone, capture_output=True, check=False
    ).returncode


def announced(clone: Path) -> str:
    remote = clone.parent / "remote"
    assert git(remote, "ls-tree", "--name-only", "latest-release") == "version.txt\n"
    return git(remote, "show", "latest-release:version.txt")


def test__the_branch_holds_the_newest_release(clone: Path) -> None:
    assert announce(clone, "v1.9.0") == 0
    assert announced(clone) == "1.9.0\n"
    assert announce(clone, "v1.10.0") == 0
    assert announced(clone) == "1.10.0\n"
    assert announce(clone, "v2.0.0rc1") == 0
    assert announced(clone) == "1.10.0\n"


@pytest.mark.parametrize("tag", ["1.2.3", "v1.2", "v1.2.3-beta", "v1.2.3.4", "vx"])
def test__another_tag_is_refused(clone: Path, tag: str) -> None:
    assert announce(clone, tag) != 0
    assert git(clone.parent / "remote", "branch", "--list") == ""


def test__the_release_workflow_announces_after_it_publishes() -> None:
    workflow = (ROOT / ".github" / "workflows" / "release.yml").read_text()
    published = workflow.index("uses: softprops/action-gh-release@")
    assert workflow.index("run: scripts/announce-release.sh") > published
