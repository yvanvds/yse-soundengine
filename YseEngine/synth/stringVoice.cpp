/*
  ==============================================================================

    stringVoice.cpp
    A plucked or struck string — see stringVoice.hpp and issue #1594.

  ==============================================================================
*/

#include "stringVoice.hpp"

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

namespace YSE {
  namespace SYNTH {

    static constexpr Flt BEND_RANGE = 2.f; // semitones, as for the other voices
    static constexpr Flt MIDDLE_C = 261.6256f;

    // The entries of stringParams::list, one for each field of stringSettings.
    static std::vector<voiceParameters::entry> stringEntries(stringSettings& p) {
      using model = DSP::stringModel;
      std::vector<voiceParameters::entry> list;
      list.emplace_back("excitation", p.excitation, std::vector<std::string>{"pluck", "strike"});
      list.emplace_back("decay", p.decay, model::SHORTEST_DECAY, model::LONGEST_DECAY, "s");
      list.emplace_back("decay_tracking", p.decayTracking, 0.f, 1.f);
      list.emplace_back("release", p.release, model::SHORTEST_DECAY, model::LONGEST_DECAY, "s");
      list.emplace_back("brightness", p.brightness, 0.f, 1.f);
      list.emplace_back("stiffness", p.stiffness, 0.f, 1.f);
      list.emplace_back("position", p.position, 0.01f, 0.5f);
      list.emplace_back("hardness", p.hardness, 0.f, 1.f);
      list.emplace_back("damping", p.damping, 0.f, 1.f);
      list.emplace_back("detune", p.detune, 0.f, model::LARGEST_DETUNE, "cents");
      list.emplace_back("gain", p.gain, 0.f, 1.f);
      return list;
    }

    stringParams::stringParams() : list(stringEntries(*this)) {}

    stringVoice::stringVoice(int outputChannels)
      : dspVoice(outputChannels), params(std::make_shared<stringParams>()) {}

    stringVoice::stringVoice(const stringVoice& other) : dspVoice(other), params(other.params) {}

    std::shared_ptr<voiceParameters> stringVoice::parameterList() const {
      return {params, &params->list};
    }

    dspVoice* stringVoice::clone() {
      return new stringVoice(*this);
    }

    // The settings and the keyboard, as they are now, for the string.
    void stringVoice::configure() {
      const auto value = [](const aFlt& field) { return field.load(std::memory_order_relaxed); };
      const stringParams& p = *params;

      // The string smooths the pitch itself, so the end of the block is enough.
      string.frequency(getNextFrequency() * std::exp2(getPitchWheel() * BEND_RANGE / 12.f));

      Flt decay = value(p.decay) * std::pow(MIDDLE_C / getNoteFrequency(), value(p.decayTracking));
      if (released) decay = std::min(decay, value(p.release));
      string.decay(decay);

      string.damping(1.f - (1.f - value(p.damping)) * (1.f - getAftertouch()));
      string.brightness(value(p.brightness));
      string.stiffness(value(p.stiffness));
      string.position(value(p.position));
      string.hardness(value(p.hardness));
      string.detune(value(p.detune));
    }

    void stringVoice::process(SOUND_STATUS& intent) {
      if (samples.empty()) return;
      const bool newNote = intent == SS_WANTSTOPLAY || intent == SS_WANTSTORESTART;
      const bool pauses = intent == SS_WANTSTOPAUSE;
      if (newNote) {
        // The note before was cut (issue #1528), unless this one takes it over.
        if (intent == SS_WANTSTOPLAY) string.clear();
        released = false;
        intent = SS_PLAYING;
      } else if (intent == SS_WANTSTOSTOP || pauses) {
        released = true;
      } else if (intent != SS_PLAYING && intent != SS_PLAYING_FULL_VOLUME) {
        for (DSP::buffer& channel : samples)
          channel = 0.f;
        return;
      }

      configure();
      const Flt gain = params->gain.load(std::memory_order_relaxed);
      if (newNote) {
        if (string.quiet()) level = gain;
        if (params->excitation.load(std::memory_order_relaxed) == STRING_STRIKE) {
          string.strike(getVelocity());
        } else {
          string.pluck(getVelocity());
        }
      }

      DSP::buffer& sound = string();
      const UInt length = std::min(samples[0].getLength(), sound.getLength());
      const Flt* in = sound.getPtr();
      Flt* out = samples[0].getPtr();
      const Flt step = (gain - level) / static_cast<Flt>(length);
      for (UInt i = 0; i < length; ++i) {
        level += step;
        out[i] = in[i] * level;
      }
      level = gain;
      for (UInt channel = 1; channel < samples.size(); ++channel)
        samples[channel] = samples[0];

      if (string.quiet()) intent = pauses ? SS_PAUSED : SS_STOPPED;
    }

  } // namespace SYNTH
} // namespace YSE
