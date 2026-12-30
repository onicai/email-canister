"""The backend, the webmail and the domain canister of a deployment as one
release, on a local network of its own (manager_group.py): they are upgraded
together, and go back together.

FAR has all three parts, NEAR a backend and a webmail.

$ make build-manager-test build-webmail
$ pytest --network=local --identity=$TEST_IDENTITY test/canister/test_manager_parts.py
"""

# pylint: disable=missing-function-docstring, redefined-outer-name, unused-import

import time
from typing import Dict, Optional, Tuple

import pytest

from .fake_backend import module, webmail_module, webmail_settings
from .manager_group import (
    DOMAIN_OF,
    FAR,
    MAILS,
    MANAGER,
    NEAR,
    PARTS,
    SLEEPER,
    WEBMAIL,
    WEBSITE,
    Group,
    as_long,
    as_version,
    backend,
    going_on,
    group,
    put_old,
    sha,
)
from .support import ROOT, records, text, wait_until
from .test_manager import deployment, new_id
from .test_webmail_canister import look

WEB, DOMAIN = WEBMAIL[FAR], DOMAIN_OF[FAR]
DAY = 86_400


def hashes(group: Group, canister: str = FAR) -> Dict[str, str]:
    """What each part runs"""
    found = {}
    for part in PARTS[canister]:
        status = group.runs(part)
        [line] = [each for each in status.splitlines() if "odule hash" in each]
        found[part] = line.split("0x")[-1].strip()
    return found


def release(group: Group, **changed: bytes) -> Dict[str, str]:
    """Sends one out, and returns what each part of FAR is to run"""
    version = group.next_version()
    wasm = changed.get("backend") or backend(version)
    webmail = changed.get("webmail") or webmail_module(version)
    group.approve(wasm, version, webmail)
    group.start(version, FAR)
    return {FAR: sha(wasm), WEB: sha(webmail), DOMAIN: sha(webmail)}


def test__all_parts_get_the_release(group: Group) -> None:
    put_old(group, FAR)
    wanted = release(group)
    group.went("done")
    assert hashes(group) == wanted
    for part in PARTS[FAR]:
        assert group.snapshots(part) == [group.snapshot(part)]
    told = group.call(WEB, "info")
    # The settings are the installation's. The fake one has no interface, so its
    # fields come as numbers: this one is website
    assert group.ids[FAR] in told and "1_881_020_955 = null" in told
    assert WEBSITE in group.call(DOMAIN, "info")
    # Mail comes in again only once all of them are well
    log = group.events()
    job = f"job {group.newest()}, upgrade of {group.ids[FAR]}"
    lines = [
        f"{job}: look",
        f"{job}, its webmail: look",
        f"{job}, its domain canister: look",
        f"{job}: reserve",
        f"{job}, its webmail: reserve",
        f"{job}, its domain canister: send",
        f"{job}: stop",
        f"{job}: check",
        f"{job}, its webmail: stop",
        f"{job}, its webmail: check",
        f"{job}, its domain canister: stop",
        f"{job}, its domain canister: check",
        f"{job}: finish",
        f"{job}: watch",
        f"{job}, its domain canister: watch",
        f"{job}, its domain canister: done",
    ]
    order = [log.index(line) for line in lines]
    assert order == sorted(order, reverse=True)  # newest first


@pytest.mark.parametrize(
    "part, step, how, ends",
    [
        # At the last part, so that all three go back
        (DOMAIN, "stop", "refuse", "restored"),
        (DOMAIN, "snapshot", "vanish", "restored"),
        (DOMAIN, "install", "refuse", "restored"),
        (DOMAIN, "install", "vanish", "restored"),
        (DOMAIN, "stop", "lose", "done"),
        (DOMAIN, "snapshot", "lose", "done"),
        (DOMAIN, "install", "lose", "done"),
        (DOMAIN, "start", "refuse", "done"),
        (DOMAIN, "info", "refuse", "failed"),
        (DOMAIN, "info", "vanish", "done"),
        (DOMAIN, "snapshot", "trap", "done"),
        (DOMAIN, "install", "trap", "done"),
        # In the middle, where it goes on to the next part, or back from it
        (WEB, "install", "vanish", "restored"),
        (WEB, "install", "lose", "done"),
        (WEB, "install", "trap", "done"),
        (WEB, "info", "refuse", "failed"),
    ],
)
def test__all_parts_have_the_same_version_after_a_failure(
    group: Group, part: str, step: str, how: str, ends: str
) -> None:
    put_old(group, FAR)
    old = hashes(group)
    group.fail(f"{step} {group.ids[part]}", how, grace=5)
    wanted = release(group)
    if how == "trap":
        name = "domain canister" if part == DOMAIN else "webmail"

        def there() -> bool:
            job = group.job()
            return text(job, "step") == step and text(job, "part") == name

        wait_until(there, step, 240)
        time.sleep(3)
        assert there()
        group.upgrade_manager()
    group.went(ends)
    assert hashes(group) == (wanted if ends == "done" else old)
    assert group.paused() == (ends != "done")
    if step == "info" and how == "refuse":
        # Asked before anything is touched
        assert not group.snapshots(FAR)


@pytest.mark.parametrize("step", ["undo_stop", "undo_load", "undo_start"])
@pytest.mark.parametrize("how", ["lose", "refuse", "trap"])
def test__a_webmail_that_is_not_well_takes_all_back(
    group: Group, step: str, how: str
) -> None:
    put_old(group, FAR)
    old = hashes(group)
    group.fail(f"{step} {group.ids[WEB]}", how, grace=5)
    release(group, webmail=webmail_module("9.9.9", name=f"{step} {how}"))
    if how == "trap":
        wait_until(lambda: text(group.job(), "step") == step, step, 240)
        time.sleep(3)
        group.upgrade_manager()
    group.went("restored")
    assert "its webmail says that it is version 9.9.9" in group.note()
    assert hashes(group) == old and group.paused()
    # The domain canister was never touched
    assert not group.snapshots(DOMAIN)


def test__a_webmail_without_an_answer_takes_all_back(group: Group) -> None:
    put_old(group, FAR)
    old = hashes(group)
    release(group, webmail=webmail_module(group.next_version(), says="nothing"))
    group.went("restored")
    assert "its webmail gives no answer" in group.note()
    assert hashes(group) == old


def test__a_webmail_that_stays_silent_is_not_waited_for_too_long(
    group: Group,
) -> None:
    put_old(group, FAR)
    old = hashes(group)
    version = f"2.0.{group.releases + 1}"
    # From four minutes before mail comes in, there is no time left to wait
    until = time.time_ns() + 390 * 10**9
    # It answers the look. The start waits, so that the check is what fails.
    group.fail(f"start {group.ids[WEB]}", "vanish", grace=60)
    release(group, backend=backend(version, held_until_ns=until))

    def starts() -> bool:
        job = group.job()
        return text(job, "step") == "start" and text(job, "part") == "webmail"

    wait_until(starts, "the webmail's start", 240)
    group.fail(f"info {group.ids[WEB]}", " ".join(["vanish"] * 500), grace=5)
    group.went("restored")
    assert "its webmail gives no answer" in group.note()
    assert hashes(group) == old


def test__a_webmail_with_an_unreadable_answer_goes_back_in_time(
    group: Group,
) -> None:
    put_old(group, FAR)
    old = hashes(group)
    version = f"2.0.{group.releases + 1}"
    until = time.time_ns() + 390 * 10**9
    group.fail("", "", grace=5, run=400)
    # Reading it traps, and only a run that is over is tried again
    release(
        group,
        backend=backend(version, held_until_ns=until),
        webmail=module(f"unreadable {version}", {"info": b"DIDL\0\1\x71\2no"}),
    )
    group.went("restored")
    assert hashes(group) == old


def test__a_webmail_with_an_unreadable_answer_holds_nobody_up(group: Group) -> None:
    put_old(group, FAR)
    version = group.next_version()
    known = module(f"unreadable {version}", {"info": b"DIDL\0\1\x71\2no"})
    group.approve(backend(version), version, known)
    group.withdraw()
    group.install(WEB, known)
    group.fail("", "", grace=5, run=5)
    release(group)
    group.went("failed")
    assert "says nothing of itself that can be read" in group.note()
    assert group.paused() and not group.snapshots(FAR)


def test__mail_comes_in_when_only_the_webmail_cannot_go_back(group: Group) -> None:
    put_old(group, FAR)
    group.fail(f"start {group.ids[WEB]}", "vanish", grace=60)
    wanted = release(group)

    def starts() -> bool:
        job = group.job()
        return text(job, "step") == "start" and text(job, "part") == "webmail"

    wait_until(starts, "the webmail's start", 240)
    theirs = webmail_module("9.9.6")
    group.upgrade_by_hand(theirs, WEB)
    group.went("failed")
    # It ended the hold, and did not leave that to the time
    job = f"job {group.newest()}, upgrade of {group.ids[FAR]}"
    assert f"{job}: finish" in group.events() and group.paused()
    ran = hashes(group)
    assert ran[FAR] == wanted[FAR] and ran[WEB] == sha(theirs)


def test__a_release_withdrawn_halfway_goes_back(group: Group) -> None:
    put_old(group, FAR)
    old = hashes(group)
    group.fail(f"snapshot {group.ids[WEB]}", "trap", run=30)
    release(group)
    wait_until(lambda: group.snapshots(WEB) != [], "its webmail's snapshot", 240)
    group.withdraw()
    group.fail("", "")
    group.went("cancelled")
    assert "was withdrawn" in group.note() and not group.paused()
    assert hashes(group) == old


def test__too_late_only_the_webmail_goes_back(group: Group) -> None:
    put_old(group, FAR)
    old = hashes(group)
    version = f"2.0.{group.releases + 1}"
    # Mail comes in five minutes from now, and the webmail's way back takes longer
    until = time.time_ns() + 300 * 10**9
    group.fail(f"undo_load {group.ids[WEB]}", " ".join(["refuse"] * 25), grace=60)
    wanted = release(
        group,
        backend=backend(version, held_until_ns=until),
        webmail=webmail_module("9.9.7"),
    )
    group.went("failed")
    assert "too late to restore by itself" in group.note() and group.paused()
    assert hashes(group) == {**old, FAR: wanted[FAR]}
    # A second try is no better, and takes the first one's webmail snapshot
    undone = group.newest()
    group.settle("resume")
    group.try_again(FAR)
    group.went("restored")
    assert hashes(group) == {**old, FAR: wanted[FAR]}
    # Until people decide: to go back, for which the backend's is enough
    group.settle(f"restore = {undone} : nat64")
    group.went("restored")
    assert hashes(group) == old


def test__a_restore_takes_all_parts_back(group: Group) -> None:
    put_old(group, FAR)
    old = hashes(group)
    wanted = release(group)
    group.went("done")
    assert hashes(group) == wanted
    group.settle(f"restore = {group.newest()} : nat64")
    group.went("restored")
    assert hashes(group) == old
    assert "waits_since_ns = null" in group.ask("status")


def test__a_restore_without_one_of_the_snapshots_touches_nothing(
    group: Group,
) -> None:
    put_old(group, FAR)
    wanted = release(group)
    group.went("done")
    group.run("canister", "snapshot", "delete", WEB, group.snapshot(WEB))
    group.settle(f"restore = {group.newest()} : nat64")
    group.went("failed")
    assert "the snapshot is gone" in group.note()
    assert hashes(group) == wanted


@pytest.mark.parametrize("approved", ["during", "after"])
def test__a_restore_also_undoes_the_second_half(group: Group, approved: str) -> None:
    put_old(group, FAR)
    old = hashes(group)
    version = f"2.0.{group.releases + 1}"
    broken = backend(version, held_until_ns=None)
    wanted = release(group, backend=broken)
    group.went("failed")
    first = group.newest()
    # Mail came in, so the backend stays, and the webmail was not touched
    assert hashes(group) == {**old, FAR: wanted[FAR]}
    group.settle("resume")
    restore = f"restore = {first} : nat64"
    if approved == "during":
        # Before the second try took the webmail's snapshot
        group.fail("send", "refuse")
        group.try_again(FAR)
        wait_until(lambda: "send: " in group.note(), "the first try to send")
        group.settle(restore)
        group.went("restored")
        assert hashes(group) == old
        return
    group.try_again(FAR)
    group.went("done")
    assert hashes(group) == wanted
    alone = f"(variant {{ restore = {group.newest()} : nat64 }})"
    assert "no snapshot of the backend" in group.call(MANAGER, "propose", alone)
    group.settle(restore)
    group.went("restored")
    assert hashes(group) == old


def test__a_webmail_without_cycles_pauses_nobody(group: Group) -> None:
    """It gives no answer then, which is no fault of the release"""
    put_old(group, FAR)
    old = hashes(group)
    memory = ("canister", "settings", "update", WEB, "--memory-allocation")
    group.run(*memory, "20gib", "-f")
    group.set_reserve(WEB, 90)  # 48 T for that memory, and it has 20
    try:
        release(group)
        group.went("skipped")
        assert "its webmail has too few cycles" in group.note()
        assert not group.paused()
        group.withdraw()
    finally:
        # First, as a frozen canister cannot pay for any other call
        group.set_reserve(WEB, 30)
        group.run(*memory, "0", "-f")
    assert hashes(group) == old


def test__one_part_without_cycles_leaves_all_as_they_are(group: Group) -> None:
    put_old(group, FAR)
    old = hashes(group)
    group.set_reserve(FAR, 90)
    memory = ("canister", "settings", "update", WEB, "--memory-allocation")
    group.run(*memory, "20gib", "-f")
    try:
        wanted = release(group)
        group.went("skipped")
        assert "its webmail has too few cycles" in group.note()
        assert hashes(group) == old and not group.paused()
        assert not any(group.snapshots(part) for part in PARTS[FAR])
    finally:
        group.run(*memory, "0", "-f")
    # Its backend's reserve was lowered by then
    group.fail("", "", grace=5)

    def raised() -> bool:
        group.ask("wake")
        return group.reserve(FAR) == 90 * DAY or hashes(group) == wanted

    wait_until(raised, "its own reserve, or the next try", 240)


def test__a_part_that_has_the_release_is_only_checked(group: Group) -> None:
    put_old(group, FAR)
    version = f"2.0.{group.releases + 1}"
    webmail = webmail_module(version)
    group.install_webmail(FAR, webmail)
    wanted = release(group, webmail=webmail)
    group.went("done")
    assert hashes(group) == wanted
    assert group.snapshot(FAR) and not group.snapshot(WEB)
    # The other way round, mail is never refused
    put_old(group, FAR)
    version = f"2.0.{group.releases + 1}"
    wasm = backend(version, held_until_ns=None)
    group.install(FAR, wasm)
    wanted = release(group, backend=wasm)
    group.went("done")
    assert hashes(group) == wanted
    assert group.snapshot(WEB) and not group.snapshot(FAR)


@pytest.mark.parametrize(
    "part, settings, why",
    [
        (WEB, (NEAR, None), "its webmail belongs to another backend"),
        (WEB, (FAR, WEBSITE), "its webmail only sends browsers on"),
        (DOMAIN, (NEAR, WEBSITE), "its domain canister belongs to another"),
        (DOMAIN, (FAR, None), "its domain canister shows a webmail"),
        (WEB, None, "its webmail says nothing of itself"),
    ],
)
def test__a_part_that_is_not_the_deployments_stops_it(
    group: Group, part: str, settings: Optional[Tuple[str, Optional[str]]], why: str
) -> None:
    put_old(group, FAR)
    version = group.next_version()
    known = webmail_module(version, says=None if settings else "nothing")
    group.approve(backend(version), version, known)
    group.withdraw()
    path = group.folder / "other.args"
    who, website = settings or (FAR, None)
    path.write_bytes(webmail_settings(group.ids[who], website))
    group.install(part, known, args=path)
    before = hashes(group)
    release(group)
    group.went("failed")
    assert why in group.note(), group.note()
    assert hashes(group) == before and group.paused()
    assert not group.snapshots(FAR)


def handing_back(group: Group, backend_of: str = FAR) -> str:
    """The action, to this test's identity"""
    return (
        f'hand_back = record {{ canister = principal "{group.ids[backend_of]}"; '
        f'controllers = vec {{ principal "{group.me}" }} }}'
    )


def hand_back(group: Group, backend_of: str = FAR) -> None:
    group.settle(handing_back(group, backend_of))


def test__a_webmail_taken_from_the_manager_leaves_the_old_versions(
    group: Group,
) -> None:
    put_old(group, FAR)
    old = hashes(group)
    group.change(keep=1)
    for part in (FAR, DOMAIN):
        group.set_reserve(part, 90)
    group.fail(f"stop {group.ids[WEB]}", "vanish", grace=60)
    release(group)

    def there() -> bool:
        job = group.job()
        return text(job, "step") == "stop" and text(job, "part") == "webmail"

    wait_until(there, "the webmail's stop", 240)
    controllers = ("canister", "settings", "update", WEB)
    group.run(*controllers, "--remove-controller", group.ids[MANAGER], "-f")
    group.fail("raise", " ".join(["refuse"] * 500), grace=5)
    group.went("restored")
    assert "no controller of its webmail" in group.events()
    assert hashes(group) == old and group.ended_at(FAR)
    group.withdraw()  # or it would get the release again

    # That webmail can go to another backend now, but this backend cannot
    def said(*parts: str) -> str:
        ids = (group.ids[part] for part in parts)
        return group.call(MANAGER, "propose", f"(variant {{ {deployment(*ids)} }})")

    assert "part of another deployment" in said(SLEEPER, FAR)
    group.ask("cancel", f"({new_id(said(SLEEPER, WEB))} : nat64)")

    # The other two get their reserve back all the same, also the one that is no
    # part any more
    assert group.reserve(DOMAIN) == 30 * DAY
    group.run(*controllers, "--add-controller", group.ids[MANAGER], "-f")
    group.settle("resume")
    # Whoever approves this read of the parts from before
    waits = new_id(group.ask("propose", f"(variant {{ {handing_back(group)} }})"))
    group.settle(deployment(group.ids[FAR], group.ids[WEB]))
    assert group.state(waits) == "void"
    assert not group.ended_at(FAR)
    group.fail("", "", grace=5)
    for part in (FAR, DOMAIN):

        def raised(part: str = part) -> bool:
            group.ask("wake")
            return group.reserve(part) == 90 * DAY

        wait_until(raised, f"the reserve of {part}", 240)

    # One refusal does not leave a part out of a hand-back
    group.fail(f"status {group.ids[WEB]}", "refuse", grace=5)
    hand_back(group)
    group.went("done")
    assert group.ids[MANAGER] not in group.runs(WEB)
    group.change(keep=3600)
    group.add(FAR)


@pytest.mark.parametrize(
    "step, its_own", [("start", ""), ("install", ""), ("start", "9.9.9")]
)
def test__a_webmail_lost_with_the_new_version_keeps_the_backend_new(
    group: Group, step: str, its_own: str
) -> None:
    put_old(group, FAR)
    old = hashes(group)
    controllers = ("canister", "settings", "update", WEB)
    if step == "install" or its_own:
        # Then only its public status says what it runs
        group.run(*controllers, "--status-visibility", "public", "-f")
    if step == "start":
        group.fail(f"start {group.ids[WEB]}", "vanish", grace=60)
    else:
        group.fail(f"install {group.ids[WEB]}", "trap", grace=60, run=60)
    wanted = release(group)

    def there() -> bool:
        job = group.job()
        return text(job, "step") == step and text(job, "part") == "webmail"

    wait_until(there, f"the webmail's {step}", 240)
    if step == "install":
        wait_until(
            lambda: wanted[WEB] in group.run("canister", "status", WEB), "the new wasm"
        )
    group.run(*controllers, "--remove-controller", group.ids[MANAGER], "-f")
    if its_own:
        # Those who took it install a version of their own
        third = webmail_module(its_own)
        group.upgrade_by_hand(third, WEB)
        wanted[WEB] = sha(third)
    group.change(look_again=20)
    group.fail("", "", grace=5)
    # Not added again before the last look, which is at the parts it has now
    wait_until(lambda: group.ended_at(FAR), "that the webmail is lost", 240)
    again = group.call(MANAGER, "propose", f"(variant {{ {group.deployment(FAR)} }})")
    assert "its last job has not ended yet" in again
    group.went("failed")
    group.change(look_again=1)
    group.run("canister", "start", WEB)
    assert hashes(group) == {**wanted, DOMAIN: old[DOMAIN]}
    group.run(*controllers, "--status-visibility", "controllers", "-f")
    job = f"job {group.newest()}, upgrade of {group.ids[FAR]}"
    assert f"{job}: finish" in group.events() and group.ended_at(FAR)
    group.withdraw()
    group.settle("resume")
    group.add(FAR)


def test__one_that_is_added_again_has_passed_nothing(group: Group) -> None:
    put_old(group)
    webmail = WEBMAIL[NEAR]
    controllers = ("canister", "settings", "update", webmail)
    group.fail(f"start {group.ids[webmail]}", "vanish", grace=60)
    version = group.next_version()
    group.approve(backend(version), version)
    group.start(version, NEAR)

    def starts() -> bool:
        job = group.job()
        return text(job, "step") == "start" and text(job, "part") == "webmail"

    wait_until(starts, "the webmail's start", 240)
    group.run(*controllers, "--remove-controller", group.ids[MANAGER], "-f")
    group.change(look_again=30)
    group.fail("", "", grace=5)
    wait_until(lambda: group.ended_at(NEAR), "that the webmail is lost", 240)
    # It is the manager's again before the last look, which then finds all well
    group.run("canister", "start", webmail)
    group.run(*controllers, "--add-controller", group.ids[MANAGER], "-f")
    group.went("done")
    group.change(look_again=1)
    assert "passed = opt" in group.listed(NEAR)
    group.withdraw()
    group.settle("resume")
    group.add(NEAR)
    assert not group.ended_at(NEAR) and "passed = null" in group.listed(NEAR)


def test__a_webmail_goes_to_another_backend(group: Group) -> None:
    put_old(group, FAR)
    controllers = ("canister", "settings", "update")
    group.run(*controllers, FAR, "--remove-controller", group.ids[MANAGER], "-f")
    group.fail("", "", grace=5)
    release(group)
    group.went("failed")
    assert group.ended_at(FAR)
    group.withdraw()
    group.settle("resume")
    for part in (FAR, SLEEPER):
        group.run(*controllers, part, "--add-controller", group.ids[MANAGER], "-f")
    group.settle(deployment(group.ids[SLEEPER], group.ids[WEB]))
    [has] = [
        each for each in records(group.ask("deployments")) if group.ids[SLEEPER] in each
    ]
    assert group.ids[WEB] in has

    # The rest of the old deployment is handed back, without that webmail. Until
    # that is over, nothing else of it can go elsewhere
    group.fail("hand_back", "vanish", grace=60)
    hand_back(group)
    wait_until(lambda: group.at("hand_back"), "the hand-back")
    ids = (group.ids[MAILS], group.ids[DOMAIN])
    said = group.call(MANAGER, "propose", f"(variant {{ {deployment(*ids)} }})")
    assert f"{group.ids[DOMAIN]} is part of another deployment" in said
    group.fail("", "", grace=5)
    group.went("done")
    for part in (FAR, DOMAIN):
        assert group.ids[MANAGER] not in group.runs(part)
    assert group.ids[MANAGER] in group.runs(WEB)
    hand_back(group, SLEEPER)
    group.went("done")
    group.add(FAR)


def test__a_restore_leaves_out_what_is_no_part_any_more(group: Group) -> None:
    put_old(group, FAR)
    old = hashes(group)
    release(group)
    group.went("done")
    undone = group.newest()
    # Another release that only the domain canister does not have yet: it takes
    # the place of that one's first snapshot
    version = f"2.0.{group.releases + 1}"
    wasm, webmail = backend(version), webmail_module(version)
    group.upgrade_by_hand(wasm, FAR)
    group.upgrade_by_hand(webmail, WEB)
    first = group.snapshots(DOMAIN)
    wanted = release(group, backend=wasm, webmail=webmail)
    group.went("done")
    assert len(first) == 1 and first != group.snapshots(DOMAIN)
    # The manager loses the domain canister, and it is added again without it
    controllers = ("canister", "settings", "update", DOMAIN)
    group.run(*controllers, "--remove-controller", group.ids[MANAGER], "-f")
    group.fail("", "", grace=5)
    release(group)
    group.went("failed")
    assert group.ended_at(FAR)
    group.withdraw()
    group.settle("resume")
    group.settle(deployment(group.ids[FAR], group.ids[WEB]))
    group.settle(f"restore = {undone} : nat64")
    group.went("restored")
    assert hashes(group) == {**old, DOMAIN: wanted[DOMAIN]}
    group.settle("resume")
    hand_back(group)
    group.went("done")
    group.add(FAR)


def test__what_goes_back_by_itself_takes_its_snapshots_along(group: Group) -> None:
    def controller(part: str, change: str) -> None:
        ours = (f"--{change}-controller", group.ids[MANAGER], "-f")
        group.run("canister", "settings", "update", part, *ours)

    def added_without(part: str, *others: str) -> None:
        """The manager loses the part, and people add the deployment anew"""
        controller(part, "remove")
        group.fail("", "", grace=5)
        release(group)
        group.went("failed")
        assert group.ended_at(FAR)
        group.withdraw()
        group.settle("resume")
        controller(part, "add")
        group.settle(deployment(*(group.ids[other] for other in others)))

    put_old(group, FAR)
    release(group)
    group.went("done")
    undone = group.newest()
    added_without(DOMAIN, FAR, WEB)
    assert group.snapshot(DOMAIN, 1)
    hand_back(group, DOMAIN)
    group.went("done")
    assert not group.snapshot(DOMAIN, 2) and group.snapshots(DOMAIN)
    # Once it is a part again, no restore leaves it out without a word
    controller(DOMAIN, "add")
    added_without(WEB, FAR, WEB, DOMAIN)
    restore = f"(variant {{ restore = {undone} : nat64 }})"
    assert "no snapshot of all its parts" in group.call(MANAGER, "propose", restore)


def test__the_real_webmail_keeps_its_settings(group: Group) -> None:
    put_old(group, FAR)
    build = (ROOT / "build/webmail.wasm").read_bytes()
    first, second = as_long("3.0.1"), as_long("3.0.2")
    old = backend(first)
    group.approve(old, first, as_version(build, first))
    group.withdraw()
    group.install(FAR, old)
    for part, shows, domain in (
        (WEB, f"webmail = {look()}", "mail.example.com"),
        (DOMAIN, f'website = "{WEBSITE}"', "example.com"),
    ):
        path = group.folder / f"{part}.did"
        path.write_text(
            f'(record {{ backend = principal "{group.ids[FAR]}"; network = "local"; '
            f'domains = vec {{ "{domain}" }}; mail_domain = null; '
            f"shows = variant {{ {shows} }} }})"
        )
        group.install(part, as_version(build, first), args=path, form="candid")
    new, webmail = backend(second), as_version(build, second)
    group.approve(new, second, webmail)
    group.start(second, FAR)
    group.went("done")
    assert hashes(group) == {FAR: sha(new), WEB: sha(webmail), DOMAIN: sha(webmail)}
    for part, kept in ((WEB, "mail.example.com"), (DOMAIN, WEBSITE)):
        told = group.call(part, "info")
        assert f'version = "{second}"' in told and kept in told
