/*
  ==============================================================================

    panner.cpp
    Reusable per-source spatialization component — see panner.hpp and
    docs/design/per_note_positioning.md §6 (issue #169).

    The static helpers below are lifted VERBATIM from
    SOUND::implementationObject so the sound path (which now forwards to them)
    and the per-voice synth panner share one implementation and stay
    bit-identical. Do not "clean up" the arithmetic here without re-checking the
    #202/#204/#207/#208/#210/#212/#213 bit-exactness tests.

    NB: the math calls are qualified to the GLOBAL scope (::pow / ::sqrt / ::cos
    / ::atan2). Unqualified, they would resolve to the YSE::DSP::pow / ::sqrt /
    ::cos math-object CLASSES that live in this namespace. The global functions
    are exactly the ones the sound path (namespace YSE::SOUND, which has no such
    classes) resolves to, so the arithmetic stays bit-identical.

  ==============================================================================
*/

#include "panner.hpp"

#include "../internalHeaders.h"

#include <algorithm>
#include <cassert>
#include <cmath>

namespace YSE {
  namespace DSP {

    namespace {
      // Default rolloff-start radius for a per-voice panner. Matches the sound's
      // default `size` (soundImplementation.cpp ctor) so a voice at a given
      // distance rolls off exactly like a sound would.
      const Flt kDefaultSize = 1.0f;
    } // namespace

    panner::panner()
      : numOutputs(0),
        realSpeakers(0),
        srcChannels(0),
        lastPosition(0.f),
        lastListener(0.f),
        lastForward(0.f),
        lastRolloff(1.f),
        haveLastPosition(false),
        lastRelative(false),
        distance(0.f),
        angle(0.f),
        horizFraction(1.f),
        size(kDefaultSize),
        gainDirty(true) {}

    // ---- pure spatialization math (verbatim from SOUND::implementationObject) --

    Flt panner::computePanRatio(Flt initGain, Flt power, UInt speakerCount) {
      constexpr Flt minPower = 1e-9f;
      if (speakerCount == 0) return 0.f;
      if (!(power > minPower)) return 1.f / static_cast<Flt>(speakerCount);
      // Trivial squaring: initGain * initGain instead of a double ::pow(initGain, 2)
      // (#214). This is the per-speaker "ratio loop" squaring the issue calls out;
      // it moved here from SOUND::implementationObject when #169 consolidated the
      // panner math into this shared helper.
      return initGain * initGain / power;
    }

    Flt panner::computeSourceAngle(bool relative, const Pos& dir, const Pos& listenerForward) {
      Flt a = static_cast<Flt>(::atan2(dir.x, dir.z));
      if (!relative) {
        a -= static_cast<Flt>(::atan2(listenerForward.x, listenerForward.z));
      }
      while (a > Pi)
        a -= Pi2;
      while (a < -Pi)
        a += Pi2;
      return a;
    }

    Flt panner::computeHorizontalFraction(const Pos& dir) {
      Flt horiz = static_cast<Flt>(::sqrt(dir.x * dir.x + dir.z * dir.z));
      Flt total = static_cast<Flt>(::sqrt(dir.x * dir.x + dir.y * dir.y + dir.z * dir.z));
      constexpr Flt minTotal = 1e-9f;
      if (total < minTotal) return 1.f;
      return horiz / total;
    }

    Flt panner::computeSpeakerOverlap(Flt angleA, Flt angleB) {
      return (1 + ::cos(angleA - angleB)) * 0.5f;
    }

    Pos panner::computeVelocity(const Pos& newPos, const Pos& lastPos, Flt delta,
                                const Pos& previous) {
      // Written as `!(delta > 0)` on purpose: that is also false for a NaN
      // delta, where every ordinary comparison would let it through (#660).
      if (!(delta > 0.f)) return previous;
      return (newPos - lastPos) * (1.f / delta);
    }

    Flt panner::computeDopplerRatio(const Pos& sourceVel, const Pos& listenerVel, const Pos& dist,
                                    Flt dopplerScale) {
      constexpr Flt speedOfSound = 344.0f; // m/s, dry air ~20C
      constexpr Flt minRatio = 0.25f;
      constexpr Flt maxRatio = 4.0f;

      Pos d = dist; // local copy: Pos::length() is non-const
      Flt len = d.length();
      if (len == 0.f) return 1.0f;

      Flt rSource = Dot(sourceVel, d) / len;
      Flt rList = Dot(listenerVel, d) / len;

      Flt denom = speedOfSound + rSource;
      if (denom <= 0.f) return maxRatio;
      Flt ratio = (speedOfSound + rList) / denom;

      ratio = 1.0f + (ratio - 1.0f) * dopplerScale;

      Clamp(ratio, minRatio, maxRatio);
      // Every guard above is an ordinary comparison, so a non-finite input (a
      // NaN velocity, a NaN source position) is false for all of them and would
      // sail through as the ratio. Downstream that becomes the playback rate,
      // and abstractSoundFile::read()'s `pos += speed` latches the playhead at
      // NaN permanently — its own recalibration checks are comparisons too.
      // Fall back to "no shift" rather than poisoning the audio path (#660).
      if (!std::isfinite(ratio)) return 1.0f;
      return ratio;
    }

    Flt panner::computeVirtualDist(Flt distance, Flt size, Flt volume) {
      Flt effectiveDist = distance - size;
      if (effectiveDist < 0) effectiveDist = 0;

      constexpr Flt minVolume = 0.0001f;
      if (volume < minVolume) volume = minVolume;
      return effectiveDist / volume;
    }

    void panner::gainAccumulate(const Flt* src, const Flt* fader, Flt* dest, UInt length,
                                Flt& lastGain, Flt finalGain) {
      if (lastGain == finalGain) {
        for (UInt i = 0; i < length; i++) {
          Flt v = src[i] * finalGain;
          v *= fader[i];
          dest[i] += v;
        }
        return;
      }

      Flt rampLen = 50;
      Clamp(rampLen, 1.f, static_cast<Flt>(length));
      Flt step = (finalGain - lastGain) / rampLen;
      Flt multiplier = lastGain;
      UInt i = 0;
      UInt ramp = static_cast<UInt>(rampLen);
      for (; i < ramp; i++) {
        Flt v = src[i] * multiplier;
        v *= fader[i];
        dest[i] += v;
        multiplier += step;
      }
      for (; i < length; i++) {
        Flt v = src[i] * finalGain;
        v *= fader[i];
        dest[i] += v;
      }
      lastGain = finalGain;
    }

    // ---- per-instance per-voice panner --------------------------------------

    UInt panner::widthOf(const CHANNEL::outputLayout& layout) {
      // No device geometry (headless / pre-init): fall back to a single centred
      // speaker so the panner degenerates to a mono passthrough (finalGain 1 at
      // the origin) instead of producing an empty, silent bed.
      return std::max<UInt>(1, static_cast<UInt>(layout.outputs.size()));
    }

    void panner::resize(UInt sourceChannels) {
      const CHANNEL::outputLayout& layout = CHANNEL::Manager().getLayout();
      srcChannels = sourceChannels;
      numOutputs = 0; // so that all is made anew
      lastGain.clear();
      prepareLayout(layout);
      takeLayout(layout);
    }

    void panner::prepareLayout(const CHANNEL::outputLayout& layout) {
      const UInt width = widthOf(layout);
      if (numOutputs == width) return;
      next.spkAngle.resize(width);
      next.spkEffective.resize(width);
      next.spkIsLFE.resize(width);
      for (auto* gains : {&next.finalGainCache, &next.lastGain}) {
        gains->resize(width);
        for (auto& perSource : *gains)
          perSource.resize(srcChannels);
      }
      next.initGainScratch.resize(width);
    }

    void panner::takeLayout(const CHANNEL::outputLayout& layout) {
      const UInt width = widthOf(layout);
      if (numOutputs != width) {
        assert(next.lastGain.size() == width);
        for (std::size_t j = 0; j < width; ++j) {
          if (j < lastGain.size()) {
            std::copy(lastGain[j].begin(), lastGain[j].end(), next.lastGain[j].begin());
          } else {
            std::fill(next.lastGain[j].begin(), next.lastGain[j].end(), 0.f);
          }
        }
        spkAngle.swap(next.spkAngle);
        spkEffective.swap(next.spkEffective);
        spkIsLFE.swap(next.spkIsLFE);
        finalGainCache.swap(next.finalGainCache);
        lastGain.swap(next.lastGain);
        initGainScratch.swap(next.initGainScratch);
        numOutputs = width;
      }

      realSpeakers = 0;
      for (UInt i = 0; i < width; i++) {
        const CHANNEL::output speaker =
            layout.outputs.empty() ? CHANNEL::output() : layout.outputs[i];
        spkAngle[i] = speaker.angle;
        spkEffective[i] = speaker.effective;
        spkIsLFE[i] = speaker.isLFE;
        if (!speaker.isLFE) realSpeakers++;
      }

      gainDirty = true;
      haveLastPosition = false;
    }

    void panner::reset() {
      snap = true;
      gainDirty = true;
      haveLastPosition = false;
    }

    void panner::update(const Pos& position, bool relative) {
      if (numOutputs == 0) return; // not sized yet

      // A relative voice is in the frame of the listener: where that is and looks
      // does not matter.
      const Pos newPos = position * INTERNAL::Settings().distanceFactor;
      const Pos listener = relative ? Pos(0) : INTERNAL::ListenerImpl().newPos;
      const Pos listenerForward = relative ? Pos(0) : INTERNAL::ListenerImpl().forward.load();
      const Flt rolloff = INTERNAL::Settings().rolloffScale;

      // Only recompute when the pan inputs actually changed — while the voice and
      // the listener stay where they are, the cache is good (issue #212
      // amortization). All that the gains are made from is compared, so a held
      // note follows the listener too (issue #1653).
      if (haveLastPosition && newPos == lastPosition && relative == lastRelative &&
          listener == lastListener && listenerForward == lastForward && rolloff == lastRolloff) {
        return;
      }
      lastPosition = newPos;
      lastRelative = relative;
      lastListener = listener;
      lastForward = listenerForward;
      lastRolloff = rolloff;
      haveLastPosition = true;

      distance = Dist(newPos, listener);
      const Pos dir = newPos - listener;
      angle = computeSourceAngle(relative, dir, listenerForward);
      horizFraction = computeHorizontalFraction(dir);

      gainDirty = true;
    }

    void panner::computeFinalGains() {
#ifdef _MSC_VER
#pragma warning(disable : 4258)
#endif
      // Rolloff attenuation depends only on distance/size/rolloffScale; hoisted
      // out of the source-channel loop exactly like the sound path.
      Flt dist = distance - size;
      if (dist < 0) dist = 0;
      // std::pow with an Flt (float) exponent selects the single-precision
      // overload; the bare ::pow would promote the args to double (#341, sibling
      // of #214 which made the same change in the sound path). dist and
      // rolloffScale are both Flt, so this is a genuine powf, computed once per
      // gain recompute (this whole function only runs when gainDirty).
      Flt correctPower = 1 / std::pow(dist, (2 * lastRolloff));
      if (correctPower > 1) correctPower = 1;

      for (UInt x = 0; x < srcChannels; x++) {
        // A source has one position and no multichannel spread term
        // (spread == 0 -> spreadAdjust == 0). Kept explicit to mirror the sound
        // path's structure. Two channels are told apart below.
        const Flt spreadAdjust = 0.f;

        for (UInt i = 0; i < numOutputs; i++) {
          if (spkIsLFE[i]) continue; // LFE is not azimuth-panned
          // std::cos on an Flt argument selects the float overload instead of
          // promoting to double (#341) — same as the sound path since #214.
          Flt initPan = (1 + horizFraction * std::cos(spkAngle[i] - (angle + spreadAdjust))) * 0.5f;
          initGainScratch[i] = initPan / spkEffective[i];
        }
        Flt power = 0;
        for (UInt i = 0; i < numOutputs; i++) {
          if (spkIsLFE[i]) continue;
          // Trivial squaring: g * g instead of a double ::pow(g, 2) (#341).
          power += initGainScratch[i] * initGainScratch[i];
        }

        for (UInt j = 0; j < numOutputs; ++j) {
          if (spkIsLFE[j]) continue; // leave the LFE buffer silent
          Flt ratio = computePanRatio(initGainScratch[j], power, realSpeakers);
          Flt finalGain = static_cast<Flt>(::sqrt(correctPower * ratio));
          if (srcChannels == 2) {
            // Left and right of a stereo voice (#1490): a cardioid 90 degrees to
            // that side of the source. The two add up to 1 at every speaker.
            // horizFraction brings both to a half overhead, where a source has
            // no left and right.
            const Flt side = (x == 0) ? -0.5f * Pi : 0.5f * Pi;
            finalGain *= (1 + horizFraction * std::cos(spkAngle[j] - (angle + side))) * 0.5f;
          }
          finalGainCache[j][x] = finalGain;
        }
      }
    }

    void panner::spread(MULTICHANNELBUFFER& src, const Flt* fader, MULTICHANNELBUFFER& dest) {
      if (numOutputs == 0) return;
      if (gainDirty) {
        computeFinalGains();
        gainDirty = false;
      }
      if (snap) { // the same size, so nothing is allocated
        for (UInt j = 0; j < numOutputs; ++j)
          std::copy(finalGainCache[j].begin(), finalGainCache[j].end(), lastGain[j].begin());
        snap = false;
      }

      const UInt srcN = (static_cast<UInt>(src.size()) < srcChannels)
                            ? static_cast<UInt>(src.size())
                            : srcChannels;
      const UInt destN = (static_cast<UInt>(dest.size()) < numOutputs)
                             ? static_cast<UInt>(dest.size())
                             : numOutputs;

      for (UInt x = 0; x < srcN; x++) {
        Flt* s = src[x].getPtr();
        UInt length = src[x].getLength();
        for (UInt j = 0; j < destN; ++j) {
          if (spkIsLFE[j]) continue; // leave the LFE buffer silent
          UInt n = (length < dest[j].getLength()) ? length : dest[j].getLength();
          gainAccumulate(s, fader, dest[j].getPtr(), n, lastGain[j][x], finalGainCache[j][x]);
        }
      }
    }

  } // namespace DSP
} // namespace YSE
