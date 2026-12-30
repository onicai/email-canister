"""The creator (creator/), on a local network of its own (manager_group.py), with
the manager and the real backend and webmail: from an order to the first mail,
and what goes wrong on the way.

$ make build-test-all build-managers-test build-webmail
$ pytest --network=local --identity=$TEST_IDENTITY test/canister/test_creator.py
"""

# pylint: disable=missing-function-docstring, redefined-outer-name, unused-import, unused-argument

import hashlib
import json
import os
import re
from functools import partial
from itertools import count
from typing import Iterator, List

import pytest

from .manager_group import (
    CREATOR,
    MANAGER,
    Group,
    as_long,
    called,
    given_to_me,
    going_on,
    group,
    listed,
    passed,
    real,
)
from .support import ROOT, candid_blob, number, records, request, text, wait_until
from .test_mailbox import MAILBOX_CALLS, NOBODY, USER_A, USER_B, principal_of

RELEASE, NEXT = as_long("3.1.1"), as_long("3.1.2")
WASM = ROOT / "build" / "creator-test.wasm"
KEYS = count(1)
PAGE = "(record { before = null; limit = 100 : nat64 })"


def wanted(key: str, mail_domain: str = "example.com") -> str:
    """The argument of an order"""
    return f'(record {{ key = "{key}"; mail_domain = "{mail_domain}" }})'


def new_key() -> str:
    return f"order {next(KEYS)}"


def link(key: str, code: str) -> str:
    """The argument of new_link"""
    claim = candid_blob(hashlib.sha256(code.encode()).digest())
    return f'("{key}", blob "{claim}")'


def by_id(group: Group, method: str, who: str = "") -> str:
    """Calls it for the newest order"""
    return group.call(CREATOR, method, f"({number(newest(group), 'id')} : nat64)", who)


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
        *("--cycles", "5t"),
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
    argument = wanted(new_key())
    called(group, CREATOR, "order", argument, USER_A)
    wait_until(lambda: "too few cycles" in newest(group), "the creator to run short")
    order = newest(group)
    assert part(order, "backend") and not part(order, "webmail")
    # Whoever ordered does not read why
    mine = called(group, CREATOR, "my_orders", who=USER_A)
    assert part(order, "backend") in mine and "note = null" in mine
    group.run("canister", "top-up", "--amount", "10t", CREATOR)
    assert order_ended(group) == "done"
    assert made(group) == 3


@pytest.mark.usefixtures("funded")
def test__from_the_order_to_the_first_mail(group: Group, creator: str) -> None:
    key, code, before = new_key(), "a random code", made(group)
    argument = wanted(key)
    called(group, CREATOR, "order", argument, USER_A)
    # Asked twice, made once
    called(group, CREATOR, "order", argument, USER_A)
    assert "not set up" in group.call(CREATOR, "new_link", link(key, code), USER_A)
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

    # The person who ordered asks for a link, and opens it. Nobody else can.
    mine = called(group, CREATOR, "my_order", f'("{key}")', USER_A)
    assert text(mine, "step") == "done" and webmail in mine
    allow(group, USER_B, 1)
    assert called(group, CREATOR, "my_order", f'("{key}")', USER_B).strip() == "(null)"
    stolen = group.call(CREATOR, "new_link", link(key, "another"), USER_B)
    assert "no order with this key" in stolen
    allow(group, USER_B, 0)
    unknown = group.call(CREATOR, "new_link", link(key, "another"), USER_B)
    assert "not on the list" in unknown
    allow(group, USER_A, 0)  # which stops new orders only
    for each in ("a lost code", code):
        assert "true" in called(group, CREATOR, "new_link", link(key, each), USER_A)
    lost = group.call(backend, "claim_admin", '("a lost code")', USER_B)
    assert "this link does not work" in lost
    allow(group, USER_A, 1000)
    called(group, backend, "claim_admin", f'("{code}")', USER_A)
    again = called(group, CREATOR, "new_link", link(key, "another"), USER_A)
    assert "false" in again, "it has an admin"
    # Of 50 calls a day these were three, and those that change nothing count
    for _ in range(47):
        again = called(group, CREATOR, "new_link", link(key, "another"), USER_A)
        assert "false" in again
    again = group.call(CREATOR, "new_link", link(key, "another"), USER_A)
    assert "too many links" in again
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
        ("ok ok ok refuse", 3600),  # the manager
        ("ok ok ok trap", 20),
    ],
)
def test__a_call_that_fails_is_made_again(
    group: Group, creator: str, how: str, lost: int
) -> None:
    before = made(group)
    fail(group, how, lost)
    called(group, CREATOR, "order", wanted(new_key()), USER_A)
    assert order_ended(group) == "done", newest(group)
    assert made(group) == before + 3


@pytest.mark.usefixtures("funded")
@pytest.mark.parametrize("how, step", [("trap", "backend"), ("ok ok trap", "domain")])
def test__a_lost_answer_makes_no_second_canister_by_itself(
    group: Group, creator: str, how: str, step: str
) -> None:
    before, key = made(group), new_key()
    fail(group, how, 20)
    called(group, CREATOR, "order", wanted(key), USER_A)
    assert order_ended(group) == "failed"
    assert f"the answer about its {step} canister was lost" in newest(group)
    assert made(group) == before + how.count("ok")
    # Nor when it is ordered again, and the manager was never asked
    again = called(group, CREATOR, "order", wanted(key), USER_A)
    assert text(again, "step") == "failed"
    assert not part(newest(group), step)
    # Only people can say so. What was made before is used.
    kept = part(newest(group), "backend")
    assert "controllers and operators only" in by_id(group, "try_again", USER_A)
    assert "()" in by_id(group, "try_again")
    assert order_ended(group) == "done", newest(group)
    assert made(group) == before + 3
    assert not kept or part(newest(group), "backend") == kept
    for method in ("try_again", "give_up"):
        assert "Failed call" in by_id(group, method), "it is done"


@pytest.mark.usefixtures("funded")
def test__a_setup_that_failed_is_tried_again_or_given_up(
    group: Group, creator: str
) -> None:
    before = made(group)
    group.fail("found", "ok crash", grace=5)  # at the webmail
    called(group, CREATOR, "order", wanted(new_key()), USER_A)
    # Not while a deployment can come of it
    wait_until(lambda: '"installing"' in newest(group), "the manager's turn")
    for method in ("try_again", "give_up"):
        assert "Failed call" in by_id(group, method), method
    assert order_ended(group) == "failed"
    assert "its upgrades say why" in newest(group)
    canisters = [part(newest(group), name) for name in ("backend", "webmail")]
    assert "()" in by_id(group, "try_again")
    assert order_ended(group) == "done", newest(group)
    # It cost no new canister
    assert made(group) == before + 3
    assert canisters == [part(newest(group), name) for name in ("backend", "webmail")]
    passed(group, canisters[0], real("backend", RELEASE))

    key = new_key()
    group.fail("found", "ok crash", grace=5)
    called(group, CREATOR, "order", wanted(key), USER_A)
    assert order_ended(group) == "failed"
    assert "controllers and operators only" in by_id(group, "give_up", USER_A)
    assert "()" in by_id(group, "give_up")
    # That is its end, whatever is asked later
    for method in ("try_again", "give_up"):
        assert "Failed call" in by_id(group, method)
    again = called(group, CREATOR, "order", wanted(key), USER_A)
    assert text(again, "step") == "given_up"
    refused = group.call(CREATOR, "new_link", link(key, "a code"), USER_A)
    assert "not set up: given_up" in refused


@pytest.mark.usefixtures("funded")
def test__a_manager_that_refuses_is_asked_again(group: Group, creator: str) -> None:
    group.change(new_per_day="0 : nat64")
    before = made(group)
    called(group, CREATOR, "order", wanted(new_key()), USER_A)
    wait_until(lambda: "the limit of new" in newest(group), "the manager's refusal")
    assert "ended_ns = null" in newest(group)
    # It can be given up: the manager has not taken it in, also when the first
    # call never got there
    fail(group, "ok ok ok miss")
    called(group, CREATOR, "order", wanted(new_key()), USER_A)
    wait_until(lambda: "the limit of new" in newest(group), "the second refusal", 300)

    def ended() -> bool:
        return "Failed call" not in by_id(group, "give_up")

    wait_until(ended, "the end of the second order")
    assert text(newest(group), "step") == "given_up"
    # The orders go on where they were after an upgrade of the creator
    group.run("canister", "stop", CREATOR)
    group.run(
        *("canister", "install", CREATOR, "--mode", "upgrade", "--yes"),
        *("--wasm", str(WASM)),
    )
    group.run("canister", "start", CREATOR)
    group.change(new_per_day="100 : nat64")

    def done() -> bool:
        group.ask("wake")
        return (
            text(records(called(group, CREATOR, "orders", PAGE))[1], "step") == "done"
        )

    wait_until(done, "the first order's end", 900)
    assert text(newest(group), "step") == "given_up"
    assert made(group) == before + 6


def test__who_may_do_what(group: Group, creator: str) -> None:
    operator = principal_of(USER_B)
    called(group, CREATOR, "change_settings", f"({settings(100, operator)})")
    argument = wanted(new_key())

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
    refused("a mail domain like", wanted(new_key(), mail_domain="example"))
    refused("be under icp0.io", wanted(new_key(), mail_domain="a.icp0.io"))
    for key in ("", "k" * 101):
        refused("a key of 1 to 100", wanted(key))
    # Not more than a person may
    allow(group, NOBODY, 1)
    key = new_key()
    called(group, CREATOR, "order", wanted(key), NOBODY)
    refused("all the deployments", wanted(new_key()), NOBODY)
    # The key names the order, of this person
    refused("was for another order", wanted(key, mail_domain="example.org"), NOBODY)
    assert text(called(group, CREATOR, "order", wanted(key), NOBODY), "mail_domain")
    assert order_ended(group) == "done"
    called(group, CREATOR, "order", wanted(key, mail_domain="example.org"), USER_A)
    assert order_ended(group) == "done"
    # Nor more than a day's
    called(group, CREATOR, "change_settings", f"({settings(1)})")
    refused("no more new deployments today", wanted(new_key()))
    called(group, CREATOR, "change_settings", f"({settings(100)})")
    assert made(group) == before + 6


def cycles_of(group: Group, canister: str) -> List[int]:
    """Its cycles, what it burns a day, and its reserve in days"""
    status = group.run("canister", "status", canister, "--json")
    told = json.loads(status[status.index("{") : status.rindex("}") + 1])
    print(told)

    def value(name: str) -> int:
        found = re.search(rf'"{name}": "?([\d_]+)', json.dumps(told))
        assert found, told
        return int(found.group(1).replace("_", ""))

    return [
        value("cycles"),
        value("idle_cycles_burned_per_day"),
        value("freezing_threshold") // 86_400,
    ]


@pytest.mark.usefixtures("funded")
def test__what_a_new_deployment_has_left(
    group: Group, creator: str, capsys: pytest.CaptureFixture[str]
) -> None:
    """After its setup, and after its first upgrade, whose snapshot is there still"""
    names = ("backend", "webmail", "domain")
    rows = []
    for upgraded in (False, True):
        called(group, CREATOR, "order", wanted(new_key()), USER_A)
        assert order_ended(group) == "done"
        order = newest(group)
        backend = part(order, "backend")
        passed(group, backend, real("backend", RELEASE))
        if upgraded:
            group.approve(real("backend", NEXT), NEXT, real("webmail", NEXT))
            group.ids["new"] = backend
            group.start(NEXT, "new")
            passed(group, backend, real("backend", NEXT))
            group.withdraw()
            group.groups()
        given_to_me(group, backend)
        for name in names:
            left, daily, reserve = cycles_of(group, part(order, name))
            when = "its first upgrade" if upgraded else "the setup"
            # What the manager wants before an upgrade (enough_cycles)
            needed = 10**12 + 2 * daily * min(reserve, 30)
            rows.append((name, when, left, daily, needed))
    table = (
        "| Part | After | Cycles left | Burns a day, idle | The next upgrade wants |\n"
    )
    table += "|---|---|---:|---:|---:|\n" + "".join(
        f"| {name} | {when} | {left:,} | {daily:,} | {needed:,} |\n"
        for name, when, left, daily, needed in rows
    )
    summary = os.environ.get("GITHUB_STEP_SUMMARY")
    if summary:
        with open(summary, "a", encoding="utf-8") as out:
            out.write("\n" + table)
    with capsys.disabled():
        print("\n" + table)
    for name, when, left, _, needed in rows:
        assert left >= needed, table


@pytest.mark.usefixtures("funded")
def test__a_reinstalled_creator_uses_no_number_again(
    group: Group, creator: str
) -> None:
    called(group, CREATOR, "order", wanted(new_key()), USER_A)
    assert order_ended(group) == "done"
    # The manager still knows the numbers of that order and the earlier ones
    install(group, "reinstall")
    allow(group, USER_A, 1)
    called(group, CREATOR, "order", wanted(new_key()), USER_A)
    assert order_ended(group) == "done", newest(group)
