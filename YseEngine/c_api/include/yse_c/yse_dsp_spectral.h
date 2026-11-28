/**
  @file
  yse_dsp_spectral.h — the spectral processing classes of the MSP port. C ABI
  mirror of the YseEngine/dsp/spectral/ classes added by #1034 (issue #1305):
  streamingFft and streamingInverseFft (with their shared streamingTransform
  calls), stftWindow, stftAnalysis, stftSynthesis, stft, frameClock, vectral,
  frameDelta, frameAccumulate, frameAverage, frameSmooth, frameSource,
  frameSnapshot, spectralPitchShift and spectralFreqShift. The engine headers
  document each class's algorithm, clamping and defaults; this header
  documents only what the C mirror adds.

  Every handle is a YseDspProcessor (yse_dsp_processor.h), released with
  yse_dsp_processor_destroy(). The processor conventions apply throughout: a
  NULL handle or one made by another class's constructor makes a setter a
  no-op and a getter or process function return 0; process functions take
  `length` samples from host float arrays and return `length`, or 0 (nothing
  done) for a refused handle or a NULL required array. Every call here but a
  constructor allocates nothing, takes no lock and never sets
  yse_last_error(), so each is safe on a real-time thread. Every class's
  storage is sized by its constructor.

  Frames. The frame-domain classes work on runs of bins described by a
  YseDspStftFrame, the C mirror of DSP::stftFrame: what a
  yse_dsp_stft_process() frame callback gets, and what a host that builds its
  own frame loop (an stftAnalysis and stftSynthesis on a frameClock) hands
  them. A `_process_frame` call takes the frame's description and `count`
  values per array, and returns the frame's `count`, or 0 (nothing written)
  for a refused handle, a NULL frame or a NULL required array. A frame call
  reads only the fields the engine class documents; the `real` and
  `imaginary` pointers are used only by the in-place calls.

  The block calls (`_process`) of the frame classes take samples, as the
  engine's block overloads do: frameDelta, frameAccumulate and frameSnapshot
  treat each block as a whole frame, as MSP does outside a pfft~, and so do
  frameAverage and frameSmooth with a frame size of 0. A host array is
  processed in blocks of 128 samples, so each 128 samples are one frame, and
  a shorter last block is a frame of another size (which the engine treats as
  a new frame size). For frames of another length, set a frame size, or
  describe the frames with a YseDspStftFrame.

  The frame callback. yse_dsp_stft_process() calls the host's callback on the
  calling thread, inside the call, for every frame that completes in it. It
  may change the bins in place through the frame's `real` and `imaginary`
  pointers, which are valid only during the callback. It must not allocate or
  block, and must not destroy the processor it was called for.

  Enums. An enum setter ignores a value outside the enum; a constructor takes
  one as the engine default (YSE_DSP_STFT_HANNING).

  Not mirrored: stft's analysis() and synthesis() accessors (the halves are
  handles of their own, run on a frameClock, for a host that wants its own
  frame loop), and the frame classes' second run overload, which writes a run
  into the class's own output buffer instead of the caller's array (the
  `_process_frame` calls cover it). spectralBins is a namespace of helpers the
  two shifters share, not a class.
*/

#ifndef YSE_C_DSP_SPECTRAL_H_INCLUDED
#define YSE_C_DSP_SPECTRAL_H_INCLUDED

#include "yse_common.h"
#include "yse_dsp_processor.h"
#include "yse_enums.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ─── The frame ──────────────────────────────────────────────────────────── */

/** A run of bins of one short-time spectrum (DSP::stftFrame). `real[i]` and
   `imaginary[i]` are bin `first_bin + i`, for `i` from 0 to `count - 1`. */
typedef struct YseDspStftFrame {
  float* real; /**< The real parts; may be NULL for a call that does not use them. */
  float* imaginary; /**< The imaginary parts; likewise. */
  unsigned int first_bin; /**< The bin `real[0]` holds. */
  unsigned int count; /**< How many bins the run holds. */
  unsigned int bins; /**< The bins of the whole frame. */
  unsigned int size; /**< The FFT size, in samples. */
  unsigned int hop; /**< Samples from one frame to the next. */
  int full_spectrum; /**< 1: `bins` is the whole spectrum. */
  unsigned long long index; /**< The frames completed before this one. */
} YseDspStftFrame;

/** Called by yse_dsp_stft_process() for every frame that completes; see the
   header notes. */
typedef void(YSE_C_CALLBACK* YseDspStftFrameCallback)(YseDspStftFrame* frame, void* user_data);

/* ─── streamingFft / streamingInverseFft: transforms of a stream (#1160) ─── */

#define YSE_DSP_STREAMING_FFT_DEFAULT_SIZE 512
#define YSE_DSP_STREAMING_FFT_MINIMUM_SIZE 16
#define YSE_DSP_STREAMING_FFT_MAXIMUM_SIZE 65536
#define YSE_DSP_STREAMING_FFT_MAXIMUM_INTERVAL 16777216

/** A frame size as the classes fit it: the power of two at or above `size`,
   within the minimum and maximum. Handle-free. */
YSE_C_API unsigned int yse_dsp_streaming_fft_fit_size(unsigned int size);
/** An interval as the classes fit it for frames of `size` (fitted); 0 means
   the size. Handle-free. */
YSE_C_API unsigned int yse_dsp_streaming_fft_fit_interval(unsigned int interval, unsigned int size);
/** A forward transform (fft~): frames of `size` samples every `interval`
   samples (0: the size), the first `offset` samples into the stream. */
YSE_C_API YseDspProcessor* yse_dsp_streaming_fft_create(unsigned int size, unsigned int interval,
                                                        unsigned int offset);
/** An inverse transform (ifft~), framed the same way. */
YSE_C_API YseDspProcessor*
yse_dsp_streaming_inverse_fft_create(unsigned int size, unsigned int interval, unsigned int offset);
/* The calls below take either class's handle (streamingTransform). */
YSE_C_API unsigned int yse_dsp_streaming_fft_get_size(YseDspProcessor* p);
YSE_C_API unsigned int yse_dsp_streaming_fft_get_interval(YseDspProcessor* p);
YSE_C_API unsigned int yse_dsp_streaming_fft_get_offset(YseDspProcessor* p);
/** A new offset, taken modulo the interval (MSP's phase). */
YSE_C_API void yse_dsp_streaming_fft_set_offset(YseDspProcessor* p, unsigned int samples);
/** Samples from a frame's first input to its first output: the size. */
YSE_C_API unsigned int yse_dsp_streaming_fft_get_latency(YseDspProcessor* p);
YSE_C_API void yse_dsp_streaming_fft_reset(YseDspProcessor* p);
/** One call: `real` (and `imaginary`; NULL is a real input) taken in, the
   transform put out one bin per sample on `real_out`, with the imaginary
   parts on `imaginary_out` and the bin index on `sync_out` (both optional). */
YSE_C_API unsigned int yse_dsp_streaming_fft_process(YseDspProcessor* p, const float* real,
                                                     const float* imaginary, float* real_out,
                                                     float* imaginary_out, float* sync_out,
                                                     unsigned int length);

/* ─── stftWindow: the window shapes (#1041) ──────────────────────────────── */

/** Sample `n` (modulo `size`) of a periodic window of `size` samples.
   Handle-free; an unknown type is the square window, as in the engine. */
YSE_C_API float yse_dsp_stft_window_value(YseDspStftWindow type, unsigned int n, unsigned int size);
/** Writes a whole window of `size` samples to `out` (NULL: nothing). */
YSE_C_API void yse_dsp_stft_window_fill(YseDspStftWindow type, float* out, unsigned int size);

/* ─── stftAnalysis: the analysis half (#1041) ────────────────────────────── */

/** The last `size` samples (fitted as the stft fits it) of a stream, windowed
   with `window` and transformed on request; `full_spectrum` 1 keeps every
   bin, 0 the size / 2 + 1 from DC to Nyquist. */
YSE_C_API YseDspProcessor* yse_dsp_stft_analysis_create(unsigned int size, int full_spectrum,
                                                        YseDspStftWindow window);
YSE_C_API unsigned int yse_dsp_stft_analysis_get_size(YseDspProcessor* p);
YSE_C_API unsigned int yse_dsp_stft_analysis_get_bins(YseDspProcessor* p);
YSE_C_API int yse_dsp_stft_analysis_is_full_spectrum(YseDspProcessor* p);
YSE_C_API void yse_dsp_stft_analysis_set_window(YseDspProcessor* p, YseDspStftWindow window);
YSE_C_API YseDspStftWindow yse_dsp_stft_analysis_get_window(YseDspProcessor* p);
/** Takes in `count` samples (any number). Returns `count`, 0 if refused. */
YSE_C_API unsigned int yse_dsp_stft_analysis_write(YseDspProcessor* p, const float* samples,
                                                   unsigned int count);
/** Windows the latest `size` samples and transforms them. */
YSE_C_API void yse_dsp_stft_analysis_analyse(YseDspProcessor* p);
/** The spectrum of the last analyse(): returns get_bins() and writes the
   first `capacity` bins to `real` and `imaginary` (either may be NULL). */
YSE_C_API unsigned int yse_dsp_stft_analysis_get_spectrum(YseDspProcessor* p, float* real,
                                                          float* imaginary, unsigned int capacity);
YSE_C_API void yse_dsp_stft_analysis_reset(YseDspProcessor* p);

/* ─── stftSynthesis: the synthesis half (#1041) ──────────────────────────── */

/** Frames of `size` samples, `overlap` times overlapped (both fitted as the
   stft fits them), weighted with `window`, the overlap-add gain computed for
   frames analysed with `analysis_window`. */
YSE_C_API YseDspProcessor* yse_dsp_stft_synthesis_create(unsigned int size, unsigned int overlap,
                                                         int full_spectrum, YseDspStftWindow window,
                                                         YseDspStftWindow analysis_window);
YSE_C_API unsigned int yse_dsp_stft_synthesis_get_size(YseDspProcessor* p);
YSE_C_API unsigned int yse_dsp_stft_synthesis_get_hop(YseDspProcessor* p);
YSE_C_API unsigned int yse_dsp_stft_synthesis_get_overlap(YseDspProcessor* p);
YSE_C_API unsigned int yse_dsp_stft_synthesis_get_bins(YseDspProcessor* p);
YSE_C_API int yse_dsp_stft_synthesis_is_full_spectrum(YseDspProcessor* p);
/** The synthesis window and the analysis window the gain is computed for.
   Both must be in the enum, or nothing changes. */
YSE_C_API void yse_dsp_stft_synthesis_set_window(YseDspProcessor* p, YseDspStftWindow window,
                                                 YseDspStftWindow analysis_window);
YSE_C_API YseDspStftWindow yse_dsp_stft_synthesis_get_window(YseDspProcessor* p);
YSE_C_API YseDspStftWindow yse_dsp_stft_synthesis_get_analysis_window(YseDspProcessor* p);
/** The overlap-add gain `position` samples into a frame. */
YSE_C_API float yse_dsp_stft_synthesis_get_gain(YseDspProcessor* p, unsigned int position);
/** Writes `count` bins from `first_bin` on (those past get_bins() are
   dropped); `real` and `imaginary` are required. Returns the bins written. */
YSE_C_API unsigned int yse_dsp_stft_synthesis_set_bins(YseDspProcessor* p, unsigned int first_bin,
                                                       const float* real, const float* imaginary,
                                                       unsigned int count);
/** As set_bins, adding to the bins instead (frames summed into one). */
YSE_C_API unsigned int yse_dsp_stft_synthesis_add_bins(YseDspProcessor* p, unsigned int first_bin,
                                                       const float* real, const float* imaginary,
                                                       unsigned int count);
/** Sets every bin to 0. */
YSE_C_API void yse_dsp_stft_synthesis_clear(YseDspProcessor* p);
/** Transforms the bins back and adds the frame into the output from the next
   sample on; the bins are 0 afterwards. */
YSE_C_API void yse_dsp_stft_synthesis_synthesise(YseDspProcessor* p);
/** Puts out the next `count` samples (any number). Returns `count`. */
YSE_C_API unsigned int yse_dsp_stft_synthesis_read(YseDspProcessor* p, float* out,
                                                   unsigned int count);
YSE_C_API void yse_dsp_stft_synthesis_reset(YseDspProcessor* p);

/* ─── stft: the short-time Fourier transform (#1041) ─────────────────────── */

#define YSE_DSP_STFT_DEFAULT_SIZE 512
#define YSE_DSP_STFT_DEFAULT_OVERLAP 4
#define YSE_DSP_STFT_MINIMUM_SIZE 16
#define YSE_DSP_STFT_MAXIMUM_SIZE 65536

/** A frame size as the stft fits it. Handle-free. */
YSE_C_API unsigned int yse_dsp_stft_fit_size(unsigned int size);
/** An overlap as the stft fits it for frames of `size`. Handle-free. */
YSE_C_API unsigned int yse_dsp_stft_fit_overlap(unsigned int overlap, unsigned int size);
/** Frames of `size` samples, `overlap` times overlapped, the first `offset`
   samples in (modulo the hop), Hann windows on both sides. */
YSE_C_API YseDspProcessor* yse_dsp_stft_create(unsigned int size, unsigned int overlap,
                                               int full_spectrum, unsigned int offset);
YSE_C_API unsigned int yse_dsp_stft_get_size(YseDspProcessor* p);
YSE_C_API unsigned int yse_dsp_stft_get_hop(YseDspProcessor* p);
YSE_C_API unsigned int yse_dsp_stft_get_overlap(YseDspProcessor* p);
YSE_C_API unsigned int yse_dsp_stft_get_offset(YseDspProcessor* p);
YSE_C_API unsigned int yse_dsp_stft_get_bins(YseDspProcessor* p);
YSE_C_API int yse_dsp_stft_is_full_spectrum(YseDspProcessor* p);
/** Samples from a sample's input to its output: the size. */
YSE_C_API unsigned int yse_dsp_stft_get_latency(YseDspProcessor* p);
/** Frames completed since construction or reset. */
YSE_C_API unsigned long long yse_dsp_stft_get_frames(YseDspProcessor* p);
/** The analysis and synthesis windows, from the next frame. Both must be in
   the enum, or nothing changes. */
YSE_C_API void yse_dsp_stft_set_window(YseDspProcessor* p, YseDspStftWindow analysis,
                                       YseDspStftWindow synthesis);
YSE_C_API YseDspStftWindow yse_dsp_stft_get_analysis_window(YseDspProcessor* p);
YSE_C_API YseDspStftWindow yse_dsp_stft_get_synthesis_window(YseDspProcessor* p);
/** A new offset, taken modulo the hop. */
YSE_C_API void yse_dsp_stft_set_offset(YseDspProcessor* p, unsigned int samples);
YSE_C_API void yse_dsp_stft_reset(YseDspProcessor* p);
/** One call: `callback` (NULL passes every frame on unchanged) is called with
   `user_data` for every frame that completes in it (see the header notes). */
YSE_C_API unsigned int yse_dsp_stft_process(YseDspProcessor* p, const float* in, float* out,
                                            unsigned int length, YseDspStftFrameCallback callback,
                                            void* user_data);

/* ─── frameClock: where frames of a stream begin and end (#1160) ─────────── */

/** Frames of `size` samples (at least 1) every `interval` samples (at least
   1), the first `offset` samples in (modulo the interval). */
YSE_C_API YseDspProcessor* yse_dsp_frame_clock_create(unsigned int size, unsigned int interval,
                                                      unsigned int offset);
YSE_C_API unsigned int yse_dsp_frame_clock_get_size(YseDspProcessor* p);
YSE_C_API unsigned int yse_dsp_frame_clock_get_interval(YseDspProcessor* p);
YSE_C_API unsigned int yse_dsp_frame_clock_get_offset(YseDspProcessor* p);
/** A new offset, taken modulo the interval; the stream keeps its place. */
YSE_C_API void yse_dsp_frame_clock_set_offset(YseDspProcessor* p, unsigned int samples);
/** Where the next sample falls in its period. */
YSE_C_API unsigned int yse_dsp_frame_clock_get_position(YseDspProcessor* p);
/** Samples until the next frame completes, counting the one that completes
   it: 1 to the interval. */
YSE_C_API unsigned int yse_dsp_frame_clock_until_frame(YseDspProcessor* p);
/** Moves on by `samples`, at most until_frame(). 1 when they completed a
   frame. */
YSE_C_API int yse_dsp_frame_clock_advance(YseDspProcessor* p, unsigned int samples);
/** Back to the start of the stream. */
YSE_C_API void yse_dsp_frame_clock_reset(YseDspProcessor* p);

/* ─── vectral: smooths frames index by index (#1132) ─────────────────────── */

#define YSE_DSP_VECTRAL_DEFAULT_SIZE 512
#define YSE_DSP_VECTRAL_MAXIMUM_SIZE 65536

/** A frame of `capacity` values (clamped to 1 .. the maximum), all used. */
YSE_C_API YseDspProcessor* yse_dsp_vectral_create(unsigned int capacity);
YSE_C_API unsigned int yse_dsp_vectral_get_capacity(YseDspProcessor* p);
/** Indexes 0 .. values - 1 are used, clamped to 1 .. capacity. Clears. */
YSE_C_API void yse_dsp_vectral_set_size(YseDspProcessor* p, unsigned int values);
YSE_C_API unsigned int yse_dsp_vectral_get_size(YseDspProcessor* p);
/** Linear smoothing over `up` / `down` frames; picks that mode. */
YSE_C_API void yse_dsp_vectral_set_rampsmooth(YseDspProcessor* p, float up, float down);
/** Logarithmic smoothing by `up` / `down`; picks that mode. */
YSE_C_API void yse_dsp_vectral_set_slide(YseDspProcessor* p, float up, float down);
/** The change per frame limited to `lowest` .. `highest`; picks that mode. */
YSE_C_API void yse_dsp_vectral_set_deltaclip(YseDspProcessor* p, float lowest, float highest);
YSE_C_API void yse_dsp_vectral_clear(YseDspProcessor* p);
YSE_C_API YseDspVectralMode yse_dsp_vectral_get_mode(YseDspProcessor* p);
YSE_C_API float yse_dsp_vectral_get_ramp_up(YseDspProcessor* p);
YSE_C_API float yse_dsp_vectral_get_ramp_down(YseDspProcessor* p);
YSE_C_API float yse_dsp_vectral_get_slide_up(YseDspProcessor* p);
YSE_C_API float yse_dsp_vectral_get_slide_down(YseDspProcessor* p);
YSE_C_API float yse_dsp_vectral_get_clip_lowest(YseDspProcessor* p);
YSE_C_API float yse_dsp_vectral_get_clip_highest(YseDspProcessor* p);
/** The stored value at `index`; 0 outside the frame. */
YSE_C_API float yse_dsp_vectral_get_value(YseDspProcessor* p, unsigned int index);
/** One sample: stores `in` at `input_index`, returns the value at
   `output_index`. */
YSE_C_API float yse_dsp_vectral_process_sample(YseDspProcessor* p, float output_index,
                                               float input_index, float in);
YSE_C_API unsigned int yse_dsp_vectral_process(YseDspProcessor* p, const float* output_index,
                                               const float* input_index, const float* in,
                                               float* out, unsigned int length);

/* ─── frame classes: shared capacities ───────────────────────────────────── */

/** The bins a frame class keeps by default: a half spectrum of an 8192-point
   FFT. Shared by every frame class below and both shifters. */
#define YSE_DSP_FRAME_DEFAULT_CAPACITY 4096
/** The most bins a frame class keeps. */
#define YSE_DSP_FRAME_MAXIMUM_CAPACITY 65536
/** The longest frame frameAverage's and frameSmooth's block calls cut a
   stream into. */
#define YSE_DSP_FRAME_MAXIMUM_FRAME_SIZE 65536

/* ─── frameDelta / frameAccumulate: per-bin difference and sum (#1161) ──── */

/** Room for frames of `capacity` bins (clamped to 1 .. the maximum). */
YSE_C_API YseDspProcessor* yse_dsp_frame_delta_create(unsigned int capacity);
YSE_C_API unsigned int yse_dsp_frame_delta_get_capacity(YseDspProcessor* p);
YSE_C_API void yse_dsp_frame_delta_clear(YseDspProcessor* p);
/** The value bin `bin` had in the last frame; 0 past the capacity. */
YSE_C_API float yse_dsp_frame_delta_get_previous(YseDspProcessor* p, unsigned int bin);
/** One run of bins from `in` to `out` (may be the same array). */
YSE_C_API unsigned int yse_dsp_frame_delta_process_frame(YseDspProcessor* p,
                                                         const YseDspStftFrame* frame,
                                                         const float* in, float* out);
/** Blocks as whole frames (see the header notes). */
YSE_C_API unsigned int yse_dsp_frame_delta_process(YseDspProcessor* p, const float* in, float* out,
                                                   unsigned int length);

/** Room for frames of `capacity` bins, the sums wrapped into -pi .. pi when
   `wrap_phase` is 1. */
YSE_C_API YseDspProcessor* yse_dsp_frame_accumulate_create(unsigned int capacity, int wrap_phase);
YSE_C_API unsigned int yse_dsp_frame_accumulate_get_capacity(YseDspProcessor* p);
YSE_C_API void yse_dsp_frame_accumulate_set_wrap(YseDspProcessor* p, int on);
YSE_C_API int yse_dsp_frame_accumulate_get_wrap(YseDspProcessor* p);
YSE_C_API void yse_dsp_frame_accumulate_clear(YseDspProcessor* p);
/** The sum of bin `bin` after the last frame; 0 past the capacity. */
YSE_C_API float yse_dsp_frame_accumulate_get_value(YseDspProcessor* p, unsigned int bin);
YSE_C_API unsigned int yse_dsp_frame_accumulate_process_frame(YseDspProcessor* p,
                                                              const YseDspStftFrame* frame,
                                                              const float* in, float* out);
YSE_C_API unsigned int yse_dsp_frame_accumulate_process(YseDspProcessor* p, const float* in,
                                                        float* out, unsigned int length);

/* ─── frameAverage / frameSmooth: smoothing in time and in frequency (#1162) */

#define YSE_DSP_FRAME_AVERAGE_DEFAULT_FRAMES 4
#define YSE_DSP_FRAME_AVERAGE_MAXIMUM_FRAMES 256

/** Room to average up to `max_frames` frames (clamped to 1 .. the maximum)
   of `capacity` bins; the frame count starts at `max_frames`. */
YSE_C_API YseDspProcessor* yse_dsp_frame_average_create(unsigned int max_frames,
                                                        unsigned int capacity);
YSE_C_API unsigned int yse_dsp_frame_average_get_capacity(YseDspProcessor* p);
YSE_C_API unsigned int yse_dsp_frame_average_get_max_frames(YseDspProcessor* p);
/** The frames averaged, clamped to 1 .. max_frames. A change clears. */
YSE_C_API void yse_dsp_frame_average_set_frame_count(YseDspProcessor* p, unsigned int frames);
YSE_C_API unsigned int yse_dsp_frame_average_get_frame_count(YseDspProcessor* p);
/** The block call's frame length in samples; 0 makes every 128-sample block
   a frame. */
YSE_C_API void yse_dsp_frame_average_set_frame_size(YseDspProcessor* p, unsigned int samples);
YSE_C_API unsigned int yse_dsp_frame_average_get_frame_size(YseDspProcessor* p);
YSE_C_API void yse_dsp_frame_average_clear(YseDspProcessor* p);
/** The average of bin `bin` after the last frame; 0 past the capacity. */
YSE_C_API float yse_dsp_frame_average_get_value(YseDspProcessor* p, unsigned int bin);
YSE_C_API unsigned int yse_dsp_frame_average_process_frame(YseDspProcessor* p,
                                                           const YseDspStftFrame* frame,
                                                           const float* in, float* out);
YSE_C_API unsigned int yse_dsp_frame_average_process(YseDspProcessor* p, const float* in,
                                                     float* out, unsigned int length);

#define YSE_DSP_FRAME_SMOOTH_DEFAULT_SMOOTHNESS 3
#define YSE_DSP_FRAME_SMOOTH_MAXIMUM_SMOOTHNESS 1024

/** Averages over `smoothness` values (clamped to 1 .. the maximum). */
YSE_C_API YseDspProcessor* yse_dsp_frame_smooth_create(unsigned int smoothness);
YSE_C_API void yse_dsp_frame_smooth_set_smoothness(YseDspProcessor* p, unsigned int values);
YSE_C_API unsigned int yse_dsp_frame_smooth_get_smoothness(YseDspProcessor* p);
YSE_C_API void yse_dsp_frame_smooth_set_frame_size(YseDspProcessor* p, unsigned int samples);
YSE_C_API unsigned int yse_dsp_frame_smooth_get_frame_size(YseDspProcessor* p);
YSE_C_API void yse_dsp_frame_smooth_clear(YseDspProcessor* p);
/** A whole frame with the window centred on each value. */
YSE_C_API unsigned int yse_dsp_frame_smooth_process_centred(YseDspProcessor* p,
                                                            const YseDspStftFrame* frame,
                                                            const float* in, float* out);
/** One run of bins with the window trailing each value. */
YSE_C_API unsigned int yse_dsp_frame_smooth_process_frame(YseDspProcessor* p,
                                                          const YseDspStftFrame* frame,
                                                          const float* in, float* out);
YSE_C_API unsigned int yse_dsp_frame_smooth_process(YseDspProcessor* p, const float* in, float* out,
                                                    unsigned int length);

/* ─── frameSource / frameSnapshot: frames from values and back (#1163) ──── */

/** Room for `capacity` values (clamped to 1 .. the maximum), none set. */
YSE_C_API YseDspProcessor* yse_dsp_frame_source_create(unsigned int capacity);
YSE_C_API unsigned int yse_dsp_frame_source_get_capacity(YseDspProcessor* p);
/** Sets bins `offset` .. `offset + count - 1` (as the engine's set()).
   Returns 1, or 0 for a refused handle or a NULL `values` with a count. */
YSE_C_API int yse_dsp_frame_source_set(YseDspProcessor* p, const float* values, unsigned int count,
                                       unsigned int offset);
/** No bin is set. */
YSE_C_API void yse_dsp_frame_source_clear(YseDspProcessor* p);
/** One past the last bin set. */
YSE_C_API unsigned int yse_dsp_frame_source_get_length(YseDspProcessor* p);
YSE_C_API void yse_dsp_frame_source_set_fill(YseDspProcessor* p, float value);
YSE_C_API float yse_dsp_frame_source_get_fill(YseDspProcessor* p);
/** 1: a full-spectrum frame's bins above Nyquist mirror those below. */
YSE_C_API void yse_dsp_frame_source_set_mirror(YseDspProcessor* p, int on);
YSE_C_API int yse_dsp_frame_source_get_mirror(YseDspProcessor* p);
/** What bin `bin` puts out in a half-spectrum frame or a block. */
YSE_C_API float yse_dsp_frame_source_get_value(YseDspProcessor* p, unsigned int bin);
/** Takes over `source`'s values, fill and mirror. Returns 1, or 0 when
   either handle is refused. */
YSE_C_API int yse_dsp_frame_source_copy(YseDspProcessor* p, YseDspProcessor* source);
/** One run of bins into `out`. */
YSE_C_API unsigned int yse_dsp_frame_source_process_frame(YseDspProcessor* p,
                                                          const YseDspStftFrame* frame, float* out);
/** Blocks as whole frames: sample `i` of each 128 is value `i`. */
YSE_C_API unsigned int yse_dsp_frame_source_process(YseDspProcessor* p, float* out,
                                                    unsigned int length);

/** Room for frames of `capacity` bins (clamped to 1 .. the maximum). */
YSE_C_API YseDspProcessor* yse_dsp_frame_snapshot_create(unsigned int capacity);
YSE_C_API unsigned int yse_dsp_frame_snapshot_get_capacity(YseDspProcessor* p);
/** One run of bins from `in`. */
YSE_C_API unsigned int yse_dsp_frame_snapshot_process_frame(YseDspProcessor* p,
                                                            const YseDspStftFrame* frame,
                                                            const float* in);
/** Blocks as whole frames. Returns `length`. */
YSE_C_API unsigned int yse_dsp_frame_snapshot_process(YseDspProcessor* p, const float* in,
                                                      unsigned int length);
/** Whole frames taken since construction or clear. */
YSE_C_API unsigned long long yse_dsp_frame_snapshot_get_frames(YseDspProcessor* p);
/** The bins of the last whole frame, kept or not; 0 before the first. */
YSE_C_API unsigned int yse_dsp_frame_snapshot_get_bins(YseDspProcessor* p);
/** Bin `bin` of the last whole frame; 0 past its size. */
YSE_C_API float yse_dsp_frame_snapshot_get_value(YseDspProcessor* p, unsigned int bin);
/** The last whole frame: returns how many values it left (its bins, at most
   the capacity) and writes the first `capacity` of them to `out`.
   (NULL, 0) returns the size. */
YSE_C_API unsigned int yse_dsp_frame_snapshot_get_values(YseDspProcessor* p, float* out,
                                                         unsigned int capacity);
YSE_C_API void yse_dsp_frame_snapshot_clear(YseDspProcessor* p);

/* ─── spectralPitchShift / spectralFreqShift: the frame shifters ────────────
   Both take whole frames (first_bin 0) in cartesian form: in place on the
   frame's own `real` / `imaginary` (a frame callback's), or from input to
   output arrays (either input may be NULL, read as 0; the outputs are
   required and may be the inputs). (#1164, #1165) */

/** The highest pitch ratio: four octaves up. */
#define YSE_DSP_SPECTRAL_PITCH_SHIFT_MAXIMUM_RATIO 16.f

/** Transposes by `ratio`, keeping state for `capacity` bins (clamped to 1 to
   the maximum). */
YSE_C_API YseDspProcessor* yse_dsp_spectral_pitch_shift_create(float ratio, unsigned int capacity);
YSE_C_API unsigned int yse_dsp_spectral_pitch_shift_get_capacity(YseDspProcessor* p);
/** The pitch ratio, from the next frame: held to 0 .. the maximum, not
   finite: 1. */
YSE_C_API void yse_dsp_spectral_pitch_shift_set_ratio(YseDspProcessor* p, float ratio);
YSE_C_API float yse_dsp_spectral_pitch_shift_get_ratio(YseDspProcessor* p);
/** A shift in Hz added to every transposed peak. */
YSE_C_API void yse_dsp_spectral_pitch_shift_set_frequency_shift(YseDspProcessor* p, float hz);
YSE_C_API float yse_dsp_spectral_pitch_shift_get_frequency_shift(YseDspProcessor* p);
/** 1 drops bins moved out of 0 .. Nyquist instead of folding them back. */
YSE_C_API void yse_dsp_spectral_pitch_shift_set_clip(YseDspProcessor* p, int on);
YSE_C_API int yse_dsp_spectral_pitch_shift_get_clip(YseDspProcessor* p);
/** Forgets the frames before. */
YSE_C_API void yse_dsp_spectral_pitch_shift_reset(YseDspProcessor* p);
/** One whole frame in place on `frame->real` / `frame->imaginary` (both
   required). */
YSE_C_API unsigned int yse_dsp_spectral_pitch_shift_process_in_place(YseDspProcessor* p,
                                                                     YseDspStftFrame* frame);
YSE_C_API unsigned int
yse_dsp_spectral_pitch_shift_process_frame(YseDspProcessor* p, const YseDspStftFrame* frame,
                                           const float* in_real, const float* in_imaginary,
                                           float* out_real, float* out_imaginary);

/** Shifts by `hz`, for frames of up to `capacity` bins. */
YSE_C_API YseDspProcessor* yse_dsp_spectral_freq_shift_create(float hz, unsigned int capacity);
YSE_C_API unsigned int yse_dsp_spectral_freq_shift_get_capacity(YseDspProcessor* p);
YSE_C_API void yse_dsp_spectral_freq_shift_set_frequency_shift(YseDspProcessor* p, float hz);
YSE_C_API float yse_dsp_spectral_freq_shift_get_frequency_shift(YseDspProcessor* p);
YSE_C_API void yse_dsp_spectral_freq_shift_set_clip(YseDspProcessor* p, int on);
YSE_C_API int yse_dsp_spectral_freq_shift_get_clip(YseDspProcessor* p);
YSE_C_API void yse_dsp_spectral_freq_shift_reset(YseDspProcessor* p);
/** The angle the last frame was turned by, in radians. */
YSE_C_API double yse_dsp_spectral_freq_shift_get_angle(YseDspProcessor* p);
YSE_C_API unsigned int yse_dsp_spectral_freq_shift_process_in_place(YseDspProcessor* p,
                                                                    YseDspStftFrame* frame);
YSE_C_API unsigned int
yse_dsp_spectral_freq_shift_process_frame(YseDspProcessor* p, const YseDspStftFrame* frame,
                                          const float* in_real, const float* in_imaginary,
                                          float* out_real, float* out_imaginary);

#ifdef __cplusplus
}
#endif

#endif
