/**
  @file
  yse_dsp_dynamics.h — the dynamics processors of the MSP port. C ABI mirror
  of the YseEngine/dsp/dynamics/ classes added by #1034, plus the normalizer
  of dsp/modules/ (issue #1302): lookaheadLimiter, multibandCompressor,
  gainFader and normalize. The engine headers document each class's
  algorithm, clamping and defaults; this header documents only what the C
  mirror adds.

  Every handle is a YseDspProcessor (yse_dsp_processor.h), released with
  yse_dsp_processor_destroy(). The processor conventions apply throughout: a
  NULL handle or one made by another class's constructor makes a setter a
  no-op and a getter or process function return 0; process functions take
  `length` samples from host float arrays and return `length`, or 0 (nothing
  done) for a refused handle or a NULL required array. Every call here but a
  constructor allocates nothing, takes no lock and never sets
  yse_last_error(), so each is safe on a real-time thread. None of these
  classes has a setter that allocates.

  Several channels cross as planar host arrays: an array of `count` channel
  pointers, each `length` samples. An input entry that is NULL, or a channel
  past `count`, reads as silence; an output entry that is NULL, or a channel
  past `count`, is not written. The array of pointers itself is required.
  Input and output may be the same arrays (in-place processing).

  Gain reduction over a whole call. The engine reports the deepest gain
  reduction of its last call, at most 128 samples; a host call spans several,
  so the bridge keeps the deepest over the whole call. A refused call leaves
  it; clear (the limiter's) sets it to 0. A limiter's per-sample or frame call
  reports that sample, as the engine's does.

  Enums. An enum setter ignores a value outside the enum.

  Threads. multibandCompressor's setters may run on another thread than the
  one processing, as the engine allows; its getters and process call belong
  to the processing thread. Every other class is called from one thread at a
  time.
*/

#ifndef YSE_C_DSP_DYNAMICS_H_INCLUDED
#define YSE_C_DSP_DYNAMICS_H_INCLUDED

#include "yse_common.h"
#include "yse_dsp_processor.h"
#include "yse_enums.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ─── lookaheadLimiter: a brickwall lookahead peak limiter (#1115) ───────── */

#define YSE_DSP_LIMITER_MAX_CHANNELS 64
#define YSE_DSP_LIMITER_MAX_LOOKAHEAD 65536
#define YSE_DSP_LIMITER_DEFAULT_MAX_LOOKAHEAD 512
#define YSE_DSP_LIMITER_DEFAULT_LOOKAHEAD 100
/** The longest release, in ms. */
#define YSE_DSP_LIMITER_MAX_RELEASE 60000.f
/** The cutoff of the DC block, in Hz. */
#define YSE_DSP_LIMITER_DC_BLOCK_HZ 5.f

/** A limiter for `channels` channels (1 to YSE_DSP_LIMITER_MAX_CHANNELS) with
   a delay line of `max_lookahead` samples (at most
   YSE_DSP_LIMITER_MAX_LOOKAHEAD). Threshold 0 dB, release 100 ms, preamp and
   postamp 0 dB, exponential release. */
YSE_C_API YseDspProcessor* yse_dsp_limiter_create(unsigned int channels,
                                                  unsigned int max_lookahead);
YSE_C_API unsigned int yse_dsp_limiter_get_channels(YseDspProcessor* p);
YSE_C_API unsigned int yse_dsp_limiter_get_max_lookahead(YseDspProcessor* p);
/** The lookahead in samples, at most the maximum. A change clears the
   limiter. */
YSE_C_API void yse_dsp_limiter_set_lookahead(YseDspProcessor* p, unsigned int samples);
YSE_C_API unsigned int yse_dsp_limiter_get_lookahead(YseDspProcessor* p);
/** The lookahead: how much later than its input the output is. */
YSE_C_API unsigned int yse_dsp_limiter_get_latency(YseDspProcessor* p);
/** The level no output sample exceeds before the postamp, in dB. */
YSE_C_API void yse_dsp_limiter_set_threshold(YseDspProcessor* p, float db);
YSE_C_API float yse_dsp_limiter_get_threshold(YseDspProcessor* p);
/** How long the gain takes to recover, in ms. */
YSE_C_API void yse_dsp_limiter_set_release(YseDspProcessor* p, float ms);
YSE_C_API float yse_dsp_limiter_get_release(YseDspProcessor* p);
YSE_C_API void yse_dsp_limiter_set_preamp(YseDspProcessor* p, float db);
YSE_C_API float yse_dsp_limiter_get_preamp(YseDspProcessor* p);
YSE_C_API void yse_dsp_limiter_set_postamp(YseDspProcessor* p, float db);
YSE_C_API float yse_dsp_limiter_get_postamp(YseDspProcessor* p);
YSE_C_API void yse_dsp_limiter_set_mode(YseDspProcessor* p, YseDspLimiterMode mode);
YSE_C_API YseDspLimiterMode yse_dsp_limiter_get_mode(YseDspProcessor* p);
YSE_C_API void yse_dsp_limiter_set_dc_block(YseDspProcessor* p, int on);
YSE_C_API int yse_dsp_limiter_get_dc_block(YseDspProcessor* p);
/** 1 sends the delayed input through untouched. */
YSE_C_API void yse_dsp_limiter_set_bypass(YseDspProcessor* p, int on);
YSE_C_API int yse_dsp_limiter_get_bypass(YseDspProcessor* p);
/** Empties the delay line and the DC block, returns the gain to 1 and the
   gain reduction to 0. Keeps the settings. */
YSE_C_API void yse_dsp_limiter_clear(YseDspProcessor* p);
/** The gain applied to the last sample (1: no limiting). */
YSE_C_API float yse_dsp_limiter_get_gain(YseDspProcessor* p);
/** The deepest gain reduction during the last call, in dB (0 or less). */
YSE_C_API float yse_dsp_limiter_get_gain_reduction(YseDspProcessor* p);
/** One frame: one sample per channel from `in` into `out` (each
   get_channels() long). Returns the channels, 0 for a refused handle or a
   NULL array. */
YSE_C_API unsigned int yse_dsp_limiter_process_frame(YseDspProcessor* p, const float* in,
                                                     float* out);
/** One sample of channel 0; the other channels read 0. */
YSE_C_API float yse_dsp_limiter_process_sample(YseDspProcessor* p, float in);
/** Channel 0; the other channels read silence. */
YSE_C_API unsigned int yse_dsp_limiter_process(YseDspProcessor* p, const float* in, float* out,
                                               unsigned int length);
/** Planar channels (see the header notes). */
YSE_C_API unsigned int yse_dsp_limiter_process_channels(YseDspProcessor* p, const float* const* in,
                                                        float* const* out, unsigned int count,
                                                        unsigned int length);

/* ─── multibandCompressor: 2 to 5 bands, a compressor each (#1117) ───────── */

#define YSE_DSP_MULTIBAND_MIN_BANDS 2
#define YSE_DSP_MULTIBAND_MAX_BANDS 5
#define YSE_DSP_MULTIBAND_DEFAULT_BANDS 4
#define YSE_DSP_MULTIBAND_MAX_CHANNELS 8
/** The lowest drive, level and output gain, in dB. */
#define YSE_DSP_MULTIBAND_MIN_GAIN_DB -96.f
/** The highest drive, level and output gain, in dB. */
#define YSE_DSP_MULTIBAND_MAX_GAIN_DB 24.f

/** The default frequency of crossover `index` for `bands` bands, in Hz; 0 out
   of range. Handle-free. */
YSE_C_API float yse_dsp_multiband_compressor_default_crossover(unsigned int bands,
                                                               unsigned int index);
/** A compressor of `bands` bands (clamped to the limits) over `channels`
   channels (1 to YSE_DSP_MULTIBAND_MAX_CHANNELS). */
YSE_C_API YseDspProcessor* yse_dsp_multiband_compressor_create(unsigned int bands,
                                                               unsigned int channels);
YSE_C_API unsigned int yse_dsp_multiband_compressor_get_bands(YseDspProcessor* p);
YSE_C_API unsigned int yse_dsp_multiband_compressor_get_channels(YseDspProcessor* p);
/** Crossover `index` (0 to bands - 2), in Hz. */
YSE_C_API void yse_dsp_multiband_compressor_set_crossover(YseDspProcessor* p, unsigned int index,
                                                          float hz);
YSE_C_API float yse_dsp_multiband_compressor_get_crossover(YseDspProcessor* p, unsigned int index);
/** The gain into band `band`'s compressor, in dB. */
YSE_C_API void yse_dsp_multiband_compressor_set_drive(YseDspProcessor* p, unsigned int band,
                                                      float db);
YSE_C_API float yse_dsp_multiband_compressor_get_drive(YseDspProcessor* p, unsigned int band);
/** Band `band`'s level after its compressor, in dB. */
YSE_C_API void yse_dsp_multiband_compressor_set_level(YseDspProcessor* p, unsigned int band,
                                                      float db);
YSE_C_API float yse_dsp_multiband_compressor_get_level(YseDspProcessor* p, unsigned int band);
/** The gain on the sum of the bands, in dB. */
YSE_C_API void yse_dsp_multiband_compressor_set_output(YseDspProcessor* p, float db);
YSE_C_API float yse_dsp_multiband_compressor_get_output(YseDspProcessor* p);
YSE_C_API void yse_dsp_multiband_compressor_set_threshold(YseDspProcessor* p, unsigned int band,
                                                          float db);
YSE_C_API float yse_dsp_multiband_compressor_get_threshold(YseDspProcessor* p, unsigned int band);
YSE_C_API void yse_dsp_multiband_compressor_set_ratio(YseDspProcessor* p, unsigned int band,
                                                      float ratio);
/** Band `band`'s ratio; 1 for a band out of range. */
YSE_C_API float yse_dsp_multiband_compressor_get_ratio(YseDspProcessor* p, unsigned int band);
YSE_C_API void yse_dsp_multiband_compressor_set_attack(YseDspProcessor* p, unsigned int band,
                                                       float ms);
YSE_C_API float yse_dsp_multiband_compressor_get_attack(YseDspProcessor* p, unsigned int band);
YSE_C_API void yse_dsp_multiband_compressor_set_release(YseDspProcessor* p, unsigned int band,
                                                        float ms);
YSE_C_API float yse_dsp_multiband_compressor_get_release(YseDspProcessor* p, unsigned int band);
YSE_C_API void yse_dsp_multiband_compressor_set_makeup(YseDspProcessor* p, unsigned int band,
                                                       float db);
YSE_C_API float yse_dsp_multiband_compressor_get_makeup(YseDspProcessor* p, unsigned int band);
/** The level detector of every band. */
YSE_C_API void yse_dsp_multiband_compressor_set_detector(YseDspProcessor* p,
                                                         YseCompressorDetector detector);
YSE_C_API YseCompressorDetector yse_dsp_multiband_compressor_get_detector(YseDspProcessor* p);
/** 1 sends the input through unchanged; the bands keep running. */
YSE_C_API void yse_dsp_multiband_compressor_set_bypass(YseDspProcessor* p, int on);
YSE_C_API int yse_dsp_multiband_compressor_get_bypass(YseDspProcessor* p);
/** Band `band`'s deepest gain reduction during the last call, in dB (0 or
   less, before the makeup); 0 for a band out of range. */
YSE_C_API float yse_dsp_multiband_compressor_get_gain_reduction(YseDspProcessor* p,
                                                                unsigned int band);
/** Band `band` of channel `channel` after its compressor and before its
   level, for the last 128 samples or fewer of the last call. Returns that
   block's length and writes as many samples as `capacity` holds; NULL and 0
   return the length. 0 for a band or channel out of range. */
YSE_C_API unsigned int yse_dsp_multiband_compressor_get_band(YseDspProcessor* p, unsigned int band,
                                                             unsigned int channel, float* out,
                                                             unsigned int capacity);
/** Planar channels (see the header notes). */
YSE_C_API unsigned int yse_dsp_multiband_compressor_process(YseDspProcessor* p,
                                                            const float* const* in,
                                                            float* const* out, unsigned int count,
                                                            unsigned int length);

/* ─── gainFader: a mixer fader on a log taper (#1168) ────────────────────── */

#define YSE_DSP_GAIN_FADER_DEFAULT_SIZE 158
#define YSE_DSP_GAIN_FADER_DEFAULT_SCALE 7.94321f
#define YSE_DSP_GAIN_FADER_DEFAULT_INCREMENT 1.071519f
/** The interpolation time until it is set, in ms. */
#define YSE_DSP_GAIN_FADER_DEFAULT_TIME 10.f
#define YSE_DSP_GAIN_FADER_MAX_SIZE 1048576

/** The gain of `position` on a slider of `size` steps: 0 at position 0 (or
   below), scale * increment ^ (position - size) otherwise. Handle-free. */
YSE_C_API float yse_dsp_gain_fader_gain(int position, int size, float scale, float increment);
/** `position` as a fader uses it: its whole part, held to 0 .. size - 1.
   Handle-free. */
YSE_C_API int yse_dsp_gain_fader_position(float position, int size);
/** `steps` as a fader uses it as a size: its whole part, held to 2 to
   YSE_DSP_GAIN_FADER_MAX_SIZE. Handle-free. */
YSE_C_API int yse_dsp_gain_fader_size(float steps);
/** A fader at position 0 (silence) with the default taper. */
YSE_C_API YseDspProcessor* yse_dsp_gain_fader_create(void);
YSE_C_API void yse_dsp_gain_fader_set_position(YseDspProcessor* p, float position);
YSE_C_API int yse_dsp_gain_fader_get_position(YseDspProcessor* p);
YSE_C_API void yse_dsp_gain_fader_set_size(YseDspProcessor* p, float steps);
YSE_C_API int yse_dsp_gain_fader_get_size(YseDspProcessor* p);
YSE_C_API void yse_dsp_gain_fader_set_scale(YseDspProcessor* p, float value);
YSE_C_API float yse_dsp_gain_fader_get_scale(YseDspProcessor* p);
YSE_C_API void yse_dsp_gain_fader_set_increment(YseDspProcessor* p, float value);
YSE_C_API float yse_dsp_gain_fader_get_increment(YseDspProcessor* p);
/** The interpolation time in ms. */
YSE_C_API void yse_dsp_gain_fader_set_time(YseDspProcessor* p, float ms);
YSE_C_API float yse_dsp_gain_fader_get_time(YseDspProcessor* p);
/** The gain of the position: where the ramp heads. */
YSE_C_API float yse_dsp_gain_fader_get_gain(YseDspProcessor* p);
/** The gain applied to the last sample processed. */
YSE_C_API float yse_dsp_gain_fader_get_value(YseDspProcessor* p);
YSE_C_API unsigned int yse_dsp_gain_fader_process(YseDspProcessor* p, const float* in, float* out,
                                                  unsigned int length);

/* ─── normalize: scale to a target over the peak so far (#1111) ──────────── */

#define YSE_DSP_NORMALIZE_DEFAULT_AMPLITUDE 1.f
/** The lowest peak: the peak after construction and reset. */
#define YSE_DSP_NORMALIZE_MIN_PEAK 0.000001f

YSE_C_API YseDspProcessor* yse_dsp_normalize_create(void);
/** The amplitude the peak is scaled to. */
YSE_C_API void yse_dsp_normalize_set_amplitude(YseDspProcessor* p, float value);
YSE_C_API float yse_dsp_normalize_get_amplitude(YseDspProcessor* p);
/** Sets the peak to the magnitude of `value`, at least the minimum. */
YSE_C_API void yse_dsp_normalize_set_peak(YseDspProcessor* p, float value);
YSE_C_API float yse_dsp_normalize_get_peak(YseDspProcessor* p);
/** The peak back to the minimum; keeps the amplitude. */
YSE_C_API void yse_dsp_normalize_reset(YseDspProcessor* p);
YSE_C_API float yse_dsp_normalize_process_sample(YseDspProcessor* p, float in);
YSE_C_API unsigned int yse_dsp_normalize_process(YseDspProcessor* p, const float* in, float* out,
                                                 unsigned int length);
/** The amplitude read per sample; it also sets the getter. */
YSE_C_API unsigned int yse_dsp_normalize_process_signal(YseDspProcessor* p, const float* in,
                                                        const float* amplitude, float* out,
                                                        unsigned int length);

#ifdef __cplusplus
}
#endif

#endif
