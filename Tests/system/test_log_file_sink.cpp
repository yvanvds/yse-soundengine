// The log's file sink keeps to the session (issue #1413).
//
// The sink used to open YSElog.txt in the working directory from the logger's
// constructor: the first touch of the log created the file, a host that had
// installed a callback still got an empty file and an open handle, and
// System().close() never closed it, so the handle lived as long as the
// process. On Windows that open handle stops a host from deleting the folder
// it was launched from (a test's temp directory, say).
//
// Now the file opens on the first line bound for it, never while a handler is
// installed, closes in System().close(), and an empty path switches it off.
//
// Lives in the "lifecycle" suite, whose ctest process is isolated: the cases
// cycle the engine through initOffline()/close() and change the process's
// working directory for their duration. initOffline() needs no audio
// hardware, so they run on headless CI.

#include <doctest/doctest.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <vector>

#include "yse.hpp"
#include "yse_c/yse_log.h"
#include "support/temp_root.hpp"

namespace {

  namespace fs = std::filesystem;

  // Runs a case in a fresh, empty working directory and removes it after,
  // which is the host's view the issue reports: a launch folder or a test's
  // temp directory. Starts from a closed engine, so the file a previous case
  // or suite left open is closed first.
  class ScopedWorkingDir {
  public:
    explicit ScopedWorkingDir(const char* name)
      : previous(fs::current_path()), dir(TestHelpers::tempRoot() / name) {
      YSE::System().close();
      std::error_code ignored;
      fs::remove_all(dir, ignored);
      fs::create_directories(dir);
      fs::current_path(dir);
      logfile = YSE::Log().getLogfile();
      level = YSE::Log().getLevel();
      YSE::Log().setLogfile("YSElog.txt");
      YSE::Log().setLevel(YSE::EL_DEBUG);
    }
    ~ScopedWorkingDir() {
      YSE::System().close();
      YSE::Log().setHandler(nullptr);
      yse_log_set_callback(yse_log_get(), nullptr, nullptr);
      YSE::Log().setLevel(level);
      YSE::Log().setLogfile(logfile.c_str());
      fs::current_path(previous);
      std::error_code ignored;
      fs::remove_all(dir, ignored);
    }
    ScopedWorkingDir(const ScopedWorkingDir&) = delete;
    ScopedWorkingDir& operator=(const ScopedWorkingDir&) = delete;

    fs::path file(const char* name = "YSElog.txt") const {
      return dir / name;
    }

  private:
    fs::path previous;
    fs::path dir;
    std::string logfile;
    YSE::ERROR_LEVEL level;
  };

  std::vector<std::string> readLines(const fs::path& path) {
    std::ifstream in(path);
    std::vector<std::string> result;
    std::string line;
    while (std::getline(in, line))
      result.push_back(line);
    return result;
  }

  // Whether this process holds a descriptor open on `path`. Linux only: the
  // descriptor table is what the issue was observed through. Elsewhere the
  // end marker the close writes is the evidence.
  bool processHoldsOpen(const fs::path& path) {
#ifdef __linux__
    std::error_code ec;
    const fs::path target = fs::weakly_canonical(path, ec);
    for (const auto& entry : fs::directory_iterator("/proc/self/fd", ec)) {
      std::error_code linkError;
      const fs::path link = fs::read_symlink(entry.path(), linkError);
      if (!linkError && link == target) return true;
    }
    return false;
#else
    (void)path;
    return false;
#endif
  }

  void YSE_C_CALLBACK discard(char* msg, void*) {
    yse_log_free_message(msg);
  }

  class CountingHandler : public YSE::logHandler {
  public:
    void AddMessage(const std::string&) override {
      ++count;
    }
    int count = 0;
  };

} // namespace

TEST_SUITE("lifecycle") {

  TEST_CASE("log file: touching the log, setting a path or a level creates no file (issue #1413)") {
    ScopedWorkingDir wd("yse_log_file_sink_1413_touch");

    (void)yse_log_get();
    (void)YSE::Log().getLogfile();
    YSE::Log().setLogfile("other.txt");
    YSE::Log().setLevel(YSE::EL_WARNING);

    CHECK_FALSE(fs::exists(wd.file()));
    CHECK_FALSE(fs::exists(wd.file("other.txt")));
  }

  TEST_CASE("log file: a session with a callback installed never opens the file (issue #1413)") {
    ScopedWorkingDir wd("yse_log_file_sink_1413_callback");
    yse_log_set_callback(yse_log_get(), &discard, nullptr);

    if (!YSE::System().initOffline()) return; // no offline device on this host
    yse_log_send_message(yse_log_get(), "1413 through the callback");
    CHECK_FALSE(fs::exists(wd.file()));
    YSE::System().close();

    CHECK_FALSE(fs::exists(wd.file()));
    CHECK_FALSE(processHoldsOpen(wd.file()));
  }

  TEST_CASE("log file: a C++ handler keeps the file closed too (issue #1413)") {
    ScopedWorkingDir wd("yse_log_file_sink_1413_handler");
    CountingHandler handler;
    YSE::Log().setHandler(&handler);

    YSE::Log().sendMessage("1413 through the handler");

    CHECK(handler.count >= 1);
    CHECK_FALSE(fs::exists(wd.file()));
  }

  TEST_CASE("log file: opens on the first line and System().close() closes it (issue #1413)") {
    ScopedWorkingDir wd("yse_log_file_sink_1413_session");

    if (!YSE::System().initOffline()) return; // no offline device on this host
    YSE::Log().sendMessage("1413 first session");
    REQUIRE(fs::exists(wd.file()));
#ifdef __linux__
    CHECK(processHoldsOpen(wd.file()));
#endif

    YSE::System().close();
    CHECK_FALSE(processHoldsOpen(wd.file()));
    std::vector<std::string> lines = readLines(wd.file());
    REQUIRE(lines.size() >= 3);
    CHECK(lines.front() == "=== start of YSE log ===");
    CHECK(lines.back() == "=== end of YSE log ===");

    // The next session's first line reopens it, appending.
    REQUIRE(YSE::System().initOffline());
    YSE::Log().sendMessage("1413 second session");
    YSE::System().close();
    CHECK_FALSE(processHoldsOpen(wd.file()));

    lines = readLines(wd.file());
    int starts = 0;
    int ends = 0;
    bool first = false;
    bool second = false;
    for (const std::string& line : lines) {
      if (line == "=== start of YSE log ===") ++starts;
      if (line == "=== end of YSE log ===") ++ends;
      if (line.find("1413 first session") != std::string::npos) first = true;
      if (line.find("1413 second session") != std::string::npos) second = true;
    }
    CHECK(starts == 2);
    CHECK(ends == 2);
    CHECK(first);
    CHECK(second);
    CHECK(lines.back() == "=== end of YSE log ===");

    // With the file closed, the folder can go: on Windows an open handle is
    // what made this fail.
    std::error_code ec;
    fs::remove(wd.file(), ec);
    CHECK_FALSE(ec);
  }

  TEST_CASE("log file: an empty path switches the file sink off (issue #1413)") {
    ScopedWorkingDir wd("yse_log_file_sink_1413_off");

    yse_log_set_logfile(yse_log_get(), "");
    char buf[8] = {'x'};
    CHECK(yse_log_get_logfile(yse_log_get(), buf, sizeof(buf)) == 0);
    CHECK(std::string(buf).empty());

    if (!YSE::System().initOffline()) return; // no offline device on this host
    YSE::Log().sendMessage("1413 nowhere");
    YSE::System().close();

    CHECK(fs::is_empty(fs::current_path()));
  }

} // TEST_SUITE("lifecycle")
