"""The inspection of update calls before they are accepted, on a local replica:
whom it lets call each method, and what it tells the others.

$ make build-test
$ icp network start -d
$ pytest --network=local --identity=$TEST_IDENTITY test/canister/test_inspect.py

Reinstalls the email-canister-test canister, which erases its mail.
"""

# pylint: disable=missing-function-docstring, redefined-outer-name, unused-argument

import json
import os
import re
from typing import Any, Dict, List, Optional

import pytest

from .support import (
    CANISTER_NAME,
    DOMAIN,
    ICP_YAML_PATH,
    OK,
    add_mailbox,
    add_member,
    call,
    fake_principal,
    icp,
    mail,
    number,
    request,
)
from .test_calendar import status, token_of
from .test_mailbox import (
    DID,
    MAILBOX_CALLS,
    NO_MAILBOX,
    NOBODY,
    REFUSAL,
    USER_A,
    USER_B,
    USER_C,
    principal_of,
)
from .test_storage import upgrade
from .toolchain import call_canister_api

GATEWAY = "ttvgm-eefjs-h2pqz-huxqk-ld2c3-rcwbm-a2tik-35hex-pm2jn-l6glo-oae"
INTERNAL = "only this canister can call this method"
CONTROLLERS = "controllers only"

# Whom the inspection lets call each method, controllers aside, as what it
# tells the others. A new method goes in here too.
RULES = {
    **REFUSAL,
    **{method: NO_MAILBOX for method in MAILBOX_CALLS},
    "mail_me": NO_MAILBOX,
    "mail_background": NO_MAILBOX,
    "mail_background_set": NO_MAILBOX,
    "mail_theme": NO_MAILBOX,
    "mail_theme_set": NO_MAILBOX,
    "mail_swipes": NO_MAILBOX,
    "mail_swipes_set": NO_MAILBOX,
    "mail_openchat_set": NO_MAILBOX,
    "mail_agents": NO_MAILBOX,
    "mail_agent_rename": NO_MAILBOX,
    "mail_agent_add_mailbox": NO_MAILBOX,
    "mail_agent_remove_mailbox": NO_MAILBOX,
    "mail_agent_remove": NO_MAILBOX,
    "upgrade_health": CONTROLLERS,
    "set_payer": CONTROLLERS,
    # Called by the payer's canister, whose calls are not inspected
    "add_cycles": CONTROLLERS,
    "return_cycles": CONTROLLERS,
    "upgrade_finish": CONTROLLERS,
    "claim_renew": CONTROLLERS,
    "smtp_request": "unauthorized",
    "smtp_request_validate": "unauthorized",
    # Called by the bridge's canister, whose calls are not inspected
    "relay_report": CONTROLLERS,
    "outbox_pump": INTERNAL,
    "ingest_pump": INTERNAL,
    "ingest_move": INTERNAL,
    "ingest_process": INTERNAL,
    "ingest_merge": INTERNAL,
    "ingest_clean": INTERNAL,
    "ingest_upgrade_file": INTERNAL,
    # Called by the management canister, whose calls are not inspected
    "dkim_transform": CONTROLLERS,
    "release_transform": CONTROLLERS,
    "names_transform": CONTROLLERS,
    # Sent as a query; the update call after it is refused for what it asks
    "http_request": CONTROLLERS,
    "http_request_update": "",
    # Called by the webmail's canister, whose calls are not inspected
    "agent_request": "only the webmail's canister can call this method",
    # Refused for a code that does not work
    "claim_admin": "",
}
# In no .did
UNLISTED = ["__icpp_yield", "__icpp_timer", "no_such_method"]

LARGE = 1_900_000
# The IC's limit for an inspection
MAX_INSTRUCTIONS = 200_000_000


@pytest.fixture(scope="module")
def callers(network: str, identity: str) -> Dict[str, str]:
    """A principal of each kind of caller. The admin is a member of no mailbox,
    and the disabled one of a disabled mailbox only."""
    return {
        "controller": principal_of(identity),
        "gateway": GATEWAY,
        "admin": principal_of(NOBODY),
        "member": principal_of(USER_A),
        "disabled": principal_of(USER_C),
        "stranger": principal_of(USER_B),
        "anonymous": "2vxsx-fae",
    }


@pytest.fixture(scope="module", autouse=True)
def canister(network: str, identity: str, callers: Dict[str, str]) -> None:
    icp("deploy", CANISTER_NAME, "--mode", "reinstall", "--yes", identity=identity)
    icp("canister", "top-up", "--amount", "20t", CANISTER_NAME, identity=identity)
    call("admin_set_domain", f'("{DOMAIN}")')
    assert "error" not in add_mailbox("alice", callers["member"]).lower()
    assert "error" not in add_mailbox("closed", callers["disabled"]).lower()
    assert call("admin_set_disabled", '("closed", true)') == "()"
    assert call("admin_add_admin", f'(principal "{callers["admin"]}")') == "()"


def inspect(principal: str, methods: List[str], size: int = 0) -> str:
    names = "; ".join(f'"{method}"' for method in methods)
    blob = "\\00" * size
    return call(
        "dev_inspect", f'(principal "{principal}", vec {{ {names} }}, blob "{blob}")'
    )


def refusals(principal: str, methods: List[str], size: int = 0) -> Dict[str, str]:
    output = inspect(principal, methods, size)
    found = re.search(r"refusals = vec \{(.*?)\}", output, re.S)
    assert found, output[:500]
    told = re.findall(r'"([^"]*)"', found.group(1))
    assert len(told) == len(methods), output[:500]
    return dict(zip(methods, told))


def as_update(method: str, argument: str, identity: Optional[str] = None) -> str:
    """Calls the method by an update call, also when it is a query"""
    return call_canister_api(
        icp_yaml_path=ICP_YAML_PATH,
        canister_name=CANISTER_NAME,
        canister_method=method,
        canister_argument=argument,
        network="local",
        identity=identity,
        query=False,
    )


def feed_request(padding: int, token: str = "0" * 32) -> str:
    return (
        f'(record {{ method = "GET"; url = "/cal/{token}.ics"; headers = vec {{ '
        f'record {{ "X-Padding"; "{"x" * padding}" }} }}; body = blob "" }})'
    )


def balance(identity: str) -> int:
    shown: Any = json.loads(
        icp("canister", "status", CANISTER_NAME, "--json", identity=identity)
    )
    return int(str(shown["cycles"]).replace("_", ""))


def test__every_method_has_a_rule() -> None:
    service = DID.split("service :", 1)[1]
    methods = set(re.findall(r'^\s*"(\w+)"\s*:\s*\(', service, re.M))
    assert "smtp_request" in methods
    assert methods == set(RULES)


@pytest.mark.parametrize(
    "caller, lets",
    [
        ("controller", None),
        ("gateway", "unauthorized"),
        ("admin", "admins only"),
        ("member", NO_MAILBOX),
        ("disabled", ""),
        ("stranger", ""),
        ("anonymous", ""),
    ],
)
def test__a_caller_is_refused_the_methods_of_others(
    caller: str, lets: Optional[str], callers: Dict[str, str]
) -> None:
    want = {**RULES, **{method: CONTROLLERS for method in UNLISTED}}
    if lets is None:
        want = {method: "" for method in want}
    elif lets:
        want = {method: "" if why == lets else why for method, why in want.items()}
    assert refusals(callers[caller], list(want)) == want


def test__what_anyone_may_call_takes_a_small_argument(callers: Dict[str, str]) -> None:
    for method, most in (("http_request_update", 16 * 1024), ("claim_admin", 256)):
        assert refusals(callers["anonymous"], [method], most) == {method: ""}
        past = refusals(callers["anonymous"], [method], most + 1)
        assert past == {method: "the request is too large"}


def test__a_refused_call_is_not_accepted(identity: str) -> None:
    large = "x" * LARGE
    before = balance(identity)
    for caller in ("anonymous", USER_B):
        for method, argument, why in (
            ("smtp_request", request(body=b"x" * LARGE), "unauthorized"),
            ("admin_set_domain", f'("{large}")', "admins only"),
            ("mail_block", f'("alice", "{large}")', NO_MAILBOX),
            # A query, sent as an update call
            ("mail_cal_feed", f'("{large}")', NO_MAILBOX),
            ("mail_me", "()", NO_MAILBOX),
            ("http_request_update", feed_request(LARGE), "too large"),
            ("http_request_update", feed_request(0), "no such calendar feed"),
            ("claim_admin", f'("{large}")', "too large"),
            ("claim_admin", '("a guess")', "this link does not work"),
        ):
            assert why in as_update(method, argument, caller), method
    # Only a call it accepts costs the canister cycles
    accepted_none = before - balance(identity) < 200_000_000
    assert accepted_none, "the canister took a call that it refuses"


def test__those_who_may_call_are_accepted(callers: Dict[str, str]) -> None:
    assert re.search(OK, call("smtp_request", request(body=b"x" * LARGE)))
    assert "(true)" in mail("mail_block", "alice", '("a@b.example")', USER_A)
    name = f'(principal "{callers["stranger"]}", "Someone")'
    assert call("admin_set_name", name, NOBODY) == "()"
    assert callers["member"] in as_update("mail_me", "()", USER_A)
    # As a query, it still answers anyone
    assert callers["stranger"] in call("mail_me", "()", USER_B)
    token = token_of(mail("mail_cal_feed_reset", "alice", "()", USER_A))
    for padding in (0, 12_000):
        feed = feed_request(padding, token)
        assert status(as_update("http_request_update", feed, "anonymous")) == 200
    assert mail("mail_cal_feed_stop", "alice", "()", USER_A) == "()"
    gone = as_update("http_request_update", feed_request(0, token), "anonymous")
    assert "no such calendar feed" in gone


def test__a_change_of_members_counts_from_the_next_call(
    callers: Dict[str, str],
) -> None:
    block = '("c@d.example")'
    assert NO_MAILBOX in mail("mail_block", "alice", block, USER_B)
    assert add_member("alice", callers["stranger"]) == "()"
    assert "(true)" in mail("mail_block", "alice", block, USER_B)
    member = f'("alice", principal "{callers["stranger"]}")'
    assert call("admin_remove_member", member) == "()"
    assert NO_MAILBOX in mail("mail_block", "alice", block, USER_B)


def test__an_upgrade_keeps_the_rules(identity: str) -> None:
    assert upgrade(identity) == ""
    assert "(true)" in mail("mail_block", "alice", '("e@f.example")', USER_A)
    assert "admins only" in call("admin_set_domain", '("x.example")', "anonymous")


def test__an_inspection_stays_within_its_limit(capsys: object) -> None:
    """Last, as it leaves the registry with many mailboxes: a principal who is
    a member of 5,000, all disabled, makes the inspection read the most"""
    crowded = fake_principal(1)
    assert call("dev_seed_registry", f'(principal "{crowded}", 5_000 : nat64)') == "()"
    rows = []
    for label, caller, method, size in (
        ("a stranger's small call", fake_principal(2), "mail_send", 0),
        ("a stranger's 1.9 MB call", fake_principal(2), "mail_send", LARGE),
        ("a member of 5,000 disabled mailboxes", crowded, "mail_send", 0),
    ):
        output = inspect(caller, [method], size)
        assert NO_MAILBOX in output, output[:500]
        rows.append((label, number(output, "instructions")))
    table = "| Inspection of | Instructions |\n|---|---:|\n" + "".join(
        f"| {label} | {spent:,} |\n" for label, spent in rows
    )
    with capsys.disabled():  # type: ignore[attr-defined]
        print("\n" + table)
    summary = os.environ.get("GITHUB_STEP_SUMMARY")
    if summary:
        with open(summary, "a", encoding="utf-8") as out:
            out.write("\n" + table)
    for label, spent in rows:
        assert 0 < spent < MAX_INSTRUCTIONS // 2, f"{label}: {spent:,} instructions"
