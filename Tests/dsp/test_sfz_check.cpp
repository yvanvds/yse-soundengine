// Tests for the check_sfz tool (tools/check_sfz), issue #1475: what it reports
// about an .sfz file, on the committed fixtures and on files written here.

#include <doctest/doctest.h>
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <system_error>
#include <vector>
#include <sndfile.hh>
#include "sfzCheck.hpp"
#include "support/temp_root.hpp"

using sfzCheck::checkInstrument;
using sfzCheck::report;

namespace {

  namespace fs = std::filesystem;

  // Short notes: the samples here sound at once.
  sfzCheck::options Quick() {
    sfzCheck::options how;
    how.hold = 0.01f;
    how.tail = 0.0f;
    return how;
  }

  report CheckFixture(const char* name) {
    return checkInstrument((fs::path(YSE_TEST_FIXTURES_DIR) / name).string(), Quick());
  }

  // A folder with loud.wav and quiet.wav, constant at 0.9 and 0.00001.
  struct Folder {
    fs::path path = TestHelpers::tempRoot() / "sfz_check";
    Folder() {
      std::error_code ec;
      fs::remove_all(path, ec);
      fs::create_directories(path);
      Sample("loud.wav", 0.9f);
      Sample("quiet.wav", 0.00001f);
    }
    ~Folder() {
      std::error_code ec;
      fs::remove_all(path, ec);
    }
    Folder(const Folder&) = delete;
    Folder& operator=(const Folder&) = delete;

    void Sample(const char* name, float value) const {
      SndfileHandle out((path / name).string(), SFM_WRITE, SF_FORMAT_WAV | SF_FORMAT_FLOAT, 1,
                        44100);
      const std::vector<float> data(4410, value);
      REQUIRE(out.writef(data.data(), 4410) == 4410);
    }
    std::string Write(const char* name, const std::string& text) const {
      std::ofstream(path / name) << text;
      return (path / name).string();
    }
    report Check(const std::string& text) const {
      return checkInstrument(Write("test.sfz", text), Quick());
    }
  };

  bool HasProblem(const report& r, const std::string& text) {
    const std::vector<std::string> found = r.problems();
    return std::any_of(found.begin(), found.end(),
                       [&](const std::string& p) { return p.find(text) != std::string::npos; });
  }

} // namespace

TEST_SUITE("dsp") {

  TEST_CASE("check_sfz: the lenient fixture's dropped regions and skipped opcodes") {
    const report r = CheckFixture("sfz_lenient.sfz");
    CHECK(r.loaded);
    CHECK(r.regions == 1);
    CHECK(r.droppedRegions == 2);
    REQUIRE(r.missingSamples.size() == 1);
    CHECK(r.missingSamples[0].find("does_not_exist_12345.wav") != std::string::npos);

    REQUIRE(r.skipped.size() == 3);
    CHECK(r.skipped[0].name == "<weird>");
    CHECK(r.skipped[1].name == "eq1_freq");
    CHECK(r.skipped[1].value == "50");
    CHECK(r.skipped[2].name == "lfo01_freq");
    REQUIRE(r.badValues.size() == 1);
    CHECK(r.badValues[0].name == "lovel");
    CHECK(r.badValues[0].value == "notanumber");

    CHECK(HasProblem(r, "2 regions dropped, 1 sample not found"));
    CHECK(HasProblem(r, "skips `<weird>`, `eq1_freq`, `lfo01_freq`"));
    CHECK(HasProblem(r, "bad value for `lovel`"));
    CHECK(HasProblem(r, "silent until a key switch is pressed")); // sw_last without sw_default
  }

  TEST_CASE("check_sfz: too many layers, silence and a file that does not load") {
    const report many = CheckFixture("sfz_overflow.sfz");
    CHECK(many.layerOverflow);
    CHECK(HasProblem(many, "more than 4 layers"));
    CHECK(many.silentNotes.size() == 256); // sample=*silence, 128 keys, two velocities

    const report none = CheckFixture("no_such_file.sfz");
    CHECK_FALSE(none.loaded);
    CHECK(none.problems() == std::vector<std::string>{"does not load"});
  }

  TEST_CASE("check_sfz: a sample file that holds silence is read but not heard") {
    const report r = CheckFixture("sfz_dedup.sfz");
    CHECK(r.loaded);
    CHECK(r.undecodedSamples.empty());
    CHECK(r.bytes == 200); // one 16-bit sample of 100 frames, shared by both regions
    CHECK(r.silentNotes.size() == static_cast<std::size_t>(r.notes));
  }

  TEST_CASE("check_sfz: a good instrument has no problems") {
    const Folder folder;
    const report r = folder.Check("<group> group_label=a ampeg_dynamic=1 key=60\n"
                                  "<region> sample=loud.wav\n");
    CHECK(r.problems().empty());
    CHECK(r.skipped.size() == 2); // reported, but the sound does not need them
    CHECK(r.lowKey == 60);
    CHECK(r.highKey == 60);
    CHECK(r.notes == 2);
    CHECK(r.loudPeak == doctest::Approx(0.9f));
    CHECK(r.softPeak < r.loudPeak); // amp_veltrack
    CHECK(r.bytes == std::uint64_t{4410} * 4);
  }

  TEST_CASE("check_sfz: silent and clipping notes are named") {
    const Folder folder;
    const report r = folder.Check("<global> amp_veltrack=0 seq_length=2\n"
                                  "<region> key=60 sample=loud.wav volume=6 seq_position=1\n"
                                  "<region> key=60 sample=loud.wav seq_position=2\n"
                                  "<region> key=62 sample=loud.wav seq_position=1\n"
                                  "<region> key=62 sample=quiet.wav seq_position=2\n"
                                  "<region> key=64 sample=loud.wav lovel=100 seq_length=1\n");
    REQUIRE(r.clippedNotes.size() == 2); // key 60 at both velocities, on its first hit
    CHECK(r.clippedNotes[0].key == 60);
    CHECK(r.clippedNotes[0].peak == doctest::Approx(0.9 * std::pow(10.0, 0.3)));
    REQUIRE(r.silentNotes.size() == 2); // key 62 on its second hit
    CHECK(r.silentNotes[0].key == 62);
    CHECK(r.silentNotes[0].softest == doctest::Approx(0.00001f));
    CHECK(HasProblem(r, "2 notes silent (first: key 62, velocity 32)"));
    CHECK(HasProblem(r, "2 notes above 0 dBFS (first: key 60, velocity 32)"));
    CHECK(r.unevenNotes.empty()); // 6 dB is just allowed
    CHECK(r.gaps.size() == 1); // key 64 when soft
  }

  TEST_CASE("check_sfz: gaps in the velocities, the round robin and the random numbers") {
    const Folder folder;
    const report r = folder.Check("<global> sample=loud.wav volume=-12\n"
                                  "<region> key=60 lovel=1 hivel=50\n"
                                  "<region> key=60 lovel=61 hivel=126\n"
                                  "<region> key=61 seq_length=2 seq_position=2\n"
                                  "<region> key=62 hirand=0.4\n"
                                  "<region> key=62 lorand=0.5\n"
                                  "<region> key=63 hirand=0.5\n"
                                  "<region> key=63 lorand=0.5\n"
                                  "<region> key=64 seq_length=2 seq_position=1 lovel=100\n"
                                  "<region> key=64 seq_length=3 seq_position=2 lovel=100\n"
                                  "<region> key=64 hivel=99\n"
                                  "<region> key=70 trigger=release\n");
    REQUIRE(r.gaps.size() == 5);
    CHECK(r.gaps[0].key == 60);
    CHECK(r.gaps[0].lowVelocity == 51);
    CHECK(r.gaps[0].highVelocity == 60);
    CHECK(r.gaps[1].lowVelocity == 127);
    CHECK(r.gaps[2].key == 61);
    CHECK(r.gaps[2].lowVelocity == 1);
    CHECK(r.gaps[2].highVelocity == 127);
    CHECK(r.gaps[3].key == 62);
    CHECK(r.gaps[4].key == 64);
    CHECK(r.gaps[4].lowVelocity == 100);
    CHECK(HasProblem(r, "4 keys with gaps (first: key 60, velocity 51-60)"));
    CHECK(r.silentNotes.empty()); // the gaps explain them
    CHECK(r.highKey == 64); // a key with only a release region plays nothing
  }

  TEST_CASE("check_sfz: repeats of very different loudness") {
    const Folder folder;
    const report r = folder.Check("<global> sample=loud.wav key=60 seq_length=2\n"
                                  "<region> seq_position=1\n"
                                  "<region> seq_position=2 volume=-10\n");
    REQUIRE(r.unevenNotes.size() == 2);
    CHECK(r.unevenNotes[1].peak == doctest::Approx(0.9f));
    CHECK(r.unevenNotes[1].softest == doctest::Approx(0.9 * std::pow(10.0, -0.5)));
    CHECK(HasProblem(r, "2 notes much louder on some repeats"));
  }

  TEST_CASE("check_sfz: every key switch is played") {
    const Folder folder;
    const std::string regions = "<region> sw_last=24 key=60 sample=loud.wav\n"
                                "<region> sw_last=25 key=61 sample=quiet.wav\n";
    const report r = folder.Check("<global> sw_default=24\n" + regions);
    CHECK(r.articulations == 2);
    CHECK(r.notes == 4);
    CHECK_FALSE(r.needsSwitch);
    REQUIRE(r.silentNotes.size() == 2);
    CHECK(r.silentNotes[0].keySwitch == 25);

    const report undecided = folder.Check(regions);
    CHECK(undecided.needsSwitch);
    CHECK(undecided.notes == 4);
  }

  TEST_CASE("check_sfz: the command line takes folders and writes the report") {
    const Folder folder;
    folder.Write("a.sfz", "<region> key=60 sample=loud.wav\n");
    folder.Write("b.SFZ", "<region> key=60 sample=gone.wav\n");
    CHECK(sfzCheck::findInstruments(folder.path.string()).size() == 2);

    const std::string out = (folder.path / "report.json").string();
    const std::string in = folder.path.string();
    const std::vector<const char*> args{"check_sfz", "--hold",    "0.01",
                                        "--json",    out.c_str(), in.c_str()};
    CHECK(sfzCheck::run(static_cast<int>(args.size()), args.data()) == 0);
    std::stringstream text;
    text << std::ifstream(out).rdbuf();
    const nlohmann::json written = nlohmann::json::parse(text.str());
    REQUIRE(written.size() == 2);
    CHECK(written[0]["problems"].empty());
    CHECK_FALSE(written[1]["loaded"].get<bool>());

    const std::vector<const char*> missing{"check_sfz", "no_such_folder"};
    CHECK(sfzCheck::run(2, missing.data()) == 1);
    const std::vector<const char*> wrong{"check_sfz", "--what"};
    CHECK(sfzCheck::run(2, wrong.data()) == 2);
    CHECK(sfzCheck::run(1, wrong.data()) == 2);
  }
}
