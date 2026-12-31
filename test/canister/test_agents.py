"""The members' AI agents, on a local replica: an agent's access outlasts an
upgrade, and ends at its next question once its person's does; and a draft is
sent and deleted, or neither. native/test_agents.cpp and test_drafts.cpp have
the rules themselves.

$ make build-test
$ icp network start -d
$ pytest --network=local --identity=$TEST_IDENTITY test/canister/test_agents.py

Reinstalls the email-canister-test canister, which erases its mail.
"""

# pylint: disable=missing-function-docstring, redefined-outer-name, unused-argument

import re

import pytest

from .support import CANISTER_NAME, DOMAIN, add_mailbox, call, icp, mail, number
from .test_mailbox import USER_A, USER_B, principal_of
from .test_storage import upgrade


@pytest.fixture(scope="module", autouse=True)
def canister(network: str, identity: str) -> None:
    icp("deploy", CANISTER_NAME, "--mode", "reinstall", "--yes", identity=identity)
    call("admin_set_domain", f'("{DOMAIN}")')
    for local, user in (("alice", USER_A), ("team", USER_A), ("bob", USER_B)):
        assert "error" not in add_mailbox(local, principal_of(user)).lower()


def opens(access: str, local: str) -> bool:
    """Whether the agent with the access token may use the mailbox"""
    asked = call("dev_agent_asks", f'("{access}", "{local}")', "anonymous")
    answer = re.search(r"\b(true|false)\b", asked)
    assert answer, asked
    return answer.group(1) == "true"


def test__an_agent_outlasts_an_upgrade_and_ends_with_its_person(identity: str) -> None:
    connect = '("Helper", vec { "alice"; "team" }, 1 : nat64)'
    assert "turned off" in call("dev_agent_connect", connect, USER_A)
    assert call("admin_set_agents", "(true)") == "()"
    # Its person has no such mailbox
    assert "no such mailbox" in call("dev_agent_connect", connect, USER_B)
    connected = call("dev_agent_connect", connect, USER_A)
    token = re.search(r'"(eca_[0-9a-f]{64})"', connected)
    assert token, connected
    access = token.group(1)
    assert opens(access, "alice") and opens(access, "team")
    assert not opens(access, "bob")
    # An access token is no sign-in: the methods of members know principals only
    assert access not in call("mail_agents", "()", USER_A)
    assert access not in call("admin_agents")

    left = f'("{access}", "alice", vec {{ "a@b.example" }}, "Kept", "b")'
    assert "nat64" in call("dev_agent_draft", left, "anonymous")

    assert upgrade(identity) == ""
    assert opens(access, "alice") and opens(access, "team")
    assert 'agent = opt "Helper"' in mail("mail_drafts", "alice", "()", USER_A)

    member = f'principal "{principal_of(USER_A)}"'
    assert "error" not in call("admin_remove_member", f'("team", {member})').lower()
    assert opens(access, "alice") and not opens(access, "team")
    agent = number(call("mail_agents", "()", USER_A), "id")
    assert "no such agent" in call("mail_agent_remove", f"({agent} : nat64)", USER_B)
    assert opens(access, "alice")
    assert call("mail_agent_remove", f"({agent} : nat64)", USER_A) == "()"
    assert not opens(access, "alice")


def test__a_draft_is_sent_and_deleted_or_neither() -> None:
    call("admin_set_bridge", f'(principal "{principal_of(USER_B)}")')
    draft = (
        '(record { id = null; revision = 0 : nat64; to = vec { "a@b.example" }; '
        'cc = vec {}; bcc = vec {}; subject = "Whole"; body = "b" })'
    )
    draft_id = number(mail("mail_draft_put", "bob", draft, USER_B), "id")
    send = (
        f"({draft_id} : nat64, 1 : nat64, "
        'record { client_id = "whole"; to = vec { "a@b.example" }; cc = vec {}; '
        'bcc = vec {}; subject = "Whole"; html_body = "b"; attachments = vec {} })'
    )
    outbox = "(record { cursor = null; limit = 10 : nat64 })"
    # The draft is deleted first: a message that is refused or cannot be stored
    # has to undo that
    nobody = send.replace('to = vec { "a@b.example" }', "to = vec {}")
    assert "no recipients" in mail("mail_draft_send", "bob", nobody, USER_B)
    call("dev_fail_statements", '("INSERT INTO outbox(")')
    try:
        assert "could not be stored" in mail("mail_draft_send", "bob", send, USER_B)
    finally:
        call("dev_fail_statements", '("")')
    assert "Whole" not in mail("mail_outbox_list", "bob", outbox, USER_B)
    assert "Whole" in mail("mail_drafts", "bob", "()", USER_B)
    assert "nat64" in mail("mail_draft_send", "bob", send, USER_B)
    assert "Whole" in mail("mail_outbox_list", "bob", outbox, USER_B)
    assert "Whole" not in mail("mail_drafts", "bob", "()", USER_B)
