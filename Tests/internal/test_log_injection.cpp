// Regression tests for log injection through the engine log sink (#1316,
// SonarCloud cppsecurity:S5145).
//
// Text from outside the engine reaches the log verbatim: a file name formatted
// into soundFile's "loading buffer" line, a patch string, a host's own
// sendMessage(). One carrying a line break used to forge extra lines in
// YSElog.txt, or arrive at a host's logHandler as several lines' worth of text.
// The sink now escapes control characters, so one message is one line in
// either sink.
//
// Runs in the isolated yse_tests_logsafety process, like the other log-sink
// cases next door: it swaps the process-global log sink and log file.

#include <doctest/doctest.h>

#include "log.hpp"

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {

  class RecordingHandler : public YSE::logHandler {
  public:
    void AddMessage(const std::string& message) override {
      messages.push_back(message);
    }
    std::vector<std::string> messages;
  };

  // Lets every message through for one case, and restores the level after.
  class ScopedLevel {
  public:
    ScopedLevel() : previous(YSE::Log().getLevel()) {
      YSE::Log().setLevel(YSE::EL_DEBUG);
    }
    ~ScopedLevel() {
      YSE::Log().setLevel(previous);
    }
    ScopedLevel(const ScopedLevel&) = delete;
    ScopedLevel& operator=(const ScopedLevel&) = delete;

  private:
    YSE::ERROR_LEVEL previous;
  };

  class ScopedHandler {
  public:
    explicit ScopedHandler(YSE::logHandler* handler) {
      YSE::Log().setHandler(handler);
    }
    ~ScopedHandler() {
      YSE::Log().setHandler(nullptr);
    }
    ScopedHandler(const ScopedHandler&) = delete;
    ScopedHandler& operator=(const ScopedHandler&) = delete;
  };

  // Points the file sink at a fresh file for one case, then back.
  class ScopedLogfile {
  public:
    explicit ScopedLogfile(const std::filesystem::path& file)
      : path(file), previous(YSE::Log().getLogfile()) {
      std::filesystem::remove(path);
      YSE::Log().setLogfile(path.string().c_str());
    }
    ~ScopedLogfile() {
      YSE::Log().setLogfile(previous.c_str());
      std::error_code ignored;
      std::filesystem::remove(path, ignored);
    }
    ScopedLogfile(const ScopedLogfile&) = delete;
    ScopedLogfile& operator=(const ScopedLogfile&) = delete;

    std::vector<std::string> lines() const {
      std::ifstream in(path);
      std::vector<std::string> result;
      std::string line;
      while (std::getline(in, line))
        result.push_back(line);
      return result;
    }

  private:
    std::filesystem::path path;
    std::string previous;
  };

  const std::string kForged = "load song.wav\n(Error) forged line\r\x01 end";
  const std::string kEscaped = "load song.wav\\n(Error) forged line\\r\\x01 end";

} // namespace

TEST_SUITE("logsafety") {

  TEST_CASE("a host handler gets one escaped message for text carrying line breaks (#1316)") {
    ScopedLevel level;
    RecordingHandler handler;
    ScopedHandler sink(&handler);

    YSE::Log().sendMessage(kForged.c_str());

    REQUIRE(handler.messages.size() == 1);
    const std::string& message = handler.messages.front();
    CHECK(message.find('\n') == std::string::npos);
    CHECK(message.find('\r') == std::string::npos);
    CHECK(message.find('\x01') == std::string::npos);
    CHECK(message.find(kEscaped) != std::string::npos);
  }

  TEST_CASE("the log file gets exactly one line for text carrying line breaks (#1316)") {
    ScopedLevel level;
    const auto file = std::filesystem::temp_directory_path() / "yse_log_injection_1316.txt";
    ScopedLogfile logfile(file);

    YSE::Log().sendMessage(kForged.c_str());
    // A second, ordinary message: without the fix the forged text splits into
    // lines of its own and this one no longer lands third. Each line is
    // written with std::endl, so both are on disk before the read below.
    YSE::Log().sendMessage("1316 trailer");

    const std::vector<std::string> lines = logfile.lines();
    // The start marker setLogfile() writes, the message, the trailer.
    REQUIRE(lines.size() == 3);
    CHECK(lines[0] == "=== start of YSE log ===");
    CHECK(lines[1].find(kEscaped) != std::string::npos);
    CHECK(lines[2].find("1316 trailer") != std::string::npos);
  }

  TEST_CASE("text without control characters reaches the sink unchanged (#1316)") {
    ScopedLevel level;
    RecordingHandler handler;
    ScopedHandler sink(&handler);

    // Backslashes and UTF-8 are text, not structure: a Windows path and a
    // non-ASCII name must not be rewritten.
    const std::string plain = "C:\\samples\\caf\xC3\xA9.wav";
    YSE::Log().sendMessage(plain.c_str());

    REQUIRE(handler.messages.size() == 1);
    CHECK(handler.messages.front().find(plain) != std::string::npos);
  }
}
