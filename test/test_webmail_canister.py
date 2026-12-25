"""The webmail wasm's own copy of the look's defaults. Needs no replica.

$ pytest test/test_webmail_canister.py
"""

import json
import re
from pathlib import Path

ROOT = Path(__file__).parent.parent


def test__the_canister_has_the_default_roles_and_families() -> None:
    """Those of default.json, in its order"""
    defaults = json.loads((ROOT / "webmail/brand/default.json").read_text())
    source = (ROOT / "webmail-canister/settings.cpp").read_text()
    roles = re.search(r"> k_roles = \{(.*?)\n\};", source, re.S)
    families = re.search(r"> k_families = \{(.*?)\n\};", source, re.S)
    assert roles and families
    both = {
        name: value if isinstance(value, dict) else {"light": value, "dark": value}
        for name, value in defaults["roles"].items()
    }
    assert [
        (name, {"light": light, "dark": dark})
        for name, light, dark in re.findall(
            r'\{"([^"]*)",\s*"([^"]*)",\s*"([^"]*)"\}', roles.group(1)
        )
    ] == list(both.items())
    found = re.findall(
        r'\{"([^"]*)",\s*(?:R"\((.*?)\)"|"([^"]*)")\}', families.group(1)
    )
    assert [(name, raw or plain) for name, raw, plain in found] == list(
        defaults["families"].items()
    )
