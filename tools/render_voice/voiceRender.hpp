// voiceRender: what a voice type of the synth sounds like (issue #1586).
//
// render() plays a fixed phrase on each preset of a voice type, offline, and
// writes a WAV file per preset. A voice that is played in another way has a phrase
// of its own for that. The render_voice tool (main.cpp) runs it;
// Tests/synth/test_render_voice.cpp checks what it writes.
//
// A new voice type gets a row in types(), with its presets.

#ifndef YSE_TOOLS_VOICERENDER_HPP
#define YSE_TOOLS_VOICERENDER_HPP

#include <string>
#include <utility>
#include <vector>

#include "dsp/generators/wavetableSet.hpp"
#include "synth/voiceFactory.hpp"

namespace voiceRender {

  // A parameter name and a value: a number, or the label of a choice.
  using setting = std::pair<std::string, std::string>;

  enum playing {
    KEYS, // low, middle and high, four velocities, a chord and a long note
    SWELLS, // long notes in which the breath controller goes up and down
    CHORDS, // one chord four times, each time with other voices
    SLURS, // a melody with one voice, first slurred and then with separate notes
    BEAT, // each drum of the kit alone, and then five bars of a pattern
  };

  struct preset {
    std::string name;
    std::vector<setting> settings; // the others keep their default
    playing play = KEYS;
    bool boxed = false; // through the wooden box of DSP::modalResonator; only for a string
    // Of the first and the second oscillator; only for a wavetable voice.
    std::vector<YSE::DSP::wavetableSet::BUILT_IN> tables = {};
  };

  struct voiceType {
    std::string name; // on the command line and in the file names
    YSE::SYNTH::VOICE_TYPE type;
    std::vector<preset> presets;
    float volume = 1.0f; // of the sound; less for a type whose chord would clip
  };

  const std::vector<voiceType>& types();

  struct result {
    std::string file;
    float seconds = 0.0f;
    float peak = 0.0f; // above 1 it clips
    float rms = 0.0f;
  };

  // Writes <type>_<preset>.wav into `folder`, which is made when it is not there,
  // for each preset with `extra` on top. `rate` is the sample rate in Hz.
  // Starts and closes the engine. Throws std::invalid_argument for a type, a
  // parameter, a value or a rate that does not exist, and std::runtime_error when
  // a file cannot be written.
  std::vector<result> render(const std::string& type, const std::string& folder,
                             const std::vector<setting>& extra = {}, unsigned int rate = 48000);

  // The command line of render_voice; returns the exit code.
  int run(int argc, const char* const* argv);

} // namespace voiceRender

#endif // YSE_TOOLS_VOICERENDER_HPP
