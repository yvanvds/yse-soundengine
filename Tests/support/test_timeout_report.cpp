// The case a timed-out ctest entry is made to report (issue #1327).
//
// Run only by the yse_tests_timeout_report entry (see
// support/timeout_report_check.cmake): it is skip()-decorated, so every other
// invocation passes over it, and that entry selects it with --no-skip under a
// ctest TIMEOUT far shorter than the wait below. It stands for a case that is
// still running when its entry's budget runs out, and the entry checks that the
// log then names it, rather than ending wherever stdout's last full buffer did.
//
// The wait is bounded and ends in a failure, so a run that is not stopped by the
// timeout signal fails loudly instead of hanging.

#include <doctest/doctest.h>

#include <chrono>
#include <thread>

TEST_SUITE("timeoutreport") {

  TEST_CASE("timeoutreport: still running when ctest's timeout signal arrives (#1327)" *
            doctest::skip()) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(120);
    while (std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    FAIL("not stopped by a ctest timeout within 120 s; this case only runs under "
         "yse_tests_timeout_report, with a TIMEOUT of a few seconds");
  }

} // TEST_SUITE("timeoutreport")
