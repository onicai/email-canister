"""Checks that the tests list every method of src/email-canister.did: ADMIN_CALLS
and MAILBOX_CALLS in test/canister/test_mailbox.py, and the service of
test/email-canister-test.did. CI finds a missing one in the replica and
wasm-export tests; this finds it in a second, before a push (.githooks/pre-push).

Also checks that each type and method of src/email-canister.did is the same in
test/email-canister-test.did: the upgrade test has icp compare a past release's
interface with the test build's, which then stands for the release's.

$ python tools/check_method_lists.py
"""

import ast
import re
import sys
from pathlib import Path
from typing import Dict, Set

ROOT = Path(__file__).resolve().parent.parent
DID = ROOT / "src" / "email-canister.did"
TEST_DID = ROOT / "test" / "email-canister-test.did"
TEST_MAILBOX = ROOT / "test" / "canister" / "test_mailbox.py"
# The mail_ methods that take no mailbox, which MAILBOX_CALLS leaves out
NO_MAILBOX_METHODS = {
    "mail_me",
    "mail_background",
    "mail_background_set",
    "mail_theme",
    "mail_theme_set",
    "mail_swipes",
    "mail_swipes_set",
    "mail_openchat_set",
    "mail_agents",
    "mail_agent_rename",
    "mail_agent_add_mailbox",
    "mail_agent_remove_mailbox",
    "mail_agent_remove",
}


def did_methods(did: Path) -> Set[str]:
    """The method names of the .did's service, as test_wasm_exports.py reads them"""
    service = did.read_text().split("service :", 1)[1]
    return set(re.findall(r'^\s*"?([A-Za-z_][A-Za-z0-9_]*)"?\s*:\s*\(', service, re.M))


def did_interface(did: Path) -> Dict[str, str]:
    """Each type and method of the .did, without comments and line breaks"""
    text = re.sub(r"//.*", "", did.read_text())
    types, service = text.split("service :", 1)
    found = re.findall(r"^(type \w+) =(.*?);\s*(?=^type |\Z)", types, re.M | re.S)
    found += re.findall(r'^\s*"(\w+)"\s*:(.*?);\s*(?=^\s*"|^\})', service, re.M | re.S)
    return {name: " ".join(body.split()) for name, body in found}


def differences(want: Dict[str, str], have: Dict[str, str]) -> int:
    """Prints each type and method of the .did that the test build's .did has
    otherwise or lacks; returns their count"""
    differing = [name for name in want if have.get(name) != want[name]]
    for name in differing:
        print(
            f"{TEST_DID.relative_to(ROOT)} has another {name} than "
            f"{DID.relative_to(ROOT)}, or none"
        )
    return len(differing)


def dict_keys(source: Path, name: str) -> Set[str]:
    """The keys of the dict literal assigned to name at the top of source"""
    for node in ast.parse(source.read_text()).body:
        if (
            isinstance(node, ast.Assign)
            and isinstance(node.value, ast.Dict)
            and any(isinstance(t, ast.Name) and t.id == name for t in node.targets)
        ):
            return {
                key.value
                for key in node.value.keys
                if isinstance(key, ast.Constant) and isinstance(key.value, str)
            }
    raise SystemExit(f"{source}: no dict {name}")


def mismatches(what: str, want: Set[str], have: Set[str], extras: bool = True) -> int:
    """Prints each method of the .did that a list lacks and, with extras, each it
    has that the .did lacks; returns their count"""
    did = DID.relative_to(ROOT)
    for method in sorted(want - have):
        print(f"{what} lacks {method}, a method of {did}")
    if not extras:
        return len(want - have)
    for method in sorted(have - want):
        print(f"{what} has {method}, which {did} lacks")
    return len(want ^ have)


def main() -> int:
    """1 when a list and the .did differ"""
    methods = did_methods(DID)
    found = (
        mismatches(
            "ADMIN_CALLS",
            {m for m in methods if m.startswith("admin_")},
            dict_keys(TEST_MAILBOX, "ADMIN_CALLS"),
        )
        + mismatches(
            "MAILBOX_CALLS",
            {m for m in methods if m.startswith("mail_")} - NO_MAILBOX_METHODS,
            dict_keys(TEST_MAILBOX, "MAILBOX_CALLS"),
        )
        # The test build adds its dev_ methods to the .did's
        + mismatches(
            str(TEST_DID.relative_to(ROOT)), methods, did_methods(TEST_DID), False
        )
        + differences(did_interface(DID), did_interface(TEST_DID))
    )
    return 1 if found else 0


if __name__ == "__main__":
    sys.exit(main())
