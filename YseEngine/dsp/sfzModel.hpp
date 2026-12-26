/*
  ==============================================================================

    sfzModel.hpp
    SFZ v1 opcode-subset parser + RT-ready region model (issue #173).

    Implements the contract in docs/design/sfz_opcode_subset.md: an offline
    text parser (slow-pool / setup thread only) that flattens an .sfz file
    into an immutable region table, plus allocation-free region-resolution
    free functions the sampler voice (#174) calls on the audio thread.

    Nothing in this file runs on the audio thread except the functions under
    "Region resolution", which are allocation-free and take only integer and
    float field compares over the immutable table.

  ==============================================================================
*/

#ifndef SFZMODEL_HPP_INCLUDED
#define SFZMODEL_HPP_INCLUDED

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace YSE {
  namespace DSP {

    /// Maximum simultaneous region layers rendered per note (spec §2/§5).
    /// A (note, velocity) cell whose match set exceeds this is truncated by
    /// the deterministic priority rule in resolveLayers(); the parser warns
    /// at parse time when any cell can overflow.
    constexpr int YSE_MAX_REGION_LAYERS = 4;

    /// Sentinel for "unset / resolve from the sample file at load time"
    /// (e.g. loop points that default to the file's embedded markers, or an
    /// end frame that defaults to the last frame). The parser records intent;
    /// the sample loader (#174) resolves sentinels against the decoded file.
    constexpr long SFZ_UNSET = -1;

    /// Sample-table index meaning "this region produces silence" (sample=*silence).
    /// Distinct from a real de-duplicated sample entry.
    constexpr int SFZ_SILENCE_SAMPLE = -2;

    /// "No key": an unset key-switch opcode, or a switch not pressed yet.
    constexpr int SFZ_NO_KEY = -1;

    /// How many different sw_lokey..sw_hikey ranges one instrument keeps
    /// apart, each with its own last-pressed switch. Further ranges share the
    /// last one; the parser warns.
    constexpr int SFZ_MAX_SWITCH_RANGES = 8;

    /// How many MIDI controllers there are. The extended ones of ARIA (128 and
    /// up) are not supported.
    constexpr int SFZ_CONTROLLERS = 128;

    /// How far an LFO goes, controllers included: Hz, and either way in dB (the
    /// level) or cents (the filter and the pitch).
    constexpr float SFZ_MAX_LFO_FREQ = 100.0f;
    constexpr float SFZ_MAX_LFO_DB = 144.0f;
    constexpr float SFZ_MAX_LFO_CENTS = 12000.0f;

    /// The value of every controller of one channel, each in [0, 1].
    using sfzControllerValues = std::array<float, SFZ_CONTROLLERS>;

    /// How a region's sample loops (the SFZ ``loop_mode`` opcode).
    enum sfzLoopMode {
      SFZ_NO_LOOP, ///< Play once from offset to end, then EG release.
      SFZ_ONE_SHOT, ///< Play to completion ignoring note-off (drums).
      SFZ_LOOP_CONTINUOUS, ///< Loop while held and through the release tail.
      SFZ_LOOP_SUSTAIN, ///< Loop only while held; play out on release.
      SFZ_LOOP_FROM_FILE, ///< Not given: loop_continuous when the sample file marks a loop, else
                          ///< no_loop.
    };

    /// What starts a region (the SFZ ``trigger`` opcode).
    enum sfzTrigger {
      SFZ_TRIGGER_ATTACK, ///< The note-on.
      SFZ_TRIGGER_RELEASE, ///< The note's release: key up, and no pedal holds it.
      SFZ_TRIGGER_RELEASE_KEY, ///< The key going up, whatever the pedals do.
      SFZ_TRIGGER_COUNT, ///< How many triggers there are.
    };

    /// What the other held notes must be for a region to start at a note-on
    /// (``trigger=first`` / ``trigger=legato``, which are attack regions with
    /// this condition).
    enum sfzHeldNotes {
      SFZ_HELD_ANY, ///< No condition (``trigger=attack``).
      SFZ_HELD_NONE, ///< No other note is held (``trigger=first``).
      SFZ_HELD_SOME, ///< Another note is held (``trigger=legato``).
    };

    /// How a region is silenced when its off_by group chokes it (the SFZ
    /// ``off_mode`` opcode).
    enum sfzOffMode {
      SFZ_OFF_FAST, ///< Choke via the engine steal-fade (~5 ms declick).
      SFZ_OFF_NORMAL, ///< Choke by triggering the region's own ampeg_release.
    };

    /// Crossfade curve shape (the SFZ ``xf_keycurve`` / ``xf_velcurve`` /
    /// ``xf_cccurve`` opcodes).
    enum sfzCurve {
      SFZ_CURVE_GAIN, ///< Linear-amplitude crossfade curve.
      SFZ_CURVE_POWER, ///< Equal-power crossfade curve (SFZ default).
    };

    /// The filter of a region (the SFZ ``fil_type`` opcode).
    enum sfzFilterType {
      SFZ_FILTER_OFF, ///< None: a type that is not supported.
      SFZ_FILTER_LPF_1P, ///< Low pass, 6 dB per octave, no resonance.
      SFZ_FILTER_LPF_2P, ///< Low pass, 12 dB per octave.
      SFZ_FILTER_HPF_1P, ///< High pass, 6 dB per octave, no resonance.
      SFZ_FILTER_HPF_2P, ///< High pass, 12 dB per octave.
      SFZ_FILTER_BPF_1P, ///< Band pass, 6 dB per octave either side, no resonance.
      SFZ_FILTER_BPF_2P, ///< Band pass, narrower with more resonance.
      SFZ_FILTER_BRF_2P, ///< Band reject; ``brf_1p`` is the same.
    };

    /// One de-duplicated sample referenced by the instrument. Regions that
    /// resolve to the same path share one entry (the memory budget counts
    /// unique files). #173 owns path resolution + de-dup; the actual PCM
    /// residency is populated by the consumer's slow-pool load (#174).
    struct sfzSample {
      std::string path; ///< Resolved absolute-or-relative path; empty for silence.
      bool silence = false; ///< True for sample=*silence (no file).
    };

    /// A range of controller values, 0..127 with both ends included
    /// (``loccN`` / ``hiccN``, ``on_loccN`` / ``on_hiccN``).
    struct sfzControllerRange {
      int controller = 0; ///< 0..127.
      int lo = 0, hi = 127;
    };

    /// A crossfade over controller values 0..127 (``xfin_loccN`` and family).
    /// The defaults fade nothing.
    struct sfzControllerFade {
      int controller = 0; ///< 0..127.
      int inLo = 0, inHi = 0; ///< Silent at inLo, full from inHi on.
      int outLo = 127, outHi = 127; ///< Full up to outLo, silent at outHi.
    };

    /// How far a controller at its top moves a value (``volume_onccN`` and
    /// family).
    struct sfzControllerDepth {
      int controller = 0; ///< 0..127.
      float depth = 0.0f;
    };

    /// What the note's velocity adds to an envelope: this much at the top
    /// (``ampeg_vel2attack`` and family).
    struct sfzEnvelopeVelocity {
      float delay = 0.0f, attack = 0.0f, hold = 0.0f, decay = 0.0f; ///< Seconds.
      float sustain = 0.0f; ///< -1..1, added to the level.
      float release = 0.0f; ///< Seconds.
    };

    /// An envelope that moves the filter or the pitch (``fileg_*``,
    /// ``pitcheg_*``).
    struct sfzEnvelope {
      float delay = 0.0f, attack = 0.0f, hold = 0.0f, decay = 0.0f; ///< Seconds.
      float sustain = 1.0f; ///< 0..1.
      float release = 0.0f; ///< Seconds.
      float depth = 0.0f; ///< Cents at the top of the envelope.
      float depthVelocity = 0.0f; ///< Cents that the velocity adds to the depth.
      sfzEnvelopeVelocity velocity;

      /// The depth for a velocity in [0, 1].
      float depthAt(float v) const {
        return depth + v * depthVelocity;
      }
    };

    /// A sine that moves the level, the filter or the pitch (``amplfo_*``,
    /// ``fillfo_*``, ``pitchlfo_*``).
    struct sfzLfo {
      float delay = 0.0f; ///< Seconds before it starts.
      float fade = 0.0f; ///< Seconds from there to its full depth.
      float freq = 0.0f; ///< Hz.
      float depth = 0.0f; ///< Either way; dB for the level, else cents.
      std::vector<sfzControllerDepth> freqCC; ///< Hz, added to freq.
      std::vector<sfzControllerDepth> depthCC; ///< Added to depth, in its units.

      /// Whether it moves anything, or a controller can make it do so.
      bool active() const {
        return (depth != 0.0f || !depthCC.empty()) && (freq > 0.0f || !freqCC.empty());
      }
    };

    /// Fully flattened, immutable region. All hierarchy (global/master/group)
    /// has been merged at parse time; the voice never walks a chain. Fields
    /// are the RT-ready shape from spec §13 — integer and float compares on the
    /// audio thread, no strings, no allocation on read.
    struct sfzRegion {
      // --- selection (integer compares on the audio thread) ---
      int lokey = 0, hikey = 127; ///< Key range, 0..127.
      int lovel = 1, hivel = 127; ///< Velocity range, 1..127.
      int pitchKeycenter = 60; ///< Note that plays the sample at recorded pitch.
      int seqPosition = 1, seqLength = 1; ///< Round-robin (1/1 = always).
      float lorand = 0.0f, hirand = 1.0f; ///< Random range [lorand, hirand) (0/1 = always).
      int trigger = SFZ_TRIGGER_ATTACK; ///< What starts the region.
      int heldNotes = SFZ_HELD_ANY; ///< Its sfzHeldNotes condition; attack regions only.

      // --- key switches (SFZ_NO_KEY = no condition) ---
      int swLast = SFZ_NO_KEY; ///< Sounds while this is the switch pressed last.
      int swDown = SFZ_NO_KEY; ///< Sounds while this key is down.
      int swUp = SFZ_NO_KEY; ///< Sounds while this key is up.
      int swPrevious = SFZ_NO_KEY; ///< Sounds when this was the note before.
      int swLokey = 0, swHikey = 127; ///< The switches that take over from swLast.
      int switchRange = 0; ///< The slot of that range in sfzKeyState::last.

      // --- controllers (empty = none) ---
      std::vector<sfzControllerRange> ccRanges; ///< Sounds only while all of these hold.
      std::vector<sfzControllerRange> ccTriggers; ///< Starts when a controller enters one.
      std::vector<sfzControllerFade> ccFades; ///< Live crossfades, multiplied.
      int xfCccurve = SFZ_CURVE_POWER;
      std::vector<sfzControllerDepth> volumeCC; ///< dB, added to volumeDb.
      std::vector<sfzControllerDepth> amplitudeCC; ///< Percent, each a factor on the level.
      std::vector<sfzControllerDepth> panCC; ///< Added to pan, in its units.
      std::vector<sfzControllerDepth> tuneCC; ///< Cents, added to the pitch.

      // --- crossfades (NOTE_ON-time constant gains; 0 = unset) ---
      int xfinLokey = 0, xfinHikey = 0, xfoutLokey = 0, xfoutHikey = 0;
      int xfinLovel = 0, xfinHivel = 0, xfoutLovel = 0, xfoutHivel = 0;
      int xfKeycurve = SFZ_CURVE_POWER, xfVelcurve = SFZ_CURVE_POWER;

      // --- choke ---
      int chokeGroup = 0, offBy = 0; ///< 0 = none.
      int offMode = SFZ_OFF_FAST;

      // --- pitch / tuning ---
      float tuneCents = 0.0f; ///< tune / pitch, cents.
      int transposeSemis = 0; ///< transpose, semitones.
      float pitchKeytrack = 100.0f; ///< cents per key (100 = chromatic).
      float bendUp = 200.0f; ///< Cents at the top of the pitch wheel.
      float bendDown = -200.0f; ///< Cents at the bottom of the pitch wheel.

      // --- playback ---
      int sampleIndex =
          SFZ_SILENCE_SAMPLE; ///< Index into sfzInstrument::samples, or SFZ_SILENCE_SAMPLE.
      long offset = 0; ///< Start this many frames in.
      long endFrame = SFZ_UNSET; ///< Last playable frame; SFZ_UNSET = file end.
      int loopMode = SFZ_LOOP_FROM_FILE;
      long loopStart = SFZ_UNSET; ///< SFZ_UNSET = file marker / 0.
      long loopEnd = SFZ_UNSET; ///< SFZ_UNSET = file marker / last frame.

      // --- amplitude ---
      float volumeDb = 0.0f;
      float pan = 0.0f; ///< -100..100.
      float ampVeltrack = 100.0f; ///< percent.
      float rtDecay = 0.0f; ///< Release regions: dB softer per second the note lasted.

      // --- amp EG (seconds; sustain 0..1) ---
      float egDelay = 0.0f, egAttack = 0.0f, egHold = 0.0f, egDecay = 0.0f;
      float egSustain = 1.0f, egRelease = 0.0f;
      sfzEnvelopeVelocity egVelocity; ///< ampeg_vel2*

      // --- filter ---
      float cutoff = -1.0f; ///< Hz; negative = the region has no filter.
      float resonance = 0.0f; ///< dB at the cutoff.
      int filterType = SFZ_FILTER_LPF_2P;
      float filterKeytrack = 0.0f; ///< Cents per key.
      int filterKeycenter = 60; ///< The key that plays at `cutoff`.
      float filterVeltrack = 0.0f; ///< Cents at the top velocity.
      std::vector<sfzControllerDepth> cutoffCC; ///< Cents, added to the cutoff.

      // --- modulation (depth 0 = unused) ---
      sfzEnvelope filterEg, pitchEg;
      sfzLfo ampLfo, filterLfo, pitchLfo;

      /// Whether the region plays through a filter.
      bool filtered() const {
        return cutoff >= 0.0f && filterType != SFZ_FILTER_OFF;
      }
      /// Whether anything but the amplitude envelope and the controllers
      /// shapes it: a filter, an LFO or a pitch envelope.
      bool shaped() const {
        return filtered() || ampLfo.active() || pitchLfo.active() || pitchEg.depth != 0.0f ||
               pitchEg.depthVelocity != 0.0f;
      }
    };

    /// The keyboard as the sw_* opcodes see it. Mutable, so it is not part of
    /// the shared table: whoever plays the instrument keeps one, starting from
    /// sfzInstrument::initialKeys. Plain data, copied without allocating.
    struct sfzKeyState {
      std::array<int, SFZ_MAX_SWITCH_RANGES> last; ///< Per range, the switch pressed last.
      int previous = SFZ_NO_KEY; ///< The note-on before this one.
      std::array<std::uint64_t, 2> down{}; ///< One bit per key that is down.
      bool legato = false; ///< Whether another note was held at the note-on (pressKey()).

      sfzKeyState() {
        last.fill(SFZ_NO_KEY);
      }
      /// Whether `key` (0..127) is down.
      bool isDown(int key) const {
        return ((down[static_cast<std::size_t>(key >> 6)] >> (key & 63)) & 1U) != 0;
      }
    };

    /// A key that selects an articulation (sw_last), for a host to show.
    struct sfzKeySwitch {
      int key = 0; ///< The key, 0..127.
      std::string label; ///< Its sw_label; empty when the file has none.
      bool isDefault = false; ///< Selected before any switch is pressed (sw_default).
    };

    /// A controller that the instrument reacts to or names, for a host to show.
    struct sfzController {
      int number = 0; ///< 0..127.
      std::string label; ///< Its label_ccN; empty when the file has none.
      float start = 0.0f; ///< Its value before the first message, [0, 1] (set_ccN).
    };

    /// A controller that moved to a new value.
    struct sfzControllerEvent {
      int number = -1; ///< 0..127; -1 = no event.
      float value = 0.0f; ///< Its value now, [0, 1].
      float previous = 0.0f; ///< Its value before.
    };

    /// Something in the file that the parser did not use, for a host to show or
    /// a tool to report (issue #1475).
    struct sfzSkipped {
      std::string name; ///< The opcode in lower case, or a header as ``<curve>``.
      std::string value; ///< The first value it was skipped with; empty for a header.
      int count = 0; ///< How many times.
    };

    /// The parser's output: an immutable flattened region table plus the
    /// de-duplicated sample list. Owned (shared) by the voice-group prototype;
    /// this is an engine asset, not sampler-private (spec §10).
    struct sfzInstrument {
      std::vector<sfzRegion> regions; ///< Flattened; index == file order.
      std::vector<sfzSample> samples; ///< De-duped by resolved path.
      std::vector<sfzKeySwitch> keySwitches; ///< The sw_last keys, ascending; empty = none.
      sfzKeyState initialKeys; ///< The keyboard before the first note (sw_default applied).
      std::vector<sfzController> controllers; ///< Ascending; empty = it uses and names none.
      sfzControllerValues startControllers{}; ///< Before the first message (set_ccN applied).
      std::string defaultPath; ///< Effective default_path at end of parse.
      std::string sourceFile; ///< Source .sfz path (for logging), if any.

      bool valid = false; ///< True when at least one region loaded.
      int droppedRegions = 0; ///< Regions dropped (missing/disabled sample).
      bool layerOverflowWarning = false; ///< A (note,vel) cell can exceed the layer bound.

      std::vector<sfzSkipped> skipped; ///< Unknown opcodes and headers, by name.
      std::vector<sfzSkipped> badValues; ///< Known opcodes with a value it cannot use; per region.
      std::vector<std::string> missingSamples; ///< The files not found, each once, in file order.
    };

    // ---- Parsing (offline; slow-pool / setup thread only) -------------------

    /// Parse SFZ text into an immutable instrument. `sfzDir` is the directory
    /// of the source .sfz file (relative sample paths resolve against
    /// default_path, itself relative to sfzDir). `sourceName` is used only in
    /// log messages. Lenient: unknown/OUT opcodes are skipped-and-logged,
    /// malformed values fall back to defaults, regions with an unresolvable
    /// sample are dropped. Never throws.
    sfzInstrument parseSFZ(const std::string& text, const std::string& sfzDir,
                           const std::string& sourceName = std::string());

    /// Read an .sfz file from disk and parse it. Derives `sfzDir` from the
    /// path. If the file is unreadable/empty, returns an instrument with
    /// valid == false (the one hard failure, spec §12).
    sfzInstrument loadSFZ(const std::string& filePath);

    // ---- Region resolution (audio-thread callable; allocation-free) ---------

    /// Whether a region matches a raw (note 0..127, velocity 1..127), ignoring
    /// round-robin, the random range, the key switches, the controllers and the
    /// trigger. Pure integer compares.
    bool regionMatches(const sfzRegion& r, int note, int velocity);

    /// Whether the sw_last / sw_down / sw_up / sw_previous conditions of a
    /// region all hold for `keys`. Pure integer compares.
    bool switchMatches(const sfzRegion& r, const sfzKeyState& keys);

    /// Whether the trigger=first / trigger=legato condition of a region holds
    /// for the note-on that `keys` is of.
    bool heldNotesMatch(const sfzRegion& r, const sfzKeyState& keys);

    /// Whether a controller value in [0, 1] lies in `range`. Values between two
    /// steps of 0..127 belong to the lower one, so ranges that meet (63 and 64)
    /// leave no gap.
    bool controllerInRange(const sfzControllerRange& range, float value);

    /// Whether the loccN / hiccN conditions of a region all hold for
    /// `controllers` (SFZ_CONTROLLERS values). Null holds always.
    bool controllersMatch(const sfzRegion& r, const float* controllers);

    /// Whether `event` starts the region: it brings its controller into an
    /// on_loccN..on_hiccN range that it was not in before.
    bool controllerStarts(const sfzRegion& r, const sfzControllerEvent& event);

    /// Key `note` (0..127) goes down. Updates `keys` and returns the keyboard
    /// the regions of this note must be tested with: the key counts as down and
    /// as the last switch already, `previous` is still the note before it.
    /// `legato` says whether another note is held; the player knows, since a
    /// pedal can hold one too. Allocation-free, O(regions).
    sfzKeyState pressKey(const sfzInstrument& inst, sfzKeyState& keys, int note,
                         bool legato = false);

    /// Key `note` (0..127) goes up.
    void releaseKey(sfzKeyState& keys, int note);

    /// False when `note` is a key switch that sounds no region itself: it only
    /// changes `keys`, so it must not take a voice from a sounding note.
    /// `controllers` as in controllersMatch(). Allocation-free, O(regions).
    bool needsVoice(const sfzInstrument& inst, const sfzKeyState& keys, const float* controllers,
                    int note, int velocity);

    /// Whether `event` starts any region. Allocation-free, O(regions).
    bool needsVoice(const sfzInstrument& inst, const sfzKeyState& keys, const float* controllers,
                    const sfzControllerEvent& event);

    /// Resolve the layer set that `trigger` (an sfzTrigger) starts for
    /// (note, velocity) on hit number `hit` (the note's round-robin counter, 0-based) with the
    /// random number `random` in [0, 1). The caller draws `random` once per note-on, so all regions
    /// of the note test the same number: a region sounds only when lorand <= random < hirand, and
    /// hirand = 1 also covers 1. `keys` is the keyboard at the note-on (pressKey()): a region whose
    /// key switches or trigger=first / legato do not match it does not count, nor does one whose
    /// controller conditions do not hold for `controllers` (see controllersMatch()). Regions with
    /// another trigger do not count either, so release regions never push out an attack layer.
    /// Writes up to YSE_MAX_REGION_LAYERS region indices into `outIndices` (ascending file order)
    /// and returns the count (0..YSE_MAX_REGION_LAYERS). If more than the bound match, the set is
    /// truncated by the deterministic priority rule (spec §5): narrowest velocity range, then
    /// narrowest key range, then last-in-file. Allocation-free and O(regions) — safe on the audio
    /// thread over the immutable table.
    int resolveLayers(const sfzInstrument& inst, int note, int velocity, int hit, float random,
                      const sfzKeyState& keys, const float* controllers, int trigger,
                      int outIndices[YSE_MAX_REGION_LAYERS]);

    /// The same for the regions that `event` starts (on_loccN / on_hiccN), whatever their keys,
    /// velocities and trigger.
    int resolveLayers(const sfzInstrument& inst, const sfzControllerEvent& event, int hit,
                      float random, const sfzKeyState& keys, const float* controllers,
                      int outIndices[YSE_MAX_REGION_LAYERS]);

  } // namespace DSP
} // namespace YSE

#endif // SFZMODEL_HPP_INCLUDED
