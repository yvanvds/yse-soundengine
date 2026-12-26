// Tests for YSE::DSP::fileBuffer's save() path (YseEngine/dsp/fileBuffer.cpp).
//
// save() used to be a JUCE-era stub: it appended ".wav" to the caller's path,
// ran an entirely commented-out writer, and returned true regardless — so a
// caller was told the write succeeded while nothing reached the disk (issue
// #580). These cases pin the writer that replaced it: a real file appears at
// the exact path given, its samples survive the round trip through load(), and
// a write that cannot happen reports false.

#include <doctest/doctest.h>

#include <cstdint>
#include <filesystem>
#include <string>
#include <system_error>

#include "dsp/fileBuffer.hpp"
#include "support/sample_fixtures.hpp"
#include "support/temp_root.hpp"
#include "support/wav_loop.hpp"

TEST_SUITE("dsp") {

  TEST_CASE("fileBuffer: save writes a file that load reads back unchanged") {
    YSE::DSP::fileBuffer b(16);
    // Includes values outside [-1, 1]: a drawn or generated buffer is not
    // limited to the nominal range, and the float WAV must not clip them.
    for (unsigned int i = 0; i < 16; ++i) {
      b.getPtr()[i] = static_cast<float>(i) * 0.25f - 1.75f;
    }

    const std::filesystem::path path = TestHelpers::tempRoot() / "yse_file_buffer_580.wav";
    std::error_code ec;
    std::filesystem::remove(path, ec); // best effort: start from a clean slate

    REQUIRE(b.save(path.string().c_str()));
    REQUIRE(std::filesystem::exists(path)); // the stub wrote nothing at all
    CHECK(std::filesystem::file_size(path) > 0u);
    // The caller's path is used verbatim -- no silent ".wav" on top of it.
    CHECK_FALSE(std::filesystem::exists(path.string() + ".wav"));

    YSE::DSP::fileBuffer reloaded(4);
    REQUIRE(reloaded.load(path.string().c_str(), 0));
    REQUIRE(reloaded.getLength() == 16u);
    bool identical = true;
    for (unsigned int i = 0; i < 16; ++i) {
      if (reloaded.getPtr()[i] != b.getPtr()[i]) {
        identical = false;
        break;
      }
    }
    CHECK(identical); // float WAV is lossless

    std::filesystem::remove(path, ec); // best effort
  }

  TEST_CASE("fileBuffer: save reports failure instead of claiming success") {
    YSE::DSP::fileBuffer b(8);
    b = 0.5f;

    CHECK_FALSE(b.save(nullptr));

    // A directory that does not exist cannot be written into; the old stub
    // returned true here too.
    const std::filesystem::path missing =
        TestHelpers::tempRoot() / "yse_no_such_dir_580" / "out.wav";
    CHECK_FALSE(b.save(missing.string().c_str()));
    CHECK_FALSE(std::filesystem::exists(missing));
  }

  TEST_CASE("fileBuffer: load hands over the loop a file marks, if it is a usable one (#1522)") {
    const std::string path = (TestHelpers::tempRoot() / "yse_file_buffer_1522.wav").string();
    YSE::DSP::fileBuffer source(100);
    YSE::DSP::fileBuffer b(1);
    CHECK(b.getFileLoopStart() == -1);
    CHECK(b.getFileLoopEnd() == -1);

    struct {
      std::uint32_t start, end, type; // as in the file: the end is part of the loop
      long first, last; // what comes out
    } const cases[] = {
        {10, 50, 0, 10, 50},          {0, 99, 0, 0, 99}, // the whole file
        {10, 50, 1, 10, 50},          {10, 50, 2, 10, 50}, // played forward all the same
        {10, 100, 0, 10, 99},         {10, 5000, 0, 10, 99}, // past the end of the file
        {98, 99, 0, 98, 99},          {99, 99, 0, -1, -1}, // a single frame is no loop
        {50, 10, 0, -1, -1}, // reversed
        {100, 200, 0, -1, -1},        {4000000000u, 4000000001u, 0, -1, -1},
        {10, 0xffffffffu, 0, -1, -1}, // libsndfile's end wraps to 0
        {10, 50, 7, -1, -1}, // of no known type
    };
    for (const auto& c : cases) {
      CAPTURE(c.start);
      CAPTURE(c.end);
      CAPTURE(c.type);
      REQUIRE(source.save(path.c_str()));
      REQUIRE(TestHelpers::markWavLoop(path, c.start, c.end, c.type));
      REQUIRE(b.load(path.c_str(), 0));
      CHECK(b.getLength() == 100u);
      CHECK(b.getFileLoopStart() == c.first);
      CHECK(b.getFileLoopEnd() == c.last);
    }

    // The next file has none.
    REQUIRE(source.save(path.c_str()));
    REQUIRE(TestHelpers::markWavLoop(path, 10, 50));
    REQUIRE(b.load(path.c_str(), 0));
    REQUIRE(b.getFileLoopEnd() == 50);
    REQUIRE(source.save(path.c_str()));
    REQUIRE(b.load(path.c_str(), 0));
    CHECK(b.getFileLoopStart() == -1);
    CHECK(b.getFileLoopEnd() == -1);

    std::error_code ec;
    std::filesystem::remove(path, ec); // best effort
  }

  TEST_CASE("fileBuffer: a file that cannot be read to its end is refused (#1562)") {
    const std::string whole = (TestHelpers::tempRoot() / "yse_file_buffer_1562.wav").string();
    const std::string cut = (TestHelpers::tempRoot() / "yse_file_buffer_1562.flac").string();
    const auto made = TestHelpers::TruncatedFlac(cut, 2, 100000, 22050);
    if (made == TestHelpers::ShortFile::UNSUPPORTED) {
      MESSAGE("libsndfile has no FLAC support; skipped");
      return;
    }
    REQUIRE(made == TestHelpers::ShortFile::MADE);

    YSE::DSP::fileBuffer source(100);
    source = 0.25f;
    REQUIRE(source.save(whole.c_str()));
    REQUIRE(TestHelpers::markWavLoop(whole, 10, 50));
    YSE::DSP::fileBuffer b(1);
    REQUIRE(b.load(whole.c_str(), 0));
    const float rate = b.getFileSampleRate();
    const float adjustment = b.getSampleRateAdjustment();

    // Refused, and the buffer still holds the file before it.
    for (const unsigned int channel : {0u, 1u}) {
      CAPTURE(channel);
      CHECK_FALSE(b.load(cut.c_str(), channel));
      REQUIRE(b.getLength() == 100u);
      CHECK(b.getPtr()[0] == 0.25f);
      CHECK(b.getPtr()[99] == 0.25f);
      CHECK(b.getFileSampleRate() == rate);
      CHECK(b.getSampleRateAdjustment() == adjustment);
      CHECK(b.getFileLoopStart() == 10);
      CHECK(b.getFileLoopEnd() == 50);
    }

    std::error_code ec;
    std::filesystem::remove(whole, ec); // best effort
    std::filesystem::remove(cut, ec);
  }

  // The length of such a file is an estimate, so ending before it is no fault.
  TEST_CASE("fileBuffer: an MP3 that does not state its length loads (#1562)") {
    const std::string path = (TestHelpers::tempRoot() / "yse_file_buffer_1562.mp3").string();
    const auto made = TestHelpers::Mp3WithoutLength(path, 50000);
    if (made == TestHelpers::ShortFile::UNSUPPORTED) {
      MESSAGE("libsndfile has no MP3 support; skipped");
      return;
    }
    REQUIRE(made == TestHelpers::ShortFile::MADE);

    YSE::DSP::fileBuffer b(200000); // longer than the file, and full of old samples
    b = 0.25f;
    REQUIRE(b.load(path.c_str(), 0));
    REQUIRE(b.getLength() > 50000u);
    REQUIRE(b.getLength() < 200000u);
    CHECK(b.peakMagnitude() > 0.1f);
    CHECK(b.getPtr()[b.getLength() - 1] == 0.f); // silence, not what it held

    std::error_code ec;
    std::filesystem::remove(path, ec); // best effort
  }

} // TEST_SUITE("dsp")
