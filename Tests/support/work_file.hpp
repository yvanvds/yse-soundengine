// A file name, or a folder, for a test that writes through a patcher with no
// host path resolver installed (issues #1315, #1321).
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

  // A folder for a test that writes sound files through a patcher with no host
  // path resolver installed (issue #1321): ~sfrecord's open, ~buffer's and
  // ~polybuffer's write, ~polybuffer's writetofolder. The same confinement
  // applies, so it is a relative folder in the working directory. Emptied
  // first and removed on the way out.
  struct WorkFolder {
    std::filesystem::path path;
    explicit WorkFolder(const char* name) : path(name) {
      std::error_code ec;
      std::filesystem::remove_all(path, ec);
      std::filesystem::create_directories(path);
    }
    ~WorkFolder() {
      std::error_code ec;
      std::filesystem::remove_all(path, ec);
    }
    WorkFolder(const WorkFolder&) = delete;
    WorkFolder& operator=(const WorkFolder&) = delete;
    WorkFolder(WorkFolder&&) = delete;
    WorkFolder& operator=(WorkFolder&&) = delete;
    std::string operator/(const char* file) const {
      return (path / file).string();
    }
    std::string str() const {
      return path.string();
    }
  };

} // namespace TestHelpers

#endif // YSE_TESTS_SUPPORT_WORK_FILE_HPP
