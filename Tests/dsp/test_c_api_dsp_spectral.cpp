// C-API tests for the spectral processing classes of the MSP port (issue
// #1305): yse_c/yse_dsp_spectral.h (streamingFft, streamingInverseFft,
// stftWindow, stftAnalysis, stftSynthesis, stft, frameClock, vectral,
// frameDelta, frameAccumulate, frameAverage, frameSmooth, frameSource,
// frameSnapshot, spectralPitchShift, spectralFreqShift), on the shared
// YseDspProcessor handle of #1173.
//
// The DSP itself is covered by each class's own suite (test_streaming_fft,
// test_stft, test_vectral, ...). What these cases pin is the bridge:
//
//   * Ownership — every constructor pairs with yse_dsp_processor_destroy, and
//     destroy frees the size that was allocated.
//   * The class check — a handle of another class is treated like NULL; the
//     streaming-transform calls take either transform and nothing else.
//   * NULL handles, frames and arrays — 0 / no-op, and nothing is written.
//   * Round-trips — every setter / getter pair, the handle-free fit and window
//     calls, and enum setters and constructors given a value out of range.
//   * Parity — every process and frame entry point produces exactly what the
//     engine class produces when driven directly (blocks of 128 for a length
//     that is not a multiple of 128; the same runs of bins for a frame call),
//     the frame callback included: it sees the engine's frame, field by
//     field, and the bins it changes are the ones synthesised.
//   * Mutation — a callback, a ratio, a shift or a setting that changes the
//     result changes it.
//   * Real-time safety — every call but a constructor allocates nothing.
//
// No engine session is needed: the classes are plain objects; only the
// shifters read the global SAMPLERATE, which every case pins to 48 kHz.

#include <doctest/doctest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <string>
#include <vector>

#include "support/alloc_probe.hpp"
#include "support/audio_helpers.hpp"

#include "yse_c/yse_common.h"
#include "yse_c/yse_dsp_filters.h"
#include "yse_c/yse_dsp_processor.h"
#include "yse_c/yse_dsp_spectral.h"

#include "dsp/buffer.hpp"
#include "dsp/spectral/frameAverage.hpp"
#include "dsp/spectral/frameClock.hpp"
#include "dsp/spectral/frameDelta.hpp"
#include "dsp/spectral/frameList.hpp"
#include "dsp/spectral/spectralFreqShift.hpp"
#include "dsp/spectral/spectralPitchShift.hpp"
#include "dsp/spectral/stft.hpp"
#include "dsp/spectral/streamingFft.hpp"
#include "dsp/spectral/vectral.hpp"
#include "headers/constants.hpp"

namespace {
  namespace DSP = YSE::DSP;
  constexpr unsigned BLOCK = YSE::STANDARD_BUFFERSIZE;
  // Not a multiple of the block size: the last block is short.
  constexpr unsigned LENGTH = 9 * BLOCK + 37;
  const float NaN = std::numeric_limits<float>::quiet_NaN();

  // A deterministic, broadband test signal.
  std::vector<float> Signal(unsigned length, unsigned seed = 12345u) {
    std::vector<float> v(length);
    unsigned state = seed;
    for (unsigned i = 0; i < length; ++i) {
      state = state * 1103515245u + 12345u;
      const float noise = static_cast<float>((state >> 9) & 0xFFFF) / 32768.f - 1.f;
      v[i] = 0.5f * std::sin(0.07f * static_cast<float>(i)) + 0.3f * noise;
    }
    return v;
  }

  // An index signal that counts 0 .. period - 1 over and over.
  std::vector<float> Counter(unsigned length, unsigned period, unsigned shift = 0) {
    std::vector<float> v(length);
    for (unsigned i = 0; i < length; ++i)
      v[i] = static_cast<float>((i + shift) % period);
    return v;
  }

  template <typename F> void Blocks(unsigned length, F&& body) {
    for (unsigned offset = 0; offset < length; offset += BLOCK)
      body(offset, std::min(BLOCK, length - offset));
  }

  DSP::buffer& Stage(DSP::buffer& b, const std::vector<float>& src, unsigned offset, unsigned n) {
    b.resize(n);
    std::memcpy(b.getPtr(), src.data() + offset, sizeof(float) * n);
    return b;
  }

  void Put(DSP::buffer& b, std::vector<float>& dst, unsigned offset, unsigned n) {
    REQUIRE(b.getLength() == n);
    std::memcpy(dst.data() + offset, b.getPtr(), sizeof(float) * n);
  }

  bool Same(float a, float b) {
    std::uint32_t x = 0, y = 0;
    std::memcpy(&x, &a, sizeof x);
    std::memcpy(&y, &b, sizeof y);
    return x == y;
  }

  void CheckSame(const std::vector<float>& a, const std::vector<float>& b) {
    REQUIRE(a.size() == b.size());
    for (std::size_t i = 0; i < a.size(); ++i) {
      if (!Same(a[i], b[i])) {
        INFO("value " << i << ": " << a[i] << " vs " << b[i]);
        CHECK(Same(a[i], b[i]));
        return;
      }
    }
  }

  bool AllEqual(const std::vector<float>& v, float value) {
    return std::all_of(v.begin(), v.end(), [&](float x) { return Same(x, value); });
  }

  bool Differ(const std::vector<float>& a, const std::vector<float>& b) {
    for (std::size_t i = 0; i < a.size(); ++i)
      if (!Same(a[i], b[i])) return true;
    return false;
  }

  // The engine frame a C frame describes, as the bridge builds it.
  DSP::stftFrame Engine(const YseDspStftFrame& f) {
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

  YseDspStftFrame Frame(unsigned first, unsigned count, unsigned bins, unsigned size, unsigned hop,
                        unsigned long long index, int full = 0) {
    YseDspStftFrame f{};
    f.first_bin = first;
    f.count = count;
    f.bins = bins;
    f.size = size;
    f.hop = hop;
    f.full_spectrum = full;
    f.index = index;
    return f;
  }

  using Ctor = std::function<YseDspProcessor*()>;
  struct Named {
    const char* name;
    Ctor make;
  };

  std::vector<Named> AllCtors() {
    return {
        {"streaming_fft", [] { return yse_dsp_streaming_fft_create(64, 0, 0); }},
        {"streaming_inverse_fft", [] { return yse_dsp_streaming_inverse_fft_create(64, 0, 0); }},
        {"stft_analysis", [] { return yse_dsp_stft_analysis_create(64, 0, YSE_DSP_STFT_HANNING); }},
        {"stft_synthesis",
         [] {
           return yse_dsp_stft_synthesis_create(64, 4, 0, YSE_DSP_STFT_HANNING,
                                                YSE_DSP_STFT_HANNING);
         }},
        {"stft", [] { return yse_dsp_stft_create(64, 4, 0, 0); }},
        {"frame_clock", [] { return yse_dsp_frame_clock_create(64, 32, 0); }},
        {"vectral", [] { return yse_dsp_vectral_create(64); }},
        {"frame_delta", [] { return yse_dsp_frame_delta_create(256); }},
        {"frame_accumulate", [] { return yse_dsp_frame_accumulate_create(256, 0); }},
        {"frame_average", [] { return yse_dsp_frame_average_create(4, 256); }},
        {"frame_smooth", [] { return yse_dsp_frame_smooth_create(3); }},
        {"frame_source", [] { return yse_dsp_frame_source_create(256); }},
        {"frame_snapshot", [] { return yse_dsp_frame_snapshot_create(256); }},
        {"spectral_pitch_shift", [] { return yse_dsp_spectral_pitch_shift_create(1.f, 256); }},
        {"spectral_freq_shift", [] { return yse_dsp_spectral_freq_shift_create(0.f, 256); }},
    };
  }

  // What a frame callback saw, and what it does: scales bins `from` and up.
  struct Recorder {
    std::vector<YseDspStftFrame> seen;
    unsigned from = 0;
    float scale = 1.f;
  };
  void YSE_C_CALLBACK Record(YseDspStftFrame* frame, void* user) {
    auto* r = static_cast<Recorder*>(user);
    r->seen.push_back(*frame);
    for (unsigned k = r->from; k < frame->count; ++k) {
      frame->real[k] *= r->scale;
      frame->imaginary[k] *= r->scale;
    }
  }
  // The same as an engine callback.
  struct EngineRecorder {
    std::vector<DSP::stftFrame> seen;
    unsigned from = 0;
    float scale = 1.f;
    void operator()(DSP::stftFrame& frame) {
      seen.push_back(frame);
      for (unsigned k = from; k < frame.count; ++k) {
        frame.real[k] *= scale;
        frame.imaginary[k] *= scale;
      }
    }
  };
  // A callback that shifts every frame through a spectral shifter in place.
  void YSE_C_CALLBACK Shift(YseDspStftFrame* frame, void* user) {
    auto* shifter = static_cast<YseDspProcessor*>(user);
    if (yse_dsp_spectral_pitch_shift_process_in_place(shifter, frame) == 0)
      yse_dsp_spectral_freq_shift_process_in_place(shifter, frame);
  }

  // A sequence of whole half-spectrum frames from an stft of `size` with an
  // overlap of 4: the frames the shifters and the frame classes are fed.
  struct Frames {
    unsigned size, hop, bins;
    std::vector<std::vector<float>> re, im;
  };
  Frames Analyse(const std::vector<float>& in, unsigned size) {
    DSP::stft fx(size, 4);
    Frames f{fx.size(), fx.hop(), fx.bins(), {}, {}};
    auto grab = [&](DSP::stftFrame& fr) {
      f.re.emplace_back(fr.real, fr.real + fr.count);
      f.im.emplace_back(fr.imaginary, fr.imaginary + fr.count);
    };
    DSP::buffer b(BLOCK);
    Blocks(static_cast<unsigned>(in.size()),
           [&](unsigned o, unsigned n) { fx(Stage(b, in, o, n), grab); });
    return f;
  }
} // namespace

TEST_SUITE("dsp") {

  TEST_CASE("c api spectral: every constructor pairs with destroy and frees what it allocated") {
    TestHelpers::ScopedSampleRate rate(48000);
    for (const Named& c : AllCtors()) {
      INFO("constructor: " << std::string(c.name));
      TestHelpers::AllocWatch watch;
      YseDspProcessor* p = c.make();
      REQUIRE(p != nullptr);
      const std::size_t allocated = watch.newSize();
      yse_dsp_processor_destroy(p);
      if (allocated == 0) {
        MESSAGE("alloc probe watch inactive (sanitizer owns new/delete): size check skipped");
        continue;
      }
      if (watch.sawSizedDelete()) CHECK(watch.deleteSize() == allocated);
    }
  }

  TEST_CASE("c api spectral: a handle of another class is refused like NULL") {
    TestHelpers::ScopedSampleRate rate(48000);
    std::vector<YseDspProcessor*> all;
    for (const Named& c : AllCtors())
      all.push_back(c.make());
    YseDspProcessor* lp = yse_dsp_lores_create();
    REQUIRE(lp != nullptr);
    YseDspProcessor* fft = all[0];
    YseDspProcessor* ifft = all[1];
    YseDspProcessor* an = all[2];
    YseDspProcessor* syn = all[3];
    YseDspProcessor* fx = all[4];
    YseDspProcessor* clk = all[5];
    YseDspProcessor* vec = all[6];
    YseDspProcessor* src = all[11];
    YseDspProcessor* snap = all[12];
    YseDspProcessor* ps = all[13];
    YseDspProcessor* fs = all[14];

    const std::vector<float> in = Signal(LENGTH);
    std::vector<float> out(LENGTH, 7.f), extra(LENGTH, 7.f);
    std::vector<float> re(256, 1.f), im(256, 1.f);
    YseDspStftFrame frame = Frame(0, 33, 33, 64, 16, 0);
    frame.real = re.data();
    frame.imaginary = im.data();

    // The transform calls take either transform, and nothing else.
    CHECK(yse_dsp_streaming_fft_get_size(fft) == 64);
    CHECK(yse_dsp_streaming_fft_get_size(ifft) == 64);
    for (YseDspProcessor* wrong : {an, fx, lp}) {
      yse_dsp_streaming_fft_set_offset(wrong, 3);
      yse_dsp_streaming_fft_reset(wrong);
      CHECK(yse_dsp_streaming_fft_get_size(wrong) == 0);
      CHECK(yse_dsp_streaming_fft_get_latency(wrong) == 0);
      CHECK(yse_dsp_streaming_fft_process(wrong, in.data(), nullptr, out.data(), extra.data(),
                                          nullptr, LENGTH) == 0);
    }
    for (YseDspProcessor* wrong : {syn, lp}) {
      yse_dsp_stft_analysis_set_window(wrong, YSE_DSP_STFT_SQUARE);
      yse_dsp_stft_analysis_analyse(wrong);
      CHECK(yse_dsp_stft_analysis_get_bins(wrong) == 0);
      CHECK(yse_dsp_stft_analysis_write(wrong, in.data(), 10) == 0);
      CHECK(yse_dsp_stft_analysis_get_spectrum(wrong, out.data(), extra.data(), 10) == 0);
      CHECK(yse_dsp_stft_process(wrong, in.data(), out.data(), LENGTH, nullptr, nullptr) == 0);
      CHECK(yse_dsp_stft_get_frames(wrong) == 0ull);
    }
    for (YseDspProcessor* wrong : {an, fx}) {
      yse_dsp_stft_synthesis_synthesise(wrong);
      yse_dsp_stft_synthesis_clear(wrong);
      CHECK(yse_dsp_stft_synthesis_get_hop(wrong) == 0);
      CHECK(yse_dsp_stft_synthesis_set_bins(wrong, 0, re.data(), im.data(), 10) == 0);
      CHECK(yse_dsp_stft_synthesis_add_bins(wrong, 0, re.data(), im.data(), 10) == 0);
      CHECK(yse_dsp_stft_synthesis_read(wrong, out.data(), 10) == 0);
      CHECK(yse_dsp_stft_synthesis_get_gain(wrong, 0) == 0.f);
    }
    for (YseDspProcessor* wrong : {vec, lp}) {
      yse_dsp_frame_clock_reset(wrong);
      CHECK(yse_dsp_frame_clock_until_frame(wrong) == 0);
      CHECK(yse_dsp_frame_clock_advance(wrong, 1) == 0);
    }
    for (YseDspProcessor* wrong : {clk, lp}) {
      yse_dsp_vectral_set_slide(wrong, 3.f, 3.f);
      CHECK(yse_dsp_vectral_get_capacity(wrong) == 0);
      CHECK(yse_dsp_vectral_process(wrong, in.data(), in.data(), in.data(), out.data(), LENGTH) ==
            0);
      CHECK(yse_dsp_vectral_process_sample(wrong, 0.f, 0.f, 1.f) == 0.f);
    }
    for (YseDspProcessor* wrong : {snap, ps, lp}) {
      CHECK(yse_dsp_frame_delta_process_frame(wrong, &frame, in.data(), out.data()) == 0);
      CHECK(yse_dsp_frame_delta_process(wrong, in.data(), out.data(), LENGTH) == 0);
      CHECK(yse_dsp_frame_accumulate_process_frame(wrong, &frame, in.data(), out.data()) == 0);
      CHECK(yse_dsp_frame_accumulate_process(wrong, in.data(), out.data(), LENGTH) == 0);
      CHECK(yse_dsp_frame_average_process_frame(wrong, &frame, in.data(), out.data()) == 0);
      CHECK(yse_dsp_frame_average_process(wrong, in.data(), out.data(), LENGTH) == 0);
      CHECK(yse_dsp_frame_smooth_process_frame(wrong, &frame, in.data(), out.data()) == 0);
      CHECK(yse_dsp_frame_smooth_process_centred(wrong, &frame, in.data(), out.data()) == 0);
      CHECK(yse_dsp_frame_smooth_process(wrong, in.data(), out.data(), LENGTH) == 0);
      CHECK(yse_dsp_frame_source_process_frame(wrong, &frame, out.data()) == 0);
      CHECK(yse_dsp_frame_source_process(wrong, out.data(), LENGTH) == 0);
      CHECK(yse_dsp_frame_source_set(wrong, in.data(), 4, 0) == 0);
      CHECK(yse_dsp_frame_source_copy(wrong, src) == 0);
      CHECK(yse_dsp_frame_source_copy(src, wrong) == 0);
    }
    for (YseDspProcessor* wrong : {src, ps, lp}) {
      CHECK(yse_dsp_frame_snapshot_process_frame(wrong, &frame, in.data()) == 0);
      CHECK(yse_dsp_frame_snapshot_process(wrong, in.data(), LENGTH) == 0);
      CHECK(yse_dsp_frame_snapshot_get_values(wrong, out.data(), 4) == 0);
    }
    for (YseDspProcessor* wrong : {fs, lp}) {
      yse_dsp_spectral_pitch_shift_set_ratio(wrong, 2.f);
      CHECK(yse_dsp_spectral_pitch_shift_get_ratio(wrong) == 0.f);
      CHECK(yse_dsp_spectral_pitch_shift_process_in_place(wrong, &frame) == 0);
      CHECK(yse_dsp_spectral_pitch_shift_process_frame(wrong, &frame, re.data(), im.data(),
                                                       out.data(), extra.data()) == 0);
    }
    for (YseDspProcessor* wrong : {ps, lp}) {
      yse_dsp_spectral_freq_shift_set_frequency_shift(wrong, 100.f);
      CHECK(yse_dsp_spectral_freq_shift_get_angle(wrong) == 0.0);
      CHECK(yse_dsp_spectral_freq_shift_process_in_place(wrong, &frame) == 0);
      CHECK(yse_dsp_spectral_freq_shift_process_frame(wrong, &frame, re.data(), im.data(),
                                                      out.data(), extra.data()) == 0);
    }
    CHECK(AllEqual(out, 7.f));
    CHECK(AllEqual(extra, 7.f));
    CHECK(AllEqual(re, 1.f));
    CHECK(AllEqual(im, 1.f));
    CHECK(yse_dsp_spectral_pitch_shift_get_ratio(ps) == 1.f);
    CHECK(yse_dsp_spectral_freq_shift_get_frequency_shift(fs) == 0.f);

    for (YseDspProcessor* p : all)
      yse_dsp_processor_destroy(p);
    yse_dsp_processor_destroy(lp);
  }

  TEST_CASE("c api spectral: NULL handles, frames and arrays are no-ops that write nothing") {
    TestHelpers::ScopedSampleRate rate(48000);
    const std::vector<float> in = Signal(LENGTH);
    std::vector<float> out(LENGTH, 7.f);
    std::vector<float> re(256, 1.f), im(256, 1.f);
    YseDspStftFrame frame = Frame(0, 33, 33, 64, 16, 0);

    yse_dsp_processor_destroy(nullptr);
    CHECK(yse_dsp_streaming_fft_process(nullptr, in.data(), nullptr, out.data(), nullptr, nullptr,
                                        LENGTH) == 0);
    CHECK(yse_dsp_stft_process(nullptr, in.data(), out.data(), LENGTH, nullptr, nullptr) == 0);
    CHECK(yse_dsp_frame_delta_process_frame(nullptr, &frame, in.data(), out.data()) == 0);
    CHECK(yse_dsp_frame_snapshot_get_frames(nullptr) == 0ull);
    CHECK(yse_dsp_spectral_freq_shift_get_angle(nullptr) == 0.0);
    CHECK(yse_dsp_stft_analysis_get_window(nullptr) == YSE_DSP_STFT_SQUARE);
    CHECK(yse_dsp_vectral_get_mode(nullptr) == YSE_DSP_VECTRAL_RAMPSMOOTH);
    yse_dsp_stft_window_fill(YSE_DSP_STFT_HANNING, nullptr, 64);

    YseDspProcessor* fft = yse_dsp_streaming_fft_create(64, 0, 0);
    YseDspProcessor* an = yse_dsp_stft_analysis_create(64, 0, YSE_DSP_STFT_HANNING);
    YseDspProcessor* syn =
        yse_dsp_stft_synthesis_create(64, 4, 0, YSE_DSP_STFT_HANNING, YSE_DSP_STFT_HANNING);
    YseDspProcessor* fx = yse_dsp_stft_create(64, 4, 0, 0);
    YseDspProcessor* vec = yse_dsp_vectral_create(64);
    YseDspProcessor* fd = yse_dsp_frame_delta_create(64);
    YseDspProcessor* sm = yse_dsp_frame_smooth_create(3);
    YseDspProcessor* src = yse_dsp_frame_source_create(64);
    YseDspProcessor* snap = yse_dsp_frame_snapshot_create(64);
    YseDspProcessor* ps = yse_dsp_spectral_pitch_shift_create(2.f, 64);

    CHECK(yse_dsp_streaming_fft_process(fft, nullptr, nullptr, out.data(), nullptr, nullptr,
                                        LENGTH) == 0);
    CHECK(yse_dsp_streaming_fft_process(fft, in.data(), nullptr, nullptr, nullptr, nullptr,
                                        LENGTH) == 0);
    CHECK(yse_dsp_stft_analysis_write(an, nullptr, 4) == 0);
    CHECK(yse_dsp_stft_synthesis_set_bins(syn, 0, nullptr, im.data(), 4) == 0);
    CHECK(yse_dsp_stft_synthesis_add_bins(syn, 0, re.data(), nullptr, 4) == 0);
    CHECK(yse_dsp_stft_synthesis_set_bins(syn, 40, re.data(), im.data(), 4) == 0); // past bins
    CHECK(yse_dsp_stft_synthesis_read(syn, nullptr, 4) == 0);
    CHECK(yse_dsp_stft_process(fx, nullptr, out.data(), LENGTH, nullptr, nullptr) == 0);
    CHECK(yse_dsp_stft_process(fx, in.data(), nullptr, LENGTH, nullptr, nullptr) == 0);
    CHECK(yse_dsp_vectral_process(vec, in.data(), nullptr, in.data(), out.data(), LENGTH) == 0);
    CHECK(yse_dsp_frame_delta_process_frame(fd, nullptr, in.data(), out.data()) == 0);
    CHECK(yse_dsp_frame_delta_process_frame(fd, &frame, nullptr, out.data()) == 0);
    CHECK(yse_dsp_frame_delta_process_frame(fd, &frame, in.data(), nullptr) == 0);
    CHECK(yse_dsp_frame_delta_process(fd, in.data(), nullptr, LENGTH) == 0);
    CHECK(yse_dsp_frame_smooth_process_centred(sm, &frame, nullptr, out.data()) == 0);
    CHECK(yse_dsp_frame_source_set(src, nullptr, 3, 0) == 0);
    CHECK(yse_dsp_frame_source_set(src, nullptr, 0, 0) == 1); // nothing to read
    CHECK(yse_dsp_frame_source_process_frame(src, &frame, nullptr) == 0);
    CHECK(yse_dsp_frame_source_process(src, nullptr, LENGTH) == 0);
    CHECK(yse_dsp_frame_snapshot_process_frame(snap, &frame, nullptr) == 0);
    CHECK(yse_dsp_frame_snapshot_process(snap, nullptr, LENGTH) == 0);
    // In place needs the frame's own arrays; a frame call needs its outputs.
    CHECK(yse_dsp_spectral_pitch_shift_process_in_place(ps, &frame) == 0);
    CHECK(yse_dsp_spectral_pitch_shift_process_in_place(ps, nullptr) == 0);
    CHECK(yse_dsp_spectral_pitch_shift_process_frame(ps, &frame, re.data(), im.data(), nullptr,
                                                     im.data()) == 0);
    CHECK(AllEqual(out, 7.f));
    CHECK(AllEqual(re, 1.f));
    CHECK(AllEqual(im, 1.f));

    for (YseDspProcessor* p : {fft, an, syn, fx, vec, fd, sm, src, snap, ps})
      yse_dsp_processor_destroy(p);
  }

  TEST_CASE("c api spectral: setters and getters round-trip") {
    TestHelpers::ScopedSampleRate rate(48000);

    SUBCASE("the handle-free fit and window calls are the engine's") {
      for (unsigned s : {0u, 1u, 16u, 17u, 100u, 512u, 70000u, 1u << 20}) {
        CHECK(yse_dsp_streaming_fft_fit_size(s) == DSP::streamingTransform::fitSize(s));
        CHECK(yse_dsp_stft_fit_size(s) == DSP::stft::fitSize(s));
        for (unsigned v : {0u, 1u, 3u, 64u, 1000u, 1u << 26}) {
          CHECK(yse_dsp_streaming_fft_fit_interval(v, s) ==
                DSP::streamingTransform::fitInterval(v, s));
          CHECK(yse_dsp_stft_fit_overlap(v, s) == DSP::stft::fitOverlap(v, s));
        }
      }
      std::vector<float> w(100), e(100);
      for (int t = 0; t <= YSE_DSP_STFT_BLACKMAN; ++t) {
        const auto type = static_cast<YseDspStftWindow>(t);
        const auto engine = static_cast<DSP::stftWindow::TYPE>(t);
        yse_dsp_stft_window_fill(type, w.data(), 100);
        DSP::stftWindow::fill(engine, e.data(), 100);
        CheckSame(w, e);
        CHECK(
            Same(yse_dsp_stft_window_value(type, 37, 64), DSP::stftWindow::value(engine, 37, 64)));
      }
      // An unknown type is the square window.
      CHECK(yse_dsp_stft_window_value(static_cast<YseDspStftWindow>(9), 10, 64) == 1.f);
      CHECK(yse_dsp_stft_window_value(YSE_DSP_STFT_HANNING, 10, 0) == 1.f);
    }

    SUBCASE("streamingFft") {
      YseDspProcessor* p = yse_dsp_streaming_inverse_fft_create(100, 300, 700);
      CHECK(yse_dsp_streaming_fft_get_size(p) == 128);
      CHECK(yse_dsp_streaming_fft_get_interval(p) == 512);
      CHECK(yse_dsp_streaming_fft_get_offset(p) == 700 % 512);
      CHECK(yse_dsp_streaming_fft_get_latency(p) == 128);
      yse_dsp_streaming_fft_set_offset(p, 1030);
      CHECK(yse_dsp_streaming_fft_get_offset(p) == 1030 % 512);
      yse_dsp_processor_destroy(p);
    }

    SUBCASE("stftAnalysis and stftSynthesis") {
      YseDspProcessor* a = yse_dsp_stft_analysis_create(100, 1, static_cast<YseDspStftWindow>(42));
      CHECK(yse_dsp_stft_analysis_get_size(a) == 128);
      CHECK(yse_dsp_stft_analysis_get_bins(a) == 128);
      CHECK(yse_dsp_stft_analysis_is_full_spectrum(a) == 1);
      CHECK(yse_dsp_stft_analysis_get_window(a) == YSE_DSP_STFT_HANNING); // the default
      yse_dsp_stft_analysis_set_window(a, YSE_DSP_STFT_BLACKMAN);
      CHECK(yse_dsp_stft_analysis_get_window(a) == YSE_DSP_STFT_BLACKMAN);
      yse_dsp_stft_analysis_set_window(a, static_cast<YseDspStftWindow>(-1)); // ignored
      CHECK(yse_dsp_stft_analysis_get_window(a) == YSE_DSP_STFT_BLACKMAN);
      CHECK(yse_dsp_stft_analysis_get_spectrum(a, nullptr, nullptr, 0) == 128);
      yse_dsp_processor_destroy(a);

      YseDspProcessor* s =
          yse_dsp_stft_synthesis_create(64, 3, 0, YSE_DSP_STFT_HAMMING, YSE_DSP_STFT_TRIANGLE);
      DSP::stftSynthesis e(64, 3, false, DSP::stftWindow::HAMMING, DSP::stftWindow::TRIANGLE);
      CHECK(yse_dsp_stft_synthesis_get_size(s) == 64);
      CHECK(yse_dsp_stft_synthesis_get_overlap(s) == 4);
      CHECK(yse_dsp_stft_synthesis_get_hop(s) == 16);
      CHECK(yse_dsp_stft_synthesis_get_bins(s) == 33);
      CHECK(yse_dsp_stft_synthesis_is_full_spectrum(s) == 0);
      CHECK(yse_dsp_stft_synthesis_get_window(s) == YSE_DSP_STFT_HAMMING);
      CHECK(yse_dsp_stft_synthesis_get_analysis_window(s) == YSE_DSP_STFT_TRIANGLE);
      for (unsigned k = 0; k < 20; ++k)
        CHECK(Same(yse_dsp_stft_synthesis_get_gain(s, k), e.gain(k)));
      yse_dsp_stft_synthesis_set_window(s, YSE_DSP_STFT_SQUARE, YSE_DSP_STFT_BLACKMAN);
      CHECK(yse_dsp_stft_synthesis_get_window(s) == YSE_DSP_STFT_SQUARE);
      CHECK(yse_dsp_stft_synthesis_get_analysis_window(s) == YSE_DSP_STFT_BLACKMAN);
      yse_dsp_stft_synthesis_set_window(s, YSE_DSP_STFT_HANNING, static_cast<YseDspStftWindow>(5));
      CHECK(yse_dsp_stft_synthesis_get_window(s) == YSE_DSP_STFT_SQUARE); // both or neither
      yse_dsp_processor_destroy(s);
    }

    SUBCASE("stft") {
      YseDspProcessor* p = yse_dsp_stft_create(256, 8, 1, 40);
      DSP::stft e(256, 8, true, 40);
      CHECK(yse_dsp_stft_get_size(p) == e.size());
      CHECK(yse_dsp_stft_get_hop(p) == e.hop());
      CHECK(yse_dsp_stft_get_overlap(p) == e.overlap());
      CHECK(yse_dsp_stft_get_offset(p) == e.offset());
      CHECK(yse_dsp_stft_get_bins(p) == e.bins());
      CHECK(yse_dsp_stft_is_full_spectrum(p) == 1);
      CHECK(yse_dsp_stft_get_latency(p) == 256);
      CHECK(yse_dsp_stft_get_frames(p) == 0ull);
      CHECK(yse_dsp_stft_get_analysis_window(p) == YSE_DSP_STFT_HANNING);
      yse_dsp_stft_set_window(p, YSE_DSP_STFT_HAMMING, YSE_DSP_STFT_TRIANGLE);
      CHECK(yse_dsp_stft_get_analysis_window(p) == YSE_DSP_STFT_HAMMING);
      CHECK(yse_dsp_stft_get_synthesis_window(p) == YSE_DSP_STFT_TRIANGLE);
      yse_dsp_stft_set_window(p, static_cast<YseDspStftWindow>(8), YSE_DSP_STFT_SQUARE);
      CHECK(yse_dsp_stft_get_synthesis_window(p) == YSE_DSP_STFT_TRIANGLE);
      yse_dsp_stft_set_offset(p, 77);
      CHECK(yse_dsp_stft_get_offset(p) == 77 % e.hop());
      yse_dsp_processor_destroy(p);
    }

    SUBCASE("frameClock") {
      YseDspProcessor* p = yse_dsp_frame_clock_create(0, 0, 5);
      CHECK(yse_dsp_frame_clock_get_size(p) == 1);
      CHECK(yse_dsp_frame_clock_get_interval(p) == 1);
      yse_dsp_processor_destroy(p);
      p = yse_dsp_frame_clock_create(64, 16, 20);
      DSP::frameClock e(64, 16, 20);
      CHECK(yse_dsp_frame_clock_get_offset(p) == 4);
      unsigned state = 7u;
      for (int i = 0; i < 200; ++i) {
        state = state * 1103515245u + 12345u;
        const unsigned until = yse_dsp_frame_clock_until_frame(p);
        REQUIRE(until == e.untilFrame());
        const unsigned run = 1 + (state >> 8) % until;
        CHECK(yse_dsp_frame_clock_advance(p, run) == (e.advance(run) ? 1 : 0));
        CHECK(yse_dsp_frame_clock_get_position(p) == e.position());
        if (i == 100) {
          yse_dsp_frame_clock_set_offset(p, 9);
          e.offset(9);
          CHECK(yse_dsp_frame_clock_get_offset(p) == 9);
        }
      }
      yse_dsp_frame_clock_reset(p);
      e.reset();
      CHECK(yse_dsp_frame_clock_get_position(p) == e.position());
      yse_dsp_processor_destroy(p);
    }

    SUBCASE("vectral") {
      YseDspProcessor* p = yse_dsp_vectral_create(1u << 20);
      CHECK(yse_dsp_vectral_get_capacity(p) == YSE_DSP_VECTRAL_MAXIMUM_SIZE);
      yse_dsp_processor_destroy(p);
      p = yse_dsp_vectral_create(64);
      CHECK(yse_dsp_vectral_get_size(p) == 64);
      yse_dsp_vectral_set_size(p, 100);
      CHECK(yse_dsp_vectral_get_size(p) == 64);
      yse_dsp_vectral_set_size(p, 10);
      CHECK(yse_dsp_vectral_get_size(p) == 10);
      CHECK(yse_dsp_vectral_get_mode(p) == YSE_DSP_VECTRAL_RAMPSMOOTH);
      yse_dsp_vectral_set_slide(p, 4.f, 2.f);
      CHECK(yse_dsp_vectral_get_mode(p) == YSE_DSP_VECTRAL_SLIDE);
      CHECK(yse_dsp_vectral_get_slide_up(p) == 4.f);
      CHECK(yse_dsp_vectral_get_slide_down(p) == 2.f);
      yse_dsp_vectral_set_deltaclip(p, -0.1f, 0.2f);
      CHECK(yse_dsp_vectral_get_mode(p) == YSE_DSP_VECTRAL_DELTACLIP);
      CHECK(yse_dsp_vectral_get_clip_lowest(p) == -0.1f);
      CHECK(yse_dsp_vectral_get_clip_highest(p) == 0.2f);
      yse_dsp_vectral_set_rampsmooth(p, 3.f, NaN);
      CHECK(yse_dsp_vectral_get_mode(p) == YSE_DSP_VECTRAL_RAMPSMOOTH);
      CHECK(yse_dsp_vectral_get_ramp_up(p) == 3.f);
      CHECK(yse_dsp_vectral_get_ramp_down(p) == 1.f); // NaN ignored
      CHECK(yse_dsp_vectral_process_sample(p, 2.f, 2.f, 0.9f) == doctest::Approx(0.3f));
      CHECK(yse_dsp_vectral_get_value(p, 2) == doctest::Approx(0.3f));
      CHECK(yse_dsp_vectral_get_value(p, 50) == 0.f);
      yse_dsp_vectral_clear(p);
      CHECK(yse_dsp_vectral_get_value(p, 2) == 0.f);
      yse_dsp_processor_destroy(p);
    }

    SUBCASE("the frame classes") {
      YseDspProcessor* d = yse_dsp_frame_delta_create(0);
      CHECK(yse_dsp_frame_delta_get_capacity(d) == 1);
      yse_dsp_processor_destroy(d);
      d = yse_dsp_frame_delta_create(1u << 20);
      CHECK(yse_dsp_frame_delta_get_capacity(d) == YSE_DSP_FRAME_MAXIMUM_CAPACITY);
      CHECK(yse_dsp_frame_delta_get_previous(d, 1u << 20) == 0.f);
      yse_dsp_processor_destroy(d);

      YseDspProcessor* acc = yse_dsp_frame_accumulate_create(32, 1);
      CHECK(yse_dsp_frame_accumulate_get_capacity(acc) == 32);
      CHECK(yse_dsp_frame_accumulate_get_wrap(acc) == 1);
      yse_dsp_frame_accumulate_set_wrap(acc, 0);
      CHECK(yse_dsp_frame_accumulate_get_wrap(acc) == 0);
      yse_dsp_processor_destroy(acc);

      YseDspProcessor* av = yse_dsp_frame_average_create(1000, 32);
      CHECK(yse_dsp_frame_average_get_max_frames(av) == YSE_DSP_FRAME_AVERAGE_MAXIMUM_FRAMES);
      CHECK(yse_dsp_frame_average_get_frame_count(av) == YSE_DSP_FRAME_AVERAGE_MAXIMUM_FRAMES);
      CHECK(yse_dsp_frame_average_get_capacity(av) == 32);
      yse_dsp_frame_average_set_frame_count(av, 3);
      CHECK(yse_dsp_frame_average_get_frame_count(av) == 3);
      yse_dsp_frame_average_set_frame_size(av, 1u << 20);
      CHECK(yse_dsp_frame_average_get_frame_size(av) == YSE_DSP_FRAME_MAXIMUM_FRAME_SIZE);
      yse_dsp_processor_destroy(av);

      YseDspProcessor* sm = yse_dsp_frame_smooth_create(5000);
      CHECK(yse_dsp_frame_smooth_get_smoothness(sm) == YSE_DSP_FRAME_SMOOTH_MAXIMUM_SMOOTHNESS);
      yse_dsp_frame_smooth_set_smoothness(sm, 4);
      CHECK(yse_dsp_frame_smooth_get_smoothness(sm) == 4);
      yse_dsp_frame_smooth_set_frame_size(sm, 64);
      CHECK(yse_dsp_frame_smooth_get_frame_size(sm) == 64);
      yse_dsp_processor_destroy(sm);

      YseDspProcessor* s = yse_dsp_frame_source_create(16);
      const float v[3] = {1.f, NaN, 3.f};
      CHECK(yse_dsp_frame_source_set(s, v, 3, 2) == 1);
      CHECK(yse_dsp_frame_source_get_length(s) == 5);
      CHECK(yse_dsp_frame_source_get_value(s, 2) == 1.f);
      CHECK(yse_dsp_frame_source_get_value(s, 3) == 0.f); // NaN kept as 0
      yse_dsp_frame_source_set_fill(s, 0.5f);
      CHECK(yse_dsp_frame_source_get_fill(s) == 0.5f);
      CHECK(yse_dsp_frame_source_get_value(s, 9) == 0.5f);
      yse_dsp_frame_source_set_mirror(s, 3);
      CHECK(yse_dsp_frame_source_get_mirror(s) == 1);
      YseDspProcessor* t = yse_dsp_frame_source_create(16);
      CHECK(yse_dsp_frame_source_copy(t, s) == 1);
      CHECK(yse_dsp_frame_source_copy(t, t) == 1);
      CHECK(yse_dsp_frame_source_get_fill(t) == 0.5f);
      CHECK(yse_dsp_frame_source_get_mirror(t) == 1);
      CHECK(yse_dsp_frame_source_get_value(t, 4) == 3.f);
      yse_dsp_frame_source_clear(s);
      CHECK(yse_dsp_frame_source_get_length(s) == 0);
      CHECK(yse_dsp_frame_source_get_value(s, 2) == 0.5f);
      yse_dsp_processor_destroy(s);
      yse_dsp_processor_destroy(t);

      YseDspProcessor* ps = yse_dsp_spectral_pitch_shift_create(NaN, 0);
      CHECK(yse_dsp_spectral_pitch_shift_get_ratio(ps) == 1.f);
      CHECK(yse_dsp_spectral_pitch_shift_get_capacity(ps) == 1);
      yse_dsp_spectral_pitch_shift_set_ratio(ps, 100.f);
      CHECK(yse_dsp_spectral_pitch_shift_get_ratio(ps) ==
            YSE_DSP_SPECTRAL_PITCH_SHIFT_MAXIMUM_RATIO);
      yse_dsp_spectral_pitch_shift_set_frequency_shift(ps, -30.f);
      CHECK(yse_dsp_spectral_pitch_shift_get_frequency_shift(ps) == -30.f);
      yse_dsp_spectral_pitch_shift_set_clip(ps, 1);
      CHECK(yse_dsp_spectral_pitch_shift_get_clip(ps) == 1);
      yse_dsp_processor_destroy(ps);

      YseDspProcessor* fs = yse_dsp_spectral_freq_shift_create(25.f, 64);
      CHECK(yse_dsp_spectral_freq_shift_get_frequency_shift(fs) == 25.f);
      CHECK(yse_dsp_spectral_freq_shift_get_capacity(fs) == 64);
      yse_dsp_spectral_freq_shift_set_frequency_shift(fs, NaN);
      CHECK(yse_dsp_spectral_freq_shift_get_frequency_shift(fs) == 0.f);
      yse_dsp_spectral_freq_shift_set_clip(fs, 1);
      CHECK(yse_dsp_spectral_freq_shift_get_clip(fs) == 1);
      CHECK(yse_dsp_spectral_freq_shift_get_angle(fs) == 0.0);
      yse_dsp_processor_destroy(fs);
    }
  }

  TEST_CASE("c api spectral: the streaming transforms match the engine classes") {
    TestHelpers::ScopedSampleRate rate(48000);
    const std::vector<float> re = Signal(LENGTH, 1u);
    const std::vector<float> im = Signal(LENGTH, 2u);
    DSP::buffer a(BLOCK), b(BLOCK);

    for (bool inverse : {false, true}) {
      for (bool complex : {false, true}) {
        INFO("inverse " << inverse << ", complex input " << complex);
        YseDspProcessor* p = inverse ? yse_dsp_streaming_inverse_fft_create(64, 128, 30)
                                     : yse_dsp_streaming_fft_create(64, 128, 30);
        DSP::streamingFft forward(64, 128, 30);
        DSP::streamingInverseFft backward(64, 128, 30);
        DSP::streamingTransform& e = inverse ? static_cast<DSP::streamingTransform&>(backward)
                                             : static_cast<DSP::streamingTransform&>(forward);
        std::vector<float> r(LENGTH), i(LENGTH), s(LENGTH), wr(LENGTH), wi(LENGTH), ws(LENGTH);
        REQUIRE(yse_dsp_streaming_fft_process(p, re.data(), complex ? im.data() : nullptr, r.data(),
                                              i.data(), s.data(), LENGTH) == LENGTH);
        Blocks(LENGTH, [&](unsigned o, unsigned n) {
          if (complex)
            e(Stage(a, re, o, n), Stage(b, im, o, n));
          else
            e(Stage(a, re, o, n));
          Put(e.real(), wr, o, n);
          Put(e.imaginary(), wi, o, n);
          Put(e.sync(), ws, o, n);
        });
        CheckSame(r, wr);
        CheckSame(i, wi);
        CheckSame(s, ws);
        CHECK(Differ(r, std::vector<float>(LENGTH, 0.f)));
        // Optional outputs may be NULL, and the result in place.
        std::vector<float> inPlace = re;
        yse_dsp_streaming_fft_reset(p);
        e.reset();
        REQUIRE(yse_dsp_streaming_fft_process(p, inPlace.data(), nullptr, inPlace.data(), nullptr,
                                              nullptr, LENGTH) == LENGTH);
        Blocks(LENGTH, [&](unsigned o, unsigned n) { Put(e(Stage(a, re, o, n)), wr, o, n); });
        CheckSame(inPlace, wr);
        yse_dsp_processor_destroy(p);
      }
    }
  }

  TEST_CASE("c api spectral: the stft halves match the engine classes") {
    TestHelpers::ScopedSampleRate rate(48000);
    const std::vector<float> in = Signal(LENGTH);

    YseDspProcessor* a = yse_dsp_stft_analysis_create(64, 0, YSE_DSP_STFT_BLACKMAN);
    DSP::stftAnalysis ea(64, false, DSP::stftWindow::BLACKMAN);
    REQUIRE(yse_dsp_stft_analysis_write(a, in.data(), 300) == 300);
    ea.write(in.data(), 300);
    yse_dsp_stft_analysis_analyse(a);
    ea.analyse();
    std::vector<float> re(40, 7.f), im(40, 7.f);
    REQUIRE(yse_dsp_stft_analysis_get_spectrum(a, re.data(), im.data(), 40) == 33);
    CheckSame(std::vector<float>(re.begin(), re.begin() + 33),
              std::vector<float>(ea.real(), ea.real() + 33));
    CheckSame(std::vector<float>(im.begin(), im.begin() + 33),
              std::vector<float>(ea.imaginary(), ea.imaginary() + 33));
    CHECK(re[33] == 7.f); // nothing past the bins
    // A smaller capacity writes the first bins only.
    std::vector<float> few(4, 7.f);
    REQUIRE(yse_dsp_stft_analysis_get_spectrum(a, few.data(), nullptr, 3) == 33);
    CHECK(few[3] == 7.f);
    CHECK(Same(few[2], ea.real()[2]));
    yse_dsp_stft_analysis_reset(a);
    yse_dsp_stft_analysis_analyse(a);
    REQUIRE(yse_dsp_stft_analysis_get_spectrum(a, re.data(), im.data(), 33) == 33);
    CHECK(AllEqual(std::vector<float>(re.begin(), re.begin() + 33), 0.f));
    yse_dsp_processor_destroy(a);

    YseDspProcessor* s =
        yse_dsp_stft_synthesis_create(64, 4, 0, YSE_DSP_STFT_HANNING, YSE_DSP_STFT_HANNING);
    DSP::stftSynthesis es(64, 4, false);
    const std::vector<float> bins = Signal(33, 9u);
    const std::vector<float> more = Signal(33, 10u);
    std::vector<float> out(200), want(200);
    for (int frame = 0; frame < 5; ++frame) {
      REQUIRE(yse_dsp_stft_synthesis_set_bins(s, 0, bins.data(), more.data(), 33) == 33);
      REQUIRE(yse_dsp_stft_synthesis_add_bins(s, 10, more.data(), bins.data(), 40) == 23);
      for (unsigned k = 0; k < 33; ++k) {
        es.real()[k] = bins[k];
        es.imaginary()[k] = more[k];
      }
      for (unsigned k = 10; k < 33; ++k) {
        es.real()[k] += more[k - 10];
        es.imaginary()[k] += bins[k - 10];
      }
      yse_dsp_stft_synthesis_synthesise(s);
      es.synthesise();
      REQUIRE(yse_dsp_stft_synthesis_read(s, out.data(), 16) == 16);
      es.read(want.data(), 16);
      CheckSame(out, want);
    }
    yse_dsp_stft_synthesis_set_bins(s, 0, bins.data(), more.data(), 33);
    yse_dsp_stft_synthesis_clear(s);
    yse_dsp_stft_synthesis_synthesise(s);
    es.synthesise();
    REQUIRE(yse_dsp_stft_synthesis_read(s, out.data(), 200) == 200);
    es.read(want.data(), 200);
    CheckSame(out, want);
    yse_dsp_stft_synthesis_reset(s);
    REQUIRE(yse_dsp_stft_synthesis_read(s, out.data(), 64) == 64);
    CHECK(AllEqual(std::vector<float>(out.begin(), out.begin() + 64), 0.f));
    yse_dsp_processor_destroy(s);
  }

  TEST_CASE("c api spectral: the stft and its frame callback match the engine class") {
    TestHelpers::ScopedSampleRate rate(48000);
    const std::vector<float> in = Signal(LENGTH);
    std::vector<float> out(LENGTH), expect(LENGTH), plain(LENGTH);
    DSP::buffer b(BLOCK);

    for (int full = 0; full <= 1; ++full) {
      INFO("full spectrum " << full);
      // A hop of 16: several frames complete in one block.
      YseDspProcessor* p = yse_dsp_stft_create(64, 4, full, 5);
      DSP::stft e(64, 4, full != 0, 5);
      yse_dsp_stft_set_window(p, YSE_DSP_STFT_HAMMING, YSE_DSP_STFT_HANNING);
      e.window(DSP::stftWindow::HAMMING, DSP::stftWindow::HANNING);

      REQUIRE(yse_dsp_stft_process(p, in.data(), plain.data(), LENGTH, nullptr, nullptr) == LENGTH);
      Blocks(LENGTH, [&](unsigned o, unsigned n) { Put(e(Stage(b, in, o, n)), expect, o, n); });
      CheckSame(plain, expect);
      CHECK(yse_dsp_stft_get_frames(p) == e.frames());

      Recorder host;
      host.from = 5;
      host.scale = 0.25f;
      EngineRecorder engine;
      engine.from = 5;
      engine.scale = 0.25f;
      REQUIRE(yse_dsp_stft_process(p, in.data(), out.data(), LENGTH, &Record, &host) == LENGTH);
      Blocks(LENGTH,
             [&](unsigned o, unsigned n) { Put(e(Stage(b, in, o, n), engine), expect, o, n); });
      CheckSame(out, expect);
      CHECK(Differ(out, plain)); // the callback's change is heard
      REQUIRE(host.seen.size() == engine.seen.size());
      REQUIRE(!host.seen.empty());
      for (std::size_t k = 0; k < host.seen.size(); ++k) {
        const YseDspStftFrame& h = host.seen[k];
        const DSP::stftFrame& w = engine.seen[k];
        CHECK(h.first_bin == w.firstBin);
        CHECK(h.count == w.count);
        CHECK(h.bins == w.bins);
        CHECK(h.size == w.size);
        CHECK(h.hop == w.hop);
        CHECK(h.full_spectrum == (w.fullSpectrum ? 1 : 0));
        CHECK(h.index == w.index);
        CHECK(h.real != nullptr);
      }
      CHECK(yse_dsp_stft_get_frames(p) == e.frames());
      yse_dsp_stft_reset(p);
      CHECK(yse_dsp_stft_get_frames(p) == 0ull);
      yse_dsp_processor_destroy(p);
    }
  }

  TEST_CASE("c api spectral: vectral matches the engine class") {
    TestHelpers::ScopedSampleRate rate(48000);
    const std::vector<float> in = Signal(LENGTH);
    const std::vector<float> inIndex = Counter(LENGTH, 50);
    const std::vector<float> outIndex = Counter(LENGTH, 50, 3);
    std::vector<float> out(LENGTH), expect(LENGTH);
    DSP::buffer x(BLOCK), y(BLOCK), z(BLOCK);

    YseDspProcessor* p = yse_dsp_vectral_create(64);
    DSP::vectral e(64);
    auto check = [&](const char* mode) {
      INFO(mode);
      REQUIRE(yse_dsp_vectral_process(p, outIndex.data(), inIndex.data(), in.data(), out.data(),
                                      LENGTH) == LENGTH);
      Blocks(LENGTH, [&](unsigned o, unsigned n) {
        Put(e(Stage(x, outIndex, o, n), Stage(y, inIndex, o, n), Stage(z, in, o, n)), expect, o, n);
      });
      CheckSame(out, expect);
      for (unsigned k = 0; k < 64; ++k)
        CHECK(Same(yse_dsp_vectral_get_value(p, k), e.value(k)));
    };
    check("passing through");
    yse_dsp_vectral_set_rampsmooth(p, 4.f, 2.f);
    e.rampsmooth(4.f, 2.f);
    check("rampsmooth");
    const std::vector<float> ramped = out;
    yse_dsp_vectral_set_slide(p, 3.f, 6.f);
    e.slide(3.f, 6.f);
    check("slide");
    yse_dsp_vectral_set_deltaclip(p, -0.05f, 0.1f);
    e.deltaclip(-0.05f, 0.1f);
    check("deltaclip");
    CHECK(Differ(out, ramped)); // the mode changes the output
    for (int i = 0; i < 20; ++i)
      CHECK(Same(yse_dsp_vectral_process_sample(p, static_cast<float>(i % 7),
                                                static_cast<float>(i % 5), 0.1f * i),
                 e.process(static_cast<float>(i % 7), static_cast<float>(i % 5), 0.1f * i)));
    yse_dsp_processor_destroy(p);
  }

  TEST_CASE("c api spectral: the frame classes match the engine classes") {
    TestHelpers::ScopedSampleRate rate(48000);
    const std::vector<float> in = Signal(LENGTH);
    const Frames frames = Analyse(in, 128);
    REQUIRE(frames.re.size() > 6);
    std::vector<float> out(frames.bins), expect(frames.bins);
    std::vector<float> blockOut(LENGTH), blockExpect(LENGTH);
    DSP::buffer b(BLOCK);

    // Each frame as two runs of bins, the second starting where the first ended.
    auto runs = [&](auto&& c_call, auto&& engine_call) {
      for (std::size_t m = 0; m < frames.re.size(); ++m) {
        const unsigned split = 20;
        for (unsigned part = 0; part < 2; ++part) {
          const unsigned first = part == 0 ? 0 : split;
          const unsigned count = part == 0 ? split : frames.bins - split;
          const YseDspStftFrame f = Frame(first, count, frames.bins, frames.size, frames.hop, m);
          const float* values = frames.re[m].data() + first;
          REQUIRE(c_call(f, values, out.data() + first) == count);
          engine_call(Engine(f), values, expect.data() + first);
        }
        CheckSame(out, expect);
      }
    };

    SUBCASE("frameDelta and frameAccumulate") {
      YseDspProcessor* d = yse_dsp_frame_delta_create(256);
      DSP::frameDelta ed(256);
      runs([&](const YseDspStftFrame& f, const float* i,
               float* o) { return yse_dsp_frame_delta_process_frame(d, &f, i, o); },
           [&](const DSP::stftFrame& f, const float* i, float* o) { ed(f, i, o); });
      for (unsigned k = 0; k < frames.bins; ++k)
        CHECK(Same(yse_dsp_frame_delta_get_previous(d, k), ed.previous(k)));
      yse_dsp_frame_delta_clear(d);
      ed.clear();
      REQUIRE(yse_dsp_frame_delta_process(d, in.data(), blockOut.data(), LENGTH) == LENGTH);
      Blocks(LENGTH,
             [&](unsigned o, unsigned n) { Put(ed(Stage(b, in, o, n)), blockExpect, o, n); });
      CheckSame(blockOut, blockExpect);
      yse_dsp_processor_destroy(d);

      for (int wrap = 0; wrap <= 1; ++wrap) {
        INFO("wrap " << wrap);
        YseDspProcessor* a = yse_dsp_frame_accumulate_create(256, wrap);
        DSP::frameAccumulate ea(256, wrap != 0);
        runs([&](const YseDspStftFrame& f, const float* i,
                 float* o) { return yse_dsp_frame_accumulate_process_frame(a, &f, i, o); },
             [&](const DSP::stftFrame& f, const float* i, float* o) { ea(f, i, o); });
        for (unsigned k = 0; k < frames.bins; ++k)
          CHECK(Same(yse_dsp_frame_accumulate_get_value(a, k), ea.value(k)));
        REQUIRE(yse_dsp_frame_accumulate_process(a, in.data(), blockOut.data(), LENGTH) == LENGTH);
        Blocks(LENGTH,
               [&](unsigned o, unsigned n) { Put(ea(Stage(b, in, o, n)), blockExpect, o, n); });
        CheckSame(blockOut, blockExpect);
        yse_dsp_processor_destroy(a);
      }
    }

    SUBCASE("frameAverage") {
      YseDspProcessor* a = yse_dsp_frame_average_create(8, 256);
      DSP::frameAverage ea(8, 256);
      yse_dsp_frame_average_set_frame_count(a, 3);
      ea.frameCount(3);
      runs([&](const YseDspStftFrame& f, const float* i,
               float* o) { return yse_dsp_frame_average_process_frame(a, &f, i, o); },
           [&](const DSP::stftFrame& f, const float* i, float* o) { ea(f, i, o); });
      for (unsigned k = 0; k < frames.bins; ++k)
        CHECK(Same(yse_dsp_frame_average_get_value(a, k), ea.value(k)));
      for (unsigned size : {0u, 50u}) {
        INFO("frame size " << size);
        yse_dsp_frame_average_set_frame_size(a, size);
        ea.frameSize(size);
        REQUIRE(yse_dsp_frame_average_process(a, in.data(), blockOut.data(), LENGTH) == LENGTH);
        Blocks(LENGTH,
               [&](unsigned o, unsigned n) { Put(ea(Stage(b, in, o, n)), blockExpect, o, n); });
        CheckSame(blockOut, blockExpect);
      }
      yse_dsp_frame_average_clear(a);
      CHECK(yse_dsp_frame_average_get_value(a, 3) == 0.f);
      yse_dsp_processor_destroy(a);
    }

    SUBCASE("frameSmooth") {
      YseDspProcessor* s = yse_dsp_frame_smooth_create(5);
      DSP::frameSmooth es(5);
      runs([&](const YseDspStftFrame& f, const float* i,
               float* o) { return yse_dsp_frame_smooth_process_frame(s, &f, i, o); },
           [&](const DSP::stftFrame& f, const float* i, float* o) { es(f, i, o); });
      // Centred, whole frames.
      for (std::size_t m = 0; m < frames.re.size(); ++m) {
        const YseDspStftFrame f = Frame(0, frames.bins, frames.bins, frames.size, frames.hop, m);
        REQUIRE(yse_dsp_frame_smooth_process_centred(s, &f, frames.re[m].data(), out.data()) ==
                frames.bins);
        es.centred(Engine(f), frames.re[m].data(), expect.data());
        CheckSame(out, expect);
      }
      for (unsigned size : {0u, 70u}) {
        INFO("frame size " << size);
        yse_dsp_frame_smooth_set_frame_size(s, size);
        es.frameSize(size);
        REQUIRE(yse_dsp_frame_smooth_process(s, in.data(), blockOut.data(), LENGTH) == LENGTH);
        Blocks(LENGTH,
               [&](unsigned o, unsigned n) { Put(es(Stage(b, in, o, n)), blockExpect, o, n); });
        CheckSame(blockOut, blockExpect);
      }
      yse_dsp_frame_smooth_clear(s);
      yse_dsp_processor_destroy(s);
    }

    SUBCASE("frameSource and frameSnapshot") {
      YseDspProcessor* src = yse_dsp_frame_source_create(64);
      DSP::frameSource es(64);
      const std::vector<float> values = Signal(40, 3u);
      yse_dsp_frame_source_set(src, values.data(), 40, 0);
      es.set(values.data(), 40, 0);
      yse_dsp_frame_source_set(src, values.data(), 10, 30);
      es.set(values.data(), 10, 30);
      yse_dsp_frame_source_set_fill(src, 0.25f);
      es.fill(0.25f);
      yse_dsp_frame_source_set_mirror(src, 1);
      es.mirror(true);
      for (int full = 0; full <= 1; ++full) {
        const YseDspStftFrame f = Frame(8, 100, 128, 128, 32, 0, full);
        std::vector<float> o(100), w(100);
        REQUIRE(yse_dsp_frame_source_process_frame(src, &f, o.data()) == 100);
        es(Engine(f), w.data());
        CheckSame(o, w);
      }
      REQUIRE(yse_dsp_frame_source_process(src, blockOut.data(), LENGTH) == LENGTH);
      Blocks(LENGTH, [&](unsigned o, unsigned n) { Put(es(n), blockExpect, o, n); });
      CheckSame(blockOut, blockExpect);

      YseDspProcessor* snap = yse_dsp_frame_snapshot_create(100);
      DSP::frameSnapshot en(100);
      runs(
          [&](const YseDspStftFrame& f, const float* i, float* o) {
            // The snapshot writes nothing: echo the input so the runs check
            // still compares like with like.
            std::memcpy(o, i, sizeof(float) * f.count);
            return yse_dsp_frame_snapshot_process_frame(snap, &f, i);
          },
          [&](const DSP::stftFrame& f, const float* i, float* o) {
            std::memcpy(o, i, sizeof(float) * f.count);
            en(f, i);
          });
      CHECK(yse_dsp_frame_snapshot_get_frames(snap) == en.frames());
      CHECK(yse_dsp_frame_snapshot_get_bins(snap) == en.bins());
      CHECK(yse_dsp_frame_snapshot_get_values(snap, nullptr, 0) == en.size());
      std::vector<float> got(en.size(), 7.f), want(en.size());
      REQUIRE(yse_dsp_frame_snapshot_get_values(snap, got.data(), en.size()) == en.size());
      en.copy(want.data(), en.size());
      CheckSame(got, want);
      std::vector<float> few(5, 7.f);
      REQUIRE(yse_dsp_frame_snapshot_get_values(snap, few.data(), 4) == en.size());
      CHECK(few[4] == 7.f);
      CHECK(Same(few[3], en.value(3)));
      CHECK(Same(yse_dsp_frame_snapshot_get_value(snap, 7), en.value(7)));

      REQUIRE(yse_dsp_frame_snapshot_process(snap, in.data(), LENGTH) == LENGTH);
      Blocks(LENGTH, [&](unsigned o, unsigned n) { en(Stage(b, in, o, n)); });
      CHECK(yse_dsp_frame_snapshot_get_frames(snap) == en.frames());
      CHECK(yse_dsp_frame_snapshot_get_bins(snap) == en.bins());
      REQUIRE(yse_dsp_frame_snapshot_get_values(snap, nullptr, 0) == en.size());
      got.assign(en.size(), 7.f);
      want.assign(en.size(), 0.f);
      yse_dsp_frame_snapshot_get_values(snap, got.data(), en.size());
      en.copy(want.data(), en.size());
      CheckSame(got, want);
      yse_dsp_frame_snapshot_clear(snap);
      CHECK(yse_dsp_frame_snapshot_get_frames(snap) == 0ull);
      CHECK(yse_dsp_frame_snapshot_get_values(snap, nullptr, 0) == 0);

      yse_dsp_processor_destroy(src);
      yse_dsp_processor_destroy(snap);
    }
  }

  TEST_CASE("c api spectral: the shifters match the engine classes") {
    TestHelpers::ScopedSampleRate rate(48000);
    const std::vector<float> in = Signal(LENGTH);
    const Frames frames = Analyse(in, 256);
    REQUIRE(frames.re.size() > 6);
    const unsigned bins = frames.bins;

    auto drive = [&](YseDspProcessor* p, auto& engine, bool inPlace) {
      std::vector<float> r(bins), i(bins), wr(bins), wi(bins);
      std::vector<float> all;
      for (std::size_t m = 0; m < frames.re.size(); ++m) {
        YseDspStftFrame f = Frame(0, bins, bins, frames.size, frames.hop, m);
        if (inPlace) {
          r = frames.re[m];
          i = frames.im[m];
          f.real = r.data();
          f.imaginary = i.data();
          REQUIRE(yse_dsp_spectral_pitch_shift_process_in_place(p, &f) +
                      yse_dsp_spectral_freq_shift_process_in_place(p, &f) ==
                  bins);
          wr = frames.re[m];
          wi = frames.im[m];
          DSP::stftFrame e = Engine(f);
          e.real = wr.data();
          e.imaginary = wi.data();
          engine(e);
        } else {
          // The imaginary input NULL on every other frame: read as 0.
          const float* im = m % 2 == 0 ? frames.im[m].data() : nullptr;
          REQUIRE(yse_dsp_spectral_pitch_shift_process_frame(p, &f, frames.re[m].data(), im,
                                                             r.data(), i.data()) +
                      yse_dsp_spectral_freq_shift_process_frame(p, &f, frames.re[m].data(), im,
                                                                r.data(), i.data()) ==
                  bins);
          engine(Engine(f), frames.re[m].data(), im, wr.data(), wi.data());
        }
        CheckSame(r, wr);
        CheckSame(i, wi);
        all.insert(all.end(), r.begin(), r.end());
      }
      return all;
    };

    for (bool inPlace : {false, true}) {
      INFO("in place " << inPlace);
      YseDspProcessor* same = yse_dsp_spectral_pitch_shift_create(1.f, 256);
      DSP::spectralPitchShift eSame(1.f, 256);
      const std::vector<float> unchanged = drive(same, eSame, inPlace);

      YseDspProcessor* ps = yse_dsp_spectral_pitch_shift_create(1.5f, 256);
      DSP::spectralPitchShift eps(1.5f, 256);
      yse_dsp_spectral_pitch_shift_set_frequency_shift(ps, 40.f);
      eps.frequencyShift(40.f);
      const std::vector<float> shifted = drive(ps, eps, inPlace);
      CHECK(Differ(unchanged, shifted));
      yse_dsp_spectral_pitch_shift_set_clip(ps, 1);
      eps.clip(true);
      yse_dsp_spectral_pitch_shift_set_ratio(ps, 0.5f);
      eps.ratio(0.5f);
      drive(ps, eps, inPlace);
      yse_dsp_spectral_pitch_shift_reset(ps);
      eps.reset();
      drive(ps, eps, inPlace);

      YseDspProcessor* fs = yse_dsp_spectral_freq_shift_create(0.f, 256);
      DSP::spectralFreqShift efs(0.f, 256);
      const std::vector<float> still = drive(fs, efs, inPlace);
      yse_dsp_spectral_freq_shift_set_frequency_shift(fs, 300.f);
      efs.frequencyShift(300.f);
      const std::vector<float> moved = drive(fs, efs, inPlace);
      CHECK(Differ(still, moved));
      CHECK(yse_dsp_spectral_freq_shift_get_angle(fs) == efs.angle());
      yse_dsp_spectral_freq_shift_set_clip(fs, 1);
      efs.clip(true);
      drive(fs, efs, inPlace);
      yse_dsp_spectral_freq_shift_reset(fs);
      efs.reset();
      CHECK(yse_dsp_spectral_freq_shift_get_angle(fs) == 0.0);

      for (YseDspProcessor* p : {same, ps, fs})
        yse_dsp_processor_destroy(p);
    }

    // A shifter in the stft's frame callback: the C path end to end.
    YseDspProcessor* fx = yse_dsp_stft_create(256, 4, 0, 0);
    YseDspProcessor* ps = yse_dsp_spectral_pitch_shift_create(2.f, 256);
    DSP::stft efx(256, 4);
    DSP::spectralPitchShift eps(2.f, 256);
    std::vector<float> out(LENGTH), expect(LENGTH);
    REQUIRE(yse_dsp_stft_process(fx, in.data(), out.data(), LENGTH, &Shift, ps) == LENGTH);
    auto engineShift = [&](DSP::stftFrame& f) { eps(f); };
    DSP::buffer b(BLOCK);
    Blocks(LENGTH, [&](unsigned o, unsigned n) {
      Put(efx(Stage(b, in, o, n), engineShift), expect, o, n);
    });
    CheckSame(out, expect);
    yse_dsp_processor_destroy(fx);
    yse_dsp_processor_destroy(ps);
  }

  TEST_CASE("c api spectral: every call but a constructor allocates nothing") {
    TestHelpers::ScopedSampleRate rate(48000);
    const std::vector<float> in = Signal(LENGTH);
    const std::vector<float> index = Counter(LENGTH, 40);
    std::vector<float> o1(LENGTH), o2(LENGTH), o3(LENGTH);
    std::vector<float> re(256), im(256);
    for (unsigned k = 0; k < 256; ++k) {
      re[k] = in[k];
      im[k] = in[k + 256];
    }

    std::vector<YseDspProcessor*> all;
    for (const Named& c : AllCtors())
      all.push_back(c.make());
    YseDspProcessor* fft = all[0];
    YseDspProcessor* ifft = all[1];
    YseDspProcessor* an = all[2];
    YseDspProcessor* syn = all[3];
    YseDspProcessor* fx = all[4];
    YseDspProcessor* clk = all[5];
    YseDspProcessor* vec = all[6];
    YseDspProcessor* fd = all[7];
    YseDspProcessor* acc = all[8];
    YseDspProcessor* av = all[9];
    YseDspProcessor* sm = all[10];
    YseDspProcessor* src = all[11];
    YseDspProcessor* snap = all[12];
    YseDspProcessor* ps = all[13];
    YseDspProcessor* fs = all[14];
    YseDspProcessor* src2 = yse_dsp_frame_source_create(256);
    // The recorder's vector would allocate: reserve it first.
    Recorder host;
    host.seen.reserve(4096);
    host.from = 3;
    host.scale = 0.5f;

    {
      TestHelpers::ProbeScope probe;
      (void)yse_dsp_streaming_fft_fit_size(100);
      (void)yse_dsp_streaming_fft_fit_interval(100, 64);
      yse_dsp_streaming_fft_set_offset(fft, 5);
      yse_dsp_streaming_fft_process(fft, in.data(), nullptr, o1.data(), o2.data(), o3.data(),
                                    LENGTH);
      yse_dsp_streaming_fft_process(ifft, in.data(), in.data(), o1.data(), nullptr, nullptr,
                                    LENGTH);
      yse_dsp_streaming_fft_reset(ifft);

      (void)yse_dsp_stft_window_value(YSE_DSP_STFT_BLACKMAN, 3, 64);
      yse_dsp_stft_window_fill(YSE_DSP_STFT_HAMMING, o1.data(), 64);
      yse_dsp_stft_analysis_set_window(an, YSE_DSP_STFT_TRIANGLE);
      yse_dsp_stft_analysis_write(an, in.data(), LENGTH);
      yse_dsp_stft_analysis_analyse(an);
      yse_dsp_stft_analysis_get_spectrum(an, re.data(), im.data(), 256);
      yse_dsp_stft_analysis_reset(an);
      yse_dsp_stft_synthesis_set_window(syn, YSE_DSP_STFT_HAMMING, YSE_DSP_STFT_HANNING);
      yse_dsp_stft_synthesis_set_bins(syn, 0, re.data(), im.data(), 33);
      yse_dsp_stft_synthesis_add_bins(syn, 4, re.data(), im.data(), 33);
      yse_dsp_stft_synthesis_synthesise(syn);
      yse_dsp_stft_synthesis_read(syn, o1.data(), 300);
      yse_dsp_stft_synthesis_clear(syn);
      (void)yse_dsp_stft_synthesis_get_gain(syn, 3);
      yse_dsp_stft_synthesis_reset(syn);
      yse_dsp_stft_set_window(fx, YSE_DSP_STFT_BLACKMAN, YSE_DSP_STFT_HANNING);
      yse_dsp_stft_set_offset(fx, 3);
      yse_dsp_stft_process(fx, in.data(), o1.data(), LENGTH, nullptr, nullptr);
      yse_dsp_stft_process(fx, in.data(), o1.data(), LENGTH, &Record, &host);
      yse_dsp_stft_process(fx, in.data(), o1.data(), LENGTH, &Shift, ps);
      yse_dsp_stft_reset(fx);

      for (int i = 0; i < 50; ++i)
        yse_dsp_frame_clock_advance(clk, yse_dsp_frame_clock_until_frame(clk));
      yse_dsp_frame_clock_set_offset(clk, 7);
      yse_dsp_frame_clock_reset(clk);

      yse_dsp_vectral_set_size(vec, 40);
      yse_dsp_vectral_set_slide(vec, 2.f, 3.f);
      yse_dsp_vectral_process(vec, index.data(), index.data(), in.data(), o1.data(), LENGTH);
      yse_dsp_vectral_set_deltaclip(vec, -1.f, 1.f);
      (void)yse_dsp_vectral_process_sample(vec, 1.f, 2.f, 0.5f);
      yse_dsp_vectral_set_rampsmooth(vec, 2.f, 2.f);
      yse_dsp_vectral_clear(vec);

      YseDspStftFrame f = Frame(0, 129, 129, 256, 64, 0);
      for (unsigned long long m = 0; m < 4; ++m) {
        f.index = m;
        yse_dsp_frame_delta_process_frame(fd, &f, in.data(), o1.data());
        yse_dsp_frame_accumulate_process_frame(acc, &f, in.data(), o1.data());
        yse_dsp_frame_average_process_frame(av, &f, in.data(), o1.data());
        yse_dsp_frame_smooth_process_frame(sm, &f, in.data(), o1.data());
        yse_dsp_frame_smooth_process_centred(sm, &f, in.data(), o1.data());
        yse_dsp_frame_source_process_frame(src, &f, o1.data());
        yse_dsp_frame_snapshot_process_frame(snap, &f, in.data());
      }
      yse_dsp_frame_delta_process(fd, in.data(), o1.data(), LENGTH);
      yse_dsp_frame_delta_clear(fd);
      yse_dsp_frame_accumulate_set_wrap(acc, 1);
      yse_dsp_frame_accumulate_process(acc, in.data(), o1.data(), LENGTH);
      yse_dsp_frame_accumulate_clear(acc);
      yse_dsp_frame_average_set_frame_count(av, 2);
      yse_dsp_frame_average_set_frame_size(av, 64);
      yse_dsp_frame_average_process(av, in.data(), o1.data(), LENGTH);
      yse_dsp_frame_average_clear(av);
      yse_dsp_frame_smooth_set_smoothness(sm, 7);
      yse_dsp_frame_smooth_set_frame_size(sm, 64);
      yse_dsp_frame_smooth_process(sm, in.data(), o1.data(), LENGTH);
      yse_dsp_frame_smooth_clear(sm);
      yse_dsp_frame_source_set(src, in.data(), 200, 10);
      yse_dsp_frame_source_set_fill(src, 0.1f);
      yse_dsp_frame_source_set_mirror(src, 1);
      yse_dsp_frame_source_copy(src2, src);
      yse_dsp_frame_source_process(src, o1.data(), LENGTH);
      yse_dsp_frame_source_clear(src);
      yse_dsp_frame_snapshot_process(snap, in.data(), LENGTH);
      yse_dsp_frame_snapshot_get_values(snap, o1.data(), 256);
      yse_dsp_frame_snapshot_clear(snap);

      f.real = re.data();
      f.imaginary = im.data();
      yse_dsp_spectral_pitch_shift_set_ratio(ps, 1.3f);
      yse_dsp_spectral_pitch_shift_set_frequency_shift(ps, 20.f);
      yse_dsp_spectral_pitch_shift_set_clip(ps, 1);
      yse_dsp_spectral_freq_shift_set_frequency_shift(fs, 120.f);
      yse_dsp_spectral_freq_shift_set_clip(fs, 1);
      for (unsigned long long m = 0; m < 4; ++m) {
        f.index = m;
        yse_dsp_spectral_pitch_shift_process_frame(ps, &f, re.data(), nullptr, o1.data(),
                                                   o2.data());
        yse_dsp_spectral_pitch_shift_process_in_place(ps, &f);
        yse_dsp_spectral_freq_shift_process_frame(fs, &f, re.data(), im.data(), o1.data(),
                                                  o2.data());
        yse_dsp_spectral_freq_shift_process_in_place(fs, &f);
      }
      (void)yse_dsp_spectral_freq_shift_get_angle(fs);
      yse_dsp_spectral_pitch_shift_reset(ps);
      yse_dsp_spectral_freq_shift_reset(fs);

      // A refused call (wrong class) is allocation-free too.
      yse_dsp_stft_process(fft, in.data(), o1.data(), LENGTH, nullptr, nullptr);
      yse_dsp_frame_delta_process_frame(snap, &f, in.data(), o1.data());
      CHECK(TestHelpers::g_alloc_count.load() == 0);
    }
    CHECK(!host.seen.empty());

    for (YseDspProcessor* p : all)
      yse_dsp_processor_destroy(p);
    yse_dsp_processor_destroy(src2);
  }

} // TEST_SUITE("dsp")
