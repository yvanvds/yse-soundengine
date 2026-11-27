#include "yse_c/yse_dsp_delay.h"
#include "yse_dsp_processor_internal.hpp"

#include "../dsp/delay/comb.hpp"
#include "../dsp/delay/delayLine.hpp"
#include "../dsp/delay/delayTap.hpp"
#include "../dsp/delay/pitchShifter.hpp"
#include "../dsp/delay/retune.hpp"
#include "../dsp/delay/sampleDelay.hpp"
#include "../dsp/modules/frequencyShifter.hpp"
#include "../music/scale/scaleInterface.hpp"

#include <cmath>
#include <limits>

namespace {
  namespace DSP = YSE::DSP;
  using yse_c::processor::at;
  using yse_c::processor::BLOCK;
  using yse_c::processor::drive;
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
  using yse_c::processor::set_list;
  using yse_c::processor::stage;
  using yse_c::processor::with;

  // One wrapper type per class; the count is how many host arrays a process
  // call stages. A tuning processes nothing.
  using Comb = handle<DSP::comb, 6>;
  using DelayLine = handle<DSP::delayLine, 1>;
  using DelayTap = handle<DSP::delayTap, 1>;
  using SampleDelay = handle<DSP::sampleDelay, 2>;
  using PitchShifter = handle<DSP::pitchShifter, 2>;
  using Tuning = handle<DSP::tuning, 0>;
  using Retune = handle<DSP::retune, 3>;
  using FrequencyShifter = handle<DSP::frequencyShifter, 2>;

  // The constants the header spells as macros.
  static_assert(YSE_DSP_COMB_HIGHEST_SAMPLERATE == DSP::comb::HIGHEST_SAMPLERATE,
                "yse_dsp_delay.h: YSE_DSP_COMB_HIGHEST_SAMPLERATE drifted");
  static_assert(YSE_DSP_COMB_DEFAULT_MAXIMUM_DELAY == DSP::comb::DEFAULT_MAXIMUM_DELAY,
                "yse_dsp_delay.h: YSE_DSP_COMB_DEFAULT_MAXIMUM_DELAY drifted");
  static_assert(YSE_DSP_COMB_MAX_MAXIMUM_DELAY == DSP::comb::MAX_MAXIMUM_DELAY,
                "yse_dsp_delay.h: YSE_DSP_COMB_MAX_MAXIMUM_DELAY drifted");
  static_assert(YSE_DSP_DELAY_LINE_BLOCK == YSE::STANDARD_BUFFERSIZE,
                "yse_dsp_delay.h: YSE_DSP_DELAY_LINE_BLOCK drifted");
  static_assert(YSE_DSP_DELAY_LINE_HIGHEST_SAMPLERATE == DSP::delayLine::HIGHEST_SAMPLERATE,
                "yse_dsp_delay.h: YSE_DSP_DELAY_LINE_HIGHEST_SAMPLERATE drifted");
  static_assert(YSE_DSP_SAMPLE_DELAY_DEFAULT_MEMORY == DSP::sampleDelay::DEFAULT_MEMORY,
                "yse_dsp_delay.h: YSE_DSP_SAMPLE_DELAY_DEFAULT_MEMORY drifted");
  static_assert(YSE_DSP_SAMPLE_DELAY_MAX_MEMORY == DSP::sampleDelay::MAX_MEMORY,
                "yse_dsp_delay.h: YSE_DSP_SAMPLE_DELAY_MAX_MEMORY drifted");
  static_assert(YSE_DSP_PITCH_SHIFTER_MINIMUM_RATIO == DSP::pitchShifter::MINIMUM_RATIO,
                "yse_dsp_delay.h: YSE_DSP_PITCH_SHIFTER_MINIMUM_RATIO drifted");
  static_assert(YSE_DSP_PITCH_SHIFTER_MAXIMUM_RATIO == DSP::pitchShifter::MAXIMUM_RATIO,
                "yse_dsp_delay.h: YSE_DSP_PITCH_SHIFTER_MAXIMUM_RATIO drifted");
  static_assert(YSE_DSP_PITCH_SHIFTER_BASIC_GRAIN == DSP::pitchShifter::BASIC_GRAIN,
                "yse_dsp_delay.h: YSE_DSP_PITCH_SHIFTER_BASIC_GRAIN drifted");
  static_assert(YSE_DSP_PITCH_SHIFTER_GOOD_GRAIN == DSP::pitchShifter::GOOD_GRAIN,
                "yse_dsp_delay.h: YSE_DSP_PITCH_SHIFTER_GOOD_GRAIN drifted");
  static_assert(YSE_DSP_TUNING_MAX_NOTES == DSP::tuning::MAX_NOTES,
                "yse_dsp_delay.h: YSE_DSP_TUNING_MAX_NOTES drifted");
  static_assert(YSE_DSP_RETUNE_DEFAULT_PERIOD == DSP::retune::DEFAULT_PERIOD,
                "yse_dsp_delay.h: YSE_DSP_RETUNE_DEFAULT_PERIOD drifted");
  static_assert(YSE_DSP_RETUNE_CHUNK == DSP::retune::CHUNK,
                "yse_dsp_delay.h: YSE_DSP_RETUNE_CHUNK drifted");
  static_assert(YSE_DSP_RETUNE_DEFAULT_AMBIENCE == DSP::retune::DEFAULT_AMBIENCE,
                "yse_dsp_delay.h: YSE_DSP_RETUNE_DEFAULT_AMBIENCE drifted");
  // A tuning's enabled mask crosses as unsigned long long, the engine's U64.
  static_assert(sizeof(unsigned long long) == sizeof(U64),
                "yse_dsp_delay.h: an enabled mask must be the engine's U64");

  // ── Helpers ──────────────────────────────────────────────────────────

  // A quality crossing the ABI: one outside the enum is BASIC for a
  // constructor (the engine stores it unchecked).
  DSP::pitchShifter::QUALITY quality_of(YseDspPitchQuality q) noexcept {
    return in_enum(q, YSE_DSP_PITCH_BEST) ? static_cast<DSP::pitchShifter::QUALITY>(q)
                                          : DSP::pitchShifter::BASIC;
  }

  // A line or tap call takes one engine block: a longer one is refused.
  bool one_block(unsigned int length) noexcept {
    return length <= BLOCK;
  }
} // namespace

extern "C" {

// ─── comb ───────────────────────────────────────────────────────────────

YSE_C_API YseDspProcessor* yse_dsp_comb_create(float maximum_delay_ms,
                                               unsigned int highest_sample_rate) {
  return make<Comb>("yse_dsp_comb_create", maximum_delay_ms, highest_sample_rate);
}
YSE_C_API void yse_dsp_comb_set_delay(YseDspProcessor* p, float ms) {
  with<Comb>(p, [&](DSP::comb& f) { f.delay(ms); });
}
YSE_C_API void yse_dsp_comb_set_feedforward_delay(YseDspProcessor* p, float ms) {
  with<Comb>(p, [&](DSP::comb& f) { f.feedforwardDelay(ms); });
}
YSE_C_API float yse_dsp_comb_get_feedforward_delay(YseDspProcessor* p) {
  return query<Comb>(p, 0.f, [](DSP::comb& f) { return f.feedforwardDelay(); });
}
YSE_C_API void yse_dsp_comb_set_feedback_delay(YseDspProcessor* p, float ms) {
  with<Comb>(p, [&](DSP::comb& f) { f.feedbackDelay(ms); });
}
YSE_C_API float yse_dsp_comb_get_feedback_delay(YseDspProcessor* p) {
  return query<Comb>(p, 0.f, [](DSP::comb& f) { return f.feedbackDelay(); });
}
YSE_C_API void yse_dsp_comb_set_gain(YseDspProcessor* p, float value) {
  with<Comb>(p, [&](DSP::comb& f) { f.gain(value); });
}
YSE_C_API float yse_dsp_comb_get_gain(YseDspProcessor* p) {
  return query<Comb>(p, 0.f, [](DSP::comb& f) { return f.gain(); });
}
YSE_C_API void yse_dsp_comb_set_feedforward(YseDspProcessor* p, float value) {
  with<Comb>(p, [&](DSP::comb& f) { f.feedforward(value); });
}
YSE_C_API float yse_dsp_comb_get_feedforward(YseDspProcessor* p) {
  return query<Comb>(p, 0.f, [](DSP::comb& f) { return f.feedforward(); });
}
YSE_C_API void yse_dsp_comb_set_feedback(YseDspProcessor* p, float value) {
  with<Comb>(p, [&](DSP::comb& f) { f.feedback(value); });
}
YSE_C_API float yse_dsp_comb_get_feedback(YseDspProcessor* p) {
  return query<Comb>(p, 0.f, [](DSP::comb& f) { return f.feedback(); });
}
YSE_C_API void yse_dsp_comb_clear(YseDspProcessor* p) {
  with<Comb>(p, [](DSP::comb& f) { f.clear(); });
}
YSE_C_API float yse_dsp_comb_get_maximum_delay(YseDspProcessor* p) {
  return query<Comb>(p, 0.f, [](DSP::comb& f) { return f.maximumDelay(); });
}
YSE_C_API float yse_dsp_comb_get_capacity(YseDspProcessor* p) {
  return query<Comb>(p, 0.f, [](DSP::comb& f) { return f.capacity(); });
}
YSE_C_API float yse_dsp_comb_get_feedforward_samples(YseDspProcessor* p) {
  return query<Comb>(p, 0.f, [](DSP::comb& f) { return f.feedforwardSamples(); });
}
YSE_C_API float yse_dsp_comb_get_feedback_samples(YseDspProcessor* p) {
  return query<Comb>(p, 0.f, [](DSP::comb& f) { return f.feedbackSamples(); });
}
YSE_C_API float yse_dsp_comb_process_sample(YseDspProcessor* p, float in) {
  return one<Comb>(p, in);
}
YSE_C_API unsigned int yse_dsp_comb_process(YseDspProcessor* p, const float* in, float* out,
                                            unsigned int length) {
  return plain<Comb>(p, in, out, length);
}
YSE_C_API unsigned int yse_dsp_comb_process_signals(YseDspProcessor* p, const float* in,
                                                    const float* delay, const float* gain,
                                                    const float* feedforward, const float* feedback,
                                                    float* out, unsigned int length) {
  if (in == nullptr || delay == nullptr || gain == nullptr || feedforward == nullptr ||
      feedback == nullptr || out == nullptr)
    return 0;
  return drive<Comb>(p, length, [&](Comb& h, unsigned o, unsigned n) {
    emit(h.object(stage(h.scratch[0], in + o, n), stage(h.scratch[1], delay + o, n),
                  stage(h.scratch[2], gain + o, n), stage(h.scratch[3], feedforward + o, n),
                  stage(h.scratch[4], feedback + o, n)),
         out + o, n);
  });
}
YSE_C_API unsigned int yse_dsp_comb_process_teeth(YseDspProcessor* p, const float* in,
                                                  const float* feedforward_delay,
                                                  const float* feedback_delay, const float* gain,
                                                  const float* feedforward, const float* feedback,
                                                  float* out, unsigned int length) {
  if (in == nullptr || feedforward_delay == nullptr || feedback_delay == nullptr ||
      gain == nullptr || feedforward == nullptr || feedback == nullptr || out == nullptr)
    return 0;
  return drive<Comb>(p, length, [&](Comb& h, unsigned o, unsigned n) {
    emit(h.object(stage(h.scratch[0], in + o, n), stage(h.scratch[1], feedforward_delay + o, n),
                  stage(h.scratch[2], feedback_delay + o, n), stage(h.scratch[3], gain + o, n),
                  stage(h.scratch[4], feedforward + o, n), stage(h.scratch[5], feedback + o, n)),
         out + o, n);
  });
}

// ─── delayLine ──────────────────────────────────────────────────────────

YSE_C_API YseDspProcessor* yse_dsp_delay_line_create(float maximum_delay_ms,
                                                     unsigned int highest_sample_rate) {
  // The engine turns the delay into a sample count with a plain cast, which
  // a NaN, an infinity or a count past UInt would make undefined. Refuse
  // those here, before anything is allocated.
  if (!std::isfinite(maximum_delay_ms)) {
    yse_c::set_last_error("yse_dsp_delay_line_create: the maximum delay is not a finite number");
    return nullptr;
  }
  const double rate = highest_sample_rate == 0
                          ? static_cast<double>(DSP::delayLine::HIGHEST_SAMPLERATE)
                          : static_cast<double>(highest_sample_rate);
  const double samples = std::ceil(static_cast<double>(maximum_delay_ms) * 0.001 * rate);
  if (samples > static_cast<double>(std::numeric_limits<UInt>::max()) / 2.0) {
    yse_c::set_last_error("yse_dsp_delay_line_create: the line is too long to address");
    return nullptr;
  }
  return make<DelayLine>("yse_dsp_delay_line_create", maximum_delay_ms, highest_sample_rate);
}
YSE_C_API void yse_dsp_delay_line_set_maximum_delay(YseDspProcessor* p, float ms) {
  with<DelayLine>(p, [&](DSP::delayLine& f) { f.maximumDelay(ms); });
}
YSE_C_API float yse_dsp_delay_line_get_maximum_delay(YseDspProcessor* p) {
  return query<DelayLine>(p, 0.f, [](DSP::delayLine& f) { return f.maximumDelay(); });
}
YSE_C_API float yse_dsp_delay_line_get_capacity(YseDspProcessor* p) {
  return query<DelayLine>(p, 0.f, [](DSP::delayLine& f) { return f.capacity(); });
}
YSE_C_API void yse_dsp_delay_line_begin_block(YseDspProcessor* p) {
  with<DelayLine>(p, [](DSP::delayLine& f) { f.beginBlock(); });
}
YSE_C_API unsigned int yse_dsp_delay_line_write(YseDspProcessor* p, const float* in,
                                                unsigned int length) {
  DelayLine* h = get<DelayLine>(p);
  if (h == nullptr || in == nullptr || !one_block(length)) return 0;
  h->object.write(stage(h->scratch[0], in, length));
  return length;
}
YSE_C_API void yse_dsp_delay_line_clear(YseDspProcessor* p) {
  with<DelayLine>(p, [](DSP::delayLine& f) { f.clear(); });
}
YSE_C_API void yse_dsp_delay_line_set_frozen(YseDspProcessor* p, int on) {
  with<DelayLine>(p, [&](DSP::delayLine& f) { f.freeze(on != 0); });
}
YSE_C_API int yse_dsp_delay_line_is_frozen(YseDspProcessor* p) {
  return query<DelayLine>(p, 0, [](DSP::delayLine& f) { return f.frozen() ? 1 : 0; });
}

// ─── delayTap ───────────────────────────────────────────────────────────

YSE_C_API YseDspProcessor* yse_dsp_delay_tap_create(void) {
  return make<DelayTap>("yse_dsp_delay_tap_create");
}
YSE_C_API unsigned int yse_dsp_delay_tap_process(YseDspProcessor* tap, YseDspProcessor* line,
                                                 float delay_ms, float* out, unsigned int length) {
  DelayTap* h = get<DelayTap>(tap);
  DSP::delayLine* l = object<DelayLine>(line);
  if (h == nullptr || l == nullptr || out == nullptr || !one_block(length)) return 0;
  emit(h->object(*l, delay_ms, length), out, length);
  return length;
}
YSE_C_API unsigned int yse_dsp_delay_tap_process_signal(YseDspProcessor* tap, YseDspProcessor* line,
                                                        const float* delay_ms, float* out,
                                                        unsigned int length) {
  DelayTap* h = get<DelayTap>(tap);
  DSP::delayLine* l = object<DelayLine>(line);
  if (h == nullptr || l == nullptr || delay_ms == nullptr || out == nullptr || !one_block(length))
    return 0;
  emit(h->object(*l, stage(h->scratch[0], delay_ms, length)), out, length);
  return length;
}

// ─── sampleDelay ────────────────────────────────────────────────────────

YSE_C_API YseDspProcessor* yse_dsp_sample_delay_create(unsigned int memory_samples) {
  return make<SampleDelay>("yse_dsp_sample_delay_create", memory_samples);
}
YSE_C_API unsigned int yse_dsp_sample_delay_get_memory(YseDspProcessor* p) {
  return query<SampleDelay>(p, 0u, [](DSP::sampleDelay& f) { return f.memory(); });
}
YSE_C_API void yse_dsp_sample_delay_set_maximum_delay(YseDspProcessor* p, unsigned int samples) {
  with<SampleDelay>(p, [&](DSP::sampleDelay& f) { f.maximumDelay(samples); });
}
YSE_C_API unsigned int yse_dsp_sample_delay_get_maximum_delay(YseDspProcessor* p) {
  return query<SampleDelay>(p, 0u, [](DSP::sampleDelay& f) { return f.maximumDelay(); });
}
YSE_C_API void yse_dsp_sample_delay_set_delay(YseDspProcessor* p, float samples) {
  with<SampleDelay>(p, [&](DSP::sampleDelay& f) { f.delay(samples); });
}
YSE_C_API void yse_dsp_sample_delay_set_delay_ms(YseDspProcessor* p, float ms) {
  with<SampleDelay>(p, [&](DSP::sampleDelay& f) { f.delayMs(ms); });
}
YSE_C_API float yse_dsp_sample_delay_get_delay(YseDspProcessor* p) {
  return query<SampleDelay>(p, 0.f, [](DSP::sampleDelay& f) { return f.delay(); });
}
YSE_C_API int yse_dsp_sample_delay_is_delay_ms(YseDspProcessor* p) {
  return query<SampleDelay>(p, 0, [](DSP::sampleDelay& f) { return f.delayInMs() ? 1 : 0; });
}
YSE_C_API unsigned int yse_dsp_sample_delay_get_delay_samples(YseDspProcessor* p) {
  return query<SampleDelay>(p, 0u, [](DSP::sampleDelay& f) { return f.delaySamples(); });
}
YSE_C_API void yse_dsp_sample_delay_set_ramp(YseDspProcessor* p, float ms) {
  with<SampleDelay>(p, [&](DSP::sampleDelay& f) { f.ramp(ms); });
}
YSE_C_API float yse_dsp_sample_delay_get_ramp(YseDspProcessor* p) {
  return query<SampleDelay>(p, 0.f, [](DSP::sampleDelay& f) { return f.ramp(); });
}
YSE_C_API int yse_dsp_sample_delay_is_ramping(YseDspProcessor* p) {
  return query<SampleDelay>(p, 0, [](DSP::sampleDelay& f) { return f.ramping() ? 1 : 0; });
}
YSE_C_API void yse_dsp_sample_delay_clear(YseDspProcessor* p) {
  with<SampleDelay>(p, [](DSP::sampleDelay& f) { f.clear(); });
}
YSE_C_API float yse_dsp_sample_delay_process_sample(YseDspProcessor* p, float in) {
  return one<SampleDelay>(p, in);
}
YSE_C_API unsigned int yse_dsp_sample_delay_process(YseDspProcessor* p, const float* in, float* out,
                                                    unsigned int length) {
  return plain<SampleDelay>(p, in, out, length);
}
YSE_C_API unsigned int yse_dsp_sample_delay_process_signal(YseDspProcessor* p, const float* in,
                                                           const float* delay, float* out,
                                                           unsigned int length) {
  return paired<SampleDelay>(p, in, delay, out, length);
}

// ─── pitchShifter ───────────────────────────────────────────────────────

YSE_C_API float yse_dsp_pitch_shifter_cents_to_ratio(float cents) {
  return DSP::pitchShifter::centsToRatio(cents);
}
YSE_C_API YseDspProcessor* yse_dsp_pitch_shifter_create(YseDspPitchQuality quality) {
  return make<PitchShifter>("yse_dsp_pitch_shifter_create", quality_of(quality));
}
YSE_C_API void yse_dsp_pitch_shifter_set_ratio(YseDspProcessor* p, float ratio) {
  with<PitchShifter>(p, [&](DSP::pitchShifter& f) { f.ratio(ratio); });
}
YSE_C_API float yse_dsp_pitch_shifter_get_ratio(YseDspProcessor* p) {
  return query<PitchShifter>(p, 0.f, [](DSP::pitchShifter& f) { return f.ratio(); });
}
YSE_C_API void yse_dsp_pitch_shifter_set_cents(YseDspProcessor* p, float cents) {
  with<PitchShifter>(p, [&](DSP::pitchShifter& f) { f.cents(cents); });
}
YSE_C_API float yse_dsp_pitch_shifter_get_cents(YseDspProcessor* p) {
  return query<PitchShifter>(p, 0.f, [](DSP::pitchShifter& f) { return f.cents(); });
}
YSE_C_API void yse_dsp_pitch_shifter_set_uses_cents(YseDspProcessor* p, int on) {
  with<PitchShifter>(p, [&](DSP::pitchShifter& f) { f.usesCents(on != 0); });
}
YSE_C_API int yse_dsp_pitch_shifter_get_uses_cents(YseDspProcessor* p) {
  return query<PitchShifter>(p, 0, [](DSP::pitchShifter& f) { return f.usesCents() ? 1 : 0; });
}
YSE_C_API void yse_dsp_pitch_shifter_set_quality(YseDspProcessor* p, YseDspPitchQuality quality) {
  if (!in_enum(quality, YSE_DSP_PITCH_BEST)) return;
  with<PitchShifter>(p, [&](DSP::pitchShifter& f) {
    f.quality(static_cast<DSP::pitchShifter::QUALITY>(quality));
  });
}
YSE_C_API YseDspPitchQuality yse_dsp_pitch_shifter_get_quality(YseDspProcessor* p) {
  return query<PitchShifter>(p, YSE_DSP_PITCH_BASIC, [](DSP::pitchShifter& f) {
    return static_cast<YseDspPitchQuality>(f.quality());
  });
}
YSE_C_API void yse_dsp_pitch_shifter_set_constant_latency(YseDspProcessor* p, int on) {
  with<PitchShifter>(p, [&](DSP::pitchShifter& f) { f.constantLatency(on != 0); });
}
YSE_C_API int yse_dsp_pitch_shifter_get_constant_latency(YseDspProcessor* p) {
  return query<PitchShifter>(p, 0,
                             [](DSP::pitchShifter& f) { return f.constantLatency() ? 1 : 0; });
}
YSE_C_API void yse_dsp_pitch_shifter_set_enabled(YseDspProcessor* p, int on) {
  with<PitchShifter>(p, [&](DSP::pitchShifter& f) { f.enabled(on != 0); });
}
YSE_C_API int yse_dsp_pitch_shifter_is_enabled(YseDspProcessor* p) {
  return query<PitchShifter>(p, 0, [](DSP::pitchShifter& f) { return f.enabled() ? 1 : 0; });
}
YSE_C_API unsigned int yse_dsp_pitch_shifter_get_latency(YseDspProcessor* p) {
  return query<PitchShifter>(p, 0u, [](DSP::pitchShifter& f) { return f.latency(); });
}
YSE_C_API void yse_dsp_pitch_shifter_reset(YseDspProcessor* p) {
  with<PitchShifter>(p, [](DSP::pitchShifter& f) { f.reset(); });
}
YSE_C_API unsigned int yse_dsp_pitch_shifter_process(YseDspProcessor* p, const float* in,
                                                     float* out, unsigned int length) {
  return plain<PitchShifter>(p, in, out, length);
}
YSE_C_API unsigned int yse_dsp_pitch_shifter_process_shift(YseDspProcessor* p, const float* in,
                                                           const float* shift, float* out,
                                                           unsigned int length) {
  return paired<PitchShifter>(p, in, shift, out, length);
}

// ─── tuning ─────────────────────────────────────────────────────────────

YSE_C_API float yse_dsp_tuning_ratio_to_cents(float ratio) {
  return DSP::tuning::ratioToCents(ratio);
}
YSE_C_API YseDspProcessor* yse_dsp_tuning_create(void) {
  return make<Tuning>("yse_dsp_tuning_create");
}
YSE_C_API void yse_dsp_tuning_set_standard_pitch(YseDspProcessor* p, float hz) {
  with<Tuning>(p, [&](DSP::tuning& f) { f.standardPitch(hz); });
}
YSE_C_API float yse_dsp_tuning_get_standard_pitch(YseDspProcessor* p) {
  return query<Tuning>(p, 0.f, [](DSP::tuning& f) { return f.standardPitch(); });
}
YSE_C_API void yse_dsp_tuning_chromatic(YseDspProcessor* p) {
  with<Tuning>(p, [](DSP::tuning& f) { f.chromatic(); });
}
YSE_C_API int yse_dsp_tuning_set_notes(YseDspProcessor* p, const float* cents, unsigned int count) {
  return set_list<Tuning>(p, cents, count, [&](DSP::tuning& f) { f.notes(cents, count); });
}
YSE_C_API unsigned int yse_dsp_tuning_get_size(YseDspProcessor* p) {
  return query<Tuning>(p, 0u, [](DSP::tuning& f) { return f.size(); });
}
YSE_C_API float yse_dsp_tuning_get_note(YseDspProcessor* p, unsigned int index) {
  return query<Tuning>(p, 0.f, [&](DSP::tuning& f) { return f.note(index); });
}
YSE_C_API void yse_dsp_tuning_set_base(YseDspProcessor* p, int semitone) {
  with<Tuning>(p, [&](DSP::tuning& f) { f.base(semitone); });
}
YSE_C_API int yse_dsp_tuning_get_base(YseDspProcessor* p) {
  return query<Tuning>(p, 0, [](DSP::tuning& f) { return f.base(); });
}
YSE_C_API void yse_dsp_tuning_set_enabled(YseDspProcessor* p, unsigned long long mask) {
  with<Tuning>(p, [&](DSP::tuning& f) { f.enabled(static_cast<U64>(mask)); });
}
YSE_C_API unsigned long long yse_dsp_tuning_get_enabled(YseDspProcessor* p) {
  return query<Tuning>(p, 0ull, [](DSP::tuning& f) { return f.enabled(); });
}
YSE_C_API void yse_dsp_tuning_enable(YseDspProcessor* p, unsigned int index, int on) {
  with<Tuning>(p, [&](DSP::tuning& f) { f.enable(index, on != 0); });
}
YSE_C_API int yse_dsp_tuning_is_enabled(YseDspProcessor* p, unsigned int index) {
  return query<Tuning>(p, 0, [&](DSP::tuning& f) { return f.isEnabled(index) ? 1 : 0; });
}
YSE_C_API void yse_dsp_tuning_enable_all(YseDspProcessor* p) {
  with<Tuning>(p, [](DSP::tuning& f) { f.enableAll(); });
}
YSE_C_API void yse_dsp_tuning_midi_note(YseDspProcessor* p, int note, int velocity) {
  with<Tuning>(p, [&](DSP::tuning& f) { f.midiNote(note, velocity); });
}
YSE_C_API void yse_dsp_tuning_set_scale(YseDspProcessor* p, YseScale* scale) {
  if (scale == nullptr) return;
  // YseScale* is a YSE::scale* (yse_music.cpp's to_cpp).
  const auto* source = reinterpret_cast<const YSE::scale*>(scale);
  with<Tuning>(p, [&](DSP::tuning& f) { f.scale(*source); });
}
YSE_C_API int yse_dsp_tuning_nearest(YseDspProcessor* p, float cents, float* target) {
  if (target == nullptr) return 0;
  return query<Tuning>(p, 0, [&](DSP::tuning& f) { return f.nearest(cents, *target) ? 1 : 0; });
}

// ─── retune ─────────────────────────────────────────────────────────────

YSE_C_API YseDspProcessor* yse_dsp_retune_create(YseDspPitchQuality quality) {
  return make<Retune>("yse_dsp_retune_create", quality_of(quality));
}
YSE_C_API void yse_dsp_retune_set_tuning(YseDspProcessor* p, YseDspProcessor* tuning) {
  DSP::tuning* t = object<Tuning>(tuning);
  if (t == nullptr) return;
  with<Retune>(p, [&](DSP::retune& f) { f.notes(*t); });
}
YSE_C_API int yse_dsp_retune_get_tuning(YseDspProcessor* p, YseDspProcessor* tuning) {
  DSP::tuning* t = object<Tuning>(tuning);
  DSP::retune* r = object<Retune>(p);
  if (t == nullptr || r == nullptr) return 0;
  *t = r->notes();
  return 1;
}
YSE_C_API void yse_dsp_retune_set_amount(YseDspProcessor* p, float percent) {
  with<Retune>(p, [&](DSP::retune& f) { f.amount(percent); });
}
YSE_C_API float yse_dsp_retune_get_amount(YseDspProcessor* p) {
  return query<Retune>(p, 0.f, [](DSP::retune& f) { return f.amount(); });
}
YSE_C_API void yse_dsp_retune_set_threshold(YseDspProcessor* p, float cents) {
  with<Retune>(p, [&](DSP::retune& f) { f.threshold(cents); });
}
YSE_C_API float yse_dsp_retune_get_threshold(YseDspProcessor* p) {
  return query<Retune>(p, 0.f, [](DSP::retune& f) { return f.threshold(); });
}
YSE_C_API void yse_dsp_retune_set_ambience(YseDspProcessor* p, float value) {
  with<Retune>(p, [&](DSP::retune& f) { f.ambience(value); });
}
YSE_C_API float yse_dsp_retune_get_ambience(YseDspProcessor* p) {
  return query<Retune>(p, 0.f, [](DSP::retune& f) { return f.ambience(); });
}
YSE_C_API void yse_dsp_retune_set_slur(YseDspProcessor* p, float ms) {
  with<Retune>(p, [&](DSP::retune& f) { f.slur(ms); });
}
YSE_C_API float yse_dsp_retune_get_slur(YseDspProcessor* p) {
  return query<Retune>(p, 0.f, [](DSP::retune& f) { return f.slur(); });
}
YSE_C_API void yse_dsp_retune_set_bypass(YseDspProcessor* p, float percent) {
  with<Retune>(p, [&](DSP::retune& f) { f.bypass(percent); });
}
YSE_C_API float yse_dsp_retune_get_bypass(YseDspProcessor* p) {
  return query<Retune>(p, 0.f, [](DSP::retune& f) { return f.bypass(); });
}
YSE_C_API void yse_dsp_retune_set_period(YseDspProcessor* p, unsigned int samples) {
  with<Retune>(p, [&](DSP::retune& f) { f.period(samples); });
}
YSE_C_API unsigned int yse_dsp_retune_get_period(YseDspProcessor* p) {
  return query<Retune>(p, 0u, [](DSP::retune& f) { return f.period(); });
}
YSE_C_API void yse_dsp_retune_set_quality(YseDspProcessor* p, YseDspPitchQuality quality) {
  if (!in_enum(quality, YSE_DSP_PITCH_BEST)) return;
  with<Retune>(
      p, [&](DSP::retune& f) { f.quality(static_cast<DSP::pitchShifter::QUALITY>(quality)); });
}
YSE_C_API YseDspPitchQuality yse_dsp_retune_get_quality(YseDspProcessor* p) {
  return query<Retune>(p, YSE_DSP_PITCH_BASIC,
                       [](DSP::retune& f) { return static_cast<YseDspPitchQuality>(f.quality()); });
}
YSE_C_API void yse_dsp_retune_set_enabled(YseDspProcessor* p, int on) {
  with<Retune>(p, [&](DSP::retune& f) { f.enabled(on != 0); });
}
YSE_C_API int yse_dsp_retune_is_enabled(YseDspProcessor* p) {
  return query<Retune>(p, 0, [](DSP::retune& f) { return f.enabled() ? 1 : 0; });
}
YSE_C_API void yse_dsp_retune_set_pitch_detection(YseDspProcessor* p, int on) {
  with<Retune>(p, [&](DSP::retune& f) { f.pitchDetection(on != 0); });
}
YSE_C_API int yse_dsp_retune_get_pitch_detection(YseDspProcessor* p) {
  return query<Retune>(p, 0, [](DSP::retune& f) { return f.pitchDetection() ? 1 : 0; });
}
YSE_C_API void yse_dsp_retune_set_tracker_min_frequency(YseDspProcessor* p, float hz) {
  with<Retune>(p, [&](DSP::retune& f) { f.tracker().minFrequency(hz); });
}
YSE_C_API float yse_dsp_retune_get_tracker_min_frequency(YseDspProcessor* p) {
  return query<Retune>(p, 0.f, [](DSP::retune& f) { return f.tracker().minFrequency(); });
}
YSE_C_API void yse_dsp_retune_set_tracker_max_frequency(YseDspProcessor* p, float hz) {
  with<Retune>(p, [&](DSP::retune& f) { f.tracker().maxFrequency(hz); });
}
YSE_C_API float yse_dsp_retune_get_tracker_max_frequency(YseDspProcessor* p) {
  return query<Retune>(p, 0.f, [](DSP::retune& f) { return f.tracker().maxFrequency(); });
}
YSE_C_API void yse_dsp_retune_set_tracker_size(YseDspProcessor* p, unsigned int samples) {
  with<Retune>(p, [&](DSP::retune& f) { f.tracker().size(samples); });
}
YSE_C_API unsigned int yse_dsp_retune_get_tracker_size(YseDspProcessor* p) {
  return query<Retune>(p, 0u, [](DSP::retune& f) { return f.tracker().size(); });
}
YSE_C_API void yse_dsp_retune_set_tracker_threshold(YseDspProcessor* p, float amplitude) {
  with<Retune>(p, [&](DSP::retune& f) { f.tracker().threshold(amplitude); });
}
YSE_C_API float yse_dsp_retune_get_tracker_threshold(YseDspProcessor* p) {
  return query<Retune>(p, 0.f, [](DSP::retune& f) { return f.tracker().threshold(); });
}
YSE_C_API unsigned int yse_dsp_retune_get_tracker_latency(YseDspProcessor* p) {
  return query<Retune>(p, 0u, [](DSP::retune& f) { return f.tracker().latency(); });
}
YSE_C_API unsigned int yse_dsp_retune_get_latency(YseDspProcessor* p) {
  return query<Retune>(p, 0u, [](DSP::retune& f) { return f.latency(); });
}
YSE_C_API void yse_dsp_retune_reset(YseDspProcessor* p) {
  with<Retune>(p, [](DSP::retune& f) { f.reset(); });
}
YSE_C_API unsigned int yse_dsp_retune_process(YseDspProcessor* p, const float* in, float* out,
                                              float* pitch, unsigned int length) {
  if (in == nullptr || out == nullptr) return 0;
  return drive<Retune>(p, length, [&](Retune& h, unsigned o, unsigned n) {
    emit(h.object(stage(h.scratch[0], in + o, n)), out + o, n);
    emit(h.object.pitch(), at(pitch, o), n);
  });
}
YSE_C_API unsigned int yse_dsp_retune_process_lock(YseDspProcessor* p, const float* in,
                                                   const float* lock, const float* detune,
                                                   float* out, float* pitch, unsigned int length) {
  if (in == nullptr || lock == nullptr || detune == nullptr || out == nullptr) return 0;
  return drive<Retune>(p, length, [&](Retune& h, unsigned o, unsigned n) {
    emit(h.object(stage(h.scratch[0], in + o, n), stage(h.scratch[1], lock + o, n),
                  stage(h.scratch[2], detune + o, n)),
         out + o, n);
    emit(h.object.pitch(), at(pitch, o), n);
  });
}
YSE_C_API float yse_dsp_retune_get_frequency(YseDspProcessor* p) {
  return query<Retune>(p, 0.f, [](DSP::retune& f) { return f.frequency(); });
}
YSE_C_API float yse_dsp_retune_get_sibilance(YseDspProcessor* p) {
  return query<Retune>(p, 0.f, [](DSP::retune& f) { return f.sibilance(); });
}
YSE_C_API float yse_dsp_retune_get_correction(YseDspProcessor* p) {
  return query<Retune>(p, 0.f, [](DSP::retune& f) { return f.correction(); });
}
YSE_C_API float yse_dsp_retune_get_applied(YseDspProcessor* p) {
  return query<Retune>(p, 0.f, [](DSP::retune& f) { return f.applied(); });
}

// ─── frequencyShifter ───────────────────────────────────────────────────

YSE_C_API YseDspProcessor* yse_dsp_frequency_shifter_create(void) {
  return make<FrequencyShifter>("yse_dsp_frequency_shifter_create");
}
YSE_C_API void yse_dsp_frequency_shifter_set_shift(YseDspProcessor* p, float hz) {
  with<FrequencyShifter>(p, [&](DSP::frequencyShifter& f) { f.shift(hz); });
}
YSE_C_API float yse_dsp_frequency_shifter_get_shift(YseDspProcessor* p) {
  return query<FrequencyShifter>(p, 0.f, [](DSP::frequencyShifter& f) { return f.shift(); });
}
YSE_C_API void yse_dsp_frequency_shifter_clear(YseDspProcessor* p) {
  with<FrequencyShifter>(p, [](DSP::frequencyShifter& f) { f.clear(); });
}
YSE_C_API void yse_dsp_frequency_shifter_reset_phase(YseDspProcessor* p, float phase) {
  with<FrequencyShifter>(p, [&](DSP::frequencyShifter& f) { f.resetPhase(phase); });
}
YSE_C_API float yse_dsp_frequency_shifter_get_phase(YseDspProcessor* p) {
  return query<FrequencyShifter>(p, 0.f, [](DSP::frequencyShifter& f) { return f.phase(); });
}
YSE_C_API void yse_dsp_frequency_shifter_process_sample(YseDspProcessor* p, float in, float* up,
                                                        float* down) {
  with<FrequencyShifter>(p, [&](DSP::frequencyShifter& f) {
    const DSP::frequencyShifter::outputs y = f.process(in);
    if (up != nullptr) *up = y.up;
    if (down != nullptr) *down = y.down;
  });
}
YSE_C_API unsigned int yse_dsp_frequency_shifter_process(YseDspProcessor* p, const float* in,
                                                         float* up, float* down,
                                                         unsigned int length) {
  if (in == nullptr) return 0;
  return drive<FrequencyShifter>(p, length, [&](FrequencyShifter& h, unsigned o, unsigned n) {
    h.object(stage(h.scratch[0], in + o, n));
    emit(h.object.up(), at(up, o), n);
    emit(h.object.down(), at(down, o), n);
  });
}
YSE_C_API unsigned int yse_dsp_frequency_shifter_process_shift(YseDspProcessor* p, const float* in,
                                                               const float* shift, float* up,
                                                               float* down, unsigned int length) {
  if (in == nullptr || shift == nullptr) return 0;
  return drive<FrequencyShifter>(p, length, [&](FrequencyShifter& h, unsigned o, unsigned n) {
    h.object(stage(h.scratch[0], in + o, n), stage(h.scratch[1], shift + o, n));
    emit(h.object.up(), at(up, o), n);
    emit(h.object.down(), at(down, o), n);
  });
}

} // extern "C"
