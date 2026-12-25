"""New deployments, on a local network of its own (manager_group.py): the
creator, a test canister, makes empty canisters and asks the manager to set a
deployment up in them. With the real backend and webmail, which read their
installation's argument.

$ make build-test-all build-manager-test build-webmail build-relay-stub
$ pytest --network=local --identity=$TEST_IDENTITY test/canister/test_manager_setups.py
"""

# pylint: disable=missing-function-docstring, redefined-outer-name, unused-import, unused-argument

import hashlib
import re
import time
from itertools import count
from typing import Any, List, Optional, Sequence

import pytest

from .manager_group import (
    CREATOR,
    MANAGER,
    NEAR,
    SLEEPER,
    WEBMAIL,
    WEBSITE,
    Group,
    going_on,
    group,
    sha,
)
from .support import ROOT, candid_blob, number, outer, records, text, wait_until
from .test_manager import deployment
from .test_manager_upgrades import as_version

CODE = "a code of the first admin's link"
CLAIM = candid_blob(hashlib.sha256(CODE.encode()).digest())
FIRST, SECOND, THIRD = "3.1.1", "3.1.2", "3.1.5"
URGENT = {True: "3.1.4", False: "3.1.3"}
NUMBERS = count(100)


def real(program: str, version: str) -> bytes:
    name = {"backend": "email-canister-test", "webmail": "webmail"}[program]
    return as_version((ROOT / f"build/{name}.wasm").read_bytes(), version)


def said(output: str) -> str:
    """The text that a call replied"""
    found = re.fullmatch(r'\s*\(\s*"(.*?)",?\s*\)\s*', output, re.S)
    assert found, output
    return found.group(1)


@pytest.fixture(scope="module")
def creator(group: Group) -> str:
    """The creator, with a release on its way that no group has yet"""
    group.run("canister", "create", CREATOR, "--subnet", group.apps[1])
    group.run("canister", "top-up", "--amount", "500t", CREATOR)
    told = group.run("canister", "status", CREATOR, "--id-only")
    group.ids[CREATOR] = told.strip().splitlines()[-1]
    stub = (ROOT / "test/relay_stub/build/relay_stub.wasm").read_bytes()
    group.install(CREATOR, stub, mode="install")
    group.call(CREATOR, "stub_set_manager", f'(principal "{group.ids[MANAGER]}")')
    one = f'opt principal "{group.ids[CREATOR]}"'
    group.change(creator=one, new_per_day="100 : nat64")
    group.approve(real("backend", FIRST), FIRST, real("webmail", FIRST))
    return CREATOR


def made(group: Group, wrong: str = "") -> str:
    """A canister that the creator made for the manager, or with one thing wrong"""
    told = said(
        group.call(
            CREATOR, "stub_create", f'(principal "{group.ids[MANAGER]}", "{wrong}")'
        )
    )
    assert told.endswith("-cai"), told
    return told


def asked(  # pylint: disable=too-many-arguments
    group: Group,
    wanted: int,
    parts: Sequence[str],
    website: Optional[str] = None,
    mail_domain: str = "example.com",
    addresses: Optional[List[str]] = None,
    claim: str = CLAIM,
) -> str:
    """Asks for a deployment in a backend, a webmail and perhaps a domain
    canister, and returns the manager's answer"""
    backend_id, webmail_id, domain_id = (*parts, "")[:3]
    if domain_id and website is None:
        website = WEBSITE
    named = "; ".join(f'"{each}"' for each in addresses or [])
    last = f'opt principal "{domain_id}"' if domain_id else "null"
    where = f'opt "{website}"' if website is not None else "null"
    return said(
        group.call(
            CREATOR,
            "stub_set_up",
            f"(record {{ number = {wanted} : nat64; "
            f'backend = principal "{backend_id}"; webmail = principal "{webmail_id}"; '
            f'domain = {last}; website = {where}; mail_domain = "{mail_domain}"; '
            f'addresses = vec {{ {named} }}; claim_hash = blob "{claim}" }})',
        )
    )


def job_of(group: Group, backend_id: str) -> str:
    """The setup of this backend, as the manager shows it"""
    page = "(record { before = null; limit = 20 : nat64 })"
    [found] = [
        outer(each)
        for each in records(group.ask("upgrades", page))
        if 'kind = "setup"' in each and backend_id in outer(each)
    ]
    return found


def ended(group: Group, backend_id: str) -> str:
    def over() -> bool:
        group.ask("wake")
        return "ended_ns = opt" in job_of(group, backend_id)

    wait_until(over, f"the setup of {backend_id}", 900)
    return text(job_of(group, backend_id), "step")


def listed(group: Group, backend_id: str) -> str:
    """What the manager says of the deployment that this canister is part of"""
    return group.ask("deployment", f'(principal "{backend_id}")')


def passed(group: Group, backend_id: str, wasm: bytes) -> None:
    """The normal last look lets it pass, as every other deployment"""

    def there() -> bool:
        group.ask("wake")
        return f'passed = opt "{sha(wasm)}"' in listed(group, backend_id)

    wait_until(there, "the last look at the new deployment", 300)


def given_to_me(group: Group, backend_id: str) -> None:
    """Hands the deployment back, as only a controller may ask its parts"""
    before = group.newest()
    group.settle(
        f'hand_back = record {{ canister = principal "{backend_id}"; '
        f'controllers = vec {{ principal "{group.me}" }} }}'
    )

    def over() -> bool:
        group.ask("wake")
        job = group.job()
        return number(job, "id") > before and 'step = "done"' in job

    wait_until(over, "the hand-back", 300)


def by_id(group: Group, canister: str, method: str, argument: str = "()") -> str:
    return group.run("canister", "call", canister, method, argument)


def test__a_new_deployment_from_the_request_to_its_admin(
    group: Group, creator: str
) -> None:
    parts = [made(group) for _ in range(3)]
    addresses = ["mail.example.com", "webmail.example.com"]

    def ask() -> str:
        return asked(group, 1, parts, addresses=addresses)

    # Not before people have seen the release work, and said so twice
    assert "no release has passed" in ask()
    for reached in (1, 2):
        assert "no release has passed" in ask()
        assert group.group_reached() == reached
        group.confirm(FIRST, reached)
    assert ask() == "queued"
    assert ended(group, parts[0]) == "done", job_of(group, parts[0])
    assert ask() == "done", "the same request again only tells how it went"
    assert not group.paused()

    told = listed(group, parts[2])
    assert all(part in told for part in parts) and "group = 3" in told
    passed(group, parts[0], real("backend", FIRST))
    given_to_me(group, parts[0])
    health = by_id(group, parts[0], "upgrade_health")
    assert f'version = "{FIRST}"' in health and "held_until_ns = null" in health
    webmail, domain = (by_id(group, part, "info") for part in parts[1:])
    for info in (webmail, domain):
        assert f'version = "{FIRST}"' in info and parts[0] in info
    assert all(address in webmail for address in addresses)
    assert 'mail_domain = opt "example.com"' in webmail and "website = null" in webmail
    assert f'website = opt "{WEBSITE}"' in domain and '"example.com"' in domain
    # Whoever has the link becomes its admin, once
    assert "rror" not in by_id(group, parts[0], "claim_admin", f'("{CODE}")')
    # The number is taken, and so are the canisters
    other = asked(group, 1, parts, mail_domain="example.org")
    assert "this number was for another deployment" in other
    assert "known to the manager" in asked(group, 2, parts)


WRONG = {
    "shared": "the manager is not its only controller",
    "touched": "something was done to it",
    "public_status": "others can read",
    "public_snapshots": "others can read",
    "public_log": "others can read",
    "variable": "environment variables",
    "small": "limits of its own",
    "costly_calls": "limits of its own",
    "30_days": "from 90 to 360 days",
    "3000_days": "from 90 to 360 days",
    "poor": "too few cycles",
}


@pytest.mark.parametrize("wrong", [*WRONG, "by hand", "not ours"])
def test__only_new_canisters_of_the_creator(
    group: Group, creator: str, wrong: str
) -> None:
    good = made(group)
    if wrong in WRONG:
        bad, why = made(group, wrong), WRONG[wrong]
    else:
        # A person's, for the manager alone or for that person
        only = ("--controller", group.ids[MANAGER]) if wrong == "by hand" else ()
        told = group.run("canister", "create", "--detached", "--json", *only)
        found = re.search(r"[a-z0-9-]+-cai", told)
        assert found, told
        bad = found.group(0)
        why = "the creator did not make it" if wrong == "by hand" else ": "
    group.fail("", "", grace=5)
    number_of = next(NUMBERS)
    assert asked(group, number_of, (good, bad)) == "queued"
    assert ended(group, good) == "failed"
    note = text(job_of(group, good), "note")
    assert "its webmail" in note and why in note, note
    # All parts are looked at before anything is sent to one
    job = f"job {number(job_of(group, good), 'id')}, setup"
    log = group.events()
    assert f"{job} of {good}: vet" in log and f"{job} of {good}: send" not in log
    assert not group.paused() and good not in listed(group, good)
    # Nor does it get better with another try
    assert asked(group, number_of, (good, bad)) == "failed"
    assert "known to the manager" in asked(group, next(NUMBERS), (good, made(group)))


@pytest.mark.parametrize(
    "step, how",
    [
        ("vet", "history refuse"),
        ("found", "history vanish"),
        ("found", "found lose"),
        ("found", "found vanish"),
        ("found", "found refuse"),
        # Of the webmail
        ("found", "found ok vanish"),
        ("found", "found ok" + " refuse" * 6),
        ("send", "send refuse"),
        ("try", "health vanish"),
        ("try", "info vanish"),
        # Longer than a program that refuses would get
        ("vet", "status" + " vanish" * 6),
        ("try", "health" + " vanish" * 6),
    ],
)
def test__a_step_that_fails_is_done_again(
    group: Group, creator: str, step: str, how: str
) -> None:
    parts = made(group), made(group)
    call, failure = how.split(maxsplit=1)
    # The history is asked for each part, and again before each installation
    skips = "ok ok " if step == "found" and call == "history" else ""
    group.fail(call, skips + failure, grace=5)
    assert asked(group, next(NUMBERS), parts) == "queued"
    assert ended(group, parts[0]) == "done", job_of(group, parts[0])
    passed(group, parts[0], real("backend", FIRST))


def test__an_outage_ends_no_setup(group: Group, creator: str) -> None:
    each = [(made(group), made(group)) for _ in range(3)]
    # The first of these is met at the second canister of the first one
    group.fail("status", " ".join(["ok"] + ["vanish"] * 12), grace=5)
    for parts in each:
        assert asked(group, next(NUMBERS), parts) == "queued"
    for parts in each:
        assert ended(group, parts[0]) == "done", job_of(group, parts[0])


def test__a_setup_that_never_gets_anywhere_ends(group: Group, creator: str) -> None:
    parts, others = ((made(group), made(group)) for _ in range(2))
    # A day is two minutes here
    group.fail(f"send {parts[0]}", " ".join(["refuse"] * 500), grace=5)
    assert asked(group, next(NUMBERS), parts) == "queued"

    def waiting() -> bool:
        job = job_of(group, parts[0])
        return 'step = "queued"' in job and "send: " in job

    wait_until(waiting, "the first refusal")
    assert ended(group, parts[0]) == "failed"
    assert "send: " in text(job_of(group, parts[0]), "note")
    assert not group.paused()
    # The time of a pause does not count
    group.fail(f"send {others[0]}", " ".join(["refuse"] * 4), grace=5)
    assert asked(group, next(NUMBERS), others) == "queued"
    wait_until(lambda: "send: " in job_of(group, others[0]), "the first refusal")
    group.ask("pause", '("for more than a day")')
    time.sleep(125)
    group.settle("resume")
    assert ended(group, others[0]) == "done", job_of(group, others[0])


def test__a_program_that_refuses_its_settings(group: Group, creator: str) -> None:
    parts = made(group), made(group)
    group.fail("found", "ok crash", grace=5)
    assert asked(group, next(NUMBERS), parts) == "queued"
    assert ended(group, parts[0]) == "failed"
    note = text(job_of(group, parts[0]), "note")
    assert "its webmail" in note and "injected" in note, note
    assert not group.paused() and parts[0] not in listed(group, parts[0])
    # A stranger reads neither the canisters nor the domain
    page = "(record { before = null; limit = 100 : nat64 })"
    theirs = "".join(
        group.call(MANAGER, method, page, "anonymous")
        for method in ("upgrades", "events")
    )
    assert parts[0] not in theirs and "example.com" not in theirs


def test__a_pause_holds_new_deployments_up(group: Group, creator: str) -> None:
    parts = made(group), made(group)
    group.ask("pause", '("a bad release")')
    number_of = next(NUMBERS)
    assert asked(group, number_of, parts) == "queued"
    group.ask("wake")
    # Nor can its canisters go to another deployment meanwhile
    assert "part of another deployment" in group.call(
        MANAGER, "propose", f"(variant {{ {deployment(*parts)} }})"
    )
    assert asked(group, number_of, parts) == "queued"
    group.settle("resume")
    assert ended(group, parts[0]) == "done"


def test__what_is_no_request_for_a_deployment(group: Group, creator: str) -> None:
    ids = group.ids
    near, web, sleeper = ids[NEAR], ids[WEBMAIL[NEAR]], ids[SLEEPER]
    number_of = next(NUMBERS)

    def refused(why: str, *parts: str, **changed: Any) -> None:
        told = asked(group, number_of, parts, **changed)
        assert why in told, (told, changed)

    refused("known to the manager", near, sleeper)
    refused("known to the manager", sleeper, web)
    refused("is named twice", sleeper, sleeper)
    refused("is no new canister", sleeper, ids[MANAGER])
    refused("is no new canister", ids[CREATOR], sleeper)
    new = made(group)
    refused("a mail domain like", new, sleeper, mail_domain="Example.com")
    refused("a mail domain like", new, sleeper, mail_domain="example")
    refused("a mail domain like", new, sleeper, mail_domain="a." * 100 + "com")
    refused("be under icp0.io", new, sleeper, mail_domain="example.icp0.io")
    refused("under the mail domain", new, sleeper, addresses=["mail.example.org"])
    refused("under the mail domain", new, sleeper, addresses=["badexample.com"])
    refused("given twice", new, sleeper, addresses=["mail.example.com"] * 2)
    many = [f"mail{n}.example.com" for n in range(11)]
    refused("at most 10", new, sleeper, addresses=many)
    refused("32 bytes", new, sleeper, claim="x")
    refused("only that one", new, sleeper, website=WEBSITE)
    refused("a website like", new, sleeper, made(group), website="http://example.com")
    refused("a website like", new, sleeper, made(group), website="https://example.com")
    group.change(new_per_day="0 : nat64")
    refused("the limit of new deployments", new, sleeper)
    group.change(new_per_day="100 : nat64", creator="null")
    refused("the creator only", new, sleeper)
    one = f'opt principal "{ids[CREATOR]}"'
    group.change(creator=one)


def test__a_new_deployment_gets_the_release_that_people_confirmed(
    group: Group, creator: str
) -> None:
    group.approve(real("backend", SECOND), SECOND, real("webmail", SECOND))
    wait_until(lambda: group.group_reached() == 1, "the newer release")
    parts = made(group), made(group)
    assert asked(group, next(NUMBERS), parts) == "queued"
    assert ended(group, parts[0]) == "done"
    assert f'version = "{FIRST}"' in job_of(group, parts[0])
    # Its last look comes with the newer one, which takes the older one's place
    assert "passed = null" in listed(group, parts[0])
    # From then on, it gets the others in its turn, and keeps its settings
    group.ids["new"] = parts[0]
    group.start(SECOND, "new")
    passed(group, parts[0], real("backend", SECOND))
    given_to_me(group, parts[0])
    info = by_id(group, parts[1], "info")
    assert f'version = "{SECOND}"' in info
    assert 'mail_domain = opt "example.com"' in info
    group.withdraw()


@pytest.mark.parametrize("urgent", [False, True])
def test__what_comes_first(group: Group, creator: str, urgent: bool) -> None:
    old, stuck, good = ((made(group), made(group)) for _ in range(3))
    assert asked(group, next(NUMBERS), old) == "queued"
    assert ended(group, old[0]) == "done"
    group.ids["old"] = old[0]
    group.groups(["old"])
    version = URGENT[urgent]
    group.ask("pause", '("so that all of them wait")')
    # It tries again after a minute
    group.fail(f"send {stuck[0]}", "refuse")
    for parts in (stuck, good):
        assert asked(group, next(NUMBERS), parts) == "queued"
    group.approve(real("backend", version), version, real("webmail", version), urgent)
    group.settle("resume")

    page = "(record { before = null; limit = 100 : nat64 })"

    # Nothing else wakes the manager from here on
    def over() -> bool:
        new = all("ended_ns = opt" in job_of(group, p[0]) for p in (stuck, good))
        return new and f"upgrade of {old[0]}: look" in group.ask("events", page)

    wait_until(over, "both new deployments and the upgrade", 900)
    told = group.ask("events", page)

    def at(parts: Sequence[str], step: str) -> int:
        """How early its job came to this step, among all that happened"""
        name = "upgrade" if parts is old else "setup"
        found = re.findall(rf"{name} of {parts[0]}(?:, its [a-z ]+)?: {step}\b", told)
        assert found, (parts, step, told)
        return -told.rindex(found[-1])  # the newest is the first one there

    began = {"upgrade": at(old, "look"), "stuck": at(stuck, "vet")}
    began["good"] = at(good, "vet")
    first = ["upgrade", "stuck", "good"] if urgent else ["stuck", "good", "upgrade"]
    assert sorted(began, key=lambda name: began[name]) == first
    # The good one did not wait for the one in trouble
    assert at(good, "done") < at(stuck, "done")
    group.withdraw()


def test__a_waiting_setup_takes_the_release_there_is_by_then(
    group: Group, creator: str
) -> None:
    group.groups()
    group.approve(real("backend", THIRD), THIRD, real("webmail", THIRD))
    for reached in (1, 2):
        assert group.group_reached() == reached
        group.confirm(THIRD, reached)
    group.ask("pause", '("it is a bad one")')
    parts = made(group), made(group)
    assert asked(group, next(NUMBERS), parts) == "queued"
    assert f'version = "{THIRD}"' in job_of(group, parts[0])
    group.withdraw()
    group.settle("resume")
    assert ended(group, parts[0]) == "done", job_of(group, parts[0])
    assert f'version = "{FIRST}"' in job_of(group, parts[0])


def test__a_withdrawn_release_goes_to_nobody_new(group: Group, creator: str) -> None:
    parts = made(group), made(group)
    # Its backend is there by then. Before that, it would wait for a release.
    group.fail(f"send {parts[1]}", " ".join(["refuse"] * 4), grace=60)
    assert asked(group, next(NUMBERS), parts) == "queued"

    def sending() -> bool:
        group.ask("wake")
        return "send: " in text(job_of(group, parts[0]), "note")

    wait_until(sending, "the first try to send")
    group.withdraw()
    group.fail("", "", grace=5)
    assert ended(group, parts[0]) == "cancelled"
    assert "withdrawn" in text(job_of(group, parts[0]), "note")
    assert parts[0] not in listed(group, parts[0]) and not group.paused()
    again = asked(group, next(NUMBERS), (made(group), made(group)))
    assert "no release has passed" in again
