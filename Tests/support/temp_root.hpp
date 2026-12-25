// The one place a test may put scratch files outside its working directory: a
// folder in the system temp directory that belongs to this process alone
// (issue #1505).
//
// Cases name their scratch files and folders with fixed names and delete them
// before and after use. Straight under the system temp directory, two test
// processes running the same case (two worktrees, or a direct run beside
// ctest) deleted each other's files. Under tempRoot() the names stay fixed and
// can't meet. The temp_root_check.cmake ctest entry fails for a test that asks
// for the system temp directory itself.
//
// The runner calls removeTempRoot() once the engine is closed. That also takes
// what a case left behind, including a file Windows would not delete while it
// was still open. A process that is killed leaves its folder; the next one
// never adopts it, because creating the folder has to succeed.

#ifndef YSE_TESTS_SUPPORT_TEMP_ROOT_HPP
#define YSE_TESTS_SUPPORT_TEMP_ROOT_HPP

#include <filesystem>
#include <iostream>
#include <string>
#include <system_error>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

namespace TestHelpers {

  // Creates a folder in `base` that did not exist before, and returns it.
  // create_directory() returns false for a folder that is already there, so
  // two processes can't both get one, not even with the same id (a leftover of
  // an earlier process, or a container sharing the temp directory).
  inline std::filesystem::path createProcessFolder(const std::filesystem::path& base) {
#if defined(_WIN32)
    const int pid = _getpid();
#else
    const int pid = static_cast<int>(getpid());
#endif
    for (int i = 0;; ++i) {
      std::filesystem::path folder =
          base / ("yse_tests_" + std::to_string(pid) + "_" + std::to_string(i));
      if (std::filesystem::create_directory(folder)) return folder;
    }
  }

  // Where tempRoot() put its folder; empty while nothing has asked for one.
  inline std::filesystem::path& tempRootSlot() {
    static std::filesystem::path slot;
    return slot;
  }

  // This process's scratch folder, created on first use.
  inline const std::filesystem::path& tempRoot() {
    static const std::filesystem::path& root =
        (tempRootSlot() = createProcessFolder(std::filesystem::temp_directory_path()));
    return root;
  }

  // For the runner, after the last case and with the engine closed.
  inline void removeTempRoot() {
    if (tempRootSlot().empty()) return;
    std::error_code ec;
    std::filesystem::remove_all(tempRootSlot(), ec);
    if (ec) {
      std::cerr << "yse_tests: could not remove " << tempRootSlot().string() << ": " << ec.message()
                << "\n";
    }
  }

} // namespace TestHelpers

#endif // YSE_TESTS_SUPPORT_TEMP_ROOT_HPP
