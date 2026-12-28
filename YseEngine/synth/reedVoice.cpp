/*
  ==============================================================================

    reedVoice.cpp
    A clarinet — see reedVoice.hpp and issue #1596.

  ==============================================================================
*/

#include "reedVoice.hpp"

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

namespace YSE {
  namespace SYNTH {

    static constexpr int BREATH_CONTROLLER = 2;
    static constexpr Flt SHORTEST = 0.001f; // seconds, of the attack and the release
    static constexpr Flt LONGEST = 5.f;
    // How long the tongue stops the reed between two notes, in seconds. The tube has
    // then sounded out for the most part.
    static constexpr Flt TONGUE = 0.012f;

    // The entries of reedParams::list, one for each field of reedSettings.
    static std::vector<voiceParameters::entry> reedEntries(reedSettings& p) {
      using model = DSP::reedModel;
      std::vector<voiceParameters::entry> list;
      list.emplace_back("breath_source", p.breathSource,
                        std::vector<std::string>{"envelope", "pressure", "controller"});
      list.emplace_back("breath", p.breath, 0.f, 1.f);
      list.emplace_back("dynamics", p.dynamics, 0.f, 1.f);
      list.emplace_back("attack", p.attack, SHORTEST, LONGEST, "s");
      list.emplace_back("release", p.release, SHORTEST, LONGEST, "s");
      list.emplace_back("stiffness", p.stiffness, 0.f, 1.f);
      list.emplace_back("embouchure", p.embouchure, 0.f, 1.f);
      list.emplace_back("noise", p.noise, 0.f, 1.f);
      list.emplace_back("bell", p.bell, 0.f, 1.f);
      list.emplace_back("vibrato_depth", p.vibratoDepth, 0.f, model::DEEPEST_VIBRATO, "cents");
      list.emplace_back("vibrato_rate", p.vibratoRate, 0.f, model::FASTEST_VIBRATO, "Hz");
      list.emplace_back("gain", p.gain, 0.f, 1.f);
      return list;
    }

    reedParams::reedParams() : list(reedEntries(*this)) {}

    reedVoice::reedVoice(int outputChannels)
      : dspVoice(outputChannels),
        params(std::make_shared<reedParams>()),
        wind(STANDARD_BUFFERSIZE) {}

    reedVoice::reedVoice(const reedVoice& other)
      : dspVoice(other), params(other.params), wind(STANDARD_BUFFERSIZE) {}

    std::shared_ptr<voiceParameters> reedVoice::parameterList() const {
      return {params, &params->list};
    }

    dspVoice* reedVoice::clone() {
      return new reedVoice(*this);
    }

    // The settings and the keyboard, as they are now, for the reed.
    void reedVoice::configure() {
      const auto value = [](const aFlt& field) { return field.load(std::memory_order_relaxed); };
      const reedParams& p = *params;
      // The reed smooths the pitch itself, so the end of the block is enough.
      reed.frequency(getNextFrequency() * std::exp2(getPitchBend() / 12.f));
      reed.stiffness(value(p.stiffness));
      reed.embouchure(value(p.embouchure));
      reed.noise(value(p.noise));
      reed.bell(value(p.bell));
      reed.vibratoDepth(value(p.vibratoDepth));
      reed.vibratoRate(value(p.vibratoRate));
    }

    Flt reedVoice::effort() const {
      const Flt most = params->breath.load(std::memory_order_relaxed);
      switch (params->breathSource.load(std::memory_order_relaxed)) {
      case REED_PRESSURE:
        return most * getAftertouch();
      case REED_CONTROLLER:
        return most * getController(BREATH_CONTROLLER);
      default:
        return most *
               (1.f - params->dynamics.load(std::memory_order_relaxed) * (1.f - getVelocity()));
      }
    }

    void reedVoice::blow() {
      const auto rate = static_cast<Flt>(SAMPLERATE);
      const auto step = [rate](const aFlt& seconds) {
        return 1.f / (rate * std::max(seconds.load(std::memory_order_relaxed), SHORTEST));
      };
      const Flt up = step(params->attack);
      const Flt down = step(params->release);
      const Flt to = effort();
      if (open <= 0.f) blown = to; // nothing to move smoothly
      const Flt change = (to - blown) / static_cast<Flt>(wind.getLength());
      Flt* out = wind.getPtr();
      for (UInt i = 0; i < wind.getLength(); ++i) {
        if (released) {
          open = std::max(open - down, 0.f);
        } else if (tongued > 0) {
          --tongued;
        } else {
          open = std::min(open + up, 1.f);
        }
        blown += change;
        out[i] = open * blown;
      }
      blown = to;
    }

    void reedVoice::process(SOUND_STATUS& intent) {
      if (samples.empty()) return;
      const bool pauses = intent == SS_WANTSTOPAUSE;
      if (intent == SS_WANTSTOPLAY || intent == SS_WANTSTORESTART) {
        // The note before was cut (issue #1528), unless this one takes it over.
        if (intent == SS_WANTSTOPLAY) {
          reed.clear();
          tongued = 0;
        } else {
          tongued = static_cast<UInt>(TONGUE * static_cast<Flt>(SAMPLERATE));
        }
        open = 0.f;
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
      blow();
      const Flt gain = params->gain.load(std::memory_order_relaxed);
      if (reed.quiet()) level = gain;

      DSP::buffer& sound = reed(wind);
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

      if (released && open <= 0.f && reed.quiet()) intent = pauses ? SS_PAUSED : SS_STOPPED;
    }

  } // namespace SYNTH
} // namespace YSE
