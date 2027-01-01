// The canister's code as a native executable, on the toolchain's Mock IC:
// fast tests of the logic that needs no replica. Build and run it with
// `make test-native`. The groups share one canister, in this order.

#include "api.h"
#include "mock_ic.h"
#include "support.h"

int main() {
  MockIC mock_ic(true);
  native::setup(mock_ic, "test/email-canister-test.did");

  mock_ic.run_test("init", canister_init, "4449444c0000", "", false,
                   native::CONTROLLER);
  test_mime();
  test_readable();
  test_vfs();
  test_setup(); // before any mailbox: a new link works only until then
  test_admin(mock_ic);
  test_cycles(mock_ic);
  test_smtp(mock_ic);
  test_mailbox(mock_ic);
  test_outbox(mock_ic);
  test_export(mock_ic);
  test_folders(mock_ic);
  test_retention(mock_ic); // after test_folders, which registers ingest_clean
  test_background(mock_ic);
  test_theme(mock_ic);
  test_swipes(mock_ic);
  test_meetings(mock_ic);
  test_agents(mock_ic);
  test_drafts(mock_ic);
  test_agent_mail(mock_ic);
  test_agent_request(mock_ic);
  test_calendar(mock_ic);
  test_check(mock_ic); // last: it leaves every mailbox held

  return mock_ic.test_summary();
}
