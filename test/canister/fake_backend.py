"""Wasm modules made in the test itself, that answer the manager's calls as a
mail backend or a webmail would, or as a bad release might"""

import base64
import struct
from typing import Dict, List, Optional


def unsigned(value: int) -> bytes:
    """A number as Candid writes a length"""
    out = bytearray()
    while True:
        value, byte = value >> 7, value & 0x7F
        out.append(byte | (0x80 if value else 0))
        if not value:
            return bytes(out)


def _signed(value: int) -> bytes:
    out = bytearray()
    while True:
        value, byte = value >> 7, value & 0x7F
        last = value == 0 and not byte & 0x40
        out.append(byte | (0 if last else 0x80))
        if last:
            return bytes(out)


def _vector(items: List[bytes]) -> bytes:
    return unsigned(len(items)) + b"".join(items)


def _text(text: str) -> bytes:
    return unsigned(len(text.encode())) + text.encode()


def _field(name: str) -> int:
    code = 0
    for byte in name.encode():
        code = (code * 223 + byte) % 2**32
    return code


def health(
    version: str,
    held_until_ns: Optional[int],
    problems: Optional[List[str]] = None,
    waiting: int = 0,
) -> bytes:
    """An answer of upgrade_health, as Candid"""
    opt = b"\0" if held_until_ns is None else b"\1" + struct.pack("<Q", held_until_ns)
    # Its type, and its value: type 0 is the record, 1 an opt nat64, 2 a vec text
    fields = {
        "version": (b"\x71", _text(version)),
        "held_until_ns": (b"\1", opt),
        "problems": (b"\2", _vector([_text(p) for p in problems or []])),
        "mailboxes": (b"\x78", struct.pack("<Q", 1)),
        "waiting": (b"\x78", struct.pack("<Q", waiting)),
        "need_repair": (b"\x78", struct.pack("<Q", 0)),
    }
    names = sorted(fields, key=_field)
    record = b"\x6c" + _vector([unsigned(_field(n)) + fields[n][0] for n in names])
    return (
        b"DIDL"
        + _vector([record, b"\x6e\x78", b"\x6d\x71"])
        + b"\1\0"
        + b"".join(fields[n][1] for n in names)
    )


def module(
    name: str, replies: Dict[str, bytes], refuses_upgrades: bool = False
) -> bytes:
    """A canister whose update methods give these replies. Its wasm differs for
    each name. One that refuses upgrades traps in canister_post_upgrade."""

    def section(number: int, content: bytes) -> bytes:
        return bytes([number]) + unsigned(len(content)) + content

    def body(code: bytes) -> bytes:
        return unsigned(len(code) + 2) + b"\0" + code + b"\x0b"

    methods = {f"canister_update {method}": reply for method, reply in replies.items()}
    data = b""
    codes, exports = [], [_text("memory") + b"\2\0"]
    imports = [("msg_reply_data_append", 1), ("msg_reply", 0)]
    for index, (method, reply) in enumerate(methods.items(), len(imports)):
        # i32.const <where>, i32.const <size>, call append, call reply
        codes.append(
            body(
                b"\x41"
                + _signed(len(data))
                + b"\x41"
                + _signed(len(reply))
                + b"\x10\0\x10\1"
            )
        )
        exports.append(_text(method) + b"\0" + unsigned(index))
        data += reply
    if refuses_upgrades:
        exports.append(
            _text("canister_post_upgrade") + b"\0" + unsigned(len(imports) + len(codes))
        )
        codes.append(body(b"\0"))  # unreachable
    return (
        b"\0asm\1\0\0\0"
        + section(0, _text("name of the test") + name.encode())
        + section(1, _vector([b"\x60\0\0", b"\x60\2\x7f\x7f\0"]))
        + section(
            2,
            _vector([_text("ic0") + _text(n) + b"\0" + bytes([t]) for n, t in imports]),
        )
        + section(3, _vector([b"\0"] * len(codes)))
        + section(5, _vector([b"\0\1"]))  # one page of memory
        + section(7, _vector(exports))
        + section(10, _vector(codes))
        + section(11, _vector([b"\0\x41\0\x0b" + unsigned(len(data)) + data]))
    )


# Where the fake webmail keeps what its installation gave it: the lengths of the
# two parts of its answer around the version, and then these parts
KEPT, FIRST, SECOND, END = 1024, 1032, 1096, 1192


def webmail_settings(backend: str, website: Optional[str] = None) -> bytes:
    """The argument of its installation, which only the fake one reads"""
    raw = base64.b32decode(
        (joined := backend.replace("-", "").upper()) + "=" * (-len(joined) % 8)
    )[4:]
    # network and website; then domains, backend and mail_domain
    first = _text("local") + (b"\0" if website is None else b"\1" + _text(website))
    second = b"\0" + b"\1" + unsigned(len(raw)) + raw + b"\0"
    return (
        struct.pack("<II", len(first), len(second))
        + first.ljust(SECOND - FIRST, b"\0")
        + second.ljust(END - SECOND, b"\0")
    )


def webmail_module(version: str, says: Optional[str] = None, name: str = "") -> bytes:
    """A webmail whose `info` tells the version and what it was installed with,
    which an upgrade keeps. One that says "nothing" has no `info`."""
    opt_text, texts = b"\x6e\x71", b"\x6d\x71"
    names = ["network", "website", "version", "domains", "backend", "mail_domain"]
    assert names == sorted(names, key=_field)
    types = [b"\x71", b"\1", b"\x71", b"\2", b"\x68", b"\1"]
    record = b"\x6c" + _vector([unsigned(_field(n)) + t for n, t in zip(names, types)])
    head = b"DIDL" + _vector([record, opt_text, texts]) + b"\1\0"
    told = _text(says or version)
    data = head + told
    assert len(data) < KEPT

    def const(value: int) -> bytes:
        return b"\x41" + _signed(value)

    def call(function: int) -> bytes:
        return b"\x10" + unsigned(function)

    def body(code: bytes) -> bytes:
        return unsigned(len(code) + 2) + b"\0" + code + b"\x0b"

    def section(number: int, content: bytes) -> bytes:
        return bytes([number]) + unsigned(len(content)) + content

    size = END - KEPT
    load = b"\x28\2\0"  # i32.load
    init = (
        *(const(1), call(5), b"\x1a"),  # stable_grow, drop
        *(const(KEPT), const(0), const(size), call(2)),
        *(const(0), const(KEPT), const(size), call(3)),
    )
    info = (
        *(const(KEPT), const(0), const(size), call(4)),
        *(const(0), const(len(head)), call(0)),
        *(const(FIRST), const(KEPT), load, call(0)),
        *(const(len(head)), const(len(told)), call(0)),
        *(const(SECOND), const(KEPT + 4), load, call(0)),
        call(1),
    )
    imports = [
        ("msg_reply_data_append", 1),
        ("msg_reply", 0),
        ("msg_arg_data_copy", 2),
        ("stable_write", 2),
        ("stable_read", 2),
        ("stable_grow", 3),
    ]
    types_of = [b"\x60\0\0", b"\x60\2\x7f\x7f\0", b"\x60\3\x7f\x7f\x7f\0"]
    types_of.append(b"\x60\1\x7f\1\x7f")
    method = "canister_query info" if says != "nothing" else "canister_query other"
    exports = [
        _text("memory") + b"\2\0",
        _text("canister_init") + b"\0\6",
        _text(method) + b"\0\7",
    ]
    return (
        b"\0asm\1\0\0\0"
        + section(0, _text("name of the test") + f"webmail {version} {name}".encode())
        + section(1, _vector(types_of))
        + section(
            2,
            _vector([_text("ic0") + _text(n) + b"\0" + bytes([t]) for n, t in imports]),
        )
        + section(3, _vector([b"\0", b"\0"]))
        + section(5, _vector([b"\0\1"]))
        + section(7, _vector(exports))
        + section(10, _vector([body(b"".join(init)), body(b"".join(info))]))
        + section(11, _vector([b"\0\x41\0\x0b" + unsigned(len(data)) + data]))
    )
