"""The instructions of the calls that carry the most bytes, on a local replica.

$ make build-test
$ make build-relay-stub
$ icp network start -d
$ pytest --network=local --identity=$TEST_IDENTITY test/canister/test_costs.py

Prints one table, also into the run summary on CI, so that a toolchain or
build change can be measured against the run before it. A query cannot keep a
count, so each query is measured through its dev_cost_ twin: an update that
does the same, its reply included.

Reinstalls the email-canister-test and relay_stub canisters, which erases
their state.
"""

# pylint: disable=missing-function-docstring, redefined-outer-name, unused-argument

import os
import re
from typing import Dict, List, Tuple

import pytest

from .support import (
    CANISTER_NAME,
    DOMAIN,
    OK,
    add_mailbox,
    call,
    deliver,
    icp,
    mail,
    number,
    search,
    wait_until_drained,
)
from .test_export import freeze, thaw
from .test_mailbox import USER_A, principal_of, seed
from .test_outbox import STUB, send
from .test_storage import cost

KB = 1_000
CHUNK = 1_900_000  # the largest chunk mail_export_chunk gives


@pytest.fixture(scope="module", autouse=True)
def canister(network: str, identity: str) -> None:
    icp(
        "deploy", CANISTER_NAME, STUB, "--mode", "reinstall", "--yes", identity=identity
    )
    call("admin_set_domain", f'("{DOMAIN}")')
    add_mailbox("alice", principal_of(USER_A))
    stub_id = icp("canister", "status", STUB, "--id-only", identity=identity).strip()
    call("admin_set_bridge", f'(principal "{stub_id}")')


def received(subject: str, size: int) -> Tuple[int, int]:
    """Delivers a message with a body of `size` bytes to alice, and returns
    the cost of smtp_request and the message's uid"""
    output = deliver(
        subject, f"<{subject}@sender.example>", to="alice", body=b"x" * size
    )
    assert re.search(OK, output), output
    spent = cost("smtp_request")
    wait_until_drained()
    hits = search(subject)
    assert len(hits) == 1, hits
    return spent, hits[0][1]


def read(uid: int) -> int:
    output = mail("dev_cost_mail_get", "alice", f"({uid} : nat64)", USER_A)
    assert "raw" in output, output[:500]
    return cost("dev_cost_mail_get")


def newsletter(size: int) -> bytes:
    """HTML as a large newsletter has it: a style sheet, and rows of nested
    tables with inline styles and links"""
    css = "".join(
        f".c{n}{{color:#333;font-size:{12 + n % 9}px;display:block}}"
        f"@media (max-width:600px){{.c{n}{{display:none!important}}}}"
        for n in range(200)
    )
    row = (
        '<table width="100%" style="border:0"><tr><td class="c{n}" style="padding:'
        '10px;background-color:#ffffff"><p style="margin:0;color:#222222;font-size:'
        '14px">Offer {n} of today</p><a href="https://shop.example/{n}?a=1&amp;b=2" '
        'style="color:#0066cc"><span>See it</span></a></td></tr></table>'
    )
    html = f"<html><head><style>{css}</style></head><body><div>"
    n = 0
    while len(html) < size:
        html += row.replace("{n}", str(n % 200))
        n += 1
    return (html + "</div></body></html>").encode()


def hostile(size: int) -> bytes:
    """HTML that takes the reader the most work: every element is deep, and each
    is held against thousands of rules"""
    css = "".join(f"i div div .c{{color:#{n:06x}}}" for n in range(4900))
    html = f"<style>{css}</style>" + "<div>" * 480
    return (html + "<p class=c>x</p>" * ((size - len(html)) // 16)).encode()


def deep(size: int) -> bytes:
    """HTML whose every end tag is held against hundreds of open elements"""
    return b"<span>" * 480 + b"</i>" * (size // 4)


def searched(size: int) -> bytes:
    """HTML with one long attribute, in which each rule searches a long text"""
    rule = '[title*="' + "a" * 1900 + 'b"]{color:red}'
    html = f"<style>{rule * 40}</style><p title='"
    return (html + "a" * (size - len(html)) + "'>x</p>").encode()


def compared(size: int) -> bytes:
    """HTML whose every element is held against hundreds of long texts"""
    rule = '[lang="' + "a" * 1900 + '"]{color:red}'
    html = f"<style>{rule * 450}</style>"
    return (html + "<p lang>" * ((size - len(html)) // 8)).encode()


def read_as_agent(access: str, html: bytes, subject: str) -> Tuple[int, str]:
    """Delivers the HTML mail to alice, and returns what reading it as the agent
    costs and gives"""
    output = deliver(
        subject,
        f"<{subject}@sender.example>",
        to="alice",
        body=html,
        extra_headers='record { name = "Content-Type"; '
        'value = " text/html; charset=utf-8\\r\\n" }; ',
    )
    assert re.search(OK, output), output
    wait_until_drained()
    uid = search(subject)[0][1]
    output = call(
        "dev_agent_read",
        f'("{access}", "alice", {uid} : nat64, 1 : nat64)',
        "anonymous",
    )
    return cost("dev_agent_read"), output


def test__what_an_agent_reads_costs(capsys: object) -> None:
    assert call("admin_set_agents", "(true)") == "()"
    connected = call(
        "dev_agent_connect", '("Helper", vec { "alice" }, 1 : nat64)', USER_A
    )
    token = re.search(r'"(eca_[0-9a-f]{64})"', connected)
    assert token, connected
    rows = []
    for label, html, subject, cut in (
        ("a newsletter of 100 KB", newsletter(100 * KB), "newsletter100", False),
        ("a newsletter of 500 KB", newsletter(500 * KB), "newsletter500", False),
        ("a hostile mail of 1.9 MB", hostile(1_900 * KB), "hostile1900", True),
        ("a deep mail of 1.9 MB", deep(1_900 * KB), "deep1900", True),
        ("a searched mail of 1.9 MB", searched(1_900 * KB), "searched1900", True),
        ("a compared mail of 1.9 MB", compared(1_900 * KB), "compared1900", True),
    ):
        spent, output = read_as_agent(token.group(1), html, subject)
        assert ("cut = true" in output) == cut, output[-500:]
        if not cut:
            assert "Offer 1 of today" in output, output[:500]
        rows.append((label, spent))
    with capsys.disabled():  # type: ignore[attr-defined]
        for label, spent in rows:
            print(f"\nAn agent reads {label}: {spent:,} instructions")
    summary = os.environ.get("GITHUB_STEP_SUMMARY")
    if summary:
        with open(summary, "a", encoding="utf-8") as out:
            for label, spent in rows:
                out.write(f"\nAn agent reads {label}: {spent:,} instructions\n")
    # An update may use 40B
    assert max(spent for _, spent in rows) < 10_000_000_000, rows


def test__the_costs_of_the_largest_calls(capsys: object) -> None:
    rows: List[Tuple[str, int]] = []

    uids: Dict[str, int] = {}
    for size, label in ((2 * KB, "2 KB"), (100 * KB, "100 KB"), (1_900 * KB, "1.9 MB")):
        spent, uids[label] = received(f"costof{size}", size)
        rows.append((f"smtp_request of {label}", spent))

    first = send(USER_A, cid="cost-retry")
    rows.append(("mail_send, no attachment", cost("mail_send")))
    send(USER_A, attachment=b"a" * 1_000_000)
    attached = cost("mail_send")
    rows.append(("mail_send with 1 MB attached", attached))
    # A retry is answered with the first message, and counted as its own call
    assert send(USER_A, cid="cost-retry") == first
    retried = cost("mail_send")
    assert 0 < retried < attached, f"{retried:,} after {attached:,}"
    rows.append(("mail_send, a retry", retried))

    for label in ("100 KB", "1.9 MB"):
        rows.append((f"mail_get of {label}", read(uids[label])))

    seed("alice", 200)
    output = mail(
        "dev_cost_mail_list",
        "alice",
        "(record { folder = 0 : nat64; cursor = null; limit = 100 : nat64 })",
        USER_A,
    )
    assert len(re.findall(r"\buid = ", output)) == 100, output[:500]
    rows.append(("mail_list of 100", cost("dev_cost_mail_list")))

    size, started, _ = freeze(USER_A)
    try:
        assert size >= CHUNK, size
        output = mail(
            "dev_cost_mail_export_chunk",
            "alice",
            f"(record {{ offset = 0 : nat64; length = {CHUNK} : nat64 }})",
            USER_A,
        )
        assert number(output, "started_ns") == started, output[-500:]
    finally:
        thaw(USER_A, started)
    rows.append(("mail_export_chunk of 1.9 MB", cost("dev_cost_mail_export_chunk")))

    table = "| Call | Instructions |\n|---|---:|\n" + "".join(
        f"| {label} | {spent:,} |\n" for label, spent in rows
    )
    with capsys.disabled():  # type: ignore[attr-defined]
        print("\n" + table)
    summary = os.environ.get("GITHUB_STEP_SUMMARY")
    if summary:
        with open(summary, "a", encoding="utf-8") as out:
            out.write("\n" + table)

    # Loose bounds, a guard against a large slowdown only. A 1.9 MB reply alone
    # counts about 95M instructions: the IC charges each byte appended to a
    # reply as 50 instructions, in the count the canister reads.
    bounds = {
        "mail_send, no attachment": 50_000_000,
        "mail_send with 1 MB attached": 300_000_000,
        "mail_get of 100 KB": 60_000_000,
        "mail_get of 1.9 MB": 500_000_000,
        "mail_list of 100": 100_000_000,
        "mail_export_chunk of 1.9 MB": 500_000_000,
    }
    for label, spent in rows:
        if label in bounds:
            assert 0 < spent < bounds[label], f"{label}: {spent:,} instructions"
