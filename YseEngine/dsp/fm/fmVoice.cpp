/*
  ==============================================================================

    fmVoice.cpp
    DX7-class 6-operator FM voice — see fmVoice.hpp and issue #176.

  ==============================================================================
*/

#include "fmVoice.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>

#include "../math.hpp"
#include "../../headers/constants.hpp"

#include "msfa/synth.h"
#include "msfa/sin.h"
#include "msfa/exp2.h"
#include "msfa/freqlut.h"
#include "msfa/pitchenv.h"
#include "msfa/lfo.h"
#include "msfa/controllers.h"
#include "msfa/dx7note.h"

namespace YSE {
  namespace SYNTH {

    namespace msfa = ::YSE::DSP::msfa;

    // Convert the FM core's fixed-point output to float. MSFA maps a note's
    // int32 sample to a signed 16-bit value by `(sample >> 4) >> 9` with full
    // scale at 1<<24, i.e. 1<<28 in the raw domain maps to unity.
    static const Flt kOutputScale = 1.0f / static_cast<Flt>(1 << 28);

    // Raw-domain peak below which a releasing voice is considered silent. The
    // envelopes decay toward zero after key-up, so a couple of consecutive
    // quiet blocks means the release tail has finished.
    static const int32_t kSilenceThreshold = 512;
    static const int kQuietBlocksToStop = 2;

    // Semitones that the core bends for a full turn of the wheel, and the most turns
    // that it is given: 96 semitones.
    static const Flt kCoreBendRange = 3.f;
    static const int kMostBendTurns = 32;

    // ─── one-time, rate-dependent global table init ──────────────────────────
    // The MSFA sine / exp2 tables are rate-independent; the freqlut, LFO and
    // pitch-envelope tables depend on the sample rate. Built once per rate on
    // the setup thread (never the audio thread) — voices are cloned there after
    // the device has locked SAMPLERATE. Guarded by a mutex because the prototype
    // may be constructed on a different (non-audio) thread than the clones.
    static void ensureTablesInited() {
      static std::mutex mutex;
      static double initedRate = 0.0;
      std::lock_guard<std::mutex> lock(mutex);
      const double sr = static_cast<double>(SAMPLERATE);
      if (initedRate == sr) return;
      msfa::Sin::init();
      msfa::Exp2::init();
      msfa::Freqlut::init(sr);
      msfa::Lfo::init(sr);
      msfa::PitchEnv::init(sr);
      initedRate = sr;
    }

    // ─── PIMPL audio-thread state ────────────────────────────────────────────
    struct fmVoiceState {
      // The core has no constructors, and a new note does not set all of its state (the
      // phase of an LFO without sync goes on): the braces zero it. (#1608)
      msfa::Dx7Note note{};
      msfa::Lfo lfo{};
      msfa::Controllers ctrls{};
      int32_t scratch[64];
      int scratchPos = 64; // >= 64 forces a refill on the first sample
      enum Phase { IDLE, PLAYING, RELEASING } phase = IDLE;
      int quietBlocks = 0;
      SOUND_STATUS settleStatus = SS_STOPPED;
      // The note the core plays: its key there, and the pitch that belongs to it.
      int coreNote = 69;
      Flt startHz = 440.f;

      fmVoiceState() {
        for (int i = 0; i < 129; i++)
          ctrls.values_[i] = 0;
        ctrls.values_[msfa::kControllerPitch] = 0x2000; // pitch-wheel centre
        for (int i = 0; i < 64; i++)
          scratch[i] = 0;
      }
    };

    // ─── fmVoice ─────────────────────────────────────────────────────────────

    fmVoice::fmVoice(int outputChannels)
      : dspVoice(outputChannels),
        params(std::make_shared<fmPatch>(fmPatch::sine())),
        state(std::make_unique<fmVoiceState>()) {
      ensureTablesInited();
    }

    fmVoice::fmVoice(const fmVoice& other)
      : dspVoice(other),
        params(other.params), // share the patch — all voices track one sound
        state(std::make_unique<fmVoiceState>()) {
      ensureTablesInited();
    }

    fmVoice::~fmVoice() = default;

    dspVoice* fmVoice::clone() {
      return new fmVoice(*this);
    }

    bool fmVoice::restarts() const {
      return state->note.algorithm() == static_cast<int>(params->limited().algorithm);
    }

    void fmVoice::startNote(bool goesOn) {
      // All that the core gets comes from here: these values are in range. (#1610)
      char unpacked[156];
      params->toUnpacked(unpacked);

      // MIDI note number: the base stores frequency as Hz, so round-trip it
      // back to a note number and apply the patch transpose (24 = no shift).
      // A glide starts somewhere else: transpose() does that.
      state->startHz = getNoteFrequency();
      int midinote = static_cast<int>(std::lround(DSP::FreqToMidi(state->startHz)));
      midinote += static_cast<int>(unpacked[144]) - 24;
      if (midinote < 0) midinote = 0;
      if (midinote > 127) midinote = 127;
      state->coreNote = midinote;

      int velocity = static_cast<int>(std::lround(getVelocity() * 127.f));
      if (velocity < 0) velocity = 0;
      if (velocity > 127) velocity = 127;

      if (goesOn) {
        state->note.restart(unpacked, midinote, velocity);
      } else {
        state->note.init(unpacked, midinote, velocity);
        state->scratchPos = 64; // force a fresh core block
      }

      // LFO parameter block: {speed, delay, pmd, amd, sync, waveform}.
      state->lfo.reset(unpacked + 137);
      state->lfo.keydown();
    }

    void fmVoice::transpose(Flt where) {
      const Flt from = getFrequency();
      const Flt to = getNextFrequency();
      Flt octaves = 0.f;
      if (from > 0.f && to > 0.f && state->startHz > 0.f) {
        if (from != state->startHz) octaves = std::log2(from / state->startHz);
        if (to != from) octaves += where * std::log2(to / from);
      }
      // The keys of the core go no further than 0..127, as in startNote().
      const Flt low = static_cast<Flt>(-state->coreNote) / 12.f;
      const Flt high = static_cast<Flt>(127 - state->coreNote) / 12.f;
      octaves = octaves < low ? low : octaves > high ? high : octaves;
      state->note.transpose(static_cast<int32_t>(std::lround(octaves * 16777216.f)));
    }

    void fmVoice::process(SOUND_STATUS& intent) {
      if (samples.empty()) return; // degenerate 0-channel voice
      const UInt n = samples[0].getLength();
      fmVoiceState& s = *state;

      // ---- lifecycle / gates -------------------------------------------------
      if (intent == SS_WANTSTOPLAY || intent == SS_WANTSTORESTART) {
        startNote(intent == SS_WANTSTORESTART && s.phase != fmVoiceState::IDLE);
        s.phase = fmVoiceState::PLAYING;
        intent = SS_PLAYING;
      } else if (intent == SS_WANTSTOSTOP || intent == SS_WANTSTOPAUSE) {
        const SOUND_STATUS settled = (intent == SS_WANTSTOPAUSE) ? SS_PAUSED : SS_STOPPED;
        if (s.phase == fmVoiceState::IDLE) {
          // Released before it ever attacked — nothing is sounding.
          intent = settled;
          for (UInt ch = 0; ch < samples.size(); ch++)
            samples[ch] = 0.f;
          return;
        }
        if (s.phase != fmVoiceState::RELEASING) {
          s.note.keyup();
          s.phase = fmVoiceState::RELEASING;
          s.settleStatus = settled;
          s.quietBlocks = 0;
        }
      } else if (intent == SS_PLAYING || intent == SS_PLAYING_FULL_VOLUME) {
        // keep rendering
      } else {
        // SS_STOPPED / SS_PAUSED: emit silence.
        for (UInt ch = 0; ch < samples.size(); ch++)
          samples[ch] = 0.f;
        return;
      }

      // Deliver the channel pitch-wheel (±1 → ±8192 around the 0x2000 centre;
      // the core maps this to a hardcoded ±3-semitone bend). With a bend range it
      // goes past the 14 bits of a wheel, which the core takes too (#1591).
      const bool ranged = hasPitchBendRange();
      const Flt turns = ranged ? getPitchBend() / kCoreBendRange : getPitchWheel();
      const int most = ranged ? kMostBendTurns * 0x2000 : 0x2000;
      const int pb = std::clamp(static_cast<int>(std::lround(turns * 8192.f)), -most, most - 1);
      s.ctrls.values_[msfa::kControllerPitch] = 0x2000 + pb;

      // ---- per-sample render -------------------------------------------------
      Flt* out = samples[0].getPtr();
      int32_t blockMax = 0;
      for (UInt i = 0; i < n; i++) {
        if (s.scratchPos >= 64) {
          int32_t lfoVal = s.lfo.getsample();
          int32_t lfoDelay = s.lfo.getdelay();
          for (int k = 0; k < 64; k++)
            s.scratch[k] = 0;
          transpose(static_cast<Flt>(i + 32) / static_cast<Flt>(n));
          s.note.compute(s.scratch, lfoVal, lfoDelay, &s.ctrls);
          s.scratchPos = 0;
        }
        int32_t raw = s.scratch[s.scratchPos++];
        int32_t mag = raw < 0 ? -raw : raw;
        if (mag > blockMax) blockMax = mag;
        out[i] = static_cast<Flt>(raw) * kOutputScale;
      }

      // Mirror the mono voice signal to any extra output channels.
      for (UInt ch = 1; ch < samples.size(); ch++)
        samples[ch] = samples[0];

      // Release tail finished (envelopes decayed to silence) — free the slot.
      if (s.phase == fmVoiceState::RELEASING) {
        if (blockMax < kSilenceThreshold) {
          if (++s.quietBlocks >= kQuietBlocksToStop) {
            intent = s.settleStatus;
            s.phase = fmVoiceState::IDLE;
          }
        } else {
          s.quietBlocks = 0;
        }
      }
    }

  } // namespace SYNTH
} // namespace YSE
