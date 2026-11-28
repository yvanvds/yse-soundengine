#include "yse_c/yse_dsp_spectral.h"
#include "yse_dsp_processor_internal.hpp"

#include "../dsp/spectral/frameAverage.hpp"
#include "../dsp/spectral/frameClock.hpp"
#include "../dsp/spectral/frameDelta.hpp"
#include "../dsp/spectral/frameList.hpp"
#include "../dsp/spectral/spectralFreqShift.hpp"
#include "../dsp/spectral/spectralPitchShift.hpp"
#include "../dsp/spectral/stft.hpp"
#include "../dsp/spectral/streamingFft.hpp"
#include "../dsp/spectral/vectral.hpp"

#include <algorithm>

namespace {
  namespace DSP = YSE::DSP;
  using yse_c::processor::at;
  using yse_c::processor::drive;
  using yse_c::processor::emit;
  using yse_c::processor::generate;
  using yse_c::processor::get;
  using yse_c::processor::handle;
  using yse_c::processor::in_enum;
  using yse_c::processor::make;
  using yse_c::processor::object;
  using yse_c::processor::one_signal;
  using yse_c::processor::plain;
  using yse_c::processor::query;
  using yse_c::processor::set_list;
  using yse_c::processor::stage;
  using yse_c::processor::three_signals;
  using yse_c::processor::with;

  // One wrapper type per class; the count is how many host arrays a process
  // call stages. The halves, the clock, the frame classes that only take
  // runs and the shifters stage nothing.
  using Fft = handle<DSP::streamingFft, 2>;
  using InverseFft = handle<DSP::streamingInverseFft, 2>;
  using Analysis = handle<DSP::stftAnalysis, 0>;
  using Synthesis = handle<DSP::stftSynthesis, 0>;
  using Stft = handle<DSP::stft, 1>;
  using Clock = handle<DSP::frameClock, 0>;
  using Vectral = handle<DSP::vectral, 3>;
  using Delta = handle<DSP::frameDelta, 1>;
  using Accumulate = handle<DSP::frameAccumulate, 1>;
  using Average = handle<DSP::frameAverage, 1>;
  using Smooth = handle<DSP::frameSmooth, 1>;
  using Source = handle<DSP::frameSource, 0>;
  using Snapshot = handle<DSP::frameSnapshot, 1>;
  using PitchShift = handle<DSP::spectralPitchShift, 0>;
  using FreqShift = handle<DSP::spectralFreqShift, 0>;

  // The constants the header spells as macros.
  static_assert(YSE_DSP_STREAMING_FFT_DEFAULT_SIZE == DSP::streamingTransform::DEFAULT_SIZE,
                "yse_dsp_spectral.h: YSE_DSP_STREAMING_FFT_DEFAULT_SIZE drifted");
  static_assert(YSE_DSP_STREAMING_FFT_MINIMUM_SIZE == DSP::streamingTransform::MINIMUM_SIZE,
                "yse_dsp_spectral.h: YSE_DSP_STREAMING_FFT_MINIMUM_SIZE drifted");
  static_assert(YSE_DSP_STREAMING_FFT_MAXIMUM_SIZE == DSP::streamingTransform::MAXIMUM_SIZE,
                "yse_dsp_spectral.h: YSE_DSP_STREAMING_FFT_MAXIMUM_SIZE drifted");
  static_assert(YSE_DSP_STREAMING_FFT_MAXIMUM_INTERVAL == DSP::streamingTransform::MAXIMUM_INTERVAL,
                "yse_dsp_spectral.h: YSE_DSP_STREAMING_FFT_MAXIMUM_INTERVAL drifted");
  static_assert(YSE_DSP_STFT_DEFAULT_SIZE == DSP::stft::DEFAULT_SIZE,
                "yse_dsp_spectral.h: YSE_DSP_STFT_DEFAULT_SIZE drifted");
  static_assert(YSE_DSP_STFT_DEFAULT_OVERLAP == DSP::stft::DEFAULT_OVERLAP,
                "yse_dsp_spectral.h: YSE_DSP_STFT_DEFAULT_OVERLAP drifted");
  static_assert(YSE_DSP_STFT_MINIMUM_SIZE == DSP::stft::MINIMUM_SIZE,
                "yse_dsp_spectral.h: YSE_DSP_STFT_MINIMUM_SIZE drifted");
  static_assert(YSE_DSP_STFT_MAXIMUM_SIZE == DSP::stft::MAXIMUM_SIZE,
                "yse_dsp_spectral.h: YSE_DSP_STFT_MAXIMUM_SIZE drifted");
  static_assert(YSE_DSP_VECTRAL_DEFAULT_SIZE == DSP::vectral::DEFAULT_SIZE,
                "yse_dsp_spectral.h: YSE_DSP_VECTRAL_DEFAULT_SIZE drifted");
  static_assert(YSE_DSP_VECTRAL_MAXIMUM_SIZE == DSP::vectral::MAXIMUM_SIZE,
                "yse_dsp_spectral.h: YSE_DSP_VECTRAL_MAXIMUM_SIZE drifted");
  // One pair of capacity macros for every frame class: each must agree.
  static_assert(YSE_DSP_FRAME_DEFAULT_CAPACITY == DSP::frameDelta::DEFAULT_CAPACITY &&
                    YSE_DSP_FRAME_DEFAULT_CAPACITY == DSP::frameAccumulate::DEFAULT_CAPACITY &&
                    YSE_DSP_FRAME_DEFAULT_CAPACITY == DSP::frameAverage::DEFAULT_CAPACITY &&
                    YSE_DSP_FRAME_DEFAULT_CAPACITY == DSP::frameSource::DEFAULT_CAPACITY &&
                    YSE_DSP_FRAME_DEFAULT_CAPACITY == DSP::frameSnapshot::DEFAULT_CAPACITY &&
                    YSE_DSP_FRAME_DEFAULT_CAPACITY == DSP::spectralPitchShift::DEFAULT_CAPACITY &&
                    YSE_DSP_FRAME_DEFAULT_CAPACITY == DSP::spectralFreqShift::DEFAULT_CAPACITY,
                "yse_dsp_spectral.h: YSE_DSP_FRAME_DEFAULT_CAPACITY drifted");
  static_assert(YSE_DSP_FRAME_MAXIMUM_CAPACITY == DSP::frameDelta::MAXIMUM_CAPACITY &&
                    YSE_DSP_FRAME_MAXIMUM_CAPACITY == DSP::frameAccumulate::MAXIMUM_CAPACITY &&
                    YSE_DSP_FRAME_MAXIMUM_CAPACITY == DSP::frameAverage::MAXIMUM_CAPACITY &&
                    YSE_DSP_FRAME_MAXIMUM_CAPACITY == DSP::frameSource::MAXIMUM_CAPACITY &&
                    YSE_DSP_FRAME_MAXIMUM_CAPACITY == DSP::frameSnapshot::MAXIMUM_CAPACITY &&
                    YSE_DSP_FRAME_MAXIMUM_CAPACITY == DSP::spectralPitchShift::MAXIMUM_CAPACITY &&
                    YSE_DSP_FRAME_MAXIMUM_CAPACITY == DSP::spectralFreqShift::MAXIMUM_CAPACITY,
                "yse_dsp_spectral.h: YSE_DSP_FRAME_MAXIMUM_CAPACITY drifted");
  static_assert(YSE_DSP_FRAME_MAXIMUM_FRAME_SIZE == DSP::frameAverage::MAXIMUM_FRAME_SIZE &&
                    YSE_DSP_FRAME_MAXIMUM_FRAME_SIZE == DSP::frameSmooth::MAXIMUM_FRAME_SIZE,
                "yse_dsp_spectral.h: YSE_DSP_FRAME_MAXIMUM_FRAME_SIZE drifted");
  static_assert(YSE_DSP_FRAME_AVERAGE_DEFAULT_FRAMES == DSP::frameAverage::DEFAULT_FRAMES,
                "yse_dsp_spectral.h: YSE_DSP_FRAME_AVERAGE_DEFAULT_FRAMES drifted");
  static_assert(YSE_DSP_FRAME_AVERAGE_MAXIMUM_FRAMES == DSP::frameAverage::MAXIMUM_FRAMES,
                "yse_dsp_spectral.h: YSE_DSP_FRAME_AVERAGE_MAXIMUM_FRAMES drifted");
  static_assert(YSE_DSP_FRAME_SMOOTH_DEFAULT_SMOOTHNESS == DSP::frameSmooth::DEFAULT_SMOOTHNESS,
                "yse_dsp_spectral.h: YSE_DSP_FRAME_SMOOTH_DEFAULT_SMOOTHNESS drifted");
  static_assert(YSE_DSP_FRAME_SMOOTH_MAXIMUM_SMOOTHNESS == DSP::frameSmooth::MAXIMUM_SMOOTHNESS,
                "yse_dsp_spectral.h: YSE_DSP_FRAME_SMOOTH_MAXIMUM_SMOOTHNESS drifted");
  static_assert(YSE_DSP_SPECTRAL_PITCH_SHIFT_MAXIMUM_RATIO ==
                    DSP::spectralPitchShift::MAXIMUM_RATIO,
                "yse_dsp_spectral.h: YSE_DSP_SPECTRAL_PITCH_SHIFT_MAXIMUM_RATIO drifted");
  // A frame's index and an stft's frame count cross as unsigned long long,
  // the engine's U64; its bin fields as unsigned int, the engine's UInt.
  static_assert(sizeof(unsigned long long) == sizeof(U64),
                "yse_dsp_spectral.h: a frame index must be the engine's U64");
  static_assert(sizeof(unsigned int) == sizeof(UInt),
                "yse_dsp_spectral.h: a frame's bin fields must be the engine's UInt");

  // ── Helpers ──────────────────────────────────────────────────────────

  // A window crossing the ABI: one outside the enum is the engine default
  // for a constructor.
  DSP::stftWindow::TYPE window_of(YseDspStftWindow w) noexcept {
    return in_enum(w, YSE_DSP_STFT_BLACKMAN) ? static_cast<DSP::stftWindow::TYPE>(w)
                                             : DSP::stftWindow::HANNING;
  }

  // The C frame and the engine's, field by field (the bool differs).
  DSP::stftFrame to_engine(const YseDspStftFrame& f) noexcept {
    DSP::stftFrame e;
    e.real = f.real;
    e.imaginary = f.imaginary;
    e.firstBin = f.first_bin;
    e.count = f.count;
    e.bins = f.bins;
    e.size = f.size;
    e.hop = f.hop;
    e.fullSpectrum = f.full_spectrum != 0;
    e.index = f.index;
    return e;
  }
  YseDspStftFrame to_c(const DSP::stftFrame& e) noexcept {
    YseDspStftFrame f;
    f.real = e.real;
    f.imaginary = e.imaginary;
    f.first_bin = e.firstBin;
    f.count = e.count;
    f.bins = e.bins;
    f.size = e.size;
    f.hop = e.hop;
    f.full_spectrum = e.fullSpectrum ? 1 : 0;
    f.index = e.index;
    return f;
  }

  // One frame call: `run(object, frame)` if `p` is an H and `frame` is not
  // NULL. Returns the frame's count, or 0 (nothing run). The caller checks
  // its own required arrays first.
  template <typename H, typename F>
  unsigned int on_frame(YseDspProcessor* p, const YseDspStftFrame* frame, F&& run) {
    auto* o = object<H>(p);
    if (o == nullptr || frame == nullptr) return 0;
    run(*o, to_engine(*frame));
    return frame->count;
  }

  // A run of bins through a frame class, `in` to `out`.
  template <typename H>
  unsigned int run_of_bins(YseDspProcessor* p, const YseDspStftFrame* frame, const float* in,
                           float* out) {
    if (in == nullptr || out == nullptr) return 0;
    return on_frame<H>(p, frame,
                       [&](typename H::object_type& f, const DSP::stftFrame& e) { f(e, in, out); });
  }

  // A whole frame through a shifter, from input to output arrays.
  template <typename H>
  unsigned int shift_frame(YseDspProcessor* p, const YseDspStftFrame* frame, const float* in_real,
                           const float* in_imaginary, float* out_real, float* out_imaginary) {
    if (out_real == nullptr || out_imaginary == nullptr) return 0;
    return on_frame<H>(p, frame, [&](typename H::object_type& f, const DSP::stftFrame& e) {
      f(e, in_real, in_imaginary, out_real, out_imaginary);
    });
  }

  // A whole frame through a shifter, in place on the frame's own arrays.
  template <typename H> unsigned int shift_in_place(YseDspProcessor* p, YseDspStftFrame* frame) {
    if (frame == nullptr || frame->real == nullptr || frame->imaginary == nullptr) return 0;
    return on_frame<H>(p, frame, [](typename H::object_type& f, const DSP::stftFrame& e) {
      DSP::stftFrame view = e;
      f(view);
    });
  }

  // The streamingTransform behind either transform class's handle, or NULL.
  DSP::streamingTransform* transform(YseDspProcessor* p) noexcept {
    if (DSP::streamingFft* f = object<Fft>(p)) return f;
    if (DSP::streamingInverseFft* f = object<InverseFft>(p)) return f;
    return nullptr;
  }
  template <typename R, typename F> R transform_query(YseDspProcessor* p, R fallback, F&& f) {
    DSP::streamingTransform* t = transform(p);
    return t != nullptr ? static_cast<R>(f(*t)) : fallback;
  }

  // One transform call on an H (0 for a handle of the other class).
  template <typename H>
  unsigned int transform_process(YseDspProcessor* p, const float* real, const float* imaginary,
                                 float* real_out, float* imaginary_out, float* sync_out,
                                 unsigned int length) {
    return drive<H>(p, length, [&](H& h, unsigned o, unsigned n) {
      if (imaginary != nullptr) {
        h.object(stage(h.scratch[0], real + o, n), stage(h.scratch[1], imaginary + o, n));
      } else {
        h.object(stage(h.scratch[0], real + o, n));
      }
      emit(h.object.real(), real_out + o, n);
      emit(h.object.imaginary(), at(imaginary_out, o), n);
      emit(h.object.sync(), at(sync_out, o), n);
    });
  }

  // The host's frame callback, called from inside stft::process. The view
  // shares the analysis arrays, so bins the host changes go back.
  struct frameTarget {
    YseDspStftFrameCallback callback;
    void* user;
  };
  void call_host(DSP::stftFrame& frame, void* user) {
    const auto* target = static_cast<const frameTarget*>(user);
    YseDspStftFrame view = to_c(frame);
    target->callback(&view, target->user);
  }

  // Bins into a synthesis half: `count` from `first` on, set or added.
  unsigned int put_bins(YseDspProcessor* p, unsigned int first, const float* real,
                        const float* imaginary, unsigned int count, bool add) {
    auto* o = object<Synthesis>(p);
    if (o == nullptr || real == nullptr || imaginary == nullptr) return 0;
    const unsigned bins = o->bins();
    if (first >= bins) return 0;
    const unsigned n = std::min(count, bins - first);
    float* re = o->real() + first;
    float* im = o->imaginary() + first;
    for (unsigned k = 0; k < n; ++k) {
      re[k] = add ? re[k] + real[k] : real[k];
      im[k] = add ? im[k] + imaginary[k] : imaginary[k];
    }
    return n;
  }
} // namespace

extern "C" {

// ─── streamingFft / streamingInverseFft ─────────────────────────────────

YSE_C_API unsigned int yse_dsp_streaming_fft_fit_size(unsigned int size) {
  return DSP::streamingTransform::fitSize(size);
}
YSE_C_API unsigned int yse_dsp_streaming_fft_fit_interval(unsigned int interval,
                                                          unsigned int size) {
  return DSP::streamingTransform::fitInterval(interval, size);
}
YSE_C_API YseDspProcessor* yse_dsp_streaming_fft_create(unsigned int size, unsigned int interval,
                                                        unsigned int offset) {
  return make<Fft>("yse_dsp_streaming_fft_create", size, interval, offset);
}
YSE_C_API YseDspProcessor* yse_dsp_streaming_inverse_fft_create(unsigned int size,
                                                                unsigned int interval,
                                                                unsigned int offset) {
  return make<InverseFft>("yse_dsp_streaming_inverse_fft_create", size, interval, offset);
}
YSE_C_API unsigned int yse_dsp_streaming_fft_get_size(YseDspProcessor* p) {
  return transform_query(p, 0u, [](DSP::streamingTransform& f) { return f.size(); });
}
YSE_C_API unsigned int yse_dsp_streaming_fft_get_interval(YseDspProcessor* p) {
  return transform_query(p, 0u, [](DSP::streamingTransform& f) { return f.interval(); });
}
YSE_C_API unsigned int yse_dsp_streaming_fft_get_offset(YseDspProcessor* p) {
  return transform_query(p, 0u, [](DSP::streamingTransform& f) { return f.offset(); });
}
YSE_C_API void yse_dsp_streaming_fft_set_offset(YseDspProcessor* p, unsigned int samples) {
  if (DSP::streamingTransform* t = transform(p)) t->offset(samples);
}
YSE_C_API unsigned int yse_dsp_streaming_fft_get_latency(YseDspProcessor* p) {
  return transform_query(p, 0u, [](DSP::streamingTransform& f) { return f.latency(); });
}
YSE_C_API void yse_dsp_streaming_fft_reset(YseDspProcessor* p) {
  if (DSP::streamingTransform* t = transform(p)) t->reset();
}
YSE_C_API unsigned int yse_dsp_streaming_fft_process(YseDspProcessor* p, const float* real,
                                                     const float* imaginary, float* real_out,
                                                     float* imaginary_out, float* sync_out,
                                                     unsigned int length) {
  if (real == nullptr || real_out == nullptr) return 0;
  if (get<Fft>(p) != nullptr)
    return transform_process<Fft>(p, real, imaginary, real_out, imaginary_out, sync_out, length);
  return transform_process<InverseFft>(p, real, imaginary, real_out, imaginary_out, sync_out,
                                       length);
}

// ─── stftWindow ─────────────────────────────────────────────────────────

YSE_C_API float yse_dsp_stft_window_value(YseDspStftWindow type, unsigned int n,
                                          unsigned int size) {
  // The engine's switch reads an unknown type as SQUARE; keep the cast
  // within the enum all the same.
  const auto t = in_enum(type, YSE_DSP_STFT_BLACKMAN) ? static_cast<DSP::stftWindow::TYPE>(type)
                                                      : DSP::stftWindow::SQUARE;
  return DSP::stftWindow::value(t, n, size);
}
YSE_C_API void yse_dsp_stft_window_fill(YseDspStftWindow type, float* out, unsigned int size) {
  if (out == nullptr) return;
  const auto t = in_enum(type, YSE_DSP_STFT_BLACKMAN) ? static_cast<DSP::stftWindow::TYPE>(type)
                                                      : DSP::stftWindow::SQUARE;
  DSP::stftWindow::fill(t, out, size);
}

// ─── stftAnalysis ───────────────────────────────────────────────────────

YSE_C_API YseDspProcessor* yse_dsp_stft_analysis_create(unsigned int size, int full_spectrum,
                                                        YseDspStftWindow window) {
  return make<Analysis>("yse_dsp_stft_analysis_create", size, full_spectrum != 0,
                        window_of(window));
}
YSE_C_API unsigned int yse_dsp_stft_analysis_get_size(YseDspProcessor* p) {
  return query<Analysis>(p, 0u, [](DSP::stftAnalysis& f) { return f.size(); });
}
YSE_C_API unsigned int yse_dsp_stft_analysis_get_bins(YseDspProcessor* p) {
  return query<Analysis>(p, 0u, [](DSP::stftAnalysis& f) { return f.bins(); });
}
YSE_C_API int yse_dsp_stft_analysis_is_full_spectrum(YseDspProcessor* p) {
  return query<Analysis>(p, 0, [](DSP::stftAnalysis& f) { return f.fullSpectrum() ? 1 : 0; });
}
YSE_C_API void yse_dsp_stft_analysis_set_window(YseDspProcessor* p, YseDspStftWindow window) {
  if (!in_enum(window, YSE_DSP_STFT_BLACKMAN)) return;
  with<Analysis>(p, [&](DSP::stftAnalysis& f) { f.window(window_of(window)); });
}
YSE_C_API YseDspStftWindow yse_dsp_stft_analysis_get_window(YseDspProcessor* p) {
  return query<Analysis>(p, YSE_DSP_STFT_SQUARE, [](DSP::stftAnalysis& f) {
    return static_cast<YseDspStftWindow>(f.window());
  });
}
YSE_C_API unsigned int yse_dsp_stft_analysis_write(YseDspProcessor* p, const float* samples,
                                                   unsigned int count) {
  auto* o = object<Analysis>(p);
  if (o == nullptr || samples == nullptr) return 0;
  o->write(samples, count);
  return count;
}
YSE_C_API void yse_dsp_stft_analysis_analyse(YseDspProcessor* p) {
  with<Analysis>(p, [](DSP::stftAnalysis& f) { f.analyse(); });
}
YSE_C_API unsigned int yse_dsp_stft_analysis_get_spectrum(YseDspProcessor* p, float* real,
                                                          float* imaginary, unsigned int capacity) {
  return query<Analysis>(p, 0u, [&](DSP::stftAnalysis& f) {
    const unsigned bins = f.bins();
    const unsigned n = std::min(bins, capacity);
    if (real != nullptr) std::copy(f.real(), f.real() + n, real);
    if (imaginary != nullptr) std::copy(f.imaginary(), f.imaginary() + n, imaginary);
    return bins;
  });
}
YSE_C_API void yse_dsp_stft_analysis_reset(YseDspProcessor* p) {
  with<Analysis>(p, [](DSP::stftAnalysis& f) { f.reset(); });
}

// ─── stftSynthesis ──────────────────────────────────────────────────────

YSE_C_API YseDspProcessor* yse_dsp_stft_synthesis_create(unsigned int size, unsigned int overlap,
                                                         int full_spectrum, YseDspStftWindow window,
                                                         YseDspStftWindow analysis_window) {
  return make<Synthesis>("yse_dsp_stft_synthesis_create", size, overlap, full_spectrum != 0,
                         window_of(window), window_of(analysis_window));
}
YSE_C_API unsigned int yse_dsp_stft_synthesis_get_size(YseDspProcessor* p) {
  return query<Synthesis>(p, 0u, [](DSP::stftSynthesis& f) { return f.size(); });
}
YSE_C_API unsigned int yse_dsp_stft_synthesis_get_hop(YseDspProcessor* p) {
  return query<Synthesis>(p, 0u, [](DSP::stftSynthesis& f) { return f.hop(); });
}
YSE_C_API unsigned int yse_dsp_stft_synthesis_get_overlap(YseDspProcessor* p) {
  return query<Synthesis>(p, 0u, [](DSP::stftSynthesis& f) { return f.overlap(); });
}
YSE_C_API unsigned int yse_dsp_stft_synthesis_get_bins(YseDspProcessor* p) {
  return query<Synthesis>(p, 0u, [](DSP::stftSynthesis& f) { return f.bins(); });
}
YSE_C_API int yse_dsp_stft_synthesis_is_full_spectrum(YseDspProcessor* p) {
  return query<Synthesis>(p, 0, [](DSP::stftSynthesis& f) { return f.fullSpectrum() ? 1 : 0; });
}
YSE_C_API void yse_dsp_stft_synthesis_set_window(YseDspProcessor* p, YseDspStftWindow window,
                                                 YseDspStftWindow analysis_window) {
  if (!in_enum(window, YSE_DSP_STFT_BLACKMAN) || !in_enum(analysis_window, YSE_DSP_STFT_BLACKMAN))
    return;
  with<Synthesis>(
      p, [&](DSP::stftSynthesis& f) { f.window(window_of(window), window_of(analysis_window)); });
}
YSE_C_API YseDspStftWindow yse_dsp_stft_synthesis_get_window(YseDspProcessor* p) {
  return query<Synthesis>(p, YSE_DSP_STFT_SQUARE, [](DSP::stftSynthesis& f) {
    return static_cast<YseDspStftWindow>(f.window());
  });
}
YSE_C_API YseDspStftWindow yse_dsp_stft_synthesis_get_analysis_window(YseDspProcessor* p) {
  return query<Synthesis>(p, YSE_DSP_STFT_SQUARE, [](DSP::stftSynthesis& f) {
    return static_cast<YseDspStftWindow>(f.analysisWindow());
  });
}
YSE_C_API float yse_dsp_stft_synthesis_get_gain(YseDspProcessor* p, unsigned int position) {
  return query<Synthesis>(p, 0.f, [&](DSP::stftSynthesis& f) { return f.gain(position); });
}
YSE_C_API unsigned int yse_dsp_stft_synthesis_set_bins(YseDspProcessor* p, unsigned int first_bin,
                                                       const float* real, const float* imaginary,
                                                       unsigned int count) {
  return put_bins(p, first_bin, real, imaginary, count, false);
}
YSE_C_API unsigned int yse_dsp_stft_synthesis_add_bins(YseDspProcessor* p, unsigned int first_bin,
                                                       const float* real, const float* imaginary,
                                                       unsigned int count) {
  return put_bins(p, first_bin, real, imaginary, count, true);
}
YSE_C_API void yse_dsp_stft_synthesis_clear(YseDspProcessor* p) {
  with<Synthesis>(p, [](DSP::stftSynthesis& f) { f.clear(); });
}
YSE_C_API void yse_dsp_stft_synthesis_synthesise(YseDspProcessor* p) {
  with<Synthesis>(p, [](DSP::stftSynthesis& f) { f.synthesise(); });
}
YSE_C_API unsigned int yse_dsp_stft_synthesis_read(YseDspProcessor* p, float* out,
                                                   unsigned int count) {
  auto* o = object<Synthesis>(p);
  if (o == nullptr || out == nullptr) return 0;
  o->read(out, count);
  return count;
}
YSE_C_API void yse_dsp_stft_synthesis_reset(YseDspProcessor* p) {
  with<Synthesis>(p, [](DSP::stftSynthesis& f) { f.reset(); });
}

// ─── stft ───────────────────────────────────────────────────────────────

YSE_C_API unsigned int yse_dsp_stft_fit_size(unsigned int size) {
  return DSP::stft::fitSize(size);
}
YSE_C_API unsigned int yse_dsp_stft_fit_overlap(unsigned int overlap, unsigned int size) {
  return DSP::stft::fitOverlap(overlap, size);
}
YSE_C_API YseDspProcessor* yse_dsp_stft_create(unsigned int size, unsigned int overlap,
                                               int full_spectrum, unsigned int offset) {
  return make<Stft>("yse_dsp_stft_create", size, overlap, full_spectrum != 0, offset);
}
YSE_C_API unsigned int yse_dsp_stft_get_size(YseDspProcessor* p) {
  return query<Stft>(p, 0u, [](DSP::stft& f) { return f.size(); });
}
YSE_C_API unsigned int yse_dsp_stft_get_hop(YseDspProcessor* p) {
  return query<Stft>(p, 0u, [](DSP::stft& f) { return f.hop(); });
}
YSE_C_API unsigned int yse_dsp_stft_get_overlap(YseDspProcessor* p) {
  return query<Stft>(p, 0u, [](DSP::stft& f) { return f.overlap(); });
}
YSE_C_API unsigned int yse_dsp_stft_get_offset(YseDspProcessor* p) {
  return query<Stft>(p, 0u, [](DSP::stft& f) { return f.offset(); });
}
YSE_C_API unsigned int yse_dsp_stft_get_bins(YseDspProcessor* p) {
  return query<Stft>(p, 0u, [](DSP::stft& f) { return f.bins(); });
}
YSE_C_API int yse_dsp_stft_is_full_spectrum(YseDspProcessor* p) {
  return query<Stft>(p, 0, [](DSP::stft& f) { return f.fullSpectrum() ? 1 : 0; });
}
YSE_C_API unsigned int yse_dsp_stft_get_latency(YseDspProcessor* p) {
  return query<Stft>(p, 0u, [](DSP::stft& f) { return f.latency(); });
}
YSE_C_API unsigned long long yse_dsp_stft_get_frames(YseDspProcessor* p) {
  return query<Stft>(p, 0ull, [](DSP::stft& f) { return f.frames(); });
}
YSE_C_API void yse_dsp_stft_set_window(YseDspProcessor* p, YseDspStftWindow analysis,
                                       YseDspStftWindow synthesis) {
  if (!in_enum(analysis, YSE_DSP_STFT_BLACKMAN) || !in_enum(synthesis, YSE_DSP_STFT_BLACKMAN))
    return;
  with<Stft>(p, [&](DSP::stft& f) { f.window(window_of(analysis), window_of(synthesis)); });
}
YSE_C_API YseDspStftWindow yse_dsp_stft_get_analysis_window(YseDspProcessor* p) {
  return query<Stft>(p, YSE_DSP_STFT_SQUARE, [](DSP::stft& f) {
    return static_cast<YseDspStftWindow>(f.analysisWindow());
  });
}
YSE_C_API YseDspStftWindow yse_dsp_stft_get_synthesis_window(YseDspProcessor* p) {
  return query<Stft>(p, YSE_DSP_STFT_SQUARE, [](DSP::stft& f) {
    return static_cast<YseDspStftWindow>(f.synthesisWindow());
  });
}
YSE_C_API void yse_dsp_stft_set_offset(YseDspProcessor* p, unsigned int samples) {
  with<Stft>(p, [&](DSP::stft& f) { f.offset(samples); });
}
YSE_C_API void yse_dsp_stft_reset(YseDspProcessor* p) {
  with<Stft>(p, [](DSP::stft& f) { f.reset(); });
}
YSE_C_API unsigned int yse_dsp_stft_process(YseDspProcessor* p, const float* in, float* out,
                                            unsigned int length, YseDspStftFrameCallback callback,
                                            void* user_data) {
  frameTarget target{callback, user_data};
  return one_signal<Stft>(p, in, out, length, [&](Stft& h, DSP::buffer& a) -> DSP::buffer& {
    return callback != nullptr ? h.object(a, &call_host, &target) : h.object(a);
  });
}

// ─── frameClock ─────────────────────────────────────────────────────────

YSE_C_API YseDspProcessor* yse_dsp_frame_clock_create(unsigned int size, unsigned int interval,
                                                      unsigned int offset) {
  return make<Clock>("yse_dsp_frame_clock_create", size, interval, offset);
}
YSE_C_API unsigned int yse_dsp_frame_clock_get_size(YseDspProcessor* p) {
  return query<Clock>(p, 0u, [](DSP::frameClock& f) { return f.size(); });
}
YSE_C_API unsigned int yse_dsp_frame_clock_get_interval(YseDspProcessor* p) {
  return query<Clock>(p, 0u, [](DSP::frameClock& f) { return f.interval(); });
}
YSE_C_API unsigned int yse_dsp_frame_clock_get_offset(YseDspProcessor* p) {
  return query<Clock>(p, 0u, [](DSP::frameClock& f) { return f.offset(); });
}
YSE_C_API void yse_dsp_frame_clock_set_offset(YseDspProcessor* p, unsigned int samples) {
  with<Clock>(p, [&](DSP::frameClock& f) { f.offset(samples); });
}
YSE_C_API unsigned int yse_dsp_frame_clock_get_position(YseDspProcessor* p) {
  return query<Clock>(p, 0u, [](DSP::frameClock& f) { return f.position(); });
}
YSE_C_API unsigned int yse_dsp_frame_clock_until_frame(YseDspProcessor* p) {
  return query<Clock>(p, 0u, [](DSP::frameClock& f) { return f.untilFrame(); });
}
YSE_C_API int yse_dsp_frame_clock_advance(YseDspProcessor* p, unsigned int samples) {
  return query<Clock>(p, 0, [&](DSP::frameClock& f) { return f.advance(samples) ? 1 : 0; });
}
YSE_C_API void yse_dsp_frame_clock_reset(YseDspProcessor* p) {
  with<Clock>(p, [](DSP::frameClock& f) { f.reset(); });
}

// ─── vectral ────────────────────────────────────────────────────────────

YSE_C_API YseDspProcessor* yse_dsp_vectral_create(unsigned int capacity) {
  return make<Vectral>("yse_dsp_vectral_create", capacity);
}
YSE_C_API unsigned int yse_dsp_vectral_get_capacity(YseDspProcessor* p) {
  return query<Vectral>(p, 0u, [](DSP::vectral& f) { return f.capacity(); });
}
YSE_C_API void yse_dsp_vectral_set_size(YseDspProcessor* p, unsigned int values) {
  with<Vectral>(p, [&](DSP::vectral& f) { f.size(values); });
}
YSE_C_API unsigned int yse_dsp_vectral_get_size(YseDspProcessor* p) {
  return query<Vectral>(p, 0u, [](DSP::vectral& f) { return f.size(); });
}
YSE_C_API void yse_dsp_vectral_set_rampsmooth(YseDspProcessor* p, float up, float down) {
  with<Vectral>(p, [&](DSP::vectral& f) { f.rampsmooth(up, down); });
}
YSE_C_API void yse_dsp_vectral_set_slide(YseDspProcessor* p, float up, float down) {
  with<Vectral>(p, [&](DSP::vectral& f) { f.slide(up, down); });
}
YSE_C_API void yse_dsp_vectral_set_deltaclip(YseDspProcessor* p, float lowest, float highest) {
  with<Vectral>(p, [&](DSP::vectral& f) { f.deltaclip(lowest, highest); });
}
YSE_C_API void yse_dsp_vectral_clear(YseDspProcessor* p) {
  with<Vectral>(p, [](DSP::vectral& f) { f.clear(); });
}
YSE_C_API YseDspVectralMode yse_dsp_vectral_get_mode(YseDspProcessor* p) {
  return query<Vectral>(p, YSE_DSP_VECTRAL_RAMPSMOOTH,
                        [](DSP::vectral& f) { return static_cast<YseDspVectralMode>(f.mode()); });
}
YSE_C_API float yse_dsp_vectral_get_ramp_up(YseDspProcessor* p) {
  return query<Vectral>(p, 0.f, [](DSP::vectral& f) { return f.rampUp(); });
}
YSE_C_API float yse_dsp_vectral_get_ramp_down(YseDspProcessor* p) {
  return query<Vectral>(p, 0.f, [](DSP::vectral& f) { return f.rampDown(); });
}
YSE_C_API float yse_dsp_vectral_get_slide_up(YseDspProcessor* p) {
  return query<Vectral>(p, 0.f, [](DSP::vectral& f) { return f.slideUp(); });
}
YSE_C_API float yse_dsp_vectral_get_slide_down(YseDspProcessor* p) {
  return query<Vectral>(p, 0.f, [](DSP::vectral& f) { return f.slideDown(); });
}
YSE_C_API float yse_dsp_vectral_get_clip_lowest(YseDspProcessor* p) {
  return query<Vectral>(p, 0.f, [](DSP::vectral& f) { return f.clipLowest(); });
}
YSE_C_API float yse_dsp_vectral_get_clip_highest(YseDspProcessor* p) {
  return query<Vectral>(p, 0.f, [](DSP::vectral& f) { return f.clipHighest(); });
}
YSE_C_API float yse_dsp_vectral_get_value(YseDspProcessor* p, unsigned int index) {
  return query<Vectral>(p, 0.f, [&](DSP::vectral& f) { return f.value(index); });
}
YSE_C_API float yse_dsp_vectral_process_sample(YseDspProcessor* p, float output_index,
                                               float input_index, float in) {
  return query<Vectral>(p, 0.f,
                        [&](DSP::vectral& f) { return f.process(output_index, input_index, in); });
}
YSE_C_API unsigned int yse_dsp_vectral_process(YseDspProcessor* p, const float* output_index,
                                               const float* input_index, const float* in,
                                               float* out, unsigned int length) {
  return three_signals<Vectral>(p, output_index, input_index, in, out, length,
                                [](Vectral& h, DSP::buffer& a, DSP::buffer& b,
                                   DSP::buffer& c) -> DSP::buffer& { return h.object(a, b, c); });
}

// ─── frameDelta / frameAccumulate ───────────────────────────────────────

YSE_C_API YseDspProcessor* yse_dsp_frame_delta_create(unsigned int capacity) {
  return make<Delta>("yse_dsp_frame_delta_create", capacity);
}
YSE_C_API unsigned int yse_dsp_frame_delta_get_capacity(YseDspProcessor* p) {
  return query<Delta>(p, 0u, [](DSP::frameDelta& f) { return f.capacity(); });
}
YSE_C_API void yse_dsp_frame_delta_clear(YseDspProcessor* p) {
  with<Delta>(p, [](DSP::frameDelta& f) { f.clear(); });
}
YSE_C_API float yse_dsp_frame_delta_get_previous(YseDspProcessor* p, unsigned int bin) {
  return query<Delta>(p, 0.f, [&](DSP::frameDelta& f) { return f.previous(bin); });
}
YSE_C_API unsigned int yse_dsp_frame_delta_process_frame(YseDspProcessor* p,
                                                         const YseDspStftFrame* frame,
                                                         const float* in, float* out) {
  return run_of_bins<Delta>(p, frame, in, out);
}
YSE_C_API unsigned int yse_dsp_frame_delta_process(YseDspProcessor* p, const float* in, float* out,
                                                   unsigned int length) {
  return plain<Delta>(p, in, out, length);
}

YSE_C_API YseDspProcessor* yse_dsp_frame_accumulate_create(unsigned int capacity, int wrap_phase) {
  return make<Accumulate>("yse_dsp_frame_accumulate_create", capacity, wrap_phase != 0);
}
YSE_C_API unsigned int yse_dsp_frame_accumulate_get_capacity(YseDspProcessor* p) {
  return query<Accumulate>(p, 0u, [](DSP::frameAccumulate& f) { return f.capacity(); });
}
YSE_C_API void yse_dsp_frame_accumulate_set_wrap(YseDspProcessor* p, int on) {
  with<Accumulate>(p, [&](DSP::frameAccumulate& f) { f.wrap(on != 0); });
}
YSE_C_API int yse_dsp_frame_accumulate_get_wrap(YseDspProcessor* p) {
  return query<Accumulate>(p, 0, [](DSP::frameAccumulate& f) { return f.wrap() ? 1 : 0; });
}
YSE_C_API void yse_dsp_frame_accumulate_clear(YseDspProcessor* p) {
  with<Accumulate>(p, [](DSP::frameAccumulate& f) { f.clear(); });
}
YSE_C_API float yse_dsp_frame_accumulate_get_value(YseDspProcessor* p, unsigned int bin) {
  return query<Accumulate>(p, 0.f, [&](DSP::frameAccumulate& f) { return f.value(bin); });
}
YSE_C_API unsigned int yse_dsp_frame_accumulate_process_frame(YseDspProcessor* p,
                                                              const YseDspStftFrame* frame,
                                                              const float* in, float* out) {
  return run_of_bins<Accumulate>(p, frame, in, out);
}
YSE_C_API unsigned int yse_dsp_frame_accumulate_process(YseDspProcessor* p, const float* in,
                                                        float* out, unsigned int length) {
  return plain<Accumulate>(p, in, out, length);
}

// ─── frameAverage / frameSmooth ─────────────────────────────────────────

YSE_C_API YseDspProcessor* yse_dsp_frame_average_create(unsigned int max_frames,
                                                        unsigned int capacity) {
  return make<Average>("yse_dsp_frame_average_create", max_frames, capacity);
}
YSE_C_API unsigned int yse_dsp_frame_average_get_capacity(YseDspProcessor* p) {
  return query<Average>(p, 0u, [](DSP::frameAverage& f) { return f.capacity(); });
}
YSE_C_API unsigned int yse_dsp_frame_average_get_max_frames(YseDspProcessor* p) {
  return query<Average>(p, 0u, [](DSP::frameAverage& f) { return f.maxFrames(); });
}
YSE_C_API void yse_dsp_frame_average_set_frame_count(YseDspProcessor* p, unsigned int frames) {
  with<Average>(p, [&](DSP::frameAverage& f) { f.frameCount(frames); });
}
YSE_C_API unsigned int yse_dsp_frame_average_get_frame_count(YseDspProcessor* p) {
  return query<Average>(p, 0u, [](DSP::frameAverage& f) { return f.frameCount(); });
}
YSE_C_API void yse_dsp_frame_average_set_frame_size(YseDspProcessor* p, unsigned int samples) {
  with<Average>(p, [&](DSP::frameAverage& f) { f.frameSize(samples); });
}
YSE_C_API unsigned int yse_dsp_frame_average_get_frame_size(YseDspProcessor* p) {
  return query<Average>(p, 0u, [](DSP::frameAverage& f) { return f.frameSize(); });
}
YSE_C_API void yse_dsp_frame_average_clear(YseDspProcessor* p) {
  with<Average>(p, [](DSP::frameAverage& f) { f.clear(); });
}
YSE_C_API float yse_dsp_frame_average_get_value(YseDspProcessor* p, unsigned int bin) {
  return query<Average>(p, 0.f, [&](DSP::frameAverage& f) { return f.value(bin); });
}
YSE_C_API unsigned int yse_dsp_frame_average_process_frame(YseDspProcessor* p,
                                                           const YseDspStftFrame* frame,
                                                           const float* in, float* out) {
  return run_of_bins<Average>(p, frame, in, out);
}
YSE_C_API unsigned int yse_dsp_frame_average_process(YseDspProcessor* p, const float* in,
                                                     float* out, unsigned int length) {
  return plain<Average>(p, in, out, length);
}

YSE_C_API YseDspProcessor* yse_dsp_frame_smooth_create(unsigned int smoothness) {
  return make<Smooth>("yse_dsp_frame_smooth_create", smoothness);
}
YSE_C_API void yse_dsp_frame_smooth_set_smoothness(YseDspProcessor* p, unsigned int values) {
  with<Smooth>(p, [&](DSP::frameSmooth& f) { f.smoothness(values); });
}
YSE_C_API unsigned int yse_dsp_frame_smooth_get_smoothness(YseDspProcessor* p) {
  return query<Smooth>(p, 0u, [](DSP::frameSmooth& f) { return f.smoothness(); });
}
YSE_C_API void yse_dsp_frame_smooth_set_frame_size(YseDspProcessor* p, unsigned int samples) {
  with<Smooth>(p, [&](DSP::frameSmooth& f) { f.frameSize(samples); });
}
YSE_C_API unsigned int yse_dsp_frame_smooth_get_frame_size(YseDspProcessor* p) {
  return query<Smooth>(p, 0u, [](DSP::frameSmooth& f) { return f.frameSize(); });
}
YSE_C_API void yse_dsp_frame_smooth_clear(YseDspProcessor* p) {
  with<Smooth>(p, [](DSP::frameSmooth& f) { f.clear(); });
}
YSE_C_API unsigned int yse_dsp_frame_smooth_process_centred(YseDspProcessor* p,
                                                            const YseDspStftFrame* frame,
                                                            const float* in, float* out) {
  if (in == nullptr || out == nullptr) return 0;
  return on_frame<Smooth>(
      p, frame, [&](DSP::frameSmooth& f, const DSP::stftFrame& e) { f.centred(e, in, out); });
}
YSE_C_API unsigned int yse_dsp_frame_smooth_process_frame(YseDspProcessor* p,
                                                          const YseDspStftFrame* frame,
                                                          const float* in, float* out) {
  return run_of_bins<Smooth>(p, frame, in, out);
}
YSE_C_API unsigned int yse_dsp_frame_smooth_process(YseDspProcessor* p, const float* in, float* out,
                                                    unsigned int length) {
  return plain<Smooth>(p, in, out, length);
}

// ─── frameSource / frameSnapshot ────────────────────────────────────────

YSE_C_API YseDspProcessor* yse_dsp_frame_source_create(unsigned int capacity) {
  return make<Source>("yse_dsp_frame_source_create", capacity);
}
YSE_C_API unsigned int yse_dsp_frame_source_get_capacity(YseDspProcessor* p) {
  return query<Source>(p, 0u, [](DSP::frameSource& f) { return f.capacity(); });
}
YSE_C_API int yse_dsp_frame_source_set(YseDspProcessor* p, const float* values, unsigned int count,
                                       unsigned int offset) {
  return set_list<Source>(p, values, count,
                          [&](DSP::frameSource& f) { f.set(values, count, offset); });
}
YSE_C_API void yse_dsp_frame_source_clear(YseDspProcessor* p) {
  with<Source>(p, [](DSP::frameSource& f) { f.clear(); });
}
YSE_C_API unsigned int yse_dsp_frame_source_get_length(YseDspProcessor* p) {
  return query<Source>(p, 0u, [](DSP::frameSource& f) { return f.length(); });
}
YSE_C_API void yse_dsp_frame_source_set_fill(YseDspProcessor* p, float value) {
  with<Source>(p, [&](DSP::frameSource& f) { f.fill(value); });
}
YSE_C_API float yse_dsp_frame_source_get_fill(YseDspProcessor* p) {
  return query<Source>(p, 0.f, [](DSP::frameSource& f) { return f.fill(); });
}
YSE_C_API void yse_dsp_frame_source_set_mirror(YseDspProcessor* p, int on) {
  with<Source>(p, [&](DSP::frameSource& f) { f.mirror(on != 0); });
}
YSE_C_API int yse_dsp_frame_source_get_mirror(YseDspProcessor* p) {
  return query<Source>(p, 0, [](DSP::frameSource& f) { return f.mirror() ? 1 : 0; });
}
YSE_C_API float yse_dsp_frame_source_get_value(YseDspProcessor* p, unsigned int bin) {
  return query<Source>(p, 0.f, [&](DSP::frameSource& f) { return f.value(bin); });
}
YSE_C_API int yse_dsp_frame_source_copy(YseDspProcessor* p, YseDspProcessor* source) {
  DSP::frameSource* to = object<Source>(p);
  DSP::frameSource* from = object<Source>(source);
  if (to == nullptr || from == nullptr) return 0;
  if (to != from) to->copy(*from);
  return 1;
}
YSE_C_API unsigned int
yse_dsp_frame_source_process_frame(YseDspProcessor* p, const YseDspStftFrame* frame, float* out) {
  if (out == nullptr) return 0;
  return on_frame<Source>(p, frame,
                          [&](DSP::frameSource& f, const DSP::stftFrame& e) { f(e, out); });
}
YSE_C_API unsigned int yse_dsp_frame_source_process(YseDspProcessor* p, float* out,
                                                    unsigned int length) {
  return generate<Source>(p, out, length,
                          [](Source& h, unsigned n) -> DSP::buffer& { return h.object(n); });
}

YSE_C_API YseDspProcessor* yse_dsp_frame_snapshot_create(unsigned int capacity) {
  return make<Snapshot>("yse_dsp_frame_snapshot_create", capacity);
}
YSE_C_API unsigned int yse_dsp_frame_snapshot_get_capacity(YseDspProcessor* p) {
  return query<Snapshot>(p, 0u, [](DSP::frameSnapshot& f) { return f.capacity(); });
}
YSE_C_API unsigned int yse_dsp_frame_snapshot_process_frame(YseDspProcessor* p,
                                                            const YseDspStftFrame* frame,
                                                            const float* in) {
  if (in == nullptr) return 0;
  return on_frame<Snapshot>(p, frame,
                            [&](DSP::frameSnapshot& f, const DSP::stftFrame& e) { f(e, in); });
}
YSE_C_API unsigned int yse_dsp_frame_snapshot_process(YseDspProcessor* p, const float* in,
                                                      unsigned int length) {
  if (in == nullptr) return 0;
  return drive<Snapshot>(p, length, [&](Snapshot& h, unsigned o, unsigned n) {
    h.object(stage(h.scratch[0], in + o, n));
  });
}
YSE_C_API unsigned long long yse_dsp_frame_snapshot_get_frames(YseDspProcessor* p) {
  return query<Snapshot>(p, 0ull, [](DSP::frameSnapshot& f) { return f.frames(); });
}
YSE_C_API unsigned int yse_dsp_frame_snapshot_get_bins(YseDspProcessor* p) {
  return query<Snapshot>(p, 0u, [](DSP::frameSnapshot& f) { return f.bins(); });
}
YSE_C_API float yse_dsp_frame_snapshot_get_value(YseDspProcessor* p, unsigned int bin) {
  return query<Snapshot>(p, 0.f, [&](DSP::frameSnapshot& f) { return f.value(bin); });
}
YSE_C_API unsigned int yse_dsp_frame_snapshot_get_values(YseDspProcessor* p, float* out,
                                                         unsigned int capacity) {
  return query<Snapshot>(p, 0u, [&](DSP::frameSnapshot& f) {
    if (out != nullptr && capacity > 0) f.copy(out, capacity);
    return f.size();
  });
}
YSE_C_API void yse_dsp_frame_snapshot_clear(YseDspProcessor* p) {
  with<Snapshot>(p, [](DSP::frameSnapshot& f) { f.clear(); });
}

// ─── spectralPitchShift ─────────────────────────────────────────────────

YSE_C_API YseDspProcessor* yse_dsp_spectral_pitch_shift_create(float ratio, unsigned int capacity) {
  return make<PitchShift>("yse_dsp_spectral_pitch_shift_create", ratio, capacity);
}
YSE_C_API unsigned int yse_dsp_spectral_pitch_shift_get_capacity(YseDspProcessor* p) {
  return query<PitchShift>(p, 0u, [](DSP::spectralPitchShift& f) { return f.capacity(); });
}
YSE_C_API void yse_dsp_spectral_pitch_shift_set_ratio(YseDspProcessor* p, float ratio) {
  with<PitchShift>(p, [&](DSP::spectralPitchShift& f) { f.ratio(ratio); });
}
YSE_C_API float yse_dsp_spectral_pitch_shift_get_ratio(YseDspProcessor* p) {
  return query<PitchShift>(p, 0.f, [](DSP::spectralPitchShift& f) { return f.ratio(); });
}
YSE_C_API void yse_dsp_spectral_pitch_shift_set_frequency_shift(YseDspProcessor* p, float hz) {
  with<PitchShift>(p, [&](DSP::spectralPitchShift& f) { f.frequencyShift(hz); });
}
YSE_C_API float yse_dsp_spectral_pitch_shift_get_frequency_shift(YseDspProcessor* p) {
  return query<PitchShift>(p, 0.f, [](DSP::spectralPitchShift& f) { return f.frequencyShift(); });
}
YSE_C_API void yse_dsp_spectral_pitch_shift_set_clip(YseDspProcessor* p, int on) {
  with<PitchShift>(p, [&](DSP::spectralPitchShift& f) { f.clip(on != 0); });
}
YSE_C_API int yse_dsp_spectral_pitch_shift_get_clip(YseDspProcessor* p) {
  return query<PitchShift>(p, 0, [](DSP::spectralPitchShift& f) { return f.clip() ? 1 : 0; });
}
YSE_C_API void yse_dsp_spectral_pitch_shift_reset(YseDspProcessor* p) {
  with<PitchShift>(p, [](DSP::spectralPitchShift& f) { f.reset(); });
}
YSE_C_API unsigned int yse_dsp_spectral_pitch_shift_process_in_place(YseDspProcessor* p,
                                                                     YseDspStftFrame* frame) {
  return shift_in_place<PitchShift>(p, frame);
}
YSE_C_API unsigned int
yse_dsp_spectral_pitch_shift_process_frame(YseDspProcessor* p, const YseDspStftFrame* frame,
                                           const float* in_real, const float* in_imaginary,
                                           float* out_real, float* out_imaginary) {
  return shift_frame<PitchShift>(p, frame, in_real, in_imaginary, out_real, out_imaginary);
}

// ─── spectralFreqShift ──────────────────────────────────────────────────

YSE_C_API YseDspProcessor* yse_dsp_spectral_freq_shift_create(float hz, unsigned int capacity) {
  return make<FreqShift>("yse_dsp_spectral_freq_shift_create", hz, capacity);
}
YSE_C_API unsigned int yse_dsp_spectral_freq_shift_get_capacity(YseDspProcessor* p) {
  return query<FreqShift>(p, 0u, [](DSP::spectralFreqShift& f) { return f.capacity(); });
}
YSE_C_API void yse_dsp_spectral_freq_shift_set_frequency_shift(YseDspProcessor* p, float hz) {
  with<FreqShift>(p, [&](DSP::spectralFreqShift& f) { f.frequencyShift(hz); });
}
YSE_C_API float yse_dsp_spectral_freq_shift_get_frequency_shift(YseDspProcessor* p) {
  return query<FreqShift>(p, 0.f, [](DSP::spectralFreqShift& f) { return f.frequencyShift(); });
}
YSE_C_API void yse_dsp_spectral_freq_shift_set_clip(YseDspProcessor* p, int on) {
  with<FreqShift>(p, [&](DSP::spectralFreqShift& f) { f.clip(on != 0); });
}
YSE_C_API int yse_dsp_spectral_freq_shift_get_clip(YseDspProcessor* p) {
  return query<FreqShift>(p, 0, [](DSP::spectralFreqShift& f) { return f.clip() ? 1 : 0; });
}
YSE_C_API void yse_dsp_spectral_freq_shift_reset(YseDspProcessor* p) {
  with<FreqShift>(p, [](DSP::spectralFreqShift& f) { f.reset(); });
}
YSE_C_API double yse_dsp_spectral_freq_shift_get_angle(YseDspProcessor* p) {
  return query<FreqShift>(p, 0.0, [](DSP::spectralFreqShift& f) { return f.angle(); });
}
YSE_C_API unsigned int yse_dsp_spectral_freq_shift_process_in_place(YseDspProcessor* p,
                                                                    YseDspStftFrame* frame) {
  return shift_in_place<FreqShift>(p, frame);
}
YSE_C_API unsigned int
yse_dsp_spectral_freq_shift_process_frame(YseDspProcessor* p, const YseDspStftFrame* frame,
                                          const float* in_real, const float* in_imaginary,
                                          float* out_real, float* out_imaginary) {
  return shift_frame<FreqShift>(p, frame, in_real, in_imaginary, out_real, out_imaginary);
}

} // extern "C"
