"""The official cycles of a deployment and the others, on a local replica whose
network does the counting. The rules one by one are native tests
(native/test_cycles.cpp).

$ make build-test build-webmail build-relay-stub
$ icp network start -d
$ pytest --network=local --identity=$TEST_IDENTITY test/canister/test_top_ups.py

Reinstalls the email-canister-test and relay_stub canisters, which erases their
state.
"""

# pylint: disable=missing-function-docstring, redefined-outer-name

import re
import time
from typing import Iterator, NamedTuple

import pytest

from .support import (
    CANISTER_NAME,
    ROOT,
    add_mailbox,
    call,
    canister_id,
    deliver,
    icp,
    icp_any,
    number,
    wait_until_drained,
)
from .test_mailbox import USER_A, principal_of
from .test_outbox import STUB, stub
from .test_setup import reinstall, settings_argument
from .test_storage import upgrade
from .test_webmail_canister import settings

T = 10**12
# What the first report lets through once, on a subnet of 13 nodes
FREE = T // 4
# Calls and storage in between, and what the network counts a little later
NEAR = T // 50


class Paid(NamedTuple):
    """What the payer gets back, and is told"""

    back: int
    excess: int
    problem: str


class Deployment(NamedTuple):
    """The canisters of a deployment that somebody else pays for"""

    own: str
    payer: str
    receiver: str
    identity: str

    def report(self, total: int = 0, cycles: int = 0) -> Paid:
        told = stub("stub_pay", f'(principal "{self.own}", {total}, {cycles})')
        found = re.search(r"back: (\d+); excess: (\w+); problem: ([^\"]*)", told)
        assert found, told
        excess = -1 if found[2] == "none" else int(found[2])
        return Paid(int(found[1]), excess, found[3])

    def cycles(self, canister: str) -> int:
        status = icp("canister", "status", canister, identity=self.identity)
        found = re.search(r"\n\s*Cycles: ([\d_,]+)", status)
        assert found, status
        return int(re.sub(r"\D", "", found[1]))

    def top_up(self, amount: str) -> None:
        """What anyone can do"""
        icp(
            *("canister", "top-up", CANISTER_NAME, "--amount", amount),
            identity=self.identity,
        )


def created(identity: str, how: str = "") -> str:
    told = stub("stub_create", f'(principal "{principal_of(identity)}", "{how}")')
    found = re.search(r'"([\w-]+-cai)"', told)
    assert found, told
    return found[1]


@pytest.fixture(scope="module")
def deployment(network: str, identity: str) -> Deployment:
    assert network == "local"
    icp("deploy", STUB, "--mode", "reinstall", "--yes", identity=identity)
    icp("canister", "top-up", STUB, "--amount", "20t", identity=identity)
    payer = canister_id(STUB, identity)
    receiver = created(identity)
    reinstall(
        identity,
        settings_argument(
            more=f'managed = opt true; payer = opt principal "{payer}"; '
            f'excess_to = opt principal "{receiver}"'
        ),
    )
    made = Deployment(canister_id(CANISTER_NAME, identity), payer, receiver, identity)
    made.top_up("20t")
    call("dev_cycles_apart", "(0 : nat64)")
    return made


@pytest.fixture(scope="module")
def counting(deployment: Deployment) -> Iterator[Deployment]:
    """One that is its own controller, which the network asks for"""
    controllers = ("canister", "settings", "update", CANISTER_NAME, "-f")
    icp(
        *(*controllers, "--add-controller", deployment.own),
        identity=deployment.identity,
    )
    yield deployment
    # For the next run on this network, as a reinstall keeps the controllers
    icp(
        *(*controllers, "--remove-controller", deployment.own),
        identity=deployment.identity,
    )


@pytest.mark.usefixtures("deployment")
def test__only_the_payer_reports() -> None:
    told = call("add_cycles", "(record { total = 0; top_up_url = null })")
    assert "only the canister that pays for this deployment" in told


def test__it_says_that_it_cannot_count(deployment: Deployment) -> None:
    told = deployment.report()
    assert told.excess == -1 and "controller" in told.problem, told


def test__ninety_percent_of_a_direct_top_up_goes(counting: Deployment) -> None:
    deployment = counting
    assert deployment.report() == Paid(0, 0, "")
    before = deployment.cycles(deployment.receiver)

    # Official: all of it stays, whatever the deployment does meanwhile
    assert deployment.report(3 * T, 3 * T) == Paid(0, 0, "")
    assert deployment.report(3 * T, 3 * T) == Paid(3 * T, 0, "")
    add_mailbox("alice", principal_of(USER_A))
    for i in range(3):
        deliver(f"finch {i}", f"<f{i}@s.example>", to="alice", body=b"x" * 300_000)
    wait_until_drained()
    assert deployment.report(3 * T) == Paid(0, 0, "")
    assert deployment.report(3 * T) == Paid(0, 0, "")
    assert deployment.cycles(deployment.receiver) <= before

    deployment.top_up("2t")
    came_in = 2 * T - FREE
    seen = deployment.report(3 * T)
    assert abs(seen.excess - came_in) < NEAR and not seen.problem, seen
    assert deployment.cycles(deployment.receiver) <= before
    assert not upgrade(deployment.identity)
    call("dev_cycles_apart", "(0 : nat64)")
    # An upgrade forgets what the report before it saw
    seen = deployment.report(3 * T)
    assert abs(seen.excess - came_in) < NEAR and not seen.problem, seen
    taken = deployment.report(3 * T)
    assert taken.excess < NEAR and not taken.problem, taken
    got = deployment.cycles(deployment.receiver) - before
    assert abs(got - came_in * 9 // 10) < NEAR, got

    # The rest stays, and nothing goes twice
    deployment.report(3 * T)
    deployment.report(3 * T)
    assert deployment.cycles(deployment.receiver) - before <= got


def test__what_the_cycles_went_to(counting: Deployment) -> None:
    def used(name: str) -> int:
        assert not counting.report(3 * T).problem
        told = call("admin_cycles")
        assert "days_left = null" in told, told  # nothing to go by yet
        return number(told[told.index("used = ") :], name)

    # The first of a new count is the day's reading, and all counts from there
    call("set_payer", "(record { payer = null; excess_to = null })")
    named = f'payer = opt principal "{counting.payer}"; excess_to = null'
    call("set_payer", f"(record {{ {named} }})")
    assert used("received") == 0
    add_mailbox("bob", principal_of(USER_A))
    for i in range(3):
        deliver(f"wren {i}", f"<w{i}@s.example>", to="bob", body=b"x" * 300_000)
    wait_until_drained()
    assert used("received") == 3
    # Some of it for each mail, and never more than the network counted
    assert T // 10_000 < used("receiving") < used("total")
    # The network takes the cost of storage every so many seconds
    until = time.monotonic() + 60
    while not (storage := used("storage")) and time.monotonic() < until:
        time.sleep(1)
    assert storage > 0


@pytest.mark.parametrize("frozen", [T, 7 * T // 2], ids=["low", "out"])
def test__a_webmail_that_runs_low_gets_cycles(
    frozen: int, counting: Deployment
) -> None:
    """It has 3T, of which it cannot use so much, or nothing at all until then"""
    deployment = counting
    webmail = created(deployment.identity)
    icp(
        *("canister", "install", webmail, "--mode", "install", "--yes"),
        *("--wasm", str(ROOT / "build" / "webmail.wasm")),
        *("--args", settings(backend=f'principal "{deployment.own}"')),
        identity=deployment.identity,
    )
    before = deployment.cycles(webmail)
    status = icp("canister", "status", webmail, identity=deployment.identity)
    found = re.search(r"Idle cycles burned per day: ([\d_,]+)", status)
    assert found, status
    threshold = frozen * 86_400 // int(re.sub(r"\D", "", found[1]))
    icp(
        *("canister", "settings", "update", webmail, "-f"),
        *("--freezing-threshold", str(threshold)),
        identity=deployment.identity,
    )
    # The first report of a new count is the day's
    become = f'payer = opt principal "{deployment.payer}"; excess_to = null'
    call("set_payer", "(record { payer = null; excess_to = null })")
    ids = (
        f'(record {{ hold_seconds = 0 : nat64; webmail = opt principal "{webmail}" }})'
    )
    assert not upgrade(deployment.identity, args=ids, args_format="candid")
    call("set_payer", f"(record {{ {become} }})")
    assert deployment.report(3 * T) == Paid(0, 0, "")
    got = deployment.cycles(webmail) - before
    assert abs(got - T) < NEAR, got
    assert f'canister = principal "{webmail}"' in call("admin_cycles")
    assert deployment.report(3 * T) == Paid(0, 0, "")
    assert deployment.cycles(webmail) - before <= got
    # Nobody else is told what it has
    told = icp_any(
        *("canister", "call", webmail, "cycles", "()", "--query"),
        identity=deployment.identity,
    )
    assert "the backend only" in told, told


def test__a_report_waits_while_an_upgrade_is_checked(deployment: Deployment) -> None:
    call("dev_hold", "(600 : nat64)")
    told = stub("stub_pay", f'(principal "{deployment.own}", {4 * T}, {T})')
    assert "busy" in told, told
    call("upgrade_finish")
    # Refused whole: the same report still counts
    assert deployment.report(4 * T, T).back == 0


def test__another_payer(deployment: Deployment) -> None:
    named = f'(record {{ payer = opt principal "{deployment.own}"; excess_to = null }})'
    call("set_payer", named)
    told = stub("stub_pay", f'(principal "{deployment.own}", {4 * T}, 0)')
    assert "only the canister that pays for this deployment" in told


def test__one_that_was_its_owners_again_starts_a_new_count(
    counting: Deployment,
) -> None:
    deployment = counting

    def become(changed: str) -> None:
        argument = f"(record {{ hold_seconds = 0 : nat64; {changed} }})"
        assert not upgrade(deployment.identity, args=argument, args_format="candid")

    receiver = f'excess_to = opt principal "{deployment.receiver}"'
    become(f'payer = opt principal "{deployment.payer}"; {receiver}')
    assert not deployment.report(4 * T).problem
    become("managed = opt false")
    deployment.top_up("2t")
    become("managed = opt true")
    told = stub("stub_pay", f'(principal "{deployment.own}", {4 * T}, 0)')
    assert "only the canister that pays for this deployment" in told
    become(f'payer = opt principal "{deployment.payer}"; {receiver}')
    assert deployment.report(4 * T) == Paid(0, 0, "")
