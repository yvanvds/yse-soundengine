/**
  @file
  yse_enums.h — C mirrors of YSE::enums.

  Values MUST stay in lockstep with YseEngine/headers/enums.hpp.
  The file is hand-mirrored; yse_enums_check.cpp static_asserts every value
  against the engine, so a drifted value fails the build.
*/

#ifndef YSE_C_ENUMS_H_INCLUDED
#define YSE_C_ENUMS_H_INCLUDED

#ifdef __cplusplus
extern "C" {
#endif

/** Mirrors YSE::CHANNEL_TYPE in headers/enums.hpp. */
typedef enum YseChannelType {
  YSE_CT_AUTO = 0,
  YSE_CT_MONO = 1,
  YSE_CT_STEREO = 2,
  YSE_CT_QUAD = 3,
  YSE_CT_51 = 4,
  YSE_CT_51SIDE = 5,
  YSE_CT_61 = 6,
  YSE_CT_71 = 7,
  YSE_CT_CUSTOM = 8
} YseChannelType;

/** Mirrors YSE::RECONNECT_STATE in headers/enums.hpp: what the
   yse_system_auto_reconnect() watchdog last did (issue #1027). */
typedef enum YseReconnectState {
  YSE_RS_NONE = 0, /**< No attempt since init, a device open, or the last auto_reconnect call. */
  YSE_RS_RECONNECTING = 1, /**< The last attempt opened nothing; the watchdog tries again. */
  YSE_RS_RESTORED = 2, /**< The last attempt reopened the session's own device. */
  YSE_RS_FELL_BACK_TO_DEFAULT = 3, /**< The default output device was opened instead. */
  YSE_RS_FAILED = 4 /**< The attempt limit was reached; the watchdog stopped trying. */
} YseReconnectState;

/** Mirrors YSE::ERROR_LEVEL in headers/enums.hpp. */
typedef enum YseErrorLevel {
  YSE_EL_NONE = 0,
  YSE_EL_ERROR = 1,
  YSE_EL_WARNING = 2,
  YSE_EL_DEBUG = 3
} YseErrorLevel;

/** Mirrors YSE::OUT_TYPE in headers/enums.hpp (patcher outlet data type). */
typedef enum YseOutType {
  YSE_OUT_INVALID = 0,
  YSE_OUT_BANG = 1,
  YSE_OUT_FLOAT = 2,
  YSE_OUT_INT = 3,
  YSE_OUT_BUFFER = 4,
  YSE_OUT_LIST = 5,
  YSE_OUT_ANY = 6
} YseOutType;

/** Mirrors YSE::DSP::LFO_TYPE in dsp/lfo.hpp. */
typedef enum YseLfoType {
  YSE_LFO_NONE = 0,
  YSE_LFO_SAW = 1,
  YSE_LFO_SAW_REVERSED = 2,
  YSE_LFO_TRIANGLE = 3,
  YSE_LFO_SINE = 4,
  YSE_LFO_SQUARE = 5,
  YSE_LFO_RANDOM = 6
} YseLfoType;

/** Mirrors YSE::SYNTH::VA_WAVEFORM in synth/vaVoice.hpp — the oscillator
   waveform selector for the virtual-analog voice (yse_synth_va_set_osc_wave). */
typedef enum YseVaWaveform {
  YSE_VA_SAW = 0, /**< Band-limited sawtooth. */
  YSE_VA_PULSE = 1, /**< Band-limited pulse with variable width (PWM). */
  YSE_VA_TRIANGLE = 2, /**< Band-limited triangle. */
  YSE_VA_SINE = 3, /**< Sine. */
  YSE_VA_NOISE = 4, /**< White noise. */
  YSE_VA_WAVETABLE = 5 /**< Morph across the wavetable bank. */
} YseVaWaveform;

/** Mirrors YSE::SYNTH::VOICE_TYPE in synth/voiceFactory.hpp — the voice types of
   yse_synth_add_voices. */
typedef enum YseVoiceType {
  YSE_VOICE_SINE = 0, /**< Sine with an ADSR envelope. No parameters. */
  YSE_VOICE_VA = 1, /**< Virtual analog and wavetable. */
  YSE_VOICE_FM = 2, /**< Six-operator FM. No parameters: see yse_synth_fm_set_patch. */
  YSE_VOICE_STRING = 3, /**< A plucked or struck string. */
  YSE_VOICE_MODAL = 4, /**< A struck bar, bell, plate, skin or glass. */
  YSE_VOICE_REED = 5, /**< A clarinet. */
  YSE_VOICE_WAVETABLE = 6, /**< Two wavetable oscillators and a filter. */
  YSE_VOICE_DRUMS = 7, /**< A drum kit on the General MIDI notes. */
  YSE_VOICE_GRANULAR = 8, /**< A sample buffer as a cloud of grains. */
  YSE_VOICE_MATRIX_FM = 9 /**< Six FM operators with a free modulation matrix. */
} YseVoiceType;

/** Mirrors YSE::SYNTH::MONO_MODE in synth/synth.hpp — how yse_synth_mono plays
   the notes of a channel. */
typedef enum YseSynthMonoMode {
  YSE_SYNTH_MONO_OFF = 0, /**< Every note has a voice of its own. */
  YSE_SYNTH_MONO_RETRIGGER = 1, /**< One note at a time. Each one restarts the envelopes. */
  YSE_SYNTH_MONO_LEGATO = 2 /**< One note at a time. While another key is down only the pitch
                                 moves. */
} YseSynthMonoMode;

/** Mirrors YSE::SYNTH::NOTE_PRIORITY in synth/synth.hpp — which of the keys that
   are down sounds in a mono mode. */
typedef enum YseSynthNotePriority {
  YSE_SYNTH_PRIORITY_LAST = 0, /**< The one that was struck last. */
  YSE_SYNTH_PRIORITY_HIGHEST = 1, /**< The highest one. */
  YSE_SYNTH_PRIORITY_LOWEST = 2 /**< The lowest one. */
} YseSynthNotePriority;

/** Mirrors YSE::SYNTH::GLIDE_MODE in synth/synth.hpp — which notes
   yse_synth_glide slides to. */
typedef enum YseSynthGlideMode {
  YSE_SYNTH_GLIDE_ALWAYS = 0, /**< Every note but the first. */
  YSE_SYNTH_GLIDE_HELD = 1 /**< Only a note that starts while another one is held. */
} YseSynthGlideMode;

/** Mirrors YSE::DSP::MODULES::sweepFilter::SHAPE. */
typedef enum YseDspSweepShape {
  YSE_SWEEP_TRIANGLE = 0,
  YSE_SWEEP_SAW = 1,
  YSE_SWEEP_SQUARE = 2
} YseDspSweepShape;

/** Mirrors YSE::DSP::MODULES::basicDelay::DELAY_NR. */
typedef enum YseDspDelayTap {
  YSE_DELAY_TAP_FIRST = 0,
  YSE_DELAY_TAP_SECOND = 1,
  YSE_DELAY_TAP_THIRD = 2
} YseDspDelayTap;

/** Mirrors YSE::DSP::MODULES::chorusMode (chorus.hpp) — the chorus/flanger
   topology switch. */
typedef enum YseChorusMode {
  YSE_CHORUS_MODE_CHORUS = 0, /**< Longer base delay, wide slow sweep. */
  YSE_CHORUS_MODE_FLANGER = 1 /**< Short base delay, feedback comb. */
} YseChorusMode;

/** Mirrors YSE::DSP::MODULES::eqBand (parametricEQ.hpp) — the four fixed
   bands of the parametric EQ. YSE_EQ_BAND_COUNT is the sentinel count. */
typedef enum YseEqBand {
  YSE_EQ_LOW_SHELF = 0,
  YSE_EQ_PEAK_1 = 1,
  YSE_EQ_PEAK_2 = 2,
  YSE_EQ_HIGH_SHELF = 3,
  YSE_EQ_BAND_COUNT = 4
} YseEqBand;

/** Mirrors YSE::DSP::onePole::FREQUENCY_MODE and
   YSE::DSP::stateVariableFilter::FREQUENCY_MODE (filters/onePole.hpp,
   filters/stateVariableFilter.hpp) — how a filter processor reads its
   frequency (issue #1173). */
typedef enum YseDspFrequencyMode {
  YSE_DSP_FREQUENCY_HZ = 0, /**< A frequency in Hz. */
  YSE_DSP_FREQUENCY_LINEAR = 1, /**< 0..1 spanning 0 .. a quarter of the sample rate. */
  YSE_DSP_FREQUENCY_RADIANS = 2 /**< 0..1 read as the filter's frequency coefficient. */
} YseDspFrequencyMode;

/** Mirrors YSE::DSP::filterCoefficients::TYPE (filters/filterCoefficients.hpp)
   — the biquad designs yse_dsp_filter_coefficients_* compute (issue #1173).
   The GAIN* types scale the response by the linear gain. */
typedef enum YseDspFilterType {
  YSE_DSP_FILTER_OFF = 0,
  YSE_DSP_FILTER_LOWPASS = 1,
  YSE_DSP_FILTER_HIGHPASS = 2,
  YSE_DSP_FILTER_BANDPASS = 3,
  YSE_DSP_FILTER_BANDSTOP = 4,
  YSE_DSP_FILTER_PEAKNOTCH = 5,
  YSE_DSP_FILTER_LOWSHELF = 6,
  YSE_DSP_FILTER_HIGHSHELF = 7,
  YSE_DSP_FILTER_RESONANT = 8,
  YSE_DSP_FILTER_ALLPASS = 9,
  YSE_DSP_FILTER_GAINLPASS = 10,
  YSE_DSP_FILTER_GAINHPASS = 11,
  YSE_DSP_FILTER_GAINBPASS = 12,
  YSE_DSP_FILTER_GAINBSTOP = 13,
  YSE_DSP_FILTER_GAINRESONANT = 14,
  YSE_DSP_FILTER_GAINAPASS = 15,
  YSE_DSP_FILTER_TYPE_COUNT = 16 /**< sentinel — number of types; keep last. */
} YseDspFilterType;

/** Mirrors YSE::DSP::filterDesign::RESPONSE (filters/filterDesign.hpp) — the
   shape of a designed filter's response (issue #1296). */
typedef enum YseDspDesignResponse {
  YSE_DSP_DESIGN_LOWPASS = 0,
  YSE_DSP_DESIGN_HIGHPASS = 1,
  YSE_DSP_DESIGN_BANDPASS = 2,
  YSE_DSP_DESIGN_BANDSTOP = 3
} YseDspDesignResponse;

/** Mirrors YSE::DSP::filterDesign::TOPOLOGY (filters/filterDesign.hpp) — the
   family of the analog prototype a filter is designed from (issue #1296). */
typedef enum YseDspDesignTopology {
  YSE_DSP_DESIGN_BUTTERWORTH = 0, /**< Flat passband, monotonic stopband. */
  YSE_DSP_DESIGN_CHEBYSHEV_1 = 1, /**< Passband ripple, the steepest transition. */
  YSE_DSP_DESIGN_CHEBYSHEV_2 = 2 /**< Flat passband, stopband ripple. */
} YseDspDesignTopology;

/** Mirrors YSE::DSP::filterDesign::UNITS (filters/filterDesign.hpp) — how a
   filter design reads its frequencies (issue #1296). */
typedef enum YseDspDesignUnits {
  YSE_DSP_DESIGN_HERTZ = 0, /**< Hz, against the design's sample rate. */
  YSE_DSP_DESIGN_NORMALIZED = 1, /**< 0 .. 1, where 1 is the Nyquist frequency. */
  YSE_DSP_DESIGN_RADIANS = 2 /**< 0 .. pi, where pi is the Nyquist frequency. */
} YseDspDesignUnits;

/** Mirrors YSE::DSP::filterBands::MODE (filters/filterBands.hpp) — what one
   band of a filter editor is (issue #1296). LOWPASS .. ALLPASS share their
   numbers with YseDspFilterType; DISPLAY is a band given as coefficients. */
typedef enum YseDspBandMode {
  YSE_DSP_BAND_DISPLAY = 0,
  YSE_DSP_BAND_LOWPASS = 1,
  YSE_DSP_BAND_HIGHPASS = 2,
  YSE_DSP_BAND_BANDPASS = 3,
  YSE_DSP_BAND_BANDSTOP = 4,
  YSE_DSP_BAND_PEAKNOTCH = 5,
  YSE_DSP_BAND_LOWSHELF = 6,
  YSE_DSP_BAND_HIGHSHELF = 7,
  YSE_DSP_BAND_RESONANT = 8,
  YSE_DSP_BAND_ALLPASS = 9,
  YSE_DSP_BAND_MODE_COUNT = 10 /**< sentinel — number of modes; keep last. */
} YseDspBandMode;

/** Mirrors YSE::DSP::adsr::STAGE (generators/adsr.hpp) — the segment an ADSR
   envelope is in (issue #1298). */
typedef enum YseDspAdsrStage {
  YSE_DSP_ADSR_IDLE = 0, /**< At rest, output 0. */
  YSE_DSP_ADSR_ATTACK = 1,
  YSE_DSP_ADSR_DECAY = 2,
  YSE_DSP_ADSR_SUSTAIN = 3,
  YSE_DSP_ADSR_RELEASE = 4,
  YSE_DSP_ADSR_RETRIGGER = 5 /**< The ramp down to 0 before a restart. */
} YseDspAdsrStage;

/** Mirrors YSE::DSP::curveSegments::SHAPE (generators/curveSegments.hpp) —
   the curve formula of a curved segment (issue #1298). */
typedef enum YseDspCurveShape {
  YSE_DSP_CURVE_POWER = 0, /**< f^((1 + c) / (1 - c)), the .function curve. */
  YSE_DSP_CURVE_EXPONENTIAL = 1 /**< A true exponential. */
} YseDspCurveShape;

/** Mirrors YSE::DSP::zigzag::LOOP (generators/zigzag.hpp) — what a zigzag
   does at the end of its range (issue #1298). */
typedef enum YseDspZigzagLoop {
  YSE_DSP_ZIGZAG_LOOP_OFF = 0, /**< Stop. */
  YSE_DSP_ZIGZAG_LOOP_ON = 1, /**< Start again from the other end. */
  YSE_DSP_ZIGZAG_LOOP_PENDULUM = 2 /**< Turn round. */
} YseDspZigzagLoop;

/** Mirrors YSE::DSP::zigzag::MODE (generators/zigzag.hpp) — what a bang and
   an input signal do (issue #1298). */
typedef enum YseDspZigzagMode {
  YSE_DSP_ZIGZAG_START = 0, /**< A bang jumps to the start; the input is an index. */
  YSE_DSP_ZIGZAG_TRIGGER = 1, /**< The same bang; a falling input is a bang. */
  YSE_DSP_ZIGZAG_STEP = 2 /**< A bang steps to the next point; a falling input is a bang. */
} YseDspZigzagMode;

/** Mirrors YSE::DSP::triggeredRamp::durationMode (generators/triggeredRamp.hpp)
   — when a triggered ramp reads its duration (issue #1298). */
typedef enum YseDspRampDurationMode {
  YSE_DSP_RAMP_DURATION_AT_START = 0, /**< At the trigger, fixed for the ramp. */
  YSE_DSP_RAMP_DURATION_CONTINUOUS = 1 /**< At every sample, rescaling what is left. */
} YseDspRampDurationMode;

/** Mirrors YSE::DSP::phasorRate::syncMode (generators/phasorRate.hpp) — when
   a time-scaled ramp is brought back in phase (issue #1299). */
typedef enum YseDspRateSync {
  YSE_DSP_RATE_SYNC_CYCLE = 0, /**< At every input wrap. */
  YSE_DSP_RATE_SYNC_LOCK = 1, /**< Whenever the multiplier changes. */
  YSE_DSP_RATE_SYNC_OFF = 2 /**< Never (the default). */
} YseDspRateSync;

/** Mirrors YSE::DSP::phasorSubdiv::silent (generators/phasorSubdiv.hpp) — the
   index output of a sub-ramp that does not play (issue #1299). */
typedef enum YseDspSubdivSilent {
  YSE_DSP_SUBDIV_SILENT_HOLD = 0, /**< The index of the last step that played. */
  YSE_DSP_SUBDIV_SILENT_MINUS_ONE = 1 /**< -1. */
} YseDspSubdivSilent;

/** Mirrors YSE::DSP::phasorSubdiv::update (generators/phasorSubdiv.hpp) —
   when a new subdivision or duration pattern lands (issue #1299). */
typedef enum YseDspSubdivUpdate {
  YSE_DSP_SUBDIV_UPDATE_NOW = 0, /**< On the next sample (the default). */
  YSE_DSP_SUBDIV_UPDATE_OUTPUT = 1, /**< When the next output step starts. */
  YSE_DSP_SUBDIV_UPDATE_INPUT = 2 /**< When the input next wraps. */
} YseDspSubdivUpdate;

/** Mirrors YSE::DSP::phasorWhat::TRIGGER_MODE (generators/phasorWhat.hpp) —
   how a ramp is matched against a phase value (issue #1299). */
typedef enum YseDspPhasorWhatMode {
  YSE_DSP_PHASOR_WHAT_ASCENDING = 0,
  YSE_DSP_PHASOR_WHAT_DESCENDING = 1,
  YSE_DSP_PHASOR_WHAT_BOTH = 2, /**< Either way (the default). */
  YSE_DSP_PHASOR_WHAT_EQUALS = 3
} YseDspPhasorWhatMode;

/** Mirrors YSE::DSP::stepCounter::DIRECTION (generators/stepCounter.hpp) —
   which jumps of the input count (issue #1299). */
typedef enum YseDspStepCounterDirection {
  YSE_DSP_STEP_COUNTER_BOTH = 0, /**< Rises and falls (the default). */
  YSE_DSP_STEP_COUNTER_UP = 1,
  YSE_DSP_STEP_COUNTER_DOWN = 2
} YseDspStepCounterDirection;

/** Mirrors YSE::DSP::stepCounter::SYNC (generators/stepCounter.hpp) — when a
   new count sequence takes effect (issue #1299). */
typedef enum YseDspStepCounterSync {
  YSE_DSP_STEP_COUNTER_IMMEDIATE = 0, /**< At once (the default). */
  YSE_DSP_STEP_COUNTER_AFTER_STEP = 1, /**< At the end of the step playing. */
  YSE_DSP_STEP_COUNTER_AFTER_SEQUENCE = 2 /**< At the end of the last step. */
} YseDspStepCounterSync;

/** Mirrors YSE::DSP::stepFunction::SYNC (generators/stepFunction.hpp) — when
   a new breakpoint pattern takes effect (issue #1299). */
typedef enum YseDspStepFunctionSync {
  YSE_DSP_STEP_FUNCTION_IMMEDIATE = 0, /**< On the next sample (the default). */
  YSE_DSP_STEP_FUNCTION_INPUT_RESET = 1, /**< When the input next wraps. */
  YSE_DSP_STEP_FUNCTION_SEQUENCE_END = 2 /**< When the sequence completes. */
} YseDspStepFunctionSync;

/** Mirrors YSE::DSP::sampleHoldMemory::DIRECTION and
   YSE::DSP::signalStash::DIRECTION (generators/sampleHoldMemory.hpp,
   signalStash.hpp), which share their numbers — how a read position moves
   on an advance (issue #1299). */
typedef enum YseDspMemoryDirection {
  YSE_DSP_MEMORY_FORWARD = 0, /**< One place on (the default). */
  YSE_DSP_MEMORY_REVERSE = 1, /**< One place back. */
  YSE_DSP_MEMORY_RANDOM = 2, /**< Any place, with replacement. */
  YSE_DSP_MEMORY_URN = 3 /**< Each place once per round, in random order. */
} YseDspMemoryDirection;

/** Mirrors YSE::DSP::sampleHoldMemory::MODE (generators/sampleHoldMemory.hpp)
   — how the advance trigger is read (issue #1299). */
typedef enum YseDspSashMode {
  YSE_DSP_SASH_LEVEL = 0, /**< A rise past the level advances (the default). */
  YSE_DSP_SASH_INDEX = 1, /**< The trigger is the read position. */
  YSE_DSP_SASH_SUBDIVISION = 2 /**< The trigger is a phase across the memory. */
} YseDspSashMode;

/** Mirrors YSE::DSP::signalStash::TRIGGER_MODE (generators/signalStash.hpp)
   — when a stash trigger fires (issue #1299). */
typedef enum YseDspStashTrigger {
  YSE_DSP_STASH_TRIGGER_ASCENDING = 0, /**< From at or below the level to above (the default). */
  YSE_DSP_STASH_TRIGGER_DESCENDING = 1,
  YSE_DSP_STASH_TRIGGER_BOTH = 2,
  YSE_DSP_STASH_TRIGGER_EQUALS = 3,
  YSE_DSP_STASH_TRIGGER_ZERO_TO_NONZERO = 4,
  YSE_DSP_STASH_TRIGGER_NONZERO_TO_ZERO = 5,
  YSE_DSP_STASH_TRIGGER_PHASE = 6 /**< Passing the level as a 0..1 phase. */
} YseDspStashTrigger;

/** Mirrors YSE::DSP::signalStash::MODE (generators/signalStash.hpp) — where
   a recording goes, or what the output reads (issue #1299). */
typedef enum YseDspStashMode {
  YSE_DSP_STASH_NEXT = 0, /**< The write or read position (the default). */
  YSE_DSP_STASH_INDEX = 1, /**< The place an index names. */
  YSE_DSP_STASH_NORMALIZED = 2 /**< An index as a 0..1 share of the size. */
} YseDspStashMode;

/** Mirrors YSE::DSP::signalStash::RANGE (generators/signalStash.hpp) — how
   an index outside the memory is read (issue #1299). */
typedef enum YseDspStashRange {
  YSE_DSP_STASH_RANGE_ZERO = 0,
  YSE_DSP_STASH_RANGE_EXTEND = 1,
  YSE_DSP_STASH_RANGE_WRAP = 2, /**< The default. */
  YSE_DSP_STASH_RANGE_KEEP = 3
} YseDspStashRange;

/** Mirrors YSE::DSP::signalStash::INTERPOLATION (generators/signalStash.hpp)
   — how an index between places is read (issue #1299). */
typedef enum YseDspStashInterpolation {
  YSE_DSP_STASH_TRUNCATE = 0, /**< The default. */
  YSE_DSP_STASH_LINEAR = 1,
  YSE_DSP_STASH_ROUND = 2
} YseDspStashInterpolation;

/** Mirrors YSE::DSP::snowfall::BOUNDARY_MODE (generators/snowfall.hpp) —
   what a particle's dimension does at a boundary (issue #1299). */
typedef enum YseDspSnowfallBoundary {
  YSE_DSP_SNOWFALL_BOUNCE = 0, /**< Reflect (the default). */
  YSE_DSP_SNOWFALL_END = 1, /**< End the particle. */
  YSE_DSP_SNOWFALL_WRAP = 2, /**< Continue from the other boundary. */
  YSE_DSP_SNOWFALL_CLIP = 3 /**< Stay at the boundary. */
} YseDspSnowfallBoundary;

/** Mirrors YSE::DSP::snowfall::END_MODE (generators/snowfall.hpp) — the
   output once a particle ends (issue #1299). */
typedef enum YseDspSnowfallEnd {
  YSE_DSP_SNOWFALL_END_VALUE = 0, /**< The end value (the default). */
  YSE_DSP_SNOWFALL_CURRENT_VALUE = 1 /**< Hold the last output. */
} YseDspSnowfallEnd;

/** Mirrors YSE::DSP::snowfall::START_MODE (generators/snowfall.hpp) — where
   a particle starts (issue #1299). */
typedef enum YseDspSnowfallStart {
  YSE_DSP_SNOWFALL_START_INITIAL = 0, /**< Around the initial value (the default). */
  YSE_DSP_SNOWFALL_START_CURRENT = 1 /**< Where the last particle left. */
} YseDspSnowfallStart;

/** Mirrors YSE::DSP::BIT_MODE (operators/bitwise.hpp) — how the bitwise
   operators read a float sample as 32 bits (issue #1300). The first word is
   the left operand, the second the right one. */
typedef enum YseDspBitMode {
  YSE_DSP_BIT_RAW = 0, /**< Both operands as their float bit pattern (the default). */
  YSE_DSP_BIT_INTEGER = 1, /**< Both operands converted to 32-bit integers. */
  YSE_DSP_BIT_RAW_INTEGER = 2, /**< The left operand raw, the right one an integer. */
  YSE_DSP_BIT_INTEGER_RAW = 3 /**< The left operand an integer, the right one raw. */
} YseDspBitMode;

/** Mirrors YSE::DSP::bitwise::OP (operators/bitwise.hpp) — the bitwise
   operation (issue #1300). */
typedef enum YseDspBitwiseOp {
  YSE_DSP_BITWISE_AND = 0, /**< 1 where both operands have a 1 (the default). */
  YSE_DSP_BITWISE_OR = 1, /**< 1 where either operand has a 1. */
  YSE_DSP_BITWISE_XOR = 2 /**< 1 where exactly one operand has a 1. */
} YseDspBitwiseOp;

/** Mirrors YSE::DSP::compare::OP (operators/compare.hpp) — the comparison
   applied as `in OP right` (issue #1300). */
typedef enum YseDspCompareOp {
  YSE_DSP_COMPARE_EQUAL = 0, /**< in == right (the default). */
  YSE_DSP_COMPARE_NOT_EQUAL = 1, /**< in != right. */
  YSE_DSP_COMPARE_GREATER = 2, /**< in > right. */
  YSE_DSP_COMPARE_GREATER_EQUAL = 3, /**< in >= right. */
  YSE_DSP_COMPARE_LESS = 4, /**< in < right. */
  YSE_DSP_COMPARE_LESS_EQUAL = 5 /**< in <= right. */
} YseDspCompareOp;

/** Mirrors YSE::DSP::fold::MODE (operators/fold.hpp) — what happens to a
   sample outside the range (issue #1300). */
typedef enum YseDspFoldMode {
  YSE_DSP_FOLD_MODE_FOLD = 0, /**< Reflected back from the limits (the default). */
  YSE_DSP_FOLD_MODE_WRAP = 1, /**< Carried around to the other side. */
  YSE_DSP_FOLD_MODE_CLIP = 2 /**< Pinned to the nearest limit. */
} YseDspFoldMode;

/** Mirrors YSE::DSP::scale::MODE (operators/scale.hpp) — the mapping formula
   (issue #1300). */
typedef enum YseDspScaleMode {
  YSE_DSP_SCALE_MODERN = 0, /**< A power curve on the normalized input (the default). */
  YSE_DSP_SCALE_CLASSIC = 1, /**< The legacy "linedrive" formula. */
  YSE_DSP_SCALE_MODERN_INVERSE = 2 /**< MODERN, inverted for a downward output range. */
} YseDspScaleMode;

/** Mirrors YSE::DSP::trig::FN (operators/trig.hpp) — the function applied
   to each sample, angles in radians (issue #1300). */
typedef enum YseDspTrigFunction {
  YSE_DSP_TRIG_COS = 0, /**< Cosine (the default). */
  YSE_DSP_TRIG_SIN = 1, /**< Sine. */
  YSE_DSP_TRIG_TAN = 2, /**< Tangent. */
  YSE_DSP_TRIG_ACOS = 3, /**< Arc-cosine, input clamped to -1 .. 1. */
  YSE_DSP_TRIG_ASIN = 4, /**< Arc-sine, input clamped to -1 .. 1. */
  YSE_DSP_TRIG_ATAN = 5, /**< Arc-tangent. */
  YSE_DSP_TRIG_COSH = 6, /**< Hyperbolic cosine, input clamped to -88 .. 88. */
  YSE_DSP_TRIG_SINH = 7, /**< Hyperbolic sine, input clamped to -88 .. 88. */
  YSE_DSP_TRIG_TANH = 8, /**< Hyperbolic tangent. */
  YSE_DSP_TRIG_ACOSH = 9, /**< Hyperbolic arc-cosine, input clamped to 1 and above. */
  YSE_DSP_TRIG_ASINH = 10, /**< Hyperbolic arc-sine. */
  YSE_DSP_TRIG_ATANH = 11 /**< Hyperbolic arc-tangent, input clamped inside -1 .. 1. */
} YseDspTrigFunction;

/** Mirrors YSE::DSP::movingAverage::MODE (analysis/movingAverage.hpp) —
   what is averaged (issue #1301). */
typedef enum YseDspAverageMode {
  YSE_DSP_AVERAGE_BIPOLAR = 0, /**< The samples themselves (the default). */
  YSE_DSP_AVERAGE_ABSOLUTE = 1, /**< Their absolute values. */
  YSE_DSP_AVERAGE_RMS = 2 /**< The root mean square. */
} YseDspAverageMode;

/** Mirrors YSE::DSP::sampleCapture::MODE (analysis/sampleCapture.hpp) —
   which samples a full store keeps (issue #1301). */
typedef enum YseDspCaptureMode {
  YSE_DSP_CAPTURE_LAST = 0, /**< The most recent ones (the default). */
  YSE_DSP_CAPTURE_FIRST = 1 /**< The first ones, until cleared. */
} YseDspCaptureMode;

/** Mirrors YSE::DSP::levelMeter::DETECTOR (analysis/levelMeter.hpp) — what
   one window is worth (issue #1301). */
typedef enum YseDspLevelDetector {
  YSE_DSP_LEVEL_PEAK = 0, /**< The largest absolute sample (the default). */
  YSE_DSP_LEVEL_RMS = 1 /**< The root mean square of the window. */
} YseDspLevelDetector;

/** Mirrors YSE::DSP::levelMeter::BALLISTICS (analysis/levelMeter.hpp) — the
   attack, release and offset of standard meters (issue #1301). */
typedef enum YseDspLevelBallistics {
  YSE_DSP_BALLISTICS_FAST = 0, /**< No ballistics, no offset. */
  YSE_DSP_BALLISTICS_VU = 1, /**< 330 ms, 330 ms, -20 dB. */
  YSE_DSP_BALLISTICS_DIN = 2, /**< DIN 45406 PPM: 10 ms, 1500 ms, -14 dB. */
  YSE_DSP_BALLISTICS_BBC = 3, /**< BBC PPM: 10 ms, 3000 ms, -14 dB. */
  YSE_DSP_BALLISTICS_NORDIC = 4, /**< Nordic PPM: 5 ms, 2000 ms, -14 dB. */
  YSE_DSP_BALLISTICS_EBU = 5 /**< EBU digital: 0 ms, 1500 ms, -14 dB. */
} YseDspLevelBallistics;

/** Mirrors YSE::DSP::scopeCapture::MODE (analysis/scopeCapture.hpp) — what a
   trace's points hold (issue #1301). */
typedef enum YseDspScopeMode {
  YSE_DSP_SCOPE_WAVEFORM = 0, /**< A point's minimum and maximum sample. */
  YSE_DSP_SCOPE_XY = 1 /**< A point's first X sample and the Y beside it. */
} YseDspScopeMode;

/** Mirrors YSE::DSP::scopeCapture::TRIGGER (analysis/scopeCapture.hpp) — when
   a new trace starts (issue #1301). */
typedef enum YseDspScopeTrigger {
  YSE_DSP_SCOPE_TRIGGER_NONE = 0, /**< At once (the default). */
  YSE_DSP_SCOPE_TRIGGER_UP = 1, /**< On a rise through the level. */
  YSE_DSP_SCOPE_TRIGGER_DOWN = 2 /**< On a fall through the level. */
} YseDspScopeTrigger;

/** Mirrors YSE::DSP::spectrumAnalyzer::MODE (analysis/spectrumAnalyzer.hpp)
   — what a frame's bins hold (issue #1301). */
typedef enum YseDspSpectrumMode {
  YSE_DSP_SPECTRUM_AMPLITUDE = 0, /**< Each bin's magnitude (the default). */
  YSE_DSP_SPECTRUM_PHASE = 1 /**< Each bin's phase in radians. */
} YseDspSpectrumMode;

/** Mirrors YSE::DSP::plotData::SCALE (analysis/plotData.hpp) — how a plot
   axis is spread (issue #1301). */
typedef enum YseDspPlotScale {
  YSE_DSP_PLOT_LINEAR = 0, /**< Evenly (the default). */
  YSE_DSP_PLOT_LOG = 1 /**< Logarithmically. */
} YseDspPlotScale;

/** Mirrors YSE::DSP::plotData::FILTER (analysis/plotData.hpp) — what a
   subplot's published values are (issue #1301). */
typedef enum YseDspPlotFilter {
  YSE_DSP_PLOT_FILTER_NONE = 0, /**< The values as they are (the default). */
  YSE_DSP_PLOT_FILTER_ATODB = 1 /**< AmpToDb of every value. */
} YseDspPlotFilter;

/** Mirrors YSE::DSP::pitchShifter::QUALITY (delay/pitchShifter.hpp) — the
   algorithm of a pitch shifter or a retune (issue #1302). */
typedef enum YseDspPitchQuality {
  YSE_DSP_PITCH_BASIC = 0, /**< Granular, 1024-sample grains: the least latency (the default). */
  YSE_DSP_PITCH_GOOD = 1, /**< Granular, 2048-sample grains. */
  YSE_DSP_PITCH_BETTER = 2, /**< Phase vocoder, 2048-sample frames at an overlap of 4. */
  YSE_DSP_PITCH_BEST = 3 /**< Phase vocoder, 4096-sample frames at an overlap of 8. */
} YseDspPitchQuality;

/** Mirrors YSE::DSP::lookaheadLimiter::MODE (dynamics/lookaheadLimiter.hpp) —
   how the gain recovers after a peak (issue #1302). */
typedef enum YseDspLimiterMode {
  YSE_DSP_LIMITER_LINEAR = 0, /**< A straight line from gain 0 to 1 in the release time. */
  YSE_DSP_LIMITER_EXPONENTIAL = 1 /**< A one-pole curve, the release time its time constant
                                     (the default). */
} YseDspLimiterMode;

/** Mirrors YSE::DSP::SAMPLE_WINDOW (sampling/sampleBuffer.hpp) — the window
   yse_dsp_sample_buffer_apply_window multiplies a buffer by (issue #1303). */
typedef enum YseDspSampleWindow {
  YSE_DSP_WINDOW_TRIANGLE = 0,
  YSE_DSP_WINDOW_HAMMING = 1,
  YSE_DSP_WINDOW_HANNING = 2,
  YSE_DSP_WINDOW_BLACKMAN = 3,
  YSE_DSP_WINDOW_WELCH = 4,
  YSE_DSP_WINDOW_KAISER = 5 /**< Shaped by the beta argument. */
} YseDspSampleWindow;

/** Mirrors YSE::DSP::SAMPLE_FILE (sampling/sampleBuffer.hpp) — the file
   format a buffer is saved as (issue #1303). */
typedef enum YseDspSampleFile {
  YSE_DSP_SAMPLE_FILE_AUTO = 0, /**< From the extension: .aif / .aiff, .flac, else WAV. */
  YSE_DSP_SAMPLE_FILE_WAV = 1, /**< WAV, 32-bit float. */
  YSE_DSP_SAMPLE_FILE_AIFF = 2, /**< AIFF, 32-bit float. */
  YSE_DSP_SAMPLE_FILE_FLAC = 3 /**< FLAC, 24-bit integer. */
} YseDspSampleFile;

/** Mirrors YSE::DSP::GROOVE_LOOP (sampling/groovePlayer.hpp) — what a groove
   player does at its loop points (issue #1303). */
typedef enum YseDspGrooveLoop {
  YSE_DSP_GROOVE_LOOP_OFF = 0, /**< Play through them, to an end of the buffer (the default). */
  YSE_DSP_GROOVE_LOOP_ON = 1, /**< Jump back to the other loop point. */
  YSE_DSP_GROOVE_LOOP_PENDULUM = 2 /**< Turn round: back and forth. */
} YseDspGrooveLoop;

/** Mirrors YSE::DSP::tableLookup::interpolation (sampling/tableLookup.hpp)
   (issue #1303). */
typedef enum YseDspTableInterp {
  YSE_DSP_TABLE_INTERP_NONE = 0, /**< The entry at or below the index (the default). */
  YSE_DSP_TABLE_INTERP_LINEAR = 1, /**< A straight line between the two around it. */
  YSE_DSP_TABLE_INTERP_ROUND = 2 /**< The nearest entry. */
} YseDspTableInterp;

/** Mirrors YSE::DSP::tableLookup::outOfRange (issue #1303). */
typedef enum YseDspTableExtend {
  YSE_DSP_TABLE_ZERO = 0, /**< 0 (the default). */
  YSE_DSP_TABLE_EXTEND = 1, /**< The first or the last entry. */
  YSE_DSP_TABLE_WRAP = 2, /**< The entry a repeating table reaches. */
  YSE_DSP_TABLE_HOLD = 3 /**< The output as it was. */
} YseDspTableExtend;

/** Mirrors YSE::DSP::tableLookup::inputMode (issue #1303). */
typedef enum YseDspTableMode {
  YSE_DSP_TABLE_LOOKUP = 0, /**< The input is the index (the default). */
  YSE_DSP_TABLE_INCREMENT = 1, /**< A trigger steps to the next entry. */
  YSE_DSP_TABLE_RANDOM = 2 /**< A trigger draws an entry at random. */
} YseDspTableMode;

/** Mirrors YSE::DSP::tableLookup::triggerMode (issue #1303). */
typedef enum YseDspTableTrigger {
  YSE_DSP_TABLE_TRIGGER_RISING = 0, /**< A change from 0 to anything else (the default). */
  YSE_DSP_TABLE_TRIGGER_CHANGE = 1 /**< Any change. */
} YseDspTableTrigger;

/** Mirrors YSE::DSP::waveReader::interpolation (sampling/waveReader.hpp)
   (issue #1303). */
typedef enum YseDspWaveInterp {
  YSE_DSP_WAVE_INTERP_NONE = 0,
  YSE_DSP_WAVE_INTERP_LINEAR = 1, /**< The default. */
  YSE_DSP_WAVE_INTERP_LINEAR_LOW = 2, /**< Reads as LINEAR. */
  YSE_DSP_WAVE_INTERP_COSINE = 3,
  YSE_DSP_WAVE_INTERP_CUBIC = 4,
  YSE_DSP_WAVE_INTERP_SPLINE = 5,
  YSE_DSP_WAVE_INTERP_HERMITE = 6 /**< Shaped by the bias and tension. */
} YseDspWaveInterp;

/** Mirrors YSE::DSP::timeStretch::QUALITY (sampling/timeStretch.hpp)
   (issue #1303). */
typedef enum YseDspStretchQuality {
  YSE_DSP_STRETCH_BASIC = 0, /**< 1024-sample frames, overlap 4. */
  YSE_DSP_STRETCH_GOOD = 1, /**< 2048-sample frames, overlap 4. */
  YSE_DSP_STRETCH_BETTER = 2, /**< 2048-sample frames, overlap 8 (the default). */
  YSE_DSP_STRETCH_BEST = 3 /**< 4096-sample frames, overlap 8. */
} YseDspStretchQuality;

/** Mirrors YSE::DSP::timeStretch::MODE (issue #1303). */
typedef enum YseDspStretchMode {
  YSE_DSP_STRETCH_MODE_BASIC = 0, /**< The quality's frame, no transient handling (the default). */
  YSE_DSP_STRETCH_MONOPHONIC = 1, /**< Half frames, for one voice. */
  YSE_DSP_STRETCH_RHYTHMIC = 2, /**< Half frames, transients kept, sensitive. */
  YSE_DSP_STRETCH_GENERAL = 3, /**< The quality's frame, transients kept. */
  YSE_DSP_STRETCH_POLYPHONIC = 4, /**< Double frames, transients kept. */
  YSE_DSP_STRETCH_PADS = 5, /**< Double frames, no transient handling. */
  YSE_DSP_STRETCH_EXTREME = 6, /**< Four times the frame, for very long stretches. */
  YSE_DSP_STRETCH_EFFICIENT = 7 /**< Half frames at an overlap of 4. */
} YseDspStretchMode;

/** Mirrors YSE::DSP::timeStretch::MARKER_ERROR — why a marker list was
   refused (issue #1303). */
typedef enum YseDspStretchMarkerError {
  YSE_DSP_MARKERS_OK = 0, /**< Accepted. */
  YSE_DSP_MARKER_NOT_FINITE = 1, /**< A time is not a finite number. */
  YSE_DSP_MARKER_NEGATIVE = 2, /**< A time is below 0. */
  YSE_DSP_MARKER_SOURCE_ORDER = 3, /**< A source time is not after the one before. */
  YSE_DSP_MARKER_DESTINATION_ORDER = 4, /**< A destination time is not after the one before. */
  YSE_DSP_MARKER_STRETCH = 5, /**< A segment's stretch is out of range. */
  YSE_DSP_MARKER_PITCH = 6 /**< A pitch is below 0 or not finite. */
} YseDspStretchMarkerError;

/** Mirrors YSE::DSP::waveformView::MODE (sampling/waveformView.hpp) — what a
   mouse gesture does (issue #1303). */
typedef enum YseDspWaveformMode {
  YSE_DSP_WAVEFORM_NONE = 0, /**< Nothing: display only. */
  YSE_DSP_WAVEFORM_SELECT = 1, /**< Select from the click to the mouse (the default). */
  YSE_DSP_WAVEFORM_LOOP = 2, /**< Move the nearer selection edge. */
  YSE_DSP_WAVEFORM_MOVE = 3, /**< Scroll and zoom the display. */
  YSE_DSP_WAVEFORM_DRAW = 4 /**< Write the samples. */
} YseDspWaveformMode;

/** Mirrors YSE::DSP::waveformView::OUTPUT — when a gesture reports the
   selection (issue #1303). */
typedef enum YseDspWaveformOutput {
  YSE_DSP_WAVEFORM_OUTPUT_NONE = 0,
  YSE_DSP_WAVEFORM_OUTPUT_DOWN = 1,
  YSE_DSP_WAVEFORM_OUTPUT_UP = 2,
  YSE_DSP_WAVEFORM_OUTPUT_DOWNUP = 3,
  YSE_DSP_WAVEFORM_OUTPUT_CONTINUOUS = 4 /**< Down, every drag and up (the default). */
} YseDspWaveformOutput;

/** Mirrors YSE::DSP::waveformView::SNAP — what a selection time snaps to
   (issue #1303). */
typedef enum YseDspWaveformSnap {
  YSE_DSP_WAVEFORM_SNAP_NONE = 0, /**< The default. */
  YSE_DSP_WAVEFORM_SNAP_GRID = 1,
  YSE_DSP_WAVEFORM_SNAP_TICK = 2,
  YSE_DSP_WAVEFORM_SNAP_ZERO = 3 /**< The nearest zero crossing. */
} YseDspWaveformSnap;

/** Mirrors YSE::DSP::waveformView::UNIT — what the grid and the line are
   counted in (issue #1303). */
typedef enum YseDspWaveformUnit {
  YSE_DSP_WAVEFORM_MS = 0, /**< Milliseconds (the default). */
  YSE_DSP_WAVEFORM_SAMPLES = 1, /**< Samples at the buffer's rate. */
  YSE_DSP_WAVEFORM_PHASE = 2, /**< A fraction of the buffer's length. */
  YSE_DSP_WAVEFORM_BPM = 3 /**< Bars (the grid) and beats (the line) at the tempo. */
} YseDspWaveformUnit;

/** Mirrors YSE::DSP::waveformView::MOUSE — a mouse state (issue #1303). */
typedef enum YseDspWaveformMouse {
  YSE_DSP_WAVEFORM_UP = 0, /**< The button came up. */
  YSE_DSP_WAVEFORM_DOWN = 1, /**< The button went down. */
  YSE_DSP_WAVEFORM_DRAG = 2 /**< The mouse moved with the button down. */
} YseDspWaveformMouse;

/** Where a file task of a streaming processor is (yse_dsp_streaming.h, issue
   #1304), as yse_dsp_file_task_poll reports it. Owned by the C API: the
   engine has no task table of its own for a standalone processor, so its
   drift guard is the static_assert in yse_enums_check.cpp. */
typedef enum YseDspFileTaskState {
  YSE_DSP_FILE_TASK_UNKNOWN = 0, /**< No such task: never issued, or its result was taken. */
  YSE_DSP_FILE_TASK_PENDING = 1, /**< Waiting for the background thread, or running there. */
  YSE_DSP_FILE_TASK_DONE = 2, /**< Finished, and the engine call succeeded. */
  YSE_DSP_FILE_TASK_FAILED = 3 /**< Finished, refused by the engine, or never run. */
} YseDspFileTaskState;

/** Mirrors YSE::DSP::filePlaylist::SETTING (sampling/filePlaylist.hpp) — a
   setting a playlist clip has of its own or from the playlist (issue #1304). */
typedef enum YseDspPlaylistSetting {
  YSE_DSP_PLAYLIST_LOOP = 0, /**< 1 loops, 0 does not. */
  YSE_DSP_PLAYLIST_SPEED = 1, /**< The playback speed, 1 normal, below 0 backward. */
  YSE_DSP_PLAYLIST_PITCHSHIFT = 2, /**< The pitch shift as a ratio, above 0. */
  YSE_DSP_PLAYLIST_PITCHSHIFTCENT = 3, /**< The pitch shift in cents, on top. */
  YSE_DSP_PLAYLIST_TIMESTRETCH = 4, /**< 1: the speed changes only the tempo. */
  YSE_DSP_PLAYLIST_QUALITY = 5, /**< The pitch shifter's quality, 0 to 3. */
  YSE_DSP_PLAYLIST_SETTINGS = 6 /**< How many there are; not a setting. */
} YseDspPlaylistSetting;

/** Mirrors YSE::DSP::fileRecorder::FILE_TYPE (sampling/fileRecorder.hpp) —
   the kind of file a recorder makes (issue #1304). */
typedef enum YseDspRecorderFileType {
  YSE_DSP_RECORDER_FILE_AUTO = 0, /**< By the extension; AIFF for an unknown one. */
  YSE_DSP_RECORDER_FILE_AIFF = 1,
  YSE_DSP_RECORDER_FILE_WAV = 2,
  YSE_DSP_RECORDER_FILE_FLAC = 3, /**< 8, 16 or 24-bit integers; 24 for another type. */
  YSE_DSP_RECORDER_FILE_OGG = 4, /**< Vorbis; takes no sample type. */
  YSE_DSP_RECORDER_FILE_AU = 5,
  YSE_DSP_RECORDER_FILE_CAF = 6,
  YSE_DSP_RECORDER_FILE_W64 = 7,
  YSE_DSP_RECORDER_FILE_RAW = 8 /**< Headerless. */
} YseDspRecorderFileType;

/** Mirrors YSE::DSP::fileRecorder::SAMPLE_TYPE — how a recorder stores each
   sample (issue #1304). */
typedef enum YseDspRecorderSampleType {
  YSE_DSP_RECORDER_INT8 = 0,
  YSE_DSP_RECORDER_INT16 = 1, /**< The default. */
  YSE_DSP_RECORDER_INT24 = 2,
  YSE_DSP_RECORDER_INT32 = 3,
  YSE_DSP_RECORDER_FLOAT32 = 4,
  YSE_DSP_RECORDER_FLOAT64 = 5,
  YSE_DSP_RECORDER_MULAW = 6,
  YSE_DSP_RECORDER_ALAW = 7
} YseDspRecorderSampleType;

/** Mirrors YSE::DSP::fileRecorder::DITHER — what is added before integer
   samples are quantized (issue #1304). */
typedef enum YseDspRecorderDither {
  YSE_DSP_RECORDER_DITHER_OFF = 0, /**< Nothing (the default). */
  YSE_DSP_RECORDER_DITHER_TRIANGULAR = 1, /**< Triangular noise of one step either way. */
  YSE_DSP_RECORDER_DITHER_NOISE_SHAPED = 2 /**< The same, with first-order error feedback. */
} YseDspRecorderDither;

/** Mirrors YSE::DSP::fileRecorder::QUANTIZE — how integer samples are
   quantized (issue #1304). */
typedef enum YseDspRecorderQuantize {
  YSE_DSP_RECORDER_ROUND = 0, /**< To the nearest step (the default). */
  YSE_DSP_RECORDER_FLOOR = 1 /**< To the step below. */
} YseDspRecorderQuantize;

/** Mirrors YSE::DSP::mixMatrix's EXCLUSIVE_* constants (routing/mixMatrix.hpp)
   — what a new connection disconnects (issue #1305). */
typedef enum YseDspMixExclusive {
  YSE_DSP_MIX_EXCLUSIVE_OFF = 0, /**< No connection limits another. */
  YSE_DSP_MIX_EXCLUSIVE_INPUTS = 1, /**< An input reaches one output at a time. */
  YSE_DSP_MIX_EXCLUSIVE_OUTPUTS = 2, /**< An output hears one input at a time. */
  YSE_DSP_MIX_EXCLUSIVE_BOTH = 3 /**< Both. */
} YseDspMixExclusive;

/** Mirrors YSE::DSP::stftWindow::TYPE (spectral/stft.hpp) — the window a
   short-time Fourier transform weights its frames with (issue #1305). */
typedef enum YseDspStftWindow {
  YSE_DSP_STFT_SQUARE = 0, /**< 1 everywhere: no window. */
  YSE_DSP_STFT_TRIANGLE = 1,
  YSE_DSP_STFT_HANNING = 2, /**< The default. */
  YSE_DSP_STFT_HAMMING = 3,
  YSE_DSP_STFT_BLACKMAN = 4
} YseDspStftWindow;

/** Mirrors YSE::DSP::vectral::MODE (spectral/vectral.hpp) — how a value is
   smoothed against the frames before (issue #1305). */
typedef enum YseDspVectralMode {
  YSE_DSP_VECTRAL_RAMPSMOOTH = 0, /**< A straight ramp over a number of frames. */
  YSE_DSP_VECTRAL_SLIDE = 1, /**< A part of the distance each frame. */
  YSE_DSP_VECTRAL_DELTACLIP = 2 /**< A limited change per frame. */
} YseDspVectralMode;

/** Mirrors YSE::DSP::MODULES::compressorDetector (compressor.hpp) — the
   level-detector mode. */
typedef enum YseCompressorDetector {
  YSE_COMPRESSOR_DETECT_PEAK = 0, /**< Instantaneous linked peak. */
  YSE_COMPRESSOR_DETECT_RMS = 1 /**< Short mean-square window. */
} YseCompressorDetector;

/** Mirrors YSE::DSP::saturator::SHAPE (saturator.hpp) — the curve of the
   saturation effect. */
typedef enum YseSaturatorShape {
  YSE_SATURATOR_SOFT = 0, /**< tanh. */
  YSE_SATURATOR_HARD = 1, /**< Cut off at -1 and 1. */
  YSE_SATURATOR_ASYMMETRIC = 2, /**< A soft curve with even harmonics. */
  YSE_SATURATOR_FOLD = 3 /**< A sine: folds a loud signal back. */
} YseSaturatorShape;

/** Mirrors YSE::PATCHER::pCategory in patcher/pEnums.h. The patcher
   registry exposes this through the metadata API so binding-side
   documentation generators can group objects without inspecting the
   engine source. Values are only ever appended, so a number a host stored
   keeps its meaning. GENERIC is the fallback for an object that fits no
   other category. */
typedef enum YsePCategory {
  YSE_PCAT_UNSET = 0,
  YSE_PCAT_OSC = 1, /**< Signal generators (~sine, ~noise, ~line, ...). */
  YSE_PCAT_FILTER = 2, /**< Filters. */
  YSE_PCAT_MATH = 3, /**< Arithmetic, conversion, analysis. */
  YSE_PCAT_GENERIC = 4, /**< Uncategorisable fallback. */
  YSE_PCAT_GUI = 5, /**< User-facing controls and message boxes. */
  YSE_PCAT_TIME = 6, /**< Timing utilities (.metro, .delay, .line, ...). */
  YSE_PCAT_MIDI = 7, /**< MIDI formatting, parsing and device I/O. */
  YSE_PCAT_ROUTING = 8, /**< Steering messages (.gate, .route, .sel, ...). */
  YSE_PCAT_CONTROL = 9, /**< Control flow and ordering (.trigger, .uzi, ...). */
  YSE_PCAT_LIST = 10, /**< Building and taking apart lists (.pack, .zl, ...). */
  YSE_PCAT_STRING = 11, /**< Symbols and text (.sprintf, .regexp, ...). */
  YSE_PCAT_COLLECTION = 12, /**< Stores (.coll, .table, .bag, ...). */
  YSE_PCAT_DICT = 13, /**< The .dict family. */
  YSE_PCAT_ARRAY = 14, /**< The .array family. */
  YSE_PCAT_RANDOM = 15, /**< Random and probabilistic sources. */
  YSE_PCAT_IO = 16, /**< Audio and host I/O (~adc, ~dac, .s, .r, .print, ...). */
  YSE_PCAT_ENCAPSULATION = 17, /**< Subpatchers and their inlets/outlets. */
  YSE_PCAT_SEQUENCE = 18, /**< Timed recorders / players (.seq, .mtr, .qlist). */
  YSE_PCAT_ANALYSIS = 19, /**< Signal analysis and metering (~snapshot, ~peakamp, ~zerox, ...). */
  YSE_PCAT_DYNAMICS = 20, /**< Dynamics processing (~comp, ~limi, ~peaklim, ~multiband, ...). */
  YSE_PCAT_SAMPLING = 21, /**< Recording into and playing from buffers (~play, ~groove, ...). */
  YSE_PCAT_SPECTRAL = 22, /**< FFT and frequency-domain processing (~fft, ~pfft, ...). */
  YSE_PCAT_DELAY = 23 /**< Delay lines and feedback structures (~tapin, ~tapout, ~comb, ...). */
} YsePCategory;

/** Bitmask of message types an inlet accepts; mirrors
   YSE::PATCHER::InletType. OR the flags together; check with `&`. */
typedef enum YseInletAccepts {
  YSE_IN_ACCEPTS_BUFFER = 1u << 0,
  YSE_IN_ACCEPTS_FLOAT = 1u << 1,
  YSE_IN_ACCEPTS_INT = 1u << 2,
  YSE_IN_ACCEPTS_BANG = 1u << 3,
  YSE_IN_ACCEPTS_LIST = 1u << 4,
  /** Takes a link cord (issue #1410): the left inlet of ~tapout. A link
     outlet (~tapin's; see yse_patcher_get_outlet_is_link) connects only to
     an inlet with this bit. */
  YSE_IN_ACCEPTS_LINK = 1u << 5
} YseInletAccepts;

/** What yse_patcher_connect_ex did with a cord (issue #1410); mirrors
   YSE::CONNECT_RESULT in headers/enums.hpp, except YSE_CONNECT_ERROR, which
   only the C API answers. Every refusal leaves the graph as it was and is
   also logged. Values are only ever appended. */
typedef enum YsePatcherConnectResult {
  /** The engine threw; the reason is in yse_last_error(). C API only. */
  YSE_CONNECT_ERROR = -1,
  YSE_CONNECT_OK = 0, /**< The cord is drawn. */
  YSE_CONNECT_NOT_INITIALIZED = 1, /**< Before yse_patcher_init. */
  YSE_CONNECT_INVALID_HANDLE = 2, /**< A NULL patcher or handle. */
  YSE_CONNECT_FOREIGN_HANDLE = 3, /**< A handle of another patcher. */
  YSE_CONNECT_INVALID_PIN = 4, /**< No such outlet or inlet on that object. */
  YSE_CONNECT_DUPLICATE = 5, /**< The same cord already exists. */
  YSE_CONNECT_LINK_OCCUPIED = 6, /**< The inlet already has a delay-line link. */
  /** A link outlet into an inlet without YSE_IN_ACCEPTS_LINK. */
  YSE_CONNECT_LINK_TARGET = 7,
  /** The signal cord would close a loop; a loop needs ~tapin -> ~tapout. */
  YSE_CONNECT_SIGNAL_LOOP = 8,
  YSE_CONNECT_POLY_BOUNDARY = 9, /**< The cord would cross a ~poly boundary. */
  YSE_CONNECT_PFFT_BOUNDARY = 10 /**< The signal cord would cross a ~pfft boundary. */
} YsePatcherConnectResult;

/** Selects which built-in per-note position handler
   yse_synth_set_position_handler attaches. Mirrors the three shipped handler
   classes in synth/positionHandlers.hpp (staticHandler / randomSpreadHandler /
   orbitHandler). This is a C-API-owned dispatch selector: the engine has no
   single enum of handler kinds (each is a distinct class), so its drift guard
   is structural, not a value mirror — the exhaustive dispatch in yse_synth.cpp
   plus the YSE_POSITION_HANDLER_COUNT sentinel and the is_base_of asserts in
   yse_enums_check.cpp. Keep YSE_POSITION_HANDLER_COUNT last. */
typedef enum YseSynthPositionHandler {
  YSE_POSITION_HANDLER_STATIC = 0, /**< staticHandler — one fixed position. */
  YSE_POSITION_HANDLER_RANDOM_SPREAD = 1, /**< randomSpreadHandler — seeded scatter. */
  YSE_POSITION_HANDLER_ORBIT = 2, /**< orbitHandler — the swarm handler. */
  YSE_POSITION_HANDLER_COUNT = 3 /**< sentinel — number of kinds; keep last. */
} YseSynthPositionHandler;

/** Shared handler-parameter indices the built-in handlers read for their
   steerable centre; mirrors YSE::SYNTH::HandlerParamIndex in
   synth/positionHandlers.hpp. Pass one to yse_synth_handler_param to move the
   swarm / spread centre at runtime. Indices 0..2 are the centre X / Y / Z;
   higher indices (up to the engine's block size) are free for custom use. */
typedef enum YseSynthHandlerParam {
  YSE_HANDLER_PARAM_CENTER_X = 0,
  YSE_HANDLER_PARAM_CENTER_Y = 1,
  YSE_HANDLER_PARAM_CENTER_Z = 2
} YseSynthHandlerParam;

/** Mirrors YSE::REVERB_PRESET in headers/enums.hpp. */
typedef enum YseReverbPreset {
  YSE_REVERB_OFF = 0,
  YSE_REVERB_GENERIC = 1,
  YSE_REVERB_PADDED = 2,
  YSE_REVERB_ROOM = 3,
  YSE_REVERB_BATHROOM = 4,
  YSE_REVERB_STONEROOM = 5,
  YSE_REVERB_LARGEROOM = 6,
  YSE_REVERB_HALL = 7,
  YSE_REVERB_CAVE = 8,
  YSE_REVERB_SEWERPIPE = 9,
  YSE_REVERB_UNDERWATER = 10
} YseReverbPreset;

/** Mirrors YSE::PATH_ACCESS in headers/enums.hpp: what a patch asks to do
   with a file a YsePatcherPathResolverCallback resolves (issue #1255). */
typedef enum YsePathAccess { YSE_PATH_READ = 0, YSE_PATH_WRITE = 1 } YsePathAccess;

#ifdef __cplusplus
}
#endif

#endif
