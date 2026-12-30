/**
  @file
  yse_dsp_modules.h — chainable DSP effects (dspObject subclasses).
  C ABI mirror of YseEngine/dsp/modules/ headers + ringModulator + the inherited
  dspObject control surface from YseEngine/dsp/dspObject.hpp.

  Every effect handle is a YseDspObject* — all the inherited methods
  (bypass, impact, lfo type/frequency, link into a chain) accept the
  shared handle type. Subclass-specific setters trust the caller and
  static_cast (same contract as DSP buffers).

  Attach a chain to a sound with yse_sound_set_dsp() (see yse_sound.h).
*/

#ifndef YSE_C_DSP_MODULES_H_INCLUDED
#define YSE_C_DSP_MODULES_H_INCLUDED

#include "yse_common.h"
#include "yse_enums.h"
#include "yse_reverb.h" /* YseReverbPresetValues */

#ifdef __cplusplus
extern "C" {
#endif

#ifndef YSE_C_HANDLE_YseDspObject
#define YSE_C_HANDLE_YseDspObject
/** Owned — release with yse_dsp_object_destroy. Covers every effect
   subclass via the shared handle type. */
typedef struct YseDspObject YseDspObject;
#endif

#ifndef YSE_C_HANDLE_YsePatcher
#define YSE_C_HANDLE_YsePatcher
/** Forward declaration — see yse_patcher.h for ownership. */
typedef struct YsePatcher YsePatcher;
#endif

/* ─── constructors ────────────────────────────────────────────────────── */

YSE_C_API YseDspObject* yse_dsp_lowpass_create(void);
YSE_C_API YseDspObject* yse_dsp_highpass_create(void);
YSE_C_API YseDspObject* yse_dsp_bandpass_create(void);
YSE_C_API YseDspObject* yse_dsp_sweep_create(YseDspSweepShape shape);

YSE_C_API YseDspObject* yse_dsp_basic_delay_create(void);
YSE_C_API YseDspObject* yse_dsp_lowpass_delay_create(void);
YSE_C_API YseDspObject* yse_dsp_highpass_delay_create(void);

YSE_C_API YseDspObject* yse_dsp_phaser_create(void);
YSE_C_API YseDspObject* yse_dsp_ring_modulator_create(void);
YSE_C_API YseDspObject* yse_dsp_difference_create(void);
/** pool_size is the length of the recorded input in samples. Each channel has its
   own recording, and the channels share the grains: the same start, length and
   pitch in each, so a stereo image stays. max_grains is a hard limit: a grain
   that would start when this many are alive is left out. A grain also counts
   while it waits for its random start, pool_size / 4 samples on average, so
   there are about grain_frequency * (pool_size / 4 + grain_length) /
   sample_rate of them; allow half as much again for the peaks.
   The C++ defaults are 5 seconds and 256. */
YSE_C_API YseDspObject* yse_dsp_granulator_create(unsigned int pool_size, unsigned int max_grains);

/** Mix-grade effect modules (issues #160-#163). Each is a chainable insert or
   send-return effect; drop one on a channel with yse_channel_set_dsp() or a
   sound with yse_sound_set_dsp(). Their wet/dry balance is the inherited
   yse_dsp_object_set_impact(). */
YSE_C_API YseDspObject* yse_dsp_feedback_delay_create(void); /**< #160 */
YSE_C_API YseDspObject* yse_dsp_chorus_create(void); /**< #161 */
YSE_C_API YseDspObject* yse_dsp_plate_reverb_create(void); /**< #162 */
YSE_C_API YseDspObject* yse_dsp_eq_create(void); /**< #163 */
YSE_C_API YseDspObject* yse_dsp_compressor_create(void); /**< #163 */
/** A compressor whose lookahead delay line holds `max_lookahead` samples
   (clamped to at most 65536; yse_dsp_compressor_create uses 512) and whose
   per-channel state covers `max_channels` channels (clamped to 1 .. 64;
   yse_dsp_compressor_create uses 8). Everything is allocated here, so the
   compressor allocates nothing afterwards. NULL if the allocation fails, with
   yse_last_error set (#1331). */
YSE_C_API YseDspObject* yse_dsp_compressor_create_ex(unsigned int max_lookahead,
                                                     unsigned int max_channels);
YSE_C_API YseDspObject* yse_dsp_saturation_create(void); /**< #1589 */
YSE_C_API YseDspObject* yse_dsp_morphing_reverb_create(void); /**< #326 module, #369 C API */
YSE_C_API YseDspObject* yse_dsp_underwater_create(void); /**< #327 module, #909 C API */

/** Patcher-as-insert (#167 module, #370 C API). Wraps a YsePatcher graph as a
   chainable insert effect (YSE::DSP::patcherInsert): a hand-patched network
   (a filter-delay, a custom EQ, ...) drives a sound or channel insert slot,
   feeding the host buffer to the graph's ~adc objects and copying the summed
   ~dac output back over it. The patcher should contain at least one ~adc and
   one ~dac, and it must outlive the insert — the insert BORROWS the patcher, it
   never owns or destroys it. Returns NULL and sets yse_last_error() when patcher
   is NULL (the insert needs a graph to wrap). The returned handle is owned:
   release it with yse_dsp_object_destroy(), drive it with the inherited
   yse_dsp_object_* surface (bypass, impact, ...), and attach it with
   yse_sound_set_dsp() or yse_channel_set_dsp(). */
YSE_C_API YseDspObject* yse_dsp_patcher_insert_create(YsePatcher* patcher);

YSE_C_API void yse_dsp_object_destroy(YseDspObject* obj);

/* ─── inherited dspObject control surface ─────────────────────────────── */

YSE_C_API void yse_dsp_object_set_bypass(YseDspObject* obj, int on);
YSE_C_API int yse_dsp_object_get_bypass(YseDspObject* obj);
YSE_C_API void yse_dsp_object_set_impact(YseDspObject* obj, float value);
YSE_C_API float yse_dsp_object_get_impact(YseDspObject* obj);
YSE_C_API void yse_dsp_object_set_lfo_type(YseDspObject* obj, YseLfoType type);
YSE_C_API YseLfoType yse_dsp_object_get_lfo_type(YseDspObject* obj);
YSE_C_API void yse_dsp_object_set_lfo_frequency(YseDspObject* obj, float value);
YSE_C_API float yse_dsp_object_get_lfo_frequency(YseDspObject* obj);

/** Insert `next` after `head` in a processing chain (dspObject::link): with
   head->X already linked, the result is head->next->X. Pass NULL as `next` to
   detach the forward edge instead (dspObject::unlink, #391): head's next
   pointer is cleared and the detached neighbour's back-pointer severed, so the
   neighbour becomes a standalone chain again. Detaching never touches head's
   own attachment to a sound/channel (that is yse_sound_set_dsp /
   yse_channel_set_dsp territory).
   RT-safety: the audio thread walks these links lock-free every block. To
   restructure a chain attached to a live sound or channel, detach the chain
   from its owner first (yse_channel_set_dsp(ch, NULL) / yse_sound_set_dsp(s,
   NULL) — a pointer swap applied on the audio thread), re-link the objects
   into the new order, then re-attach the new head. That keeps the audio
   thread from ever observing a half-rewired chain; effect DSP state survives
   because the objects themselves are untouched. */
YSE_C_API void yse_dsp_object_link(YseDspObject* head, YseDspObject* next);

/** The object linked after `obj` (the dspObject::link() getter, issue #909), or
   NULL at the end of a chain / on a NULL handle — so a host can walk a chain it
   built. The result is the very handle the host linked in: borrowed here, and
   still owned (and destroyed) through whichever handle created it. */
YSE_C_API YseDspObject* yse_dsp_object_get_next(YseDspObject* obj);

/* ─── filter modules ─────────────────────────────────────────────────── */

YSE_C_API void yse_dsp_lowpass_set_frequency(YseDspObject* obj, float hz);
YSE_C_API float yse_dsp_lowpass_get_frequency(YseDspObject* obj);

YSE_C_API void yse_dsp_highpass_set_frequency(YseDspObject* obj, float hz);
YSE_C_API float yse_dsp_highpass_get_frequency(YseDspObject* obj);

YSE_C_API void yse_dsp_bandpass_set_frequency(YseDspObject* obj, float hz);
YSE_C_API float yse_dsp_bandpass_get_frequency(YseDspObject* obj);
YSE_C_API void yse_dsp_bandpass_set_q(YseDspObject* obj, float q);
YSE_C_API float yse_dsp_bandpass_get_q(YseDspObject* obj);

YSE_C_API void yse_dsp_sweep_set_speed(YseDspObject* obj, float hz);
YSE_C_API float yse_dsp_sweep_get_speed(YseDspObject* obj);
YSE_C_API void yse_dsp_sweep_set_depth(YseDspObject* obj, int v0_to_100);
YSE_C_API int yse_dsp_sweep_get_depth(YseDspObject* obj);
YSE_C_API void yse_dsp_sweep_set_frequency(YseDspObject* obj, int v0_to_100);
YSE_C_API int yse_dsp_sweep_get_frequency(YseDspObject* obj);

/* ─── delay modules ──────────────────────────────────────────────────── */

/* time_ms is clamped to [0, 2000] (basicDelay::MAX_DELAY_MS). */
YSE_C_API void yse_dsp_basic_delay_set_tap(YseDspObject* obj, YseDspDelayTap tap, float time_ms,
                                           float gain);
YSE_C_API float yse_dsp_basic_delay_get_time(YseDspObject* obj, YseDspDelayTap tap);
YSE_C_API float yse_dsp_basic_delay_get_gain(YseDspObject* obj, YseDspDelayTap tap);

YSE_C_API void yse_dsp_lowpass_delay_set_frequency(YseDspObject* obj, float hz);
YSE_C_API float yse_dsp_lowpass_delay_get_frequency(YseDspObject* obj);
YSE_C_API void yse_dsp_highpass_delay_set_frequency(YseDspObject* obj, float hz);
YSE_C_API float yse_dsp_highpass_delay_get_frequency(YseDspObject* obj);

/* ─── modulation modules ─────────────────────────────────────────────── */

YSE_C_API void yse_dsp_phaser_set_frequency(YseDspObject* obj, float hz);
YSE_C_API float yse_dsp_phaser_get_frequency(YseDspObject* obj);
YSE_C_API void yse_dsp_phaser_set_range(YseDspObject* obj, float value);
YSE_C_API float yse_dsp_phaser_get_range(YseDspObject* obj);

YSE_C_API void yse_dsp_ring_modulator_set_frequency(YseDspObject* obj, float hz);
YSE_C_API float yse_dsp_ring_modulator_get_frequency(YseDspObject* obj);

YSE_C_API void yse_dsp_difference_set_frequency(YseDspObject* obj, float hz);
YSE_C_API float yse_dsp_difference_get_frequency(YseDspObject* obj);
YSE_C_API void yse_dsp_difference_set_amplitude(YseDspObject* obj, float value);
YSE_C_API float yse_dsp_difference_get_amplitude(YseDspObject* obj);

YSE_C_API void yse_dsp_granulator_set_grain_frequency(YseDspObject* obj, unsigned int per_second);
YSE_C_API unsigned int yse_dsp_granulator_get_grain_frequency(YseDspObject* obj);
YSE_C_API void yse_dsp_granulator_set_grain_length(YseDspObject* obj, unsigned int samples,
                                                   unsigned int random_samples);
YSE_C_API unsigned int yse_dsp_granulator_get_grain_length(YseDspObject* obj);
/** A grain plays at 1 + pitch times the normal speed: 0, the initial value, is
   unchanged, 1 is an octave up, -0.5 an octave down. Below -1 it plays backwards
   (-2 is backwards at normal speed); at -1 it holds a single sample. Every grain
   adds a random value between -random and random to pitch; 0 or less adds
   nothing. The getter returns pitch. */
YSE_C_API void yse_dsp_granulator_set_grain_transpose(YseDspObject* obj, float pitch, float random);
YSE_C_API float yse_dsp_granulator_get_grain_transpose(YseDspObject* obj);
YSE_C_API void yse_dsp_granulator_set_gain(YseDspObject* obj, float value);
YSE_C_API float yse_dsp_granulator_get_gain(YseDspObject* obj);

/** ─── feedback delay (#160) ──────────────────────────────────────────────
 * A recirculating delay for a channel insert or a send return: per-channel
 * delay line, a damping low-pass in the feedback path, and cross-feed between
 * channel pairs for ping-pong. impact(1) is echoes only (send use). */
YSE_C_API void yse_dsp_feedback_delay_set_time(YseDspObject* obj, float ms);
YSE_C_API float yse_dsp_feedback_delay_get_time(YseDspObject* obj);
YSE_C_API void yse_dsp_feedback_delay_set_feedback(YseDspObject* obj, float amount);
YSE_C_API float yse_dsp_feedback_delay_get_feedback(YseDspObject* obj);
YSE_C_API void yse_dsp_feedback_delay_set_damping(YseDspObject* obj, float hz);
YSE_C_API float yse_dsp_feedback_delay_get_damping(YseDspObject* obj);
YSE_C_API void yse_dsp_feedback_delay_set_crossfeed(YseDspObject* obj, float amount);
YSE_C_API float yse_dsp_feedback_delay_get_crossfeed(YseDspObject* obj);

/** ─── chorus / flanger (#161) ────────────────────────────────────────────
 * One modulated-delay module with a mode() switch between chorus and flanger.
 * spread() fans a per-channel LFO phase offset for stereo width. */
YSE_C_API void yse_dsp_chorus_set_mode(YseDspObject* obj, YseChorusMode mode);
YSE_C_API YseChorusMode yse_dsp_chorus_get_mode(YseDspObject* obj);
YSE_C_API void yse_dsp_chorus_set_rate(YseDspObject* obj, float hz);
YSE_C_API float yse_dsp_chorus_get_rate(YseDspObject* obj);
YSE_C_API void yse_dsp_chorus_set_depth(YseDspObject* obj, float value);
YSE_C_API float yse_dsp_chorus_get_depth(YseDspObject* obj);
YSE_C_API void yse_dsp_chorus_set_feedback(YseDspObject* obj, float value);
YSE_C_API float yse_dsp_chorus_get_feedback(YseDspObject* obj);
YSE_C_API void yse_dsp_chorus_set_spread(YseDspObject* obj, float value);
YSE_C_API float yse_dsp_chorus_get_spread(YseDspObject* obj);

/** ─── plate reverb (#162) ────────────────────────────────────────────────
 * Dattorro plate reverb for a channel insert or a send return. Distinct from
 * the engine's global spatial reverb; impact(0.25) is a natural insert mix,
 * impact(1) is fully wet (send-return use). */
YSE_C_API void yse_dsp_plate_reverb_set_decay(YseDspObject* obj, float value);
YSE_C_API float yse_dsp_plate_reverb_get_decay(YseDspObject* obj);
YSE_C_API void yse_dsp_plate_reverb_set_damping(YseDspObject* obj, float hz);
YSE_C_API float yse_dsp_plate_reverb_get_damping(YseDspObject* obj);
YSE_C_API void yse_dsp_plate_reverb_set_predelay(YseDspObject* obj, float ms);
YSE_C_API float yse_dsp_plate_reverb_get_predelay(YseDspObject* obj);

/** ─── parametric EQ (#163) ───────────────────────────────────────────────
 * Four cascaded bands (low shelf, two peaks, high shelf); each parameter is
 * addressed by a YseEqBand. Gain is in dB (0 = flat / band bypass). */
YSE_C_API void yse_dsp_eq_set_frequency(YseDspObject* obj, YseEqBand band, float hz);
YSE_C_API float yse_dsp_eq_get_frequency(YseDspObject* obj, YseEqBand band);
YSE_C_API void yse_dsp_eq_set_gain(YseDspObject* obj, YseEqBand band, float db);
YSE_C_API float yse_dsp_eq_get_gain(YseDspObject* obj, YseEqBand band);
YSE_C_API void yse_dsp_eq_set_q(YseDspObject* obj, YseEqBand band, float value);
YSE_C_API float yse_dsp_eq_get_q(YseDspObject* obj, YseEqBand band);

/** ─── compressor (#163) ──────────────────────────────────────────────────
 * Feed-forward, stereo-linked dynamics. gain_reduction_db is a read-only
 * meter of the reduction on the last processed sample (<= 0 dB). */
YSE_C_API void yse_dsp_compressor_set_detector(YseDspObject* obj, YseCompressorDetector mode);
YSE_C_API YseCompressorDetector yse_dsp_compressor_get_detector(YseDspObject* obj);
YSE_C_API void yse_dsp_compressor_set_threshold(YseDspObject* obj, float db);
YSE_C_API float yse_dsp_compressor_get_threshold(YseDspObject* obj);
YSE_C_API void yse_dsp_compressor_set_ratio(YseDspObject* obj, float value);
YSE_C_API float yse_dsp_compressor_get_ratio(YseDspObject* obj);
YSE_C_API void yse_dsp_compressor_set_attack(YseDspObject* obj, float ms);
YSE_C_API float yse_dsp_compressor_get_attack(YseDspObject* obj);
YSE_C_API void yse_dsp_compressor_set_release(YseDspObject* obj, float ms);
YSE_C_API float yse_dsp_compressor_get_release(YseDspObject* obj);
YSE_C_API void yse_dsp_compressor_set_makeup(YseDspObject* obj, float db);
YSE_C_API float yse_dsp_compressor_get_makeup(YseDspObject* obj);
YSE_C_API float yse_dsp_compressor_get_gain_reduction_db(YseDspObject* obj);

/* Further controls (#1241 engine, #1331 C API). Each is off by default, and
 * with all of them at their defaults the output is what it was without them;
 * see DSP::MODULES::compressor for how they combine. A setter given a value
 * that is not finite ignores it. */

/** Deepest gain reduction of the static curve, in dB, clamped to [0, 120];
   120, the default, is no limit. */
YSE_C_API void yse_dsp_compressor_set_range(YseDspObject* obj, float db);
YSE_C_API float yse_dsp_compressor_get_range(YseDspObject* obj);
/** Non-zero holds the gain where it is; the detector keeps running. */
YSE_C_API void yse_dsp_compressor_set_freeze(YseDspObject* obj, int on);
YSE_C_API int yse_dsp_compressor_get_freeze(YseDspObject* obj);
/** Non-zero speeds the release up with the gain reduction: 6 dB of reduction
   releases twice as fast, 12 dB three times as fast. */
YSE_C_API void yse_dsp_compressor_set_progressive_release(YseDspObject* obj, int on);
YSE_C_API int yse_dsp_compressor_get_progressive_release(YseDspObject* obj);
/** Time constant of a further smoother on the gain, in ms, clamped to
   [0, 1000]; 0 (the default) is off. */
YSE_C_API void yse_dsp_compressor_set_gain_smoothing(YseDspObject* obj, float ms);
YSE_C_API float yse_dsp_compressor_get_gain_smoothing(YseDspObject* obj);
/** Non-zero turns on the noise gate: below the gate threshold the signal fades
   out over the release time, and back in over the attack time. */
YSE_C_API void yse_dsp_compressor_set_gate(YseDspObject* obj, int on);
YSE_C_API int yse_dsp_compressor_get_gate(YseDspObject* obj);
/** Level under which the gate closes, in dBFS, clamped to [-96, 0]; the
   default is -60. */
YSE_C_API void yse_dsp_compressor_set_gate_threshold(YseDspObject* obj, float db);
YSE_C_API float yse_dsp_compressor_get_gate_threshold(YseDspObject* obj);
/** Delay of the signal behind the detector, in samples, clamped to
   yse_dsp_compressor_get_max_lookahead(). Takes effect at the next block,
   which clears the delay line. */
YSE_C_API void yse_dsp_compressor_set_lookahead(YseDspObject* obj, unsigned int samples);
YSE_C_API unsigned int yse_dsp_compressor_get_lookahead(YseDspObject* obj);
/** How much later than its input the output is, in samples (the lookahead). */
YSE_C_API unsigned int yse_dsp_compressor_get_latency(YseDspObject* obj);
/** The longest lookahead, in samples, fixed when the compressor is created. */
YSE_C_API unsigned int yse_dsp_compressor_get_max_lookahead(YseDspObject* obj);
/** Channels with per-channel state (sidechain filter, lookahead, unlinked
   detection), fixed when the compressor is created. */
YSE_C_API unsigned int yse_dsp_compressor_get_max_channels(YseDspObject* obj);
/** Non-zero makes the detector hear a 12 dB/octave high-pass of its input, so
   low frequencies do not drive the gain down. */
YSE_C_API void yse_dsp_compressor_set_sidechain_filter(YseDspObject* obj, int on);
YSE_C_API int yse_dsp_compressor_get_sidechain_filter(YseDspObject* obj);
/** Cutoff of the sidechain high-pass, in Hz, clamped to [10, 20000] and below
   half the sample rate; the default is 100. */
YSE_C_API void yse_dsp_compressor_set_sidechain_frequency(YseDspObject* obj, float hz);
YSE_C_API float yse_dsp_compressor_get_sidechain_frequency(YseDspObject* obj);
/** Non-zero (the default) shares one detector and gain across every channel;
   0 gives each channel its own. */
YSE_C_API void yse_dsp_compressor_set_linked(YseDspObject* obj, int on);
YSE_C_API int yse_dsp_compressor_get_linked(YseDspObject* obj);

/** ─── saturation (#1589) ─────────────────────────────────────────────────
 * Saturation, distortion or wavefolding with little aliasing. A drive, bias or
 * output level moves to its new value in 128 samples, and a setter given a
 * value that is not finite ignores it. The inherited
 * yse_dsp_object_set_impact() mixes in the dry signal, which is delayed so that
 * the two line up; the output is yse_dsp_saturation_get_latency() samples late
 * at every impact. */

/** The curve; YSE_SATURATOR_SOFT until it is set. An unknown value is ignored. */
YSE_C_API void yse_dsp_saturation_set_shape(YseDspObject* obj, YseSaturatorShape shape);
YSE_C_API YseSaturatorShape yse_dsp_saturation_get_shape(YseDspObject* obj);
/** How hard the signal is pushed into the curve, in dB, clamped to [-24, 48];
   the default is 0. */
YSE_C_API void yse_dsp_saturation_set_drive(YseDspObject* obj, float db);
YSE_C_API float yse_dsp_saturation_get_drive(YseDspObject* obj);
/** Where on the curve silence is, clamped to [-2, 2]; the default is 0. Any other
   value gives even harmonics. */
YSE_C_API void yse_dsp_saturation_set_bias(YseDspObject* obj, float amount);
YSE_C_API float yse_dsp_saturation_get_bias(YseDspObject* obj);
/** The level after the curve, in dB, clamped to [-60, 24]; the default is 0. */
YSE_C_API void yse_dsp_saturation_set_output(YseDspObject* obj, float db);
YSE_C_API float yse_dsp_saturation_get_output(YseDspObject* obj);
/** How many times faster the inside runs, against tones that are not in tune: 1,
   2 (the default) or 4. Another number is brought down to the nearest of these,
   and 0 becomes 1. A new factor changes the latency and clears the state. */
YSE_C_API void yse_dsp_saturation_set_oversampling(YseDspObject* obj, unsigned int times);
YSE_C_API unsigned int yse_dsp_saturation_get_oversampling(YseDspObject* obj);
/** How much later than its input the output is, in samples. It depends on the
   oversampling. */
YSE_C_API unsigned int yse_dsp_saturation_get_latency(YseDspObject* obj);

/* ─── morphing reverb (#326 module, #369 C API) ───────────────────────────
 * The engine's zone/global reverb core packaged as a chainable insert whose
 * preset blend is a *control input*. Two endpoints — slot A and slot B — are
 * each a named YseReverbPreset or a custom YseReverbPresetValues; set_morph()
 * linearly interpolates between them (0 = pure A, 1 = pure B, clamped to
 * [0, 1]). morph is a control-rate signal: writes are allocation-free and
 * click-free (the reverb core's faders smooth every move), so any control
 * thread may call set_morph at control rate. Defaults: A = REVERB_GENERIC,
 * B = REVERB_HALL, morph = 0. Its wet/dry balance rides the morphed presets
 * (each carries dry/wet), so the inherited yse_dsp_object_set_impact() is NOT
 * applied — for send/return use give both slots custom values with dry = 0,
 * wet = 1. */

/* The endpoint values use YseReverbPresetValues, defined in yse_reverb.h
 * (included above) next to yse_reverb_preset_get_values() /
 * yse_reverb_preset_morph(). */

/** Set an endpoint from a named preset. */
YSE_C_API void yse_dsp_morphing_reverb_set_preset_a(YseDspObject* obj, YseReverbPreset preset);
YSE_C_API void yse_dsp_morphing_reverb_set_preset_b(YseDspObject* obj, YseReverbPreset preset);
/** Set an endpoint from a custom parameter set. NULL values is a no-op. */
YSE_C_API void yse_dsp_morphing_reverb_set_preset_a_values(YseDspObject* obj,
                                                           const YseReverbPresetValues* values);
YSE_C_API void yse_dsp_morphing_reverb_set_preset_b_values(YseDspObject* obj,
                                                           const YseReverbPresetValues* values);
/** Read an endpoint's current parameter set into *out. NULL out is a no-op;
   a NULL handle zero-fills *out. */
YSE_C_API void yse_dsp_morphing_reverb_get_preset_a(YseDspObject* obj, YseReverbPresetValues* out);
YSE_C_API void yse_dsp_morphing_reverb_get_preset_b(YseDspObject* obj, YseReverbPresetValues* out);
/** The morph control input: 0 = pure A, 1 = pure B, clamped to [0, 1]. */
YSE_C_API void yse_dsp_morphing_reverb_set_morph(YseDspObject* obj, float value);
YSE_C_API float yse_dsp_morphing_reverb_get_morph(YseDspObject* obj);

/** ─── underwater (#327 module, #909 C API) ────────────────────────────────
 * The engine's underwater treatment as an ordinary chainable insert: mixes
 * every channel toward a position-neutral, low-passed average as `depth`
 * (distance below the water surface, world units) grows. depth <= 1 is
 * transparent, 1..5 crossfades, >= 5 is fully neutral; negative values clamp to
 * 0. Writes are allocation-free and wait-free, callable from any control
 * thread. The wet/dry balance is inherent in depth, so the inherited
 * yse_dsp_object_set_impact() is NOT applied. Independent of the engine's own
 * instance driven by yse_system_set_underwater_depth(). */
YSE_C_API void yse_dsp_underwater_set_depth(YseDspObject* obj, float depth);
YSE_C_API float yse_dsp_underwater_get_depth(YseDspObject* obj);

#ifdef __cplusplus
}
#endif

#endif
