"""Which updates .githooks/pre-push lints, in a scratch repository whose
Makefile stands in for the real one: it prints the files each target gets.

$ pytest test/test_pre_push.py
"""

# pylint: disable=missing-function-docstring

import os
import subprocess
from importlib.metadata import version
from pathlib import Path

import pytest

HOOK = Path(__file__).parent.parent / ".githooks" / "pre-push"
ZERO = "0" * 40
MAKEFILE = """\
CPP_FILES := none.cpp
PYTHON_DIRS := tools
PYLINT_PATHS := tools
print-%:
\t@echo '$($*)'
python-format-check:
\t@echo "black $(PYTHON_DIRS)"
python-lint:
\t@echo "pylint $(PYLINT_PATHS)"
"""


def git(repo: Path, *args: str) -> str:
    return subprocess.run(
        ["git", "-C", str(repo), *args], capture_output=True, text=True, check=True
    ).stdout.strip()


@pytest.fixture(name="repo")
def fixture_repo(tmp_path: Path) -> Path:
    """main with the Makefile, then a commit that adds tools/new.py"""
    git(tmp_path, "init", "-q", "-b", "main")
    git(tmp_path, "config", "user.email", "test@example.com")
    git(tmp_path, "config", "user.name", "test")
    (tmp_path / "Makefile").write_text(MAKEFILE)
    (tmp_path / "requirements.txt").write_text(
        f"black=={version('black')}\npylint=={version('pylint')}\n"
    )
    git(tmp_path, "add", ".")
    git(tmp_path, "commit", "-q", "-m", "base")
    git(tmp_path, "update-ref", "refs/remotes/origin/main", "HEAD")
    (tmp_path / "tools").mkdir()
    (tmp_path / "tools" / "new.py").write_text("X = 1\n")
    git(tmp_path, "add", ".")
    git(tmp_path, "commit", "-q", "-m", "new")
    return tmp_path


def push(repo: Path, local_ref: str, remote_ref: str, local_sha: str = "") -> str:
    sha = local_sha or git(repo, "rev-parse", "HEAD")
    update = f"{local_ref} {sha} {remote_ref} {ZERO}\n"
    done = subprocess.run(
        ["bash", str(HOOK), "origin", "url"],
        cwd=repo,
        input=update,
        capture_output=True,
        text=True,
        check=True,
    )
    return done.stdout


@pytest.mark.parametrize(
    "local_ref", ["refs/heads/topic", "HEAD", "0123abc"], ids=["branch", "HEAD", "sha"]
)
def test__a_push_to_a_branch_is_linted(repo: Path, local_ref: str) -> None:
    out = push(repo, local_ref, "refs/heads/topic")
    assert "black tools/new.py" in out
    assert "pylint tools/new.py" in out


def test__a_tag_and_a_deletion_are_not_linted(repo: Path) -> None:
    assert "black" not in push(repo, "refs/tags/v1", "refs/tags/v1")
    assert "black" not in push(repo, "(delete)", "refs/heads/topic", ZERO)


def test__the_announcement_of_a_release_is_let_through(repo: Path) -> None:
    # Its commit has no parent, so nothing to compare with main
    tree = git(repo, "rev-parse", "HEAD^{tree}")
    alone = git(repo, "commit-tree", tree, "-m", "The latest release is v1.3.0")
    out = push(repo, alone, "refs/heads/latest-release", alone)
    assert "black" not in out


@pytest.mark.parametrize("named", [True, False], ids=["named", "not named"])
def test__a_tool_at_another_version_names_the_python_and_the_environment(
    repo: Path, named: bool
) -> None:
    """Most often CI's tools are installed, in another environment: the
    message names the one to activate, where the clone names it"""
    if named:
        git(repo, "config", "email-canister.condaEnv", "lint-tools")
    (repo / "requirements.txt").write_text(
        f"black==0.0.0\npylint=={version('pylint')}\n"
    )
    update = (
        f"refs/heads/topic {git(repo, 'rev-parse', 'HEAD')} refs/heads/topic {ZERO}\n"
    )
    done = subprocess.run(
        ["bash", str(HOOK), "origin", "url"],
        cwd=repo,
        input=update,
        capture_output=True,
        text=True,
        check=False,
        # Only the scratch repository's config, not the developer's own
        env={**os.environ, "GIT_CONFIG_GLOBAL": os.devnull, "GIT_CONFIG_NOSYSTEM": "1"},
    )
    assert done.returncode != 0
    assert "CI uses 0.0.0" in done.stdout
    assert "this is the Python at" in done.stdout
    if named:
        assert "conda activate lint-tools" in done.stdout
    else:
        assert "git config email-canister.condaEnv <name>" in done.stdout
