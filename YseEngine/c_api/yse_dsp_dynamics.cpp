#include "yse_c/yse_dsp_dynamics.h"
#include "yse_dsp_processor_internal.hpp"

#include "../dsp/dynamics/gainFader.hpp"
#include "../dsp/dynamics/lookaheadLimiter.hpp"
#include "../dsp/dynamics/multibandCompressor.hpp"
#include "../dsp/modules/normalize.hpp"

#include <algorithm>
#include <array>
#include <cstring>

namespace {
  namespace DSP = YSE::DSP;
  using yse_c::processor::BLOCK;
  using yse_c::processor::blocks;
  using yse_c::processor::emit;
  using yse_c::processor::get;
  using yse_c::processor::handle;
  using yse_c::processor::in_enum;
  using yse_c::processor::make;
  using yse_c::processor::object;
  using yse_c::processor::one;
  using yse_c::processor::paired;
  using yse_c::processor::plain;
  using yse_c::processor::query;
  using yse_c::processor::stage;
  using yse_c::processor::with;

  // ── Bridge-side state ────────────────────────────────────────────────

  // The engine keeps the deepest gain reduction of its last call, at most
  // one 128-sample block; a host call spans several (#1298's design).
  struct limiterState {
    float reduction = 0.f;
  };

  // multibandCompressor processes a MULTICHANNELBUFFER (a std::vector), so
  // its staging is a vector of the most channels, each a block long, built
  // with the handle (inside make()'s exception barrier). A resize within that
  // block never allocates.
  struct multibandState {
    MULTICHANNELBUFFER io =
        MULTICHANNELBUFFER(DSP::multibandCompressor::MAX_CHANNELS, DSP::buffer(BLOCK));
    std::array<float, DSP::multibandCompressor::MAX_BANDS> reduction{};
  };

  // One wrapper type per class; the count is how many host arrays a process
  // call stages. A limiter stages every channel it can take.
  using Limiter = handle<DSP::lookaheadLimiter, DSP::lookaheadLimiter::MAX_CHANNELS, limiterState>;
  using Multiband = handle<DSP::multibandCompressor, 0, multibandState>;
  using GainFader = handle<DSP::gainFader, 1>;
  using Normalize = handle<DSP::normalize, 2>;

  // The constants the header spells as macros.
  static_assert(YSE_DSP_LIMITER_MAX_CHANNELS == DSP::lookaheadLimiter::MAX_CHANNELS,
                "yse_dsp_dynamics.h: YSE_DSP_LIMITER_MAX_CHANNELS drifted");
  static_assert(YSE_DSP_LIMITER_MAX_LOOKAHEAD == DSP::lookaheadLimiter::MAX_LOOKAHEAD,
                "yse_dsp_dynamics.h: YSE_DSP_LIMITER_MAX_LOOKAHEAD drifted");
  static_assert(YSE_DSP_LIMITER_DEFAULT_MAX_LOOKAHEAD ==
                    DSP::lookaheadLimiter::DEFAULT_MAX_LOOKAHEAD,
                "yse_dsp_dynamics.h: YSE_DSP_LIMITER_DEFAULT_MAX_LOOKAHEAD drifted");
  static_assert(YSE_DSP_LIMITER_DEFAULT_LOOKAHEAD == DSP::lookaheadLimiter::DEFAULT_LOOKAHEAD,
                "yse_dsp_dynamics.h: YSE_DSP_LIMITER_DEFAULT_LOOKAHEAD drifted");
  static_assert(YSE_DSP_LIMITER_MAX_RELEASE == DSP::lookaheadLimiter::MAX_RELEASE,
                "yse_dsp_dynamics.h: YSE_DSP_LIMITER_MAX_RELEASE drifted");
  static_assert(YSE_DSP_LIMITER_DC_BLOCK_HZ == DSP::lookaheadLimiter::DC_BLOCK_HZ,
                "yse_dsp_dynamics.h: YSE_DSP_LIMITER_DC_BLOCK_HZ drifted");
  static_assert(YSE_DSP_MULTIBAND_MIN_BANDS == DSP::multibandCompressor::MIN_BANDS,
                "yse_dsp_dynamics.h: YSE_DSP_MULTIBAND_MIN_BANDS drifted");
  static_assert(YSE_DSP_MULTIBAND_MAX_BANDS == DSP::multibandCompressor::MAX_BANDS,
                "yse_dsp_dynamics.h: YSE_DSP_MULTIBAND_MAX_BANDS drifted");
  static_assert(YSE_DSP_MULTIBAND_DEFAULT_BANDS == DSP::multibandCompressor::DEFAULT_BANDS,
                "yse_dsp_dynamics.h: YSE_DSP_MULTIBAND_DEFAULT_BANDS drifted");
  static_assert(YSE_DSP_MULTIBAND_MAX_CHANNELS == DSP::multibandCompressor::MAX_CHANNELS,
                "yse_dsp_dynamics.h: YSE_DSP_MULTIBAND_MAX_CHANNELS drifted");
  static_assert(YSE_DSP_MULTIBAND_MIN_GAIN_DB == DSP::multibandCompressor::MIN_GAIN_DB,
                "yse_dsp_dynamics.h: YSE_DSP_MULTIBAND_MIN_GAIN_DB drifted");
  static_assert(YSE_DSP_MULTIBAND_MAX_GAIN_DB == DSP::multibandCompressor::MAX_GAIN_DB,
                "yse_dsp_dynamics.h: YSE_DSP_MULTIBAND_MAX_GAIN_DB drifted");
  static_assert(YSE_DSP_GAIN_FADER_DEFAULT_SIZE == DSP::gainFader::DEFAULT_SIZE,
                "yse_dsp_dynamics.h: YSE_DSP_GAIN_FADER_DEFAULT_SIZE drifted");
  static_assert(YSE_DSP_GAIN_FADER_DEFAULT_SCALE == DSP::gainFader::DEFAULT_SCALE,
                "yse_dsp_dynamics.h: YSE_DSP_GAIN_FADER_DEFAULT_SCALE drifted");
  static_assert(YSE_DSP_GAIN_FADER_DEFAULT_INCREMENT == DSP::gainFader::DEFAULT_INCREMENT,
                "yse_dsp_dynamics.h: YSE_DSP_GAIN_FADER_DEFAULT_INCREMENT drifted");
  static_assert(YSE_DSP_GAIN_FADER_DEFAULT_TIME == DSP::gainFader::DEFAULT_TIME,
                "yse_dsp_dynamics.h: YSE_DSP_GAIN_FADER_DEFAULT_TIME drifted");
  static_assert(YSE_DSP_GAIN_FADER_MAX_SIZE == DSP::gainFader::MAX_SIZE,
                "yse_dsp_dynamics.h: YSE_DSP_GAIN_FADER_MAX_SIZE drifted");
  static_assert(YSE_DSP_NORMALIZE_DEFAULT_AMPLITUDE == DSP::normalize::DEFAULT_AMPLITUDE,
                "yse_dsp_dynamics.h: YSE_DSP_NORMALIZE_DEFAULT_AMPLITUDE drifted");
  static_assert(YSE_DSP_NORMALIZE_MIN_PEAK == DSP::normalize::MIN_PEAK,
                "yse_dsp_dynamics.h: YSE_DSP_NORMALIZE_MIN_PEAK drifted");

  // ── Helpers ──────────────────────────────────────────────────────────

  // Stage `n` samples of planar host channel `c` at `offset` into `b`: a
  // NULL entry, or a channel past `count`, as silence.
  DSP::buffer& stage_channel(DSP::buffer& b, const float* const* in, unsigned count, unsigned c,
                             unsigned offset, unsigned n) noexcept {
    const float* src = c < count ? in[c] : nullptr;
    if (src != nullptr) return stage(b, src + offset, n);
    b.resize(n);
    std::memset(b.getPtr(), 0, sizeof(float) * n);
    return b;
  }

  // The output entry for channel `c` at `offset`: NULL for a NULL entry or a
  // channel past `count`, which emit() skips.
  float* out_channel(float* const* out, unsigned count, unsigned c, unsigned offset) noexcept {
    float* dst = c < count ? out[c] : nullptr;
    return dst != nullptr ? dst + offset : nullptr;
  }

  // A limiter call that leaves the engine's own report as the bridge's: a
  // frame, a sample, a clear or a change of lookahead.
  template <typename F> void limiter_call(YseDspProcessor* p, F&& f) {
    if (Limiter* h = get<Limiter>(p)) {
      f(h->object);
      h->state.reduction = h->object.gainReduction();
    }
  }

  // A limiter block call over the whole host array: `run(h, offset, count)`
  // processes one engine block, and the deepest reduction is kept.
  template <typename F> unsigned int limit(YseDspProcessor* p, unsigned int length, F&& run) {
    Limiter* h = get<Limiter>(p);
    if (h == nullptr) return 0;
    float deepest = 0.f;
    blocks(length, [&](unsigned o, unsigned n) {
      run(*h, o, n);
      deepest = std::min(deepest, h->object.gainReduction());
    });
    h->state.reduction = deepest;
    return length;
  }
} // namespace

extern "C" {

// ─── lookaheadLimiter ───────────────────────────────────────────────────

YSE_C_API YseDspProcessor* yse_dsp_limiter_create(unsigned int channels,
                                                  unsigned int max_lookahead) {
  return make<Limiter>("yse_dsp_limiter_create", channels, max_lookahead);
}
YSE_C_API unsigned int yse_dsp_limiter_get_channels(YseDspProcessor* p) {
  return query<Limiter>(p, 0u, [](DSP::lookaheadLimiter& f) { return f.channels(); });
}
YSE_C_API unsigned int yse_dsp_limiter_get_max_lookahead(YseDspProcessor* p) {
  return query<Limiter>(p, 0u, [](DSP::lookaheadLimiter& f) { return f.maxLookahead(); });
}
YSE_C_API void yse_dsp_limiter_set_lookahead(YseDspProcessor* p, unsigned int samples) {
  limiter_call(p, [&](DSP::lookaheadLimiter& f) { f.lookahead(samples); });
}
YSE_C_API unsigned int yse_dsp_limiter_get_lookahead(YseDspProcessor* p) {
  return query<Limiter>(p, 0u, [](DSP::lookaheadLimiter& f) { return f.lookahead(); });
}
YSE_C_API unsigned int yse_dsp_limiter_get_latency(YseDspProcessor* p) {
  return query<Limiter>(p, 0u, [](DSP::lookaheadLimiter& f) { return f.latency(); });
}
YSE_C_API void yse_dsp_limiter_set_threshold(YseDspProcessor* p, float db) {
  with<Limiter>(p, [&](DSP::lookaheadLimiter& f) { f.threshold(db); });
}
YSE_C_API float yse_dsp_limiter_get_threshold(YseDspProcessor* p) {
  return query<Limiter>(p, 0.f, [](DSP::lookaheadLimiter& f) { return f.threshold(); });
}
YSE_C_API void yse_dsp_limiter_set_release(YseDspProcessor* p, float ms) {
  with<Limiter>(p, [&](DSP::lookaheadLimiter& f) { f.release(ms); });
}
YSE_C_API float yse_dsp_limiter_get_release(YseDspProcessor* p) {
  return query<Limiter>(p, 0.f, [](DSP::lookaheadLimiter& f) { return f.release(); });
}
YSE_C_API void yse_dsp_limiter_set_preamp(YseDspProcessor* p, float db) {
  with<Limiter>(p, [&](DSP::lookaheadLimiter& f) { f.preamp(db); });
}
YSE_C_API float yse_dsp_limiter_get_preamp(YseDspProcessor* p) {
  return query<Limiter>(p, 0.f, [](DSP::lookaheadLimiter& f) { return f.preamp(); });
}
YSE_C_API void yse_dsp_limiter_set_postamp(YseDspProcessor* p, float db) {
  with<Limiter>(p, [&](DSP::lookaheadLimiter& f) { f.postamp(db); });
}
YSE_C_API float yse_dsp_limiter_get_postamp(YseDspProcessor* p) {
  return query<Limiter>(p, 0.f, [](DSP::lookaheadLimiter& f) { return f.postamp(); });
}
YSE_C_API void yse_dsp_limiter_set_mode(YseDspProcessor* p, YseDspLimiterMode mode) {
  if (!in_enum(mode, YSE_DSP_LIMITER_EXPONENTIAL)) return;
  with<Limiter>(
      p, [&](DSP::lookaheadLimiter& f) { f.mode(static_cast<DSP::lookaheadLimiter::MODE>(mode)); });
}
YSE_C_API YseDspLimiterMode yse_dsp_limiter_get_mode(YseDspProcessor* p) {
  return query<Limiter>(p, YSE_DSP_LIMITER_LINEAR, [](DSP::lookaheadLimiter& f) {
    return static_cast<YseDspLimiterMode>(f.mode());
  });
}
YSE_C_API void yse_dsp_limiter_set_dc_block(YseDspProcessor* p, int on) {
  with<Limiter>(p, [&](DSP::lookaheadLimiter& f) { f.dcBlock(on != 0); });
}
YSE_C_API int yse_dsp_limiter_get_dc_block(YseDspProcessor* p) {
  return query<Limiter>(p, 0, [](DSP::lookaheadLimiter& f) { return f.dcBlock() ? 1 : 0; });
}
YSE_C_API void yse_dsp_limiter_set_bypass(YseDspProcessor* p, int on) {
  with<Limiter>(p, [&](DSP::lookaheadLimiter& f) { f.bypass(on != 0); });
}
YSE_C_API int yse_dsp_limiter_get_bypass(YseDspProcessor* p) {
  return query<Limiter>(p, 0, [](DSP::lookaheadLimiter& f) { return f.bypass() ? 1 : 0; });
}
YSE_C_API void yse_dsp_limiter_clear(YseDspProcessor* p) {
  limiter_call(p, [](DSP::lookaheadLimiter& f) { f.clear(); });
}
YSE_C_API float yse_dsp_limiter_get_gain(YseDspProcessor* p) {
  return query<Limiter>(p, 0.f, [](DSP::lookaheadLimiter& f) { return f.gain(); });
}
YSE_C_API float yse_dsp_limiter_get_gain_reduction(YseDspProcessor* p) {
  Limiter* h = get<Limiter>(p);
  return h != nullptr ? h->state.reduction : 0.f;
}
YSE_C_API unsigned int yse_dsp_limiter_process_frame(YseDspProcessor* p, const float* in,
                                                     float* out) {
  Limiter* h = get<Limiter>(p);
  if (h == nullptr || in == nullptr || out == nullptr) return 0;
  limiter_call(p, [&](DSP::lookaheadLimiter& f) { f.process(in, out); });
  return h->object.channels();
}
YSE_C_API float yse_dsp_limiter_process_sample(YseDspProcessor* p, float in) {
  float out = 0.f;
  limiter_call(p, [&](DSP::lookaheadLimiter& f) { out = f.process(in); });
  return out;
}
YSE_C_API unsigned int yse_dsp_limiter_process(YseDspProcessor* p, const float* in, float* out,
                                               unsigned int length) {
  if (in == nullptr || out == nullptr) return 0;
  return limit(p, length, [&](Limiter& h, unsigned o, unsigned n) {
    emit(h.object(stage(h.scratch[0], in + o, n)), out + o, n);
  });
}
YSE_C_API unsigned int yse_dsp_limiter_process_channels(YseDspProcessor* p, const float* const* in,
                                                        float* const* out, unsigned int count,
                                                        unsigned int length) {
  if (in == nullptr || out == nullptr) return 0;
  std::array<DSP::buffer*, DSP::lookaheadLimiter::MAX_CHANNELS> staged{};
  return limit(p, length, [&](Limiter& h, unsigned o, unsigned n) {
    const unsigned channels = h.object.channels();
    for (unsigned c = 0; c < channels; ++c)
      staged[c] = &stage_channel(h.scratch[c], in, count, c, o, n);
    h.object(staged.data(), channels);
    for (unsigned c = 0; c < channels; ++c)
      emit(h.object.output(c), out_channel(out, count, c, o), n);
  });
}

// ─── multibandCompressor ────────────────────────────────────────────────

YSE_C_API float yse_dsp_multiband_compressor_default_crossover(unsigned int bands,
                                                               unsigned int index) {
  return DSP::multibandCompressor::DefaultCrossover(bands, index);
}
YSE_C_API YseDspProcessor* yse_dsp_multiband_compressor_create(unsigned int bands,
                                                               unsigned int channels) {
  return make<Multiband>("yse_dsp_multiband_compressor_create", bands, channels);
}
YSE_C_API unsigned int yse_dsp_multiband_compressor_get_bands(YseDspProcessor* p) {
  return query<Multiband>(p, 0u, [](DSP::multibandCompressor& f) { return f.bands(); });
}
YSE_C_API unsigned int yse_dsp_multiband_compressor_get_channels(YseDspProcessor* p) {
  return query<Multiband>(p, 0u, [](DSP::multibandCompressor& f) { return f.channels(); });
}
YSE_C_API void yse_dsp_multiband_compressor_set_crossover(YseDspProcessor* p, unsigned int index,
                                                          float hz) {
  with<Multiband>(p, [&](DSP::multibandCompressor& f) { f.crossover(index, hz); });
}
YSE_C_API float yse_dsp_multiband_compressor_get_crossover(YseDspProcessor* p, unsigned int index) {
  return query<Multiband>(p, 0.f, [&](DSP::multibandCompressor& f) { return f.crossover(index); });
}
YSE_C_API void yse_dsp_multiband_compressor_set_drive(YseDspProcessor* p, unsigned int band,
                                                      float db) {
  with<Multiband>(p, [&](DSP::multibandCompressor& f) { f.drive(band, db); });
}
YSE_C_API float yse_dsp_multiband_compressor_get_drive(YseDspProcessor* p, unsigned int band) {
  return query<Multiband>(p, 0.f, [&](DSP::multibandCompressor& f) { return f.drive(band); });
}
YSE_C_API void yse_dsp_multiband_compressor_set_level(YseDspProcessor* p, unsigned int band,
                                                      float db) {
  with<Multiband>(p, [&](DSP::multibandCompressor& f) { f.level(band, db); });
}
YSE_C_API float yse_dsp_multiband_compressor_get_level(YseDspProcessor* p, unsigned int band) {
  return query<Multiband>(p, 0.f, [&](DSP::multibandCompressor& f) { return f.level(band); });
}
YSE_C_API void yse_dsp_multiband_compressor_set_output(YseDspProcessor* p, float db) {
  with<Multiband>(p, [&](DSP::multibandCompressor& f) { f.output(db); });
}
YSE_C_API float yse_dsp_multiband_compressor_get_output(YseDspProcessor* p) {
  return query<Multiband>(p, 0.f, [](DSP::multibandCompressor& f) { return f.output(); });
}
YSE_C_API void yse_dsp_multiband_compressor_set_threshold(YseDspProcessor* p, unsigned int band,
                                                          float db) {
  with<Multiband>(p, [&](DSP::multibandCompressor& f) { f.threshold(band, db); });
}
YSE_C_API float yse_dsp_multiband_compressor_get_threshold(YseDspProcessor* p, unsigned int band) {
  return query<Multiband>(p, 0.f, [&](DSP::multibandCompressor& f) { return f.threshold(band); });
}
YSE_C_API void yse_dsp_multiband_compressor_set_ratio(YseDspProcessor* p, unsigned int band,
                                                      float ratio) {
  with<Multiband>(p, [&](DSP::multibandCompressor& f) { f.ratio(band, ratio); });
}
YSE_C_API float yse_dsp_multiband_compressor_get_ratio(YseDspProcessor* p, unsigned int band) {
  return query<Multiband>(p, 0.f, [&](DSP::multibandCompressor& f) { return f.ratio(band); });
}
YSE_C_API void yse_dsp_multiband_compressor_set_attack(YseDspProcessor* p, unsigned int band,
                                                       float ms) {
  with<Multiband>(p, [&](DSP::multibandCompressor& f) { f.attack(band, ms); });
}
YSE_C_API float yse_dsp_multiband_compressor_get_attack(YseDspProcessor* p, unsigned int band) {
  return query<Multiband>(p, 0.f, [&](DSP::multibandCompressor& f) { return f.attack(band); });
}
YSE_C_API void yse_dsp_multiband_compressor_set_release(YseDspProcessor* p, unsigned int band,
                                                        float ms) {
  with<Multiband>(p, [&](DSP::multibandCompressor& f) { f.release(band, ms); });
}
YSE_C_API float yse_dsp_multiband_compressor_get_release(YseDspProcessor* p, unsigned int band) {
  return query<Multiband>(p, 0.f, [&](DSP::multibandCompressor& f) { return f.release(band); });
}
YSE_C_API void yse_dsp_multiband_compressor_set_makeup(YseDspProcessor* p, unsigned int band,
                                                       float db) {
  with<Multiband>(p, [&](DSP::multibandCompressor& f) { f.makeup(band, db); });
}
YSE_C_API float yse_dsp_multiband_compressor_get_makeup(YseDspProcessor* p, unsigned int band) {
  return query<Multiband>(p, 0.f, [&](DSP::multibandCompressor& f) { return f.makeup(band); });
}
YSE_C_API void yse_dsp_multiband_compressor_set_detector(YseDspProcessor* p,
                                                         YseCompressorDetector detector) {
  if (!in_enum(detector, YSE_COMPRESSOR_DETECT_RMS)) return;
  with<Multiband>(p, [&](DSP::multibandCompressor& f) {
    f.detector(static_cast<DSP::MODULES::compressorDetector>(detector));
  });
}
YSE_C_API YseCompressorDetector yse_dsp_multiband_compressor_get_detector(YseDspProcessor* p) {
  return query<Multiband>(p, YSE_COMPRESSOR_DETECT_PEAK, [](DSP::multibandCompressor& f) {
    return static_cast<YseCompressorDetector>(f.detector());
  });
}
YSE_C_API void yse_dsp_multiband_compressor_set_bypass(YseDspProcessor* p, int on) {
  with<Multiband>(p, [&](DSP::multibandCompressor& f) { f.bypass(on != 0); });
}
YSE_C_API int yse_dsp_multiband_compressor_get_bypass(YseDspProcessor* p) {
  return query<Multiband>(p, 0, [](DSP::multibandCompressor& f) { return f.bypass() ? 1 : 0; });
}
YSE_C_API float yse_dsp_multiband_compressor_get_gain_reduction(YseDspProcessor* p,
                                                                unsigned int band) {
  Multiband* h = get<Multiband>(p);
  if (h == nullptr || band >= h->object.bands()) return 0.f;
  return h->state.reduction[band];
}
YSE_C_API unsigned int yse_dsp_multiband_compressor_get_band(YseDspProcessor* p, unsigned int band,
                                                             unsigned int channel, float* out,
                                                             unsigned int capacity) {
  DSP::multibandCompressor* f = object<Multiband>(p);
  if (f == nullptr || band >= f->bands() || channel >= f->channels()) return 0;
  DSP::buffer& b = f->band(band, channel);
  const unsigned size = b.getLength();
  if (out != nullptr) std::memcpy(out, b.getPtr(), sizeof(float) * std::min(size, capacity));
  return size;
}
YSE_C_API unsigned int yse_dsp_multiband_compressor_process(YseDspProcessor* p,
                                                            const float* const* in,
                                                            float* const* out, unsigned int count,
                                                            unsigned int length) {
  if (in == nullptr || out == nullptr) return 0;
  Multiband* h = get<Multiband>(p);
  if (h == nullptr) return 0;
  const unsigned channels = h->object.channels();
  const unsigned bands = h->object.bands();
  auto& deepest = h->state.reduction;
  deepest.fill(0.f);
  blocks(length, [&](unsigned o, unsigned n) {
    for (unsigned c = 0; c < channels; ++c)
      stage_channel(h->state.io[c], in, count, c, o, n);
    h->object.process(h->state.io);
    for (unsigned b = 0; b < bands; ++b)
      deepest[b] = std::min(deepest[b], h->object.gainReduction(b));
    for (unsigned c = 0; c < channels; ++c)
      emit(h->state.io[c], out_channel(out, count, c, o), n);
  });
  return length;
}

// ─── gainFader ──────────────────────────────────────────────────────────

YSE_C_API float yse_dsp_gain_fader_gain(int position, int size, float scale, float increment) {
  return DSP::gainFader::Gain(position, size, scale, increment);
}
YSE_C_API int yse_dsp_gain_fader_position(float position, int size) {
  return DSP::gainFader::Position(position, size);
}
YSE_C_API int yse_dsp_gain_fader_size(float steps) {
  return DSP::gainFader::Size(steps);
}
YSE_C_API YseDspProcessor* yse_dsp_gain_fader_create(void) {
  return make<GainFader>("yse_dsp_gain_fader_create");
}
YSE_C_API void yse_dsp_gain_fader_set_position(YseDspProcessor* p, float position) {
  with<GainFader>(p, [&](DSP::gainFader& f) { f.position(position); });
}
YSE_C_API int yse_dsp_gain_fader_get_position(YseDspProcessor* p) {
  return query<GainFader>(p, 0, [](DSP::gainFader& f) { return f.position(); });
}
YSE_C_API void yse_dsp_gain_fader_set_size(YseDspProcessor* p, float steps) {
  with<GainFader>(p, [&](DSP::gainFader& f) { f.size(steps); });
}
YSE_C_API int yse_dsp_gain_fader_get_size(YseDspProcessor* p) {
  return query<GainFader>(p, 0, [](DSP::gainFader& f) { return f.size(); });
}
YSE_C_API void yse_dsp_gain_fader_set_scale(YseDspProcessor* p, float value) {
  with<GainFader>(p, [&](DSP::gainFader& f) { f.scale(value); });
}
YSE_C_API float yse_dsp_gain_fader_get_scale(YseDspProcessor* p) {
  return query<GainFader>(p, 0.f, [](DSP::gainFader& f) { return f.scale(); });
}
YSE_C_API void yse_dsp_gain_fader_set_increment(YseDspProcessor* p, float value) {
  with<GainFader>(p, [&](DSP::gainFader& f) { f.increment(value); });
}
YSE_C_API float yse_dsp_gain_fader_get_increment(YseDspProcessor* p) {
  return query<GainFader>(p, 0.f, [](DSP::gainFader& f) { return f.increment(); });
}
YSE_C_API void yse_dsp_gain_fader_set_time(YseDspProcessor* p, float ms) {
  with<GainFader>(p, [&](DSP::gainFader& f) { f.time(ms); });
}
YSE_C_API float yse_dsp_gain_fader_get_time(YseDspProcessor* p) {
  return query<GainFader>(p, 0.f, [](DSP::gainFader& f) { return f.time(); });
}
YSE_C_API float yse_dsp_gain_fader_get_gain(YseDspProcessor* p) {
  return query<GainFader>(p, 0.f, [](DSP::gainFader& f) { return f.gain(); });
}
YSE_C_API float yse_dsp_gain_fader_get_value(YseDspProcessor* p) {
  return query<GainFader>(p, 0.f, [](DSP::gainFader& f) { return f.value(); });
}
YSE_C_API unsigned int yse_dsp_gain_fader_process(YseDspProcessor* p, const float* in, float* out,
                                                  unsigned int length) {
  return plain<GainFader>(p, in, out, length);
}

// ─── normalize ──────────────────────────────────────────────────────────

YSE_C_API YseDspProcessor* yse_dsp_normalize_create(void) {
  return make<Normalize>("yse_dsp_normalize_create");
}
YSE_C_API void yse_dsp_normalize_set_amplitude(YseDspProcessor* p, float value) {
  with<Normalize>(p, [&](DSP::normalize& f) { f.amplitude(value); });
}
YSE_C_API float yse_dsp_normalize_get_amplitude(YseDspProcessor* p) {
  return query<Normalize>(p, 0.f, [](DSP::normalize& f) { return f.amplitude(); });
}
YSE_C_API void yse_dsp_normalize_set_peak(YseDspProcessor* p, float value) {
  with<Normalize>(p, [&](DSP::normalize& f) { f.peak(value); });
}
YSE_C_API float yse_dsp_normalize_get_peak(YseDspProcessor* p) {
  return query<Normalize>(p, 0.f, [](DSP::normalize& f) { return f.peak(); });
}
YSE_C_API void yse_dsp_normalize_reset(YseDspProcessor* p) {
  with<Normalize>(p, [](DSP::normalize& f) { f.reset(); });
}
YSE_C_API float yse_dsp_normalize_process_sample(YseDspProcessor* p, float in) {
  return one<Normalize>(p, in);
}
YSE_C_API unsigned int yse_dsp_normalize_process(YseDspProcessor* p, const float* in, float* out,
                                                 unsigned int length) {
  return plain<Normalize>(p, in, out, length);
}
YSE_C_API unsigned int yse_dsp_normalize_process_signal(YseDspProcessor* p, const float* in,
                                                        const float* amplitude, float* out,
                                                        unsigned int length) {
  return paired<Normalize>(p, in, amplitude, out, length);
}

} // extern "C"
