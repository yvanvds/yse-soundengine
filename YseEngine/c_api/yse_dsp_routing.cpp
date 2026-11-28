#include "yse_c/yse_dsp_routing.h"
#include "yse_dsp_processor_internal.hpp"

#include "../dsp/routing/mixMatrix.hpp"
#include "../dsp/routing/signalSelector.hpp"
#include "../dsp/routing/voiceAllocator.hpp"

#include <cstring>
#include <memory>
#include <vector>

namespace {
  namespace DSP = YSE::DSP;
  using yse_c::processor::BLOCK;
  using yse_c::processor::drive;
  using yse_c::processor::emit;
  using yse_c::processor::emit_planar;
  using yse_c::processor::handle;
  using yse_c::processor::in_enum;
  using yse_c::processor::make;
  using yse_c::processor::processorHandle;
  using yse_c::processor::query;
  using yse_c::processor::stage;
  using yse_c::processor::with;

  // ── Bridge-side state ────────────────────────────────────────────────

  // The planar inputs of a selector or a matrix: one block-long buffer per
  // channel the class has, and the pointer array the engine call takes, both
  // sized by make_planar() inside the constructor's exception barrier. A
  // block only shrinks a buffer within its capacity, so nothing allocates.
  struct planarState {
    std::vector<DSP::buffer> staged;
    std::vector<DSP::buffer*> pointers;
  };

  // One wrapper type per class. A selector stages its routed input and its
  // control signal in `scratch`, and its selected inputs in the state.
  using Selector = handle<DSP::signalSelector, 2, planarState>;
  using Matrix = handle<DSP::mixMatrix, 0, planarState>;
  using Allocator = handle<DSP::voiceAllocator, 0>;

  // The constants the header spells as macros.
  static_assert(YSE_DSP_SIGNAL_SELECTOR_MAX_CHANNELS == DSP::signalSelector::MAX_CHANNELS,
                "yse_dsp_routing.h: YSE_DSP_SIGNAL_SELECTOR_MAX_CHANNELS drifted");
  static_assert(YSE_DSP_MIX_MATRIX_MAX_CHANNELS == DSP::mixMatrix::MAX_CHANNELS,
                "yse_dsp_routing.h: YSE_DSP_MIX_MATRIX_MAX_CHANNELS drifted");
  static_assert(YSE_DSP_MIX_MATRIX_DEFAULT_RAMP == DSP::mixMatrix::DEFAULT_RAMP,
                "yse_dsp_routing.h: YSE_DSP_MIX_MATRIX_DEFAULT_RAMP drifted");
  static_assert(YSE_DSP_VOICE_NONE == DSP::voiceAllocator::NO_VOICE,
                "yse_dsp_routing.h: YSE_DSP_VOICE_NONE drifted");

  // ── Helpers ──────────────────────────────────────────────────────────

  unsigned planar_channels(const DSP::signalSelector& s) noexcept {
    return s.channels();
  }
  unsigned planar_channels(const DSP::mixMatrix& m) noexcept {
    return m.inputs();
  }

  // Allocate an H whose state stages one input per channel of its object.
  // NULL with yse_last_error() set if anything threw.
  template <typename H, typename... Args>
  YseDspProcessor* make_planar(const char* where, Args&&... args) noexcept {
    return yse_c::guard<YseDspProcessor*>(where, nullptr, [&]() {
      // guard() catches bad_alloc and every other exception around this
      // lambda, which the check cannot see through.
      std::unique_ptr<H> h(
          new H(std::forward<Args>(args)...)); // NOLINT(bugprone-unhandled-exception-at-new)
      const unsigned channels = planar_channels(h->object);
      h->state.staged.assign(channels, DSP::buffer(BLOCK));
      h->state.pointers.assign(channels, nullptr);
      return reinterpret_cast<YseDspProcessor*>(static_cast<processorHandle*>(h.release()));
    });
  }

  // Point the engine at `n` samples of each planar host input at `offset`:
  // a present channel is staged, an absent one (NULL, or past `count`) is a
  // NULL pointer, which the engine reads as silence without the work of a
  // zero buffer. With no channel present, input 0 is staged as silence, so
  // the engine still runs `n` samples (it runs a full block when every input
  // is NULL).
  DSP::buffer* const* point(planarState& s, const float* const* in, unsigned count, unsigned offset,
                            unsigned n) noexcept {
    bool any = false;
    for (std::size_t c = 0; c < s.pointers.size(); ++c) {
      const float* src = c < count ? in[c] : nullptr;
      if (src == nullptr) {
        s.pointers[c] = nullptr;
        continue;
      }
      s.pointers[c] = &stage(s.staged[c], src + offset, n);
      any = true;
    }
    if (!any) {
      DSP::buffer& silent = s.staged[0];
      silent.resize(n);
      std::memset(silent.getPtr(), 0, sizeof(float) * n);
      s.pointers[0] = &silent;
    }
    return s.pointers.data();
  }

  // A voice allocator's busy / skip test over a host flag array.
  struct flagTest {
    const int* flags;
    unsigned count;
    bool operator()(int voice) const noexcept {
      return flags != nullptr && voice >= 0 && static_cast<unsigned>(voice) < count &&
             flags[voice] != 0;
    }
  };
} // namespace

extern "C" {

// ─── signalSelector ─────────────────────────────────────────────────────

YSE_C_API YseDspProcessor* yse_dsp_signal_selector_create(unsigned int channels, int open) {
  return make_planar<Selector>("yse_dsp_signal_selector_create", channels, open);
}
YSE_C_API unsigned int yse_dsp_signal_selector_get_channels(YseDspProcessor* p) {
  return query<Selector>(p, 0u, [](DSP::signalSelector& f) { return f.channels(); });
}
YSE_C_API void yse_dsp_signal_selector_set_open(YseDspProcessor* p, int channel) {
  with<Selector>(p, [&](DSP::signalSelector& f) { f.open(channel); });
}
YSE_C_API int yse_dsp_signal_selector_get_open(YseDspProcessor* p) {
  return query<Selector>(p, 0, [](DSP::signalSelector& f) { return f.open(); });
}
YSE_C_API void yse_dsp_signal_selector_next(YseDspProcessor* p) {
  with<Selector>(p, [](DSP::signalSelector& f) { f.next(); });
}
YSE_C_API void yse_dsp_signal_selector_set_ramp_time(YseDspProcessor* p, float ms) {
  with<Selector>(p, [&](DSP::signalSelector& f) { f.rampTime(ms); });
}
YSE_C_API float yse_dsp_signal_selector_get_ramp_time(YseDspProcessor* p) {
  return query<Selector>(p, 0.f, [](DSP::signalSelector& f) { return f.rampTime(); });
}
YSE_C_API void yse_dsp_signal_selector_set_step_mode(YseDspProcessor* p, int on) {
  with<Selector>(p, [&](DSP::signalSelector& f) { f.stepMode(on != 0); });
}
YSE_C_API int yse_dsp_signal_selector_get_step_mode(YseDspProcessor* p) {
  return query<Selector>(p, 0, [](DSP::signalSelector& f) { return f.stepMode() ? 1 : 0; });
}
YSE_C_API float yse_dsp_signal_selector_get_gain(YseDspProcessor* p, int channel) {
  return query<Selector>(p, 0.f, [&](DSP::signalSelector& f) { return f.gain(channel); });
}
YSE_C_API int yse_dsp_signal_selector_channel(float value, unsigned int channels) {
  return DSP::signalSelector::Channel(value, channels);
}
YSE_C_API int yse_dsp_signal_selector_next_channel(int open, unsigned int channels) {
  return DSP::signalSelector::Next(open, channels);
}
YSE_C_API unsigned int yse_dsp_signal_selector_select(YseDspProcessor* p,
                                                      const float* const* inputs,
                                                      unsigned int count, float* out,
                                                      unsigned int length) {
  if (inputs == nullptr || out == nullptr) return 0;
  return drive<Selector>(p, length, [&](Selector& h, unsigned o, unsigned n) {
    emit(h.object.select(point(h.state, inputs, count, o, n)), out + o, n);
  });
}
YSE_C_API unsigned int yse_dsp_signal_selector_select_signal(YseDspProcessor* p,
                                                             const float* const* inputs,
                                                             unsigned int count,
                                                             const float* control, float* out,
                                                             unsigned int length) {
  if (inputs == nullptr || control == nullptr || out == nullptr) return 0;
  return drive<Selector>(p, length, [&](Selector& h, unsigned o, unsigned n) {
    DSP::buffer* const* staged = point(h.state, inputs, count, o, n);
    emit(h.object.select(staged, stage(h.scratch[1], control + o, n)), out + o, n);
  });
}
YSE_C_API unsigned int yse_dsp_signal_selector_route(YseDspProcessor* p, const float* in,
                                                     float* const* outputs, unsigned int count,
                                                     unsigned int length) {
  if (in == nullptr || outputs == nullptr) return 0;
  return drive<Selector>(p, length, [&](Selector& h, unsigned o, unsigned n) {
    h.object.route(stage(h.scratch[0], in + o, n));
    emit_planar([&](unsigned k) -> DSP::buffer& { return h.object.output(k); }, h.object.channels(),
                outputs, count, o, n);
  });
}
YSE_C_API unsigned int yse_dsp_signal_selector_route_signal(YseDspProcessor* p, const float* in,
                                                            const float* control,
                                                            float* const* outputs,
                                                            unsigned int count,
                                                            unsigned int length) {
  if (in == nullptr || control == nullptr || outputs == nullptr) return 0;
  return drive<Selector>(p, length, [&](Selector& h, unsigned o, unsigned n) {
    h.object.route(stage(h.scratch[0], in + o, n), stage(h.scratch[1], control + o, n));
    emit_planar([&](unsigned k) -> DSP::buffer& { return h.object.output(k); }, h.object.channels(),
                outputs, count, o, n);
  });
}

// ─── mixMatrix ──────────────────────────────────────────────────────────

YSE_C_API YseDspProcessor* yse_dsp_mix_matrix_create(unsigned int inputs, unsigned int outputs,
                                                     float default_gain) {
  return make_planar<Matrix>("yse_dsp_mix_matrix_create", inputs, outputs, default_gain);
}
YSE_C_API unsigned int yse_dsp_mix_matrix_get_inputs(YseDspProcessor* p) {
  return query<Matrix>(p, 0u, [](DSP::mixMatrix& f) { return f.inputs(); });
}
YSE_C_API unsigned int yse_dsp_mix_matrix_get_outputs(YseDspProcessor* p) {
  return query<Matrix>(p, 0u, [](DSP::mixMatrix& f) { return f.outputs(); });
}
YSE_C_API void yse_dsp_mix_matrix_set(YseDspProcessor* p, unsigned int in, unsigned int out,
                                      float gain) {
  with<Matrix>(p, [&](DSP::mixMatrix& f) { f.set(in, out, gain); });
}
YSE_C_API void yse_dsp_mix_matrix_set_ramped(YseDspProcessor* p, unsigned int in, unsigned int out,
                                             float gain, float ramp_ms) {
  with<Matrix>(p, [&](DSP::mixMatrix& f) { f.set(in, out, gain, ramp_ms); });
}
YSE_C_API void yse_dsp_mix_matrix_connect(YseDspProcessor* p, unsigned int in, unsigned int out) {
  with<Matrix>(p, [&](DSP::mixMatrix& f) { f.connect(in, out); });
}
YSE_C_API void yse_dsp_mix_matrix_disconnect(YseDspProcessor* p, unsigned int in,
                                             unsigned int out) {
  with<Matrix>(p, [&](DSP::mixMatrix& f) { f.disconnect(in, out); });
}
YSE_C_API void yse_dsp_mix_matrix_clear(YseDspProcessor* p) {
  with<Matrix>(p, [](DSP::mixMatrix& f) { f.clear(); });
}
YSE_C_API void yse_dsp_mix_matrix_set_ramp_time(YseDspProcessor* p, float ms) {
  with<Matrix>(p, [&](DSP::mixMatrix& f) { f.rampTime(ms); });
}
YSE_C_API float yse_dsp_mix_matrix_get_ramp_time(YseDspProcessor* p) {
  return query<Matrix>(p, 0.f, [](DSP::mixMatrix& f) { return f.rampTime(); });
}
YSE_C_API void yse_dsp_mix_matrix_set_default_gain(YseDspProcessor* p, float gain) {
  with<Matrix>(p, [&](DSP::mixMatrix& f) { f.defaultGain(gain); });
}
YSE_C_API float yse_dsp_mix_matrix_get_default_gain(YseDspProcessor* p) {
  return query<Matrix>(p, 0.f, [](DSP::mixMatrix& f) { return f.defaultGain(); });
}
YSE_C_API void yse_dsp_mix_matrix_set_exclusive(YseDspProcessor* p, YseDspMixExclusive mode) {
  if (!in_enum(mode, YSE_DSP_MIX_EXCLUSIVE_BOTH)) return;
  with<Matrix>(p, [&](DSP::mixMatrix& f) { f.exclusive(static_cast<int>(mode)); });
}
YSE_C_API YseDspMixExclusive yse_dsp_mix_matrix_get_exclusive(YseDspProcessor* p) {
  return query<Matrix>(p, YSE_DSP_MIX_EXCLUSIVE_OFF, [](DSP::mixMatrix& f) {
    return static_cast<YseDspMixExclusive>(f.exclusive());
  });
}
YSE_C_API float yse_dsp_mix_matrix_get_gain(YseDspProcessor* p, unsigned int in, unsigned int out) {
  return query<Matrix>(p, 0.f, [&](DSP::mixMatrix& f) { return f.gain(in, out); });
}
YSE_C_API float yse_dsp_mix_matrix_get_target(YseDspProcessor* p, unsigned int in,
                                              unsigned int out) {
  return query<Matrix>(p, 0.f, [&](DSP::mixMatrix& f) { return f.target(in, out); });
}
YSE_C_API int yse_dsp_mix_matrix_is_ramping(YseDspProcessor* p) {
  return query<Matrix>(p, 0, [](DSP::mixMatrix& f) { return f.ramping() ? 1 : 0; });
}
YSE_C_API unsigned int yse_dsp_mix_matrix_process(YseDspProcessor* p, const float* const* inputs,
                                                  unsigned int input_count, float* const* outputs,
                                                  unsigned int output_count, unsigned int length) {
  if (inputs == nullptr || outputs == nullptr) return 0;
  return drive<Matrix>(p, length, [&](Matrix& h, unsigned o, unsigned n) {
    h.object(point(h.state, inputs, input_count, o, n));
    emit_planar([&](unsigned k) -> DSP::buffer& { return h.object.output(k); }, h.object.outputs(),
                outputs, output_count, o, n);
  });
}

// ─── voiceAllocator ─────────────────────────────────────────────────────

YSE_C_API YseDspProcessor* yse_dsp_voice_allocator_create(int capacity) {
  return make<Allocator>("yse_dsp_voice_allocator_create", capacity);
}
YSE_C_API int yse_dsp_voice_allocator_get_capacity(YseDspProcessor* p) {
  return query<Allocator>(p, 0, [](DSP::voiceAllocator& f) { return f.capacity(); });
}
YSE_C_API void yse_dsp_voice_allocator_set_voices(YseDspProcessor* p, int count) {
  with<Allocator>(p, [&](DSP::voiceAllocator& f) { f.voices(count); });
}
YSE_C_API int yse_dsp_voice_allocator_get_voices(YseDspProcessor* p) {
  return query<Allocator>(p, 0, [](DSP::voiceAllocator& f) { return f.voices(); });
}
YSE_C_API void yse_dsp_voice_allocator_set_steal(YseDspProcessor* p, int on) {
  with<Allocator>(p, [&](DSP::voiceAllocator& f) { f.steal(on != 0); });
}
YSE_C_API int yse_dsp_voice_allocator_get_steal(YseDspProcessor* p) {
  return query<Allocator>(p, 0, [](DSP::voiceAllocator& f) { return f.steal() ? 1 : 0; });
}
YSE_C_API int yse_dsp_voice_allocator_choose(YseDspProcessor* p, const int* busy, const int* skip,
                                             unsigned int flags) {
  return query<Allocator>(p, DSP::voiceAllocator::NO_VOICE, [&](DSP::voiceAllocator& f) {
    return f.choose(flagTest{busy, flags}, flagTest{skip, flags});
  });
}
YSE_C_API void yse_dsp_voice_allocator_touch(YseDspProcessor* p, int voice) {
  with<Allocator>(p, [&](DSP::voiceAllocator& f) { f.touch(voice); });
}
YSE_C_API int yse_dsp_voice_allocator_note_on(YseDspProcessor* p, int pitch, const int* busy,
                                              const int* skip, unsigned int flags,
                                              YseDspVoiceAllocation* result) {
  DSP::voiceAllocator::allocation a;
  with<Allocator>(p, [&](DSP::voiceAllocator& f) {
    a = f.noteOn(pitch, flagTest{busy, flags}, flagTest{skip, flags});
  });
  if (result != nullptr) {
    result->voice = a.voice;
    result->stolen = a.stolen ? 1 : 0;
    result->stolen_pitch = a.stolen ? a.stolenPitch : 0;
  }
  return a.voice;
}
YSE_C_API int yse_dsp_voice_allocator_note_off(YseDspProcessor* p, int pitch) {
  return query<Allocator>(p, DSP::voiceAllocator::NO_VOICE,
                          [&](DSP::voiceAllocator& f) { return f.noteOff(pitch); });
}
YSE_C_API void yse_dsp_voice_allocator_release(YseDspProcessor* p, int voice) {
  with<Allocator>(p, [&](DSP::voiceAllocator& f) { f.release(voice); });
}
YSE_C_API int yse_dsp_voice_allocator_release_all(YseDspProcessor* p, int* voices, int* pitches,
                                                  unsigned int capacity) {
  return query<Allocator>(p, 0, [&](DSP::voiceAllocator& f) {
    unsigned written = 0;
    return f.releaseAll([&](int voice, int pitch) {
      if (written >= capacity) return;
      if (voices != nullptr) voices[written] = voice;
      if (pitches != nullptr) pitches[written] = pitch;
      written++;
    });
  });
}
YSE_C_API int yse_dsp_voice_allocator_holds(YseDspProcessor* p, int voice) {
  return query<Allocator>(p, 0, [&](DSP::voiceAllocator& f) { return f.holds(voice) ? 1 : 0; });
}
YSE_C_API int yse_dsp_voice_allocator_get_pitch(YseDspProcessor* p, int voice) {
  return query<Allocator>(p, -1, [&](DSP::voiceAllocator& f) { return f.pitch(voice); });
}
YSE_C_API int yse_dsp_voice_allocator_get_held(YseDspProcessor* p) {
  return query<Allocator>(p, 0, [](DSP::voiceAllocator& f) { return f.heldCount(); });
}
YSE_C_API void yse_dsp_voice_allocator_reset(YseDspProcessor* p) {
  with<Allocator>(p, [](DSP::voiceAllocator& f) { f.reset(); });
}

} // extern "C"
