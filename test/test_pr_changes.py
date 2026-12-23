"""What a pull request's changed files ask of CI: scripts/pr-changes.sh.

$ pytest test/test_pr_changes.py
"""

import json
import os
import re
import subprocess
from pathlib import Path

import pytest

# pylint: disable=missing-function-docstring

ROOT = Path(__file__).parent.parent
SCRIPT = ROOT / "scripts" / "pr-changes.sh"
JOBS = ("build", "native", "replica", "webmail", "bridge")


def asked(out: str) -> dict[str, str]:
    return dict(line.split("=", 1) for line in out.splitlines())


def decide(*files: str) -> dict[str, str]:
    return asked(
        subprocess.run(
            [SCRIPT], input="\n".join(files), capture_output=True, text=True, check=True
        ).stdout
    )


def needed_by(asks: dict[str, str]) -> set[str]:
    return {job for job in JOBS if asks[job] == "true"}


def jobs(*files: str) -> set[str]:
    """The jobs the files need"""
    return needed_by(decide(*files))


@pytest.mark.parametrize(
    "files",
    [
        ["docker/.env"],
        ["docker/Dockerfile.base", "src/main.cpp"],
        ["scripts/build_wasm_docker.sh"],
        ["scripts/make-release-zip.sh"],
        [".dockerignore"],
        ["docs/design.md", "docker/.env"],
    ],
)
def test__a_toolchain_change_gets_the_reproducible_build(files: list[str]) -> None:
    asks = decide(*files)
    assert asks["toolchain"] == "true"
    assert needed_by(asks) == set(JOBS)


@pytest.mark.parametrize(
    "files",
    [
        ["src/main.cpp"],
        ["requirements.txt"],
        ["webmail/docker/x.ts"],
        ["scripts/build_wasm_docker.sh.bak"],
        ['"docs/a\\nb.md"'],
        [],
    ],
)
def test__other_changes_do_not(files: list[str]) -> None:
    assert decide(*files)["toolchain"] == "false"


@pytest.mark.parametrize(
    "files", [["docs/design.md", "README.md"], ["docker/README.md"]]
)
def test__only_docs_skips_the_tests_and_the_build(files: list[str]) -> None:
    assert decide(*files) == {job: "false" for job in (*JOBS, "toolchain")}


@pytest.mark.parametrize(
    "files, needed",
    [
        (["test/canister/test_mailbox.py"], {"build", "replica"}),
        (["test/canister/test_outbox.py", "docs/x.md"], {"build", "replica"}),
        (["docs/upgrade-guide.md"], {"build", "replica"}),
        (["docs/setup-guide.md"], set()),
        (["webmail/src/Inbox.tsx"], {"build", "webmail"}),
        (["webmail/e2e/basics.spec.ts", "webmail/package.json"], {"build", "webmail"}),
        (["bridge/lib/Relay.mo"], {"bridge"}),
        (["test/bridge/relay.test.ts"], {"bridge"}),
        (
            ["test/canister/test_check.py", "webmail/src/App.tsx"],
            {"build", "replica", "webmail"},
        ),
    ],
)
def test__an_area_runs_only_its_own_jobs(files: list[str], needed: set[str]) -> None:
    assert jobs(*files) == needed


@pytest.mark.parametrize(
    "files",
    [
        # The backend's Candid interface, which the webmail and its tests share
        ["webmail/src/idl.ts"],
        ["webmail/src/App.tsx", "src/main.cpp"],
        ["test/canister/test_check.py", "test/test_charsets.py"],
        ["test/canister.py"],
        ["webmail"],
        ["Makefile"],
        [".github/workflows/cicd.yml"],
        ["scripts/pr-changes.sh"],
        ["icp.yaml"],
        ['"webmail/a\\nb.ts"'],
        [],
    ],
)
def test__a_path_no_area_claims_runs_every_job(files: list[str]) -> None:
    assert jobs(*files) == set(JOBS)


def test__the_workflow_gates_a_job_on_each_output() -> None:
    workflow = (ROOT / ".github" / "workflows" / "cicd.yml").read_text()
    for name in (*JOBS, "toolchain"):
        assert re.search(rf"needs\.changes\.outputs\.{name} == 'true'", workflow), name


def workflow_jobs() -> dict[str, str]:
    workflow = (ROOT / ".github" / "workflows" / "cicd.yml").read_text()
    parts = re.split(
        r"^  ([\w-]+):\n", workflow.split("\njobs:\n")[1], flags=re.MULTILINE
    )
    return dict(zip(parts[1::2], parts[2::2]))


def test__the_required_check_needs_every_job() -> None:
    gate = workflow_jobs()["all-checks"]
    assert "if: ${{ always() }}" in gate
    needs = re.search(r"^    needs: \[(.*)\]$", gate, re.MULTILINE)
    assert needs
    # passed only marks the tree, after the jobs it needs passed
    assert set(needs[1].split(", ")) == set(workflow_jobs()) - {"all-checks", "passed"}


@pytest.mark.parametrize(
    "results, passes",
    [
        (["success", "success"], True),
        (["success", "skipped"], True),
        (["success", "failure"], False),
        (["cancelled", "skipped"], False),
        ([], False),
    ],
)
def test__the_required_check_fails_with_a_job(results: list[str], passes: bool) -> None:
    script = workflow_jobs()["all-checks"].split("run: |\n")[1]
    needs = {f"job-{i}": {"result": result} for i, result in enumerate(results)}
    result = subprocess.run(
        ["bash", "-e", "-c", script],
        env={**os.environ, "NEEDS": json.dumps(needs)},
        capture_output=True,
        text=True,
        check=False,
    )
    assert result.returncode == (0 if passes else 1), result.stderr


def test__a_name_that_is_not_utf8_is_read_as_text() -> None:
    out = subprocess.run(
        [SCRIPT], input=b"docker/\xff\n", capture_output=True, check=True
    ).stdout
    assert b"toolchain=true" in out


def test__between_two_revisions_a_rename_counts_under_both_names(
    tmp_path: Path,
) -> None:
    def git(*args: str) -> str:
        return subprocess.run(
            ["git", "-C", str(tmp_path), *args],
            check=True,
            capture_output=True,
            text=True,
        ).stdout.strip()

    git("init", "-q")
    for name in ("src/code.cpp", "docs/notes.md"):
        (tmp_path / name).parent.mkdir(exist_ok=True)
        (tmp_path / name).write_text(name)
    git("add", ".")
    git("-c", "user.name=t", "-c", "user.email=t@example.com", "commit", "-qm", "a")
    git("mv", "src/code.cpp", "docs/code.cpp")
    (tmp_path / "docs" / "notes.md").write_text("changed")
    git("add", "docs/notes.md")
    tree = git("write-tree")

    def between(old: str, new: str) -> set[str]:
        out = subprocess.run(
            [SCRIPT, old, new],
            cwd=tmp_path,
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            check=True,
        ).stdout
        return needed_by(asked(out))

    assert between("HEAD", tree) == set(JOBS)
    git("mv", "docs/code.cpp", "src/code.cpp")
    assert not between("HEAD", git("write-tree"))


@pytest.mark.parametrize("args", [["HEAD"], ["HEAD^", "HEAD", "x"]])
def test__a_wrong_number_of_revisions_is_refused(args: list[str]) -> None:
    # Not names from stdin, which a terminal would wait on
    result = subprocess.run(
        [SCRIPT, *args],
        input="src/main.cpp",
        capture_output=True,
        text=True,
        check=False,
    )
    assert result.returncode == 2
    assert not result.stdout
