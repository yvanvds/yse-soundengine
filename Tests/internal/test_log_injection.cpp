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
// #1325 closed what #1316 let through: bytes >= 0x80 passed untouched, so C1
// controls (raw 0x9B is an 8-bit CSI), NEL, U+2028/U+2029, the bidi controls
// and invalid UTF-8 still reached the sink. The sink now decodes UTF-8, escapes
// each invalid byte as \xHH and each of those code points as \u{XXXX}.
//
// #1388: text formatted into a log line on the audio thread, the name and
// message of a lost file request, is sanitized where it is formatted too, by
// SanitizeLogTextInto(): the same loop into a fixed buffer, with no heap.
//
// Runs in the isolated yse_tests_logsafety process, like the other log-sink
// cases next door: it swaps the process-global log sink and log file.

#include <doctest/doctest.h>

#include "implementations/logImplementation.h"
#include "internal/rtLogQueue.h"
#include "log.hpp"
#include "patcher/io/fileBacklog.h"
#include "support/alloc_probe.hpp"
#include "support/temp_root.hpp"

#include <cstddef>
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

  // What emit() puts in front of a sendMessage() text: errorToText(E_APP_MESSAGE)
  // and the separating space.
  const std::string kAppPrefix = "(App Message)  ";

  struct Sanitized {
    const char* input;
    const char* expected;
  };

  // Sends one message through a recording handler and returns the one line
  // the handler received, without the E_APP_MESSAGE prefix.
  std::string loggedAs(const std::string& input) {
    RecordingHandler handler;
    ScopedHandler sink(&handler);
    YSE::Log().sendMessage(input.c_str());
    REQUIRE(handler.messages.size() == 1);
    const std::string& message = handler.messages.front();
    REQUIRE(message.compare(0, kAppPrefix.size(), kAppPrefix) == 0);
    return message.substr(kAppPrefix.size());
  }

  // Each input with its hazard at the start, in the middle and at the end, so
  // the decoder is exercised at both edges of the message and mid-stream.
  void checkAllPositions(const Sanitized& item) {
    const std::string in = item.input;
    const std::string out = item.expected;
    CAPTURE(in);
    CHECK(loggedAs(in + "x") == out + "x");
    CHECK(loggedAs("a" + in + "b") == "a" + out + "b");
    CHECK(loggedAs("x" + in) == "x" + out);
  }

  // One of each hazard class, and text that needs nothing (#1388).
  // NOLINTBEGIN(misc-misleading-bidirectional): deliberate bidi test inputs
  const std::vector<std::string> kHazards = {
      kForged,
      "C:\\samples\\caf\xC3\xA9.wav",
      std::string("a\x9B") + "31m\x85\x01\x7F",
      "\xC2\x85\xE2\x80\xA8\xE2\x80\xA9",
      "\xD8\x9C\xE2\x80\x8E\xE2\x80\xAE\xE2\x81\xA6",
      "\xC0\xAF\xE0\x80\xAF\xED\xA0\x80\xF4\x90\x80\x80\xFF",
      std::string("nul\0in the middle", 17),
      "\xF0\x9F\x8E\xB5 tail \xE2\x80",
  };
  // NOLINTEND(misc-misleading-bidirectional)

  std::string intoBuffer(const std::string& input, std::size_t capacity,
                         YSE::INTERNAL::sanitizedLogText* result = nullptr) {
    std::vector<char> buffer(capacity + 1, '#');
    const YSE::INTERNAL::sanitizedLogText r =
        YSE::INTERNAL::SanitizeLogTextInto(input.data(), input.size(), buffer.data(), capacity);
    if (result != nullptr) *result = r;
    REQUIRE(r.written < capacity);
    CHECK(buffer[r.written] == '\0');
    CHECK(buffer[capacity] == '#'); // nothing past the capacity
    return std::string(buffer.data(), r.written);
  }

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
    const auto file = TestHelpers::tempRoot() / "yse_log_injection_1316.txt";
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

  TEST_CASE("C1 controls as raw bytes arrive as \\xHH (#1325)") {
    ScopedLevel level;
    // Raw 0x80-0x9F are stray continuation bytes in UTF-8, and 0x9B is the
    // 8-bit CSI a terminal would act on.
    const Sanitized cases[] = {
        {"\x80", "\\x80"},
        {"\x85", "\\x85"},
        {"\x9B", "\\x9B"},
        {"\x9B"
         "31m",
         "\\x9B"
         "31m"},
        {"\x9F", "\\x9F"},
    };
    for (const Sanitized& item : cases)
      checkAllPositions(item);
  }

  TEST_CASE("C1 controls encoded as UTF-8 arrive as \\u{XXXX} (#1325)") {
    ScopedLevel level;
    const Sanitized cases[] = {
        {"\xC2\x80", "\\u{0080}"},
        {"\xC2\x9B", "\\u{009B}"},
        {"\xC2\x9F", "\\u{009F}"},
    };
    for (const Sanitized& item : cases)
      checkAllPositions(item);
  }

  TEST_CASE("NEL arrives as \\u{0085} (#1325)") {
    ScopedLevel level;
    checkAllPositions({"\xC2\x85", "\\u{0085}"});
  }

  TEST_CASE("LINE SEPARATOR U+2028 arrives as \\u{2028} (#1325)") {
    ScopedLevel level;
    checkAllPositions({"\xE2\x80\xA8", "\\u{2028}"});
  }

  TEST_CASE("PARAGRAPH SEPARATOR U+2029 arrives as \\u{2029} (#1325)") {
    ScopedLevel level;
    checkAllPositions({"\xE2\x80\xA9", "\\u{2029}"});
  }

  TEST_CASE("bidi controls arrive as \\u{XXXX} (#1325)") {
    ScopedLevel level;
    // The inputs are the attack itself, spelled as hex escapes so the source
    // stays readable; the check decodes the escapes and flags the controls.
    // NOLINTBEGIN(misc-misleading-bidirectional): deliberate bidi test inputs
    const Sanitized cases[] = {
        {"\xD8\x9C", "\\u{061C}"}, // ARABIC LETTER MARK
        {"\xE2\x80\x8E", "\\u{200E}"}, // LRM
        {"\xE2\x80\x8F", "\\u{200F}"}, // RLM
        {"\xE2\x80\xAA", "\\u{202A}"}, // LRE
        {"\xE2\x80\xAB", "\\u{202B}"}, // RLE
        {"\xE2\x80\xAC", "\\u{202C}"}, // PDF
        {"\xE2\x80\xAD", "\\u{202D}"}, // LRO
        {"\xE2\x80\xAE", "\\u{202E}"}, // RLO
        {"\xE2\x81\xA6", "\\u{2066}"}, // LRI
        {"\xE2\x81\xA7", "\\u{2067}"}, // RLI
        {"\xE2\x81\xA8", "\\u{2068}"}, // FSI
        {"\xE2\x81\xA9", "\\u{2069}"}, // PDI
    };
    for (const Sanitized& item : cases)
      checkAllPositions(item);

    // The Trojan Source shape: a RIGHT-TO-LEFT OVERRIDE after "song" would make
    // this file name display as "songexe.wav".
    CHECK(loggedAs("song\xE2\x80\xAEvaw.exe") == "song\\u{202E}vaw.exe");
    // NOLINTEND(misc-misleading-bidirectional)
  }

  TEST_CASE("invalid UTF-8 arrives as \\xHH, one byte at a time (#1325)") {
    ScopedLevel level;
    const Sanitized cases[] = {
        // Stray continuation bytes.
        {"\xBF", "\\xBF"},
        {"\x80\x80", "\\x80\\x80"},
        // Overlong encodings: of '/', of U+007F, of '/' again in three and four
        // bytes, and the smallest overlong three-byte form.
        {"\xC0\xAF", "\\xC0\\xAF"},
        {"\xC1\xBF", "\\xC1\\xBF"},
        {"\xE0\x80\xAF", "\\xE0\\x80\\xAF"},
        {"\xE0\x9F\xBF", "\\xE0\\x9F\\xBF"},
        {"\xF0\x80\x80\xAF", "\\xF0\\x80\\x80\\xAF"},
        {"\xF0\x8F\xBF\xBF", "\\xF0\\x8F\\xBF\\xBF"},
        // Encoded surrogates, high and low.
        {"\xED\xA0\x80", "\\xED\\xA0\\x80"},
        {"\xED\xBF\xBF", "\\xED\\xBF\\xBF"},
        // Past U+10FFFF, and lead bytes UTF-8 never uses.
        {"\xF4\x90\x80\x80", "\\xF4\\x90\\x80\\x80"},
        {"\xF5\x80\x80\x80", "\\xF5\\x80\\x80\\x80"},
        {"\xFE", "\\xFE"},
        {"\xFF", "\\xFF"},
        // A lead byte whose sequence is broken off by ASCII.
        {"\xC3"
         "A",
         "\\xC3"
         "A"},
        {"\xE2\x80"
         "A",
         "\\xE2\\x80"
         "A"},
    };
    for (const Sanitized& item : cases)
      checkAllPositions(item);
  }

  TEST_CASE("a UTF-8 sequence truncated by the end of the message arrives as \\xHH (#1325)") {
    ScopedLevel level;
    CHECK(loggedAs("a\xC3") == "a\\xC3");
    CHECK(loggedAs("a\xE2\x80") == "a\\xE2\\x80");
    CHECK(loggedAs("a\xF0\x9F\x8E") == "a\\xF0\\x9F\\x8E");
    CHECK(loggedAs("\xF0\x9F") == "\\xF0\\x9F");
  }

  TEST_CASE("valid non-ASCII text reaches the sink unchanged (#1325)") {
    ScopedLevel level;
    // Escaping must stop exactly at the hazards: these sit right next to them
    // (U+00A0 after the C1 block, U+2027 and U+202F around the separators and
    // embeddings, U+200D the zero-width joiner emoji need, U+061B next to the
    // Arabic letter mark) or at the edges of what UTF-8 encodes.
    const char* const plain[] = {
        "\xC3\xA9\xC3\xA9n.wav", // "een.wav" with two e-acute
        "\xE6\x97\xA5\xE6\x9C\xAC", // two CJK ideographs
        "\xF0\x9F\x8E\xB5", // U+1F3B5 MUSICAL NOTE
        "\xC2\xA0", // U+00A0
        "\xC2\xBF", // U+00BF
        "\xD8\x9B", // U+061B
        "\xE2\x80\x8D", // U+200D
        "\xE2\x80\xA7", // U+2027
        "\xE2\x80\xAF", // U+202F
        "\xE2\x81\xA5", // U+2065
        "\xE2\x81\xAA", // U+206A
        "\xED\x9F\xBF", // U+D7FF, last before the surrogates
        "\xEE\x80\x80", // U+E000, first after them
        "\xEF\xBF\xBD", // U+FFFD
        "\xF0\x90\x80\x80", // U+10000
        "\xF4\x8F\xBF\xBF", // U+10FFFF
    };
    for (const char* item : plain)
      checkAllPositions({item, item});
  }

  TEST_CASE(
      "Unicode line breaks leave the host handler one message and the log file one line (#1325)") {
    ScopedLevel level;
    const std::string forged = "load song.wav\xC2\x85(Error) a\xE2\x80\xA8(Error) b\xE2\x80\xA9"
                               "(Error) c\x85(Error) d";
    const std::string escaped = "load song.wav\\u{0085}(Error) a\\u{2028}(Error) b\\u{2029}"
                                "(Error) c\\x85(Error) d";

    {
      RecordingHandler handler;
      ScopedHandler sink(&handler);
      YSE::Log().sendMessage(forged.c_str());
      REQUIRE(handler.messages.size() == 1);
      CHECK(handler.messages.front() == kAppPrefix + escaped);
    }

    const auto file = TestHelpers::tempRoot() / "yse_log_injection_1325.txt";
    ScopedLogfile logfile(file);
    YSE::Log().sendMessage(forged.c_str());
    YSE::Log().sendMessage("1325 trailer");

    const std::vector<std::string> lines = logfile.lines();
    // The start marker setLogfile() writes, the message, the trailer.
    REQUIRE(lines.size() == 3);
    CHECK(lines[0] == "=== start of YSE log ===");
    CHECK(lines[1] == kAppPrefix + escaped);
    CHECK(lines[2] == kAppPrefix + "1325 trailer");
  }

  TEST_CASE(
      "sanitizing twice changes nothing: a call site may sanitize before the sink does (#1325)") {
    ScopedLevel level;
    // lsfSoundfile and fileScheduler sanitize a file name where they format it,
    // and the sink sanitizes the whole line again. The second pass must be a
    // no-op, or the log would show escapes of escapes.
    // NOLINTBEGIN(misc-misleading-bidirectional): deliberate bidi test inputs
    const std::string inputs[] = {
        kForged,
        "C:\\samples\\caf\xC3\xA9.wav",
        std::string("a\x9B") + "31m\x85\x01\x7F",
        "\xC2\x85\xE2\x80\xA8\xE2\x80\xA9",
        "\xD8\x9C\xE2\x80\x8E\xE2\x80\xAE\xE2\x81\xA6",
        "\xC0\xAF\xE0\x80\xAF\xED\xA0\x80\xF4\x90\x80\x80\xFF",
        "\\x41 \\u{2028} already escaped",
        "\xF0\x9F\x8E\xB5 tail \xE2\x80",
    };
    // NOLINTEND(misc-misleading-bidirectional)
    for (const std::string& input : inputs) {
      CAPTURE(input);
      const std::string once = YSE::INTERNAL::SanitizeLogText(input);
      CHECK(YSE::INTERNAL::SanitizeLogText(once) == once);
      // Sanitized at the call site, then again in the sink.
      CHECK(loggedAs(once) == once);
      // And the same line the sink alone makes of the raw text.
      CHECK(loggedAs(input) == once);
    }
  }

  TEST_CASE("SanitizeLogTextInto writes what SanitizeLogText makes, given room (#1388)") {
    for (const std::string& input : kHazards) {
      CAPTURE(input);
      YSE::INTERNAL::sanitizedLogText r{};
      const std::string full = YSE::INTERNAL::SanitizeLogText(input);
      CHECK(intoBuffer(input, full.size() + 1, &r) == full);
      CHECK(r.consumed == input.size());
      CHECK(r.written == full.size());
    }
  }

  TEST_CASE("SanitizeLogTextInto cuts between escapes and UTF-8 sequences, never in one (#1388)") {
    for (const std::string& input : kHazards) {
      const std::string full = YSE::INTERNAL::SanitizeLogText(input);
      for (std::size_t capacity = 1; capacity <= full.size() + 1; capacity++) {
        CAPTURE(input);
        CAPTURE(capacity);
        YSE::INTERNAL::sanitizedLogText r{};
        const std::string out = intoBuffer(input, capacity, &r);
        // What it wrote is exactly the sanitized form of what it took...
        CHECK(out == YSE::INTERNAL::SanitizeLogText(input.substr(0, r.consumed)));
        // ...a prefix of the whole...
        CHECK(full.compare(0, out.size(), out) == 0);
        // ...and still a fixed point: no half escape, no cut sequence.
        CHECK(YSE::INTERNAL::SanitizeLogText(out) == out);
      }
    }
  }

  TEST_CASE("SanitizeLogTextInto takes null text as empty and a null buffer as no room (#1388)") {
    char buffer[8] = "xxxxxxx";
    YSE::INTERNAL::sanitizedLogText r =
        YSE::INTERNAL::SanitizeLogTextInto(nullptr, 5, buffer, sizeof(buffer));
    CHECK(r.consumed == 0);
    CHECK(r.written == 0);
    CHECK(buffer[0] == '\0');
    r = YSE::INTERNAL::SanitizeLogTextInto("abc", 3, nullptr, 8);
    CHECK(r.consumed == 0);
    CHECK(r.written == 0);
    buffer[0] = 'x';
    r = YSE::INTERNAL::SanitizeLogTextInto("abc", 3, buffer, 0);
    CHECK(r.written == 0);
    CHECK(buffer[0] == 'x'); // a zero capacity writes nothing, not even the terminator
  }

  TEST_CASE("SanitizeLogTextInto allocates nothing (#1388)") {
    char buffer[128];
    std::size_t written = 0;
    {
      TestHelpers::ProbeScope probe;
      for (const std::string& input : kHazards) {
        written +=
            YSE::INTERNAL::SanitizeLogTextInto(input.data(), input.size(), buffer, sizeof(buffer))
                .written;
      }
      CHECK(TestHelpers::g_alloc_count.load() == 0);
    }
    CHECK(written > 0);
  }

  TEST_CASE("a lost file request's name and message cannot forge a log line (#1388)") {
    ScopedLevel level;
    YSE::INTERNAL::RtLog().drain(); // nothing earlier in the queue, and a fresh tick
    RecordingHandler handler;
    ScopedHandler sink(&handler);

    SUBCASE("line breaks in the name and the message are escaped where they are formatted") {
      YSE::PATCHER::fileLossNotice notice;
      const std::string name = "evil\n(Error) forged\xE2\x80\xA8";
      const std::string text = "read x\r\n(Error) also forged";
      {
        // Report() may run on the audio thread.
        TestHelpers::ProbeScope probe;
        notice.Report("~buffer", name.data(), name.size(), text.data(), text.size(),
                      YSE::PATCHER::FILE_LOSS::REFUSED);
        CHECK(TestHelpers::g_alloc_count.load() == 0);
      }
      YSE::INTERNAL::RtLog().drain();
      REQUIRE(handler.messages.size() == 1);
      CHECK(handler.messages.front() ==
            kAppPrefix + "~buffer evil\\n(Error) forged\\u{2028}: message 'read x\\r\\n(Error) "
                         "also forged' refused");
    }

    SUBCASE("a message cut at 64 bytes is cut between escapes, and marked") {
      YSE::PATCHER::fileLossNotice notice;
      const std::string text(40, '\n');
      notice.Report("~buffer", nullptr, 0, text.data(), text.size(),
                    YSE::PATCHER::FILE_LOSS::SLOTS_BUSY);
      YSE::INTERNAL::RtLog().drain();
      REQUIRE(handler.messages.size() == 1);
      std::string escaped;
      for (int i = 0; i < 32; i++)
        escaped += "\\n";
      CHECK(handler.messages.front() == kAppPrefix + "~buffer: message '" + escaped +
                                            "...' dropped, all 4 file slots of the patch are busy");
    }
  }
}
