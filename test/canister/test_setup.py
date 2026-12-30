"""The settings that come with an installation and an upgrade, and the one-time
link that makes its first user an admin, on a local replica.

$ make build-test
$ icp network start -d
$ pytest --network=local --identity=$TEST_IDENTITY test/canister/test_setup.py

Reinstalls the email-canister-test canister, which erases its mail.
"""

# pylint: disable=missing-function-docstring, redefined-outer-name, unused-argument

import hashlib
import re

import pytest

from .support import CANISTER_NAME, OK, call, candid_blob, deliver, icp, run_icp
from .test_mailbox import USER_A, USER_B, principal_of
from .test_storage import upgrade

CODE = "0123456789abcdef0123456789abcdef"
HASH = hashlib.sha256(CODE.encode()).digest()
LINK = f'("{CODE}")'
NO_LINK = "this link does not work"
BRIDGE = "rrkah-fqaaa-aaaaa-aaaaq-cai"
OTHER_BRIDGE = "ryjl3-tyaaa-aaaaa-aaaba-cai"


def reinstall(identity: str, args: str = "", ok: bool = True) -> str:
    done = run_icp(
        *("deploy", CANISTER_NAME, "--mode", "reinstall", "--yes"),
        *(("--args", args) if args else ()),
        identity=identity,
    )
    output = done.stdout + done.stderr
    assert (done.returncode == 0) == ok, output
    return output


def settings_argument(
    domain: str = "Mail.Example",
    claim_hash: bytes = HASH,
    more: str = f'managed = opt true; bridge = opt principal "{BRIDGE}"',
) -> str:
    return (
        f'(record {{ domain = "{domain}"; '
        f'claim_hash = blob "{candid_blob(claim_hash)}"; {more} }})'
    )


def stored() -> str:
    return " ".join(call("admin_settings").split())


@pytest.fixture(scope="module", autouse=True)
def canister(network: str, identity: str) -> None:
    for user in (USER_A, USER_B):
        principal_of(user)  # which creates the identity
    reinstall(identity)
    icp("canister", "top-up", "--amount", "20t", CANISTER_NAME, identity=identity)


def test__an_installation_without_an_argument_starts_empty(identity: str) -> None:
    reinstall(identity)
    settings = stored()
    assert 'domain = ""' in settings and "bridge = null" in settings
    assert "managed = false" in settings
    assert NO_LINK in call("claim_admin", LINK, USER_A)


def test__an_installation_brings_its_settings_and_its_link(identity: str) -> None:
    reinstall(identity, settings_argument())
    settings = stored()
    assert 'domain = "mail.example"' in settings
    assert f'bridge = opt principal "{BRIDGE}"' in settings
    assert "managed = true" in settings
    # Its admins hear of no newer release
    call("dev_release_set", '("99.0.0")')
    assert "latest_release = null" in call("mail_me")

    user = principal_of(USER_A)
    assert "is_admin = false" in call("mail_me", "()", USER_A)
    assert NO_LINK in call("claim_admin", '("a guess")', USER_A)
    # Not while an upgrade is checked, as going back would undo it
    call("dev_hold", "(600 : nat64)")
    assert "busy" in call("claim_admin", LINK, USER_A)
    call("upgrade_finish")
    # It is there after an upgrade too
    assert upgrade(identity) == ""
    assert call("claim_admin", LINK, USER_A) == "()"
    assert "is_admin = true" in call("mail_me", "()", USER_A)
    assert NO_LINK in call("claim_admin", LINK, USER_B)

    # Which is all that a new deployment needs to take mail
    mailbox = (
        '(record { local = "alice"; quota_bytes = null; '
        f'first_member = opt principal "{user}" }})'
    )
    assert call("admin_create_mailbox", mailbox, USER_A) == "()"
    assert re.search(OK, deliver("First finch", "<finch@sender.example>"))


def test__an_installation_can_leave_out_what_is_optional(identity: str) -> None:
    reinstall(identity, settings_argument(more=""))
    settings = stored()
    assert "bridge = null" in settings and "managed = false" in settings
    call("dev_release_set", '("99.0.0")')
    assert 'latest_release = opt "99.0.0"' in call("mail_me")


@pytest.mark.parametrize(
    "domain",
    [
        "",
        "example",
        ".example",
        "mail.example.",
        "mail..example",
        "-mail.example",
        "mail-.example",
        "mail_x.example",
        "https://mail.example",
        "mail.example/x",
        "m\u00e4il.example",
        "a" * 64 + ".example",
        "a." * 126 + "ab",
    ],
)
def test__a_domain_that_is_none_refuses_the_installation(
    identity: str, domain: str
) -> None:
    assert "not a domain" in reinstall(identity, settings_argument(domain), ok=False)


def test__a_hash_of_another_length_refuses_the_installation(identity: str) -> None:
    for claim_hash in (HASH[:31], HASH + b"\0"):
        told = reinstall(identity, settings_argument(claim_hash=claim_hash), ok=False)
        assert "32 bytes" in told
    # So does an argument that names no link at all
    reinstall(identity, '(record { domain = "mail.example" })', ok=False)


def test__an_installation_without_a_link_gets_one_later(identity: str) -> None:
    def renewed(code: str) -> str:
        claim = candid_blob(hashlib.sha256(code.encode()).digest())
        return call("claim_renew", f'(blob "{claim}")')

    reinstall(identity, settings_argument(claim_hash=b""))
    assert NO_LINK in call("claim_admin", '("")', USER_A)
    # Not while an upgrade is checked, as going back would undo it
    call("dev_hold", "(600 : nat64)")
    assert "busy" in renewed("one that comes too early")
    call("upgrade_finish")
    assert renewed("one that was lost") == "(true)"
    assert upgrade(identity) == ""
    assert renewed(CODE) == "(true)"
    assert NO_LINK in call("claim_admin", '("one that was lost")', USER_B)

    # Not where mail can be already
    assert (
        call(
            "admin_create_mailbox",
            '(record { local = "bob"; quota_bytes = null; first_member = null })',
        )
        == "()"
    )
    assert renewed("one for somebody else's mail") == "(false)"

    assert call("claim_admin", LINK, USER_A) == "()"
    assert renewed("one after the first admin") == "(false)"
    # Nor in a deployment that was installed without settings
    reinstall(identity)
    assert renewed(CODE) == "(false)"


def test__an_upgrade_changes_only_what_it_names(identity: str) -> None:
    reinstall(identity, settings_argument())
    before = stored()

    def upgraded(argument: str) -> str:
        assert upgrade(identity, args=argument, args_format="candid") == ""
        return stored()

    assert upgraded("(record { hold_seconds = 0 : nat64 })") == before
    after = upgraded(
        "(record { hold_seconds = 0 : nat64; managed = null; "
        f'bridge = opt principal "{OTHER_BRIDGE}" }})'
    )
    assert after == before.replace(BRIDGE, OTHER_BRIDGE) and after != before
    assert upgraded(
        "(record { hold_seconds = 0 : nat64; managed = opt false })"
    ) == after.replace("managed = true", "managed = false")
    # The link comes with an installation only
    assert upgraded(
        "(record { hold_seconds = 0 : nat64; "
        f'claim_hash = blob "{candid_blob(b"x" * 32)}"; domain = "other.example" }})'
    ) == after.replace("managed = true", "managed = false")
    assert call("claim_admin", LINK, USER_A) == "()"


def test__a_refused_upgrade_changes_nothing(identity: str) -> None:
    reinstall(identity, settings_argument())
    before = stored()
    for argument in (
        "(record { hold_seconds = 1801 : nat64; managed = opt false })",
        "(record { managed = opt false })",
    ):
        assert upgrade(identity, args=argument, args_format="candid") != ""
        assert stored() == before
