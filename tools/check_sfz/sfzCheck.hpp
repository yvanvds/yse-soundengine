// sfzCheck: how well the engine's sampler plays an .sfz file (issue #1475).
//
// checkInstrument() loads one file, plays every key it covers through a
// DSP::sfzSampler, without an audio device, and says what is wrong with it. The
// check_sfz tool (main.cpp) runs it over folders; Tests/dsp/test_sfz_check.cpp
// runs it on the fixtures.

#ifndef YSE_TOOLS_SFZCHECK_HPP
#define YSE_TOOLS_SFZCHECK_HPP

#include <cstdint>
#include <string>
#include <vector>

#include "dsp/sfzModel.hpp"
#include "utils/json.hpp"

namespace sfzCheck {

  struct options {
    float hold = 3.0f; // seconds a key is down: slow attacks take one
    float tail = 0.25f; // seconds rendered after it goes up
    int soft = 32, loud = 127; // the two velocities
    float silent = 1e-4f; // a note whose peak is below this is silent (-80 dBFS)
    float uneven = 2.0f; // how much louder one repeat of a note may be (6 dB)
  };

  // A note that did not play as it should.
  struct note {
    int keySwitch = -1; // the switch pressed before it; -1 = none, as loaded
    int key = 0, velocity = 0;
    float peak = 0.0f; // of its loudest repeat
    float softest = 0.0f; // the peak of its softest repeat
  };

  // Velocities at which a key that plays can start nothing: no region has them,
  // or none for some hit of the round robin or some random number.
  struct gap {
    int keySwitch = -1; // as in note
    int key = 0, lowVelocity = 0, highVelocity = 0;
  };

  struct report {
    std::string file;
    bool loaded = false;
    int regions = 0;
    int droppedRegions = 0;
    std::vector<std::string> missingSamples; // not found
    std::vector<std::string> undecodedSamples; // found, but not readable
    std::vector<YSE::DSP::sfzSkipped> skipped, badValues;
    bool layerOverflow = false; // a note can match more than YSE_MAX_REGION_LAYERS regions
    std::uint64_t bytes = 0; // of the samples in memory
    int lowKey = -1, highKey = -1; // the keys that play
    int articulations = 1; // how many key switches were tried
    bool needsSwitch = false; // silent until a key switch is pressed
    int notes = 0; // rendered
    float softPeak = 0.0f, loudPeak = 0.0f; // of the loudest note at each velocity
    std::vector<gap> gaps;
    std::vector<note> silentNotes; // although a region plays
    std::vector<note> clippedNotes;
    std::vector<note> unevenNotes; // the repeats differ by more than `uneven`

    // What is wrong, in words; empty for an instrument that plays as written.
    std::vector<std::string> problems() const;
  };

  // Whether the sound is the same without this opcode: labels and the like.
  bool harmless(const std::string& opcode);

  report checkInstrument(const std::string& file, const options& how = options());

  // The .sfz files under `path`, sorted; `path` itself when it is a file.
  std::vector<std::string> findInstruments(const std::string& path);

  nlohmann::json toJson(const report& r);

  // The command line of check_sfz; returns the exit code.
  int run(int argc, const char* const* argv);

} // namespace sfzCheck

#endif // YSE_TOOLS_SFZCHECK_HPP
