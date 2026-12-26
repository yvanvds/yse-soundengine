/*
  ==============================================================================

    samplerVoice.hpp
    SFZ sampler synthesiser voice for YSE::synth (issue #174).

    A SYNTH::dspVoice subclass that renders the #173 RT-ready region table: it
    resolves the layer set for a note at NOTE_ON, and the release samples at the
    note's release or key-up (allocation-free), pitch-tracks each layer through the engine's 4-point
  cubic kernel, loops seamlessly, shapes each layer with its own amplitude EG and, when its region
  asks for them, a filter, filter and pitch EGs and LFOs (issue #1473), and sums up to
    YSE_MAX_REGION_LAYERS layers into one voice. Round-robin and choke groups
    are coordinated through the player's samplerCounters, handed to the voice
    with each note — so the generic synth allocator stays untouched. The sample
    data is shared by clone(), never duplicated.

    Contract: docs/design/sfz_opcode_subset.md (§5 selection, §6 pitch, §7 loop,
    §8 amp EG, §10 buffer sharing, §11 samplerConfig facade).

    Real-time discipline: every per-voice buffer and every per-layer state field
    is sized in the constructor / clone() on the setup pool. process() and the
    render loop allocate nothing, take no lock, and never touch the disk — the
    whole PCM set is resident (spec §9), loaded off the audio thread before the
    prototype is handed to addVoices().

  ==============================================================================
*/

#ifndef YSE_SYNTH_SAMPLERVOICE_HPP
#define YSE_SYNTH_SAMPLERVOICE_HPP

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "dspVoice.hpp"
#include "../dsp/buffer.hpp"
#include "../dsp/fileBuffer.hpp"
#include "../dsp/filters.hpp"
#include "../dsp/sfzModel.hpp"
#include "../headers/types.hpp"

namespace YSE {
  namespace SYNTH {

    /**
     *  @brief One fully-resident, de-duplicated sample (all channels in RAM).
     *
     *  Built once on the setup / slow-pool thread by ``samplerInstrument::load``
     *  and immutable thereafter, so any number of voices read it concurrently on
     *  the audio thread without synchronisation (spec §10). Parallel to
     *  ``sfzInstrument::samples`` (index == sampleIndex).
     */
    struct residentSample {
      std::vector<DSP::fileBuffer> channels; ///< One buffer per source channel.
      long frames = 0; ///< Frame count (per channel).
      Flt sampleRateAdjustment = 1.0f; ///< fileRate / deviceRate (spec §6).
      /** Native rate of the source file in Hz; 0 = unknown. When set, the
       *  playback-speed adjustment is re-derived from the *live* SAMPLERATE at
       *  every note-on, so an instrument that survives a ``system::close()`` /
       *  ``init()`` cycle at another device rate keeps its pitch (issue #637).
       *  When 0 (e.g. a hand-built instrument), the fixed
       *  ``sampleRateAdjustment`` above is used unchanged. */
      Flt fileRate = 0.0f;
      /** The loop that the file marks, in frames, the end included; SFZ_UNSET =
       *  none. For what a region's loop opcodes leave open (issue #1522). */
      long loopStart = DSP::SFZ_UNSET, loopEnd = DSP::SFZ_UNSET;
      bool silence = false; ///< sample=*silence — produces silence, no PCM.
      bool loaded = false; ///< PCM decoded (or silence), ready to render.
    };

    /**
     *  @brief The shared, playable SFZ instrument: region table + resident PCM.
     *
     *  All voices cloned from one prototype share **one** ``samplerInstrument``
     *  (like ``vaParams`` for ``vaVoice``). Playing only reads it, so several
     *  players, on several threads, can share one too. What the notes leave for
     *  later notes is with the player: ``samplerKeyboard``.
     */
    class API samplerInstrument {
    public:
      DSP::sfzInstrument model; ///< Flattened region table (immutable after load).
      std::vector<residentSample> samples; ///< Resident PCM, parallel to model.samples.

      /** @brief Decode every unique sample into RAM. Setup / slow-pool thread
       *  only — never the audio thread. Returns true if the instrument is
       *  playable (valid region table + at least one loaded sample). */
      bool load();

      /** @brief Whether this instrument is playable (valid region table + at
       *  least one resident sample). Computed, so a caller may also build the
       *  model + samples in place without going through ``load``. */
      bool valid() const {
        return model.valid && !samples.empty();
      }
    };

    /**
     *  @brief The round robin and the choke groups of one instrument as one
     *         player plays it (spec §4, issue #1489).
     *
     *  Each ``samplerKeyboard`` has its own, for the voices of its player.
     *  Touched by the thread that renders those voices only, so plain ints: no
     *  atomics, no locks.
     */
    class API samplerCounters {
    public:
      /** @brief Per-key round-robin hit counter. Read+incremented at the
       *  NOTE_ON edge inside process(). */
      std::array<int, 128> seqCounter{};

      /** @brief The same per controller, for the regions one starts
       *         (``on_loccN``). */
      std::array<int, DSP::SFZ_CONTROLLERS> controllerSeqCounter{};

      /** @brief The notes so far. A note's own count is its place in the order
       *         of arrival (``samplerNote::order``), which decides what it
       *         chokes, whichever voice plays it (issue #1504). */
      std::uint64_t notes = 0;

      /** @brief A region of group ``g`` starts: choke the ``off_by=g`` notes
       *         whose order is below ``order``, also one that has yet to start.
       *         Groups above 127 share the last one. */
      void choke(int g, std::uint64_t order);

      /** @brief Whether group ``g`` has choked the note of this ``order``. */
      bool choked(int g, std::uint64_t order) const;

    private:
      // group id -> the order below which its notes are choked, direct-indexed
      // and clamped. 128 covers a full drum kit's worth of choke groups; ids
      // beyond clamp to the last slot.
      static constexpr int kMaxChokeGroups = 128;
      std::array<std::uint64_t, kMaxChokeGroups> chokedBelow{};
    };

    /**
     *  @brief Chainable single-sample convenience facade (spec §11).
     *
     *  Sugar that builds a one-region instrument without an ``.sfz`` file. It
     *  emits the same flattened region model the parser produces, so a
     *  ``samplerConfig`` sampler behaves identically to the equivalent
     *  hand-written one-region file. That includes the loop: a file that marks
     *  one loops while the note sounds (spec §7).
     */
    class API samplerConfig {
    public:
      /** @brief Instrument label (identification only; not an SFZ opcode). */
      samplerConfig& name(const char* n) {
        name_ = n;
        return *this;
      }
      /** @brief Absolute path to the sample file (``sample=``). */
      samplerConfig& file(const char* f) {
        file_ = f;
        return *this;
      }
      /** @brief MIDI channel for addVoices (0 = omni). Not an SFZ opcode. */
      samplerConfig& channel(U8 c) {
        channel_ = c;
        return *this;
      }
      /** @brief Root note — the key that plays the sample untransposed. */
      samplerConfig& root(U8 rootNote) {
        root_ = rootNote;
        return *this;
      }
      /** @brief Playable key range (also the addVoices window). */
      samplerConfig& range(U8 low, U8 high) {
        low_ = low;
        high_ = high;
        return *this;
      }
      /** @brief Amplitude envelope: attack / release (seconds) and a one-shot
       *  length cap (seconds; clamps ``end`` when the region does not loop). */
      samplerConfig& envelope(Flt attack, Flt release, Flt maxLength) {
        attack_ = attack;
        release_ = release;
        maxLength_ = maxLength;
        return *this;
      }

      const std::string& name() const {
        return name_;
      }
      U8 channel() const {
        return channel_;
      }
      U8 low() const {
        return low_;
      }
      U8 high() const {
        return high_;
      }

      /** @brief Build the one-region model this facade describes into ``inst``
       *  and decode its sample. Setup thread only. Returns true on success. */
      bool build(samplerInstrument& inst) const;

    private:
      std::string name_;
      std::string file_;
      U8 channel_ = 0;
      U8 root_ = 60;
      U8 low_ = 0;
      U8 high_ = 127;
      Flt attack_ = 0.0f;
      Flt release_ = 0.1f;
      Flt maxLength_ = 10.0f;
    };

    /**
     *  @brief Amplitude, filter or pitch EG for one layer — allocation-free DAHDSR.
     *
     *  The spec (§8) maps ``ampeg_*`` onto the engine's ``DSP::ADSRenvelope``,
     *  but that envelope's ``generate()`` allocates, and a sampler voice is
     *  reused across notes that resolve to *different* regions with different
     *  ``ampeg_*`` values — so rebuilding it at NOTE_ON would allocate on the
     *  audio path. This lightweight envelope reconfigures its per-sample slopes
     *  with no allocation, exactly the reason ``vaVoice`` introduced ``vaADSR``.
     *  It adds the delay + hold stages the full DAHDSR set needs.
     */
    class sfzADSR {
    public:
      /** @brief (Re)configure from ``ampeg_*`` times (seconds), sustain [0,1]. */
      void configure(Flt delay, Flt attack, Flt hold, Flt decay, Flt sustain, Flt release, Flt sr);
      /** @brief Begin at the delay/attack stage from silence. */
      void gateOn();
      /** @brief Begin past the attack, for a slurred note: at the sustain level
       *         when @p steady, else at the top of the decay. */
      void gateOnSlurred(bool steady);
      /** @brief Whether the sustain level is above 0. */
      bool sustains() const {
        return sus > 0.0f;
      }
      /** @brief Enter the release stage from the current level. */
      void gateOff();
      /** @brief Advance one sample; return the new level. */
      Flt tick();
      /** @brief Whether the release has finished (envelope at rest after gateOff). */
      bool atEnd() const {
        return stage == DONE;
      }
      /** @brief Whether the envelope is producing sound (past IDLE, before DONE). */
      bool active() const {
        return stage != IDLE && stage != DONE;
      }
      /** @brief Reset to rest. */
      void reset() {
        stage = IDLE;
        lvl = 0.0f;
      }

    private:
      enum Stage { IDLE, DELAY, ATTACK, HOLD, DECAY, SUSTAIN, RELEASE, DONE };
      Stage stage = IDLE;
      Flt lvl = 0.0f;
      Flt sus = 1.0f;
      Flt sr = 48000.0f;
      long delaySamps = 0, holdSamps = 0;
      long delayCnt = 0, holdCnt = 0;
      Flt aInc = 1.0f, dInc = 1.0f, rInc = 1.0f;
      Flt rSecs = 0.1f; // release time (seconds); slope resolved at gateOff
    };

    /**
     *  @brief A sine LFO for one layer (``amplfo_*``, ``fillfo_*``,
     *         ``pitchlfo_*``), read every few samples. Controllers can move its
     *         depth and frequency while it runs.
     */
    class sfzLFO {
    public:
      /** @brief (Re)configure and restart, with the delay to come. */
      void configure(const DSP::sfzLfo& lfo, Flt sr);
      /** @brief Go to another depth in a straight line over the next @p samples
       *         (0 = at once), and to another frequency from the phase it is at. */
      void follow(Flt newDepth, Flt newFreq, int samples);
      /** @brief Move @p samples on; return the value there, -depth..depth. */
      Flt advance(int samples);
      /** @brief Whether it moves anything, or a controller can make it do so. */
      bool active() const {
        return running;
      }

    private:
      long wait = 0; // samples of the delay still to come
      double phase = 0.0, phaseStep = 0.0; // in cycles
      Flt fade = 1.0f, fadeStep = 0.0f;
      Flt rate = 48000.0f; // the sample rate
      Flt depth = 0.0f, depthTarget = 0.0f;
      int depthLeft = 0; // samples from the one to the other
      bool running = false; // also at depth 0, while a controller can raise it
    };

    /** @brief What starts a note: the keyboard and the controllers at that
     *         moment. Plain data, copied without allocating. */
    struct samplerNote {
      DSP::sfzKeyState keys;
      DSP::sfzControllerValues controllers{};
      DSP::sfzControllerEvent event; ///< The controller that starts it; none for a key.
      std::uint64_t order = 0; ///< When it arrived: ``samplerCounters::notes``.
      noteLink link; ///< The held notes, and the slur from one of them.
    };

    /**
     *  @brief The key switches of one instrument as one player presses them
     *         (``sw_*``, issue #1471), and the sounds that player's controllers
     *         start (``on_loccN``, issue #1472), with the round robin and the
     *         choke groups of its notes (issue #1489).
     *
     *  Each synth (and each ``DSP::sfzSampler``) has its own, so players that
     *  share a ``samplerInstrument`` never switch or choke each other, nor move
     *  each other's round robin.
     */
    class API samplerKeyboard : public keyboardState {
    public:
      /** @brief The keyboard of @p instrument (not null), its defaults selected. */
      explicit samplerKeyboard(std::shared_ptr<samplerInstrument> instrument);

      bool noteOn(int note, Flt velocity, const Flt* controllers, const noteLink& link) override;
      void noteOff(int note) override;
      void allNotesOff() override;
      bool controller(int number, Flt value, Flt previous, const Flt* controllers) override;
      void startControllers(Flt* controllers) const override;
      const void* instrument() const override {
        return inst.get();
      }

      /** @brief The keyboard and the controllers as the regions of the last
       *         note-on, or of the last controller that started a sound, see
       *         them. */
      const samplerNote& lastNote() const {
        return note;
      }

      /** @brief The round robin and choke groups that the player's voices count
       *         in. They get this keyboard const, but the counting is theirs. */
      samplerCounters& counters() const {
        return played;
      }

      /** @brief Go on from the switches, keys and round robin of @p other, a
       *         keyboard of the same instrument. */
      void continueFrom(const samplerKeyboard& other) {
        keys = other.keys;
        played = other.played;
      }

    private:
      std::shared_ptr<samplerInstrument> inst;
      DSP::sfzKeyState keys; // now
      samplerNote note; // at the last note-on
      mutable samplerCounters played;
      std::array<bool, DSP::SFZ_CONTROLLERS> starts{}; // named by an on_loccN
    };

    /**
     *  @brief SFZ sampler voice — renders the shared region table for one note.
     *
     *  Load an instrument (``loadSFZ`` / ``configure``) into the prototype, then
     *  hand it to ``synth::addVoices``; every clone shares the same immutable
     *  region table and resident PCM (``instrument()``) while keeping its own
     *  independent per-layer playback state.
     *
     *  **Channels.** With one output a stereo sample is summed, half of each
     *  channel, and the regions' ``pan`` is ignored. With two, its left channel
     *  goes to the left output and its right channel to the right one (issue
     *  #1521), a mono sample to both, and ``pan`` is the balance of the two:
     *  ``left = min(1, 1 - pan / 100)``, ``right = min(1, 1 + pan / 100)``. A
     *  synth plays them left and right of the position of the note.
     *
     *  **Controllers.** Volume, amplitude, pan, tuning, crossfades, the cutoff and
     *  the depth and frequency of the LFOs that follow a controller read it live
     *  (``getController``) through a 10 ms smoother, and start at its current
     *  value. Without a player the instrument's start values hold.
     *
     *  **Shaping.** A region with a ``cutoff`` plays through a filter, a biquad
     *  before its envelope and level. The filter and pitch envelopes and the LFOs
     *  are read every 32 samples and move in a straight line between.
     *
     *  **Legato.** Regions with ``trigger=first`` / ``trigger=legato`` play by
     *  whether another note is held. In the legato mode of its synth
     *  (``synth::legato``) a slurred note skips the attack of the sample and of
     *  its envelopes and crossfades with the note before, equal in power; its LFOs
     *  start with the note, delay and fade included. Only a
     *  ``trigger=legato`` region, a recorded transition, then plays from its
     *  start and does not glide.
     */
    class API samplerVoice : public dspVoice {
    public:
      /** @brief Construct an empty mono (or wider) sampler voice. */
      samplerVoice(int outputChannels = 1);

      /** @brief Load and preload an ``.sfz`` file into this prototype. Setup
       *  thread only (parses + decodes off the audio thread). Returns true when
       *  the instrument is playable. */
      bool loadSFZ(const std::string& path);

      /** @brief Build this prototype from a ``samplerConfig`` facade. Setup
       *  thread only. Returns true when the instrument is playable. */
      bool configure(const samplerConfig& cfg);

      /** @brief The shared instrument (region table + resident PCM). Retain to
       *  keep it alive alongside the prototype and its clones. */
      std::shared_ptr<samplerInstrument> instrument() const {
        return inst;
      }

      /** @brief Attach an already-built instrument. Clones made afterwards share
       *  it (the region table + PCM are never duplicated, spec §10). Setup
       *  thread only. */
      samplerVoice& setInstrument(std::shared_ptr<samplerInstrument> i);

      // ---- dspVoice contract -------------------------------------------------

      /** @brief Render one block, honouring and settling ``intent``. Audio-thread only. */
      void process(SOUND_STATUS& intent) override;

      /** @brief Return a new voice sharing this voice's instrument, fresh state. Setup-thread only.
       */
      dspVoice* clone() override;

      /** @brief The key switches, round robin and choke groups of this voice's
       *         instrument, for one player; null without an instrument. */
      std::unique_ptr<keyboardState> createKeyboardState() const override;

      /** @brief Take the key switches and the controllers for the next note from
       *         @p keyboard, a ``samplerKeyboard``, which must outlive the
       *         voice's notes: they count in its ``counters``. A voice that is
       *         never told plays the instrument's default switches, and shares
       *         its round robin and choke groups with the clones of its
       *         prototype. */
      void noteStarting(const keyboardState& keyboard) override;

      /** @brief Fade out over @p crossfade seconds, for the note slurred to this
       *         one. It starts no release regions. */
      void slurAway(Flt crossfade) override;

      /** @brief Store the note frequency (Hz, base) and the raw MIDI note the
       *  region matcher needs. Called by the allocator on NOTE_ON. */
      void frequency(Flt midiNote) override;

      /** @brief Extra pitch in cents for the notes this voice starts from now
       *  on, on top of each region's own tuning; 0 by default. The key still
       *  selects the regions: a class that retunes the keyboard
       *  (``DSP::sfzSampler``'s scales, issue #1159) sets it before the
       *  NOTE_ON. */
      samplerVoice& tune(Flt cents) {
        tune_.store(cents, std::memory_order_relaxed);
        return *this;
      }

      /** @brief The extra pitch set with ``tune``, in cents. */
      Flt tune() const {
        return tune_.load(std::memory_order_relaxed);
      }

      /** @brief Current raw MIDI note number for region selection. */
      int getNote() const {
        return note_.load(std::memory_order_relaxed);
      }

      // ---- test / introspection hooks (audio-thread snapshot) ----------------

      /** @brief Number of layers currently sounding. */
      int activeLayers() const;
      /** @brief Region-table index of sounding layer ``i`` (-1 if none). */
      int layerRegion(int i) const;
      /** @brief The gain of sounding layer ``i`` now, before its envelope and
       *         pan: constant unless controllers move it. */
      Flt layerGain(int i) const;
      /** @brief The round-robin hit number chosen at the last NOTE_ON. */
      int lastHit() const {
        return lastHit_;
      }

    protected:
      /** @brief Copy-construct: share the instrument, reset per-voice state. */
      samplerVoice(const samplerVoice& other);

    private:
      // An envelope of `depth` cents.
      struct Modulator {
        sfzADSR env;
        Flt depth = 0.0f;
        void configure(const DSP::sfzEnvelope& e, Flt velocity);
        Flt advance(int samples); // cents, that many samples on
      };

      // The filter and modulation of a layer, for the regions that have any.
      struct Shaping {
        bool filtered = false;
        DSP::biQuad filter;
        DSP::biQuad* rightFilter = nullptr; // for the right channel of a stereo layer
        int type = DSP::SFZ_FILTER_OFF;
        Flt q = 1.0f;
        double cutoff = 0.0; // Hz, for the note's key and velocity
        Flt controllerCents = 0.0f; // on top of that
        double tuned = -1.0; // Hz the filter is set to
        Modulator filterEg, pitchEg;
        sfzLFO ampLfo, filterLfo, pitchLfo;
        Flt pitch = 0.0f; // cents now, of pitchEg and pitchLfo
        Flt gain = 1.0f; // now, of ampLfo
      };

      // Per-layer playback state. All fields are plain values sized once (the
      // layer array is fixed), so arming a layer allocates nothing.
      struct Layer {
        bool active = false;
        bool finished = false;
        int regionIndex = -1;
        // cached pointers into the shared resident sample (read-only)
        const Flt* ch[2] = {nullptr, nullptr};
        int numCh = 0;
        bool stereo = false; // two channels and two outputs: one to each, not summed
        long frames = 0;
        // playback
        double pos = 0.0; // fractional read position, frames
        double baseSpeed = 1.0; // resample ratio with no bend
        double bendCents = 0.0; // the wheel's and the controllers'
        double bendRatio = 1.0; // that as a factor on baseSpeed
        long offset = 0;
        long endFrame = 0;
        int loopMode = DSP::SFZ_NO_LOOP;
        bool looping = false; // currently wrapping the loop region
        long loopStart = 0, loopEnd = 0;
        double loopWrap = 1.0, loopFrames = 1.0; // the frame after it, and its length
        bool sampleDone = false; // reached endFrame (non-loop / one_shot)
        // amplitude
        Flt baseGain = 1.0f; // volume * veltrack * xfade * rt_decay (set when armed)
        Flt gain = 1.0f; // baseGain times what the controllers make of it
        Flt pan = 0.0f; // -100..100
        Flt tuneCents = 0.0f; // from the controllers
        Flt glide = 0.0f; // how much of the note's glide it follows, 1 = all
        bool controlled = false; // the region follows a controller
        Flt level[2] = {1.0f, 1.0f}; // per output, where the last block ended
        sfzADSR env;
        bool releasing = false;
        Shaping* shape = nullptr; // into shaping_; null = nothing to shape
        // choke
        int offBy = 0, offMode = DSP::SFZ_OFF_FAST;
      };

      // Where the voice is in its own note arc (separate from the intent gate).
      enum Phase { IDLE, PLAYING, RELEASING };

      void clearOutput(); // silence on the outputs this voice writes
      void startNote(); // resolve layers + arm state at the NOTE_ON edge
      Flt drawRandom(); // this note's number in [0, 1) for lorand / hirand
      void releaseKey(); // the key-up edge: start the release_key regions
      void releaseNote(); // the release edge: release the layers, start the release regions
      void gateOffLayers(); // enter release on the attack layers
      Layer* layerSet(int trigger); // the YSE_MAX_REGION_LAYERS layers of one sfzTrigger
      int resolveSet(int trigger, const Flt* controllers,
                     int out[DSP::YSE_MAX_REGION_LAYERS]) const;
      // Arm the regions `trigger` starts under `controllers`; returns how many.
      int startLayers(int trigger, const Flt* controllers);
      void startSet(int trigger, const int* regionIndices, int count);
      void armLayer(Layer& L, int regionIndex);
      void allocateShaping(); // setup thread: room for it, if a region wants any
      void armShaping(Layer& L, const DSP::sfzRegion& r, int key, Flt velocity);
      static void startShaping(Shaping& S); // from its first values, no fade to them
      static void advanceShaping(Shaping& S, int samples);
      static void tuneFilter(Shaping& S, Flt cents); // cents from S.cutoff
      void slurLayer(Layer& L); // skip the attack of an armed layer, let it glide
      void endAttackLayers(); // the note is silent: finish them
      void startSlurFade(); // take up slurAway(), if it was called
      void applySlurs(int blockLen); // the crossfades of a slur, on the outputs
      double glideAt(int samples) const; // cents off the note's pitch, that far into the glide
      void renderLayers(int trigger, int blockLen); // add into the outputs
      // One layer with a filter or modulation, from `level` on.
      void renderShaped(Layer& L, double speed, const Flt level[2], const Flt step[2],
                        int blockLen);
      const Flt* channelControllers() const; // the player's, else the start values
      void followControllers(const DSP::sfzRegion& r); // from now on, from their value now
      void smoothControllers(int blockLen); // one block toward the current values
      // Gain, pan, tuneCents and the shaping; the LFO depths over `lfoSamples`.
      void applyControllers(Layer& L, const DSP::sfzRegion& r, int lfoSamples) const;
      void outputLevels(const Layer& L, Flt level[2]) const; // gain and pan, per output
      void applyChoke(); // scan layers for a fired choke group
      static Flt cubic(const Flt* d, long n, double pos, long loopStart, long loopEnd,
                       bool looping);

      static void moveOn(Layer& L, double speed) {
        L.pos += speed;
        if (L.looping) {
          while (L.pos >= L.loopWrap)
            L.pos -= L.loopFrames;
        } else if (L.pos > static_cast<double>(L.endFrame)) {
          L.sampleDone = true;
        }
      }

      // The sample at the read position of a layer, which moves on by `speed`. Two
      // channels are summed.
      static Flt readSample(Layer& L, double speed) {
        if (L.numCh == 0 || L.sampleDone) return 0.0f;
        Flt value = cubic(L.ch[0], L.frames, L.pos, L.loopStart, L.loopEnd, L.looping);
        if (L.numCh > 1)
          value =
              0.5f * (value + cubic(L.ch[1], L.frames, L.pos, L.loopStart, L.loopEnd, L.looping));
        moveOn(L, speed);
        return value;
      }

      // The same of a stereo layer: its left channel, and the right one in `right`.
      static Flt readStereo(Layer& L, double speed, Flt& right) {
        right = 0.0f;
        if (L.sampleDone) return 0.0f;
        const Flt left = cubic(L.ch[0], L.frames, L.pos, L.loopStart, L.loopEnd, L.looping);
        right = cubic(L.ch[1], L.frames, L.pos, L.loopStart, L.loopEnd, L.looping);
        moveOn(L, speed);
        return left;
      }

      std::shared_ptr<samplerInstrument> inst;
      // One set of YSE_MAX_REGION_LAYERS per sfzTrigger, in enum order, so a
      // release sample never takes a layer from the note itself.
      std::array<Layer, static_cast<size_t>(DSP::YSE_MAX_REGION_LAYERS) * DSP::SFZ_TRIGGER_COUNT>
          layers;
      std::vector<Shaping> shaping_; // one per layer, or empty: no region has any
      std::vector<DSP::biQuad> rightFilters_; // one per Shaping, with two outputs
      DSP::buffer shapeIn_; // what goes into a filter
      DSP::buffer shapeRight_; // the right channel of a stereo layer
      Phase phase = IDLE;
      aInt note_{60};
      aFlt tune_{0.f};
      int lastHit_ = 0;

      // The note being played, kept for the release samples it may start.
      int noteKey_ = 60;
      int noteVel_ = 127;
      Flt noteRandom_ = 0.f;
      DSP::sfzKeyState noteKeys_; // the key switches at its NOTE_ON
      bool byController_ = false; // no key: a controller started it (on_loccN)
      double noteSeconds_ = 0.0; // since NOTE_ON (rt_decay)
      bool keyReleasePending_ = false; // release_key regions wait for the key-up

      // The key switches and controllers of the next note, given at its NOTE_ON.
      // Apart from noteKeys_, because a stolen voice still fades the note before
      // it.
      samplerNote next_;
      samplerCounters* nextCounters_ = nullptr; // null until a player gives them

      // A slur (issue #1474). This note comes in with link_ and leaves with the
      // slurAway() of the next one; each fade counts up to its length in samples.
      noteLink link_;
      bool entering_ = false;
      int enterPos_ = 0, enterSamps_ = 1;
      Flt slurAway_ = -1.0f; // the crossfade asked for, not taken up yet; negative = none
      bool leaving_ = false;
      int leavePos_ = 0, leaveSamps_ = 1;
      int glidePos_ = 0, glideSamps_ = 0; // 0 samples = no glide

      // The round robin and choke groups that this note counts in: the player's,
      // or without one unplayed_, which the clones of one prototype share.
      samplerCounters* counters_ = nullptr;
      std::shared_ptr<samplerCounters> unplayed_;
      std::uint64_t noteOrder_ = 0; // this note's place among them
      std::uint64_t notesSeen_ = 0; // samplerCounters::notes at the last block

      // The controllers that the regions of this note follow, smoothed.
      std::array<Flt, DSP::SFZ_CONTROLLERS> smooth_{};
      std::array<bool, DSP::SFZ_CONTROLLERS> follows_{};
      std::array<int, DSP::SFZ_CONTROLLERS> followed_{}; // their numbers
      int followedCount_ = 0;
      bool controllersMoving_ = false; // this block

      // Random layers: this voice's own generator, seeded from the engine's at
      // the first NOTE_ON and again after YSE::RandomSeed() / Randomize(). A
      // clone does not copy it, so voices draw independent sequences.
      U64 randomState_ = 0;
      UInt randomEpoch_ = 0;
      bool randomSeeded_ = false;

      // Fast-choke declick: a short linear fade to silence then settle STOPPED,
      // the voice-side equivalent of the engine steal-fade for off_mode=fast.
      // Attack layers only: a release sample rings on.
      bool chokeFading = false;
      int chokeFadePos = 0;
      int chokeFadeSamps = 1;
    };

  } // namespace SYNTH
} // namespace YSE

#endif // YSE_SYNTH_SAMPLERVOICE_HPP
