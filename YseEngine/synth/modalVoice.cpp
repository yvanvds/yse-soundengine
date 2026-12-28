/*
  ==============================================================================

    modalVoice.cpp
    A struck bar, bell, plate, skin or glass — see modalVoice.hpp and issue #1595.

  ==============================================================================
*/

#include "modalVoice.hpp"

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

namespace YSE {
  namespace SYNTH {

    static constexpr Flt BEND_RANGE = 2.f; // semitones, as for the other voices
    static constexpr Flt MIDDLE_C = 261.6256f;

    // The entries of modalParams::list, one for each field of modalSettings.
    static std::vector<voiceParameters::entry> modalEntries(modalSettings& p) {
      using model = DSP::modalResonator;
      std::vector<voiceParameters::entry> list;
      list.emplace_back("table", p.table,
                        std::vector<std::string>{"string", "bar", "marimba", "bell", "plate",
                                                 "membrane", "glass", "box"});
      list.emplace_back("structure", p.structure, 0.f, 1.f);
      list.emplace_back("decay", p.decay, model::SHORTEST_DECAY, model::LONGEST_DECAY, "s");
      list.emplace_back("decay_tracking", p.decayTracking, 0.f, 1.f);
      list.emplace_back("key_up", p.keyUp, std::vector<std::string>{"damp", "ring"});
      list.emplace_back("release", p.release, model::SHORTEST_DECAY, model::LONGEST_DECAY, "s");
      list.emplace_back("brightness", p.brightness, 0.f, 1.f);
      list.emplace_back("position", p.position, 0.f, 1.f);
      list.emplace_back("hardness", p.hardness, 0.f, 1.f);
      list.emplace_back("damping", p.damping, 0.f, 1.f);
      list.emplace_back("modes", p.modes, 1.f, static_cast<Flt>(model::MAX_MODES));
      list.emplace_back("gain", p.gain, 0.f, 1.f);
      return list;
    }

    modalParams::modalParams() : list(modalEntries(*this)) {}

    modalVoice::modalVoice(int outputChannels)
      : dspVoice(outputChannels), params(std::make_shared<modalParams>()) {}

    modalVoice::modalVoice(const modalVoice& other) : dspVoice(other), params(other.params) {}

    std::shared_ptr<voiceParameters> modalVoice::parameterList() const {
      return {params, &params->list};
    }

    dspVoice* modalVoice::clone() {
      return new modalVoice(*this);
    }

    // The settings and the keyboard, as they are now, for the resonator.
    void modalVoice::configure() {
      const auto value = [](const aFlt& field) { return field.load(std::memory_order_relaxed); };
      const modalParams& p = *params;

      const int table = p.table.load(std::memory_order_relaxed);
      if (table >= 0 && table < DSP::MODAL_OWN)
        resonator.table(static_cast<DSP::MODAL_TABLE>(table));
      resonator.structure(value(p.structure));

      // The resonator smooths the pitch itself, so the end of the block is enough.
      resonator.frequency(getNextFrequency() * std::exp2(getPitchWheel() * BEND_RANGE / 12.f));

      Flt decay = value(p.decay) * std::pow(MIDDLE_C / getNoteFrequency(), value(p.decayTracking));
      if (released && p.keyUp.load(std::memory_order_relaxed) != MODAL_RING)
        decay = std::min(decay, value(p.release));
      resonator.decay(decay);

      resonator.damping(1.f - (1.f - value(p.damping)) * (1.f - getAftertouch()));
      resonator.brightness(value(p.brightness));
      resonator.position(value(p.position));
      resonator.hardness(value(p.hardness));
      resonator.modes(static_cast<UInt>(std::lround(
          std::clamp(value(p.modes), 1.f, static_cast<Flt>(DSP::modalResonator::MAX_MODES)))));
    }

    void modalVoice::process(SOUND_STATUS& intent) {
      if (samples.empty()) return;
      const bool newNote = intent == SS_WANTSTOPLAY || intent == SS_WANTSTORESTART;
      const bool pauses = intent == SS_WANTSTOPAUSE;
      if (newNote) {
        // The note before was cut (issue #1528), unless this one takes it over.
        if (intent == SS_WANTSTOPLAY) resonator.clear();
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
        if (resonator.quiet()) level = gain;
        resonator.strike(getVelocity());
      }

      DSP::buffer& sound = resonator();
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

      if (resonator.quiet()) intent = pauses ? SS_PAUSED : SS_STOPPED;
    }

  } // namespace SYNTH
} // namespace YSE
