"""A guest's answer (RFC 5546 REPLY) that its envelope domain does not vouch
for counts when a valid DKIM signature (RFC 6376) of a domain aligned with its
From address signs it, on a local replica. The mail is signed by dkimpy, an
implementation of its own, with keys made here and given to the canister by a
test hook; one key is fetched over DNS-over-HTTPS, as the canister fetches
every key it does not know. docs/protocols.md maps them to the RFCs' sections.

$ make build-test
$ icp network start -d
$ pytest --network=local --identity=$TEST_IDENTITY test/canister/test_dkim.py

Reinstalls the email-canister-test canister, which erases its mail.
"""

# pylint: disable=missing-function-docstring, redefined-outer-name, unused-argument

import base64
import itertools
import re
from typing import Dict, List, Optional, Tuple

import dkim  # type: ignore[import-untyped]
import dns.flags
import dns.message
import dns.rcode
import dns.rrset
import pytest
from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric import rsa

from .support import (
    CANISTER_NAME,
    DOMAIN,
    OK,
    add_mailbox,
    call,
    candid_text,
    icp,
    mail,
    raw_request,
    transformed,
    wait_until_drained,
)
from .test_calendar import uids_in
from .test_invitation import (
    CALENDAR_HEADERS,
    add,
    calendar_body,
    events,
    guest_line,
    ics,
    message_uid,
    move,
    only_event,
    put_with_guests,
    reply,
)
from .test_invitation import clean  # pylint: disable=unused-import
from .test_mailbox import USER_A, found, principal_of, uids

GUEST = "guest@guest.example"
# The fields a signature must cover besides From: those that say how the body
# is read, signed even where absent, as a signer may
BODY_FIELDS = [b"mime-version", b"content-type", b"content-transfer-encoding"]
SIGNED = [b"from", b"to", b"subject", b"date", b"message-id", *BODY_FIELDS]
MESSAGES = itertools.count(1)


@pytest.fixture(scope="module", autouse=True)
def canister(network: str, identity: str) -> None:
    icp("deploy", CANISTER_NAME, "--mode", "reinstall", "--yes", identity=identity)
    icp("canister", "top-up", "--amount", "20t", CANISTER_NAME, identity=identity)
    call("admin_set_domain", f'("{DOMAIN}")')
    assert "error" not in add_mailbox("alice", principal_of(USER_A)).lower()


def new_key() -> Tuple[bytes, str]:
    """A private key, and the DKIM key record of its public key"""
    key = rsa.generate_private_key(public_exponent=65537, key_size=2048)
    private = key.private_bytes(
        serialization.Encoding.PEM,
        serialization.PrivateFormat.TraditionalOpenSSL,
        serialization.NoEncryption(),
    )
    public = key.public_key().public_bytes(
        serialization.Encoding.DER, serialization.PublicFormat.SubjectPublicKeyInfo
    )
    return private, f"v=DKIM1; k=rsa; p={base64.b64encode(public).decode()}"


KEYS: Dict[Tuple[str, str], Tuple[bytes, str]] = {}


def public_key(n: int, e: int) -> str:
    """The p= value of the RSA public key (n, e)"""
    der = (
        rsa.RSAPublicNumbers(e, n)
        .public_key()
        .public_bytes(
            serialization.Encoding.DER,
            serialization.PublicFormat.SubjectPublicKeyInfo,
        )
    )
    return base64.b64encode(der).decode()


# The p= value of a public key, for key records
KEY = new_key()[1].split("p=")[1]


def key_of(domain: str, selector: str) -> bytes:
    """The private key for the name, made once, and its record given to the
    canister"""
    if (domain, selector) not in KEYS:
        KEYS[(domain, selector)] = new_key()
        set_key(domain, selector, KEYS[(domain, selector)][1])
    return KEYS[(domain, selector)][0]


def set_key(domain: str, selector: str, record: Optional[str]) -> None:
    value = "null" if record is None else f'opt "{candid_text(record)}"'
    call("dev_dkim_key", f'("{domain}", "{selector}", {value})')


def message(
    sender: str = GUEST,
    extra: Optional[List[str]] = None,
    ics: str = "",
    subject: str = "Accepted: Party",
) -> bytes:
    """A guest's answer as mail, before it is signed"""
    head = [
        f"From: A Guest <{sender}>",
        f"To: alice@{DOMAIN}",
        f"Subject: {subject}",
        "Date: Thu, 03 Dec 2026 12:00:00 +0000",
        f"Message-ID: <answer{next(MESSAGES)}@guest.example>",
        *(f"{name}: {value}" for name, value in CALENDAR_HEADERS),
        *(extra or []),
    ]
    return ("\r\n".join(head) + "\r\n\r\n").encode() + calendar_body(ics or reply())


def signed(
    raw: bytes,
    domain: str = "guest.example",
    selector: str = "s1",
    how: Tuple[bytes, bytes] = (b"relaxed", b"relaxed"),
    fields: Optional[List[bytes]] = None,
) -> bytes:
    signature: bytes = dkim.sign(
        raw,
        selector.encode(),
        domain.encode(),
        key_of(domain, selector),
        canonicalize=how,
        include_headers=SIGNED if fields is None else fields,
    )
    return signature + raw


def deliver_raw(raw: bytes, envelope: str = "relay.example") -> None:
    """Delivered as the gateway delivers it, by the domain `envelope`"""
    assert re.search(OK, call("smtp_request", raw_request(raw, "bounce", envelope)))
    wait_until_drained()


def accepted() -> bool:
    return "PARTSTAT=ACCEPTED" in guest_line()


@pytest.mark.parametrize(
    "signer,sender,envelope",
    [
        # Through a relay, as between two deployments
        ("guest.example", GUEST, "relay.example"),
        # By a bounce domain under the guest's (docs/protocols.md, D22)
        ("guest.example", GUEST, "bounce.guest.example"),
        # Signed by a domain above the guest's
        ("guest.example", "guest@mail.guest.example", "relay.example"),
    ],
)
def test__an_answer_signed_by_the_guests_domain_is_taken(
    signer: str, sender: str, envelope: str
) -> None:
    put_with_guests(guests=(sender, "two@guest.example"))
    deliver_raw(signed(message(sender, ics=reply(attendee=sender)), signer), envelope)
    assert "PARTSTAT=ACCEPTED" in guest_line(sender)


@pytest.mark.parametrize(
    "how", [(b"simple", b"simple"), (b"relaxed", b"simple"), (b"simple", b"relaxed")]
)
def test__each_canonicalization_is_read(how: Tuple[bytes, bytes]) -> None:
    put_with_guests()
    deliver_raw(signed(message(), how=how))
    assert accepted()


def test__an_answer_without_an_aligned_valid_signature_changes_nothing() -> None:
    put_with_guests()
    revoked = signed(message(), selector="revoked")
    set_key("guest.example", "revoked", "v=DKIM1; k=rsa; p=")
    gone = signed(message(), selector="gone")
    set_key("guest.example", "gone", None)
    for raw in [
        # Not signed
        message(),
        # Signed by the relay, which is not the guest's domain
        signed(message(), "relay.example"),
        # By a domain that only ends like the guest's
        signed(message(), "notguest.example"),
        # By a domain under the guest's, which someone else may run (D22)
        signed(message(), "mail.guest.example"),
        # Changed after it was signed
        signed(message()).replace(b"You are invited", b"You are invited!"),
        signed(message()).replace(b"Accepted: Party", b"Accepted: Parti"),
        # A second From, above the one signed
        b"From: guest@guest.example\r\n" + signed(message()),
        # Without its Content-Type or MIME-Version signed, which could be
        # replaced to read the same body as other parts
        signed(message(), fields=[f for f in SIGNED if f != b"content-type"]),
        signed(message(), fields=[f for f in SIGNED if f != b"mime-version"]),
        # Its key revoked, or none at its name
        revoked,
        gone,
    ]:
        deliver_raw(raw)
    assert not accepted()
    # The guest's own domain still vouches for it
    deliver_raw(message(), "guest.example")
    assert accepted()


def test__a_signature_with_utf_8_in_it_is_read() -> None:
    """An i= of SMTPUTF8 mail (RFC 8616 4)"""
    put_with_guests()
    raw = message()
    signature: bytes = dkim.sign(
        raw,
        b"s1",
        b"guest.example",
        key_of("guest.example", "s1"),
        identity="jürgen@guest.example".encode(),
        include_headers=[b"from", *BODY_FIELDS],
    )
    deliver_raw(signature + raw)
    assert accepted()


def test__a_key_not_known_is_fetched_and_kept() -> None:
    put_with_guests()
    private, _ = new_key()
    raw = message()
    signature: bytes = dkim.sign(
        raw,
        b"unknown",
        b"guest.example",
        private,
        include_headers=[b"from", *BODY_FIELDS],
    )
    assert "null" in call("dev_dkim_cached", '("guest.example", "unknown")')
    # The parse waits for the fetch, which finds no such name on the internet
    deliver_raw(signature + raw)
    assert 'opt ""' in call("dev_dkim_cached", '("guest.example", "unknown")')
    assert not accepted()


@pytest.mark.parametrize(
    "case", ["testing", "late v=", "version 2", "not RSA", "bare LF"]
)
def test__a_signature_that_counts_for_nothing(case: str) -> None:
    put_with_guests()
    if case in ("late v=", "version 2", "not RSA"):
        # v= anywhere but first, another version, another kind of key
        # (RFC 6376 3.6.1)
        selector = case.replace(" ", "").replace("=", "").lower()
        raw = signed(message(), selector=selector)
        key = KEYS[("guest.example", selector)][1].split("p=")[1]
        record = {
            "late v=": f"k=rsa; p={key}; v=DKIM1",
            "version 2": f"v=DKIM2; k=rsa; p={key}",
            "not RSA": f"v=DKIM1; k=ed25519; p={key}",
        }[case]
        set_key("guest.example", selector, record)
    elif case == "testing":
        # Its domain testing DKIM (RFC 6376 3.6.1)
        raw = signed(message(), selector="testing")
        set_key(
            "guest.example", "testing", KEYS[("guest.example", "testing")][1] + "; t=y"
        )
    else:
        # A From that a bare LF starts, which only the MIME parser reads: the
        # guest's, above the signed one of someone else at the domain
        raw = f"X-A: 1\nFrom: {GUEST}\r\n".encode() + signed(
            message("other@guest.example")
        )
    deliver_raw(raw)
    assert not accepted()
    # The guest's own domain still vouches for it
    deliver_raw(message(), "guest.example")
    assert accepted()


@pytest.mark.parametrize("first", [True, False])
def test__any_key_record_at_the_name_may_verify(first: bool) -> None:
    """A name with more than one key record, as while a key is replaced"""
    put_with_guests()
    selector = f"two{int(first)}"
    raw = signed(message(), selector=selector)
    records = [KEYS[("guest.example", selector)][1], "v=DKIM1; k=rsa; p="]
    set_key("guest.example", selector, "\n".join(records if first else records[::-1]))
    deliver_raw(raw)
    assert accepted()


def cached(selector: str) -> str:
    return call("dev_dkim_cached", f'("guest.example", "{selector}")')


def test__only_the_first_signature_s_key_is_fetched() -> None:
    """A second key fetched could push the first out of a full cache before it
    is read, and the parse wait for ever"""
    put_with_guests()
    raw = message()
    for selector in ("second", "first"):
        raw = (
            dkim.sign(
                raw,
                f"{selector}-unknown".encode(),
                b"guest.example",
                new_key()[0],
                include_headers=[b"from", *BODY_FIELDS],
            )
            + raw
        )
    deliver_raw(raw)
    assert 'opt ""' in cached("first-unknown")
    assert "null" in cached("second-unknown")
    assert not accepted()


def test__a_key_is_fetched_only_for_an_answer_that_would_count() -> None:
    put_with_guests()

    def deliver(selector: str, ics: str) -> None:
        raw = message(ics=ics)
        deliver_raw(
            dkim.sign(
                raw,
                selector.encode(),
                b"guest.example",
                new_key()[0],
                include_headers=[b"from", *BODY_FIELDS],
            )
            + raw
        )

    # To an event the mailbox does not have
    deliver("elsewhere", reply(uid="elsewhere"))
    # From a blocked sender, whose mail goes to Spam
    mail("mail_block", "alice", f'("{GUEST}")', USER_A)
    deliver("blocked", reply())
    assert "null" in cached("elsewhere")
    assert "null" in cached("blocked")
    assert not accepted()


def doh_response(
    records: List[str], rcode: dns.rcode.Rcode = dns.rcode.NOERROR
) -> bytes:
    query = dns.message.make_query("s1._domainkey.guest.example.", "TXT")
    query.id = 0
    response = dns.message.make_response(query)
    response.set_rcode(rcode)
    if records:
        response.answer.append(
            dns.rrset.from_text(
                "s1._domainkey.guest.example.", 300, "IN", "TXT", *records
            )
        )
    return response.to_wire()


def txt(record: str) -> str:
    """A TXT record's text in DNS presentation form, in strings of 200"""
    escaped = [
        "".join(
            f"\\{ord(c):03d}" if c in '\\"\t\r\n' else c for c in record[i : i + 200]
        )
        for i in range(0, len(record), 200)
    ]
    return " ".join(f'"{part}"' for part in escaped)


def test__the_transform_keeps_what_every_node_agrees_on() -> None:
    """RFC 8484 4.2: the answer of a DoH GET, read as RFC 1035 4.1 writes it"""
    # Key records, each one's strings joined (RFC 6376 3.6.2.2), sorted, one to
    # a line; other text left out
    assert transformed(
        "dkim_transform",
        200,
        doh_response([f'"v=DKIM1; " {txt("p=" + KEY)}', '"another record"']),
    ) == (200, f"v=DKIM1; p={KEY}")
    records = [f"v=DKIM1; n=b; p={KEY}", "a; b", f"k=rsa; n=a; p={KEY}"]
    assert transformed(
        "dkim_transform", 200, doh_response([txt(r) for r in records])
    ) == (
        200,
        f"k=rsa; n=a; p={KEY}\nv=DKIM1; n=b; p={KEY}",
    )
    assert transformed(
        "dkim_transform", 200, doh_response(['"v=spf1 -all"', '"another record"'])
    ) == (
        404,
        "",
    )
    # A few at most, of the keys key_of takes only
    many = [txt(f"n={c}; p={KEY}") for c in "EDCBA"]
    assert transformed("dkim_transform", 200, doh_response(many)) == (
        200,
        "\n".join(f"n={c}; p={KEY}" for c in "ABCD"),
    )
    others = [txt(f"k=ed25519; n={c}; p={KEY}") for c in "ABCD"] + ['"v=DKIM1; p="']
    assert transformed(
        "dkim_transform", 200, doh_response(others + [txt(f"v=DKIM1; p={KEY}")])
    ) == (
        200,
        f"v=DKIM1; p={KEY}",
    )
    assert transformed("dkim_transform", 200, doh_response([], dns.rcode.NXDOMAIN)) == (
        404,
        "",
    )
    assert transformed("dkim_transform", 200, doh_response([])) == (404, "")
    assert transformed("dkim_transform", 200, doh_response([], dns.rcode.SERVFAIL)) == (
        502,
        "",
    )
    assert transformed("dkim_transform", 500, doh_response(['"v=DKIM1; p=QUJD"'])) == (
        502,
        "",
    )
    assert transformed(
        "dkim_transform", 200, doh_response(['"v=DKIM1; p=QUJD"'])[:-3]
    ) == (502, "")
    truncated = dns.message.from_wire(doh_response(['"x"']))
    truncated.flags |= dns.flags.TC
    assert transformed("dkim_transform", 200, truncated.to_wire()) == (502, "")


@pytest.mark.parametrize(
    "record,kept",
    [
        # RFC 6376 3.2, a tag-list
        (" v = DKIM1 ;\tk = rsa ; p = {p} ", True),  # FWS around = and ;
        ("v=DKIM1; n=a\r\n b; p={p}", True),  # a folded value
        ("v=DKIM1; p={p};", True),  # a last ;
        ("v=DKIM1;; p={p}", False),  # an empty tag-spec
        ("v=DKIM1; rsa; p={p}", False),  # a tag-spec without =
        ("v=DKIM1; p={p}; p={p}", False),  # a tag named twice
        ("v=DKIM1; 1n=x; p={p}", False),  # a tag-name not starting with ALPHA
        ("v=DKIM1; n_1=x; p={p}", True),  # ALNUMPUNC
        ("v=DKIM1; P={p}", False),  # names are case-sensitive
        ("v=DKIM1; x=any thing; p={p}", True),  # an unknown tag is ignored
        # RFC 6376 3.6.1, a key record
        ("p={p}", True),  # v= is optional
        ("k=rsa; v=DKIM1; p={p}", False),  # v= is the first tag
        ("v=DKIM2; p={p}", False),  # of DKIM1
        ("h=sha1:sha256; p={p}", True),  # h= lists sha256
        ("h=sha1; p={p}", False),
        ("k=rsa; p={p}", True),  # rsa, the default
        ("k=ed25519; p={p}", False),
        ("s=email; p={p}", True),
        ("s=*; p={p}", True),
        ("s=other; p={p}", False),
        ("t=s; p={p}", True),
        ("t=y; p={p}", False),  # a domain testing DKIM
        ("v=DKIM1;\np={p}", False),  # a LF not in a fold
        ("v=DKIM1;\r\np={p}", False),  # a CRLF without white space after it
        ("v=DKIM1; p={p_small}", False),  # under 1024 bits (RFC 8301 3.2)
        ("v=DKIM1; p={p_big_e}", False),  # an exponent of more than 8 bytes
        ("v=DKIM1; p={p_1024}", True),  # 1024 bits
        ("v=DKIM1; p={p_1020}", False),  # 1020 bits, in 128 bytes
        ("v=DKIM1; p={p_4096}", True),  # 4096 bits
        ("v=DKIM1; p={p_large}", False),  # over 4096 bits
        ("v=DKIM1; p={p_even}", False),  # an even modulus
        ("v=DKIM1;\rp={p}", False),  # a CR not in a fold
        ("v=DKIM1; p=", False),  # revoked
        ("v=DKIM1; k=rsa", False),  # no key
        ("v=DKIM1; p=QUJD", False),  # not an RSA key
        ("v=DKIM1; p={p_spaced}", True),  # white space in base64
    ],
)
def test__a_key_record_is_read_as_rfc_6376_writes_it(record: str, kept: bool) -> None:
    text = record.format(
        p=KEY,
        p_spaced=KEY[:100] + " " + KEY[100:],
        p_small=public_key((1 << 511) + 1, 65537),
        p_big_e=public_key((1 << 2047) + 1, (1 << 80) + 1),
        p_1024=public_key((1 << 1023) + 1, 65537),
        p_1020=public_key((1 << 1019) + 1, 65537),
        p_4096=public_key((1 << 4095) + 1, 65537),
        p_large=public_key((1 << 4096) + 1, 65537),
        p_even=public_key((1 << 2047) + 2, 65537),
    )
    answer = (200, text.replace("\r", " ").replace("\n", " ")) if kept else (404, "")
    assert transformed("dkim_transform", 200, doh_response([txt(text)])) == answer


@pytest.mark.parametrize(
    "field",
    [
        "MIME-Version: 1.0",
        'Content-Type: multipart/mixed; boundary="mixed"',
        "Content-Transfer-Encoding: 7bit",
    ],
)
def test__a_second_field_that_says_how_the_body_is_read_counts_for_nothing(
    field: str,
) -> None:
    """Above the signed message, one that the signature need not cover: the
    MIME parser might read it in place of the one signed"""
    put_with_guests()
    extra = [field] if "Transfer" in field else None
    deliver_raw(field.encode() + b"\r\n" + signed(message(extra=extra)))
    assert not accepted()
    # Such a message with one of each counts
    deliver_raw(signed(message(extra=extra)))
    assert accepted()


def test__a_signed_answer_to_another_organizer_changes_nothing() -> None:
    """A guest's signed answer to someone else's event of the same UID, sent
    on to this mailbox (F2 of the scan of the DKIM check)"""
    put_with_guests()
    ics = reply().replace(
        f"ORGANIZER:mailto:alice@{DOMAIN}", "ORGANIZER:mailto:x@y.example"
    )
    deliver_raw(signed(message(ics=ics)))
    # Nor one without an ORGANIZER, which a REPLY has (RFC 5546 3.2.3)
    ics = reply().replace(f"ORGANIZER:mailto:alice@{DOMAIN}\r\n", "")
    deliver_raw(signed(message(ics=ics)))
    # Nor one whose ORGANIZER is too long to read, by the guest's own domain
    ics = reply().replace(
        f"ORGANIZER:mailto:alice@{DOMAIN}", f"ORGANIZER:mailto:{'x' * 330}@y.example"
    )
    deliver_raw(message(ics=ics), "guest.example")
    assert not accepted()
    deliver_raw(signed(message()))
    assert accepted()


# An organizer's invitations (RFC 5546 REQUEST and CANCEL) that their envelope
# domain does not vouch for, signed by the organizer's domain


ORGANIZER = "org@sender.example"
SUBJECTS = itertools.count(1)


def invitation(text: str, subject: str = "") -> bytes:
    """The organizer's invitation as mail, before it is signed"""
    title = subject or f"Invitation {next(SUBJECTS)}"
    return message(ORGANIZER, ics=text, subject=title)


def by_organizer(raw: bytes) -> bytes:
    return signed(raw, "sender.example")


def test__a_signed_invitation_goes_by_its_from_domain_through_any_relay() -> None:
    """docs/protocols.md, D34: the relay's envelope does not key it"""
    first = ics("relayed@sender.example", "First")
    deliver_raw(by_organizer(invitation(first)), "relay.example")
    moved = ics("relayed@sender.example", "Moved", sequence=1)
    deliver_raw(by_organizer(invitation(moved)), "other-relay.example")
    only_event()
    assert "SUMMARY:Moved" in events()


def fetches(budget: str) -> int:
    """The key fetches counted this hour, after setting the budget if given"""
    found = re.search(r"\(([\d_]+)", call("dev_dkim_budget", budget))
    assert found
    return int(found.group(1).replace("_", ""))


def test__the_pump_fetches_few_keys_an_hour_for_all_senders() -> None:
    """Any sender can ask for a fetch with a new selector, and each holds the
    pump up for every mailbox: past the hour's fetches, the parse takes a key
    it does not know as none, and stores nothing"""
    assert fetches("(opt 1)") == 0
    try:
        for n in (1, 2):
            selector = f"budget{n}"
            raw = invitation(ics(f"budget{n}@sender.example", f"Budget {n}"))
            signature: bytes = dkim.sign(
                raw,
                selector.encode(),
                b"sender.example",
                new_key()[0],
                include_headers=SIGNED,
            )
            deliver_raw(signature + raw, "relay.example")
        # The first was fetched, and found none; the second was not
        assert fetches("(null)") == 1
        found_key = call("dev_dkim_cached", '("sender.example", "budget1")')
        assert 'opt ""' in found_key
        assert "null" in call("dev_dkim_cached", '("sender.example", "budget2")')
        # Both still arrive, keyed by their envelope
        assert len(uids_in(events())) == 2
    finally:
        call("dev_dkim_budget", "(opt 12)")  # g_fetch_budget in dkim_keys.cpp


def test__an_unsigned_invitation_does_not_touch_a_signed_one() -> None:
    """Through the same relay, as anyone using it could send, or signed by a
    key that could not be fetched: it changes nothing, and adds no copy"""
    first = ics("kept@sender.example", "First")
    deliver_raw(by_organizer(invitation(first)), "relay.example")
    cancel = ics("kept@sender.example", "First", method="CANCEL", sequence=1)
    deliver_raw(invitation(cancel), "relay.example")
    forged = ics("kept@sender.example", "Forged", sequence=2)
    deliver_raw(invitation(forged, "Forged"), "relay.example")
    gone = signed(
        invitation(ics("kept@sender.example", "Gone", sequence=3)),
        "sender.example",
        selector="gone",
    )
    set_key("sender.example", "gone", None)
    deliver_raw(gone, "other-relay.example")
    only_event()
    assert "SUMMARY:First" in events()
    # Nor does a member add it from its message
    assert "signed this invitation" in add(message_uid("Forged"))
    # An unsigned invitation of another event is still taken, as its own
    other = ics("other@sender.example", "Other")
    deliver_raw(invitation(other), "relay.example")
    assert len(uids_in(events())) == 2


def test__a_signed_cancel_counts_only_where_it_is_meant_to() -> None:
    """docs/protocols.md, D39: a guest whom it uninvites passes it on, through
    their own domain; its signature does not name the receiver"""
    alice = f"ATTENDEE;PARTSTAT=NEEDS-ACTION;RSVP=TRUE:mailto:alice@{DOMAIN}"
    removed = "ATTENDEE:mailto:removed@guest.example"

    def cancel(uid: str, sequence: int, extra: Optional[List[str]] = None) -> bytes:
        text = ics(uid, method="CANCEL", sequence=sequence, extra=extra)
        return by_organizer(invitation(text.replace(alice, removed)))

    deliver_raw(by_organizer(invitation(ics("meant@sender.example"))))
    deliver_raw(cancel("meant@sender.example", 1), "guest.example")
    only_event()
    # Nor does one date of it, called off for all, vouch for the rest
    text = ics("meant@sender.example", method="CANCEL", sequence=2)
    head, event = text.split("BEGIN:VEVENT\r\n", 1)
    event = event.split("END:VEVENT", 1)[0]
    date = [
        line
        for line in event.split("\r\n")
        if line.startswith(("UID", "DTSTAMP", "ORGANIZER", "SEQUENCE"))
    ]
    both = (
        f"{head}BEGIN:VEVENT\r\n{event.replace(alice, removed)}END:VEVENT\r\n"
        "BEGIN:VEVENT\r\n"
        + "\r\n".join([*date, "RECURRENCE-ID:20261203T210000Z", "STATUS:CANCELLED"])
        + "\r\nEND:VEVENT\r\nEND:VCALENDAR\r\n"
    )
    deliver_raw(by_organizer(invitation(both)), "guest.example")
    only_event()
    # Called off for every guest, it counts wherever it comes from, however
    # many guests it names
    guests = [f"ATTENDEE:mailto:guest{n}@guest.example" for n in range(60)]
    deliver_raw(cancel("meant@sender.example", 3, ["STATUS:CANCELLED", *guests]))
    assert uids_in(events()) == []
    # So does one that names the mailbox
    deliver_raw(by_organizer(invitation(ics("named@sender.example"))))
    named = ics("named@sender.example", method="CANCEL", sequence=1)
    deliver_raw(by_organizer(invitation(named)), "other-relay.example")
    assert uids_in(events()) == []


def test__an_invitation_added_again_keeps_the_key_its_parse_chose() -> None:
    """A member adds a deleted signed invitation from its message once its key
    has left the cache: the organizer's next update still finds it"""
    first = ics("again@sender.example", "Again")
    deliver_raw(by_organizer(invitation(first, "Again")), "relay.example")
    assert "(true)" in mail("mail_cal_delete", "alice", f'("{only_event()}")', USER_A)
    set_key("sender.example", "s1", None)
    try:
        assert "(true)" in add(message_uid("Again"))
    finally:
        set_key("sender.example", "s1", KEYS[("sender.example", "s1")][1])
    moved = ics("again@sender.example", "Moved", sequence=1)
    deliver_raw(by_organizer(invitation(moved)), "other-relay.example")
    only_event()
    assert "SUMMARY:Moved" in events()


def test__a_member_s_add_fetches_a_key_not_known() -> None:
    """A signed invitation that came while its sender was blocked, so that its
    parse fetched no key, then moved to the Inbox"""
    mail("mail_block", "alice", f'("{ORGANIZER}")', USER_A)
    raw = invitation(ics("blocked@sender.example", "Blocked"), "Blocked")
    deliver_raw(
        dkim.sign(
            raw,
            b"add-unknown",
            b"sender.example",
            new_key()[0],
            include_headers=SIGNED,
        )
        + raw,
        "relay.example",
    )
    known = '("sender.example", "add-unknown")'
    assert "null" in call("dev_dkim_cached", known)
    mail("mail_unblock", "alice", f'("{ORGANIZER}")', USER_A)
    (uid,) = uids(found(USER_A, "Blocked", folder=2))
    move(uid, 0)
    # Even when the pump may fetch no more keys this hour, and not counted
    assert fetches("(opt 0)") == 0
    try:
        # The fetch finds no such name on the internet: the envelope keys it
        assert "(true)" in add(uid)
        assert 'opt ""' in call("dev_dkim_cached", known)
        assert fetches("(null)") == 0
    finally:
        call("dev_dkim_budget", "(opt 12)")  # g_fetch_budget in dkim_keys.cpp
    only_event()


def test__a_member_s_add_of_a_cancel_is_refused() -> None:
    """Whatever the signature says, before its key is fetched. It came while
    its sender was blocked, so that its parse fetched no key either. That the
    add fetches none shows only in its cost: a refusal traps, which would take
    a fetched key out of the cache again."""
    mail("mail_block", "alice", f'("{ORGANIZER}")', USER_A)
    cancel = ics("gone@sender.example", "Gone", method="CANCEL", sequence=1)
    raw = invitation(cancel, "Called off")
    deliver_raw(
        dkim.sign(
            raw,
            b"cancel-unknown",
            b"sender.example",
            new_key()[0],
            include_headers=SIGNED,
        )
        + raw,
        "relay.example",
    )
    mail("mail_unblock", "alice", f'("{ORGANIZER}")', USER_A)
    (uid,) = uids(found(USER_A, "Called off", folder=2))
    move(uid, 0)
    assert "no invitation the calendar can read" in add(uid)
