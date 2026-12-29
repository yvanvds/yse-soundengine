/*
  ==============================================================================

    wavetableOscillator.cpp
    See wavetableOscillator.hpp.

  ==============================================================================
*/

#include "wavetableOscillator.hpp"

#include <algorithm>
#include <cmath>
#include <memory>
#include <utility>

#include "phaseStep.hpp"

namespace YSE {
  namespace DSP {

    namespace {

      constexpr Dbl PI = 3.14159265358979323846;
      constexpr Flt RAMP = 128.f; // samples to a new position, amount or phase
      constexpr UInt FADE = 512; // samples to a new set

      // A version fades out from 1 / 1.1 of the speed at which its highest partial is at half
      // the sample rate. What it then loses is above 10 kHz at 44.1 kHz.
      constexpr Flt FULL = 1.f / 1.1f;

      constexpr Dbl BEND_POLE = 0.7;
      constexpr Dbl SYNC_REPEATS = 7.0; // more than one, at an amount of 1
      constexpr Flt SYNC_WINDOW = 0.25f; // the amount from which its window is complete

      // How long the speed of the phase input counts after a peak: longer than between two
      // peaks of a modulator that can be heard.
      constexpr Dbl SPEED_SECONDS = 0.005;

      Flt Held(Flt value) {
        return std::clamp(value, 0.f, 1.f); // lets NaN through, which the ramp skips
      }

      // At `value` and at rest.
      void Settle(rampSmooth::state& ramp, Flt value) {
        ramp = rampSmooth::state();
        if (!std::isfinite(value)) return;
        ramp.current = static_cast<Dbl>(value);
        ramp.target = value;
      }

      Flt Next(rampSmooth::state& ramp, Flt value) {
        return rampSmooth::Advance(ramp, value, RAMP, RAMP);
      }

      // In cycles for each sample, held to half a cycle.
      Dbl Step(Flt hertz, Dbl perHertz) {
        const Dbl step = static_cast<Dbl>(hertz) * perHertz;
        return std::isnan(step) ? 0.0 : std::clamp(step, -0.5, 0.5);
      }

    } // namespace

    // ─── control threads ──────────────────────────────────────────────────────────

    wavetableOscillator::wavetableOscillator(wavetableSet::pointer set)
      : output(STANDARD_BUFFERSIZE) {
      output = 0.f;
      if (set != nullptr) this->set(std::move(set));
    }

    wavetableOscillator::wavetableOscillator(const wavetableOscillator& other)
      : hertz(other.hertz),
        positionNumber(other.positionNumber),
        phaseNumber(other.phaseNumber),
        amountNumber(other.amountNumber),
        shape(other.shape),
        running(other.running),
        output(STANDARD_BUFFERSIZE) {
      output = 0.f;
      set(other.set());
    }

    wavetableOscillator::~wavetableOscillator() {
      // The handoff frees the others.
      delete current; // NOLINT(cppcoreguidelines-owning-memory)
      delete previous; // NOLINT(cppcoreguidelines-owning-memory)
    }

    void wavetableOscillator::set(wavetableSet::pointer next) {
      auto made = std::make_unique<holder>();
      made->set = next;
      const std::lock_guard<std::mutex> lock(edit);
      given = std::move(next);
      handoff.publish(std::move(made));
    }

    wavetableSet::pointer wavetableOscillator::set() const {
      const std::lock_guard<std::mutex> lock(edit);
      return given;
    }

    void wavetableOscillator::collect() {
      const std::lock_guard<std::mutex> lock(edit);
      handoff.collect();
    }

    // ─── settings ─────────────────────────────────────────────────────────────────

    wavetableOscillator& wavetableOscillator::frequency(Flt value) {
      if (std::isfinite(value)) hertz = value;
      return *this;
    }

    wavetableOscillator& wavetableOscillator::position(Flt place) {
      if (std::isfinite(place)) positionNumber = Held(place);
      return *this;
    }

    wavetableOscillator& wavetableOscillator::phase(Flt cycles) {
      if (std::isfinite(cycles)) phaseNumber = cycles;
      return *this;
    }

    wavetableOscillator& wavetableOscillator::warp(WARP which) {
      if (which >= NONE && which <= PHASE) shape = which;
      return *this;
    }

    wavetableOscillator& wavetableOscillator::amount(Flt strength) {
      if (std::isfinite(strength)) amountNumber = Held(strength);
      return *this;
    }

    wavetableOscillator& wavetableOscillator::reset(Flt startPhase) {
      running = std::isfinite(startPhase) ? phaseStep::Wrap(static_cast<Dbl>(startPhase)) : 0.0;
      fresh = true;
      return *this;
    }

    // ─── the block ────────────────────────────────────────────────────────────────

    void wavetableOscillator::Take() {
      if (fresh && fading > 0) {
        handoff.retire(previous);
        previous = nullptr;
        fading = 0;
      }
      if (fading > 0) return; // one fade at a time
      holder* next = handoff.take();
      if (next == nullptr) return;
      if (fresh) {
        handoff.retire(current);
      } else {
        previous = current;
        fading = FADE;
      }
      current = next;
    }

    void wavetableOscillator::fit::Follow(Dbl speed) {
      // The highest partial of a version against half the sample rate.
      const auto load = [speed](UInt which) { return speed * static_cast<Dbl>(2048U >> which); };
      while (version < wavetableSet::VERSIONS && load(version) > 1.0)
        ++version;
      while (version > 0 && load(version - 1) <= 1.0)
        --version;
      const Flt at = version < wavetableSet::VERSIONS ? static_cast<Flt>(load(version)) : 0.f;
      share = at <= FULL ? 1.f : (1.f - at) / (1.f - FULL);
    }

    // Where the cycle is read when the phase is `at`. Returns how many taps there are.
    UInt wavetableOscillator::Warp(Dbl at, Flt strength, tapPair& taps) const {
      taps[0] = {at, 1.f, 1.0};
      if (strength <= 0.f) return 1; // exactly the cycle as it is
      const auto a = static_cast<Dbl>(strength);
      switch (shape) {
      case BEND: {
        // The phase of an allpass filter of the first order. That is smooth, and what it makes
        // of a sine falls by the same factor from each partial to the next. It is fastest a
        // quarter into the cycle, and shifted to begin and end where the cycle does.
        const Dbl pole = a * BEND_POLE;
        const Dbl angle = 2.0 * PI * at - 0.5 * PI;
        const Dbl bent =
            std::atan(pole * std::sin(angle) / (1.0 - pole * std::cos(angle))) + std::atan(pole);
        taps[0].phase = phaseStep::Wrap(at + bent / PI);
        taps[0].speed = (1.0 + pole) / (1.0 - pole);
        return 1;
      }
      case SYNC: {
        const Dbl repeats = 1.0 + a * SYNC_REPEATS;
        const Dbl window = std::min(1.0, a / static_cast<Dbl>(SYNC_WINDOW));
        const Dbl gain = 1.0 - window * 0.5 * (1.0 + std::cos(2.0 * PI * at));
        taps[0] = {phaseStep::Wrap(at * repeats), static_cast<Flt>(gain), repeats};
        // Until the window goes to zero, the end of the period fades to what comes before the
        // next one, so there is no jump either.
        const Dbl end = 0.5 * (1.0 - window);
        if (at <= 1.0 - end) return 1;
        const Dbl out = 0.5 * (1.0 + std::cos(PI * (at - 1.0 + end) / end));
        taps[1] = {phaseStep::Wrap((at - 1.0) * repeats), static_cast<Flt>(gain * (1.0 - out)),
                   repeats};
        taps[0].gain = static_cast<Flt>(gain * out);
        return 2;
      }
      case MIRROR:
        // Turns around smoothly, as a corner would make high partials.
        taps[0].gain = 1.f - strength;
        taps[1] = {phaseStep::Wrap(0.5 - 0.5 * std::cos(2.0 * PI * at)), strength, PI};
        return 2;
      default:
        return 1;
      }
    }

    Flt wavetableOscillator::Read(const holder* from, const fit& versions, Flt place,
                                  Dbl at) const {
      if (from == nullptr || from->set == nullptr) return 0.f;
      const wavetableSet& set = *from->set;
      const Flt where = place * static_cast<Flt>(set.frames() - 1);
      const auto frame = static_cast<UInt>(where);
      const Flt between = where - static_cast<Flt>(frame);
      const auto version = [&](UInt which) {
        const Flt first = set.value(frame, which, at);
        return between > 0.f ? first + between * (set.value(frame + 1, which, at) - first) : first;
      };
      const Flt sample = version(versions.version);
      if (versions.share >= 1.f) return sample;
      const Flt duller = version(versions.version + 1);
      return duller + versions.share * (sample - duller);
    }

    buffer& wavetableOscillator::operator()(UInt length, buffer* frequencySignal,
                                            buffer* positionSignal, buffer* amountSignal,
                                            buffer* phaseSignal) {
      length = std::min(length, STANDARD_BUFFERSIZE);
      for (buffer* const signal : {frequencySignal, positionSignal, amountSignal, phaseSignal})
        if (signal != nullptr) length = std::min(length, signal->getLength());
      if (output.getLength() != length) output.resize(length); // it only gets shorter
      if (length == 0) return output;
      Take();

      const UInt rate = SAMPLERATE;
      const Dbl perHertz = rate > 0 ? 1.0 / static_cast<Dbl>(rate) : 0.0;
      if (rate != speedFallRate) {
        speedFallRate = rate;
        speedFall = std::exp(-perHertz / SPEED_SECONDS);
      }
      const Flt* frequencies = frequencySignal != nullptr ? frequencySignal->getPtr() : nullptr;
      const Flt* positions = positionSignal != nullptr ? positionSignal->getPtr() : nullptr;
      const Flt* amounts = amountSignal != nullptr ? amountSignal->getPtr() : nullptr;
      const Flt* phases = phaseSignal != nullptr ? phaseSignal->getPtr() : nullptr;

      const bool starting = std::exchange(fresh, false);
      if (starting) {
        Settle(positionRamp, positions != nullptr ? Held(positions[0]) : positionNumber);
        Settle(amountRamp, amounts != nullptr ? Held(amounts[0]) : amountNumber);
        Settle(phaseRamp, phases != nullptr ? phases[0] : phaseNumber);
        offsetSpeed = 0.0;
      }

      tapPair taps;
      Flt* out = output.getPtr();
      for (UInt i = 0; i < length; ++i) {
        const Flt place =
            Next(positionRamp, positions != nullptr ? Held(positions[i]) : positionNumber);
        const Flt strength = Next(amountRamp, amounts != nullptr ? Held(amounts[i]) : amountNumber);
        if (phases == nullptr)
          Next(phaseRamp, phaseNumber);
        else if (std::isfinite(phases[i]))
          Settle(phaseRamp, phases[i]); // so that a number goes on from here
        Dbl offset = phaseRamp.current;
        if (shape == PHASE) offset *= static_cast<Dbl>(strength);

        // How fast the phase goes. A jump by a whole number of cycles is none.
        if (starting && i == 0) lastOffset = offset;
        Dbl moved = offset - std::exchange(lastOffset, offset);
        moved -= std::nearbyint(moved);
        offsetSpeed = std::max(std::fabs(moved), offsetSpeed * speedFall);
        const Dbl step = Step(frequencies != nullptr ? frequencies[i] : hertz, perHertz);
        const Dbl speed = std::fabs(step) + offsetSpeed;

        const UInt count = Warp(phaseStep::Wrap(running + offset), strength, taps);
        Flt sample = 0.f;
        Flt old = 0.f;
        for (UInt t = 0; t < count; ++t) {
          fits[t].Follow(speed * taps[t].speed);
          sample += taps[t].gain * Read(current, fits[t], place, taps[t].phase);
          if (fading > 0) old += taps[t].gain * Read(previous, fits[t], place, taps[t].phase);
        }
        if (fading > 0) {
          sample += static_cast<Flt>(fading) / static_cast<Flt>(FADE + 1) * (old - sample);
          if (--fading == 0) {
            handoff.retire(previous);
            previous = nullptr;
          }
        }
        out[i] = sample;
        running = phaseStep::Wrap(running + step);
      }
      return output;
    }

  } // namespace DSP
} // namespace YSE
