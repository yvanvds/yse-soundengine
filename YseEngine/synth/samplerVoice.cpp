/*
  ==============================================================================

    samplerVoice.cpp
    SFZ sampler voice — see samplerVoice.hpp and
    docs/design/sfz_opcode_subset.md.

  ==============================================================================
*/

#include "samplerVoice.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

#include "../dsp/filters/filterCoefficients.hpp"
#include "../headers/constants.hpp"
#include "../utils/misc.hpp"
#include "samplePlan.h"
#include "sampleStream.h"

namespace YSE {
  namespace SYNTH {

    // How fast a region follows its controllers, seconds (§4): slow enough that
    // the steps of a 7-bit controller do not click.
    static const Flt kControllerTau = 0.01f;
    // Amp-EG release floor (~5 ms) so a released note never hard-cuts (§8).
    static const Flt kReleaseFloor = 0.005f;
    // Fast-choke declick, seconds — the voice-side equivalent of the engine
    // steal-fade for off_mode=fast (§4).
    static const Flt kChokeFadeSec = 0.005f;
    // Smallest legal envelope segment, seconds (avoids divide-by-zero slopes).
    static const Flt kMinSegment = 1e-5f;
    static const Flt kHalfPi = 1.5707963f;
    static const double kTwoPi = 6.283185307179586;
    // How often the filter, the pitch and LFO values move on, in samples (§8).
    static const int kShapeStep = 32;
    // The cutoffs a filter can have, Hz. Below the lowest the float coefficients
    // of biQuad get coarse; the highest also stays under 0.45 times the rate.
    static const double kMinCutoff = 20.0;
    static const double kMaxCutoff = 20000.0;
    // How a layer is read: in runs of at most so many samples out and frames in.
    static const int kRunOutputs = static_cast<int>(STANDARD_BUFFERSIZE);
    static const int kRunFrames = 1024;
    // A step of more frames than this starts a new run: they are not all needed.
    static const long kFarApart = 32;
    // When its data is late, a layer fades out and in again in so many seconds. It
    // has to have this much more than the block, so the fade out always fits.
    static const Flt kStreamFadeSec = 0.005f;
    static const double kStreamMargin = 0.01;
    // A stream is certain to have this many frames, however fast they play.
    static const double kStreamReach =
        static_cast<double>(sampleStreamer::WINDOW - sampleStreamer::CHUNK);

    static inline Flt clampf(Flt v, Flt lo, Flt hi) {
      return v < lo ? lo : (v > hi ? hi : v);
    }
    static inline long clampl(long v, long lo, long hi) {
      return v < lo ? lo : (v > hi ? hi : v);
    }

    // Playback-speed adjustment for a resident sample, re-derived from the
    // *live* SAMPLERATE so it stays correct after a close()/init() cycle at a
    // different device rate (issue #637). Falls back to the load-time ratio
    // when the native file rate is unknown (hand-built instruments).
    static inline Flt rateAdjustment(const residentSample& rs) {
      return rs.fileRate > 0.0f ? rs.fileRate / static_cast<Flt>(SAMPLERATE)
                                : rs.sampleRateAdjustment;
    }

    // MIDI velocity 1..127 of a normalised one, for the region ranges.
    static inline int midiVelocity(Flt velocity) {
      return std::min(127, std::max(1, static_cast<int>(std::lround(velocity * 127.0f))));
    }

    // A controller value as the model wants it: in [0, 1], whatever was sent.
    static inline Flt controllerValue(Flt v) {
      return std::max(0.0f, std::min(1.0f, v));
    }

    static inline Flt fadeCurve(Flt p, int curve) {
      p = clampf(p, 0.0f, 1.0f);
      return curve == DSP::SFZ_CURVE_POWER ? std::sqrt(p) : p;
    }

    // The gain of one xfin_loccN / xfout_loccN pair at `x`, 0..127.
    static Flt controllerFadeGain(const DSP::sfzControllerFade& f, Flt x, int curve) {
      const Flt inLo = static_cast<Flt>(f.inLo), inHi = static_cast<Flt>(f.inHi);
      const Flt outLo = static_cast<Flt>(f.outLo), outHi = static_cast<Flt>(f.outHi);
      Flt in = 1.0f, out = 1.0f;
      if (x < inHi || x < inLo) in = inHi > inLo ? (x - inLo) / (inHi - inLo) : 0.0f;
      if (x > outLo || x > outHi) out = outHi > outLo ? (outHi - x) / (outHi - outLo) : 0.0f;
      return fadeCurve(in, curve) * fadeCurve(out, curve);
    }

    // A filter of `type` at `hz`. The two-pole ones are the cookbook filters, as in
    // sfizz; `q` is their gain at the cutoff.
    static DSP::biQuad::coefficientSet filterSection(int type, double hz, Flt q) {
      using design = DSP::filterCoefficients;
      const Flt sr = static_cast<Flt>(SAMPLERATE);
      const Flt f = static_cast<Flt>(hz);
      switch (type) {
      case DSP::SFZ_FILTER_LPF_1P: {
        const Flt pole = static_cast<Flt>(std::exp(-kTwoPi * hz / static_cast<double>(sr)));
        return {1.0f - pole, 0.0f, 0.0f, -pole, 0.0f};
      }
      case DSP::SFZ_FILTER_HPF_1P: {
        const Flt pole = static_cast<Flt>(std::exp(-kTwoPi * hz / static_cast<double>(sr)));
        const Flt gain = 0.5f * (1.0f + pole);
        return {gain, -gain, 0.0f, -pole, 0.0f};
      }
      case DSP::SFZ_FILTER_BPF_1P: // one-pole low and high pass in series
        return design::Compute(design::GAINBPASS, f, 0.5f, 0.5f, sr);
      case DSP::SFZ_FILTER_HPF_2P:
        return design::Compute(design::HIGHPASS, f, 1.0f, q, sr);
      case DSP::SFZ_FILTER_BPF_2P:
        return design::Compute(design::BANDPASS, f, 1.0f, q, sr);
      case DSP::SFZ_FILTER_BRF_2P:
        return design::Compute(design::BANDSTOP, f, 1.0f, q, sr);
      case DSP::SFZ_FILTER_LPF_2P:
      default:
        return design::Compute(design::LOWPASS, f, 1.0f, q, sr);
      }
    }

    // ---- sfzADSR (allocation-free DAHDSR) ---------------------------------

    void sfzADSR::configure(Flt delay, Flt attack, Flt hold, Flt decay, Flt sustain, Flt release,
                            Flt sr_) {
      sr = sr_ > 0.0f ? sr_ : 48000.0f;
      sus = clampf(sustain, 0.0f, 1.0f);
      delaySamps = static_cast<long>(std::max(0.0f, delay) * sr);
      holdSamps = static_cast<long>(std::max(0.0f, hold) * sr);
      const Flt aT = std::max(attack, kMinSegment);
      const Flt dT = std::max(decay, kMinSegment);
      rSecs = std::max(release, kMinSegment);
      aInc = 1.0f / (aT * sr);
      dInc = (1.0f - sus) / (dT * sr);
      rInc = 1.0f / (rSecs * sr);
    }

    void sfzADSR::gateOn() {
      lvl = 0.0f;
      delayCnt = delaySamps;
      holdCnt = holdSamps;
      stage = delaySamps > 0 ? DELAY : ATTACK;
    }

    void sfzADSR::gateOnSlurred(bool steady) {
      lvl = steady ? sus : 1.0f;
      stage = steady ? SUSTAIN : DECAY;
    }

    void sfzADSR::gateOff() {
      if (stage == IDLE || stage == DONE) return;
      rInc = (rSecs > 0.0f) ? (lvl / (rSecs * sr)) : lvl;
      if (rInc <= 0.0f) rInc = 1.0f; // already silent -> finish next tick
      stage = RELEASE;
    }

    Flt sfzADSR::tick() {
      switch (stage) {
      case IDLE:
        return 0.0f;
      case DELAY:
        if (delayCnt-- > 0) return 0.0f;
        stage = ATTACK;
        [[fallthrough]];
      case ATTACK:
        lvl += aInc;
        if (lvl >= 1.0f) {
          lvl = 1.0f;
          holdCnt = holdSamps;
          stage = holdSamps > 0 ? HOLD : DECAY;
        }
        return lvl;
      case HOLD:
        if (holdCnt-- > 0) return lvl;
        stage = DECAY;
        return lvl;
      case DECAY:
        lvl -= dInc;
        if (lvl <= sus) {
          lvl = sus;
          stage = SUSTAIN;
        }
        return lvl;
      case SUSTAIN:
        return lvl;
      case RELEASE:
        lvl -= rInc;
        if (lvl <= 0.0f) {
          lvl = 0.0f;
          stage = DONE;
        }
        return lvl;
      case DONE:
      default:
        return 0.0f;
      }
    }

    // ---- sfzLFO -----------------------------------------------------------

    void sfzLFO::configure(const DSP::sfzLfo& lfo, Flt sr) {
      running = lfo.active();
      rate = sr;
      depth = depthTarget = lfo.depth;
      depthLeft = 0;
      wait = static_cast<long>(std::max(0.0f, lfo.delay) * sr);
      phase = 0.0;
      phaseStep = static_cast<double>(lfo.freq) / static_cast<double>(sr);
      fade = lfo.fade > 0.0f ? 0.0f : 1.0f;
      fadeStep = lfo.fade > 0.0f ? 1.0f / (lfo.fade * sr) : 0.0f;
    }

    void sfzLFO::follow(Flt newDepth, Flt newFreq, int samples) {
      depthTarget = newDepth;
      depthLeft = samples;
      if (samples == 0) depth = newDepth;
      phaseStep = static_cast<double>(newFreq) / static_cast<double>(rate);
    }

    Flt sfzLFO::advance(int samples) {
      if (!running) return 0.0f;
      if (depthLeft > samples) {
        depth += (depthTarget - depth) * static_cast<Flt>(samples) / static_cast<Flt>(depthLeft);
        depthLeft -= samples;
      } else {
        depth = depthTarget;
        depthLeft = 0;
      }
      const long waited = std::min<long>(wait, samples);
      wait -= waited;
      const long n = samples - waited;
      phase += phaseStep * static_cast<double>(n);
      phase -= std::floor(phase);
      fade = std::min(1.0f, fade + fadeStep * static_cast<Flt>(n));
      return depth * fade * static_cast<Flt>(std::sin(kTwoPi * phase));
    }

    // ---- samplerCounters --------------------------------------------------

    void samplerCounters::choke(int g, std::uint64_t order) {
      if (g <= 0) return;
      const int idx = g >= kMaxChokeGroups ? kMaxChokeGroups - 1 : g;
      std::uint64_t& below = chokedBelow[static_cast<size_t>(idx)];
      below = std::max(below, order); // an earlier note can start later
    }

    bool samplerCounters::choked(int g, std::uint64_t order) const {
      if (g <= 0) return false;
      const int idx = g >= kMaxChokeGroups ? kMaxChokeGroups - 1 : g;
      return order < chokedBelow[static_cast<size_t>(idx)];
    }

    // ---- samplerConfig facade ---------------------------------------------

    bool samplerConfig::build(samplerInstrument& inst) const {
      inst.model = DSP::sfzInstrument{};
      if (file_.empty()) return false;

      DSP::sfzSample s;
      s.path = file_;
      s.silence = false;
      inst.model.samples.push_back(s);

      DSP::sfzRegion r; // defaults from the model
      r.sampleIndex = 0;
      r.pitchKeycenter = root_;
      r.lokey = low_;
      r.hikey = high_;
      r.egAttack = attack_;
      r.egRelease = release_;
      r.ampVeltrack = 100.0f;
      inst.model.regions.push_back(r);
      inst.model.valid = true;
      inst.model.sourceFile = name_;

      if (!inst.load()) return false;

      // maxLength caps the one-shot length (§11): clamp `end` to maxLength
      // seconds of source audio. Not a native SFZ opcode. A file that marks a
      // loop plays it for as long as the note sounds, so it has no cap.
      if (!inst.samples.empty() && inst.samples[0].loaded && inst.samples[0].frames > 0 &&
          inst.samples[0].loopEnd == DSP::SFZ_UNSET) {
        const long frames = inst.samples[0].frames;
        const Flt sra = rateAdjustment(inst.samples[0]);
        long end = frames - 1;
        long cap = static_cast<long>(maxLength_ * static_cast<Flt>(SAMPLERATE) * sra);
        if (cap > 0 && cap < end) end = cap;
        inst.model.regions[0].endFrame = end;
      }
      return true;
    }

    // ---- samplerKeyboard --------------------------------------------------

    samplerKeyboard::samplerKeyboard(std::shared_ptr<samplerInstrument> instrument)
      : inst(std::move(instrument)), keys(inst->model.initialKeys) {
      note.keys = keys;
      note.controllers = inst->model.startControllers;
      for (const DSP::sfzRegion& r : inst->model.regions) {
        for (const DSP::sfzControllerRange& t : r.ccTriggers)
          starts[static_cast<size_t>(t.controller)] = true;
      }
    }

    bool samplerKeyboard::noteOn(int key, Flt velocity, const Flt* controllers,
                                 const noteLink& link) {
      key &= 127; // as samplerVoice::startNote()
      note.keys = DSP::pressKey(inst->model, keys, key, link.legato);
      note.link = link;
      note.event = DSP::sfzControllerEvent{};
      note.order = ++played.notes;
      std::copy_n(controllers, note.controllers.size(), note.controllers.begin());
      return DSP::needsVoice(inst->model, note.keys, controllers, key, midiVelocity(velocity));
    }

    void samplerKeyboard::noteOff(int key) {
      DSP::releaseKey(keys, key & 127);
    }

    bool samplerKeyboard::controller(int number, Flt value, Flt previous, const Flt* controllers) {
      if (!starts[static_cast<size_t>(number & 127)]) return false;
      const DSP::sfzControllerEvent event{number, value, previous};
      if (!DSP::needsVoice(inst->model, keys, controllers, event)) return false;
      note.keys = keys;
      note.link = noteLink{};
      note.event = event;
      note.order = ++played.notes;
      std::copy_n(controllers, note.controllers.size(), note.controllers.begin());
      return true;
    }

    void samplerKeyboard::startControllers(Flt* controllers) const {
      for (const DSP::sfzController& c : inst->model.controllers)
        controllers[c.number] = c.start;
    }

    void samplerKeyboard::allNotesOff() {
      keys.down.fill(0);
    }

    // ---- samplerVoice -----------------------------------------------------

    samplerVoice::samplerVoice(int outputChannels)
      : dspVoice(outputChannels), shapeIn_(STANDARD_BUFFERSIZE), shapeRight_(STANDARD_BUFFERSIZE) {
      chokeFadeSamps = std::max(1, static_cast<int>(static_cast<Flt>(SAMPLERATE) * kChokeFadeSec));
    }

    samplerVoice::samplerVoice(const samplerVoice& other)
      : dspVoice(other),
        inst(other.inst), // share the immutable instrument (spec §10)
        shapeIn_(STANDARD_BUFFERSIZE),
        shapeRight_(STANDARD_BUFFERSIZE),
        unplayed_(other.unplayed_) {
      note_.store(other.note_.load(std::memory_order_relaxed), std::memory_order_relaxed);
      tune_.store(other.tune_.load(std::memory_order_relaxed), std::memory_order_relaxed);
      // Derive the choke-fade length from the live SAMPLERATE rather than
      // copying the prototype's — the prototype may have been constructed in an
      // earlier session at a different rate (issue #637).
      chokeFadeSamps = std::max(1, static_cast<int>(static_cast<Flt>(SAMPLERATE) * kChokeFadeSec));
      allocateShaping();
      offline_ = other.offline_;
      // per-voice playback state stays at rest (fresh, independent of the prototype)
    }

    samplerVoice::~samplerVoice() {
      for (Layer& L : layers)
        letGo(L);
    }

    dspVoice* samplerVoice::clone() {
      return new samplerVoice(*this);
    }

    std::unique_ptr<keyboardState> samplerVoice::createKeyboardState() const {
      if (!inst) return nullptr;
      return std::make_unique<samplerKeyboard>(inst);
    }

    void samplerVoice::noteStarting(const keyboardState& keyboard) {
      // Always the type createKeyboardState() made.
      const auto& given = static_cast<const samplerKeyboard&>(keyboard);
      next_ = given.lastNote();
      nextCounters_ = &given.counters();
      slurAway_ = -1.0f; // that was for the note before
    }

    void samplerVoice::slurAway(Flt crossfade) {
      slurAway_ = std::max(0.0f, crossfade);
    }

    void samplerVoice::frequency(Flt midiNote) {
      dspVoice::frequency(midiNote); // base stores Hz for the position/pan path
      note_.store(static_cast<int>(std::lround(midiNote)), std::memory_order_relaxed);
    }

    void samplerVoice::takenAway() {
      for (Layer& L : layers) {
        letGo(L);
        L.active = false;
      }
      phase = IDLE;
      keyReleasePending_ = false;
    }

    samplerVoice& samplerVoice::setInstrument(std::shared_ptr<samplerInstrument> i) {
      samplerVoice::takenAway(); // from the notes of the one before
      inst = std::move(i);
      unplayed_ = std::make_shared<samplerCounters>();
      counters_ = unplayed_.get();
      allocateShaping();
      return *this;
    }

    bool samplerVoice::loadSFZ(const std::string& path, std::size_t budget) {
      setInstrument(std::make_shared<samplerInstrument>());
      inst->model = DSP::loadSFZ(path);
      allocateShaping();
      return inst->load(budget);
    }

    bool samplerVoice::configure(const samplerConfig& cfg) {
      setInstrument(std::make_shared<samplerInstrument>());
      return cfg.build(*inst);
    }

    // Same cubic kernel as DSP::interpolate4: `frac` past frame `at`, with frame
    // `before` for the one before that.
    static inline Flt cubic(const Flt* frames, int before, int at, Flt frac) {
      const Flt a = frames[before], b = frames[at], c = frames[at + 1], d = frames[at + 2];
      const Flt cmb = c - b;
      return b + frac * (cmb - 0.1666667f * (1.0f - frac) *
                                   ((d - a - 3.0f * cmb) * frac + (d + 2.0f * a - 3.0f * b)));
    }

    void samplerVoice::copyFrames(Layer& L, long first, std::int64_t place, int count, Flt* left,
                                  Flt* right) {
      const long loopLen = L.loopEnd - L.loopStart + 1;
      while (count > 0) {
        long from = first;
        // Before the loop is the attack, which plays as recorded.
        if (L.looping && from > L.loopEnd) from = L.loopStart + ((from - L.loopStart) % loopLen);
        const long end = L.looping ? L.loopEnd + 1 : L.frames;
        const bool inside = from >= 0 && from < end;
        int n = inside ? static_cast<int>(std::min<long>(count, end - from)) : 1;
        const long frame = clampl(from, 0, L.frames - 1);
        const long inMemory = L.partial ? L.sample->resident(frame) : n;
        if (inMemory > 0) {
          n = static_cast<int>(std::min<long>(n, inMemory));
          L.sample->read(frame, n, left, right);
        } else {
          // What comes after a loop that was left is in memory, not in the stream.
          if (from <= L.loopEnd) n = static_cast<int>(std::min<long>(n, L.loopEnd + 1 - from));
          n = copyStreamed(L, place + (frame - from), n, left, right);
        }
        first += n;
        place += n;
        left += n;
        right += n;
        count -= n;
      }
    }

    template <typename Speed>
    void samplerVoice::readLayer(Layer& L, int count, const Speed& speedAt, Flt* left, Flt* right) {
      // Per channel the frame before the loop, then the frames of the run.
      Flt frames[2][kRunFrames + 1];
      // Per sample: where its frame and the one before it are, and how far past it.
      int at[kRunOutputs], before[kRunOutputs];
      Flt frac[kRunOutputs];

      int done = 0;
      while (done < count && L.numCh > 0 && !L.sampleDone) {
        // Go through the positions first. In the run a loop goes straight on, except
        // that the frame before its start is the recorded one, not its last.
        const long first = static_cast<long>(L.pos) - 1;
        const std::int64_t place = placeOf(L);
        long toSlot = 1 - first; // from the number of a frame to its place in the run
        long slot = 2;
        int n = 0;
        while (done + n < count && !L.sampleDone) {
          const long frame = static_cast<long>(L.pos);
          const long next = frame + toSlot;
          if (next + 2 > kRunFrames || next - slot > kFarApart) break;
          slot = next;
          at[n] = static_cast<int>(slot);
          before[n] = L.looping && frame == L.loopStart ? 0 : at[n] - 1;
          frac[n] = static_cast<Flt>(L.pos - static_cast<double>(frame));
          L.pos += speedAt(done + n);
          ++n;
          if (L.looping) {
            while (L.pos >= L.loopWrap) {
              L.pos -= L.loopFrames;
              toSlot += L.loopEnd - L.loopStart + 1;
              L.unrolled += L.loopEnd - L.loopStart + 1;
            }
          } else if (L.pos > static_cast<double>(L.endFrame)) {
            L.sampleDone = true;
          }
          if (!(L.pos >= 0.0)) L.sampleDone = true; // NaN, from a pitch wheel that was
        }

        Flt* out = left + done;
        if (L.fade == 0.0f && L.fadeStep == 0.0f) { // its data is late: it only keeps its place
          std::fill(out, out + n, 0.0f);
          if (right != nullptr) std::fill(right + done, right + done + n, 0.0f);
          done += n;
          continue;
        }
        if (L.waits && L.stream != nullptr) L.stream->position(place, L.streamRate);
        frames[0][0] = L.beforeLoop[0];
        frames[1][0] = L.beforeLoop[1];
        copyFrames(L, first, place, static_cast<int>(slot) + 2, frames[0] + 1, frames[1] + 1);
        if (L.numCh == 1) {
          for (int i = 0; i < n; ++i)
            out[i] = cubic(frames[0], before[i], at[i], frac[i]);
        } else if (right == nullptr) {
          for (int i = 0; i < n; ++i)
            out[i] = 0.5f * (cubic(frames[0], before[i], at[i], frac[i]) +
                             cubic(frames[1], before[i], at[i], frac[i]));
        } else {
          Flt* outRight = right + done;
          for (int i = 0; i < n; ++i) {
            out[i] = cubic(frames[0], before[i], at[i], frac[i]);
            outRight[i] = cubic(frames[1], before[i], at[i], frac[i]);
          }
        }
        if (L.missing) fadeStreamed(L, n, out, right == nullptr ? nullptr : right + done);
        done += n;
      }
      std::fill(left + done, left + count, 0.0f);
      if (right != nullptr) std::fill(right + done, right + count, 0.0f);
    }

    // ---- streaming (issue #1477) ------------------------------------------

    std::int64_t samplerVoice::placeOf(const Layer& L) {
      return static_cast<std::int64_t>(L.pos) - 1 + L.unrolled;
    }

    playOrder samplerVoice::orderOf(const Layer& L) {
      playOrder order;
      order.looping = L.looping;
      order.loopStart = L.loopStart;
      order.loopEnd = L.loopEnd;
      order.unrolled = L.unrolled;
      if (!L.looping) order.end = L.unrolled + L.lastFrame + 1;
      return order;
    }

    std::int64_t samplerVoice::firstMissing(const Layer& L, std::int64_t place) {
      const playOrder order = orderOf(L);
      std::int64_t turned = 0; // frames of the loop that were there
      while (place < order.end) {
        const long frame = static_cast<long>(std::max<std::int64_t>(0, order.frameAt(place)));
        long n = L.sample->resident(frame);
        if (n == 0) return place;
        if (L.looping) {
          n = std::min(n, L.loopEnd + 1 - frame);
          if (frame >= L.loopStart) turned += n;
          if (turned >= order.loopFrames()) break; // all of it
        }
        place += n;
      }
      return NO_PLACE;
    }

    std::int64_t samplerVoice::readyUntil(const Layer& L, std::int64_t place, std::int64_t want) {
      std::int64_t from = 0, until = 0;
      if (L.stream != nullptr) L.stream->range(from, until);
      place = firstMissing(L, place);
      if (place < want && place >= from && place < until) place = firstMissing(L, until);
      return place;
    }

    bool samplerVoice::rendersOffline() const {
      return offline_ || sampleStreamer::rendersOffline();
    }

    void samplerVoice::openStream(Layer& L) const {
      const std::int64_t place = placeOf(L);
      const std::int64_t start = firstMissing(L, place);
      L.missing = start != NO_PLACE;
      if (!L.missing || L.sample->file == nullptr) return;
      const bool offline = rendersOffline();
      L.stream = sampleStreamer::get().claim(*L.sample->file, offline);
      if (L.stream == nullptr) return; // followStream() tries again
      L.streamRate = L.baseSpeed * static_cast<double>(SAMPLERATE);
      L.stream->exact(offline);
      L.stream->position(place, L.streamRate);
      playOrder order = orderOf(L);
      order.start = start;
      L.stream->play(order, false);
    }

    void samplerVoice::leaveLoop(Layer& L) const {
      if (!L.looping) return;
      L.looping = false;
      if (!L.partial || L.lost) return;
      if (L.stream == nullptr || static_cast<long>(L.pos) > L.loopEnd) {
        // The loop was all in memory, or the note ends before its first block.
        letGo(L);
        openStream(L);
        return;
      }
      playOrder order = orderOf(L);
      order.looping = true;
      order.leaveAt = L.unrolled + L.loopEnd + 1;
      order.resumeAt = std::min(order.end, order.leaveAt + L.sample->resident(L.loopEnd + 1));
      if (order.resumeAt >= order.end) { // all that comes after it is in memory
        order.end = std::min(order.end, order.leaveAt);
        order.resumeAt = order.leaveAt;
      }
      L.stream->play(order, true);
    }

    void samplerVoice::awaitStream(Layer& L, std::int64_t place, std::int64_t want) {
      sampleStreamer& loaders = sampleStreamer::get();
      while (!L.stream->unreadable()) {
        const std::uint32_t seen = loaders.reads();
        const std::int64_t ready = readyUntil(L, place, want);
        if (ready >= want) return;
        std::int64_t from = 0, until = 0;
        L.stream->range(from, until);
        if (from > ready) { // left out while nobody waited for it
          playOrder order = orderOf(L);
          order.start = ready;
          L.stream->play(order, false);
        }
        loaders.awaitRead(seen);
      }
    }

    int samplerVoice::copyStreamed(Layer& L, std::int64_t place, int count, Flt* left, Flt* right) {
      std::int64_t from = 0, until = 0;
      if (L.stream != nullptr) {
        if (L.waits) awaitStream(L, place, place + 1);
        L.stream->range(from, until);
      }
      if (place >= from && place < until) {
        count = static_cast<int>(std::min<std::int64_t>(count, until - place));
        L.stream->read(place, count, left, right);
        return count;
      }
      if (place < from) count = static_cast<int>(std::min<std::int64_t>(count, from - place));
      std::fill_n(left, count, 0.0f);
      std::fill_n(right, count, 0.0f);
      L.starved = true;
      return count;
    }

    void samplerVoice::followStream(Layer& L, double speed, int blockLen) const {
      if (L.lost) {
        if (L.fade == 0.0f) letGo(L);
        return;
      }
      if (L.stream == nullptr) openStream(L); // there was none when it wanted one
      if (!L.missing) return;

      const double rate = static_cast<double>(SAMPLERATE);
      if (!(speed >= 0.0)) speed = 0.0; // NaN, from a pitch wheel that was
      const std::int64_t place = placeOf(L);
      const double ahead = speed * (static_cast<double>(blockLen) + kStreamMargin * rate) + 4.0;
      const std::int64_t want = place + static_cast<std::int64_t>(std::min(ahead, kStreamReach));
      L.starved = false;
      L.waits = L.stream != nullptr && rendersOffline();
      if (L.stream != nullptr) {
        L.streamRate = std::min(speed, 1000.0) * rate;
        L.stream->exact(L.waits);
        L.stream->position(place, L.streamRate);
        if (L.waits) awaitStream(L, place, want);
      }

      const Flt fadeSamples = std::max(1.0f, kStreamFadeSec * static_cast<Flt>(SAMPLERATE));
      const std::int64_t ready = readyUntil(L, place, want);
      if (ready >= want) {
        if (L.fade < 1.0f) L.fadeStep = 1.0f / fadeSamples;
        return;
      }
      if (L.stream == nullptr || L.stream->unreadable()) L.lost = true;
      if (L.fade == 0.0f || L.fadeStep < 0.0f) {
        L.fadeStep = std::min(0.0f, L.fadeStep);
        return; // it is silent, or will be
      }
      // Out over the frames that there are: the last sample reads two past its own.
      const double there = static_cast<double>(ready - place - 4) / std::max(speed, 1e-6);
      const Flt over = std::floor(std::min(static_cast<Flt>(there), fadeSamples));
      if (over >= 1.0f)
        L.fadeStep = -L.fade / over;
      else
        L.fade = L.fadeStep = 0.0f;
      dropOut(L);
    }

    void samplerVoice::fadeStreamed(Layer& L, int count, Flt* left, Flt* right) {
      if (L.fadeStep != 0.0f) {
        for (int i = 0; i < count; ++i) {
          L.fade = clampf(L.fade + L.fadeStep, 0.0f, 1.0f);
          left[i] *= L.fade;
          if (right != nullptr) right[i] *= L.fade;
        }
        if (L.fade == 0.0f || L.fade == 1.0f) L.fadeStep = 0.0f;
      }
      if (!L.starved || L.fade == 0.0f) return;
      // It went so much faster than expected that there was no time to fade.
      if (L.fadeStep >= 0.0f) dropOut(L);
      L.fade = L.fadeStep = 0.0f;
    }

    void samplerVoice::dropOut(Layer& L) {
      if (L.sample->file == nullptr) return;
      sampleStreamer::trouble reason = sampleStreamer::SLOW_DISK;
      if (L.stream == nullptr)
        reason = sampleStreamer::NO_STREAM;
      else if (L.stream->unreadable())
        reason = sampleStreamer::UNREADABLE;
      sampleStreamer::get().droppedOut(*L.sample->file, reason);
    }

    void samplerVoice::letGo(Layer& L) {
      if (L.stream == nullptr) return;
      L.stream->giveBack();
      L.stream = nullptr;
    }

    // ---- starting a note ---------------------------------------------------

    void samplerVoice::armLayer(Layer& L, int regionIndex) {
      const DSP::sfzRegion& r = inst->model.regions[static_cast<size_t>(regionIndex)];
      const residentSample& rs = inst->samples[static_cast<size_t>(r.sampleIndex)];

      L.active = true;
      L.finished = false;
      L.releasing = false;
      L.sampleDone = false;
      L.regionIndex = regionIndex;

      const long frames = rs.frames;
      if (rs.silence || !rs.loaded || frames <= 0) {
        L.numCh = 0;
        L.frames = 0;
      } else {
        L.numCh = rs.channelCount();
        L.frames = frames;
      }
      L.sample = &rs;
      L.stereo = L.numCh > 1 && samples.size() > 1;

      // pitch / tuning (spec §6). A region that a controller starts has no key: it
      // plays at its recorded pitch and full velocity.
      const int note = byController_ ? r.pitchKeycenter : noteKey_;
      const int velocity = byController_ ? 127 : noteVel_;
      const double semis =
          (note - r.pitchKeycenter) * (static_cast<double>(r.pitchKeytrack) / 100.0) +
          r.transposeSemis;
      const Flt keyCents = byController_ ? 0.0f : tune_.load(std::memory_order_relaxed);
      const double cents = static_cast<double>(r.tuneCents) + static_cast<double>(keyCents);
      const double ratio = std::pow(2.0, (semis + cents / 100.0) / 12.0);
      L.baseSpeed = ratio * static_cast<double>(rateAdjustment(rs));

      // playback bounds (spec §7)
      const playBounds bounds = boundsOf(r, rs);
      L.offset = bounds.offset;
      L.endFrame = bounds.endFrame;
      L.pos = static_cast<double>(L.offset);
      L.loopMode = bounds.loopMode;
      L.looping = bounds.looping;
      L.loopStart = bounds.loopStart;
      L.loopEnd = bounds.loopEnd;
      L.loopWrap = static_cast<double>(L.loopEnd) + 1.0;
      L.loopFrames = static_cast<double>(L.loopEnd - L.loopStart) + 1.0;
      if (L.looping && L.numCh > 0) {
        const long before = std::max(0L, L.loopStart - 1);
        L.beforeLoop[0] = L.beforeLoop[1] = 0.0f;
        if (rs.resident(before) > 0) rs.read(before, 1, &L.beforeLoop[0], &L.beforeLoop[1]);
      }

      // streaming: startSet() opens the stream
      L.partial = L.numCh > 0 && !rs.heads.empty();
      L.missing = false;
      L.lastFrame = bounds.lastRead(L.frames);
      L.unrolled = 0;
      L.waits = L.lost = L.starved = false;
      L.fade = 1.0f;
      L.fadeStep = 0.0f;

      // amplitude: volume * velocity-track * crossfade (constant NOTE_ON gain, §8)
      const Flt volGain = std::pow(10.0f, r.volumeDb / 20.0f);
      const Flt v = static_cast<Flt>(velocity) / 127.0f;
      const Flt track = r.ampVeltrack / 100.0f;
      Flt velGain = 1.0f - track * (1.0f - v * v);
      if (velGain < 0.0f) velGain = 0.0f;

      auto xfadeAxis = [&](int x, int inLo, int inHi, int outLo, int outHi, int c) -> Flt {
        Flt gin = 1.0f, gout = 1.0f;
        if (inLo > 0 || inHi > 0) {
          if (x <= inLo)
            gin = 0.0f;
          else if (x >= inHi)
            gin = 1.0f;
          else
            gin = static_cast<Flt>(x - inLo) / static_cast<Flt>(inHi - inLo);
        }
        if (outLo > 0 || outHi > 0) {
          if (x <= outLo)
            gout = 1.0f;
          else if (x >= outHi)
            gout = 0.0f;
          else
            gout = 1.0f - static_cast<Flt>(x - outLo) / static_cast<Flt>(outHi - outLo);
        }
        return fadeCurve(gin, c) * fadeCurve(gout, c);
      };
      Flt xfade = 1.0f;
      if (!byController_) {
        xfade = xfadeAxis(velocity, r.xfinLovel, r.xfinHivel, r.xfoutLovel, r.xfoutHivel,
                          r.xfVelcurve) *
                xfadeAxis(note, r.xfinLokey, r.xfinHikey, r.xfoutLokey, r.xfoutHikey, r.xfKeycurve);
      }
      L.baseGain = volGain * velGain * xfade;

      // what follows a controller: from its value now, without a glide
      L.gain = L.baseGain;
      L.pan = r.pan;
      L.tuneCents = 0.0f;
      L.glide = 0.0f;
      L.shape = nullptr;
      if (!shaping_.empty() && r.shaped()) armShaping(L, r, byController_ ? -1 : note, v);
      L.bendCents = 0.0;
      L.bendRatio = 1.0;
      L.controlled = !r.ccFades.empty() || !r.volumeCC.empty() || !r.amplitudeCC.empty() ||
                     !r.panCC.empty() || !r.tuneCC.empty() || !r.cutoffCC.empty();
      for (const DSP::sfzLfo* lfo : {&r.ampLfo, &r.filterLfo, &r.pitchLfo})
        L.controlled = L.controlled || !lfo->freqCC.empty() || !lfo->depthCC.empty();
      if (L.controlled) {
        followControllers(r);
        applyControllers(L, r, 0);
      }

      // amp EG (§8) — DAHDSR with a ~5 ms release floor.
      const DSP::sfzEnvelopeVelocity& ev = r.egVelocity;
      const Flt rel = std::max(r.egRelease + v * ev.release, kReleaseFloor);
      L.env.configure(r.egDelay + v * ev.delay, r.egAttack + v * ev.attack, r.egHold + v * ev.hold,
                      r.egDecay + v * ev.decay, r.egSustain + v * ev.sustain, rel,
                      static_cast<Flt>(SAMPLERATE));
      L.env.gateOn();

      // the choke group this layer listens to (§4)
      L.offBy = r.offBy;
      L.offMode = r.offMode;
    }

    // ---- filter and modulation (issue #1473) ------------------------------

    void samplerVoice::Modulator::configure(const DSP::sfzEnvelope& e, Flt velocity) {
      const DSP::sfzEnvelopeVelocity& ev = e.velocity;
      depth = e.depthAt(velocity);
      env.configure(e.delay + velocity * ev.delay, e.attack + velocity * ev.attack,
                    e.hold + velocity * ev.hold, e.decay + velocity * ev.decay,
                    e.sustain + velocity * ev.sustain, e.release + velocity * ev.release,
                    static_cast<Flt>(SAMPLERATE));
      env.gateOn();
    }

    Flt samplerVoice::Modulator::advance(int samples) {
      if (depth == 0.0f) return 0.0f;
      Flt level = 0.0f;
      for (int s = 0; s < samples; ++s)
        level = env.tick();
      return depth * level;
    }

    void samplerVoice::allocateShaping() {
      const bool wanted =
          inst && std::any_of(inst->model.regions.begin(), inst->model.regions.end(),
                              [](const DSP::sfzRegion& r) { return r.shaped(); });
      shaping_ = std::vector<Shaping>(wanted ? layers.size() : 0);
      rightFilters_ = std::vector<DSP::biQuad>(samples.size() > 1 ? shaping_.size() : 0);
    }

    // `key` is negative for a region that a controller starts.
    void samplerVoice::armShaping(Layer& L, const DSP::sfzRegion& r, int key, Flt velocity) {
      const size_t slot = static_cast<size_t>(&L - layers.data());
      Shaping& S = shaping_[slot];
      L.shape = &S;
      S.rightFilter = L.stereo ? &rightFilters_[slot] : nullptr;
      const Flt sr = static_cast<Flt>(SAMPLERATE);
      S.pitchEg.configure(r.pitchEg, velocity);
      S.pitchLfo.configure(r.pitchLfo, sr);
      S.ampLfo.configure(r.ampLfo, sr);
      S.filtered = r.filtered();
      if (!S.filtered) return;

      S.filterEg.configure(r.filterEg, velocity);
      S.filterLfo.configure(r.filterLfo, sr);
      S.type = r.filterType;
      S.q = std::pow(10.0f, r.resonance / 20.0f);
      Flt cents = velocity * r.filterVeltrack;
      if (key >= 0) cents += r.filterKeytrack * static_cast<Flt>(key - r.filterKeycenter);
      S.cutoff = std::min(static_cast<double>(r.cutoff) * std::exp2(cents / 1200.0f), kMaxCutoff);
      S.controllerCents = 0.0f;
    }

    void samplerVoice::startShaping(Shaping& S) {
      S.gain = 1.0f;
      if (S.filtered) {
        S.tuned = -1.0;
        S.filter.smooth(false).clear();
        if (S.rightFilter != nullptr) S.rightFilter->smooth(false).clear();
      }
      advanceShaping(S, 1);
      if (!S.filtered) return;
      S.filter.smooth(true); // from now on it glides
      if (S.rightFilter != nullptr) S.rightFilter->smooth(true);
    }

    void samplerVoice::advanceShaping(Shaping& S, int samples) {
      S.pitch = S.pitchEg.advance(samples) + S.pitchLfo.advance(samples);
      if (S.ampLfo.active()) S.gain = std::pow(10.0f, S.ampLfo.advance(samples) / 20.0f);
      if (S.filtered)
        tuneFilter(S,
                   S.filterEg.advance(samples) + S.filterLfo.advance(samples) + S.controllerCents);
    }

    void samplerVoice::tuneFilter(Shaping& S, Flt cents) {
      const double top = std::min(kMaxCutoff, 0.45 * static_cast<double>(SAMPLERATE));
      double hz = S.cutoff;
      if (cents != 0.0f) hz *= std::exp2(static_cast<double>(cents) / 1200.0);
      hz = std::max(kMinCutoff, std::min(top, hz));
      if (hz == S.tuned) return;
      S.tuned = hz;
      const DSP::biQuad::coefficientSet c = filterSection(S.type, hz, S.q);
      S.filter.coefficients(c.a0, c.a1, c.a2, c.b1, c.b2);
      if (S.rightFilter != nullptr) S.rightFilter->coefficients(c.a0, c.a1, c.a2, c.b1, c.b2);
    }

    // ---- slurs (issue #1474) -----------------------------------------------

    void samplerVoice::slurLayer(Layer& L) {
      const DSP::sfzRegion& r = inst->model.regions[static_cast<size_t>(L.regionIndex)];
      if (r.heldNotes == DSP::SFZ_HELD_SOME) return; // a recorded transition is the slur
      const bool steady = L.env.sustains(); // else its decay is what sounds
      L.env.gateOnSlurred(steady);
      if (L.shape != nullptr) {
        L.shape->filterEg.env.gateOnSlurred(steady);
        L.shape->pitchEg.env.gateOnSlurred(true); // the glide leads to the note
      }
      L.glide = r.pitchKeytrack / 100.0f;
      if (L.numCh == 0) return;

      const residentSample& rs = inst->samples[static_cast<size_t>(r.sampleIndex)];
      const long skip = std::lround(static_cast<double>(link_.offset) *
                                    static_cast<double>(SAMPLERATE) * rateAdjustment(rs));
      long start = L.offset + skip;
      if (L.looping)
        start = std::min(start, std::max(L.offset, L.loopStart)); // steady from there on
      else if (start >= L.endFrame)
        start = L.offset; // too short to skip into
      L.pos = static_cast<double>(start);
    }

    void samplerVoice::startSlurFade() {
      if (slurAway_ < 0.0f) return;
      leaving_ = true;
      leavePos_ = 0;
      leaveSamps_ = std::max(1, static_cast<int>(slurAway_ * static_cast<Flt>(SAMPLERATE)));
      slurAway_ = -1.0f;
      keyReleasePending_ = false; // nothing sounds for the key any more
    }

    void samplerVoice::applySlurs(int blockLen) {
      if (!entering_ && !leaving_) return;
      Flt* out = samples[0].getPtr();
      Flt* right = samples.size() > 1 ? samples[1].getPtr() : nullptr;
      const Flt in = kHalfPi / static_cast<Flt>(enterSamps_);
      const Flt away = kHalfPi / static_cast<Flt>(leaveSamps_);
      for (int s = 0; s < blockLen; ++s) {
        Flt g = 1.0f;
        if (entering_ && enterPos_ + s < enterSamps_)
          g = std::sin(in * static_cast<Flt>(enterPos_ + s));
        if (leaving_) {
          g *=
              leavePos_ + s < leaveSamps_ ? std::cos(away * static_cast<Flt>(leavePos_ + s)) : 0.0f;
        }
        out[s] *= g;
        if (right != nullptr) right[s] *= g;
      }
      if (entering_) {
        enterPos_ += blockLen;
        entering_ = enterPos_ < enterSamps_;
      }
      if (leaving_) {
        leavePos_ += blockLen;
        if (leavePos_ >= leaveSamps_) endAttackLayers();
      }
    }

    double samplerVoice::glideAt(int samples) const {
      if (samples >= glideSamps_) return 0.0;
      return 100.0 * (link_.from - noteKey_) *
             (1.0 - static_cast<double>(samples) / static_cast<double>(glideSamps_));
    }

    void samplerVoice::endAttackLayers() {
      Layer* attack = layerSet(DSP::SFZ_TRIGGER_ATTACK);
      for (int k = 0; k < DSP::YSE_MAX_REGION_LAYERS; ++k) {
        if (attack[k].active) attack[k].finished = true;
        letGo(attack[k]);
      }
    }

    // ---- controllers (issue #1472) ----------------------------------------

    const Flt* samplerVoice::channelControllers() const {
      const Flt* given = controllers();
      return given != nullptr ? given : inst->model.startControllers.data();
    }

    void samplerVoice::followControllers(const DSP::sfzRegion& r) {
      const Flt* now = channelControllers();
      auto follow = [&](const auto& list) {
        for (const auto& entry : list) {
          const size_t n = static_cast<size_t>(entry.controller);
          if (follows_[n]) continue; // another layer does already
          follows_[n] = true;
          followed_[static_cast<size_t>(followedCount_++)] = entry.controller;
          smooth_[n] = controllerValue(now[n]);
        }
      };
      follow(r.ccFades);
      follow(r.volumeCC);
      follow(r.amplitudeCC);
      follow(r.panCC);
      follow(r.tuneCC);
      follow(r.cutoffCC);
      for (const DSP::sfzLfo* lfo : {&r.ampLfo, &r.filterLfo, &r.pitchLfo}) {
        follow(lfo->freqCC);
        follow(lfo->depthCC);
      }
    }

    void samplerVoice::smoothControllers(int blockLen) {
      controllersMoving_ = false;
      if (followedCount_ == 0) return;
      const Flt* now = channelControllers();
      Flt coef = -1.0f;
      for (int i = 0; i < followedCount_; ++i) {
        const size_t n = static_cast<size_t>(followed_[static_cast<size_t>(i)]);
        const Flt target = controllerValue(now[n]);
        if (smooth_[n] == target) continue;
        controllersMoving_ = true;
        if (coef < 0.0f)
          coef = 1.0f - std::exp(-static_cast<Flt>(blockLen) /
                                 (kControllerTau * static_cast<Flt>(SAMPLERATE)));
        const Flt rest = target - smooth_[n];
        smooth_[n] = std::fabs(rest) < 1e-4f ? target : smooth_[n] + rest * coef;
      }
    }

    void samplerVoice::applyControllers(Layer& L, const DSP::sfzRegion& r, int lfoSamples) const {
      auto sum = [this](const std::vector<DSP::sfzControllerDepth>& list) {
        Flt total = 0.0f;
        for (const DSP::sfzControllerDepth& d : list)
          total += d.depth * smooth_[static_cast<size_t>(d.controller)];
        return total;
      };
      Flt gain = L.baseGain;
      if (!r.volumeCC.empty()) gain *= std::pow(10.0f, sum(r.volumeCC) / 20.0f);
      for (const DSP::sfzControllerDepth& d : r.amplitudeCC)
        gain *= d.depth / 100.0f * smooth_[static_cast<size_t>(d.controller)];
      for (const DSP::sfzControllerFade& f : r.ccFades)
        gain *=
            controllerFadeGain(f, 127.0f * smooth_[static_cast<size_t>(f.controller)], r.xfCccurve);
      L.gain = gain;
      L.pan = r.pan + sum(r.panCC);
      L.tuneCents = sum(r.tuneCC);
      if (L.shape == nullptr) return;
      L.shape->controllerCents = sum(r.cutoffCC);
      auto move = [&](sfzLFO& lfo, const DSP::sfzLfo& given, Flt limit) {
        if (given.freqCC.empty() && given.depthCC.empty()) return;
        lfo.follow(clampf(given.depth + sum(given.depthCC), -limit, limit),
                   clampf(given.freq + sum(given.freqCC), 0.0f, DSP::SFZ_MAX_LFO_FREQ), lfoSamples);
      };
      move(L.shape->ampLfo, r.ampLfo, DSP::SFZ_MAX_LFO_DB);
      move(L.shape->filterLfo, r.filterLfo, DSP::SFZ_MAX_LFO_CENTS);
      move(L.shape->pitchLfo, r.pitchLfo, DSP::SFZ_MAX_LFO_CENTS);
    }

    void samplerVoice::outputLevels(const Layer& L, Flt level[2]) const {
      level[0] = level[1] = L.gain;
      if (samples.size() < 2) return; // mono: no pan
      const Flt pan = clampf(L.pan / 100.0f, -1.0f, 1.0f);
      if (pan > 0.0f)
        level[0] *= 1.0f - pan;
      else
        level[1] *= 1.0f + pan;
    }

    Flt samplerVoice::drawRandom() {
      // The state is this voice's own, so voices that share the instrument on
      // different render threads share nothing here. The engine generator is
      // thread-local; it only picks the starting point, once per engine seed.
      const UInt epoch = RANDOM::SeedEpoch.load(std::memory_order_relaxed);
      if (!randomSeeded_ || epoch != randomEpoch_) {
        randomState_ = RANDOM::Next();
        randomEpoch_ = epoch;
        randomSeeded_ = true;
      }
      randomState_ += 0x9E3779B97F4A7C15ULL; // SplitMix64
      return static_cast<Flt>(RANDOM::Mix(randomState_) >> 40) * (1.0f / 16777216.0f);
    }

    void samplerVoice::startNote() {
      // Reset every layer to rest first, so a dropped note leaves no stale state.
      for (auto& L : layers) {
        letGo(L);
        L.active = false;
        L.finished = false;
        L.regionIndex = -1;
        L.env.reset();
      }
      chokeFading = false;
      chokeFadePos = 0;
      keyReleasePending_ = false;
      entering_ = leaving_ = false;
      link_ = nextCounters_ != nullptr ? next_.link : noteLink{};
      glidePos_ = glideSamps_ = 0;
      phase = IDLE;
      for (int i = 0; i < followedCount_; ++i)
        follows_[static_cast<size_t>(followed_[static_cast<size_t>(i)])] = false;
      followedCount_ = 0;

      // Re-derive the ~5 ms choke-fade window from the live SAMPLERATE: this
      // voice may have been constructed in an earlier session at a different
      // rate (issue #637). Note-rate, allocation-free arithmetic.
      chokeFadeSamps = std::max(1, static_cast<int>(static_cast<Flt>(SAMPLERATE) * kChokeFadeSec));

      if (!inst || !inst->valid()) return;

      noteRandom_ = drawRandom();
      const bool given = nextCounters_ != nullptr;
      counters_ = given ? nextCounters_ : unplayed_.get();
      noteOrder_ = given ? next_.order : ++counters_->notes;
      noteKeys_ = given ? next_.keys : inst->model.initialKeys;
      noteSeconds_ = 0.0;
      const Flt* now = given ? next_.controllers.data() : channelControllers();
      int idx[DSP::YSE_MAX_REGION_LAYERS];

      byController_ = given && next_.event.number >= 0;
      if (byController_) {
        const size_t c = static_cast<size_t>(next_.event.number & 127);
        lastHit_ = counters_->controllerSeqCounter[c]++;
        const int count = DSP::resolveLayers(inst->model, next_.event, lastHit_, noteRandom_,
                                             noteKeys_, now, idx);
        startSet(DSP::SFZ_TRIGGER_ATTACK, idx, count);
        if (count > 0) phase = PLAYING;
        return;
      }

      // Round-robin: read + increment the player's per-key counter, on the one
      // thread that renders its voices (spec §4).
      const int n = note_.load(std::memory_order_relaxed) & 127;
      lastHit_ = counters_->seqCounter[static_cast<size_t>(n)]++;
      noteKey_ = n;
      noteVel_ = midiVelocity(getVelocity());

      if (link_.slurred) {
        entering_ = true;
        enterPos_ = 0;
        enterSamps_ = std::max(1, static_cast<int>(link_.crossfade * static_cast<Flt>(SAMPLERATE)));
        glideSamps_ = static_cast<int>(link_.glide * static_cast<Flt>(SAMPLERATE));
      }
      const int count = startLayers(DSP::SFZ_TRIGGER_ATTACK, now);
      // Whatever the controllers say: they count when the key comes up.
      keyReleasePending_ = resolveSet(DSP::SFZ_TRIGGER_RELEASE_KEY, nullptr, idx) > 0;
      if (count == 0 && !keyReleasePending_) return; // no region -> voice drops cleanly (§5)
      phase = PLAYING;
    }

    samplerVoice::Layer* samplerVoice::layerSet(int trigger) {
      return layers.data() + static_cast<size_t>(trigger) * DSP::YSE_MAX_REGION_LAYERS;
    }

    int samplerVoice::resolveSet(int trigger, const Flt* controllers,
                                 int out[DSP::YSE_MAX_REGION_LAYERS]) const {
      return DSP::resolveLayers(inst->model, noteKey_, noteVel_, lastHit_, noteRandom_, noteKeys_,
                                controllers, trigger, out);
    }

    int samplerVoice::startLayers(int trigger, const Flt* controllers) {
      int idx[DSP::YSE_MAX_REGION_LAYERS];
      const int count = resolveSet(trigger, controllers, idx);
      startSet(trigger, idx, count);
      return count;
    }

    void samplerVoice::startSet(int trigger, const int* regionIndices, int count) {
      // Fire the choke groups (§4). A note chokes those that arrived before it,
      // so not itself. A release region chokes every note, its own too, but for
      // those that arrived in this same block. A player's notes all arrive before
      // its voices render; without a player they arrive as their voices do.
      std::uint64_t order = noteOrder_;
      if (trigger != DSP::SFZ_TRIGGER_ATTACK)
        order = (counters_ == unplayed_.get() ? counters_->notes : notesSeen_) + 1;
      for (int k = 0; k < count; ++k)
        counters_->choke(inst->model.regions[static_cast<size_t>(regionIndices[k])].chokeGroup,
                         order);

      Layer* set = layerSet(trigger);
      for (int k = 0; k < count; ++k) {
        Layer& L = set[k];
        armLayer(L, regionIndices[k]);
        if (trigger == DSP::SFZ_TRIGGER_ATTACK && link_.slurred) slurLayer(L);
        if (L.shape != nullptr) startShaping(*L.shape);

        // A release sample, and one that a controller started, has no key to end
        // it: it plays to its end whatever its loop_mode.
        if (trigger != DSP::SFZ_TRIGGER_ATTACK || byController_) {
          L.loopMode = DSP::SFZ_ONE_SHOT;
          L.looping = false;
        }
        // A one-shot ends at its sample's end, which silence never reaches.
        if (L.loopMode == DSP::SFZ_ONE_SHOT && L.numCh == 0) L.finished = true;
        if (L.partial) openStream(L);

        // A release sample is rt_decay dB softer for each second the note lasted.
        const Flt decay = inst->model.regions[static_cast<size_t>(regionIndices[k])].rtDecay;
        if (trigger != DSP::SFZ_TRIGGER_ATTACK && decay > 0.0f) {
          const Flt fade = std::pow(10.0f, -decay * static_cast<Flt>(noteSeconds_) / 20.0f);
          L.baseGain *= fade;
          L.gain *= fade;
        }
        outputLevels(L, L.level);
      }
    }

    void samplerVoice::releaseKey() {
      if (!keyReleasePending_) return;
      keyReleasePending_ = false;
      startLayers(DSP::SFZ_TRIGGER_RELEASE_KEY, channelControllers());
    }

    void samplerVoice::releaseNote() {
      // No key was held: it plays on to its end. Or the next note took over: it
      // is fading out already.
      if (byController_ || leaving_) {
        phase = RELEASING;
        return;
      }
      releaseKey(); // a released note's key is up, also for a host that never says so

      // trigger=release belongs to a sounding note: once the samples have run
      // out there is nothing left for the damper to stop (SFZ's rt_dead=off).
      bool sounding = false;
      const Layer* attack = layerSet(DSP::SFZ_TRIGGER_ATTACK);
      for (int k = 0; k < DSP::YSE_MAX_REGION_LAYERS; ++k) {
        if (attack[k].active && !attack[k].finished && !attack[k].sampleDone) sounding = true;
      }

      phase = RELEASING;
      gateOffLayers();
      if (sounding) startLayers(DSP::SFZ_TRIGGER_RELEASE, channelControllers());
    }

    void samplerVoice::gateOffLayers() {
      Layer* attack = layerSet(DSP::SFZ_TRIGGER_ATTACK);
      for (int k = 0; k < DSP::YSE_MAX_REGION_LAYERS; ++k) {
        Layer& L = attack[k];
        if (!L.active || L.finished) continue;
        if (L.loopMode == DSP::SFZ_ONE_SHOT) continue; // one-shot ignores note-off (§7)
        if (!L.releasing) {
          L.releasing = true;
          L.env.gateOff();
          if (L.shape != nullptr) {
            L.shape->filterEg.env.gateOff();
            L.shape->pitchEg.env.gateOff();
          }
          if (L.loopMode == DSP::SFZ_LOOP_SUSTAIN) leaveLoop(L); // play out on release
        }
      }
    }

    void samplerVoice::applyChoke() {
      if (phase == IDLE || chokeFading || leaving_) return; // or silent soon anyway
      bool fast = false, normal = false;
      const Layer* attack = layerSet(DSP::SFZ_TRIGGER_ATTACK); // release samples ring on
      for (int k = 0; k < DSP::YSE_MAX_REGION_LAYERS; ++k) {
        const Layer& L = attack[k];
        if (!L.active || L.finished || L.offBy == 0) continue;
        if (counters_->choked(L.offBy, noteOrder_)) {
          if (L.offMode == DSP::SFZ_OFF_FAST)
            fast = true;
          else
            normal = true;
        }
      }
      if (fast) {
        chokeFading = true;
        chokeFadePos = 0;
      } else if (normal) {
        gateOffLayers();
      }
    }

    void samplerVoice::renderShaped(Layer& L, double speed, const Flt level[2], const Flt step[2],
                                    int blockLen) {
      Shaping& S = *L.shape;
      Flt* out = samples[0].getPtr();
      Flt* right = samples.size() > 1 ? samples[1].getPtr() : nullptr;
      Flt left = level[0], levelRight = level[1];

      const bool gliding = L.glide != 0.0f && glidePos_ < glideSamps_;
      auto speedAt = [&](int at) {
        double cents = static_cast<double>(S.pitch);
        if (gliding) cents += glideAt(glidePos_ + at) * static_cast<double>(L.glide);
        return cents == 0.0 ? speed : speed * std::pow(2.0, cents / 1200.0);
      };

      double from = speedAt(0);
      for (int at = 0; at < blockLen; at += kShapeStep) {
        const int n = std::min(kShapeStep, blockLen - at);
        Flt gain = S.gain;
        advanceShaping(S, n);
        const Flt gainStep = (S.gain - gain) / static_cast<Flt>(n);
        const double to = speedAt(at + n);
        const double speedStep = (to - from) / static_cast<double>(n);

        // Within the capacity set in the constructor: no allocation.
        if (shapeIn_.getLength() != static_cast<UInt>(n)) shapeIn_.resize(static_cast<UInt>(n));
        Flt* in = shapeIn_.getPtr();
        const Flt* sound = in;
        const Flt* soundRight = nullptr; // null: the same as the left
        const auto speedIn = [&](int s) { return from + speedStep * static_cast<double>(s); };
        if (L.stereo) {
          if (shapeRight_.getLength() != static_cast<UInt>(n))
            shapeRight_.resize(static_cast<UInt>(n));
          Flt* inRight = shapeRight_.getPtr();
          readLayer(L, n, speedIn, in, inRight);
          soundRight = inRight;
          if (S.filtered)
            soundRight =
                (*S.rightFilter)(shapeRight_, nullptr, nullptr, nullptr, nullptr, nullptr).getPtr();
        } else {
          readLayer(L, n, speedIn, in, nullptr);
        }
        from = to;
        if (S.filtered)
          sound = S.filter(shapeIn_, nullptr, nullptr, nullptr, nullptr, nullptr).getPtr();

        for (int s = 0; s < n; ++s) {
          gain += gainStep;
          const Flt env = L.env.tick();
          const Flt value = sound[s] * gain * env;
          left += step[0];
          out[at + s] += value * left;
          if (right != nullptr) {
            levelRight += step[1];
            right[at + s] +=
                (soundRight != nullptr ? soundRight[s] * gain * env : value) * levelRight;
          }
        }
      }
    }

    void samplerVoice::renderLayers(int trigger, int blockLen) {
      Flt* out = samples[0].getPtr();
      Flt* right = samples.size() > 1 ? samples[1].getPtr() : nullptr;
      const Flt wheel = getPitchWheel();
      const bool ranged = hasPitchBendRange(); // else it is that of the region
      const Flt rangedBend = getPitchBend() * 100.f; // cents
      Layer* set = layerSet(trigger);
      for (int k = 0; k < DSP::YSE_MAX_REGION_LAYERS; ++k) {
        Layer& L = set[k];
        if (!L.active || L.finished) continue;
        const DSP::sfzRegion& r = inst->model.regions[static_cast<size_t>(L.regionIndex)];
        if (L.controlled && controllersMoving_) applyControllers(L, r, blockLen);

        // The level moves over the block, so a controller never makes it jump.
        Flt target[2];
        outputLevels(L, target);
        Flt level = L.level[0], levelRight = L.level[1];
        const Flt step = (target[0] - level) / static_cast<Flt>(blockLen);
        const Flt stepRight = (target[1] - levelRight) / static_cast<Flt>(blockLen);
        L.level[0] = target[0];
        L.level[1] = target[1];

        const Flt bend = ranged         ? rangedBend
                         : wheel > 0.0f ? wheel * r.bendUp
                                        : -wheel * r.bendDown;
        const double cents = static_cast<double>(bend) + static_cast<double>(L.tuneCents);
        if (cents != L.bendCents) {
          L.bendCents = cents;
          L.bendRatio = std::pow(2.0, cents / 1200.0);
        }
        double speed = L.baseSpeed * L.bendRatio;
        if (L.missing && !L.sampleDone) {
          double moved = L.shape != nullptr ? static_cast<double>(L.shape->pitch) : 0.0; // cents
          if (glidePos_ < glideSamps_) moved += glideAt(glidePos_) * static_cast<double>(L.glide);
          followStream(L, moved == 0.0 ? speed : speed * std::exp2(moved / 1200.0), blockLen);
        }
        if (L.shape != nullptr) {
          const Flt levels[2] = {level, levelRight}, steps[2] = {step, stepRight};
          renderShaped(L, speed, levels, steps, blockLen);
        } else {
          double speedStep = 0.0;
          if (L.glide != 0.0f && glidePos_ < glideSamps_) { // a line over the block
            const double track = static_cast<double>(L.glide) / 1200.0;
            const double from = std::pow(2.0, glideAt(glidePos_) * track);
            const double to = std::pow(2.0, glideAt(glidePos_ + blockLen) * track);
            speedStep = speed * (to - from) / static_cast<double>(blockLen);
            speed *= from;
          }
          const auto speedIn = [&](int) {
            const double now = speed;
            speed += speedStep;
            return now;
          };
          Flt in[kRunOutputs], inRight[kRunOutputs];
          const Flt* soundRight = L.stereo ? inRight : in;
          for (int at = 0; at < blockLen; at += kRunOutputs) {
            const int n = std::min(kRunOutputs, blockLen - at);
            readLayer(L, n, speedIn, in, L.stereo ? inRight : nullptr);
            for (int s = 0; s < n; ++s) {
              const Flt env = L.env.tick();
              level += step;
              out[at + s] += in[s] * level * env;
              if (right != nullptr) {
                levelRight += stepRight;
                right[at + s] += soundRight[s] * levelRight * env;
              }
            }
          }
        }

        // Retire the layer once it can produce no more sound (spec §8): a
        // one-shot ends at its sample end; every other mode ends when its own
        // release EG has finished (so a short layer never cuts a longer one).
        if (L.loopMode == DSP::SFZ_ONE_SHOT) {
          if (L.sampleDone) L.finished = true;
        } else if (L.env.atEnd()) {
          L.finished = true;
        }
        if (L.finished || L.sampleDone) letGo(L);
      }
    }

    void samplerVoice::clearOutput() {
      samples[0] = 0.0f;
      if (samples.size() > 1) samples[1] = 0.0f;
    }

    void samplerVoice::process(SOUND_STATUS& intent) {
      const int blockLen = static_cast<int>(samples[0].getLength());
      clearOutput();

      if (intent == SS_WANTSTOPLAY || intent == SS_WANTSTORESTART) {
        startNote();
        intent = SS_PLAYING;
        if (phase == IDLE) {
          // No region matched (or no instrument) — drop the note cleanly (§5).
          intent = SS_STOPPED;
          return;
        }
        startSlurFade();
      } else if (intent == SS_WANTSTOSTOP || intent == SS_WANTSTOPAUSE) {
        if (phase == IDLE) {
          intent = SS_STOPPED;
          return;
        }
        startSlurFade();
        if (phase != RELEASING) releaseNote(); // take the release edge once
      } else if (intent == SS_PLAYING || intent == SS_PLAYING_FULL_VOLUME) {
        // sustaining; the key can be up already, with a pedal holding the note
        startSlurFade();
        if (!isKeyDown()) releaseKey();
      } else {
        // SS_STOPPED / SS_PAUSED — emit silence, keep state.
        return;
      }

      // Choke scan (§4): a fired choke group targeting one of our layers' off_by
      // either fast-fades us or triggers our release.
      applyChoke();

      smoothControllers(blockLen);
      renderLayers(DSP::SFZ_TRIGGER_ATTACK, blockLen);

      // Fast-choke declick overlay, before the release samples join in.
      if (chokeFading) {
        const Flt fade = static_cast<Flt>(chokeFadeSamps);
        const size_t outputs = std::min<size_t>(2, samples.size());
        for (size_t c = 0; c < outputs; ++c) {
          Flt* out = samples[c].getPtr();
          for (int s = 0; s < blockLen; ++s) {
            Flt g = 1.0f - static_cast<Flt>(chokeFadePos + s) / fade;
            if (g < 0.0f) g = 0.0f;
            out[s] *= g;
          }
        }
        chokeFadePos += blockLen;
        if (chokeFadePos >= chokeFadeSamps) endAttackLayers();
      }
      applySlurs(blockLen);
      if (glidePos_ < glideSamps_) glidePos_ += blockLen;

      renderLayers(DSP::SFZ_TRIGGER_RELEASE, blockLen);
      renderLayers(DSP::SFZ_TRIGGER_RELEASE_KEY, blockLen);
      noteSeconds_ += static_cast<double>(blockLen) / static_cast<double>(SAMPLERATE);
      notesSeen_ = counters_->notes;

      // Settle STOPPED only when every layer has finished — i.e. the longest
      // layer governs the voice's end of life (spec §8) — and no release_key
      // region still waits for the key to come up.
      if (activeLayers() == 0 && !keyReleasePending_) {
        intent = SS_STOPPED;
        phase = IDLE;
      }
    }

    // ---- introspection ----------------------------------------------------

    int samplerVoice::activeLayers() const {
      int n = 0;
      for (const auto& L : layers)
        if (L.active && !L.finished) ++n;
      return n;
    }

    int samplerVoice::layerRegion(int i) const {
      int n = 0;
      for (const auto& L : layers) {
        if (L.active && !L.finished) {
          if (n == i) return L.regionIndex;
          ++n;
        }
      }
      return -1;
    }

    Flt samplerVoice::layerGain(int i) const {
      int n = 0;
      for (const auto& L : layers) {
        if (L.active && !L.finished) {
          if (n == i) return L.gain;
          ++n;
        }
      }
      return 0.0f;
    }

  } // namespace SYNTH
} // namespace YSE
