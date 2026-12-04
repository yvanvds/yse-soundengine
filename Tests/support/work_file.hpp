// A file name for a test that writes through a patcher with no host path
// resolver installed (issue #1315).
//
// Such a write is confined to the working directory: an absolute path, the
// system temp directory included, is refused. So the name is relative, and
// lands in the working directory (build-X/bin/ under ctest), where the test's
// own reads find it too. It is a bare name rather than one in a sub-folder, so
// a test whose point is the name itself (a name that is only a number) keeps
// it. The file is deleted first, so a leftover from an earlier run cannot make
// a test pass for the wrong reason.

#ifndef YSE_TESTS_SUPPORT_WORK_FILE_HPP
#define YSE_TESTS_SUPPORT_WORK_FILE_HPP

#include <filesystem>
#include <string>
#include <system_error>

namespace TestHelpers {

  inline std::string WorkFile(const char* name) {
    std::error_code ec;
    std::filesystem::remove(name, ec);
    return name;
  }

} // namespace TestHelpers

#endif // YSE_TESTS_SUPPORT_WORK_FILE_HPP
