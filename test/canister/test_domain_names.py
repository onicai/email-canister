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
from typing import Iterator, List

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
        self, domain_canister: bool = True, told: bool = True, own: bool = False
    ) -> None:
        """own: the webmail has the mail domain, as in a new deployment"""
        icp(
            *("deploy", WEBMAIL, "--mode", "reinstall", "--yes", "--args"),
            settings(
                backend=f'principal "{self.backend}"',
                domains=f'vec {{ "{MAIL}" }}',
                mail_domain=f'opt "{DOMAIN}"' if own else "null",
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
        return listed(ask("info"), field)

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


def state_of(told: str, name: str) -> str:
    """The state and the problem of the name"""
    for each in re.findall(r"record \{[^{}]*\}", told):
        if f'name = "{name}"' in each:
            state = re.search(r'state = "([^"]*)"', each)
            problem = re.search(r'problem = "([^"]*)"', each)
            assert state and problem, each
            return f"{state.group(1)}: {problem.group(1)}"
    raise AssertionError(f"no {name} in {told}")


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


def test__another_domain_is_checked_anew(deployment: Deployment) -> None:
    assert " ready = true" in deployment.check()
    assert call("admin_set_domain", f'("{DOMAIN}")') == "()"
    assert "checked_ns = opt" in call("admin_names")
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
def own(built: Deployment) -> Iterator[Deployment]:
    """One that says whether people can sign in at the webmail's address"""
    built.install(own=True)
    built.all_ready()
    yield built


def test__people_sign_in_only_where_the_records_lead_here(own: Deployment) -> None:
    assert own.info("domains") == [MAIL] and own.info("sign_in") == []
    # The service does not look at this record, and says that all is well
    own.valid(MAIL, own.webmail)
    own.leads(MAIL, "elsewhere.example")
    told = state_of(own.check(), MAIL)
    assert told.startswith("records: The CNAME record of mail.example.com does not")
    assert own.info("sign_in") == []
    # Registered is not enough either, and nor are records without that
    own.leads(MAIL)
    own.unknown(MAIL)
    assert state_of(own.check(), MAIL) == "registering: "
    assert own.info("sign_in") == []
    own.works(MAIL)
    assert state_of(own.check(), MAIL) == "ready: "
    assert own.info("sign_in") == [MAIL]


@pytest.mark.parametrize("wrong", ["cname", "no cname", "txt", "missing", "moved"])
def test__sign_in_ends_once_an_address_leads_elsewhere(
    own: Deployment, wrong: str
) -> None:
    own.works(MAIL)
    own.check()
    assert not own.still and own.info("sign_in") == [MAIL]
    # No answer is no reason
    own.answer(f"CNAME {MAIL}", 500, b"")
    own.looked([MAIL], later=True)
    own.leads(MAIL)

    # The checks have ended, as all worked, but this look goes on
    if wrong == "cname":
        own.leads(MAIL, "elsewhere.example")
    elif wrong == "no cname":
        own.answer(f"CNAME {MAIL}", 200, cname_response())
    elif wrong == "txt":
        own.valid(MAIL, OTHER)
    elif wrong == "missing":
        own.service(f"{MAIL}/validate", 422, errors="unprocessable_entity: missing")
    else:  # another canister has it, though the records name this one again
        own.registered(MAIL, OTHER)
    # Once is not enough, as a record can be wrong for a moment: the checks
    # begin again, which show an admin what is wrong and look once more
    own.looked([MAIL])
    assert not state_of(own.check(), MAIL).startswith("ready")
    assert own.still and own.info("sign_in") == [MAIL]
    # Right in between, it begins anew
    if wrong == "cname":
        own.leads(MAIL)
        own.looked([MAIL])
        own.leads(MAIL, "elsewhere.example")
        own.looked([MAIL], later=True)
    own.watch([], later=True)
    # It still answers there, and people can sign in again once all is right
    assert own.info("domains") == [MAIL]
    own.works(MAIL)
    own.watch([MAIL])


def test__an_address_is_looked_at_as_the_mail_domain_too(own: Deployment) -> None:
    own.works(MAIL)
    own.check()
    assert own.info("sign_in") == [MAIL]
    assert call("admin_set_domain", f'("{MAIL}")') == "()"
    own.leads(MAIL, "elsewhere.example")
    told = own.check()
    assert told.count(f'name = "{MAIL}"') == 1
    assert state_of(told, MAIL).startswith("records: The CNAME record")
    own.watch([], later=True)


def test__an_address_outside_the_mail_domain_is_the_controllers(
    own: Deployment,
) -> None:
    own.works(MAIL)
    own.check()
    more = f'(vec {{ "{MAIL}"; "mail.example.org" }})'
    assert ask("set_domains", more, own.identity) == "()"
    own.watch([MAIL, "mail.example.org"])
    # The backend leaves its sign-in alone, whatever its records say
    own.registered("mail.example.org", OTHER)
    own.leads(MAIL, "elsewhere.example")
    own.looked([MAIL, "mail.example.org"])
    own.watch(["mail.example.org"], later=True)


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
