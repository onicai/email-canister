// The one-time link that makes its first user an admin. The settings that
// come with an installation are tested on a replica
// (test/canister/test_setup.py), as this run has one installation only.

#include <cstdint>
#include <string>

#include "allowlist.h"
#include "api.h"
#include "db.h"
#include "ic_api.h"
#include "sha256.h"
#include "support.h"

using namespace native;

namespace {

const std::string k_code = "0123456789abcdef0123456789abcdef";
const std::string k_refused = "this link does not work";

// A link with the code that works until so many seconds from now
void set_link(const std::string &test, int64_t seconds,
              const std::string &code = k_code) {
  const std::string hash =
      sha256_hex(reinterpret_cast<const uint8_t *>(code.data()), code.size());
  check(test,
        store::set_claim(hash, static_cast<int64_t>(IC_API::time()) +
                                   seconds * 1'000'000'000),
        "the link was not stored");
}

} // namespace

void test_setup() {
  const std::string link = "(\"" + k_code + "\")";
  const std::string role = "(principal \"" + USER_B + "\")";
  TRAPS("an installation without a link has none", claim_admin, link, USER_B,
        k_refused);
  set_link("a link with an empty code", 3600, "");
  TRAPS("a link with an empty code", claim_admin, "(\"\")", USER_B, k_refused);

  set_link("a link past its time", 0);
  TRAPS("a link past its time", claim_admin, link, USER_B, k_refused);

  set_link("a link", 3600);
  TRAPS("a wrong code", claim_admin, "(\"" + k_code + "0\")", USER_B,
        k_refused);
  TRAPS("nobody signed in", claim_admin, link, ANONYMOUS,
        "the anonymous principal cannot be an admin");
  {
    const std::string test = "the link works once";
    expect(test, CALL(test, mail_me, "()", USER_B), "is_admin = false");
    CALL(test, claim_admin, link, USER_B);
    expect(test, CALL(test, mail_me, "()", USER_B), "is_admin = true");
    TRAPS(test, claim_admin, link, USER_A, k_refused);
    TRAPS(test, claim_admin, link, USER_B, k_refused);
    expect(test, CALL(test, mail_me, "()", USER_A), "is_admin = false");
  }
  {
    // Used by who has the role already, it ends all the same
    const std::string test = "the link of an admin";
    set_link(test, 3600);
    CALL(test, claim_admin, link, USER_B);
    TRAPS(test, claim_admin, link, USER_A, k_refused);
    CALL(test, admin_remove_admin, role, CONTROLLER);
    expect(test, CALL(test, mail_me, "()", USER_B), "is_admin = false");
  }
}
