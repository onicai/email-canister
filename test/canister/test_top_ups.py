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
# While a call runs, the network holds back what it may cost, about 0.04T, so a
# canister sees a balance of its own that much lower
HELD = T // 10


class Paid(NamedTuple):
    """What the payer gets back, and is told"""

    back: int
    came_in: int
    problem: str


class Returned(NamedTuple):
    """What the payer is told of cycles that it asks back, and got"""

    sent: int
    got: int
    returned: int
    problem: str


class Deployment(NamedTuple):
    """The canisters of a deployment that somebody else pays for"""

    own: str
    payer: str
    identity: str

    def report(self, total: int = 0, cycles: int = 0) -> Paid:
        told = stub("stub_pay", f'(principal "{self.own}", {total}, {cycles})')
        found = re.search(r"back: (\d+); came in: (\w+); problem: ([^\"]*)", told)
        assert found, told
        came_in = -1 if found[2] == "none" else int(found[2])
        return Paid(int(found[1]), came_in, found[3])

    def take_back(self, number_of: int, cycles: int) -> Returned:
        told = stub(
            "stub_take_back", f'(principal "{self.own}", {number_of}, {cycles})'
        )
        found = re.search(
            r"sent: (\d+); got: (\d+); returned: (\d+); problem: ([^\"]*)", told
        )
        assert found, told
        return Returned(int(found[1]), int(found[2]), int(found[3]), found[4])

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


def created(identity: str) -> str:
    told = stub("stub_create", f'(principal "{principal_of(identity)}")')
    found = re.search(r'"([\w-]+-cai)"', told)
    assert found, told
    return found[1]


@pytest.fixture(scope="module")
def deployment(network: str, identity: str) -> Deployment:
    assert network == "local"
    icp("deploy", STUB, "--mode", "reinstall", "--yes", identity=identity)
    icp("canister", "top-up", STUB, "--amount", "20t", identity=identity)
    payer = canister_id(STUB, identity)
    reinstall(
        identity,
        settings_argument(more=f'managed = opt true; payer = opt principal "{payer}"'),
    )
    made = Deployment(canister_id(CANISTER_NAME, identity), payer, identity)
    made.top_up("20t")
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
    told = call("return_cycles", "(record { id = 1 : nat64; cycles = 1 })")
    assert "only the canister that pays for this deployment" in told


def test__it_says_that_it_cannot_count(deployment: Deployment) -> None:
    told = deployment.report()
    assert told.came_in == -1 and "controller" in told.problem, told
    # And so none go back
    back = stub("stub_take_back", f'(principal "{deployment.own}", 1, {T})')
    assert "no report could count the cycles yet" in back, back


def test__what_came_in_another_way_is_counted(counting: Deployment) -> None:
    deployment = counting
    assert deployment.report() == Paid(0, 0, "")

    # Official, whatever the deployment does meanwhile
    assert deployment.report(3 * T, 3 * T) == Paid(0, 0, "")
    assert deployment.report(3 * T, 3 * T) == Paid(3 * T, 0, "")
    add_mailbox("alice", principal_of(USER_A))
    for i in range(3):
        deliver(f"finch {i}", f"<f{i}@s.example>", to="alice", body=b"x" * 300_000)
    wait_until_drained()
    assert deployment.report(3 * T) == Paid(0, 0, "")

    deployment.top_up("2t")
    came_in = 2 * T - FREE
    seen = deployment.report(3 * T)
    assert abs(seen.came_in - came_in) < NEAR and not seen.problem, seen
    # All of it stays, and in the count too, also after an upgrade
    assert not upgrade(deployment.identity)
    seen = deployment.report(3 * T)
    assert abs(seen.came_in - came_in) < NEAR and not seen.problem, seen


def test__cycles_go_back_to_the_payer(counting: Deployment) -> None:
    deployment = counting
    before = deployment.report(3 * T).came_in
    own = deployment.cycles(deployment.own)

    first = deployment.take_back(5, 2 * T)
    assert first.sent == first.returned == 2 * T and not first.problem, first
    # Less what its own call cost
    assert abs(first.got - 2 * T) < HELD, first
    assert abs(own - deployment.cycles(deployment.own) - 2 * T) < NEAR

    # The same number sends nothing again, also after an upgrade
    again = deployment.take_back(5, 2 * T)
    assert again.sent == again.returned == 2 * T and again.got < HELD, again
    assert not upgrade(deployment.identity)
    again = deployment.take_back(5, 2 * T)
    assert again.sent == again.returned == 2 * T and again.got < HELD, again
    lower = stub("stub_take_back", f'(principal "{deployment.own}", 4, {T})')
    assert "the id is lower than the one before" in lower, lower

    # The network does not count them as used, so the count goes on
    seen = deployment.report(3 * T)
    assert abs(seen.came_in - before) < NEAR and not seen.problem, seen

    # More than there is: what the deployment needs stays, and at most 75T go in a
    # day. Which of the two is less depends on the tests before.
    reserve = number(call("admin_cycles"), "reserve")
    spare = deployment.cycles(deployment.own) - reserve - T // 10
    most = min(spare, 75 * T - first.sent)
    rest = deployment.take_back(6, 1000 * T)
    assert T < most - HELD < rest.sent <= most and not rest.problem, (rest, most)
    assert abs(rest.got - rest.sent) < HELD, rest
    assert deployment.cycles(deployment.own) > reserve
    assert deployment.take_back(7, T).sent < HELD
    deployment.top_up("20t")


def test__what_the_cycles_went_to(counting: Deployment) -> None:
    def used(name: str) -> int:
        assert not counting.report(3 * T).problem
        told = call("admin_cycles")
        assert "days_left = null" in told, told  # nothing to go by yet
        return number(told[told.index("used = ") :], name)

    # The first of a new count is the day's reading, and all counts from there
    call("set_payer", "(record { payer = null })")
    named = f'payer = opt principal "{counting.payer}"'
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


@pytest.mark.parametrize("frozen", [T, 5 * T // 2], ids=["low", "out"])
def test__a_webmail_that_runs_low_gets_cycles(
    frozen: int, counting: Deployment
) -> None:
    """It has 2T, of which it cannot use so much, or nothing at all until then"""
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
    become = f'payer = opt principal "{deployment.payer}"'
    call("set_payer", "(record { payer = null })")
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
    told = stub("stub_take_back", f'(principal "{deployment.own}", 100, {T})')
    assert "busy" in told, told
    call("upgrade_finish")
    # Refused whole: the same report still counts
    assert deployment.report(4 * T, T).back == 0


def test__another_payer(deployment: Deployment) -> None:
    named = f'(record {{ payer = opt principal "{deployment.own}" }})'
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

    become(f'payer = opt principal "{deployment.payer}"')
    assert not deployment.report(4 * T).problem
    become("managed = opt false")
    deployment.top_up("2t")
    become("managed = opt true")
    told = stub("stub_pay", f'(principal "{deployment.own}", {4 * T}, 0)')
    assert "only the canister that pays for this deployment" in told
    become(f'payer = opt principal "{deployment.payer}"')
    assert deployment.report(4 * T) == Paid(0, 0, "")
