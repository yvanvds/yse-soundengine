// The per-process scratch folder every test's temp files go in (issue #1505).
// The temp_root_check.cmake ctest entry runs this suite in a temp directory of
// its own and checks that nothing is left there.

#include <doctest/doctest.h>

#include <filesystem>
#include <fstream>

#include "support/temp_root.hpp"

namespace fs = std::filesystem;

TEST_SUITE("temproot") {

  TEST_CASE("temproot: one folder per process, inside the system temp directory (#1505)") {
    const fs::path& root = TestHelpers::tempRoot();
    CHECK(fs::is_directory(root));
    CHECK(fs::equivalent(root.parent_path(), fs::temp_directory_path()));
    CHECK(&TestHelpers::tempRoot() == &root); // created once

    // Left behind on purpose: the runner removes it with the folder.
    std::ofstream(root / "left_behind_1505.txt") << "x";
    CHECK(fs::exists(root / "left_behind_1505.txt"));
  }

  TEST_CASE("temproot: a folder that already exists is never handed out again (#1505)") {
    // Same process id both times, which is the worst case for the name.
    const fs::path first = TestHelpers::createProcessFolder(TestHelpers::tempRoot());
    const fs::path second = TestHelpers::createProcessFolder(TestHelpers::tempRoot());
    CHECK(first != second);
    CHECK(fs::is_directory(first));
    CHECK(fs::is_directory(second));
  }

} // TEST_SUITE("temproot")
