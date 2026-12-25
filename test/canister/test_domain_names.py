"""The checks of a deployment's own names, on a local replica: what they ask,
what they say is missing, and when they register a name. The custom-domain
service and the DNS resolvers are played by the test, which gives their
answers; one test asks the real ones.

$ make build-test build-webmail
$ icp network start -d
$ pytest --network=local --identity=$TEST_IDENTITY test/canister/test_domain_names.py

Reinstalls the email-canister-test and webmail-wasm canisters.
"""

# pylint: disable=missing-function-docstring, redefined-outer-name

import hashlib
import json
import re
import time
from typing import Dict, Iterator, List, Optional

import dns.message
import dns.rcode
import dns.rrset
import pytest

from .support import (
    CANISTER_NAME,
    add_mailbox,
    call,
    candid_blob,
    canister_id,
    icp,
    number,
    text,
    transformed,
    wait_until,
)
from .test_mailbox import USER_A, USER_B, principal_of
from .test_storage import upgrade
from .test_webmail_canister import WEBMAIL, ask, settings

SERVICE = "https://icp0.io/custom-domains/v1/"
GATEWAY = "MX boundary.dfinity.network"
HOSTS = ["10 mx1.gateway.example.", "10 mx2.gateway.example."]
WANTED = ["10 mx1.gateway.example", "10 mx2.gateway.example"]
DOMAIN = "example.com"
MAIL = "mail.example.com"
OTHER = "ryjl3-tyaaa-aaaaa-aaaba-cai"
DOMAIN_CANISTER = "rrkah-fqaaa-aaaaa-aaaaq-cai"
CODE = "0123456789abcdef0123456789abcdef"
EDGE = ".icp1.io"
FILE = f"https://{DOMAIN}/.well-known/ic-smtp-canister-id"


class Deployment:
    """The backend, and what the test answers it"""

    def __init__(self, identity: str) -> None:
        self.identity = identity
        self.backend = canister_id(CANISTER_NAME, identity)
        self.webmail = canister_id(WEBMAIL, identity)

    def install(
        self, domain_canister: bool = True, told: bool = True, theirs: bool = False
    ) -> None:
        """theirs: the admins may change the webmail's addresses"""
        icp(
            *("deploy", WEBMAIL, "--mode", "reinstall", "--yes", "--args"),
            settings(
                backend=f'principal "{self.backend}"',
                domains=f'vec {{ "{MAIL}" }}',
                mail_domain=f'opt "{DOMAIN}"' if theirs else "null",
            ),
            identity=self.identity,
        )
        ids = f'webmail = opt principal "{self.webmail}"; ' if told else ""
        if domain_canister:
            ids += f'domain_canister = opt principal "{DOMAIN_CANISTER}"; '
        claim_hash = candid_blob(hashlib.sha256(CODE.encode()).digest())
        icp(
            *("deploy", CANISTER_NAME, "--mode", "reinstall", "--yes", "--args"),
            f'(record {{ domain = "{DOMAIN}"; claim_hash = blob "{claim_hash}"; '
            f"{ids}}})",
            identity=self.identity,
        )

    def answer(self, asked: str, status: int, body: bytes) -> None:
        argument = f'("{asked}", {status} : nat64, blob "{candid_blob(body)}")'
        assert call("dev_names_answer", argument) == "()"

    def service(self, name: str, status: int, **said: str) -> None:
        """The answer about `name`, or about "<name>/validate" """
        error = said.pop("errors", None)
        body = {
            "status": "success" if status == 200 else "error",
            "message": "As the service says it",
            "data": {"domain": name.split("/", maxsplit=1)[0], **said},
            **({"errors": error} if error else {}),
        }
        self.answer(f"GET {SERVICE}{name}", status, json.dumps(body).encode())

    def registered(self, name: str, canister: str, state: str = "registered") -> None:
        self.service(name, 200, canister_id=canister, registration_status=state)

    def unknown(self, name: str) -> None:
        self.service(name, 404, errors=f"not_found: Domain {name} not found")

    def valid(self, name: str, canister: str) -> None:
        self.service(
            f"{name}/validate", 200, canister_id=canister, validation_status="valid"
        )

    def hosts(self, asked: str, hosts: List[str]) -> None:
        self.answer(asked, 200, mx_response(hosts))

    def leads(self, name: str, to: str = "") -> None:
        """The name's CNAME record: by default the right one"""
        self.answer(f"CNAME {name}", 200, cname_response(f"{to or name + EDGE}."))

    def works(self, name: str) -> None:
        """An address with all that it needs"""
        self.registered(name, self.webmail)
        self.valid(name, self.webmail)
        self.leads(name)

    def info(self, field: str) -> List[str]:
        """One of the webmail's lists of addresses"""
        found = re.search(rf"\b{field} = vec \{{(.*?)\}}", ask("info"), re.S)
        assert found
        return re.findall(r'"([^"]*)"', found.group(1))

    def watch(self, sign_in: List[str], later: bool = False) -> None:
        """The hourly look, until people can sign in at just these"""
        assert call("dev_names_watch", f"({str(later).lower()})") == "()"
        wait_until(lambda: self.info("sign_in") == sign_in, f"sign-in at {sign_in}")

    def looked(self, sign_in: List[str], later: bool = False) -> None:
        """The hourly look, which changes nothing"""
        asked()
        self.watch(sign_in, later)
        wait_until(lambda: f"GET {SERVICE}{MAIL}" in asked(), "the look")
        time.sleep(4)
        assert self.info("sign_in") == sign_in

    def all_ready(self) -> None:
        self.registered(DOMAIN, DOMAIN_CANISTER)
        self.registered(MAIL, self.webmail)
        self.hosts(GATEWAY, HOSTS)
        self.hosts(f"MX {DOMAIN}", HOSTS)

    def check(self) -> str:
        """A check now, as the timer does it, and what it found"""
        self.still = "true" in call("dev_names_tick")
        for _ in range(60):
            told = call("admin_names_check")
            if "checking:" not in told:
                return told
            time.sleep(1)
        raise AssertionError(told)

    still = False


@pytest.fixture(scope="module")
def built(network: str, identity: str) -> Deployment:  # pylint: disable=unused-argument
    for user in (USER_A, USER_B):
        principal_of(user)  # which creates the identity
    for canister in (CANISTER_NAME, WEBMAIL):
        icp(
            "deploy",
            canister,
            "--mode",
            "reinstall",
            "--yes",
            "--args",
            "()" if canister == CANISTER_NAME else settings(),
            identity=identity,
        )
        icp("canister", "top-up", "--amount", "20t", canister, identity=identity)
    return Deployment(identity)


@pytest.fixture
def deployment(built: Deployment) -> Iterator[Deployment]:
    built.install()
    built.all_ready()
    yield built


def mx_response(hosts: List[str], rcode: dns.rcode.Rcode = dns.rcode.NOERROR) -> bytes:
    query = dns.message.make_query(f"{DOMAIN}.", "MX")
    query.id = 0
    response = dns.message.make_response(query)
    response.set_rcode(rcode)
    if hosts:
        response.answer.append(
            dns.rrset.from_text(f"{DOMAIN}.", 300, "IN", "MX", *hosts)
        )
    return response.to_wire()


def cname_response(*targets: str) -> bytes:
    query = dns.message.make_query(f"{MAIL}.", "CNAME")
    query.id = 0
    response = dns.message.make_response(query)
    for target in targets:
        response.answer.append(
            dns.rrset.from_text(f"{MAIL}.", 300, "IN", "CNAME", target)
        )
    return response.to_wire()


def news(identity: Optional[str] = None) -> Dict[str, str]:
    """The addresses that a user is told about, with who added them"""
    told = call("mail_me", "()", identity)
    assert "address_news = opt vec" in told
    found = {}
    for each in re.findall(r"record \{([^{}]*)\}", told):
        if "added_ns" not in each:
            continue
        by = re.search(r'added_by = (?:opt "([^"]*)"|null)', each)
        assert by and number(each, "added_ns") > 0, each
        gone = " (gone)" if "removed = true" in each else ""
        found[text(each, "address")] = (by.group(1) or "") + gone
    return found


def state_of(told: str, name: str) -> str:
    """The state and the problem of the name"""
    for each in re.findall(r"record \{[^{}]*\}", told):
        if f'name = "{name}"' in each:
            state = re.search(r'state = "([^"]*)"', each)
            problem = re.search(r'problem = "([^"]*)"', each)
            assert state and problem, each
            return f"{state.group(1)}: {problem.group(1)}"
    raise AssertionError(f"no {name} in {told}")


def asked() -> List[str]:
    return re.findall(r'"([^"]*)"', call("dev_names_asked"))


def test__everything_works(deployment: Deployment) -> None:
    assert "null" in call("admin_names").split("checked_ns")[1]
    told = deployment.check()
    assert state_of(told, DOMAIN) == "ready: "
    assert state_of(told, MAIL) == "ready: "
    assert "mx_ready = true" in told and " ready = true" in told
    assert number(told, "checked_ns") > 0
    assert all(host in told for host in WANTED)
    assert DOMAIN_CANISTER in told and deployment.webmail in told
    assert " ".join(call("admin_names").split()).count("ready") >= 2
    # The service names no missing record of a name that works, and none is
    # registered again
    assert not [each for each in asked() if "validate" in each or "POST" in each]
    # The gateway's hosts are known by now
    deployment.check()
    assert GATEWAY not in asked()


def test__a_name_is_registered_once_its_records_are_right(
    deployment: Deployment,
) -> None:
    missing = "missing DNS CNAME record from _acme-challenge.mail.example.com."
    deployment.unknown(MAIL)
    deployment.service(
        f"{MAIL}/validate", 422, errors=f"unprocessable_entity: {missing}"
    )
    assert state_of(deployment.check(), MAIL) == f"records: {missing}"
    # Another canister's id in the TXT record is not ours to register
    deployment.valid(MAIL, OTHER)
    told = state_of(deployment.check(), MAIL)
    assert told.startswith(f"records: The TXT record _canister-id.{MAIL}")
    assert OTHER in told
    assert not [each for each in asked() if "POST" in each]

    deployment.valid(MAIL, deployment.webmail)
    assert state_of(deployment.check(), MAIL) == "registering: "
    assert f"POST {SERVICE}{MAIL}" in asked()
    deployment.registered(MAIL, deployment.webmail, "registering")
    assert state_of(deployment.check(), MAIL) == "registering: "
    # One that failed is asked for again, but not at every check
    deployment.registered(MAIL, deployment.webmail, "An unexpected error occurred")
    told = state_of(deployment.check(), MAIL)
    assert told == "failed: An unexpected error occurred"
    assert not [each for each in asked() if "POST" in each]
    # The service did not take the registration at all
    deployment.unknown(MAIL)
    told = state_of(deployment.check(), MAIL)
    assert told.startswith("failed: ") and "did not take" in told
    deployment.registered(MAIL, deployment.webmail)
    assert state_of(deployment.check(), MAIL) == "ready: "


def test__a_name_moves_here_when_its_records_say_so(deployment: Deployment) -> None:
    deployment.registered(DOMAIN, OTHER)
    deployment.valid(DOMAIN, OTHER)
    assert state_of(deployment.check(), DOMAIN).startswith("records: ")
    assert not [each for each in asked() if "PATCH" in each]
    deployment.valid(DOMAIN, DOMAIN_CANISTER)
    assert state_of(deployment.check(), DOMAIN) == "registering: "
    assert f"PATCH {SERVICE}{DOMAIN}" in asked()


def test__a_website_elsewhere_names_the_mail_server(built: Deployment) -> None:
    built.install(domain_canister=False)
    built.all_ready()
    built.unknown(DOMAIN)
    assert "not registered" in state_of(built.check(), DOMAIN)
    built.registered(DOMAIN, OTHER)
    built.answer(f"GET {FILE}", 404, b"<html>")
    assert "does not answer with" in state_of(built.check(), DOMAIN)
    # Too long to read, such as a page of the website, is no answer at all
    built.answer(f"GET {FILE}", 500, b"")
    assert "website: " in state_of(built.check(), DOMAIN)
    built.answer(f"GET {FILE}", 200, OTHER.encode())
    assert "another mail server: " + OTHER in state_of(built.check(), DOMAIN)
    built.answer(f"GET {FILE}", 200, f"{built.backend}\n".encode())
    assert state_of(built.check(), DOMAIN) == "ready: "
    # It registers and moves nothing that is not its own
    assert not [each for each in asked() if not each.startswith(("GET ", "MX "))]


def test__no_answer_is_not_a_missing_record(deployment: Deployment) -> None:
    deployment.answer(f"GET {SERVICE}{MAIL}", 500, b"")
    deployment.answer(f"GET {SERVICE}{DOMAIN}", 200, b"<html>not the service</html>")
    deployment.answer(GATEWAY, 500, b"")
    told = deployment.check()
    assert state_of(told, MAIL) == state_of(told, DOMAIN) == "unknown: "
    assert "mx_wanted = null" in told and "mx_ready = false" in told


@pytest.mark.parametrize(
    "hosts",
    [
        [],
        HOSTS[:1],
        [*HOSTS, "20 mx.old-provider.example."],
        ["10 mx.old-provider.example."],
    ],
)
def test__the_mx_records_are_the_gateways(
    deployment: Deployment, hosts: List[str]
) -> None:
    deployment.hosts(f"MX {DOMAIN}", hosts)
    told = deployment.check()
    assert "mx_ready = false" in told
    found = told.split("mx_found")[1].split("mx_ready")[0]
    assert re.findall(r'"([^"]*)"', found) == [host.rstrip(".") for host in hosts]


def test__the_priority_of_an_mx_record_is_the_domains_own(
    deployment: Deployment,
) -> None:
    other = ["5 mx2.gateway.example.", "5 mx1.gateway.example."]
    deployment.hosts(f"MX {DOMAIN}", other)
    told = deployment.check()
    assert "mx_ready = true" in told and " ready = true" in told


def test__another_domain_is_checked_anew(deployment: Deployment) -> None:
    assert " ready = true" in deployment.check()
    assert call("admin_set_domain", f'("{DOMAIN}")') == "()"
    assert "null" not in call("admin_names").split("checked_ns")[1]
    assert not deployment.still
    # Not at once, however often it changes
    deployment.check()
    asked()
    assert call("admin_set_domain", '("example.org")') == "()"
    assert "checking: " in call("admin_names_check")
    assert not asked()
    told = call("admin_names")
    assert " ready = false" in told and DOMAIN not in told
    deployment.unknown("example.org")
    deployment.valid("example.org", DOMAIN_CANISTER)
    told = deployment.check()
    assert deployment.still
    assert state_of(told, "example.org") == "registering: "


@pytest.fixture
def theirs(built: Deployment) -> Iterator[Deployment]:
    """One whose admins may change the addresses"""
    built.install(theirs=True)
    built.all_ready()
    yield built


def test__people_sign_in_only_where_the_records_lead_here(theirs: Deployment) -> None:
    assert theirs.info("domains") == [MAIL] and theirs.info("sign_in") == []
    # The service does not look at this record, and says that all is well
    theirs.valid(MAIL, theirs.webmail)
    theirs.leads(MAIL, "elsewhere.example")
    told = state_of(theirs.check(), MAIL)
    assert told.startswith("records: The CNAME record of mail.example.com does not")
    assert theirs.info("sign_in") == []
    # Registered is not enough either, and nor are records without that
    theirs.leads(MAIL)
    theirs.unknown(MAIL)
    assert state_of(theirs.check(), MAIL) == "registering: "
    assert theirs.info("sign_in") == []
    theirs.works(MAIL)
    assert state_of(theirs.check(), MAIL) == "ready: "
    assert theirs.info("sign_in") == [MAIL]


@pytest.mark.parametrize("wrong", ["cname", "no cname", "txt", "missing", "moved"])
def test__sign_in_ends_once_an_address_leads_elsewhere(
    theirs: Deployment, wrong: str
) -> None:
    theirs.works(MAIL)
    theirs.check()
    assert not theirs.still and theirs.info("sign_in") == [MAIL]
    # No answer is no reason
    theirs.answer(f"CNAME {MAIL}", 500, b"")
    theirs.looked([MAIL], later=True)
    theirs.leads(MAIL)

    # The checks have ended, as all worked, but this look goes on
    if wrong == "cname":
        theirs.leads(MAIL, "elsewhere.example")
    elif wrong == "no cname":
        theirs.answer(f"CNAME {MAIL}", 200, cname_response())
    elif wrong == "txt":
        theirs.valid(MAIL, OTHER)
    elif wrong == "missing":
        theirs.service(f"{MAIL}/validate", 422, errors="unprocessable_entity: missing")
    else:  # another canister has it, though the records name this one again
        theirs.registered(MAIL, OTHER)
    # Once is not enough, as a record can be wrong for a moment: the checks
    # begin again, which show an admin what is wrong and look once more
    theirs.looked([MAIL])
    assert not state_of(theirs.check(), MAIL).startswith("ready")
    assert theirs.still and theirs.info("sign_in") == [MAIL]
    # Right in between, it begins anew
    if wrong == "cname":
        theirs.leads(MAIL)
        theirs.looked([MAIL])
        theirs.leads(MAIL, "elsewhere.example")
        theirs.looked([MAIL], later=True)
    theirs.watch([], later=True)
    # It still answers there, and people can sign in again once all is right
    assert theirs.info("domains") == [MAIL]
    theirs.works(MAIL)
    theirs.watch([MAIL])


def test__an_address_is_looked_at_as_the_mail_domain_too(theirs: Deployment) -> None:
    theirs.works(MAIL)
    theirs.check()
    assert theirs.info("sign_in") == [MAIL]
    assert call("admin_set_domain", f'("{MAIL}")') == "()"
    theirs.leads(MAIL, "elsewhere.example")
    told = theirs.check()
    assert told.count(f'name = "{MAIL}"') == 1
    assert state_of(told, MAIL).startswith("records: The CNAME record")
    theirs.watch([], later=True)


def test__a_name_is_not_the_mail_domain_and_an_address(theirs: Deployment) -> None:
    theirs.check()  # which reads the webmail's addresses
    argument = "(record { hold_seconds = 0 : nat64; managed = opt true })"
    assert upgrade(theirs.identity, args=argument, args_format="candid") == ""
    both = f'("{MAIL}")'
    assert "a web address of the webmail" in call("admin_set_domain", both)
    assert call("admin_remove_address", both) == "()"
    assert call("admin_set_domain", both) == "()"
    assert "cannot be a web address too" in call("admin_add_address", both)
    assert theirs.info("domains") == []


def test__an_admin_adds_and_removes_addresses(theirs: Deployment) -> None:
    more = "webmail.example.com"
    assert "rror" not in add_mailbox("alice", principal_of(USER_A))
    theirs.works(MAIL)
    theirs.check()
    assert not theirs.still and not news(), "the first ones are no news"
    for method in ("admin_add_address", "admin_remove_address"):
        assert "admins only" in call(method, f'("{more}")', USER_A)
    # In any case, and once
    assert call("admin_add_address", '("Webmail.example.com")') == "()"
    assert "already" in call("admin_add_address", f'("{more}")')
    assert theirs.info("domains") == [MAIL, more]
    assert theirs.info("sign_in") == [MAIL], "its records are not looked at yet"
    # All who sign in are told, but not everyone else
    me = principal_of(theirs.identity)
    assert news() == news(USER_A) == {more: me}
    assert not news(USER_B)
    assert call("admin_set_name", f'(principal "{me}", "Ann")') == "()"
    assert news(USER_A) == {more: "Ann"}
    # The checks begin again
    theirs.works(more)
    assert state_of(theirs.check(), more) == "ready: "
    assert theirs.info("sign_in") == [MAIL, more]

    for name in (MAIL, more):
        assert call("admin_remove_address", f'("{name}")') == "()"
    assert "does not have" in call("admin_remove_address", f'("{more}")')
    # Nothing is left of them in what an admin sees
    told = call("admin_names")
    assert MAIL not in told and more not in told and DOMAIN in told
    assert theirs.info("domains") == theirs.info("sign_in") == []
    assert news(USER_A) == {more: "Ann (gone)"}
    assert upgrade(theirs.identity) == ""
    assert news(USER_A) == {more: "Ann (gone)"}


def test__a_removal_leaves_the_second_look_at_another_address(
    theirs: Deployment,
) -> None:
    more = "webmail.example.com"
    for name in (MAIL, more):
        theirs.works(name)
    assert call("admin_add_address", f'("{more}")') == "()"
    theirs.check()
    theirs.check()  # which begins with whether they still run after the first
    assert not theirs.still and theirs.info("sign_in") == [MAIL, more]
    theirs.leads(MAIL, "elsewhere.example")
    theirs.looked([MAIL, more])
    assert call("admin_remove_address", f'("{more}")') == "()"
    theirs.check()
    assert theirs.still


def test__only_addresses_under_the_mail_domain(built: Deployment) -> None:
    built.install(theirs=True)
    outside = "under example.com"
    for name, why in (
        (DOMAIN, outside),
        ("mail.example.org", outside),
        ("mailexample.com", outside),
        ("https://mail.example.com", "give one like"),
        ("", "give one like"),
        (f"-.{DOMAIN}", "did not take it"),
    ):
        assert why in call("admin_add_address", f'("{name}")'), name
    assert built.info("domains") == [MAIL]
    ten = "; ".join(f'"a{n}.example.com"' for n in range(10))
    assert ask("set_domains", f"(vec {{ {ten} }})", built.identity) == "()"
    assert "at most 10" in call("admin_add_address", f'("{MAIL}")')
    # Without a mail domain, only controllers change them
    built.install()
    for method in ("admin_add_address", "admin_remove_address"):
        assert "only controllers" in call(method, f'("{MAIL}")')


def test__an_address_that_a_controller_adds_is_told_too(theirs: Deployment) -> None:
    theirs.works(MAIL)
    theirs.check()
    more = f'(vec {{ "{MAIL}"; "mail.example.org" }})'
    assert ask("set_domains", more, theirs.identity) == "()"
    # Not the admins' to change, so the sign-in there is the controllers' too
    theirs.watch([MAIL, "mail.example.org"])
    wait_until(lambda: news() == {"mail.example.org": ""}, "the news")
    # The backend leaves it alone, whatever its records say
    theirs.registered("mail.example.org", OTHER)
    theirs.leads(MAIL, "elsewhere.example")
    theirs.looked([MAIL, "mail.example.org"])
    theirs.watch(["mail.example.org"], later=True)


def test__an_upgrade_can_take_the_domain_canister_away(
    deployment: Deployment,
) -> None:
    webmail = f'opt principal "{deployment.webmail}"'
    argument = f"(record {{ hold_seconds = 0 : nat64; webmail = {webmail} }})"
    assert upgrade(deployment.identity, args=argument, args_format="candid") == ""
    deployment.all_ready()
    deployment.answer(f"GET {FILE}", 200, deployment.backend.encode())
    told = deployment.check()
    assert DOMAIN_CANISTER not in told
    assert state_of(told, DOMAIN) == "ready: "


def test__the_link_starts_the_checks_and_they_end(deployment: Deployment) -> None:
    deployment.hosts(f"MX {DOMAIN}", [])
    deployment.check()
    assert not deployment.still
    assert call("claim_admin", f'("{CODE}")', USER_A) == "()"
    deployment.check()
    assert deployment.still
    # They go on after an upgrade
    assert upgrade(deployment.identity) == ""
    deployment.all_ready()
    deployment.hosts(f"MX {DOMAIN}", [])
    deployment.check()
    assert deployment.still
    # Until all works
    deployment.all_ready()
    deployment.check()
    deployment.check()
    assert not deployment.still


def test__they_become_rarer_and_stop() -> None:
    hour = 3600 * 10**9
    for gone_on, wait in (
        (0, hour // 6),
        (24 * hour - 1, hour // 6),
        (24 * hour, hour),
        (7 * 24 * hour, 6 * hour),
        (28 * 24 * hour, 0),
    ):
        told = call("dev_names_pause", f"({gone_on} : nat64)")
        assert int(re.sub(r"\D", "", told.split(":")[0])) == wait, gone_on


def test__a_deployment_that_was_told_nothing_checks_nothing(built: Deployment) -> None:
    built.install(told=False, domain_canister=False)
    assert "(null)" in call("admin_names")
    assert "was not told" in call("admin_names_check")
    assert call("claim_admin", f'("{CODE}")', USER_A) == "()"
    assert "false" in call("dev_names_tick")
    assert not asked()
    # An upgrade can tell it, and what it leaves out stays
    webmail = f'opt principal "{built.webmail}"'
    argument = f"(record {{ hold_seconds = 0 : nat64; webmail = {webmail} }})"
    assert upgrade(built.identity, args=argument, args_format="candid") == ""
    built.all_ready()
    assert state_of(built.check(), MAIL) == "ready: "
    argument = "(record { hold_seconds = 0 : nat64 })"
    assert upgrade(built.identity, args=argument, args_format="candid") == ""
    assert "(null)" not in call("admin_names")


def test__only_admins_see_and_start_them(deployment: Deployment) -> None:
    # pylint: disable=unused-argument
    for method in ("admin_names", "admin_names_check"):
        assert "admins only" in call(method, "()", USER_B)
    # One who asks at once again is shown the last result
    call("admin_names_check")
    asked()
    call("admin_names_check")
    assert not asked()


def test__what_the_nodes_agree_on() -> None:
    said = b'{"status":"error","errors":"not_found: a \\"b\\" \\u00e9\\n","x":1}'
    status, text = transformed("names_transform", 404, said, "service")
    assert (status, text.splitlines()[:2]) == (404, ["", ""])
    assert text.splitlines()[2].startswith('not_found: a "b" ')
    long = b'{"status":"error","errors":"' + b"x" * 5000
    assert len(transformed("names_transform", 422, long, "service")[1]) < 400
    for status, body in ((500, said), (200, b"<html>"), (302, said), (200, b"")):
        assert transformed("names_transform", status, body, "service")[0] == 502
    for body in (b"<html>", b"", b"a" * 64, b"two words"):
        assert transformed("names_transform", 200, body, "file") == (404, "")

    def mx(response: bytes, status: int = 200) -> object:
        return transformed("names_transform", status, response, "mx")

    # In one order and in lower case, whatever the resolver's
    mixed = ["20 B.example.", "10 a.example.", "10 C.a.example."]
    assert mx(mx_response(mixed)) == (200, "10 a.example\n10 c.a.example\n20 b.example")
    # RFC 7505: a name that takes no mail
    assert mx(mx_response(["0 ."])) == (404, "")
    assert mx(mx_response([])) == (404, "")
    assert mx(mx_response([], dns.rcode.NXDOMAIN)) == (404, "")
    assert mx(mx_response([], dns.rcode.SERVFAIL)) == (502, "")
    assert mx(mx_response(HOSTS), 500) == (502, "")
    # Cut short anywhere, it is no answer, and nothing traps
    whole = mx_response(HOSTS)
    for end in range(0, len(whole), 7):
        assert mx(whole[:end]) == (502, ""), end


def test__what_the_nodes_agree_on_of_a_cname_record() -> None:
    def cname(response: bytes, status: int = 200) -> object:
        return transformed("names_transform", status, response, "cname")

    right = f"{MAIL}{EDGE}"
    assert cname(cname_response(f"{right.upper()}.")) == (200, right)
    assert cname(cname_response()) == (404, "")
    # Two of them, or one that leads nowhere, are none
    assert cname(cname_response(f"{right}.", "b.example.")) == (404, "")
    assert cname(cname_response(".")) == (404, "")
    # Records of another type do not count
    assert cname(mx_response(HOSTS)) == (404, "")
    assert cname(cname_response(f"{right}."), 500) == (502, "")
    whole = cname_response(f"{right}.")
    for end in range(0, len(whole), 5):
        assert cname(whole[:end]) == (502, ""), end


def test__a_host_name_that_points_at_itself_ends() -> None:
    wire = bytearray(mx_response(["10 a.example."]))
    at = len(wire) - len(b"\x01a\x07example\x00")
    # The name's place in the message, as its own first two bytes
    wire[at : at + 2] = bytes([0xC0 | at >> 8, at & 0xFF])
    assert transformed("names_transform", 200, bytes(wire), "mx") == (404, "")


def test__the_real_service_and_resolvers_answer(deployment: Deployment) -> None:
    # pylint: disable=unused-argument
    # The network may fail once; a deployment asks again, too
    assert call("dev_names_real", "(true)") == "()"
    told = ""
    for _ in range(3):
        call("dev_names_tick")
        told = deployment.check()
        if "unknown" not in told and "mx_wanted = null" not in told:
            break
    assert state_of(told, DOMAIN).startswith("records: missing DNS"), told
    assert state_of(told, MAIL).startswith("records: missing DNS"), told
    wanted = told.split("mx_wanted")[1].split("mx_found")[0]
    assert wanted.count('"') >= 4, told
    assert "mx_ready = false" in told
