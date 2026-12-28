/*
  ==============================================================================

    sineVoice.cpp
    Reference sine + ADSR voice — see sineVoice.hpp and
    docs/design/synth_core.md §3.

  ==============================================================================
*/

#include "sineVoice.hpp"

#include <cmath>

namespace YSE {
  namespace SYNTH {

    // Bend range of the reference voice on a channel that has none, in semitones
    // per unit of wheel deflection. ±1.0 wheel → ±2 semitones — the conventional
    // default (§5 recommends this for built-in voices; the core does not enforce it).
    static const Flt kBendRangeSemitones = 2.f;

    // Length of the flat sustain plateau built into the envelope, in seconds.
    // The ADSRenvelope holds sustain by looping this constant-value region
    // (ADSRenvelope::RESUME), so it only needs to be long enough to contain a
    // handful of samples; the exact value is inaudible.
    static const Flt kSustainHold = 0.05f;

    // Smallest legal segment duration. Two envelope breakpoints sharing the
    // same time would make ADSRenvelope::generate() divide by a zero-length
    // segment, so every duration is clamped to this floor.
    static const Flt kMinSegment = 1e-4f;

    static inline Flt clampMin(Flt v, Flt lo) {
      return v < lo ? lo : v;
    }

    sineVoice::sineVoice(int outputChannels)
      : dspVoice(outputChannels),
        _attack(0.01f),
        _decay(0.05f),
        _sustainLevel(0.7f),
        _release(0.1f),
        phase(IDLE) {
      buildEnvelope();
    }

    sineVoice::sineVoice(const sineVoice& other)
      : dspVoice(other),
        _attack(other._attack),
        _decay(other._decay),
        _sustainLevel(other._sustainLevel),
        _release(other._release),
        phase(IDLE) {
      // Build a fresh envelope rather than copy the prototype's: ADSRenvelope
      // holds raw pointers into its own storage, so a copy would alias the
      // original. Rebuilding keeps a clone's state fully independent.
      buildEnvelope();
    }

    void sineVoice::buildEnvelope() {
      const Flt a = clampMin(_attack, kMinSegment);
      const Flt d = clampMin(_decay, kMinSegment);
      const Flt r = clampMin(_release, kMinSegment);
      Flt s = _sustainLevel;
      if (s < 0.f) s = 0.f;
      if (s > 1.f) s = 1.f;

      // Fresh envelope on the heap: each rebuild replaces the previous one, so
      // breakpoints never accumulate and the raw pointers ADSRenvelope keeps
      // stay valid for exactly this instance's lifetime. Off the audio thread.
      auto fresh = std::make_unique<DSP::ADSRenvelope>();
      fresh->addPoint({0.f, 0.f, 1.f}); // start silent
      fresh->addPoint({a, 1.f, 1.f}); // attack -> peak
      fresh->addPoint({a + d, s, 1.f, /*loopStart*/ true}); // decay -> sustain
      fresh->addPoint({a + d + kSustainHold, s, 1.f, // sustain plateau
                       /*loopStart*/ false, /*loopEnd*/ true});
      fresh->addPoint({a + d + kSustainHold + r, 0.f, 1.f}); // release -> silent
      fresh->generate();
      env = std::move(fresh);
    }

    sineVoice& sineVoice::attack(Flt seconds) {
      _attack = seconds;
      buildEnvelope();
      return *this;
    }

    sineVoice& sineVoice::decay(Flt seconds) {
      _decay = seconds;
      buildEnvelope();
      return *this;
    }

    sineVoice& sineVoice::sustain(Flt level) {
      _sustainLevel = level;
      buildEnvelope();
      return *this;
    }

    sineVoice& sineVoice::release(Flt seconds) {
      _release = seconds;
      buildEnvelope();
      return *this;
    }

    dspVoice* sineVoice::clone() {
      return new sineVoice(*this);
    }

    DSP::buffer& sineVoice::slideFrom(Flt freq, Flt ratio) {
      const UInt length = sliding.getLength();
      const Flt step = std::pow(ratio, 1.f / static_cast<Flt>(length));
      for (UInt i = 0; i < length; i++) {
        sliding.getPtr()[i] = freq;
        freq *= step;
      }
      return sliding;
    }

    void sineVoice::process(SOUND_STATUS& intent) {
      DSP::ADSRenvelope::STATE estate;

      const bool goesOn = intent == SS_WANTSTORESTART && phase != IDLE;
      if (goesOn) {
        // The next note of a mono line: the attack from the level it has, while the
        // oscillator goes on.
        env->restart();
        estate = DSP::ADSRenvelope::RESUME;
        phase = PLAYING;
        intent = SS_PLAYING;
      } else if (intent == SS_WANTSTOPLAY || intent == SS_WANTSTORESTART) {
        // Note start: restart the oscillator and the envelope.
        osc.reset();
        estate = DSP::ADSRenvelope::ATTACK;
        phase = PLAYING;
        intent = SS_PLAYING;
      } else if (intent == SS_WANTSTOSTOP || intent == SS_WANTSTOPAUSE) {
        if (phase == IDLE) {
          // Released before it ever attacked. The synth starts every note first
          // (issue #1488); another driver may not. Nothing is sounding, so settle
          // at once: driving the envelope's RELEASE here would read its phase
          // pointer before ATTACK ever primed it.
          intent = (intent == SS_WANTSTOPAUSE) ? SS_PAUSED : SS_STOPPED;
          for (UInt i = 0; i < samples.size(); i++)
            samples[i] = 0.f;
          return;
        }
        // Note off: take the release transition once, then let it tail out.
        if (phase != RELEASING) {
          estate = DSP::ADSRenvelope::RELEASE;
          phase = RELEASING;
        } else {
          estate = DSP::ADSRenvelope::RESUME;
        }
      } else if (intent == SS_PLAYING || intent == SS_PLAYING_FULL_VOLUME) {
        // Sustaining: RESUME loops the envelope's sustain plateau.
        estate = DSP::ADSRenvelope::RESUME;
      } else {
        // SS_STOPPED / SS_PAUSED: emit silence.
        for (UInt i = 0; i < samples.size(); i++)
          samples[i] = 0.f;
        return;
      }

      const Flt vel = getVelocity();

      // Apply the channel pitch wheel (delivered by the keyboard state machine,
      // §5) as an exponential frequency ratio: value 0 leaves the note in tune,
      // others shift it by that many semitones. Read once per block — cheap and
      // allocation-free.
      const Flt bend = getPitchBend(kBendRangeSemitones);
      Flt freq = getFrequency();
      const Flt next = getNextFrequency();
      const Flt slide = next == freq ? 1.f : next / freq;
      if (bend != 0.f) {
        freq *= std::exp2(bend / 12.f);
      }

      DSP::buffer& amp = (*env)(estate);
      if (goesOn) {
        // To the new velocity within this block.
        const Flt step = (vel - level) / static_cast<Flt>(amp.getLength());
        Flt gain = level;
        for (UInt i = 0; i < amp.getLength(); i++)
          amp.getPtr()[i] *= gain += step;
      }

      // In a glide the pitch moves on every sample, in a straight line.
      DSP::buffer& sig = slide == 1.f ? osc(freq) : osc(slideFrom(freq, slide));

      for (UInt i = 0; i < samples.size(); i++) {
        samples[i] = sig;
        samples[i] *= amp;
        if (!goesOn) samples[i] *= vel;
      }
      level = vel;

      // The release tail has fully decayed — hand the slot back to the engine.
      if (phase == RELEASING && env->isAtEnd()) {
        intent = SS_STOPPED;
        phase = IDLE;
      }
    }

  } // namespace SYNTH
} // namespace YSE
