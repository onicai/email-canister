"""The creator (creator/), on a local network of its own (manager_group.py), with
the manager and the real backend and webmail: from an order to the first mail,
and what goes wrong on the way.

$ make build-test-all build-managers-test build-webmail
$ pytest --network=local --identity=$TEST_IDENTITY test/canister/test_creator.py
"""

# pylint: disable=missing-function-docstring, redefined-outer-name, unused-import, unused-argument

import hashlib
import re
from functools import partial
from itertools import count
from typing import Iterator, Optional, Sequence

import pytest

from .manager_group import (
    CREATOR,
    MANAGER,
    WEBSITE,
    Group,
    called,
    given_to_me,
    going_on,
    group,
    listed,
    passed,
    real,
)
from .support import ROOT, candid_blob, records, request, text, wait_until
from .test_mailbox import MAILBOX_CALLS, NOBODY, USER_A, USER_B, principal_of

RELEASE = "3.1.1"
WASM = ROOT / "build" / "creator-test.wasm"
CODES = count(1)
PAGE = "(record { before = null; limit = 100 : nat64 })"


def wanted(
    code: str,
    website: Optional[str] = None,
    mail_domain: str = "example.com",
    addresses: Sequence[str] = ("mail.example.com",),
) -> str:
    """The argument of an order"""
    claim = candid_blob(hashlib.sha256(code.encode()).digest())
    named = "; ".join(f'"{each}"' for each in addresses)
    where = f'opt "{website}"' if website is not None else "null"
    return (
        f'(record {{ mail_domain = "{mail_domain}"; addresses = vec {{ {named} }}; '
        f'website = {where}; claim_hash = blob "{claim}" }})'
    )


def new_code() -> str:
    return f"the code of order {next(CODES)}"


def settings(per_day: int, *operators: str) -> str:
    who = "; ".join(f'principal "{each}"' for each in operators)
    return f"record {{ operators = vec {{ {who} }}; per_day = {per_day} : nat64 }}"


def allow(group: Group, person: str, deployments: int, who: str = "") -> None:
    argument = f'(principal "{principal_of(person)}", {deployments} : nat64)'
    called(group, CREATOR, "allow", argument, who)


def fail(group: Group, how: str, lost: int = 3600) -> None:
    called(group, CREATOR, "dev_fail", f'("{how}", {lost} : nat64)')


def newest(group: Group) -> str:
    """The newest order, as an operator sees it"""
    return records(called(group, CREATOR, "orders", PAGE))[0]


def order_ended(group: Group) -> str:
    def over() -> bool:
        group.ask("wake")
        return "ended_ns = opt" in newest(group)

    wait_until(over, "the order's end", 900)
    return text(newest(group), "step")


def part(order: str, name: str) -> str:
    found = re.search(rf'\b{name} = opt principal "([^"]+)"', order)
    return found.group(1) if found else ""


def made(group: Group) -> int:
    """How many canisters the creator has made since the installation"""
    return called(group, CREATOR, "events", PAGE).count(": made ")


def at_group(group: Group, reached: int) -> bool:
    return group.group_reached() == reached


def install(group: Group, mode: str) -> None:
    """With nobody on its list"""
    first = f'(record {{ manager = principal "{group.ids[MANAGER]}"; settings = '
    group.run(
        *("canister", "install", CREATOR, "--mode", mode, "--yes"),
        *("--wasm", str(WASM), "--args", f"{first}{settings(100)} }})"),
    )


@pytest.fixture(scope="module")
def creator(group: Group) -> str:
    """The creator, and a release that people confirmed for everyone"""
    # Its first cycles are enough for one canister
    group.run(
        *("canister", "create", CREATOR, "--subnet", group.apps[1]),
        *("--cycles", "6t"),
    )
    status = group.run("canister", "status", CREATOR, "--id-only")
    group.ids[CREATOR] = status.strip().splitlines()[-1]
    install(group, "install")
    one = f'opt principal "{group.ids[CREATOR]}"'
    group.change(creator=one, new_per_day="100 : nat64")
    group.approve(real("backend", RELEASE), RELEASE, real("webmail", RELEASE))
    for reached in (1, 2):
        wait_until(partial(at_group, group, reached), f"group {reached}")
        group.confirm(RELEASE, reached)
    return CREATOR


@pytest.fixture(autouse=True)
def nothing_fails(group: Group, creator: str) -> Iterator[None]:
    """Every test begins with calls that work, and with USER_A on the list"""
    fail(group, "")
    allow(group, USER_A, 1000)
    yield


@pytest.fixture(scope="module")
def funded(group: Group, creator: str) -> None:
    group.run("canister", "top-up", "--amount", "500t", CREATOR)


# Before all that are funded
def test__a_creator_without_cycles_waits_for_more(group: Group, creator: str) -> None:
    argument = wanted(new_code())
    called(group, CREATOR, "order", argument, USER_A)
    wait_until(lambda: "too few cycles" in newest(group), "the creator to run short")
    order = newest(group)
    assert part(order, "backend") and not part(order, "webmail")
    # Whoever ordered does not read why
    mine = called(group, CREATOR, "my_orders", who=USER_A)
    assert part(order, "backend") in mine and "note = null" in mine
    group.run("canister", "top-up", "--amount", "10t", CREATOR)
    assert order_ended(group) == "done"
    assert made(group) == 2


@pytest.mark.usefixtures("funded")
def test__from_the_order_to_the_first_mail(group: Group, creator: str) -> None:
    code, before = new_code(), made(group)
    argument = wanted(code, website=WEBSITE)
    called(group, CREATOR, "order", argument, USER_A)
    # Asked twice, made once
    called(group, CREATOR, "order", argument, USER_A)
    assert order_ended(group) == "done"
    assert made(group) == before + 3
    order = newest(group)
    backend, webmail, domain = (
        part(order, name) for name in ("backend", "webmail", "domain")
    )
    assert backend in called(group, CREATOR, "order", argument, USER_A)
    # What the manager has to upgrade from now on
    here = listed(group, webmail)
    assert all(each in here for each in (backend, webmail, domain))
    passed(group, backend, real("backend", RELEASE))
    # Each has the cycles for its first upgrade left, and can be upgraded
    assert not group.paused()

    # The person who ordered opens the link
    called(group, backend, "claim_admin", f'("{code}")', USER_A)
    principal_of(USER_B)  # makes the identity
    refused = group.call(backend, "claim_admin", f'("{code}")', USER_B)
    assert "this link does not work" in refused
    reader = f'opt principal "{principal_of(USER_A)}"'
    called(
        group,
        backend,
        "admin_create_mailbox",
        f'(record {{ local = "alice"; quota_bytes = null; first_member = {reader} }})',
        USER_A,
    )
    # Only the gateway and a controller may deliver, and a test is no gateway
    given_to_me(group, backend)
    mail = request("The first mail", domain="example.com")
    assert "Ok" in called(group, backend, "smtp_request", mail)

    page = f'("alice", {MAILBOX_CALLS["mail_list"].strip()[1:]}'

    def arrived() -> bool:
        return "The first mail" in called(group, backend, "mail_list", page, USER_A)

    wait_until(arrived, "the first mail")
    info = called(group, webmail, "info")
    assert backend in info and '"mail.example.com"' in info


@pytest.mark.usefixtures("funded")
@pytest.mark.parametrize(
    "how, lost",
    [
        ("refuse", 3600),  # the first canister
        ("ok refuse refuse", 3600),  # the second one
        ("ok ok refuse", 3600),  # the manager
        ("ok ok trap", 20),
    ],
)
def test__a_call_that_fails_is_made_again(
    group: Group, creator: str, how: str, lost: int
) -> None:
    before = made(group)
    fail(group, how, lost)
    called(group, CREATOR, "order", wanted(new_code()), USER_A)
    assert order_ended(group) == "done", newest(group)
    assert made(group) == before + 2


@pytest.mark.usefixtures("funded")
@pytest.mark.parametrize("how, step", [("trap", "backend"), ("ok trap", "webmail")])
def test__a_lost_answer_makes_no_second_canister(
    group: Group, creator: str, how: str, step: str
) -> None:
    before, code = made(group), new_code()
    fail(group, how, 20)
    called(group, CREATOR, "order", wanted(code), USER_A)
    assert order_ended(group) == "failed"
    assert f"the answer about its {step} canister was lost" in newest(group)
    assert made(group) == before + how.count("ok")
    # Nor when it is ordered again, and the manager was never asked
    again = called(group, CREATOR, "order", wanted(code), USER_A)
    assert text(again, "step") == "failed"
    assert not part(newest(group), "webmail")


@pytest.mark.usefixtures("funded")
def test__a_manager_that_refuses_is_asked_again(group: Group, creator: str) -> None:
    group.change(new_per_day="0 : nat64")
    before = made(group)
    called(group, CREATOR, "order", wanted(new_code()), USER_A)
    wait_until(lambda: "the limit of new" in newest(group), "the manager's refusal")
    assert "ended_ns = null" in newest(group)
    # The orders go on where they were after an upgrade of the creator
    group.run("canister", "stop", CREATOR)
    group.run(
        *("canister", "install", CREATOR, "--mode", "upgrade", "--yes"),
        *("--wasm", str(WASM)),
    )
    group.run("canister", "start", CREATOR)
    group.change(new_per_day="100 : nat64")
    assert order_ended(group) == "done"
    assert made(group) == before + 2


def test__who_may_do_what(group: Group, creator: str) -> None:
    operator = principal_of(USER_B)
    called(group, CREATOR, "change_settings", f"({settings(100, operator)})")
    argument = wanted(new_code())

    def refused(why: str, method: str, given: str, who: str) -> None:
        output = group.call(CREATOR, method, given, who)
        assert "Failed call" in output and why in output, output

    person = f'(principal "{principal_of(NOBODY)}", 1 : nat64)'
    for who in (NOBODY, "anonymous"):
        refused("not on the list", "order", argument, who)
        refused("not on the list", "allow", person, who)
        refused("not on the list", "change_settings", f"({settings(1)})", who)
        assert "id = " not in called(group, CREATOR, "my_orders", who=who)
    # Who may order decides nothing else, and sees nobody else's
    refused("controllers and operators only", "allow", person, USER_A)
    for method, given in (("orders", PAGE), ("events", PAGE), ("people", "()")):
        refused("controllers and operators only", method, given, USER_A)
        called(group, CREATOR, method, given, USER_B)
    # An operator lets people order, and changes no settings
    refused("controllers only", "change_settings", f"({settings(1)})", USER_B)
    refused("controllers only", "change_settings", f"({settings(1)})", USER_A)
    allow(group, NOBODY, 1, USER_B)
    listed_people = called(group, CREATOR, "people", who=USER_B)
    assert principal_of(NOBODY) in listed_people
    called(group, CREATOR, "change_settings", f"({settings(100)})")
    refused("not on the list", "allow", person, USER_B)
    refused(
        "cannot be an operator", "change_settings", f"({settings(1, '2vxsx-fae')})", ""
    )
    refused("at most 100", "change_settings", f"({settings(101)})", "")
    status = called(group, CREATOR, "status", who="anonymous")
    assert group.ids[MANAGER] in status and "per_day = 100" in status


@pytest.mark.usefixtures("funded")
def test__what_is_no_order(group: Group, creator: str) -> None:
    before = made(group)

    def refused(why: str, argument: str, who: str = USER_A) -> None:
        output = group.call(CREATOR, "order", argument, who)
        assert "Failed call" in output and why in output, output

    # Whatever the manager would refuse, before anything is made for it
    refused("a mail domain like", wanted(new_code(), mail_domain="example"))
    refused("be under icp0.io", wanted(new_code(), mail_domain="a.icp0.io"))
    refused("under the mail domain", wanted(new_code(), addresses=["mail.example.org"]))
    refused("a website like", wanted(new_code(), website="http://example.com"))
    refused("a website like", wanted(new_code(), website="https://example.com"))
    refused("a website like", wanted(new_code(), website=""))
    short = wanted(new_code())
    refused("32 bytes", re.sub(r'blob "[^"]*"', 'blob "x"', short))
    # Not more than a person may
    allow(group, NOBODY, 1)
    code = new_code()
    called(group, CREATOR, "order", wanted(code), NOBODY)
    refused("all the deployments", wanted(new_code()), NOBODY)
    # The code names the order: not another one, and not of somebody else
    refused(
        "was for another order",
        wanted(code, mail_domain="example.org", addresses=[]),
        NOBODY,
    )
    refused("was for another order", wanted(code))
    assert text(called(group, CREATOR, "order", wanted(code), NOBODY), "mail_domain")
    assert order_ended(group) == "done"
    # Nor more than a day's
    called(group, CREATOR, "change_settings", f"({settings(1)})")
    refused("no more new deployments today", wanted(new_code()))
    called(group, CREATOR, "change_settings", f"({settings(100)})")
    assert made(group) == before + 2


@pytest.mark.usefixtures("funded")
def test__a_reinstalled_creator_uses_no_number_again(
    group: Group, creator: str
) -> None:
    called(group, CREATOR, "order", wanted(new_code()), USER_A)
    assert order_ended(group) == "done"
    # The manager still knows the numbers of that order and the earlier ones
    install(group, "reinstall")
    allow(group, USER_A, 1)
    called(group, CREATOR, "order", wanted(new_code()), USER_A)
    assert order_ended(group) == "done", newest(group)
