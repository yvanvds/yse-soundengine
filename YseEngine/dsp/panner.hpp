/*
  ==============================================================================

    panner.hpp
    Reusable per-source spatialization component (Route 2 of
    docs/design/per_note_positioning.md, issue #169).

    The pan/distance derivation used to live as private static helpers plus
    per-sound smoothing state on SOUND::implementationObject. This component
    lifts that math out so there is exactly ONE copy of it: the sound subsystem
    calls the static helpers here (see soundImplementation.cpp forwarders) and
    the synth runs one `panner` instance per voice to spread each voice into a
    device-width aggregate bed. Two users, one implementation — they cannot
    drift (design §6).

    RT-safety: every vector is sized in resize() or prepareLayout(), which run
    OFF the audio thread. takeLayout(), update() and spread() allocate nothing,
    lock nothing, and touch no I/O — the same discipline as a voice process().

  ==============================================================================
*/

#ifndef YSE_DSP_PANNER_HPP
#define YSE_DSP_PANNER_HPP

#include <vector>

#include "../headers/defines.hpp" // MULTICHANNELBUFFER
#include "../headers/types.hpp"
#include "../utils/vector.hpp" // Pos
#include "buffer.hpp" // DSP::buffer (MULTICHANNELBUFFER element type)

namespace YSE {
  namespace CHANNEL {
    struct outputLayout;
  } // namespace CHANNEL

  namespace DSP {

    /**
        Per-source directional panner. Distributes a mono (or multichannel)
        source across the current device speaker layout, applying cardioid pan,
        distance rolloff and a 50-sample smoothing ramp — the same derivation
        the sound path uses, kept here as the single shared copy.

        The channels of a source all sit at its position, except two: those are
        the left and right half of a stereo image around it (issue #1490). Each
        speaker plays its share of the source as before, and that share is
        divided between the two channels by how far the speaker lies to the left
        or right of the direction of the source. The two parts add up to one, so
        the same signal on both channels sounds exactly like a mono source.
    */
    class panner {
    public:
      panner();

      // ---- pure spatialization math (moved from SOUND::implementationObject) --
      // All static, pure (state passed by argument), allocation-free and
      // unit-testable in isolation. The sound path forwards to these so the two
      // panners share one implementation and stay bit-identical.

      /** Per-speaker share of the source's power, in [0..1], with the
          antipodal-NaN guard (issue #202). */
      static Flt computePanRatio(Flt initGain, Flt power, UInt speakerCount);

      /** Pan angle of a source relative to the listener, wrapped to (-pi, pi]
          (issues #204). `relative` takes `dir` directly (listener frame);
          otherwise it is measured against `listenerForward`. */
      static Flt computeSourceAngle(bool relative, const Pos& dir, const Pos& listenerForward);

      /** Fraction of the source direction lying in the horizontal plane, in
          [0..1] — tames the zenith flyover artifact (issue #210). */
      static Flt computeHorizontalFraction(const Pos& dir);

      /** Cardioid overlap weight between two speaker angles, in [0..1]
          (issue #207). */
      static Flt computeSpeakerOverlap(Flt angleA, Flt angleB);

      /** Velocity of a source (or the listener) from the distance it covered
          over one update tick of `delta` seconds. A tick that measured no time
          — `delta` zero (Time()'s seeding tick reports 0, and two updates
          inside one clock period still measure 0), negative or NaN — carries no
          velocity information, so `previous` is held instead of dividing by it:
          `1 / 0` is +inf and a stationary source's `0 * inf` is NaN, which walks
          straight through computeDopplerRatio's comparisons and latches the
          playhead at NaN (issue #660). The monotonic clock of #667 makes a
          zero-length tick rare, not impossible — this guard is the backstop
          either way. */
      static Pos computeVelocity(const Pos& newPos, const Pos& lastPos, Flt delta,
                                 const Pos& previous);

      /** Multiplicative doppler playback-rate ratio for a moving source/listener
          pair, clamped to a sane band (issue #208). */
      static Flt computeDopplerRatio(const Pos& sourceVel, const Pos& listenerVel, const Pos& dist,
                                     Flt dopplerScale);

      /** Virtualization priority metric — importance rises with volume and falls
          with distance (issue #205). Kept here as the shared helper even though
          virtualization stays per-aggregate on the sound side (design §5). */
      static Flt computeVirtualDist(Flt distance, Flt size, Flt volume);

      /** Fused scaled multiply-accumulate with the 50-sample smoothing ramp
          (issue #213): dest[i] += (src[i] * g[i]) * fader[i], g slewing from
          lastGain toward finalGain. Bit-identical to the old sound mix. */
      static void gainAccumulate(const Flt* src, const Flt* fader, Flt* dest, UInt length,
                                 Flt& lastGain, Flt finalGain);

      // ---- per-instance per-voice panner --------------------------------------

      /** Size the gain vectors to (device outputs) x sourceChannels for the
          layout that was set last, and take that. Every gain starts at 0. ONLY off
          the audio thread: this and prepareLayout() allocate. */
      void resize(UInt sourceChannels);

      /** Make all that takeLayout() needs for this layout (issue #1646). Off the
          audio thread, after resize(), and not beside takeLayout(). */
      void prepareLayout(const CHANNEL::outputLayout& layout);

      /** Pan to the outputs of this layout from now on. An output that stays goes
          on from its gain, a new one fades in. Audio thread, between blocks. */
      void takeLayout(const CHANNEL::outputLayout& layout);

      /** True once resize() has taken a speaker layout. */
      bool ready() const {
        return numOutputs > 0;
      }

      /** Device output-channel count this panner is currently sized for. */
      UInt outputs() const {
        return numOutputs;
      }

      /** Control-rate: recompute cached per-speaker gains from a new position.
          Reads the global listener. Only marks the gain cache dirty when the
          position, the listener or a distance setting changed since the last
          update(), so a voice recomputes once and then reuses the cache for as
          long as neither it nor the listener moves (issues #212, #1653).
          Pure math, allocation-free — safe to call on the audio thread. */
      void update(const Pos& position, bool relative = false);

      /** A new note starts, from silence: the next spread() has the gains of its
          position from the first sample on, and does not move there from the
          position of the note before. That would put the attack of a drum in
          the wrong place (issue #1600). */
      void reset();

      /** Audio-rate: distribute `src` (mono or multichannel) across the
          device-width `dest` bed with the 50-sample smoothing ramp, scaled by
          the per-sample `fader` block. `dest` must have at least outputs()
          channels; extra source channels beyond the sizing are ignored.
          Allocation-free, lock-free — RT-safe. */
      void spread(MULTICHANNELBUFFER& src, const Flt* fader, MULTICHANNELBUFFER& dest);

    private:
      void computeFinalGains();

      // The outputs of a layout, or the one that stands in for no device.
      static UInt widthOf(const CHANNEL::outputLayout& layout);

      // the device speaker layout, copied in takeLayout()
      std::vector<Flt> spkAngle;
      std::vector<Flt> spkEffective;
      std::vector<Bool> spkIsLFE;
      UInt numOutputs;
      UInt realSpeakers;
      UInt srcChannels;

      // per-instance pan state; written by update(), read by spread()
      // what the gains were made from
      Pos lastPosition; // times the distance factor, as lastListener is
      Pos lastListener;
      Pos lastForward;
      Flt lastRolloff;
      bool haveLastPosition; // false: make them anew
      bool lastRelative;
      Flt distance;
      Flt angle;
      Flt horizFraction;
      Flt size; // distance before rolloff begins
      Bool gainDirty;
      bool snap = false; // take the next gains at once

      // cached gains + smoothing state, indexed [output channel][source channel]
      std::vector<std::vector<Flt>> finalGainCache;
      std::vector<std::vector<Flt>> lastGain;
      std::vector<Flt> initGainScratch; // [output], transient scratch

      // All that has a size that follows the layout, for the next one. takeLayout()
      // exchanges them, so after that they are those of the layout before, and the
      // audio thread frees nothing either.
      struct layoutBuffers {
        std::vector<Flt> spkAngle;
        std::vector<Flt> spkEffective;
        std::vector<Bool> spkIsLFE;
        std::vector<std::vector<Flt>> finalGainCache;
        std::vector<std::vector<Flt>> lastGain;
        std::vector<Flt> initGainScratch;
      };
      layoutBuffers next;
    };

  } // namespace DSP
} // namespace YSE

#endif // YSE_DSP_PANNER_HPP
