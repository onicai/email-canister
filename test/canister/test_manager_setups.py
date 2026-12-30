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
from typing import Any, Sequence, Tuple

import pytest

from .manager_group import (
    CREATOR,
    MANAGER,
    NEAR,
    SLEEPER,
    WEBMAIL,
    Group,
    as_long,
    called,
    controllers,
    given_to_me,
    going_on,
    group,
    hand_back_of,
    listed,
    passed,
    real,
)
from .support import (
    ROOT,
    candid_blob,
    fake_principal,
    number,
    outer,
    records,
    text,
    wait_until,
)
from .test_manager import deployment, new_id

CODE = "a code of the first admin's link"
FIRST, SECOND, THIRD = as_long("3.1.1"), as_long("3.1.2"), as_long("3.1.5")
URGENT = {True: as_long("3.1.4"), False: as_long("3.1.3")}
NUMBERS = count(100)
SENDER = fake_principal(257)


def said(output: str) -> str:
    """The text that a call replied"""
    found = re.fullmatch(r'\s*\(\s*"(.*?)",?\s*\)\s*', output, re.S)
    assert found, output
    return found.group(1)


def job_of(group: Group, backend_id: str) -> str:
    """The setup of this backend, as the manager shows it"""
    page = "(record { before = null; limit = 20 : nat64 })"
    found = [
        outer(each)
        for each in records(group.ask("upgrades", page))
        if 'kind = "setup"' in each and backend_id in outer(each)
    ]
    return found[0]  # of its last attempt


def ended(group: Group, backend_id: str) -> str:
    def over() -> bool:
        group.ask("wake")
        return "ended_ns = opt" in job_of(group, backend_id)

    wait_until(over, f"the setup of {backend_id}", 900)
    return text(job_of(group, backend_id), "step")


@pytest.fixture(scope="module")
def creator(group: Group) -> str:
    """The creator, with a release on its way that no group has yet"""
    group.run("canister", "create", CREATOR, "--subnet", group.apps[1])
    group.run("canister", "top-up", "--amount", "700t", CREATOR)
    told = group.run("canister", "status", CREATOR, "--id-only")
    group.ids[CREATOR] = told.strip().splitlines()[-1]
    stub = (ROOT / "test/relay_stub/build/relay_stub.wasm").read_bytes()
    group.install(CREATOR, stub, mode="install")
    group.call(CREATOR, "stub_set_manager", f'(principal "{group.ids[MANAGER]}")')
    one = f'opt principal "{group.ids[CREATOR]}"'
    sender = f'opt principal "{SENDER}"'
    # The creator also plays the payer, and gets the excess
    group.change(
        **{"creator": one, "sender": sender, "payer": one, "excess_to": one},
        new_per_day="100 : nat64",
    )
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


def fresh(group: Group) -> Tuple[str, str, str]:
    """The canisters of a new deployment: a backend, a webmail and the one of the
    bare domain"""
    return made(group), made(group), made(group)


def asked(
    group: Group,
    wanted: int,
    parts: Sequence[str],
    mail_domain: str = "example.com",
    attempt: int = 1,
) -> str:
    """Asks for a deployment in a backend, a webmail and a domain canister, and
    returns the manager's answer"""
    backend_id, webmail_id, domain_id = parts
    return said(
        group.call(
            CREATOR,
            "stub_set_up",
            f"(record {{ number = {wanted} : nat64; attempt = {attempt} : nat64; "
            f'backend = principal "{backend_id}"; webmail = principal "{webmail_id}"; '
            f'domain = principal "{domain_id}"; mail_domain = "{mail_domain}" }})',
        )
    )


def linked(group: Group, wanted: int, code: str = CODE) -> str:
    """Asks for a new link of the deployment with this number"""
    claim = candid_blob(hashlib.sha256(code.encode()).digest())
    return said(
        group.call(CREATOR, "stub_new_link", f'({wanted} : nat64, blob "{claim}")')
    )


def test__a_new_deployment_from_the_request_to_its_admin(
    group: Group, creator: str
) -> None:
    parts = fresh(group)
    address = "mail.example.com"
    refused = "this link does not work"

    def ask() -> str:
        return asked(group, 1, parts)

    # Not before people have seen the release work, and said so twice
    assert "no release has passed" in ask()
    for reached in (1, 2):
        assert "no release has passed" in ask()
        assert group.group_reached() == reached
        group.confirm(FIRST, reached)
    assert ask() == "queued"
    assert "not set up yet" in linked(group, 1)
    assert ended(group, parts[0]) == "done", job_of(group, parts[0])
    assert ask() == "done", "the same request again only tells how it went"
    assert not group.paused()

    told = listed(group, parts[2])
    assert all(part in told for part in parts) and "group = 3" in told
    passed(group, parts[0], real("backend", FIRST))
    # Nobody gets in before the creator asks for a link. Whoever has the newest
    # one becomes the admin, and from then on there is no other.
    assert refused in group.call(parts[0], "claim_admin", '("")')
    assert "no such deployment" in linked(group, 2)
    short = group.call(CREATOR, "stub_new_link", '(1 : nat64, blob "x")')
    assert "32 bytes" in short
    assert linked(group, 1, "a code that got lost") == "true"
    assert linked(group, 1) == "true"
    assert refused in group.call(parts[0], "claim_admin", '("a code that got lost")')
    assert "rror" not in called(group, parts[0], "claim_admin", f'("{CODE}")')
    assert linked(group, 1, "a code of somebody else") == "false"
    # A part goes back only with its deployment
    alone = f"(variant {{ {hand_back_of(group, parts[1])} }})"
    assert "name the backend" in group.call(MANAGER, "propose", alone)
    given_to_me(group, parts[0])
    assert "no longer under the manager" in linked(group, 1)
    health = called(group, parts[0], "upgrade_health")
    assert f'version = "{FIRST}"' in health and "held_until_ns = null" in health
    webmail, domain = (called(group, part, "info") for part in parts[1:])
    for info in (webmail, domain):
        assert f'version = "{FIRST}"' in info and parts[0] in info
    assert f'"{address}"' in webmail
    assert 'mail_domain = opt "example.com"' in webmail and "website = null" in webmail
    # Its admin can give the bare domain a website later
    assert 'website = opt ""' in domain and 'domains = vec { "example.com" }' in domain
    assert 'mail_domain = opt "example.com"' in domain
    # It sends its mail through the canister that the settings name
    assert SENDER in called(group, parts[0], "admin_settings")
    # It knows its other canisters, and so checks its own names
    names = called(group, parts[0], "admin_names_check")
    assert '"example.com"' in names and parts[2] in names
    assert f'"{address}"' in names and parts[1] in names
    # The number is taken, and so are the canisters
    other = asked(group, 1, parts, mail_domain="example.org")
    assert "this number was for another deployment" in other
    assert "known to the manager" in asked(group, 2, parts)


def report(group: Group, backend_id: str) -> str:
    """The payer's, which tops up nothing"""
    argument = f'(principal "{backend_id}", 0, 0)'
    return said(group.call(CREATOR, "stub_pay", argument))


def gives_excess_away(group: Group, backend_id: str) -> None:
    """One that was handed back: it still knows who gets the excess"""
    group.run(
        *("canister", "settings", "update", backend_id),
        *("--add-controller", backend_id, "-f"),
    )
    called(group, backend_id, "dev_cycles_apart", "(0 : nat64)")
    report(group, backend_id)
    group.run("canister", "top-up", backend_id, "--amount", "2t")
    report(group, backend_id)
    report(group, backend_id)
    assert "taken = " in called(group, backend_id, "admin_cycles")


def test__a_new_deployment_counts_its_cycles(group: Group, creator: str) -> None:
    parts, number_of = fresh(group), next(NUMBERS)
    manager = group.ids[MANAGER]
    # A second attempt in canisters that the first one installed
    group.fail("found", "ok crash", grace=5)
    assert asked(group, number_of, parts) == "queued"
    assert ended(group, parts[0]) == "failed"
    assert controllers(group, parts[0]) == {manager}
    # The backend becomes a controller of itself, also when that fails at first
    group.fail("own", "refuse vanish", grace=5)
    assert asked(group, number_of, parts, attempt=2) == "queued"
    assert ended(group, parts[0]) == "done", job_of(group, parts[0])
    passed(group, parts[0], real("backend", FIRST))
    assert group.ended() == "done", group.job()
    assert controllers(group, parts[0]) == {manager, parts[0]}
    assert controllers(group, parts[1]) == controllers(group, parts[2]) == {manager}
    told = report(group, parts[0])
    assert "excess: 0; problem: " in told and "controller" not in told

    # Handed back, it has only the controllers that people named
    given_to_me(group, parts[0])
    assert controllers(group, parts[0]) == {group.me}
    assert "controller" in report(group, parts[0])
    # They can go on with the payer
    gives_excess_away(group, parts[0])


@pytest.mark.parametrize("silent", [False, True], ids=["refused", "no status"])
def test__one_that_cannot_be_its_own_controller_passes(
    group: Group, creator: str, silent: bool
) -> None:
    parts = fresh(group)
    group.fail("own", " ".join(["refuse"] * 5), grace=5)
    assert asked(group, next(NUMBERS), parts) == "queued"
    assert ended(group, parts[0]) == "done", job_of(group, parts[0])
    passed(group, parts[0], real("backend", FIRST))
    wait_until(lambda: group.at("own"), "the step after the last look")
    if silent:
        group.fail(f"status {parts[0]}", " ".join(["vanish"] * 5), grace=5)
    # People can go back meanwhile, as before it: here there is no snapshot
    restore = f"(variant {{ restore = {group.newest()} : nat64 }})"
    assert "no snapshot" in group.call(MANAGER, "propose", restore)
    assert "ended_ns = null" in group.job(), "that was after the step"
    assert group.ended() == "done", group.job()
    assert ("its status: " in group.events()) == silent
    assert controllers(group, parts[0]) == {group.ids[MANAGER]}
    assert f"{parts[0]} is no controller of itself" in group.events()
    assert not group.paused()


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
    good, last = made(group), made(group)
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
    assert asked(group, number_of, (good, bad, last)) == "queued"
    assert ended(group, good) == "failed"
    note = text(job_of(group, good), "note")
    assert "its webmail" in note and why in note, note
    # All parts are looked at before anything is sent to one
    job = f"job {number(job_of(group, good), 'id')}, setup"
    log = group.events()
    assert f"{job} of {good}: vet" in log and f"{job} of {good}: send" not in log
    assert not group.paused() and good not in listed(group, good)
    # Nor does it get better with another try
    assert asked(group, number_of, (good, bad, last)) == "failed"
    again = asked(group, number_of, (good, bad, last), attempt=2)
    assert again == "queued"
    assert ended(group, good) == "failed"
    assert why in text(job_of(group, good), "note")
    other = (good, made(group), made(group))
    assert "known to the manager" in asked(group, next(NUMBERS), other)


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
    parts = fresh(group)
    call, failure = how.split(maxsplit=1)
    # The history is asked for each part, and again before each installation
    skips = "ok ok ok " if step == "found" and call == "history" else ""
    group.fail(call, skips + failure, grace=5)
    assert asked(group, next(NUMBERS), parts) == "queued"
    assert ended(group, parts[0]) == "done", job_of(group, parts[0])
    passed(group, parts[0], real("backend", FIRST))


def test__an_outage_ends_no_setup(group: Group, creator: str) -> None:
    each = [fresh(group) for _ in range(3)]
    # The first of these is met at the second canister of the first one
    group.fail("status", " ".join(["ok"] + ["vanish"] * 12), grace=5)
    for parts in each:
        assert asked(group, next(NUMBERS), parts) == "queued"
    for parts in each:
        assert ended(group, parts[0]) == "done", job_of(group, parts[0])


def test__a_setup_that_never_gets_anywhere_ends(group: Group, creator: str) -> None:
    parts, others = (fresh(group) for _ in range(2))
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
    parts = fresh(group)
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


def test__another_attempt_uses_the_same_canisters(group: Group, creator: str) -> None:
    parts, number_of = fresh(group), next(NUMBERS)
    group.fail("found", "ok crash", grace=5)  # at the webmail
    assert asked(group, number_of, parts) == "queued"
    early = asked(group, number_of, parts, attempt=2)
    assert "has not ended yet" in early
    assert ended(group, parts[0]) == "failed"
    before = number(job_of(group, parts[0]), "id")
    # Only when it is asked for, and for the same
    assert asked(group, number_of, parts) == "failed"
    other = asked(group, number_of, parts, mail_domain="example.org", attempt=2)
    assert "was for another deployment" in other
    group.change(new_per_day="0 : nat64")
    assert "the limit of new" in asked(group, number_of, parts, attempt=2)
    group.change(new_per_day="100 : nat64")
    assert asked(group, number_of, parts, attempt=2) == "queued"
    assert ended(group, parts[0]) == "done", job_of(group, parts[0])
    assert number(job_of(group, parts[0]), "id") > before
    assert "a later attempt" in asked(group, number_of, parts, attempt=1)
    assert asked(group, number_of, parts, attempt=3) == "done"
    # Each attempt counts for the limit of a day, not each deployment
    page = "(record { before = null; limit = 100 : nat64 })"
    jobs = [outer(each) for each in records(group.ask("upgrades", page))]
    attempts = sum('kind = "setup"' in each for each in jobs)
    group.change(new_per_day=f"{attempts} : nat64")
    assert "the limit of new" in asked(group, next(NUMBERS), fresh(group))
    group.change(new_per_day="100 : nat64")
    here = listed(group, parts[0])
    assert all(part in here for part in parts)
    passed(group, parts[0], real("backend", FIRST))
    # It has no admin yet, and can get a link
    assert linked(group, number_of) == "true"
    assert "rror" not in called(group, parts[0], "claim_admin", f'("{CODE}")')
    # What is handed back and added again can be for somebody else by then
    given_to_me(group, parts[0])
    for part in parts:
        ours = ("--add-controller", group.ids[MANAGER], "-f")
        group.run("canister", "settings", "update", part, *ours)
    group.settle(deployment(*parts))
    assert parts[0] in listed(group, parts[0])
    assert "or was added again" in linked(group, number_of)
    given_to_me(group, parts[0])


def test__what_is_left_of_a_setup_goes_back_to_people(
    group: Group, creator: str
) -> None:
    parts, number_of = fresh(group), next(NUMBERS)
    group.fail("found", "ok crash", grace=5)
    assert asked(group, number_of, parts) == "queued"
    hand_back = f"(variant {{ {hand_back_of(group, parts[0])} }})"
    assert "part of a deployment" in group.call(MANAGER, "propose", hand_back)
    assert ended(group, parts[0]) == "failed"
    for part in parts:
        given_to_me(group, part)
        assert group.ids[MANAGER] not in group.run("canister", "status", part)
    # One that is not there stops nothing else
    gone, other = fake_principal(4609), fake_principal(4865)
    adding = f"(variant {{ {deployment(other, gone)} }})"
    before = new_id(group.ask("propose", adding))
    group.settle(hand_back_of(group, gone))
    # Until that ends, no deployment gets it
    assert "is being handed back" in group.call(MANAGER, "propose", adding)
    group.agree(before)
    page = "(record { before = null; limit = 20 : nat64 })"
    assert f"{other} is not added: {gone}" in group.ask("events", page)

    def failed() -> bool:
        group.ask("wake")
        job = group.job()
        return gone in job and "ended_ns = opt" in job

    wait_until(failed, "the end of the hand-back", 600)
    assert text(group.job(), "step") == "failed" and not group.paused()
    # From then on it is no canister for the manager alone
    assert asked(group, number_of, parts, attempt=2) == "queued"
    assert ended(group, parts[0]) == "failed"
    assert not group.paused()


def test__what_is_being_handed_back_gets_no_other_attempt(
    group: Group, creator: str
) -> None:
    parts, number_of = fresh(group), next(NUMBERS)
    group.fail("found", "crash", grace=5)
    assert asked(group, number_of, parts) == "queued"
    assert ended(group, parts[0]) == "failed"
    group.fail("hand_back", "refuse refuse refuse", grace=5)
    group.settle(hand_back_of(group, parts[1]))
    assert "being handed back" in asked(group, number_of, parts, attempt=2)

    def over() -> bool:
        group.ask("wake")
        return "ended_ns = opt" in group.job()

    wait_until(over, "the end of the hand-back", 600)
    assert text(group.job(), "step") == "done", group.job()
    assert group.ids[MANAGER] not in group.run("canister", "status", parts[1])


def test__what_got_another_deployment_fails_another_attempt(
    group: Group, creator: str
) -> None:
    parts, number_of = fresh(group), next(NUMBERS)
    group.fail("found", "ok ok crash", grace=5)
    assert asked(group, number_of, parts) == "queued"
    assert ended(group, parts[0]) == "failed"
    group.settle(deployment(parts[0], parts[1]))
    # Not refused, or the creator would ask again for ever
    assert asked(group, number_of, parts, attempt=2) == "queued"
    assert ended(group, parts[0]) == "failed"
    assert "part of a deployment" in job_of(group, parts[0])
    assert not group.paused()
    given_to_me(group, parts[0])


def test__a_pause_holds_new_deployments_up(group: Group, creator: str) -> None:
    parts = fresh(group)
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

    new, last = made(group), made(group)
    refused("known to the manager", near, sleeper, last)
    refused("known to the manager", sleeper, web, last)
    refused("known to the manager", sleeper, last, web)
    refused("is named twice", sleeper, sleeper, last)
    refused("is named twice", sleeper, last, last)
    refused("is no new canister", sleeper, ids[MANAGER], last)
    refused("is no new canister", ids[CREATOR], sleeper, last)
    refused("a mail domain like", new, sleeper, last, mail_domain="Example.com")
    refused("a mail domain like", new, sleeper, last, mail_domain="example")
    refused("a mail domain like", new, sleeper, last, mail_domain="a." * 100 + "com")
    refused("be under icp0.io", new, sleeper, last, mail_domain="example.icp0.io")
    group.change(new_per_day="0 : nat64")
    refused("the limit of new deployments", new, sleeper, last)
    group.change(new_per_day="100 : nat64", creator="null")
    refused("the creator only", new, sleeper, last)
    assert "the creator only" in linked(group, 1)
    one = f'opt principal "{ids[CREATOR]}"'
    group.change(creator=one)


def test__a_new_deployment_gets_the_release_that_people_confirmed(
    group: Group, creator: str
) -> None:
    group.approve(real("backend", SECOND), SECOND, real("webmail", SECOND))
    wait_until(lambda: group.group_reached() == 1, "the newer release")
    parts = fresh(group)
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
    info = called(group, parts[1], "info")
    assert f'version = "{SECOND}"' in info
    assert 'mail_domain = opt "example.com"' in info
    group.withdraw()


@pytest.mark.parametrize("urgent", [False, True])
def test__what_comes_first(group: Group, creator: str, urgent: bool) -> None:
    old, stuck, good = (fresh(group) for _ in range(3))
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
    group.change(excess_to="null")
    stuck, number_of = fresh(group), next(NUMBERS)
    group.fail("found", "ok crash", grace=5)
    assert asked(group, number_of, stuck) == "queued"
    assert ended(group, stuck[0]) == "failed"
    # The next attempt also brings the sending canister of its own time, and who
    # gets the excess
    other = fake_principal(513)
    group.change(sender=f'opt principal "{other}"', excess_to=group.present["payer"])
    group.approve(real("backend", THIRD), THIRD, real("webmail", THIRD))
    for reached in (1, 2):
        assert group.group_reached() == reached
        group.confirm(THIRD, reached)
    # What an earlier attempt installed is upgraded, also when it refuses that
    # at first, as while one of its own calls is open
    group.fail("found", "crash", grace=5)
    assert asked(group, number_of, stuck, attempt=2) == "queued"
    assert ended(group, stuck[0]) == "done", job_of(group, stuck[0])
    passed(group, stuck[0], real("backend", THIRD))
    assert linked(group, number_of) == "true"
    given_to_me(group, stuck[0])
    assert other in called(group, stuck[0], "admin_settings")
    gives_excess_away(group, stuck[0])
    group.change(sender=f'opt principal "{SENDER}"')
    # But never to an older one
    newer, number_of = fresh(group), next(NUMBERS)
    group.fail("found", "ok crash", grace=5)
    assert asked(group, number_of, newer) == "queued"
    assert ended(group, newer[0]) == "failed"
    group.ask("pause", '("it is a bad one")')
    parts = fresh(group)
    assert asked(group, next(NUMBERS), parts) == "queued"
    assert f'version = "{THIRD}"' in job_of(group, parts[0])
    group.withdraw()
    group.settle("resume")
    assert ended(group, parts[0]) == "done", job_of(group, parts[0])
    assert f'version = "{FIRST}"' in job_of(group, parts[0])
    assert asked(group, number_of, newer, attempt=2) == "queued"
    assert ended(group, newer[0]) == "failed"
    assert "which is newer" in text(job_of(group, newer[0]), "note")


def test__a_withdrawn_release_goes_to_nobody_new(group: Group, creator: str) -> None:
    parts = fresh(group)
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
    again = asked(group, next(NUMBERS), fresh(group))
    assert "no release has passed" in again
