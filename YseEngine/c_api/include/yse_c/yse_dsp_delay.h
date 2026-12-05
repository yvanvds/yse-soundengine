/**
  @file
  yse_dsp_delay.h — the delay lines and shifters of the MSP port. C ABI mirror
  of the YseEngine/dsp/delay/ classes added by #1034, plus the frequency
  shifter of dsp/modules/ (issue #1302): comb, delayLine, delayTap,
  sampleDelay, pitchShifter, tuning, retune and frequencyShifter. The engine
  headers document each class's algorithm, clamping and defaults; this header
  documents only what the C mirror adds.

  Every handle is a YseDspProcessor (yse_dsp_processor.h), released with
  yse_dsp_processor_destroy(). The processor conventions apply throughout: a
  NULL handle or one made by another class's constructor makes a setter a
  no-op and a getter or process function return 0; process functions take
  `length` samples from host float arrays and return `length`, or 0 (nothing
  done) for a refused handle or a NULL required array. Every call here but a
  constructor allocates nothing, takes no lock and never sets
  yse_last_error(), so each is safe on a real-time thread. None of these
  classes has a setter that allocates: a line's memory is fixed by its
  constructor, and a longer one is a new handle, made off the audio thread.

  Delay lines and taps work one block at a time. A delayLine is written by
  one writer and read by any number of delayTap handles, each at its own
  delay. The taps read relative to where the line was at its last
  yse_dsp_delay_line_begin_block(), never closer than the block, so a tap
  gives the same output whether it reads before or after the block's write:
  feedback through a line is legal. That only holds block by block, so these
  calls are the exception to "any length": each takes one block of at most
  YSE_DSP_DELAY_LINE_BLOCK samples and refuses (returns 0, writes nothing) a
  longer one. Per block: begin_block, then the write and the tap reads in any
  order, all of the same length. A tap does not hold its line: every tap call
  names the line, so either may be destroyed first.

  The tuning a retune corrects toward is a handle of its own (a YseDspProcessor
  of class tuning that processes nothing): set it up, then copy it into a
  retune with yse_dsp_retune_set_tuning. Copying is a plain copy of a few
  hundred bytes, so it may run between blocks on the audio thread.

  Enums. An enum setter ignores a value outside the enum.

  Not mirrored: retune's tracker() is mirrored for the settings the engine
  header names (range, size, gate and latency); the tracker's onset settings
  play no part in a retune, and its tolerance and period are retune's own
  ambience and period.
*/

#ifndef YSE_C_DSP_DELAY_H_INCLUDED
#define YSE_C_DSP_DELAY_H_INCLUDED

#include "yse_common.h"
#include "yse_dsp_processor.h"
#include "yse_enums.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifndef YSE_C_HANDLE_YseScale
#define YSE_C_HANDLE_YseScale
/** Forward declaration — see yse_music.h for ownership. */
typedef struct YseScale YseScale;
#endif

/* ─── comb: feedforward and feedback comb filter (#1094) ─────────────────── */

/** The sample rate a comb's memory is sized for when the host has no other. */
#define YSE_DSP_COMB_HIGHEST_SAMPLERATE 192000
/** The maximum delay, in ms, the engine's default constructor gives. */
#define YSE_DSP_COMB_DEFAULT_MAXIMUM_DELAY 10.f
/** The longest maximum delay, in ms. */
#define YSE_DSP_COMB_MAX_MAXIMUM_DELAY 60000.f

/** A silent comb whose delays reach `maximum_delay_ms` (clamped to 0 to
   YSE_DSP_COMB_MAX_MAXIMUM_DELAY; not finite: the default) at sample rates
   up to `highest_sample_rate`. Delays and gains start at 0. */
YSE_C_API YseDspProcessor* yse_dsp_comb_create(float maximum_delay_ms,
                                               unsigned int highest_sample_rate);
/** Both delays, in ms (comb~). */
YSE_C_API void yse_dsp_comb_set_delay(YseDspProcessor* p, float ms);
YSE_C_API void yse_dsp_comb_set_feedforward_delay(YseDspProcessor* p, float ms);
YSE_C_API float yse_dsp_comb_get_feedforward_delay(YseDspProcessor* p);
YSE_C_API void yse_dsp_comb_set_feedback_delay(YseDspProcessor* p, float ms);
YSE_C_API float yse_dsp_comb_get_feedback_delay(YseDspProcessor* p);
/** The gain `a` of the direct input. */
YSE_C_API void yse_dsp_comb_set_gain(YseDspProcessor* p, float value);
YSE_C_API float yse_dsp_comb_get_gain(YseDspProcessor* p);
/** The gain `b` of the delayed input. */
YSE_C_API void yse_dsp_comb_set_feedforward(YseDspProcessor* p, float value);
YSE_C_API float yse_dsp_comb_get_feedforward(YseDspProcessor* p);
/** The gain `c` of the delayed output, clamped to -1 .. 1. */
YSE_C_API void yse_dsp_comb_set_feedback(YseDspProcessor* p, float value);
YSE_C_API float yse_dsp_comb_get_feedback(YseDspProcessor* p);
YSE_C_API void yse_dsp_comb_clear(YseDspProcessor* p);
/** The maximum delay in ms, as the constructor clamped it. */
YSE_C_API float yse_dsp_comb_get_maximum_delay(YseDspProcessor* p);
/** The longest delay in ms at the live sample rate. */
YSE_C_API float yse_dsp_comb_get_capacity(YseDspProcessor* p);
YSE_C_API float yse_dsp_comb_get_feedforward_samples(YseDspProcessor* p);
YSE_C_API float yse_dsp_comb_get_feedback_samples(YseDspProcessor* p);
YSE_C_API float yse_dsp_comb_process_sample(YseDspProcessor* p, float in);
YSE_C_API unsigned int yse_dsp_comb_process(YseDspProcessor* p, const float* in, float* out,
                                            unsigned int length);
/** Both delays (ms) and the three gains read per sample (comb~). The signals
   also set the getters. */
YSE_C_API unsigned int yse_dsp_comb_process_signals(YseDspProcessor* p, const float* in,
                                                    const float* delay, const float* gain,
                                                    const float* feedforward, const float* feedback,
                                                    float* out, unsigned int length);
/** The two delays (ms) and the three gains read per sample (teeth~). */
YSE_C_API unsigned int yse_dsp_comb_process_teeth(YseDspProcessor* p, const float* in,
                                                  const float* feedforward_delay,
                                                  const float* feedback_delay, const float* gain,
                                                  const float* feedforward, const float* feedback,
                                                  float* out, unsigned int length);

/* ─── delayLine and delayTap: one writer, any number of readers (#1105) ──── */

/** The most samples one line or tap block takes. */
#define YSE_DSP_DELAY_LINE_BLOCK 128
/** The sample rate a line's memory is sized for when the host has no other. */
#define YSE_DSP_DELAY_LINE_HIGHEST_SAMPLERATE 192000

/** A silent line holding up to `maximum_delay_ms` (below 0: 0) at sample
   rates up to `highest_sample_rate` (0: YSE_DSP_DELAY_LINE_HIGHEST_SAMPLERATE).
   NULL, with yse_last_error() set, for a delay that is not a finite number or
   a line too long to address. */
YSE_C_API YseDspProcessor* yse_dsp_delay_line_create(float maximum_delay_ms,
                                                     unsigned int highest_sample_rate);
/** The longest delay in ms, clamped to 0 .. capacity. Clears the line. */
YSE_C_API void yse_dsp_delay_line_set_maximum_delay(YseDspProcessor* p, float ms);
YSE_C_API float yse_dsp_delay_line_get_maximum_delay(YseDspProcessor* p);
/** The longest maximum delay the memory allows, in ms. */
YSE_C_API float yse_dsp_delay_line_get_capacity(YseDspProcessor* p);
/** Starts a block: the taps read relative to the line's position now. */
YSE_C_API void yse_dsp_delay_line_begin_block(YseDspProcessor* p);
/** Records one block of `length` samples (at most YSE_DSP_DELAY_LINE_BLOCK),
   or loops the line when frozen. Returns `length`; 0 for a refused handle, a
   NULL `in` or a longer block. */
YSE_C_API unsigned int yse_dsp_delay_line_write(YseDspProcessor* p, const float* in,
                                                unsigned int length);
YSE_C_API void yse_dsp_delay_line_clear(YseDspProcessor* p);
/** 1 stops recording and loops what the line holds; 0 resumes. */
YSE_C_API void yse_dsp_delay_line_set_frozen(YseDspProcessor* p, int on);
YSE_C_API int yse_dsp_delay_line_is_frozen(YseDspProcessor* p);

YSE_C_API YseDspProcessor* yse_dsp_delay_tap_create(void);
/** One block of `line` at a fixed delay in ms, rounded to whole samples.
   Returns `length`; 0 for a refused tap or line, a NULL `out` or a block
   longer than YSE_DSP_DELAY_LINE_BLOCK. */
YSE_C_API unsigned int yse_dsp_delay_tap_process(YseDspProcessor* tap, YseDspProcessor* line,
                                                 float delay_ms, float* out, unsigned int length);
/** One block with the delay in ms read per sample, interpolated. */
YSE_C_API unsigned int yse_dsp_delay_tap_process_signal(YseDspProcessor* tap, YseDspProcessor* line,
                                                        const float* delay_ms, float* out,
                                                        unsigned int length);

/* ─── sampleDelay: a delay counted in samples, down to none (#1104) ──────── */

#define YSE_DSP_SAMPLE_DELAY_DEFAULT_MEMORY 512
#define YSE_DSP_SAMPLE_DELAY_MAX_MEMORY 11520000

/** A silent delay holding up to `memory_samples` (clamped to
   YSE_DSP_SAMPLE_DELAY_MAX_MEMORY). */
YSE_C_API YseDspProcessor* yse_dsp_sample_delay_create(unsigned int memory_samples);
YSE_C_API unsigned int yse_dsp_sample_delay_get_memory(YseDspProcessor* p);
/** The longest delay in samples, clamped to the memory. Clears the line. */
YSE_C_API void yse_dsp_sample_delay_set_maximum_delay(YseDspProcessor* p, unsigned int samples);
YSE_C_API unsigned int yse_dsp_sample_delay_get_maximum_delay(YseDspProcessor* p);
/** The delay in samples; a fraction is dropped. */
YSE_C_API void yse_dsp_sample_delay_set_delay(YseDspProcessor* p, float samples);
/** The delay in ms, converted at the live sample rate every block. */
YSE_C_API void yse_dsp_sample_delay_set_delay_ms(YseDspProcessor* p, float ms);
/** The delay as last set: samples, or ms after set_delay_ms. */
YSE_C_API float yse_dsp_sample_delay_get_delay(YseDspProcessor* p);
/** 1 when the delay was last set in ms. */
YSE_C_API int yse_dsp_sample_delay_is_delay_ms(YseDspProcessor* p);
/** The delay in whole samples the next block heads for. */
YSE_C_API unsigned int yse_dsp_sample_delay_get_delay_samples(YseDspProcessor* p);
/** The crossfade time for a change of delay, in ms; 0 jumps. */
YSE_C_API void yse_dsp_sample_delay_set_ramp(YseDspProcessor* p, float ms);
YSE_C_API float yse_dsp_sample_delay_get_ramp(YseDspProcessor* p);
/** 1 while a crossfade is under way. */
YSE_C_API int yse_dsp_sample_delay_is_ramping(YseDspProcessor* p);
YSE_C_API void yse_dsp_sample_delay_clear(YseDspProcessor* p);
YSE_C_API float yse_dsp_sample_delay_process_sample(YseDspProcessor* p, float in);
YSE_C_API unsigned int yse_dsp_sample_delay_process(YseDspProcessor* p, const float* in, float* out,
                                                    unsigned int length);
/** The delay in samples read per sample, interpolated; bypasses the ramp. */
YSE_C_API unsigned int yse_dsp_sample_delay_process_signal(YseDspProcessor* p, const float* in,
                                                           const float* delay, float* out,
                                                           unsigned int length);

/* ─── pitchShifter: shift the pitch, keep the duration (#1153) ───────────── */

#define YSE_DSP_PITCH_SHIFTER_MINIMUM_RATIO 0.25f
#define YSE_DSP_PITCH_SHIFTER_MAXIMUM_RATIO 4.f
#define YSE_DSP_PITCH_SHIFTER_BASIC_GRAIN 1024
#define YSE_DSP_PITCH_SHIFTER_GOOD_GRAIN 2048

/** The ratio `cents` make, 2^(cents / 1200), held to the ratio's range; 1 for
   a value that is not finite. Handle-free. */
YSE_C_API float yse_dsp_pitch_shifter_cents_to_ratio(float cents);
/** A shifter at ratio 1. An out-of-range quality is YSE_DSP_PITCH_BASIC. */
YSE_C_API YseDspProcessor* yse_dsp_pitch_shifter_create(YseDspPitchQuality quality);
/** The pitch ratio: 2 an octave up, 0.5 an octave down. */
YSE_C_API void yse_dsp_pitch_shifter_set_ratio(YseDspProcessor* p, float ratio);
YSE_C_API float yse_dsp_pitch_shifter_get_ratio(YseDspProcessor* p);
/** The shift in cents; sets the ratio. */
YSE_C_API void yse_dsp_pitch_shifter_set_cents(YseDspProcessor* p, float cents);
YSE_C_API float yse_dsp_pitch_shifter_get_cents(YseDspProcessor* p);
/** 1: process_shift reads cents; 0 (the default): a ratio. */
YSE_C_API void yse_dsp_pitch_shifter_set_uses_cents(YseDspProcessor* p, int on);
YSE_C_API int yse_dsp_pitch_shifter_get_uses_cents(YseDspProcessor* p);
/** A change starts afresh. */
YSE_C_API void yse_dsp_pitch_shifter_set_quality(YseDspProcessor* p, YseDspPitchQuality quality);
YSE_C_API YseDspPitchQuality yse_dsp_pitch_shifter_get_quality(YseDspProcessor* p);
YSE_C_API void yse_dsp_pitch_shifter_set_constant_latency(YseDspProcessor* p, int on);
YSE_C_API int yse_dsp_pitch_shifter_get_constant_latency(YseDspProcessor* p);
/** 0 passes the input straight through; turning it on starts afresh. */
YSE_C_API void yse_dsp_pitch_shifter_set_enabled(YseDspProcessor* p, int on);
YSE_C_API int yse_dsp_pitch_shifter_is_enabled(YseDspProcessor* p);
/** Samples from the input to the output. */
YSE_C_API unsigned int yse_dsp_pitch_shifter_get_latency(YseDspProcessor* p);
YSE_C_API void yse_dsp_pitch_shifter_reset(YseDspProcessor* p);
YSE_C_API unsigned int yse_dsp_pitch_shifter_process(YseDspProcessor* p, const float* in,
                                                     float* out, unsigned int length);
/** The shift read per sample: a ratio or, with uses_cents, cents. */
YSE_C_API unsigned int yse_dsp_pitch_shifter_process_shift(YseDspProcessor* p, const float* in,
                                                           const float* shift, float* out,
                                                           unsigned int length);

/* ─── tuning: the notes a retune corrects toward (#1154) ─────────────────── */

/** The most degrees a tuning has, degree 0 included. */
#define YSE_DSP_TUNING_MAX_NOTES 64

/** `ratio` in cents, 1200 log2(ratio); 0 for a ratio that is not a finite
   number above 0. Handle-free. */
YSE_C_API float yse_dsp_tuning_ratio_to_cents(float ratio);
/** The chromatic scale on C, every note enabled, A at 440 Hz. */
YSE_C_API YseDspProcessor* yse_dsp_tuning_create(void);
/** The A the base note is reckoned from, in Hz. */
YSE_C_API void yse_dsp_tuning_set_standard_pitch(YseDspProcessor* p, float hz);
YSE_C_API float yse_dsp_tuning_get_standard_pitch(YseDspProcessor* p);
/** The chromatic scale, every note enabled; base and standard pitch stay. */
YSE_C_API void yse_dsp_tuning_chromatic(YseDspProcessor* p);
/** The degrees above the base, in cents (MSP's notelist); values not between
   0 and 1200 are skipped. A list setter: 1 when applied, 0 for a refused
   handle or a NULL list with a count above 0. */
YSE_C_API int yse_dsp_tuning_set_notes(YseDspProcessor* p, const float* cents, unsigned int count);
/** How many degrees the scale has, degree 0 included. */
YSE_C_API unsigned int yse_dsp_tuning_get_size(YseDspProcessor* p);
/** Degree `index` in cents above the base; 0 for degree 0 and past the last. */
YSE_C_API float yse_dsp_tuning_get_note(YseDspProcessor* p, unsigned int index);
/** The base note in semitones above C, taken mod 12. */
YSE_C_API void yse_dsp_tuning_set_base(YseDspProcessor* p, int semitone);
YSE_C_API int yse_dsp_tuning_get_base(YseDspProcessor* p);
/** The enabled degrees, bit i for degree i. */
YSE_C_API void yse_dsp_tuning_set_enabled(YseDspProcessor* p, unsigned long long mask);
YSE_C_API unsigned long long yse_dsp_tuning_get_enabled(YseDspProcessor* p);
YSE_C_API void yse_dsp_tuning_enable(YseDspProcessor* p, unsigned int index, int on);
/** 1 when degree `index` is a degree and enabled. */
YSE_C_API int yse_dsp_tuning_is_enabled(YseDspProcessor* p, unsigned int index);
YSE_C_API void yse_dsp_tuning_enable_all(YseDspProcessor* p);
/** Enables (velocity above 0) or disables the degree MIDI note `note` falls
   on. */
YSE_C_API void yse_dsp_tuning_midi_note(YseDspProcessor* p, int note, int velocity);
/** The pitch classes of `scale` (yse_music.h): base C, exactly the scale's
   classes enabled. A NULL scale is a no-op. Not while another thread changes
   that scale. */
YSE_C_API void yse_dsp_tuning_set_scale(YseDspProcessor* p, YseScale* scale);
/** The enabled pitch nearest `cents` (both in cents from the standard pitch)
   into `target`. 1 when found; 0, `target` untouched, when no degree is
   enabled, `cents` is not finite, `target` is NULL or the handle refused. */
YSE_C_API int yse_dsp_tuning_nearest(YseDspProcessor* p, float cents, float* target);

/* ─── retune: detect the pitch and correct it toward a tuning (#1154) ────── */

#define YSE_DSP_RETUNE_DEFAULT_PERIOD 256
/** How many samples one correction holds for. */
#define YSE_DSP_RETUNE_CHUNK 16
#define YSE_DSP_RETUNE_DEFAULT_AMBIENCE 0.3f

/** A corrector with the engine defaults, shifting in `quality` (out of range:
   YSE_DSP_PITCH_BASIC). Its tuning starts as yse_dsp_tuning_create()'s. */
YSE_C_API YseDspProcessor* yse_dsp_retune_create(YseDspPitchQuality quality);
/** Copies `tuning` (a tuning handle) in. A refused handle either side is a
   no-op. */
YSE_C_API void yse_dsp_retune_set_tuning(YseDspProcessor* p, YseDspProcessor* tuning);
/** Copies the retune's tuning into `tuning` (a tuning handle). 1 when copied,
   0 for a refused handle either side. */
YSE_C_API int yse_dsp_retune_get_tuning(YseDspProcessor* p, YseDspProcessor* tuning);
/** How much of the deviation is corrected, 0 .. 100 percent. */
YSE_C_API void yse_dsp_retune_set_amount(YseDspProcessor* p, float percent);
YSE_C_API float yse_dsp_retune_get_amount(YseDspProcessor* p);
/** The deviation in cents, either way, left uncorrected. */
YSE_C_API void yse_dsp_retune_set_threshold(YseDspProcessor* p, float cents);
YSE_C_API float yse_dsp_retune_get_threshold(YseDspProcessor* p);
/** The tracker's YIN tolerance, 0 .. 1. */
YSE_C_API void yse_dsp_retune_set_ambience(YseDspProcessor* p, float value);
YSE_C_API float yse_dsp_retune_get_ambience(YseDspProcessor* p);
/** The time constant, in ms, of the glide the applied correction follows. */
YSE_C_API void yse_dsp_retune_set_slur(YseDspProcessor* p, float ms);
YSE_C_API float yse_dsp_retune_get_slur(YseDspProcessor* p);
/** The sibilance, in percent, above which the input passes uncorrected. */
YSE_C_API void yse_dsp_retune_set_bypass(YseDspProcessor* p, float percent);
YSE_C_API float yse_dsp_retune_get_bypass(YseDspProcessor* p);
/** The time between analyses in samples; 0 is the default. */
YSE_C_API void yse_dsp_retune_set_period(YseDspProcessor* p, unsigned int samples);
YSE_C_API unsigned int yse_dsp_retune_get_period(YseDspProcessor* p);
/** The shifter's algorithm; a change starts it afresh. */
YSE_C_API void yse_dsp_retune_set_quality(YseDspProcessor* p, YseDspPitchQuality quality);
YSE_C_API YseDspPitchQuality yse_dsp_retune_get_quality(YseDspProcessor* p);
/** 0 passes the input straight through. */
YSE_C_API void yse_dsp_retune_set_enabled(YseDspProcessor* p, int on);
YSE_C_API int yse_dsp_retune_is_enabled(YseDspProcessor* p);
/** 1: the process calls' pitch output carries the detected pitch; 0 (the
   default): zeros. */
YSE_C_API void yse_dsp_retune_set_pitch_detection(YseDspProcessor* p, int on);
YSE_C_API int yse_dsp_retune_get_pitch_detection(YseDspProcessor* p);
/** The tracker's lowest and highest frequency, in Hz. */
YSE_C_API void yse_dsp_retune_set_tracker_min_frequency(YseDspProcessor* p, float hz);
YSE_C_API float yse_dsp_retune_get_tracker_min_frequency(YseDspProcessor* p);
YSE_C_API void yse_dsp_retune_set_tracker_max_frequency(YseDspProcessor* p, float hz);
YSE_C_API float yse_dsp_retune_get_tracker_max_frequency(YseDspProcessor* p);
/** The tracker's analysis buffer, as yse_dsp_pitch_tracker_set_size. */
YSE_C_API void yse_dsp_retune_set_tracker_size(YseDspProcessor* p, unsigned int samples);
YSE_C_API unsigned int yse_dsp_retune_get_tracker_size(YseDspProcessor* p);
/** The tracker's gate, an amplitude. */
YSE_C_API void yse_dsp_retune_set_tracker_threshold(YseDspProcessor* p, float amplitude);
YSE_C_API float yse_dsp_retune_get_tracker_threshold(YseDspProcessor* p);
/** The tracker's latency: half its size, in samples. */
YSE_C_API unsigned int yse_dsp_retune_get_tracker_latency(YseDspProcessor* p);
/** Samples from the input to the output: the shifter's latency. */
YSE_C_API unsigned int yse_dsp_retune_get_latency(YseDspProcessor* p);
/** Starts over; keeps the settings. */
YSE_C_API void yse_dsp_retune_reset(YseDspProcessor* p);
/** One run toward the tuning. The detected pitch per sample goes to the
   optional `pitch`. */
YSE_C_API unsigned int yse_dsp_retune_process(YseDspProcessor* p, const float* in, float* out,
                                              float* pitch, unsigned int length);
/** With a lock frequency in Hz (above 0: the target) and a detune in cents
   per sample. */
YSE_C_API unsigned int yse_dsp_retune_process_lock(YseDspProcessor* p, const float* in,
                                                   const float* lock, const float* detune,
                                                   float* out, float* pitch, unsigned int length);
/** The pitch of the last analysis in Hz; 0 when it found none. */
YSE_C_API float yse_dsp_retune_get_frequency(YseDspProcessor* p);
/** The zero crossings, in percent of the samples. */
YSE_C_API float yse_dsp_retune_get_sibilance(YseDspProcessor* p);
/** The correction of the last chunk in cents, before the detune. */
YSE_C_API float yse_dsp_retune_get_correction(YseDspProcessor* p);
/** The correction the shifter got at the last sample, after the slur. */
YSE_C_API float yse_dsp_retune_get_applied(YseDspProcessor* p);

/* ─── frequencyShifter: single-sideband frequency shift (#1110) ──────────── */

YSE_C_API YseDspProcessor* yse_dsp_frequency_shifter_create(void);
/** The shift in Hz; negative swaps the outputs. */
YSE_C_API void yse_dsp_frequency_shifter_set_shift(YseDspProcessor* p, float hz);
/** The last shift set or read. */
YSE_C_API float yse_dsp_frequency_shifter_get_shift(YseDspProcessor* p);
/** Sets the filter state to 0; the phase runs on. */
YSE_C_API void yse_dsp_frequency_shifter_clear(YseDspProcessor* p);
/** Sets the oscillator phase, in cycles, wrapped into 0 .. 1. */
YSE_C_API void yse_dsp_frequency_shifter_reset_phase(YseDspProcessor* p, float phase);
YSE_C_API float yse_dsp_frequency_shifter_get_phase(YseDspProcessor* p);
/** One sample: the shifted-up output to the optional `up`, the shifted-down
   one to the optional `down`. Nothing is written for a refused handle. */
YSE_C_API void yse_dsp_frequency_shifter_process_sample(YseDspProcessor* p, float in, float* up,
                                                        float* down);
/** One run: both outputs are optional, the input is required. */
YSE_C_API unsigned int yse_dsp_frequency_shifter_process(YseDspProcessor* p, const float* in,
                                                         float* up, float* down,
                                                         unsigned int length);
/** The shift in Hz read per sample. */
YSE_C_API unsigned int yse_dsp_frequency_shifter_process_shift(YseDspProcessor* p, const float* in,
                                                               const float* shift, float* up,
                                                               float* down, unsigned int length);

#ifdef __cplusplus
}
#endif

#endif
