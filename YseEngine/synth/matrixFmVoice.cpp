/*
  ==============================================================================

    matrixFmVoice.cpp
    See matrixFmVoice.hpp and issue #1602.

  ==============================================================================
*/

#include "matrixFmVoice.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <string>
#include <vector>

#include "../headers/constants.hpp"

namespace YSE {
  namespace SYNTH {

    using DSP::fmMatrix;

    static_assert(matrixFmSettings::OPERATORS == fmMatrix::OPERATORS);

    namespace {

      constexpr UInt BLOCK = STANDARD_BUFFERSIZE;

      template <class T> T Read(const std::atomic<T>& setting) {
        return setting.load(std::memory_order_relaxed);
      }

      // The entries of matrixFmParams::list, one for each field of matrixFmSettings. The
      // labels are in the order of the enums.
      std::vector<voiceParameters::entry> Entries(matrixFmSettings& p) {
        const std::vector<std::string> waves{
            "sine", "half_sine", "rectified_sine", "quarter_sine", "triangle", "saw", "square"};
        constexpr Flt LONGEST = fmMatrix::LONGEST_TIME;
        std::vector<voiceParameters::entry> list;
        for (int i = 0; i < matrixFmSettings::OPERATORS; ++i) {
          const std::string op = "op" + std::to_string(i + 1) + "_";
          list.emplace_back(op + "wave", p.waveform[i], waves);
          list.emplace_back(op + "tuning", p.tuning[i], std::vector<std::string>{"ratio", "fixed"});
          list.emplace_back(op + "ratio", p.ratio[i], fmMatrix::LOWEST_RATIO,
                            fmMatrix::HIGHEST_RATIO);
          list.emplace_back(op + "frequency", p.frequency[i], fmMatrix::LOWEST_FREQUENCY,
                            fmMatrix::HIGHEST_FREQUENCY, "Hz");
          list.emplace_back(op + "fine", p.fine[i], -fmMatrix::LARGEST_FINE, fmMatrix::LARGEST_FINE,
                            "cents");
          list.emplace_back(op + "level", p.level[i], 0.f, 1.f);
          list.emplace_back(op + "velocity", p.velocity[i], 0.f, 1.f);
          list.emplace_back(op + "key_tracking", p.keyTracking[i], -fmMatrix::LARGEST_KEY_TRACKING,
                            fmMatrix::LARGEST_KEY_TRACKING, "dB/octave");
          list.emplace_back(op + "phase", p.phase[i], 0.f, 1.f);
          list.emplace_back(op + "delay", p.delay[i], 0.f, LONGEST, "s");
          list.emplace_back(op + "attack", p.attack[i], 0.f, LONGEST, "s");
          list.emplace_back(op + "hold", p.hold[i], 0.f, LONGEST, "s");
          list.emplace_back(op + "decay", p.decay[i], 0.f, LONGEST, "s");
          list.emplace_back(op + "sustain", p.sustain[i], 0.f, 1.f);
          list.emplace_back(op + "release", p.release[i], 0.f, LONGEST, "s");
          list.emplace_back(op + "output", p.output[i], 0.f, 1.f);
        }
        for (int from = 0; from < matrixFmSettings::OPERATORS; ++from) {
          for (int to = 0; to < matrixFmSettings::OPERATORS; ++to)
            list.emplace_back("mod_" + std::to_string(from + 1) + "_to_" + std::to_string(to + 1),
                              p.modulation[from][to], 0.f, fmMatrix::LARGEST_INDEX, "radians");
        }
        list.emplace_back("quality", p.quality, std::vector<std::string>{"1x", "2x", "4x"});
        list.emplace_back("limit_index", p.limitIndex, std::vector<std::string>{"off", "on"});
        list.emplace_back("gain", p.gain, 0.f, 1.f);
        return list;
      }

    } // namespace

    matrixFmParams::matrixFmParams() : list(Entries(*this)) {}

    matrixFmVoice::matrixFmVoice(int outputChannels)
      : dspVoice(outputChannels), params(std::make_shared<matrixFmParams>()) {}

    // The operators are new: what the other one plays is not copied.
    matrixFmVoice::matrixFmVoice(const matrixFmVoice& other)
      : dspVoice(other), params(other.params) {}

    std::shared_ptr<voiceParameters> matrixFmVoice::parameterList() const {
      return {params, &params->list};
    }

    dspVoice* matrixFmVoice::clone() {
      return new matrixFmVoice(*this);
    }

    void matrixFmVoice::silence() {
      for (DSP::buffer& channel : samples)
        channel = 0.f;
    }

    void matrixFmVoice::configure() {
      const matrixFmParams& p = *params;
      for (UInt i = 0; i < fmMatrix::OPERATORS; ++i) {
        fmMatrix::settings op;
        op.waveform = static_cast<fmMatrix::WAVEFORM>(
            std::clamp<Int>(Read(p.waveform[i]), 0, fmMatrix::WAVEFORM_COUNT_ - 1));
        op.fixed = Read(p.tuning[i]) == MATRIX_FM_FIXED;
        op.ratio = Read(p.ratio[i]);
        op.frequency = Read(p.frequency[i]);
        op.fine = Read(p.fine[i]);
        op.level = Read(p.level[i]);
        op.velocity = Read(p.velocity[i]);
        op.keyTracking = Read(p.keyTracking[i]);
        op.phase = Read(p.phase[i]);
        op.delay = Read(p.delay[i]);
        op.attack = Read(p.attack[i]);
        op.hold = Read(p.hold[i]);
        op.decay = Read(p.decay[i]);
        op.sustain = Read(p.sustain[i]);
        op.release = Read(p.release[i]);
        operators.set(i, op);
        operators.output(i, Read(p.output[i]));
        for (UInt to = 0; to < fmMatrix::OPERATORS; ++to)
          operators.modulation(i, to, Read(p.modulation[i][to]));
      }
      const Int quality = Read(p.quality);
      operators.quality(quality >= MATRIX_FM_4X ? 4 : quality == MATRIX_FM_2X ? 2 : 1);
      operators.limitIndex(Read(p.limitIndex) != 0);
    }

    void matrixFmVoice::process(SOUND_STATUS& intent) {
      if (samples.empty()) return;
      const bool starts = intent == SS_WANTSTOPLAY || intent == SS_WANTSTORESTART;
      const bool stops = intent == SS_WANTSTOSTOP || intent == SS_WANTSTOPAUSE;
      const bool pauses = intent == SS_WANTSTOPAUSE;
      if (!starts && !stops && intent != SS_PLAYING && intent != SS_PLAYING_FULL_VOLUME) {
        silence();
        return;
      }
      if (stops && !sounds) { // released before it began
        silence();
        intent = pauses ? SS_PAUSED : SS_STOPPED;
        return;
      }

      configure();
      // The next note of a mono line goes on from what sounds. Any other starts from rest:
      // the one before can have been cut anywhere, and is not heard any more.
      const bool newNote = starts && (intent == SS_WANTSTOPLAY || !sounds);
      const Flt bend = std::exp2(getPitchBend() / 12.f);
      if (starts) {
        if (newNote)
          operators.start(getNoteFrequency(), getVelocity());
        else
          operators.restart(getNoteFrequency(), getVelocity());
        operators.pitch(getFrequency() * bend); // in a glide it is not there yet
        sounds = true;
        intent = SS_PLAYING;
      } else if (stops) {
        operators.release();
      }
      operators.pitch(getNextFrequency() * bend, BLOCK);

      const Flt* const in = operators().getPtr();
      const Flt target = Read(params->gain);
      if (newNote) level = target;
      const Flt step = (target - level) / static_cast<Flt>(BLOCK);
      Flt* const out = samples[0].getPtr();
      for (UInt i = 0; i < BLOCK; ++i)
        out[i] = in[i] * (level + step * static_cast<Flt>(i + 1));
      level = target;
      for (std::size_t channel = 1; channel < samples.size(); ++channel)
        samples[channel] = samples[0];

      if (stops && operators.quiet()) {
        intent = pauses ? SS_PAUSED : SS_STOPPED;
        sounds = false;
      }
    }

  } // namespace SYNTH
} // namespace YSE
