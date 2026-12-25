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
from functools import partial
from pathlib import Path
from typing import Dict, List, Tuple

import pytest

from .support import ROOT, call, canister_id, icp, icp_any, text
from .test_mailbox import USER_A, principal_of

WEBMAIL = "webmail-wasm"
BACKEND = "rdmx6-jaaaa-aaaaa-aaadq-cai"  # any canister's id
OTHER_BACKEND = "ryjl3-tyaaa-aaaaa-aaaba-cai"
E2E_BRAND = ROOT / "webmail" / "e2e" / "brand"
BRANDS = [None, E2E_BRAND]  # None: the default look
NO_WEBSITE = "give one like https://www.example.com"
CONTROLLERS_ONLY = "controllers only"


ask = partial(call, canister=WEBMAIL)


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
        "mail_domain": "null",
        "shows": f"variant {{ webmail = {look()} }}",
        **changed,
    }
    return f"(record {{ {'; '.join(f'{k} = {v}' for k, v in fields.items())} }})"


def website(address: str) -> str:
    return f'variant {{ website = "{address}" }}'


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


Answer = Tuple[int, Dict[str, str], bytes]


def local_network() -> Dict[str, str]:
    done = subprocess.run(
        ["icp", "network", "status", "--json", "--environment", "local"],
        cwd=ROOT,
        capture_output=True,
        text=True,
        check=True,
    )
    status: Dict[str, str] = json.loads(done.stdout)
    return status


class Browser:
    """Asks the local network's gateway, which refuses an answer whose
    certificate is wrong"""

    def __init__(self, identity: str) -> None:
        gateway = local_network()["gateway_url"]
        self.port = int(gateway.rstrip("/").rsplit(":", 1)[1])
        self.host = f"{canister_id(WEBMAIL, identity)}.localhost:{self.port}"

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
            *("--mail-domain", "example.com"),
        )
        install(identity, argument)
        # The one under the mail domain gives no sign-in by itself
        assert ask("set_sign_in", '("mail.example.com", true)', identity) == "()"
        browser = Browser(identity)
        origin = f"https://{canister_id(WEBMAIL, identity)}.icp0.io"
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
        assert 'mail_domain = opt "example.com"' in ask("info")
    assert pages[0] == pages[1]


def test__brand_mjs_writes_a_number_and_a_new_folder(tmp_path: Path) -> None:
    font = {"family": "A", "file": "a.woff2", "weight": 400}
    (tmp_path / "a.woff2").write_bytes(b"x")
    (tmp_path / "brand.json").write_text(json.dumps({"name": "A", "fonts": [font]}))
    out = tmp_path / "new" / "look.did"
    node(
        *("webmail/brand/brand.mjs", "--canister-look", str(out)),
        *("--brand", str(tmp_path)),
    )
    assert 'weight = "400"' in out.read_text()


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
        status, headers, _ = browser.get(path)
        assert status == 404, path
        assert headers["x-content-type-options"] == "nosniff"
        assert "script-src 'self'" in headers["content-security-policy"]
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


def test__the_backend_changes_the_look_and_domains_under_its_own(
    network: str, identity: str, argument: Path
) -> None:
    # The local network's proxy canister makes the calls, as the backend
    proxy = local_network()["proxy_canister_principal"]

    def by_proxy(method: str, value: str) -> str:
        return icp_any(
            *("canister", "call", WEBMAIL, method, value, "--proxy", proxy),
            identity=identity,
        )

    def listed(*domains: str) -> str:
        return f"(vec {{ {'; '.join(json.dumps(d) for d in domains)} }})"

    mail_domain = 'opt "example.com"'
    new_look = look(name='"Changed"')
    changed = f"({new_look})"
    # Without a mail domain, or for another canister: refused
    for settings_of, why in (
        ({"backend": f'principal "{proxy}"'}, CONTROLLERS_ONLY),
        ({"mail_domain": mail_domain}, "controllers and the backend only"),
    ):
        argument.write_text(settings(**settings_of))
        install(identity, argument)
        before = ask("info")
        assert why in by_proxy("set_look", changed)
        for method in ("add_domain", "remove_domain"):
            assert why in by_proxy(method, '("mail.example.com")')
        assert why in by_proxy("set_sign_in", '("mail.example.com", true)')
        assert ask("info") == before

    argument.write_text(
        settings(backend=f'principal "{proxy}"', mail_domain=mail_domain)
    )
    install(identity, argument)
    browser = Browser(identity)
    by_proxy("set_look", changed)
    assert json.loads(browser.page("/settings.json"))["brand"]["name"] == "Changed"
    for domain in ("mail.example.com", "a.b.example.com"):
        by_proxy("add_domain", f'("{domain}")')
    kept = "mail.example.com\na.b.example.com\n"
    assert browser.page("/.well-known/ic-domains") == kept
    refused = "only change domains under example.com"
    for domain in (
        *("example.com", "mail.example.org", "mailexample.com"),
        "example.com.example.org",
    ):
        for method in ("add_domain", "remove_domain"):
            assert refused in by_proxy(method, f'("{domain}")'), domain
        assert refused in by_proxy("set_sign_in", f'("{domain}", true)'), domain
    assert "given twice" in by_proxy("add_domain", '("mail.example.com")')
    assert "does not have" in by_proxy("remove_domain", '("b.example.com")')
    assert CONTROLLERS_ONLY in by_proxy("set_domains", listed())
    # The same checks as for a controller
    wrong = look(roles=ROLE.format("url(//example.com/x)"))
    assert "role surface" in by_proxy("set_look", f"({wrong})")
    ten = listed("mail.example.com", *(f"mail{n}.example.com" for n in range(9)))
    assert ask("set_domains", ten, identity) == "()"
    assert "at most 10 domains" in by_proxy("add_domain", '("new.example.com")')
    # A controller may choose any, and the backend cannot remove that one
    both = listed("mail.example.com", "mail.example.org")
    assert ask("set_domains", both, identity) == "()"
    assert refused in by_proxy("remove_domain", '("mail.example.org")')
    by_proxy("remove_domain", '("mail.example.com")')
    by_proxy("add_domain", '("new.example.com")')
    kept = "mail.example.org\nnew.example.com\n"
    assert browser.page("/.well-known/ic-domains") == kept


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


ORIGINS = "/.well-known/ii-alternative-origins"


def test__people_sign_in_only_where_the_backend_says(
    network: str, identity: str, argument: Path
) -> None:
    def signs_in_at() -> List[str]:
        status, _, body = browser.get(ORIGINS)
        if status == 404:
            return []
        listed: List[str] = json.loads(body)["alternativeOrigins"]
        told = re.search(r"\bsign_in = vec \{(.*?)\}", ask("info"), re.S)
        assert told
        assert re.findall(r'"([^"]+)"', told[1]) == [each[8:] for each in listed]
        return [each.removeprefix("https://") for each in listed]

    def put(method: str, *domains: str) -> None:
        names = "; ".join(f'"{domain}"' for domain in domains)
        assert ask(method, f"(vec {{ {names} }})", identity) == "()"

    def sign_in(domain: str, allowed: bool = True) -> None:
        argument = f'("{domain}", {str(allowed).lower()})'
        assert ask("set_sign_in", argument, identity) == "()"

    mail, other, theirs = "mail.example.com", "b.example.com", "mail.example.org"
    argument.write_text(
        settings(
            mail_domain='opt "example.com"', domains=f'vec {{ "{mail}"; "{theirs}" }}'
        )
    )
    install(identity, argument)
    browser = Browser(identity)
    # It answers there, so that the name can be registered
    assert browser.page("/.well-known/ic-domains") == f"{mail}\n{theirs}\n"
    assert signs_in_at() == [theirs]
    # One that is not on the list is left out, also when it comes later
    sign_in(mail)
    sign_in(other)
    sign_in(theirs, False)
    assert signs_in_at() == [mail, theirs]
    put("set_domains", mail, theirs, other)
    assert signs_in_at() == [mail, theirs]
    # One that comes back begins anew
    put("set_domains", theirs)
    put("set_domains", mail, theirs)
    assert signs_in_at() == [theirs]
    sign_in(mail)
    sign_in(mail, False)
    assert signs_in_at() == [theirs]
    assert CONTROLLERS_ONLY in ask("set_sign_in", f'("{mail}", true)', USER_A)


def test__an_upgrade_of_a_stopped_canister_can_replace_the_domains(
    fresh: None, identity: str
) -> None:
    def upgrade(*args: str) -> None:
        icp("canister", "stop", WEBMAIL, identity=identity)
        icp(
            *("canister", "install", WEBMAIL, "--mode", "upgrade", "--yes"),
            *("--wasm", str(ROOT / "build" / "webmail.wasm"), *args),
            identity=identity,
        )
        icp("canister", "start", WEBMAIL, identity=identity)

    def with_list(*domains: str) -> List[str]:
        names = "; ".join(f'"{domain}"' for domain in domains)
        return ["--args", f"(record {{ replace_domains = opt vec {{ {names} }} }})"]

    browser = Browser(identity)
    both = '(vec { "mail.example.com"; "old.example.com" })'
    assert ask("set_domains", both, identity) == "()"
    upgrade(*with_list("mail.example.com"))
    assert browser.page("/.well-known/ic-domains") == "mail.example.com\n"
    # It stays so, and the first installation's settings change nothing
    upgrade()
    kept = look(name='"Kept"')
    assert ask("set_look", f"({kept})", identity) == "()"
    upgrade("--args", settings(domains='vec { "other.example.com" }'))
    assert browser.page("/.well-known/ic-domains") == "mail.example.com\n"
    assert json.loads(browser.page("/settings.json"))["brand"]["name"] == "Kept"
    upgrade(*with_list())
    assert browser.get("/.well-known/ic-domains")[0] == 404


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
    "an open quote": ("font family body", {"families": FAMILY.format('\\"Inter')}),
    "a font that ends the rule": (
        "font family body",
        {"families": FAMILY.format('\\"a;}\\"')},
    ),
    "a font that is a function": (
        "font family body",
        {"families": FAMILY.format("url(x)")},
    ),
    "an empty font": ("font family body", {"families": FAMILY.format("Inter,,x")}),
    "an empty first font": ("font family body", {"families": FAMILY.format(",x")}),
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
    fresh: None, identity: str, why: str, domains: list[str]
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
        ("give one like example.com", {"mail_domain": 'opt "example"'}),
        (
            "only controllers change a bare domain",
            {
                "shows": website("https://www.example.com"),
                "domains": 'vec { "example.com" }',
                "mail_domain": 'opt "example.com"',
            },
        ),
        ("needs the domain", {"shows": website("https://www.example.com")}),
        *(
            (why, {"shows": website(address), "domains": 'vec { "example.com" }'})
            for why, address in (
                (NO_WEBSITE, "http://www.example.com"),
                (NO_WEBSITE, "https://www.example.com/"),
                (NO_WEBSITE, "https://www.example.com:8443"),
                (NO_WEBSITE, "https://x@www.example.com"),
                (NO_WEBSITE, 'https://www.example.com\\"'),
                ("browsers would loop", "https://example.com"),
            )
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
            shows=website("https://www.example.com"),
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
    assert "a bare domain has no look" in ask("set_look", f"({look()})", identity)
