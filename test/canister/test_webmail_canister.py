"""The webmail as one wasm, on a local replica: what it serves through the
gateway, which checks its certificates, who may change its settings, and which
settings it refuses. The browser tests of the same wasm are in
webmail/e2e/wasm.spec.ts.

$ make build-webmail
$ icp network start -d
$ pytest --network=local --identity=$TEST_IDENTITY test/canister/test_webmail_canister.py

Reinstalls the webmail-wasm canister. Needs Node.js, for brand.mjs and
domain.mjs, whose files the canister's are compared with.
"""

# pylint: disable=missing-function-docstring, redefined-outer-name, unused-argument

import json
import re
import subprocess
import urllib.error
import urllib.request
from pathlib import Path
from typing import Dict, Optional, Tuple

import pytest

from .support import ICP_YAML_PATH, ROOT, icp, icp_any, text
from .test_mailbox import USER_A, principal_of
from .toolchain import call_canister_api

WEBMAIL = "webmail-wasm"
BACKEND = "rdmx6-jaaaa-aaaaa-aaadq-cai"  # any canister's id
OTHER_BACKEND = "ryjl3-tyaaa-aaaaa-aaaba-cai"
E2E_BRAND = ROOT / "webmail" / "e2e" / "brand"
BRANDS = [None, E2E_BRAND]  # None: the default look
CONTROLLERS_ONLY = "controllers only"


def ask(method: str, argument: str = "()", identity: Optional[str] = None) -> str:
    return call_canister_api(
        icp_yaml_path=ICP_YAML_PATH,
        canister_name=WEBMAIL,
        canister_method=method,
        canister_argument=argument,
        network="local",
        identity=identity,
    )


def node(script: str, *args: str) -> None:
    done = subprocess.run(
        ["node", str(ROOT / script), *args], capture_output=True, text=True, check=False
    )
    assert done.returncode == 0, done.stdout + done.stderr


def look(files: str = "", **changed: str) -> str:
    """A small look, as Candid text"""
    fields = {
        "name": '"Example"',
        "label": '"Mail"',
        "tagline": '""',
        "dark": "false",
        "roles": "vec {}",
        "families": "vec {}",
        "fonts": "vec {}",
        "logo": "null",
        "background": "null",
        "icons": "vec {}",
        "apple_touch": "null",
        "files": f"vec {{ {files} }}",
        **changed,
    }
    return f"record {{ {'; '.join(f'{k} = {v}' for k, v in fields.items())} }}"


def file(name: str, content: str = "x") -> str:
    return f'record {{ name = "{name}"; content = blob "{content}" }}'


def settings(**changed: str) -> str:
    fields = {
        "backend": f'principal "{BACKEND}"',
        "network": '"local"',
        "domains": "vec {}",
        "look": f"opt {look()}",
        "website": "null",
        **changed,
    }
    return f"(record {{ {'; '.join(f'{k} = {v}' for k, v in fields.items())} }})"


def install(identity: str, argument: Path, ok: bool = True) -> str:
    return (icp if ok else icp_any)(
        *("deploy", WEBMAIL, "--mode", "reinstall", "--yes"),
        *("--args-file", str(argument)),
        identity=identity,
    )


@pytest.fixture
def argument(tmp_path: Path) -> Path:
    return tmp_path / "settings.did"


@pytest.fixture
def fresh(network: str, identity: str, argument: Path) -> None:
    argument.write_text(settings())
    install(identity, argument)


def canister_id(identity: str) -> str:
    return icp("canister", "status", WEBMAIL, "--id-only", identity=identity).strip()


Answer = Tuple[int, Dict[str, str], bytes]


class Browser:
    """Asks the local network's gateway, which refuses an answer whose
    certificate is wrong"""

    def __init__(self, identity: str) -> None:
        status = subprocess.run(
            ["icp", "network", "status", "--json", "--environment", "local"],
            cwd=ROOT,
            capture_output=True,
            text=True,
            check=True,
        ).stdout
        gateway = json.loads(status)["gateway_url"]
        self.port = int(gateway.rstrip("/").rsplit(":", 1)[1])
        self.host = f"{canister_id(identity)}.localhost:{self.port}"

    def get(self, path: str) -> Answer:
        request = urllib.request.Request(
            f"http://127.0.0.1:{self.port}{path}", headers={"Host": self.host}
        )
        try:
            with urllib.request.urlopen(request, timeout=60) as answer:
                status, headers, body = answer.status, answer.headers, answer.read()
        except urllib.error.HTTPError as error:
            status, headers, body = error.code, error.headers, error.read()
        return status, {k.lower(): v for k, v in headers.items()}, body

    def page(self, path: str) -> str:
        status, _, body = self.get(path)
        assert status == 200, (path, status, body[:300])
        return body.decode()


def without_versions(content: str) -> str:
    """Without the hashes that let a browser keep a look's file"""
    return re.sub(r"\?v=[0-9a-f]{16}\b", "", content)


def test__the_same_wasm_is_each_deployments_webmail(
    network: str, identity: str, argument: Path, tmp_path: Path
) -> None:
    # As brand.mjs makes it for the asset canister, from the same options
    dist = tmp_path / "dist"
    dist.mkdir()
    (dist / "index.html").write_text('<link href="/settings.json">')
    pages = []
    for number, brand in enumerate(BRANDS):
        backend = (BACKEND, OTHER_BACKEND)[number]
        options = ["--backend", backend]
        options += ["--brand", str(brand)] if brand else []
        domains = ["mail.example.com", f"mail{number}.example.org"]
        hosts = [x for domain in domains for x in ("--custom-domain", domain)]
        node(
            *("webmail/brand/brand.mjs", "--canister-settings", str(argument)),
            *(*options, *hosts, "--network", "ic"),
        )
        install(identity, argument)
        browser = Browser(identity)
        origin = f"https://{canister_id(identity)}.icp0.io"
        out = tmp_path / f"out{number}"
        node(
            *("webmail/brand/brand.mjs", "--dist", str(dist), "--out", str(out)),
            *(*options, *hosts, "--origin", origin),
        )

        served = json.loads(without_versions(browser.page("/settings.json")))
        assert served == json.loads((out / "settings.json").read_text())
        assert served["derivationOrigin"] == origin
        style = browser.page("/brand.css")
        assert without_versions(style) == (out / "brand.css").read_text()
        for name in (
            "ic-smtp-canister-id",
            "ic-domains",
            "ii-alternative-origins",
        ):
            wanted = (out / ".well-known" / name).read_text()
            assert browser.page(f"/.well-known/{name}") == wanted
        files = [p for p in (out / "brand").rglob("*") if p.is_file()]
        files += [
            p for p in (out / "favicon.ico", out / "apple-touch-icon.png") if p.exists()
        ]
        assert files
        for path in files:
            status, headers, body = browser.get(f"/{path.relative_to(out)}")
            assert status == 200 and body == path.read_bytes(), path
            assert headers["x-content-type-options"] == "nosniff"
            assert "sandbox" in headers["content-security-policy"]
        # The addresses with a hash, as the settings and the style sheet have them
        hashed = re.findall(
            r"/brand/[^\"]+\?v=[0-9a-f]{16}", style + browser.page("/settings.json")
        )
        assert hashed
        for address in hashed:
            status, headers, _ = browser.get(address)
            assert status == 200 and "max-age=604800" in headers["cache-control"]
        pages.append(browser.page("/"))
        assert 'version = "' in ask("info") and text(ask("info"), "network") == "ic"
        assert backend in ask("info")
    assert pages[0] == pages[1]


def test__it_answers_as_a_website(fresh: None, identity: str) -> None:
    browser = Browser(identity)
    status, headers, body = browser.get("/")
    assert status == 200 and body == browser.get("/index.html")[2]
    assert headers["cache-control"] == "no-cache"
    assert "script-src 'self'" in headers["content-security-policy"]
    script = re.search(rb'src="(/assets/[^"]+\.js)"', body)
    assert script, body
    status, headers, _ = browser.get(script.group(1).decode())
    assert status == 200 and "immutable" in headers["cache-control"]
    assert headers["content-type"].startswith("text/javascript")
    for path in (
        *("/nothing-here", "/assets/nothing.js", "/brand/none.svg", "/favicon.ico"),
        # Without domains and without an icon, there are none
        *("/.well-known/ic-domains", "/.well-known/ii-alternative-origins"),
        "/.ic-assets.json5",
    ):
        assert browser.get(path)[0] == 404, path
    assert browser.page("/.well-known/ic-smtp-canister-id") == BACKEND
    assert json.loads(browser.page("/settings.json"))["derivationOrigin"] is None


def test__only_a_controller_changes_a_setting(fresh: None, identity: str) -> None:
    principal_of(USER_A)
    domains = '(vec { "mail.example.com" })'
    for method, value in (
        ("set_domains", domains),
        ("set_look", f"({look()})"),
    ):
        assert CONTROLLERS_ONLY in ask(method, value, USER_A), method
    assert "domains = vec {}" in ask("info", "()", USER_A)
    assert ask("set_domains", domains, identity) == "()"
    assert '"mail.example.com"' in ask("info", "()", USER_A)


def test__an_upgrade_keeps_what_was_set(fresh: None, identity: str) -> None:
    assert ask("set_domains", '(vec { "mail.example.com" })', identity) == "()"
    logo = 'opt record { light = "a.svg"; dark = "a.svg"; alt = "\\"A\\" & \\\\ é" }'
    changed = look(file("a.svg", "<svg/>"), name='"Changed"', logo=logo, dark="true")
    assert ask("set_look", f"({changed})", identity) == "()"
    paths = ["/", "/settings.json", "/brand.css", "/brand/a.svg"]
    paths += ["/.well-known/ic-domains", "/.well-known/ii-alternative-origins"]
    browser = Browser(identity)
    before = [browser.page(path) for path in paths]
    brand = json.loads(before[1])["brand"]
    assert brand["name"] == "Changed" and brand["logo"]["alt"] == '"A" & \\ é'
    assert before[4] == "mail.example.com\n"
    icp(
        *("canister", "install", WEBMAIL, "--mode", "upgrade", "--yes"),
        *("--wasm", str(ROOT / "build" / "webmail.wasm")),
        identity=identity,
    )
    assert [browser.page(path) for path in paths] == before
    assert BACKEND in ask("info")
    # And what is left out next is gone
    assert ask("set_domains", "(vec {})", identity) == "()"
    assert ask("set_look", f"({look()})", identity) == "()"
    for path in paths[3:]:
        assert browser.get(path)[0] == 404, path


ROLE = 'vec {{ record {{ name = "surface"; light = "{0}"; dark = "#000" }} }}'
FAMILY = 'vec {{ record {{ name = "body"; fonts = "{0}" }} }}'
FONT = (
    'vec {{ record {{ family = "{0}"; file = "{1}"; weight = "{2}"; style = "{3}" }} }}'
)
ICON = 'vec {{ record {{ file = "{0}"; sizes = "{1}" }} }}'
A_FONT = file("a.woff2")
A_PICTURE = file("a.svg")

# What the canister says, and the look it refuses
WRONG_LOOKS: Dict[str, Tuple[str, Dict[str, str]]] = {
    "loads a picture": ("role surface", {"roles": ROLE.format("url(//example.com/x)")}),
    "a function it does not know": ("role surface", {"roles": ROLE.format("var(--x)")}),
    "ends the rule": ("role surface", {"roles": ROLE.format("red; } body { x: y")}),
    "a comment": ("role surface", {"roles": ROLE.format("red /* x")}),
    "an open bracket": ("role surface", {"roles": ROLE.format("rgb(0 0 0")}),
    "a closing bracket": ("role surface", {"roles": ROLE.format("red) (")}),
    "no value": ("role surface", {"roles": ROLE.format("")}),
    "an unknown role": (
        "unknown role x",
        {"roles": 'vec { record { name = "x"; light = "red"; dark = "red" } }'},
    ),
    "an open quote": ("fonts of body", {"families": FAMILY.format('\\"Inter')}),
    "a font that ends the rule": (
        "fonts of body",
        {"families": FAMILY.format('\\"a;}\\"')},
    ),
    "a font that is a function": (
        "fonts of body",
        {"families": FAMILY.format("url(x)")},
    ),
    "an empty font": ("fonts of body", {"families": FAMILY.format("Inter,,x")}),
    "a font's family": (
        "font family name",
        {"files": A_FONT, "fonts": FONT.format("a}", "a.woff2", "", "")},
    ),
    "a font's weight": (
        "font weight",
        {"files": A_FONT, "fonts": FONT.format("A", "a.woff2", "4;0", "")},
    ),
    "a font's style": (
        "font style",
        {"files": A_FONT, "fonts": FONT.format("A", "a.woff2", "", "x")},
    ),
    "a font that is missing": (
        "a.woff2 is missing",
        {"fonts": FONT.format("A", "a.woff2", "", "")},
    ),
    "a font that is a picture": (
        "wrong type",
        {"files": A_PICTURE, "fonts": FONT.format("A", "a.svg", "", "")},
    ),
    "an icon's sizes": (
        "icon sizes",
        {"files": A_PICTURE, "icons": ICON.format("a.svg", "16x16 x")},
    ),
    "a script": ("must be a picture", {"files": file("a.js")}),
    "a page": ("must be a picture", {"files": file("a.html")}),
    "a file outside": ("must be a picture", {"files": file("../a.svg")}),
    "a hidden file": ("must be a picture", {"files": file("a/.b.svg")}),
    "two files with one name": (
        "given twice",
        {"files": f"{A_PICTURE}; {A_PICTURE}"},
    ),
    "a control character": ("control character", {"name": '"a\\u{7}"'}),
    "no name": ("needs a name", {"name": '""'}),
}


def test__a_wrong_look_changes_nothing(fresh: None, identity: str) -> None:
    browser = Browser(identity)
    paths = ("/", "/settings.json", "/brand.css")
    before = [browser.page(path) for path in paths]
    for what, wrong in WRONG_LOOKS.items():
        output = ask("set_look", f"({look(**wrong[1])})", identity)
        assert wrong[0] in output, (what, output)
    assert [browser.page(path) for path in paths] == before


def test__a_right_look_with_every_kind_of_value(fresh: None, identity: str) -> None:
    changed = look(
        f"{A_FONT}; {A_PICTURE}; {file('OFL.txt')}",
        roles=ROLE.format("color-mix(in srgb, #fff 50%, rgb(0 0 0 / 20%))"),
        families=FAMILY.format("\\\"Source Sans 3\\\", 'A b', Zürich Sans, sans-serif"),
        fonts=FONT.format("Source Sans 3", "a.woff2", "400 700", "italic"),
        icons=ICON.format("a.svg", "16x16 32x32"),
    )
    assert ask("set_look", f"({changed})", identity) == "()"
    style = Browser(identity).page("/brand.css")
    assert "--surface: color-mix(in srgb, #fff 50%, rgb(0 0 0 / 20%));" in style
    assert "--font-body: \"Source Sans 3\", 'A b', Zürich Sans, sans-serif;" in style
    assert "font-weight: 400 700;\n  font-style: italic;" in style


@pytest.mark.parametrize(
    "why, domains",
    [
        ("give a lower-case host", ["Mail.example.com"]),
        ("give a lower-case host", ["localhost"]),
        ("give a lower-case host", ["192.0.2.1"]),
        ("give a lower-case host", ["https://mail.example.com"]),
        ("give a lower-case host", ["mail.-example.com"]),
        ("canister address", ["aaaaa-aa.icp0.io"]),
        ("given twice", ["mail.example.com", "mail.example.com"]),
        ("at most 10 domains", [f"mail{n}.example.com" for n in range(11)]),
    ],
)
def test__a_wrong_domain_changes_nothing(
    identity: str, why: str, domains: list[str]
) -> None:
    before = ask("info")
    listed = "; ".join(f'"{domain}"' for domain in domains)
    assert why in ask("set_domains", f"(vec {{ {listed} }})", identity)
    assert ask("info") == before


@pytest.mark.parametrize(
    "why, changed",
    [
        ("network x", {"network": '"x"'}),
        ("mail backend's canister id", {"backend": 'principal "2vxsx-fae"'}),
        ("a look or a website", {"look": "null"}),
        ("a look or a website", {"website": 'opt "https://www.example.com"'}),
        (
            "needs the domain",
            {"look": "null", "website": 'opt "https://www.example.com"'},
        ),
        *(
            (
                "give one like https://www.example.com",
                {
                    "look": "null",
                    "website": f'opt "{website}"',
                    "domains": 'vec { "example.com" }',
                },
            )
            for website in (
                "http://www.example.com",
                "https://www.example.com/",
                "https://www.example.com:8443",
                "https://x@www.example.com",
                'https://www.example.com\\"',
            )
        ),
        (
            "browsers would loop",
            {
                "look": "null",
                "website": 'opt "https://example.com"',
                "domains": 'vec { "example.com" }',
            },
        ),
    ],
)
def test__an_installation_with_a_wrong_setting_fails(
    identity: str, argument: Path, why: str, changed: Dict[str, str]
) -> None:
    argument.write_text(settings(**changed))
    assert why in install(identity, argument, ok=False)


def test__a_bare_domain_sends_browsers_on(
    network: str, identity: str, argument: Path, tmp_path: Path
) -> None:
    argument.write_text(
        settings(
            look="null",
            website='opt "https://www.example.com"',
            domains='vec { "example.com" }',
        )
    )
    install(identity, argument)
    # As domain.mjs makes it for the asset canister
    out = tmp_path / "domain"
    node(
        *("domain/domain.mjs", "--out", str(out)),
        *("--backend", BACKEND, "--domain", "example.com"),
    )
    browser = Browser(identity)
    for name in ("ic-smtp-canister-id", "ic-domains"):
        wanted = (out / ".well-known" / name).read_text()
        assert browser.page(f"/.well-known/{name}") == wanted
    assert browser.page("/redirect.js") == (out / "redirect.js").read_text()
    page = (out / "index.html").read_text()
    # Nothing of the webmail is there
    for path in ("/", "/index.html", "/a/page?x=1", "/settings.json"):
        assert browser.page(path) == page, path
    _, headers, _ = browser.get("/a/page")
    assert "default-src 'none'; script-src 'self'" in headers["content-security-policy"]
    assert "website = opt" in ask("info")
    # It stays what it is
    assert "a look or a website" in ask("set_look", f"({look()})", identity)
