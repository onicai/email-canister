"""Both builds link the one set of libraries in build-library/, and every file
that names the release names the version in version.txt.

$ pytest test/test_build_config.py
"""

import json
import re
import runpy
import tomllib
from pathlib import Path
from typing import Any

import pytest

# pylint: disable=missing-function-docstring

ROOT = Path(__file__).parent.parent


def libraries(name: str, table: str = "build-library") -> list[dict[str, Any]]:
    """The [[build-library]] tables of one toml file, or those named `table`"""
    tables: list[dict[str, Any]] = tomllib.loads((ROOT / name).read_text())[table]
    return tables


def test__test_build_uses_the_same_libraries() -> None:
    assert libraries("icpp.toml") == libraries("icpp-test.toml")


def test__the_manager_and_the_creator_have_the_mail_backends_sqlite() -> None:
    [sqlite] = [t for t in libraries("icpp.toml") if t["lib_name"] == "sqlite3"]
    assert libraries("icpp-manager.toml") == [sqlite]
    assert libraries("icpp-creator.toml") == [sqlite]


@pytest.mark.parametrize("name", ["manager", "creator"])
def test__a_test_build_only_adds_its_hook(name: str) -> None:
    build, test = (
        tomllib.loads((ROOT / f"icpp-{each}.toml").read_text())
        for each in (name, f"{name}-test")
    )
    hooks = [f"-D{name.upper()}_TEST_HOOKS"]
    assert test["build-wasm"].pop("cpp_compile_flags") == hooks
    assert build["build-wasm"].pop("cpp_compile_flags") == []
    for key in ("canister", "did_path"):
        assert test["build-wasm"].pop(key) != build["build-wasm"].pop(key)
    assert test == build
    dids = [ROOT / f"{name}/{name}.did", ROOT / f"test/{name}-test.did"]
    lines = [did.read_text().splitlines() for did in dids]
    assert [line for line in lines[1] if "dev_fail" not in line] == lines[0]


def test__the_vendored_libraries_are_built_without_lto() -> None:
    # A table without its own defaults gets icpp's built-in ones, with -flto,
    # and [build-wasm]'s wasm_flags reach every library
    wasm = tomllib.loads((ROOT / "icpp.toml").read_text())["build-wasm"]
    for table in libraries("icpp.toml"):
        defaults = table.get("c_compile_flags_defaults")
        assert defaults, f"{table['lib_name']} has no c_compile_flags_defaults"
        # A list item is shell text and can hold several flags
        flags = defaults + table.get("c_compile_flags", []) + wasm.get("wasm_flags", [])
        lto = [f for f in " ".join(flags).split() if f.startswith("-flto")]
        assert lto == [], f"{table['lib_name']}: {lto}"


def test__native_tests_build_sqlite_as_the_canister_does() -> None:
    [native] = [
        t
        for t in libraries("icpp-test.toml", "build-library-native")
        if t["lib_name"] == "sqlite3"
    ]
    # The canister's flags, and none of its own
    assert native.get("inherit_compile_flags") is True
    assert not native.get("c_compile_flags") and not native.get("cpp_compile_flags")


def relay_interface(did: str) -> dict[str, set[str]]:
    """relaySend's signature and the types it uses, without names, quotes,
    spaces or field order"""
    text = re.sub(r"//[^\n]*", "", (ROOT / did).read_text())
    found: dict[str, set[str]] = {}
    for name in ("RelayStatus", "RelayRequest", "RelayAttachment"):
        body = re.search(
            rf"type {name}\s*=\s*(\w+)\s*\{{(.*?)\}};\s*(?=type|service)", text, re.S
        )
        assert body, f"no {name} in {did}"
        found[name] = {body.group(1)} | {
            re.sub(r"\s+", "", field) for field in body.group(2).split(";")
        } - {""}
    signature = re.search(
        r'"?relaySend"?\s*:\s*\(([^)]*)\)\s*->\s*\(([^)]*)\)\s*(\w*)\s*[;}]', text
    )
    assert signature, f"no relaySend in {did}"
    argument, result = (re.sub(r"\s+|\w+:", "", signature.group(i)) for i in (1, 2))
    # The mode too (query, composite_query or none), so the two agree on it
    found["relaySend"] = {f"{argument}->{result} {signature.group(3)}"}
    return found


def test__the_relay_stub_matches_the_bridge() -> None:
    # The replica tests send through the stub; the bridge's own .did is built
    # from its Motoko (test/bridge/build.sh). The stub also plays a bridge that
    # knows the rest of the interface (docs/design.md).
    stub = relay_interface("test/relay_stub/relay_stub.did")
    bridge = relay_interface("test/bridge/bridge.did")
    bridge["RelayStatus"].add("later:record{reason:text}")
    bridge["RelayRequest"] |= {"domain:opttext", "people:optnat64"}
    assert stub == bridge


def test__no_vendored_code_is_compiled_into_the_canister() -> None:
    for name in ("icpp.toml", "icpp-test.toml"):
        paths = tomllib.loads((ROOT / name).read_text())["build-wasm"]["c_paths"]
        assert paths == [
            "src/ingest/html_reference.c",
            "src/ingest/mime_extract.c",
        ]


def test__the_html_names_are_the_generated_ones() -> None:
    generator = runpy.run_path(str(ROOT / "tools/gen_html_names.py"))
    names = (ROOT / generator["OUTPUT"]).read_text()
    assert names == generator["source"]()


def test__the_release_build_uses_the_toolchain_the_tests_use() -> None:
    # Only the ICPP_VERSION line is read: the file is not shown on a failure
    [docker] = [
        line.split("=", 1)[1].strip()
        for line in (ROOT / "docker/.env").read_text().splitlines()
        if line.startswith("ICPP_VERSION=")
    ]
    [tests] = [
        line.split("==", 1)[1].strip()
        for line in (ROOT / "requirements.txt").read_text().splitlines()
        if line.startswith("icpp-pro==")
    ]
    assert docker == tests, f"docker/.env has {docker}, requirements.txt {tests}"


def test__every_file_names_the_version_in_version_txt() -> None:
    version = (ROOT / "version.txt").read_text().strip()
    npm_version = version.replace("rc", "-rc")  # 0.2.0rc1 is 0.2.0-rc1 to npm
    webmail = json.loads((ROOT / "webmail/package.json").read_text())
    lock = json.loads((ROOT / "webmail/package-lock.json").read_text())
    assert webmail["version"] == npm_version
    assert lock["version"] == lock["packages"][""]["version"] == npm_version
    header = (ROOT / "src/api/version.h").read_text()
    assert re.findall(r'k_version = "(.*)";', header) == [version]
    explainer = (ROOT / "docs/how-it-works.html").read_text()
    assert set(re.findall(r"v(\d+\.\d+\.\d+(?:rc\d+)?)(?!\d)", explainer)) == {version}


def linked_code(config_name: str) -> str:
    """The code of ours in a canister, with its headers, without comments"""
    whole = tomllib.loads((ROOT / config_name).read_text())
    config = whole["build-wasm"]
    assert config["c_paths"] == []
    paths = [p for path in config["cpp_paths"] for p in ROOT.glob(path)]
    ours = [c for library in whole["build-library"] for c in library["c_paths"]]
    paths += [ROOT / c for c in ours if not c.startswith("vendor/")]
    folders = {ROOT / f for f in config["cpp_include_dirs"] if f != "vendor/sqlite3"}
    folders |= {p.parent for p in paths if p.suffix == ".cpp"}
    paths += [p for folder in folders for p in folder.glob("*.h")]
    sources = [
        p.read_text() for p in set(paths) if not p.name.startswith("._")  # macOS
    ]
    assert len(sources) > 8
    # Not the // of an address in a string
    code = "\n".join(re.sub(r"(?<!:)//[^\n]*", "", text) for text in sources)
    return re.sub(r"\s*::\s*", "::", code)


def calls_of(code: str) -> list[tuple[str, str]]:
    """Whom it calls, and which method, besides the IC itself"""
    calls = re.findall(
        r'IC_Call::\w+\(\s*CandidTypePrincipal{(\S+)},\s*"(\w+)"\)', code
    )
    assert len(calls) == len(re.findall(r"\bIC_Call\b", code))
    # Nor through the system API itself
    assert not re.search(r"ic0_|WASM_SYMBOL_IMPORTED|import_module|import_name", code)
    return sorted(calls)


def test__the_manager_makes_only_these_calls() -> None:
    # Whoever controls a deployment could also read, erase or replace it. The
    # manager's limit is that it has no such call: a new one goes in here too,
    # and in docs/manager.md. It finds a slip, not someone who hides a call.
    code = linked_code("icpp-manager.toml")
    assert set(re.findall(r"IC_Management::(\w+)", code)) == {
        "canister_status",
        "canister_info",
        "stop_canister",
        "start_canister",
        "upload_chunk",
        "clear_chunk_store",
        "install_chunked_code",
        "take_canister_snapshot",
        "list_canister_snapshots",
        "load_canister_snapshot",
        "delete_canister_snapshot",
        "update_settings",
    }
    # No other way to write it either, such as an alias
    named = re.findall(r"\bIC_Management\b(?!::)", code)
    assert named == []
    # It installs as an upgrade, and in one place for the first time, which the
    # IC refuses when there is a program. Never as a reinstall, which erases.
    kinds = re.findall(r"IC_InstallMode::Kind::(\w+)", code)
    assert sorted(kinds) == ["Install", "Upgrade"]
    # Where they are made, and used: upgrades, and what an earlier attempt at a
    # setup installed
    assert code.count("first_mode()") == 2
    assert code.count("upgrade_mode()") == 3
    assert len(re.findall(r"\bInstall\b", code)) == 1
    assert not re.search(r"\bReinstall\b", code)
    assert calls_of(code) == [
        ("canister", "claim_renew"),
        ("canister", "info"),
        ("canister", "upgrade_health"),
        ("job.canister", "upgrade_finish"),
    ]


def test__the_creator_makes_only_these_calls() -> None:
    # It makes canisters for the manager alone, and never controls one
    code = linked_code("icpp-creator.toml")
    assert re.findall(r"\bIC_Management\b\S*?(?=\()", code) == [
        "IC_Management::create_canister"
    ]
    assert re.findall(r"settings\.controllers = (.*);", code) == [
        "std::vector<std::string>{orders::manager()}"
    ]
    assert calls_of(code) == [
        ("orders::manager()", "new_link"),
        ("orders::manager()", "set_up"),
    ]


def test__only_the_store_opens_database_files() -> None:
    # A file has one connection, so that the canister knows every open file
    # and can close it before a purge or an export (docs/storage-per-mailbox.md)
    opener = re.compile(r"\bsqlite3_open|\battach\b|\bvacuum\s+into\b", re.IGNORECASE)
    # shims/ is compiled into the canister too
    sources = [
        p
        for folder in ("src", "shims", "manager", "creator")
        for p in (ROOT / folder).rglob("*")
        if p.suffix in (".c", ".cpp", ".h") and not p.name.startswith("._")  # macOS
    ]
    # Adjacent string literals are one string to the compiler
    found = [
        f"{p.relative_to(ROOT)}: {match.group(0)}"
        for p in sources
        if p.relative_to(ROOT) != Path("src/store/sql.cpp")
        for match in opener.finditer(re.sub(r'"\s*"', "", p.read_text()))
    ]
    assert found == []
