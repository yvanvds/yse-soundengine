// The render_voice tool (tools/render_voice, issue #1586): the WAV files it
// writes, and what it says about a wrong command line.
//
// Runs with the other cases that start the engine offline on their own, in the
// ctest process of the `synthdemos` suite.

#include <doctest/doctest.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <filesystem>
#include <sndfile.hh>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

#include "support/temp_root.hpp"
#include "system.hpp"
#include "voiceRender.hpp"

namespace {

  namespace fs = std::filesystem;

  struct Folder {
    fs::path path = TestHelpers::tempRoot() / "render_voice";
    Folder() {
      std::error_code ec;
      fs::remove_all(path, ec);
    }
    ~Folder() {
      std::error_code ec;
      fs::remove_all(path, ec);
    }
    Folder(const Folder&) = delete;
    Folder& operator=(const Folder&) = delete;
  };

  float peakOf(const std::string& file, int rate) {
    SndfileHandle in(file);
    REQUIRE(in.frames() > 0);
    CHECK(in.samplerate() == rate);
    std::vector<float> samples(static_cast<std::size_t>(in.frames() * in.channels()));
    REQUIRE(in.readf(samples.data(), in.frames()) == in.frames());
    CHECK(std::all_of(samples.begin(), samples.end(), [](float s) { return std::isfinite(s); }));
    float peak = 0.f;
    for (const float sample : samples)
      peak = std::max(peak, std::fabs(sample));
    return peak;
  }

} // namespace

TEST_SUITE("synthdemos") {

  TEST_CASE("render-voice: every preset is heard and does not clip (#1586)") {
    const unsigned int requested = YSE::System().requestSampleRate();
    // Each voice at the rate of this run: CI has one at 48 and one at 44.1 kHz. The other
    // rate only with the voice that costs the least, because a render takes long (#1623).
    const int here = requested == 44100 ? 44100 : 48000;
    const Folder folder;
    for (const voiceRender::voiceType& type : voiceRender::types()) {
      for (const int rate : {48000, 44100}) {
        if (rate != here && type.name != "sine") continue;
        CAPTURE(type.name);
        CAPTURE(rate);
        const auto results = voiceRender::render(type.name, folder.path.string(), {},
                                                 static_cast<unsigned int>(rate));
        REQUIRE(results.size() == type.presets.size());
        for (std::size_t i = 0; i < results.size(); ++i) {
          CAPTURE(results[i].file);
          CHECK(fs::path(results[i].file).filename() ==
                type.name + "_" + type.presets[i].name + ".wav");
          const float peak = peakOf(results[i].file, rate);
          CHECK(peak == results[i].peak);
          CHECK(peak > 0.1f);
          CHECK(peak <= 1.0f);
          CHECK(results[i].rms > 0.01f);
          CHECK(results[i].seconds > 13.0f); // the whole phrase
        }
      }
    }
    CHECK(voiceRender::types().size() == static_cast<std::size_t>(YSE::SYNTH::VOICE_TYPE_COUNT_));
    CHECK(YSE::System().requestSampleRate() == requested);
  }

  TEST_CASE("render-voice: settings on the command line reach the voice (#1586)") {
    const Folder folder;
    const std::string path = folder.path.string();
    // The reed, because it renders every preset and those of the reed cost the least of the
    // types that have a gain (#1623).
    const char* const quiet[] = {"render_voice", "reed", path.c_str(), "--set", "gain=0"};
    CHECK(voiceRender::run(5, quiet) == 0);
    CHECK(peakOf((folder.path / "reed_plain.wav").string(), 48000) == 0.f);

    // A label of a choice, and what does not exist.
    using list = std::vector<voiceRender::setting>;
    const auto refused = [&path](const std::string& type, const list& extra, unsigned int rate) {
      CHECK_THROWS_AS(voiceRender::render(type, path, extra, rate), std::invalid_argument);
    };
    refused("organ", {}, 48000);
    refused("va", {}, 10);
    refused("va", {{"filter_cutof", "800"}}, 48000);
    refused("va", {{"filter_cutoff", "nan"}}, 48000);
    refused("va", {{"filter_cutoff", "800Hz"}}, 48000);
    refused("va", {{"osc1_wave", "square"}}, 48000);
    refused("va", {{"osc1_wave", "pulse"}, {"gain", ""}}, 48000);
    refused("sine", {{"gain", "0.5"}}, 48000);

    const char* const usage[] = {"render_voice", "va"};
    CHECK(voiceRender::run(2, usage) == 2);
    const char* const wrong[] = {"render_voice", "va", path.c_str(), "--rate", "fast"};
    CHECK(voiceRender::run(5, wrong) == 2);
  }

} // TEST_SUITE("synthdemos")
