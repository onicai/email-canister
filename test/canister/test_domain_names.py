"""The checks of a deployment's own names, on a local replica: what they ask,
what they say is missing, and when they register a name. The custom-domain
service and the DNS resolvers are played by the test, which gives their
answers; one test asks the real ones.

$ make build-test build-webmail build-relay-stub
$ icp network start -d
$ pytest --network=local --identity=$TEST_IDENTITY test/canister/test_domain_names.py

Reinstalls the email-canister-test, webmail-wasm and relay_stub canisters.
"""

# pylint: disable=missing-function-docstring, redefined-outer-name

import hashlib
import json
import re
import time
from typing import Iterator, List, Optional

import dns.message
import dns.rcode
import dns.rrset
import pytest

from .support import (
    CANISTER_NAME,
    call,
    candid_blob,
    canister_id,
    icp,
    text,
    transformed,
)
from .test_mailbox import USER_A, USER_B, principal_of
from .test_outbox import STUB, stub
from .test_storage import upgrade
from .test_webmail_canister import WEBMAIL, settings, website

SERVICE = "https://icp0.io/custom-domains/v1/"
GATEWAY = "MX boundary.dfinity.network"
HOSTS = ["10 mx1.gateway.example.", "10 mx2.gateway.example."]
WANTED = ["10 mx1.gateway.example", "10 mx2.gateway.example"]
DOMAIN = "example.com"
MAIL = "mail.example.com"
OTHER = "ryjl3-tyaaa-aaaaa-aaaba-cai"
DOMAIN_CANISTER = "rrkah-fqaaa-aaaaa-aaaaq-cai"
CODE = "0123456789abcdef0123456789abcdef"
FILE = f"https://{DOMAIN}/.well-known/ic-smtp-canister-id"


class Deployment:
    """The backend, and what the test answers it"""

    def __init__(self, identity: str) -> None:
        self.identity = identity
        self.backend = canister_id(CANISTER_NAME, identity)
        self.webmail = canister_id(WEBMAIL, identity)

    def install(
        self,
        domain_canister: bool = True,
        told: bool = True,
        webmail: Optional[str] = None,
        mail_domain: str = f'opt "{DOMAIN}"',
        backend: Optional[str] = None,
        bridge: Optional[str] = None,
        managed: bool = False,
    ) -> None:
        icp(
            *("deploy", WEBMAIL, "--mode", "reinstall", "--yes", "--args"),
            settings(
                backend=f'principal "{backend or self.backend}"',
                domains=f'vec {{ "{MAIL}" }}',
                mail_domain=mail_domain,
            ),
            identity=self.identity,
        )
        ids = f'webmail = opt principal "{webmail or self.webmail}"; ' if told else ""
        if domain_canister:
            ids += f'domain_canister = opt principal "{DOMAIN_CANISTER}"; '
        if bridge:
            ids += f'bridge = opt principal "{bridge}"; '
        if managed:
            ids += "managed = opt true; "
        claim_hash = candid_blob(hashlib.sha256(CODE.encode()).digest())
        icp(
            *("deploy", CANISTER_NAME, "--mode", "reinstall", "--yes", "--args"),
            f'(record {{ domain = "{DOMAIN}"; claim_hash = blob "{claim_hash}"; '
            f"{ids}}})",
            identity=self.identity,
        )

    def upgrade(self, changed: str) -> None:
        argument = f"(record {{ hold_seconds = 0 : nat64; {changed} }})"
        assert upgrade(self.identity, args=argument, args_format="candid") == ""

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

    def all_ready(self) -> None:
        self.registered(DOMAIN, DOMAIN_CANISTER)
        self.registered(MAIL, self.webmail)
        self.valid(DOMAIN, DOMAIN_CANISTER)
        self.valid(MAIL, self.webmail)
        self.hosts(GATEWAY, HOSTS)
        self.hosts(f"MX {DOMAIN}", HOSTS)

    def check(self) -> str:
        """A check now, as the timer does it, and what it found"""
        self.goes_on = call("dev_names_tick").strip('()"')
        self.still = self.goes_on != "no"
        for _ in range(60):
            told = call("admin_names_check")
            if "checking:" not in told:
                return told
            time.sleep(1)
        raise AssertionError(told)

    goes_on = "no"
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


@pytest.fixture(scope="module")
def stub_id(built: Deployment) -> str:
    """The stub of the bridge"""
    icp(
        *("deploy", STUB, "--mode", "reinstall", "--yes"),
        identity=built.identity,
    )
    return canister_id(STUB, built.identity)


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


def state_of(told: str, name: str) -> str:
    """The state and the problem of the name"""
    for each in re.findall(r"record \{[^{}]*\}", told):
        if f'name = "{name}"' in each:
            state = re.search(r'state = "([^"]*)"', each)
            problem = re.search(r'problem = "([^"]*)"', each)
            assert state and problem, each
            return f"{state.group(1)}: {problem.group(1)}"
    raise AssertionError(f"no {name} in {told}")


def wrong_since(told: str) -> Optional[int]:
    found = re.search(r"\bwrong_since_ns = (?:null|opt \(([\d_]+))", told)
    assert found, told
    return int(found[1].replace("_", "")) if found[1] else None


def listed(told: str, field: str) -> List[str]:
    """A list of texts, wherever the reply has the field"""
    found = re.search(rf"\b{field} = (?:opt )?vec \{{(.*?)\}}", told, re.S)
    assert found, f"no list {field} in {told}"
    return re.findall(r'"([^"]*)"', found.group(1))


def asked() -> List[str]:
    return re.findall(r'"([^"]*)"', call("dev_names_asked"))


def test__everything_works(deployment: Deployment) -> None:
    assert "checked_ns = null" in call("admin_names")
    told = deployment.check()
    assert state_of(told, DOMAIN) == "ready: "
    assert state_of(told, MAIL) == "ready: "
    assert "mx_ready = true" in told and " ready = true" in told
    assert "checked_ns = opt" in told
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
    built.registered(DOMAIN, OTHER, "registering")
    assert state_of(built.check(), DOMAIN) == "registering: "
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
    assert listed(told, "mx_found") == [host.rstrip(".") for host in hosts]


def test__the_priority_of_an_mx_record_is_the_domains_own(
    deployment: Deployment,
) -> None:
    other = ["5 mx2.gateway.example.", "5 mx1.gateway.example."]
    deployment.hosts(f"MX {DOMAIN}", other)
    told = deployment.check()
    assert "mx_ready = true" in told and " ready = true" in told


def test__three_of_the_gateways_hosts_are_enough(deployment: Deployment) -> None:
    deployment.all_ready()
    gateway = [f"10 mx{n}.gateway.example." for n in range(1, 6)]
    deployment.hosts(GATEWAY, gateway)
    deployment.hosts(f"MX {DOMAIN}", gateway[:2])
    assert "mx_ready = false" in deployment.check()
    deployment.hosts(f"MX {DOMAIN}", gateway[1:4])
    assert "mx_ready = true" in deployment.check()
    # Mail that goes to another service as well is lost here
    deployment.hosts(f"MX {DOMAIN}", [*gateway[1:4], "20 mx.elsewhere.example."])
    assert "mx_ready = false" in deployment.check()


def test__a_hosted_deployment_is_checked_every_day(built: Deployment) -> None:
    built.install(managed=True)
    built.all_ready()
    assert "wrong_since_ns = null" in built.check()
    # It goes on although everything works
    built.hosts(f"MX {DOMAIN}", ["10 mx.elsewhere.example."])
    told = built.check()
    assert built.still
    since = re.search(r"wrong_since_ns = opt \(([\d_]+)", told)
    assert since, told
    # Neither no answer nor an upgrade changes that
    built.answer(f"MX {DOMAIN}", 500, b"")
    assert since[0] in built.check()
    argument = "(record { hold_seconds = 0 : nat64 })"
    assert upgrade(built.identity, args=argument, args_format="candid") == ""
    assert since[0] in call("admin_names")
    # Nor does the gateway's silence make right records wrong
    built.all_ready()
    assert "wrong_since_ns = null" in built.check()
    built.hosts(f"MX {DOMAIN}", [*HOSTS, "10 mx3.gateway.example."])
    built.answer(GATEWAY, 500, b"")
    told = built.check()
    assert "wrong_since_ns = null" in told and "mx_wanted = null" in told
    assert built.still


def test__what_is_repaired_is_not_wrong_any_more(
    built: Deployment, stub_id: str
) -> None:
    built.install(managed=True, bridge=stub_id)
    built.all_ready()
    # What the bridge has yet to look for is not wrong
    says("preparing", CNAME % "false")
    assert wrong_since(built.check()) is None
    says("records", CNAME % "false")
    since = wrong_since(built.check())
    assert since
    # Nor is it repaired by a pause, or by a new look
    says("paused", CNAME % "false")
    assert wrong_since(built.check()) == since
    says("preparing", CNAME % "false")
    assert wrong_since(built.check()) == since
    # Nothing is sent for now, but no record is wrong
    says("paused", CNAME % "true")
    told = built.check()
    assert wrong_since(told) is None and " ready = true" not in told
    # The service keeps a name whose record went away
    missing = f"missing DNS CNAME record from {MAIL}."
    built.service(f"{MAIL}/validate", 422, errors=f"unprocessable_entity: {missing}")
    told = built.check()
    assert state_of(told, MAIL) == f"records: {missing}"
    since = wrong_since(told)
    assert since
    # No answer about its records does not repair them, nor does a registration
    built.answer(f"GET {SERVICE}{MAIL}/validate", 500, b"")
    told = built.check()
    assert wrong_since(told) == since and state_of(told, MAIL) == "ready: "
    built.registered(MAIL, built.webmail, "registering")
    assert wrong_since(built.check()) == since
    # The service itself can fail, with records that are right
    built.valid(MAIL, built.webmail)
    built.registered(MAIL, built.webmail, "An unexpected error occurred")
    told = built.check()
    assert state_of(told, MAIL).startswith("failed: ")
    assert wrong_since(told) is None


def test__each_part_is_wrong_since_its_own_day(built: Deployment, stub_id: str) -> None:
    built.install(managed=True, bridge=stub_id)
    built.all_ready()
    says("records", CNAME % "false")
    sending = wrong_since(built.check())
    missing = f"missing DNS CNAME record from {MAIL}."
    built.service(f"{MAIL}/validate", 422, errors=f"unprocessable_entity: {missing}")
    assert sending and wrong_since(built.check()) == sending, "the oldest one"
    # Another bridge has only its own part anew, by a call or by an upgrade
    call("admin_set_bridge", f'(principal "{OTHER}")')
    name = wrong_since(call("admin_names"))
    assert name and name > sending
    call("admin_set_bridge", f'(principal "{stub_id}")')
    assert wrong_since(built.check()) == name
    built.upgrade(f'bridge = opt principal "{OTHER}"')
    assert wrong_since(call("admin_names")) == name
    built.all_ready()
    assert wrong_since(built.check()) is None
    # One that never answers does not keep what was repaired elsewhere
    built.hosts(f"MX {DOMAIN}", ["10 mx.elsewhere.example."])
    assert wrong_since(built.check())
    built.answer(f"GET {SERVICE}{MAIL}", 500, b"")
    built.hosts(f"MX {DOMAIN}", HOSTS)
    assert wrong_since(built.check()) is None
    # Without the webmail's answer its names are not looked at, nor repaired
    built.all_ready()
    built.service(f"{MAIL}/validate", 422, errors=f"unprocessable_entity: {missing}")
    name = wrong_since(built.check())
    built.upgrade(f'webmail = opt principal "{OTHER}"')
    built.all_ready()
    told = built.check()
    assert "did not say which addresses" in told
    assert name and wrong_since(told) == name


def test__often_until_every_answer_came(built: Deployment) -> None:
    built.install(managed=True)
    built.all_ready()
    built.answer(f"GET {SERVICE}{MAIL}/validate", 500, b"")
    assert call("claim_admin", f'("{CODE}")', USER_A) == "()"
    assert " ready = true" in built.check()
    built.check()
    assert built.goes_on == "often"
    built.valid(MAIL, built.webmail)
    built.check()
    built.check()
    assert built.goes_on == "daily"


def test__another_domain_is_checked_anew(deployment: Deployment) -> None:
    assert " ready = true" in deployment.check()
    assert call("admin_set_domain", f'("{DOMAIN}")') == "()"
    assert "checked_ns = opt" in call("admin_names")
    assert not deployment.still
    deployment.hosts(f"MX {DOMAIN}", [])
    assert "wrong_since_ns = opt" in deployment.check()
    # Not at once, however often it changes
    asked()
    assert call("admin_set_domain", '("example.org")') == "()"
    assert "checking: " in call("admin_names_check")
    assert not asked()
    told = call("admin_names")
    assert " ready = false" in told and DOMAIN not in told
    assert "wrong_since_ns = null" in told  # that was the other domain
    deployment.unknown("example.org")
    deployment.valid("example.org", DOMAIN_CANISTER)
    told = deployment.check()
    assert deployment.still
    assert state_of(told, "example.org") == "registering: "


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


CNAME = (
    'record { name = "key1._domainkey.example.com"; kind = "CNAME"; '
    'value = "key1.sending.example"; needed = true; found = %s }'
)
ADVISED = (
    'record { name = "_dmarc.example.com"; kind = "TXT"; '
    'value = "v=DMARC1; p=none"; needed = false; found = false }'
)


def says(state: str, *records: str, ready: bool = False, problem: str = "") -> None:
    """What the bridge answers about the domain from now on"""
    argument = (
        f'(record {{ ready = {str(ready).lower()}; state = "{state}"; '
        f'problem = "{problem}"; records = vec {{ {"; ".join(records)} }} }})'
    )
    assert stub("stub_set_domain", argument) == "()"


def test__the_records_for_sending_come_from_the_bridge(
    built: Deployment, stub_id: str
) -> None:
    built.install(bridge=stub_id)
    built.all_ready()
    says("records", CNAME % "false", ADVISED, problem="A record is missing.")
    assert call("claim_admin", f'("{CODE}")', USER_A) == "()"
    told = built.check()
    assert text(stub("stub_stats"), "last_domain") == DOMAIN
    # Everything else works, so this is what the checks go on for
    assert "mx_ready = true" in told and " ready = true" not in told
    built.check()
    assert built.still
    assert "key1.sending.example" in told and "v=DMARC1; p=none" in told
    assert 'state = "records"' in told and "A record is missing." in told
    assert "sending = opt" in call("admin_names")
    # Without an answer, the records of the last one stay
    says("trap")
    told = built.check()
    assert "key1.sending.example" in told and "did not answer" in told
    # An advised record that is missing holds up nothing
    says("ready", CNAME % "true", ADVISED, ready=True)
    told = built.check()
    assert "ready = false" not in told and "v=DMARC1; p=none" in told
    built.check()
    assert not built.still
    # What was ready is not known to be so any more
    says("trap")
    told = built.check()
    assert 'state = "unknown"' in told and " ready = true" not in told


def test__a_bridge_that_does_not_answer_is_not_ready(
    built: Deployment, stub_id: str
) -> None:
    built.install(bridge=stub_id)
    built.all_ready()
    says("trap")
    told = built.check()
    assert "did not answer" in told and 'state = "unknown"' in told
    assert " ready = true" not in told


def test__a_bridge_that_says_nothing_about_records_needs_none(
    built: Deployment,
) -> None:
    # The backend itself, which has no relayDomain, as the bridges of before
    built.install(bridge=built.backend)
    built.all_ready()
    told = built.check()
    assert "sending = null" in told and " ready = true" in told


def test__another_bridge_starts_the_checks_again(
    built: Deployment, stub_id: str
) -> None:
    built.install()
    built.all_ready()
    assert " ready = true" in built.check() and not built.still
    says("records", CNAME % "false")
    argument = (
        f'(record {{ hold_seconds = 0 : nat64; bridge = opt principal "{stub_id}" }})'
    )
    for goes_on in (True, False):
        assert upgrade(built.identity, args=argument, args_format="candid") == ""
        built.all_ready()
        assert "key1.sending.example" in built.check()
        # The same bridge again starts nothing
        assert built.still == goes_on
        says("ready", ready=True)
        built.check()
        built.check()
        assert not built.still
        says("records", CNAME % "false")
    assert call("admin_set_bridge", f'(principal "{built.backend}")') == "()"
    built.check()
    assert call("admin_set_bridge", f'(principal "{stub_id}")') == "()"
    assert "checked_ns = null" in call("admin_names")
    built.check()
    assert built.still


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
    assert "(null)" in call("admin_look")
    assert "was not told" in call("admin_set_look", '(blob "x")')
    assert call("claim_admin", f'("{CODE}")', USER_A) == "()"
    assert call("dev_names_tick") == '("no")'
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


def test__an_admin_changes_the_look(deployment: Deployment) -> None:
    # pylint: disable=unused-argument
    def look(user: Optional[str] = None) -> bytes:
        told = call("admin_look", "()", user)
        found = re.search(r'blob "([^"]*)"', told)
        assert found, told
        return bytes.fromhex(found[1].replace("\\", ""))

    def change(to: bytes, user: str) -> str:
        return call("admin_set_look", f'(blob "{candid_blob(to)}")', user)

    assert "admins only" in call("admin_look", "()", USER_B)
    before = look()
    changed = before.replace(b"Example", b"Changed")
    assert changed != before
    admin = f'(principal "{principal_of(USER_A)}")'
    assert call("admin_add_admin", admin) == "()"
    assert "admins only" in change(changed, USER_B)
    # What the webmail says of a wrong one reaches the admin
    wrong = changed.replace(b"#ffffff", b"#fffff;")
    assert wrong != changed
    assert "webmail: role " in change(wrong, USER_A)
    assert look() == before
    assert change(changed, USER_A) == "()"
    assert look(USER_A) == changed
    assert MAIL in call("info", canister=WEBMAIL)


def test__a_webmail_that_takes_no_look_offers_none(built: Deployment) -> None:
    built.install(mail_domain="null")
    assert "(null)" in call("admin_look")
    # Nor does the webmail of another backend
    built.install(backend=DOMAIN_CANISTER)
    assert "(null)" in call("admin_look")
    # Nor does a canister without the methods, as an asset canister is
    built.install(webmail=built.backend)
    assert "(null)" in call("admin_look")


def test__an_admin_changes_the_website(built: Deployment) -> None:
    # The webmail's canister is here the one of the bare domain
    def bare(mail_domain: str) -> None:
        icp(
            *("deploy", WEBMAIL, "--mode", "reinstall", "--yes", "--args"),
            settings(
                backend=f'principal "{built.backend}"',
                domains=f'vec {{ "{DOMAIN}" }}',
                mail_domain=mail_domain,
                shows=website(""),
            ),
            identity=built.identity,
        )

    def change(to: str, user: str = USER_A) -> str:
        return call("admin_set_website", f'("{to}")', user)

    built.install(domain_canister=False)
    bare(f'opt "{DOMAIN}"')
    admin = f'(principal "{principal_of(USER_A)}")'
    assert call("admin_add_admin", admin) == "()"
    assert "(null)" in call("admin_website", "()", USER_A)
    assert "was not told" in change("https://www.example.com")
    canister = f'opt principal "{built.webmail}"'
    built.upgrade(f"webmail = {canister}; domain_canister = {canister}")
    assert 'opt ""' in call("admin_website", "()", USER_A)
    assert "admins only" in call("admin_website", "()", USER_B)
    assert "admins only" in change("https://www.example.com", USER_B)
    assert change("https://www.example.com") == "()"
    assert 'opt "https://www.example.com"' in call("admin_website", "()", USER_A)
    # What the canister says of a wrong one reaches the admin
    assert "give one like" in change("http://www.example.com")
    assert "browsers would loop" in change(f"https://{DOMAIN}")
    assert 'opt "https://www.example.com"' in call("admin_website", "()", USER_A)
    assert change("") == "()"
    assert 'opt ""' in call("admin_website", "()", USER_A)
    # One that only its controllers change
    bare("null")
    assert "(null)" in call("admin_website", "()", USER_A)
    assert "controllers only" in change("https://www.example.com")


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
    # Every host counts: an old mail server can be the last of many
    many = [f"{n} mx{n}.example" for n in range(10, 40)]
    assert mx(mx_response([f"{host}." for host in many])) == (200, "\n".join(many))
    # A host name that goes on past its record is no answer
    longer = bytearray(mx_response(["10 a.example.", "10 b.example."]))
    longer[longer.index(b"\x07example\x00\xc0")] += 2
    assert mx(bytes(longer)) == (502, "")
    # Cut short anywhere, it is no answer, and nothing traps
    whole = mx_response(HOSTS)
    for end in range(0, len(whole), 7):
        assert mx(whole[:end]) == (502, ""), end


def test__a_host_name_that_points_at_itself_ends() -> None:
    wire = bytearray(mx_response(["10 a.example."]))
    at = len(wire) - len(b"\x01a\x07example\x00")
    # The name is only its own place in the message: with the priority, 4 bytes
    wire[at:] = bytes([0xC0 | at >> 8, at & 0xFF])
    wire[at - 4 : at - 2] = bytes([0, 4])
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
    assert len(listed(told, "mx_wanted")) >= 2, told
    assert "mx_ready = false" in told
