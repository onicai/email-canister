"""The check for a newer release, on a local replica: what it takes from
GitHub, one version fetched from there as the daily check fetches it, and what
mail_me then says. The test build asks only when a test does.

$ make build-test
$ icp network start -d
$ pytest --network=local --identity=$TEST_IDENTITY test/canister/test_release.py

Reinstalls the email-canister-test canister, which erases its mail.
"""

# pylint: disable=missing-function-docstring

import re
from typing import Iterator, Tuple

import pytest

from .support import CANISTER_NAME, ROOT, blob_of, call, candid_blob, icp, number

# A tag's file never changes
OLD_RELEASE = (
    "https://raw.githubusercontent.com/onicai/email-canister/v1.2.3/version.txt"
)


@pytest.fixture(scope="module", autouse=True)
def canister(network: str, identity: str) -> None:
    # pylint: disable=unused-argument
    icp("deploy", CANISTER_NAME, "--mode", "reinstall", "--yes", identity=identity)
    icp("canister", "top-up", "--amount", "20t", CANISTER_NAME, identity=identity)


@pytest.fixture(name="known")
def known_fixture() -> Iterator[None]:
    yield
    call("dev_release_set", '("")')


def transformed(status: int, body: bytes) -> Tuple[int, str]:
    output = call(
        "release_transform",
        f"(record {{ response = record {{ status = {status} : nat; "
        'headers = vec { record { name = "Date"; value = "now" } }; '
        f'body = blob "{candid_blob(body)}" }}; context = blob "" }})',
    )
    assert "headers = vec {}" in output
    return number(output, "status"), blob_of(output, "body").decode()


@pytest.mark.parametrize("version", ["1.3.0", "0.0.1", "10.200.3000"])
def test__a_full_release_is_taken(version: str) -> None:
    assert transformed(200, version.encode() + b"\n") == (200, version)
    assert transformed(200, version.encode()) == (200, version)
    assert transformed(404, version.encode()) == (404, "")


@pytest.mark.parametrize(
    "body",
    [
        b"",
        b"\n",
        b"1.3.0rc1\n",
        b"1.3.0-rc1",
        b"v1.3.0",
        b"1.3",
        b"1.3.0.1",
        b"1..0",
        b".3.0",
        b"1.3.",
        b"1.3.0\n\n",
        b"1.3.0\r\n",
        b" 1.3.0",
        b"1.3.00000",
        b"1.3.0\0",
        b"<a href=x>1.3.0</a>",
        b"\xff1.3.0",
        b"404: Not Found",
    ],
)
def test__anything_else_is_not(body: bytes) -> None:
    assert transformed(200, body) == (404, "")


def test__a_version_is_fetched_from_github() -> None:
    # GitHub or the network may fail once; the daily check asks again, too
    found = ""
    for _ in range(3):
        found = call("dev_release_fetch", f'("{OLD_RELEASE}")')
        if "1.2.3" in found:
            break
    assert '"1.2.3"' in found


def test__no_file_there_is_no_release() -> None:
    missing = OLD_RELEASE.replace("version.txt", "no-such-file")
    assert '""' in call("dev_release_fetch", f'("{missing}")')


@pytest.mark.usefixtures("known")
def test__mail_me_says_what_runs_and_what_is_newest() -> None:
    version = (ROOT / "version.txt").read_text(encoding="utf-8").strip()
    before = call("mail_me")
    assert f'backend_version = opt "{version}"' in before
    assert re.search(r"latest_release = null", before)
    call("dev_release_set", '("99.0.0")')
    assert 'latest_release = opt "99.0.0"' in call("mail_me")
