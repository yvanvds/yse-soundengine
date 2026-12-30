/*
  ==============================================================================

    granularVoice.cpp
    See granularVoice.hpp and issue #1601.

  ==============================================================================
*/

#include "granularVoice.hpp"

#include <algorithm>
#include <atomic>
#include <string>

#include "../dsp/generators/whiteSource.hpp"
#include "../dsp/math.hpp"
#include "../headers/constants.hpp"

namespace YSE {
  namespace SYNTH {

    using DSP::grainPlayer;

    namespace {

      constexpr UInt BLOCK = STANDARD_BUFFERSIZE;

      template <class T> T Read(const std::atomic<T>& setting) {
        return setting.load(std::memory_order_relaxed);
      }

      // The entries of granularParams::list, one for each field of granularSettings. The
      // labels are in the order of the enum.
      std::vector<voiceParameters::entry> Entries(granularSettings& p) {
        std::vector<voiceParameters::entry> list;
        list.emplace_back("position", p.position, 0.f, 1.f);
        list.emplace_back("start", p.start, std::vector<std::string>{"position", "random"});
        list.emplace_back("speed", p.speed, -4.f, 4.f);
        list.emplace_back("size", p.size, grainPlayer::SHORTEST, grainPlayer::LONGEST, "ms");
        list.emplace_back("density", p.density, 0.f, grainPlayer::DENSEST, "grains/s");
        list.emplace_back("spray", p.spray, 0.f, grainPlayer::WIDEST, "ms");
        list.emplace_back("pressure_to_spray", p.pressureSpray, 0.f, grainPlayer::WIDEST, "ms");
        list.emplace_back("root_key", p.rootKey, 0.f, 127.f);
        list.emplace_back("random_pitch", p.randomPitch, 0.f, grainPlayer::MOST_DETUNE,
                          "semitones");
        list.emplace_back("reverse", p.reverse, 0.f, 1.f);
        list.emplace_back("jitter", p.jitter, 0.f, 1.f);
        list.emplace_back("window", p.window, 0.f, 1.f);

        list.emplace_back("amp_attack", p.ampAttack, 0.f, 20.f, "s");
        list.emplace_back("amp_decay", p.ampDecay, 0.f, 20.f, "s");
        list.emplace_back("amp_sustain", p.ampSustain, 0.f, 1.f);
        list.emplace_back("amp_release", p.ampRelease, 0.f, 20.f, "s");
        list.emplace_back("amp_velocity_amount", p.ampVelocity, 0.f, 1.f);
        list.emplace_back("gain", p.gain, 0.f, 1.f);
        return list;
      }

    } // namespace

    // ─── granularParams ───────────────────────────────────────────────────────────

    granularParams::granularParams() : list(Entries(*this)) {}
    granularParams::~granularParams() = default;

    void granularParams::setBuffer(const std::shared_ptr<DSP::sampleBuffer>& next) {
      const std::lock_guard<std::mutex> lock(binding);
      for (granularVoice* const voice : voices)
        voice->reader.bind(next);
      samples = next;
    }

    std::shared_ptr<DSP::sampleBuffer> granularParams::buffer() const {
      const std::lock_guard<std::mutex> lock(binding);
      return samples;
    }

    void granularParams::join(granularVoice& voice) {
      const std::lock_guard<std::mutex> lock(binding);
      voices.push_back(&voice);
      if (samples != nullptr) voice.reader.bind(samples);
    }

    void granularParams::leave(granularVoice& voice) {
      const std::lock_guard<std::mutex> lock(binding);
      voices.erase(std::remove(voices.begin(), voices.end(), &voice), voices.end());
    }

    // ─── granularVoice ────────────────────────────────────────────────────────────

    granularVoice::granularVoice(int outputChannels)
      : dspVoice(outputChannels),
        params(std::make_shared<granularParams>()),
        seed(DSP::detail::NewWhiteSeed()),
        places(DSP::detail::CloneSeed(seed, 0)) {
      cloud.seed(seed);
      params->join(*this);
    }

    granularVoice::granularVoice(const granularVoice& other)
      : dspVoice(other),
        params(other.params),
        seed(DSP::detail::CloneSeed(other.seed, ++other.clones)),
        places(DSP::detail::CloneSeed(seed, 0)) {
      cloud.seed(seed);
      params->join(*this);
    }

    granularVoice::~granularVoice() {
      params->leave(*this);
    }

    std::shared_ptr<voiceParameters> granularVoice::parameterList() const {
      return {params, &params->list};
    }

    dspVoice* granularVoice::clone() {
      return new granularVoice(*this);
    }

    void granularVoice::silence() {
      for (DSP::buffer& channel : samples)
        channel = 0.f;
    }

    void granularVoice::configure(bool starts) {
      const granularParams& p = *params;
      const Flt wanted = Read(p.position);
      if (starts && Read(p.start) == GRANULAR_ANYWHERE)
        cloud.position(static_cast<Flt>(0.5 + 0.5 * DSP::detail::NextWhite(places)));
      else if (starts || wanted != position)
        cloud.position(wanted);
      position = wanted;

      cloud.speed(Read(p.speed))
          .size(Read(p.size))
          .density(Read(p.density))
          .spray(Read(p.spray) + Read(p.pressureSpray) * getAftertouch())
          .pitch(DSP::FreqToMidi(getFrequency()) - Read(p.rootKey) + getPitchBend())
          .randomPitch(Read(p.randomPitch))
          .reverse(Read(p.reverse))
          .jitter(Read(p.jitter))
          .window(Read(p.window));
    }

    void granularVoice::process(SOUND_STATUS& intent) {
      if (samples.empty()) return;
      const bool starts = intent == SS_WANTSTOPLAY || intent == SS_WANTSTORESTART;
      const bool stops = intent == SS_WANTSTOSTOP || intent == SS_WANTSTOPAUSE;
      const bool pauses = intent == SS_WANTSTOPAUSE;
      if (!starts && !stops && intent != SS_PLAYING && intent != SS_PLAYING_FULL_VOLUME) {
        silence();
        return;
      }
      if (stops && stage == RESTING) { // released before it began
        silence();
        intent = pauses ? SS_PAUSED : SS_STOPPED;
        return;
      }

      const granularParams& p = *params;
      envelope.configure(Read(p.ampAttack), Read(p.ampDecay), Read(p.ampSustain),
                         Read(p.ampRelease), static_cast<Flt>(SAMPLERATE));
      // The next note of a mono line goes on from what sounds. Any other starts from rest:
      // the one before can have been cut anywhere, and is not heard any more.
      const bool newNote = starts && (intent == SS_WANTSTOPLAY || stage == RESTING);
      if (newNote) {
        envelope.reset();
        cloud.clear();
      }
      if (starts) {
        envelope.gateOn();
        stage = PLAYING;
        intent = SS_PLAYING;
      } else if (stops && stage != RELEASED) {
        envelope.gateOff();
        stage = RELEASED;
      }

      configure(starts);
      const DSP::sampleView view = reader.take().pin();
      const Flt* const in = cloud(view).getPtr();

      // The gain and the velocity in a straight line to the end of the block.
      const Flt target = Read(p.gain) * (1.f - Read(p.ampVelocity) * (1.f - getVelocity()));
      if (newNote) level = target;
      const Flt step = (target - level) / static_cast<Flt>(BLOCK);
      Flt* const out = samples[0].getPtr();
      for (UInt i = 0; i < BLOCK; ++i)
        out[i] = in[i] * envelope.tick() * (level + step * static_cast<Flt>(i + 1));
      level = target;
      for (std::size_t channel = 1; channel < samples.size(); ++channel)
        samples[channel] = samples[0];

      if (stage == RELEASED && envelope.idle()) {
        intent = pauses ? SS_PAUSED : SS_STOPPED;
        stage = RESTING;
      }
    }

  } // namespace SYNTH
} // namespace YSE
