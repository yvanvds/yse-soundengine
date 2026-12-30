/*
  ==============================================================================

    drumVoice.cpp
    A drum kit — see drumVoice.hpp and issue #1600.

  ==============================================================================
*/

#include "drumVoice.hpp"

#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <string>
#include <utility>

#include "../dsp/generators/whiteSource.hpp"

namespace YSE {
  namespace SYNTH {

    namespace {

      struct kitDrum {
        const char* name;
        Flt level; // a hat with the peak of a kick would be far too loud
      };
      // In the order of KIT_DRUM.
      constexpr std::array<kitDrum, KIT_DRUM_COUNT_> KIT = {{
          {"kick", 0.8f},
          {"snare", 0.6f},
          {"clap", 0.5f},
          {"hat_closed", 0.3f},
          {"hat_open", 0.3f},
          {"tom", 0.7f},
      }};
      constexpr Flt OPEN_HAT_DECAY = 0.7f; // seconds
      constexpr Flt LOWEST_TOM = 80.f; // Hz

      struct kitNote {
        KIT_DRUM drum = KIT_DRUM_COUNT_; // none
        Flt semitones = 0.f; // above the lowest tom
      };

      kitNote DrumOf(int note) {
        switch (note) {
        case 35:
        case 36:
          return {KIT_KICK};
        case 38:
        case 40:
          return {KIT_SNARE};
        case 39:
          return {KIT_CLAP};
        case 42:
        case 44:
          return {KIT_CLOSED_HAT};
        case 46:
          return {KIT_OPEN_HAT};
        case 41:
          return {KIT_TOM, 0.f};
        case 43:
          return {KIT_TOM, 3.f};
        case 45:
          return {KIT_TOM, 7.f};
        case 47:
          return {KIT_TOM, 10.f};
        case 48:
          return {KIT_TOM, 12.f};
        case 50:
          return {KIT_TOM, 15.f};
        default:
          return {};
        }
      }

    } // namespace

    // ---- the settings -----------------------------------------------------

    drumParams::drumParams() : list(entries()) {}

    std::vector<voiceParameters::entry> drumParams::entries() {
      const DSP::kickDrum kick;
      const DSP::snareDrum snare;
      const DSP::handClap clap;
      const DSP::hiHat hat;
      const DSP::tomDrum tom;
      const std::array<const DSP::drum*, KIT_DRUM_COUNT_> classes = {&kick, &snare, &clap,
                                                                     &hat,  &hat,   &tom};
      for (std::size_t d = 0; d < drums.size(); ++d) {
        drums[d].level = KIT[d].level;
        for (UInt i = 0; i < classes[d]->settings(); ++i)
          drums[d].values[i] = classes[d]->setting(i).initial;
      }
      drums[KIT_OPEN_HAT].values[DSP::drum::DECAY] = OPEN_HAT_DECAY;
      drums[KIT_TOM].values[DSP::drum::PITCH] = LOWEST_TOM;

      std::vector<voiceParameters::entry> all;
      for (std::size_t d = 0; d < drums.size(); ++d) {
        const std::string prefix = std::string(KIT[d].name) + "_";
        all.emplace_back(prefix + "level", drums[d].level, 0.f, 1.f);
        for (UInt i = 0; i < classes[d]->settings(); ++i) {
          if (i == DSP::drum::VARIATION) continue; // one for the kit
          const DSP::drumSetting& s = classes[d]->setting(i);
          all.emplace_back(prefix + s.name, drums[d].values[i], s.lowest, s.highest, s.unit);
        }
      }
      all.emplace_back("variation", variation, 0.f, 1.f);
      return all;
    }

    // ---- the keys ---------------------------------------------------------

    // What stops a hit from outside its own voice. The voices read it when they render,
    // and compare the order of arrival: two notes can come in one block, and a note can
    // still wait for a voice.
    class drumVoice::kitKeyboard final : public keyboardState {
    public:
      explicit kitKeyboard(std::shared_ptr<drumParams> kit) : kit(std::move(kit)) {}

      bool noteOn(int note, Flt velocity, const Flt*, const noteLink& link) override {
        const KIT_DRUM drum = DrumOf(note).drum;
        if (drum == KIT_DRUM_COUNT_ || !(velocity > 0.f)) return false;
        last = {this, std::clamp(link.channel, 0, CHANNELS), last.order + 1};
        if (drum == KIT_CLOSED_HAT) closed[static_cast<std::size_t>(last.channel)] = last.order;
        return true;
      }
      void noteOff(int) override {}
      void allNotesOff() override {
        off.fill(last.order);
      }
      void channelNotesOff(int channel) override {
        if (channel == 0) {
          allNotesOff();
        } else {
          off[static_cast<std::size_t>(std::clamp(channel, 0, CHANNELS))] = last.order;
        }
      }
      bool slurs() const override {
        return false;
      }
      const void* instrument() const override {
        return kit.get();
      }

      const arrival& lastNote() const {
        return last;
      }
      bool hatClosedAfter(const arrival& note) const {
        return note.order < closed[static_cast<std::size_t>(note.channel)];
      }
      bool offAfter(const arrival& note) const {
        return note.order <= off[static_cast<std::size_t>(note.channel)];
      }

    private:
      static constexpr int CHANNELS = 16;
      std::shared_ptr<drumParams> kit;
      arrival last;
      std::array<std::uint64_t, CHANNELS + 1> closed{}; // the last closed hat
      std::array<std::uint64_t, CHANNELS + 1> off{}; // the last note before all notes off
    };

    std::unique_ptr<keyboardState> drumVoice::createKeyboardState() const {
      return std::make_unique<kitKeyboard>(params);
    }

    void drumVoice::noteStarting(const keyboardState& keyboard) {
      // Always the type createKeyboardState() made.
      next = static_cast<const kitKeyboard&>(keyboard).lastNote();
    }

    bool drumVoice::stopped() const {
      if (now.keyboard == nullptr) return false;
      return now.keyboard->offAfter(now) ||
             (playing == KIT_OPEN_HAT && now.keyboard->hatClosedAfter(now));
    }

    // ---- the voice --------------------------------------------------------

    drumVoice::drumVoice(int outputChannels)
      : dspVoice(outputChannels),
        params(std::make_shared<drumParams>()),
        seed(DSP::detail::NewWhiteSeed()) {
      seedDrums();
    }

    drumVoice::drumVoice(const drumVoice& other)
      : dspVoice(other),
        params(other.params),
        seed(DSP::detail::CloneSeed(other.seed, ++other.clones)) {
      seedDrums();
    }

    void drumVoice::seedDrums() {
      std::uint32_t index = 0;
      for (DSP::drum* d : std::initializer_list<DSP::drum*>{&kick, &snare, &clap, &hat, &tom})
        d->seed(DSP::detail::CloneSeed(seed, ++index));
    }

    dspVoice* drumVoice::clone() {
      return new drumVoice(*this);
    }

    std::shared_ptr<voiceParameters> drumVoice::parameterList() const {
      return {params, &params->list};
    }

    DSP::drum& drumVoice::drumFor(KIT_DRUM which) {
      switch (which) {
      case KIT_SNARE:
        return snare;
      case KIT_CLAP:
        return clap;
      case KIT_CLOSED_HAT:
      case KIT_OPEN_HAT:
        return hat;
      case KIT_TOM:
        return tom;
      default:
        return kick;
      }
    }

    // The settings of the drum that plays, as they are now.
    void drumVoice::configure() {
      const drumParams::drumSettings& given = params->drums[playing];
      for (UInt i = 0; i < sounding->settings(); ++i) {
        const aFlt& value = i == DSP::drum::VARIATION ? params->variation : given.values[i];
        Flt v = value.load(std::memory_order_relaxed);
        if (playing == KIT_TOM && i == DSP::drum::PITCH) v *= interval;
        sounding->set(i, v);
      }
    }

    void drumVoice::strike() {
      if (sounding != nullptr) sounding->clear(); // the note before was taken away
      sounding = nullptr;
      now = next;
      choked = false;
      const kitNote hit =
          DrumOf(static_cast<int>(std::lround(DSP::FreqToMidi(getNoteFrequency()))));
      if (hit.drum == KIT_DRUM_COUNT_) return;
      playing = hit.drum;
      interval = std::exp2(hit.semitones / 12.f);
      sounding = &drumFor(playing);
      configure();
      sounding->trigger(getVelocity());
      level = params->drums[playing].level.load(std::memory_order_relaxed);
    }

    void drumVoice::process(SOUND_STATUS& intent) {
      if (samples.empty()) return;
      const bool pauses = intent == SS_WANTSTOPAUSE;
      if (intent == SS_WANTSTOPLAY || intent == SS_WANTSTORESTART) {
        strike();
        intent = SS_PLAYING;
      } else if (intent == SS_STOPPED || intent == SS_PAUSED) {
        for (DSP::buffer& channel : samples)
          channel = 0.f;
        return;
      } // SS_WANTSTOSTOP is a key that comes up: it rings on

      if (sounding != nullptr) {
        configure();
        if (!choked && (pauses || stopped())) {
          sounding->choke();
          choked = true;
        }
        const UInt length = samples[0].getLength();
        const Flt* in = sounding->process(length).getPtr();
        Flt* out = samples[0].getPtr();
        const Flt to = params->drums[playing].level.load(std::memory_order_relaxed);
        const Flt step = (to - level) / static_cast<Flt>(length);
        for (UInt i = 0; i < length; ++i) {
          level += step;
          out[i] = in[i] * level;
        }
        level = to;
        for (UInt channel = 1; channel < samples.size(); ++channel)
          samples[channel] = samples[0];
        if (!sounding->isActive()) sounding = nullptr;
      } else {
        for (DSP::buffer& channel : samples)
          channel = 0.f;
      }
      if (sounding == nullptr) intent = pauses ? SS_PAUSED : SS_STOPPED;
    }

  } // namespace SYNTH
} // namespace YSE
