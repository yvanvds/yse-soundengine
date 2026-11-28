#include "yse_c/yse_dsp_sampling.h"
#include "yse_dsp_processor_internal.hpp"
#include "yse_dsp_sample_buffer_internal.hpp"

#include "../dsp/sampling/bufferPlayer.hpp"
#include "../dsp/sampling/bufferRecorder.hpp"
#include "../dsp/sampling/firFilter.hpp"
#include "../dsp/sampling/groovePlayer.hpp"
#include "../dsp/sampling/sampleAccess.hpp"
#include "../dsp/sampling/stutter.hpp"
#include "../dsp/sampling/tableLookup.hpp"
#include "../dsp/sampling/timeStretch.hpp"
#include "../dsp/sampling/transferLookup.hpp"
#include "../dsp/sampling/waveReader.hpp"
#include "../dsp/sampling/waveformView.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace {
  namespace DSP = YSE::DSP;
  using yse_c::guard;
  using yse_c::processor::at;
  using yse_c::processor::blocks;
  using yse_c::processor::emit;
  using yse_c::processor::get;
  using yse_c::processor::handle;
  using yse_c::processor::in_enum;
  using yse_c::processor::make;
  using yse_c::processor::object;
  using yse_c::processor::query;
  using yse_c::processor::stage;
  using yse_c::processor::with;
  using yse_c::sampling::bind_state;
  using yse_c::sampling::claim;
  using yse_c::sampling::reader_binding;
  using yse_c::sampling::sample_writer;
  using yse_c::sampling::writer_binding;

  // ── Bridge-side state ────────────────────────────────────────────────

  // A class that streams a buffer holds its own claim (the binding rule of
  // yse_dsp_sample_buffer_internal.hpp). bind_state() binds `buffer`.
  struct readerState {
    reader_binding buffer;
  };
  struct writerState {
    writer_binding buffer;
  };
  // A player also gathers its done report over the whole call.
  struct playerState {
    reader_binding buffer;
    bool done = false;
  };

  using Access = handle<DSP::sampleAccess, 0>;
  using IndexWriter = handle<DSP::sampleIndexWriter, 2, writerState>;
  using IndexReader = handle<DSP::sampleIndexReader, 1, readerState>;
  using Table = handle<DSP::tableLookup, 1, readerState>;
  using Transfer = handle<DSP::transferLookup, 1, readerState>;
  using Wave = handle<DSP::waveReader, 2, readerState>;
  using Fir = handle<DSP::firFilter, 1, readerState>;
  using Stutter = handle<DSP::stutter, 0>;
  using Recorder = handle<DSP::bufferRecorder, DSP::bufferRecorder::MAX_CHANNELS, writerState>;
  using Player = handle<DSP::bufferPlayer, 1, playerState>;
  using Groove = handle<DSP::groovePlayer, 1, readerState>;
  using Stretch = handle<DSP::timeStretch, 0>;
  using Waveform = handle<DSP::waveformView, 0>;

  // The constants the header spells as macros.
  static_assert(YSE_DSP_TABLE_DEFAULT_RANGE == DSP::tableLookup::DEFAULT_RANGE,
                "yse_dsp_sampling.h: YSE_DSP_TABLE_DEFAULT_RANGE drifted");
  static_assert(YSE_DSP_TRANSFER_DEFAULT_SIZE == DSP::transferLookup::DEFAULT_SIZE,
                "yse_dsp_sampling.h: YSE_DSP_TRANSFER_DEFAULT_SIZE drifted");
  static_assert(YSE_DSP_WAVE_MAX_CHANNELS == DSP::waveReader::MAX_CHANNELS,
                "yse_dsp_sampling.h: YSE_DSP_WAVE_MAX_CHANNELS drifted");
  static_assert(YSE_DSP_FIR_MAX_TAPS == DSP::firFilter::MAX_TAPS,
                "yse_dsp_sampling.h: YSE_DSP_FIR_MAX_TAPS drifted");
  static_assert(YSE_DSP_STUTTER_MAX_OUTPUTS == DSP::stutter::MAX_OUTPUTS,
                "yse_dsp_sampling.h: YSE_DSP_STUTTER_MAX_OUTPUTS drifted");
  static_assert(YSE_DSP_STUTTER_MAX_CAPACITY == DSP::stutter::MAX_CAPACITY,
                "yse_dsp_sampling.h: YSE_DSP_STUTTER_MAX_CAPACITY drifted");
  static_assert(YSE_DSP_STUTTER_DEFAULT_CAPACITY == DSP::stutter::DEFAULT_CAPACITY,
                "yse_dsp_sampling.h: YSE_DSP_STUTTER_DEFAULT_CAPACITY drifted");
  static_assert(YSE_DSP_STUTTER_DEFAULT_SIZE == DSP::stutter::DEFAULT_SIZE,
                "yse_dsp_sampling.h: YSE_DSP_STUTTER_DEFAULT_SIZE drifted");
  static_assert(YSE_DSP_RECORDER_MAX_CHANNELS == DSP::bufferRecorder::MAX_CHANNELS,
                "yse_dsp_sampling.h: YSE_DSP_RECORDER_MAX_CHANNELS drifted");
  static_assert(YSE_DSP_PLAYER_MAX_CHANNELS == DSP::bufferPlayer::MAX_CHANNELS &&
                    YSE_DSP_PLAYER_MAX_CHANNELS == DSP::groovePlayer::MAX_CHANNELS,
                "yse_dsp_sampling.h: YSE_DSP_PLAYER_MAX_CHANNELS drifted");
  static_assert(YSE_DSP_PLAYER_DEFAULT_INTERP_TIME == DSP::bufferPlayer::DEFAULT_INTERP_TIME &&
                    YSE_DSP_PLAYER_DEFAULT_INTERP_TIME == DSP::groovePlayer::DEFAULT_INTERP_TIME,
                "yse_dsp_sampling.h: YSE_DSP_PLAYER_DEFAULT_INTERP_TIME drifted");
  static_assert(YSE_DSP_STRETCH_MIN_STRETCH == DSP::timeStretch::MIN_STRETCH &&
                    YSE_DSP_STRETCH_MAX_STRETCH == DSP::timeStretch::MAX_STRETCH &&
                    YSE_DSP_STRETCH_MIN_PITCH == DSP::timeStretch::MIN_PITCH &&
                    YSE_DSP_STRETCH_MAX_PITCH == DSP::timeStretch::MAX_PITCH &&
                    YSE_DSP_STRETCH_MIN_STANDARD_PITCH == DSP::timeStretch::MIN_STANDARD_PITCH &&
                    YSE_DSP_STRETCH_MAX_STANDARD_PITCH == DSP::timeStretch::MAX_STANDARD_PITCH,
                "yse_dsp_sampling.h: a YSE_DSP_STRETCH_ limit drifted");
  static_assert(YSE_DSP_WAVEFORM_DEFAULT_GRID == DSP::waveformView::DEFAULT_GRID &&
                    YSE_DSP_WAVEFORM_DEFAULT_TEMPO == DSP::waveformView::DEFAULT_TEMPO &&
                    YSE_DSP_WAVEFORM_DEFAULT_BEATS == DSP::waveformView::DEFAULT_BEATS &&
                    YSE_DSP_WAVEFORM_MAX_ZERO_SEARCH == DSP::waveformView::MAX_ZERO_SEARCH &&
                    YSE_DSP_WAVEFORM_MIN_VERTICAL_ZOOM == DSP::waveformView::MIN_VERTICAL_ZOOM,
                "yse_dsp_sampling.h: a YSE_DSP_WAVEFORM_ constant drifted");

  // ── Shared shapes ────────────────────────────────────────────────────

  // Planar outputs: output k of `out_of(k)` to outs[k] for the class's
  // `channels`, silence past them, NULL entries skipped.
  template <typename F>
  void emit_planar(F&& out_of, unsigned channels, float* const* outs, unsigned count,
                   unsigned offset, unsigned n) {
    for (unsigned k = 0; k < count; ++k) {
      float* dst = outs[k];
      if (dst == nullptr) continue;
      if (k < channels) {
        emit(out_of(k), dst + offset, n);
      } else {
        std::memset(dst + offset, 0, sizeof(float) * n);
      }
    }
  }

  // A block over `length` samples with the binding taken once and the
  // buffer pinned once per engine block: `run(h, view, offset, count)`.
  template <typename H, typename F>
  unsigned streamed(YseDspProcessor* p, unsigned length, F&& run) {
    H* h = get<H>(p);
    if (h == nullptr) return 0;
    const auto& claim_ = h->state.buffer.take();
    blocks(length, [&](unsigned o, unsigned n) {
      auto view = claim_.pin();
      run(*h, view, o, n);
    });
    return length;
  }

  // One call that pins the bound buffer once: `f(object, view)`, or
  // `fallback` for a refused handle.
  template <typename H, typename R, typename F> R pinned(YseDspProcessor* p, R fallback, F&& f) {
    H* h = get<H>(p);
    if (h == nullptr) return fallback;
    auto view = h->state.buffer.take().pin();
    return static_cast<R>(f(h->object, view));
  }

  // Copy-and-swap for a channel count, which allocates in the engine: a
  // failure leaves the processor as it was.
  template <typename H>
  YseStatus set_channels(const char* where, YseDspProcessor* p, unsigned channels) {
    H* h = get<H>(p);
    if (h == nullptr) return YSE_ERR_INVALID_HANDLE;
    return guard<YseStatus>(where, YSE_ERR_EXCEPTION, [&]() {
      typename H::object_type next(h->object);
      next.channels(channels);
      // The outputs keep their capacity, so this assignment allocates nothing.
      h->object = std::move(next);
      return YSE_OK;
    });
  }

  // The sample writer behind an optional writer argument: `ok` is false for
  // a handle that is not a writer.
  struct optionalWriter {
    bool ok = true;
    DSP::sampleBufferWriter* writer = nullptr;
  };
  optionalWriter optional_writer(YseDspProcessor* w) noexcept {
    optionalWriter o;
    if (w == nullptr) return o;
    o.writer = claim<sample_writer>(w);
    o.ok = o.writer != nullptr;
    return o;
  }

  // A players' process: binding taken once, a pin per block, planar
  // outputs and the optional sync. `run(h, view, offset, count)`.
  template <typename H, typename F>
  unsigned play(YseDspProcessor* p, float* const* outs, unsigned count, float* sync,
                unsigned length, F&& run) {
    if (outs == nullptr && count > 0) return 0;
    return streamed<H>(p, length, [&](H& h, const DSP::sampleView& view, unsigned o, unsigned n) {
      run(h, view, o, n);
      emit_planar([&](unsigned k) -> DSP::buffer& { return h.object.out(k); }, h.object.channels(),
                  outs, count, o, n);
      if constexpr (std::is_same_v<H, Groove>) emit(h.object.sync(), at(sync, o), n);
    });
  }

  // bufferPlayer: done gathered over the call.
  template <typename F>
  unsigned player_blocks(YseDspProcessor* p, float* const* outs, unsigned count, unsigned length,
                         F&& run) {
    if (outs == nullptr && count > 0) return 0;
    if (Player* h = get<Player>(p)) h->state.done = false;
    return play<Player>(p, outs, count, nullptr, length,
                        [&](Player& h, const DSP::sampleView& view, unsigned o, unsigned n) {
                          run(h, view, o, n);
                          h.state.done = h.state.done || h.object.done();
                        });
  }

  void sync_done(YseDspProcessor* p) {
    if (Player* h = get<Player>(p)) h->state.done = h->object.done();
  }

  // stutter: an input that is a host array at `offset`, or a constant.
  DSP::stutter::signal signal_at(const float* samples, unsigned offset, float constant = 0.f) {
    DSP::stutter::signal s(constant);
    if (samples != nullptr) s.samples = samples + offset;
    return s;
  }

  // timeStretch's progress, forwarded to the host's callback.
  struct progressBridge {
    YseDspStretchProgressCallback callback = nullptr;
    void* user = nullptr;
  };
  bool forward_progress(float done, void* user) {
    const auto* bridge = static_cast<const progressBridge*>(user);
    return bridge->callback(done, bridge->user) != 0;
  }

  int put_event(const DSP::waveformView::event& e, YseDspWaveformEvent* out) noexcept {
    if (out != nullptr) {
      out->display = e.display ? 1 : 0;
      out->selection = e.selection ? 1 : 0;
      out->link = e.link ? 1 : 0;
      out->mouse = e.mouse ? 1 : 0;
      out->edited = e.edited ? 1 : 0;
      out->tempo = e.tempo ? 1 : 0;
      out->x = e.x;
      out->y = e.y;
      out->state = static_cast<YseDspWaveformMouse>(e.state);
    }
    return 1;
  }

  // An event-returning waveformView call.
  template <typename F> int view_event(YseDspProcessor* p, YseDspWaveformEvent* event, F&& f) {
    DSP::waveformView* v = object<Waveform>(p);
    return v != nullptr ? put_event(f(*v), event) : 0;
  }
} // namespace

extern "C" {

// ─── sampleAccess ───────────────────────────────────────────────────────

YSE_C_API YseDspProcessor* yse_dsp_sample_access_create(void) {
  return make<Access>("yse_dsp_sample_access_create");
}
YSE_C_API void yse_dsp_sample_access_set_channel(YseDspProcessor* p, unsigned int channel) {
  with<Access>(p, [&](DSP::sampleAccess& f) { f.channel(channel); });
}
YSE_C_API unsigned int yse_dsp_sample_access_get_channel(YseDspProcessor* p) {
  return query<Access>(p, 0u, [](DSP::sampleAccess& f) { return f.channel(); });
}
YSE_C_API void yse_dsp_sample_access_set_clip(YseDspProcessor* p, int on) {
  with<Access>(p, [&](DSP::sampleAccess& f) { f.clip(on != 0); });
}
YSE_C_API int yse_dsp_sample_access_get_clip(YseDspProcessor* p) {
  return query<Access>(p, 0, [](DSP::sampleAccess& f) { return f.clip() ? 1 : 0; });
}
YSE_C_API int yse_dsp_sample_access_read(YseDspProcessor* p, YseDspProcessor* writer, int index,
                                         float* out) {
  DSP::sampleAccess* f = object<Access>(p);
  DSP::sampleBufferWriter* w = claim<sample_writer>(writer);
  if (f == nullptr || w == nullptr || out == nullptr) return 0;
  const DSP::sampleWriteView view = w->pin();
  return f->read(view, index, *out) ? 1 : 0;
}
YSE_C_API int yse_dsp_sample_access_write(YseDspProcessor* p, YseDspProcessor* writer, int index,
                                          float value) {
  DSP::sampleAccess* f = object<Access>(p);
  DSP::sampleBufferWriter* w = claim<sample_writer>(writer);
  if (f == nullptr || w == nullptr) return 0;
  DSP::sampleWriteView view = w->pin();
  return f->write(view, index, value) ? 1 : 0;
}

// ─── sampleIndexWriter ──────────────────────────────────────────────────

YSE_C_API YseDspProcessor* yse_dsp_sample_index_writer_create(void) {
  return make<IndexWriter>("yse_dsp_sample_index_writer_create");
}
YSE_C_API YseStatus yse_dsp_sample_index_writer_set_buffer(YseDspProcessor* p,
                                                           YseDspSampleBuffer* buffer) {
  return bind_state<IndexWriter>("yse_dsp_sample_index_writer_set_buffer", p, buffer);
}
YSE_C_API void yse_dsp_sample_index_writer_set_channel(YseDspProcessor* p, unsigned int channel) {
  with<IndexWriter>(p, [&](DSP::sampleIndexWriter& f) { f.channel(channel); });
}
YSE_C_API unsigned int yse_dsp_sample_index_writer_get_channel(YseDspProcessor* p) {
  return query<IndexWriter>(p, 0u, [](DSP::sampleIndexWriter& f) { return f.channel(); });
}
YSE_C_API unsigned int yse_dsp_sample_index_writer_process(YseDspProcessor* p, const float* values,
                                                           const float* indexes,
                                                           unsigned int length) {
  if (values == nullptr || indexes == nullptr) return 0;
  unsigned written = 0;
  streamed<IndexWriter>(
      p, length, [&](IndexWriter& h, DSP::sampleWriteView& view, unsigned o, unsigned n) {
        written +=
            h.object(view, stage(h.scratch[0], values + o, n), stage(h.scratch[1], indexes + o, n));
      });
  return written;
}
YSE_C_API unsigned int yse_dsp_sample_index_writer_process_value(YseDspProcessor* p, float value,
                                                                 const float* indexes,
                                                                 unsigned int length) {
  if (indexes == nullptr) return 0;
  unsigned written = 0;
  streamed<IndexWriter>(p, length,
                        [&](IndexWriter& h, DSP::sampleWriteView& view, unsigned o, unsigned n) {
                          written += h.object(view, value, stage(h.scratch[1], indexes + o, n));
                        });
  return written;
}
YSE_C_API unsigned int yse_dsp_sample_index_writer_process_index(YseDspProcessor* p,
                                                                 const float* values, float index,
                                                                 unsigned int length) {
  if (values == nullptr) return 0;
  unsigned written = 0;
  streamed<IndexWriter>(p, length,
                        [&](IndexWriter& h, DSP::sampleWriteView& view, unsigned o, unsigned n) {
                          written += h.object(view, stage(h.scratch[0], values + o, n), index);
                        });
  return written;
}
YSE_C_API unsigned int yse_dsp_sample_index_writer_write(YseDspProcessor* p, float value,
                                                         float index) {
  return pinned<IndexWriter>(p, 0u, [&](DSP::sampleIndexWriter& f, DSP::sampleWriteView& view) {
    return f(view, value, index);
  });
}

// ─── sampleIndexReader ──────────────────────────────────────────────────

YSE_C_API YseDspProcessor* yse_dsp_sample_index_reader_create(void) {
  return make<IndexReader>("yse_dsp_sample_index_reader_create");
}
YSE_C_API YseStatus yse_dsp_sample_index_reader_set_buffer(YseDspProcessor* p,
                                                           YseDspSampleBuffer* buffer) {
  return bind_state<IndexReader>("yse_dsp_sample_index_reader_set_buffer", p, buffer);
}
YSE_C_API void yse_dsp_sample_index_reader_set_channel(YseDspProcessor* p, unsigned int channel) {
  with<IndexReader>(p, [&](DSP::sampleIndexReader& f) { f.channel(channel); });
}
YSE_C_API unsigned int yse_dsp_sample_index_reader_get_channel(YseDspProcessor* p) {
  return query<IndexReader>(p, 0u, [](DSP::sampleIndexReader& f) { return f.channel(); });
}
YSE_C_API float yse_dsp_sample_index_reader_read(YseDspProcessor* p, float index) {
  return pinned<IndexReader>(p, 0.f, [&](DSP::sampleIndexReader& f, const DSP::sampleView& view) {
    return f.read(view, index);
  });
}
YSE_C_API unsigned int yse_dsp_sample_index_reader_process(YseDspProcessor* p, const float* indexes,
                                                           float* out, unsigned int length) {
  if (indexes == nullptr || out == nullptr) return 0;
  return streamed<IndexReader>(
      p, length, [&](IndexReader& h, const DSP::sampleView& view, unsigned o, unsigned n) {
        emit(h.object(view, stage(h.scratch[0], indexes + o, n)), out + o, n);
      });
}
YSE_C_API unsigned int yse_dsp_sample_index_reader_process_index(YseDspProcessor* p, float index,
                                                                 float* out, unsigned int length) {
  if (out == nullptr) return 0;
  return streamed<IndexReader>(p, length,
                               [&](IndexReader& h, const DSP::sampleView& view, unsigned o,
                                   unsigned n) { emit(h.object(view, index, n), out + o, n); });
}

// ─── tableLookup ────────────────────────────────────────────────────────

YSE_C_API YseDspProcessor* yse_dsp_table_lookup_create(void) {
  return make<Table>("yse_dsp_table_lookup_create");
}
YSE_C_API YseStatus yse_dsp_table_lookup_set_buffer(YseDspProcessor* p,
                                                    YseDspSampleBuffer* buffer) {
  return bind_state<Table>("yse_dsp_table_lookup_set_buffer", p, buffer);
}
YSE_C_API void yse_dsp_table_lookup_set_channel(YseDspProcessor* p, unsigned int channel) {
  with<Table>(p, [&](DSP::tableLookup& f) { f.channel(channel); });
}
YSE_C_API unsigned int yse_dsp_table_lookup_get_channel(YseDspProcessor* p) {
  return query<Table>(p, 0u, [](DSP::tableLookup& f) { return f.channel(); });
}
YSE_C_API void yse_dsp_table_lookup_set_interp(YseDspProcessor* p, YseDspTableInterp interp) {
  if (!in_enum(interp, YSE_DSP_TABLE_INTERP_ROUND)) return;
  with<Table>(p, [&](DSP::tableLookup& f) {
    f.interp(static_cast<DSP::tableLookup::interpolation>(interp));
  });
}
YSE_C_API YseDspTableInterp yse_dsp_table_lookup_get_interp(YseDspProcessor* p) {
  return query<Table>(p, YSE_DSP_TABLE_INTERP_NONE, [](DSP::tableLookup& f) {
    return static_cast<YseDspTableInterp>(f.interp());
  });
}
YSE_C_API void yse_dsp_table_lookup_set_extend(YseDspProcessor* p, YseDspTableExtend extend) {
  if (!in_enum(extend, YSE_DSP_TABLE_HOLD)) return;
  with<Table>(
      p, [&](DSP::tableLookup& f) { f.extend(static_cast<DSP::tableLookup::outOfRange>(extend)); });
}
YSE_C_API YseDspTableExtend yse_dsp_table_lookup_get_extend(YseDspProcessor* p) {
  return query<Table>(p, YSE_DSP_TABLE_ZERO, [](DSP::tableLookup& f) {
    return static_cast<YseDspTableExtend>(f.extend());
  });
}
YSE_C_API void yse_dsp_table_lookup_set_mode(YseDspProcessor* p, YseDspTableMode mode) {
  if (!in_enum(mode, YSE_DSP_TABLE_RANDOM)) return;
  with<Table>(p,
              [&](DSP::tableLookup& f) { f.mode(static_cast<DSP::tableLookup::inputMode>(mode)); });
}
YSE_C_API YseDspTableMode yse_dsp_table_lookup_get_mode(YseDspProcessor* p) {
  return query<Table>(p, YSE_DSP_TABLE_LOOKUP,
                      [](DSP::tableLookup& f) { return static_cast<YseDspTableMode>(f.mode()); });
}
YSE_C_API void yse_dsp_table_lookup_set_trigger(YseDspProcessor* p, YseDspTableTrigger trigger) {
  if (!in_enum(trigger, YSE_DSP_TABLE_TRIGGER_CHANGE)) return;
  with<Table>(p, [&](DSP::tableLookup& f) {
    f.trigger(static_cast<DSP::tableLookup::triggerMode>(trigger));
  });
}
YSE_C_API YseDspTableTrigger yse_dsp_table_lookup_get_trigger(YseDspProcessor* p) {
  return query<Table>(p, YSE_DSP_TABLE_TRIGGER_RISING, [](DSP::tableLookup& f) {
    return static_cast<YseDspTableTrigger>(f.trigger());
  });
}
YSE_C_API void yse_dsp_table_lookup_set_input_map(YseDspProcessor* p, float lo, float hi) {
  with<Table>(p, [&](DSP::tableLookup& f) { f.inputMap(lo, hi); });
}
YSE_C_API void yse_dsp_table_lookup_clear_input_map(YseDspProcessor* p) {
  with<Table>(p, [](DSP::tableLookup& f) { f.clearInputMap(); });
}
YSE_C_API int yse_dsp_table_lookup_has_input_map(YseDspProcessor* p) {
  return query<Table>(p, 0, [](DSP::tableLookup& f) { return f.hasInputMap() ? 1 : 0; });
}
YSE_C_API void yse_dsp_table_lookup_set_output_scale(YseDspProcessor* p, float lo, float hi) {
  with<Table>(p, [&](DSP::tableLookup& f) { f.outputScale(lo, hi); });
}
YSE_C_API void yse_dsp_table_lookup_clear_output_scale(YseDspProcessor* p) {
  with<Table>(p, [](DSP::tableLookup& f) { f.clearOutputScale(); });
}
YSE_C_API int yse_dsp_table_lookup_has_output_scale(YseDspProcessor* p) {
  return query<Table>(p, 0, [](DSP::tableLookup& f) { return f.hasOutputScale() ? 1 : 0; });
}
YSE_C_API void yse_dsp_table_lookup_set_range(YseDspProcessor* p, int range) {
  with<Table>(p, [&](DSP::tableLookup& f) { f.range(range); });
}
YSE_C_API int yse_dsp_table_lookup_get_range(YseDspProcessor* p) {
  return query<Table>(p, 0, [](DSP::tableLookup& f) { return f.range(); });
}
YSE_C_API void yse_dsp_table_lookup_set_signed_range(YseDspProcessor* p, int on) {
  with<Table>(p, [&](DSP::tableLookup& f) { f.signedRange(on != 0); });
}
YSE_C_API int yse_dsp_table_lookup_get_signed_range(YseDspProcessor* p) {
  return query<Table>(p, 0, [](DSP::tableLookup& f) { return f.signedRange() ? 1 : 0; });
}
YSE_C_API void yse_dsp_table_lookup_seed(YseDspProcessor* p, unsigned int seed) {
  with<Table>(p, [&](DSP::tableLookup& f) { f.seed(seed); });
}
YSE_C_API void yse_dsp_table_lookup_set_value(YseDspProcessor* p, float value) {
  pinned<Table>(p, 0, [&](DSP::tableLookup& f, const DSP::sampleView& view) {
    f.set(view, value);
    return 0;
  });
}
YSE_C_API void yse_dsp_table_lookup_go_to(YseDspProcessor* p, float index) {
  with<Table>(p, [&](DSP::tableLookup& f) { f.goTo(index); });
}
YSE_C_API void yse_dsp_table_lookup_next(YseDspProcessor* p) {
  pinned<Table>(p, 0, [](DSP::tableLookup& f, const DSP::sampleView& view) {
    f.next(view);
    return 0;
  });
}
YSE_C_API void yse_dsp_table_lookup_prev(YseDspProcessor* p) {
  pinned<Table>(p, 0, [](DSP::tableLookup& f, const DSP::sampleView& view) {
    f.prev(view);
    return 0;
  });
}
YSE_C_API void yse_dsp_table_lookup_draw(YseDspProcessor* p) {
  pinned<Table>(p, 0, [](DSP::tableLookup& f, const DSP::sampleView& view) {
    f.draw(view);
    return 0;
  });
}
YSE_C_API double yse_dsp_table_lookup_get_position(YseDspProcessor* p) {
  return pinned<Table>(
      p, 0.0, [](DSP::tableLookup& f, const DSP::sampleView& view) { return f.position(view); });
}
YSE_C_API unsigned int yse_dsp_table_lookup_process(YseDspProcessor* p, const float* in, float* out,
                                                    unsigned int length) {
  if (in == nullptr || out == nullptr) return 0;
  return streamed<Table>(p, length,
                         [&](Table& h, const DSP::sampleView& view, unsigned o, unsigned n) {
                           emit(h.object(view, stage(h.scratch[0], in + o, n)), out + o, n);
                         });
}
YSE_C_API unsigned int yse_dsp_table_lookup_process_position(YseDspProcessor* p, float* out,
                                                             unsigned int length) {
  if (out == nullptr) return 0;
  return streamed<Table>(p, length,
                         [&](Table& h, const DSP::sampleView& view, unsigned o, unsigned n) {
                           emit(h.object(view, n), out + o, n);
                         });
}
YSE_C_API float yse_dsp_table_lookup_read(YseDspProcessor* p, double index) {
  return pinned<Table>(p, 0.f, [&](DSP::tableLookup& f, const DSP::sampleView& view) {
    return f.read(view, index);
  });
}

// ─── transferLookup ─────────────────────────────────────────────────────

YSE_C_API YseDspProcessor* yse_dsp_transfer_lookup_create(void) {
  return make<Transfer>("yse_dsp_transfer_lookup_create");
}
YSE_C_API YseStatus yse_dsp_transfer_lookup_set_buffer(YseDspProcessor* p,
                                                       YseDspSampleBuffer* buffer) {
  return bind_state<Transfer>("yse_dsp_transfer_lookup_set_buffer", p, buffer);
}
YSE_C_API void yse_dsp_transfer_lookup_set_channel(YseDspProcessor* p, unsigned int channel) {
  with<Transfer>(p, [&](DSP::transferLookup& f) { f.channel(channel); });
}
YSE_C_API unsigned int yse_dsp_transfer_lookup_get_channel(YseDspProcessor* p) {
  return query<Transfer>(p, 0u, [](DSP::transferLookup& f) { return f.channel(); });
}
YSE_C_API void yse_dsp_transfer_lookup_set_offset(YseDspProcessor* p, int frames) {
  with<Transfer>(p, [&](DSP::transferLookup& f) { f.offset(frames); });
}
YSE_C_API int yse_dsp_transfer_lookup_get_offset(YseDspProcessor* p) {
  return query<Transfer>(p, 0, [](DSP::transferLookup& f) { return f.offset(); });
}
YSE_C_API void yse_dsp_transfer_lookup_set_size(YseDspProcessor* p, int frames) {
  with<Transfer>(p, [&](DSP::transferLookup& f) { f.size(frames); });
}
YSE_C_API int yse_dsp_transfer_lookup_get_size(YseDspProcessor* p) {
  return query<Transfer>(p, 0, [](DSP::transferLookup& f) { return f.size(); });
}
YSE_C_API float yse_dsp_transfer_lookup_read(YseDspProcessor* p, float x) {
  return pinned<Transfer>(
      p, 0.f, [&](DSP::transferLookup& f, const DSP::sampleView& view) { return f.read(view, x); });
}
YSE_C_API unsigned int yse_dsp_transfer_lookup_process(YseDspProcessor* p, const float* in,
                                                       float* out, unsigned int length) {
  if (in == nullptr || out == nullptr) return 0;
  return streamed<Transfer>(p, length,
                            [&](Transfer& h, const DSP::sampleView& view, unsigned o, unsigned n) {
                              emit(h.object(view, stage(h.scratch[0], in + o, n)), out + o, n);
                            });
}
YSE_C_API unsigned int yse_dsp_transfer_lookup_process_value(YseDspProcessor* p, float x,
                                                             float* out, unsigned int length) {
  if (out == nullptr) return 0;
  return streamed<Transfer>(p, length,
                            [&](Transfer& h, const DSP::sampleView& view, unsigned o, unsigned n) {
                              emit(h.object(view, x, n), out + o, n);
                            });
}

// ─── waveReader ─────────────────────────────────────────────────────────

YSE_C_API YseDspProcessor* yse_dsp_wave_reader_create(unsigned int channels) {
  return make<Wave>("yse_dsp_wave_reader_create", channels);
}
YSE_C_API YseStatus yse_dsp_wave_reader_set_buffer(YseDspProcessor* p, YseDspSampleBuffer* buffer) {
  return bind_state<Wave>("yse_dsp_wave_reader_set_buffer", p, buffer);
}
YSE_C_API YseStatus yse_dsp_wave_reader_set_channels(YseDspProcessor* p, unsigned int channels) {
  return set_channels<Wave>("yse_dsp_wave_reader_set_channels", p, channels);
}
YSE_C_API unsigned int yse_dsp_wave_reader_get_channels(YseDspProcessor* p) {
  return query<Wave>(p, 0u, [](DSP::waveReader& f) { return f.channels(); });
}
YSE_C_API void yse_dsp_wave_reader_set_start(YseDspProcessor* p, float ms) {
  with<Wave>(p, [&](DSP::waveReader& f) { f.start(ms); });
}
YSE_C_API float yse_dsp_wave_reader_get_start(YseDspProcessor* p) {
  return query<Wave>(p, 0.f, [](DSP::waveReader& f) { return f.start(); });
}
YSE_C_API void yse_dsp_wave_reader_set_end(YseDspProcessor* p, float ms) {
  with<Wave>(p, [&](DSP::waveReader& f) { f.end(ms); });
}
YSE_C_API float yse_dsp_wave_reader_get_end(YseDspProcessor* p) {
  return query<Wave>(p, 0.f, [](DSP::waveReader& f) { return f.end(); });
}
YSE_C_API void yse_dsp_wave_reader_set_rows(YseDspProcessor* p, unsigned int rows) {
  with<Wave>(p, [&](DSP::waveReader& f) { f.rows(rows); });
}
YSE_C_API unsigned int yse_dsp_wave_reader_get_rows(YseDspProcessor* p) {
  return query<Wave>(p, 0u, [](DSP::waveReader& f) { return f.rows(); });
}
YSE_C_API void yse_dsp_wave_reader_set_interp(YseDspProcessor* p, YseDspWaveInterp interp) {
  if (!in_enum(interp, YSE_DSP_WAVE_INTERP_HERMITE)) return;
  with<Wave>(p, [&](DSP::waveReader& f) {
    f.interp(static_cast<DSP::waveReader::interpolation>(interp));
  });
}
YSE_C_API YseDspWaveInterp yse_dsp_wave_reader_get_interp(YseDspProcessor* p) {
  return query<Wave>(p, YSE_DSP_WAVE_INTERP_NONE,
                     [](DSP::waveReader& f) { return static_cast<YseDspWaveInterp>(f.interp()); });
}
YSE_C_API void yse_dsp_wave_reader_set_bias(YseDspProcessor* p, float bias) {
  with<Wave>(p, [&](DSP::waveReader& f) { f.bias(bias); });
}
YSE_C_API float yse_dsp_wave_reader_get_bias(YseDspProcessor* p) {
  return query<Wave>(p, 0.f, [](DSP::waveReader& f) { return f.bias(); });
}
YSE_C_API void yse_dsp_wave_reader_set_tension(YseDspProcessor* p, float tension) {
  with<Wave>(p, [&](DSP::waveReader& f) { f.tension(tension); });
}
YSE_C_API float yse_dsp_wave_reader_get_tension(YseDspProcessor* p) {
  return query<Wave>(p, 0.f, [](DSP::waveReader& f) { return f.tension(); });
}
YSE_C_API float yse_dsp_wave_reader_read(YseDspProcessor* p, unsigned int channel, float phase,
                                         float row_phase) {
  return pinned<Wave>(p, 0.f, [&](DSP::waveReader& f, const DSP::sampleView& view) {
    return f.read(view, channel, phase, row_phase);
  });
}
YSE_C_API unsigned int yse_dsp_wave_reader_process(YseDspProcessor* p, const float* phase,
                                                   float* const* outs, unsigned int count,
                                                   unsigned int length) {
  if (phase == nullptr || (outs == nullptr && count > 0)) return 0;
  return streamed<Wave>(p, length,
                        [&](Wave& h, const DSP::sampleView& view, unsigned o, unsigned n) {
                          h.object(view, stage(h.scratch[0], phase + o, n));
                          emit_planar([&](unsigned k) -> DSP::buffer& { return h.object.out(k); },
                                      h.object.channels(), outs, count, o, n);
                        });
}
YSE_C_API unsigned int yse_dsp_wave_reader_process_rows(YseDspProcessor* p, const float* phase,
                                                        const float* row_phase, float* const* outs,
                                                        unsigned int count, unsigned int length) {
  if (phase == nullptr || row_phase == nullptr || (outs == nullptr && count > 0)) return 0;
  return streamed<Wave>(
      p, length, [&](Wave& h, const DSP::sampleView& view, unsigned o, unsigned n) {
        h.object(view, stage(h.scratch[0], phase + o, n), stage(h.scratch[1], row_phase + o, n));
        emit_planar([&](unsigned k) -> DSP::buffer& { return h.object.out(k); },
                    h.object.channels(), outs, count, o, n);
      });
}

// ─── firFilter ──────────────────────────────────────────────────────────

YSE_C_API YseDspProcessor* yse_dsp_fir_filter_create(void) {
  return make<Fir>("yse_dsp_fir_filter_create");
}
YSE_C_API YseStatus yse_dsp_fir_filter_set_buffer(YseDspProcessor* p, YseDspSampleBuffer* buffer) {
  return bind_state<Fir>("yse_dsp_fir_filter_set_buffer", p, buffer);
}
YSE_C_API void yse_dsp_fir_filter_set_channel(YseDspProcessor* p, unsigned int channel) {
  with<Fir>(p, [&](DSP::firFilter& f) { f.channel(channel); });
}
YSE_C_API unsigned int yse_dsp_fir_filter_get_channel(YseDspProcessor* p) {
  return query<Fir>(p, 0u, [](DSP::firFilter& f) { return f.channel(); });
}
YSE_C_API void yse_dsp_fir_filter_set_offset(YseDspProcessor* p, int frames) {
  with<Fir>(p, [&](DSP::firFilter& f) { f.offset(frames); });
}
YSE_C_API int yse_dsp_fir_filter_get_offset(YseDspProcessor* p) {
  return query<Fir>(p, 0, [](DSP::firFilter& f) { return f.offset(); });
}
YSE_C_API void yse_dsp_fir_filter_set_size(YseDspProcessor* p, int taps) {
  with<Fir>(p, [&](DSP::firFilter& f) { f.size(taps); });
}
YSE_C_API int yse_dsp_fir_filter_get_size(YseDspProcessor* p) {
  return query<Fir>(p, 0, [](DSP::firFilter& f) { return f.size(); });
}
YSE_C_API void yse_dsp_fir_filter_clear(YseDspProcessor* p) {
  with<Fir>(p, [](DSP::firFilter& f) { f.clear(); });
}
YSE_C_API unsigned int yse_dsp_fir_filter_get_taps(YseDspProcessor* p) {
  return query<Fir>(p, 0u, [](DSP::firFilter& f) { return f.taps(); });
}
YSE_C_API unsigned int yse_dsp_fir_filter_process(YseDspProcessor* p, const float* in, float* out,
                                                  unsigned int length) {
  if (in == nullptr || out == nullptr) return 0;
  return streamed<Fir>(p, length, [&](Fir& h, const DSP::sampleView& view, unsigned o, unsigned n) {
    emit(h.object(view, stage(h.scratch[0], in + o, n)), out + o, n);
  });
}
YSE_C_API unsigned int yse_dsp_fir_filter_process_value(YseDspProcessor* p, float x, float* out,
                                                        unsigned int length) {
  if (out == nullptr) return 0;
  return streamed<Fir>(p, length, [&](Fir& h, const DSP::sampleView& view, unsigned o, unsigned n) {
    emit(h.object(view, x, n), out + o, n);
  });
}

// ─── stutter ────────────────────────────────────────────────────────────

YSE_C_API YseDspProcessor* yse_dsp_stutter_create(unsigned int capacity, unsigned int outputs) {
  return make<Stutter>("yse_dsp_stutter_create", capacity, outputs);
}
YSE_C_API unsigned int yse_dsp_stutter_get_capacity(YseDspProcessor* p) {
  return query<Stutter>(p, 0u, [](DSP::stutter& f) { return f.capacity(); });
}
YSE_C_API unsigned int yse_dsp_stutter_get_outputs(YseDspProcessor* p) {
  return query<Stutter>(p, 0u, [](DSP::stutter& f) { return f.outputs(); });
}
YSE_C_API void yse_dsp_stutter_set_max_size(YseDspProcessor* p, unsigned int samples) {
  with<Stutter>(p, [&](DSP::stutter& f) { f.maxSize(samples); });
}
YSE_C_API unsigned int yse_dsp_stutter_get_max_size(YseDspProcessor* p) {
  return query<Stutter>(p, 0u, [](DSP::stutter& f) { return f.maxSize(); });
}
YSE_C_API void yse_dsp_stutter_set_size(YseDspProcessor* p, unsigned int samples) {
  with<Stutter>(p, [&](DSP::stutter& f) { f.size(samples); });
}
YSE_C_API unsigned int yse_dsp_stutter_get_size(YseDspProcessor* p) {
  return query<Stutter>(p, 0u, [](DSP::stutter& f) { return f.size(); });
}
YSE_C_API void yse_dsp_stutter_set_polarity(YseDspProcessor* p, int positive) {
  with<Stutter>(p, [&](DSP::stutter& f) { f.polarity(positive != 0); });
}
YSE_C_API int yse_dsp_stutter_get_polarity(YseDspProcessor* p) {
  return query<Stutter>(p, 0, [](DSP::stutter& f) { return f.polarity() ? 1 : 0; });
}
YSE_C_API void yse_dsp_stutter_set_copy_rate(YseDspProcessor* p, unsigned int samples) {
  with<Stutter>(p, [&](DSP::stutter& f) { f.copyRate(samples); });
}
YSE_C_API unsigned int yse_dsp_stutter_get_copy_rate(YseDspProcessor* p) {
  return query<Stutter>(p, 0u, [](DSP::stutter& f) { return f.copyRate(); });
}
YSE_C_API void yse_dsp_stutter_set_amp_variation(YseDspProcessor* p, float amount) {
  with<Stutter>(p, [&](DSP::stutter& f) { f.ampVariation(amount); });
}
YSE_C_API float yse_dsp_stutter_get_amp_variation(YseDspProcessor* p) {
  return query<Stutter>(p, 0.f, [](DSP::stutter& f) { return f.ampVariation(); });
}
YSE_C_API void yse_dsp_stutter_set_dropout_chance(YseDspProcessor* p, float percent) {
  with<Stutter>(p, [&](DSP::stutter& f) { f.dropoutChance(percent); });
}
YSE_C_API float yse_dsp_stutter_get_dropout_chance(YseDspProcessor* p) {
  return query<Stutter>(p, 0.f, [](DSP::stutter& f) { return f.dropoutChance(); });
}
YSE_C_API void yse_dsp_stutter_set_repeat_chance(YseDspProcessor* p, float percent) {
  with<Stutter>(p, [&](DSP::stutter& f) { f.repeatChance(percent); });
}
YSE_C_API float yse_dsp_stutter_get_repeat_chance(YseDspProcessor* p) {
  return query<Stutter>(p, 0.f, [](DSP::stutter& f) { return f.repeatChance(); });
}
YSE_C_API void yse_dsp_stutter_seed(YseDspProcessor* p, unsigned int seed) {
  with<Stutter>(p, [&](DSP::stutter& f) { f.seed(seed); });
}
YSE_C_API void yse_dsp_stutter_trigger(YseDspProcessor* p) {
  with<Stutter>(p, [](DSP::stutter& f) { f.trigger(); });
}
YSE_C_API void yse_dsp_stutter_clear(YseDspProcessor* p) {
  with<Stutter>(p, [](DSP::stutter& f) { f.clear(); });
}
YSE_C_API unsigned int yse_dsp_stutter_get_length(YseDspProcessor* p) {
  return query<Stutter>(p, 0u, [](DSP::stutter& f) { return f.length(); });
}
YSE_C_API int yse_dsp_stutter_get_dropped_out(YseDspProcessor* p) {
  return query<Stutter>(p, 0, [](DSP::stutter& f) { return f.droppedOut() ? 1 : 0; });
}
YSE_C_API float yse_dsp_stutter_get_gain(YseDspProcessor* p) {
  return query<Stutter>(p, 0.f, [](DSP::stutter& f) { return f.gain(); });
}
YSE_C_API int yse_dsp_stutter_get_copying(YseDspProcessor* p) {
  return query<Stutter>(p, 0, [](DSP::stutter& f) { return f.copying() ? 1 : 0; });
}
YSE_C_API unsigned int yse_dsp_stutter_get_fragment(YseDspProcessor* p, float* out,
                                                    unsigned int capacity) {
  return query<Stutter>(p, 0u, [&](DSP::stutter& f) {
    const unsigned n = f.length();
    if (out != nullptr) {
      for (unsigned i = 0; i < std::min(n, capacity); ++i)
        out[i] = f.fragment(i);
    }
    return n;
  });
}
YSE_C_API unsigned int yse_dsp_stutter_process(YseDspProcessor* p, const float* in,
                                               const float* trigger, const float* const* phases,
                                               unsigned int phase_count, float* const* outs,
                                               unsigned int count, unsigned int length) {
  if (in == nullptr || (phases == nullptr && phase_count > 0) || (outs == nullptr && count > 0))
    return 0;
  return yse_c::processor::drive<Stutter>(p, length, [&](Stutter& h, unsigned o, unsigned n) {
    std::array<DSP::stutter::signal, DSP::stutter::MAX_OUTPUTS> at_phase{};
    for (unsigned k = 0; k < h.object.outputs(); ++k)
      at_phase[k] = signal_at(k < phase_count ? phases[k] : nullptr, o);
    h.object(n, signal_at(in, o), signal_at(trigger, o), at_phase.data());
    emit_planar([&](unsigned k) -> DSP::buffer& { return h.object.out(k); }, h.object.outputs(),
                outs, count, o, n);
  });
}
YSE_C_API unsigned int yse_dsp_stutter_process_phase(YseDspProcessor* p, const float* in,
                                                     const float* trigger, const float* phase,
                                                     float* const* outs, unsigned int count,
                                                     unsigned int length) {
  if (in == nullptr || (outs == nullptr && count > 0)) return 0;
  return yse_c::processor::drive<Stutter>(p, length, [&](Stutter& h, unsigned o, unsigned n) {
    std::array<DSP::stutter::signal, DSP::stutter::MAX_OUTPUTS> at_phase{};
    for (unsigned k = 0; k < h.object.outputs(); ++k)
      at_phase[k] = signal_at(phase, o);
    h.object(n, signal_at(in, o), signal_at(trigger, o), at_phase.data());
    emit_planar([&](unsigned k) -> DSP::buffer& { return h.object.out(k); }, h.object.outputs(),
                outs, count, o, n);
  });
}
YSE_C_API unsigned int yse_dsp_stutter_copy_to(YseDspProcessor* p, YseDspProcessor* writer,
                                               unsigned int channel, unsigned int frame) {
  DSP::stutter* f = object<Stutter>(p);
  DSP::sampleBufferWriter* w = claim<sample_writer>(writer);
  if (f == nullptr || w == nullptr) return 0;
  DSP::sampleWriteView view = w->pin();
  return f->copyTo(view, channel, frame);
}

// ─── bufferRecorder ─────────────────────────────────────────────────────

YSE_C_API YseDspProcessor* yse_dsp_buffer_recorder_create(void) {
  return make<Recorder>("yse_dsp_buffer_recorder_create");
}
YSE_C_API YseStatus yse_dsp_buffer_recorder_set_buffer(YseDspProcessor* p,
                                                       YseDspSampleBuffer* buffer) {
  return bind_state<Recorder>("yse_dsp_buffer_recorder_set_buffer", p, buffer);
}
YSE_C_API void yse_dsp_buffer_recorder_record(YseDspProcessor* p, int on) {
  with<Recorder>(p, [&](DSP::bufferRecorder& f) { f.record(on != 0); });
}
YSE_C_API int yse_dsp_buffer_recorder_get_recording(YseDspProcessor* p) {
  return query<Recorder>(p, 0, [](DSP::bufferRecorder& f) { return f.recording() ? 1 : 0; });
}
YSE_C_API void yse_dsp_buffer_recorder_set_append(YseDspProcessor* p, int on) {
  with<Recorder>(p, [&](DSP::bufferRecorder& f) { f.append(on != 0); });
}
YSE_C_API int yse_dsp_buffer_recorder_get_append(YseDspProcessor* p) {
  return query<Recorder>(p, 0, [](DSP::bufferRecorder& f) { return f.append() ? 1 : 0; });
}
YSE_C_API void yse_dsp_buffer_recorder_set_loop(YseDspProcessor* p, int on) {
  with<Recorder>(p, [&](DSP::bufferRecorder& f) { f.loop(on != 0); });
}
YSE_C_API int yse_dsp_buffer_recorder_get_loop(YseDspProcessor* p) {
  return query<Recorder>(p, 0, [](DSP::bufferRecorder& f) { return f.loop() ? 1 : 0; });
}
YSE_C_API void yse_dsp_buffer_recorder_set_loop_points(YseDspProcessor* p, float start_ms,
                                                       float end_ms) {
  with<Recorder>(p, [&](DSP::bufferRecorder& f) { f.loopPoints(start_ms, end_ms); });
}
YSE_C_API void yse_dsp_buffer_recorder_set_loop_start(YseDspProcessor* p, float ms) {
  with<Recorder>(p, [&](DSP::bufferRecorder& f) { f.loopStart(ms); });
}
YSE_C_API float yse_dsp_buffer_recorder_get_loop_start(YseDspProcessor* p) {
  return query<Recorder>(p, 0.f, [](DSP::bufferRecorder& f) { return f.loopStart(); });
}
YSE_C_API void yse_dsp_buffer_recorder_set_loop_end(YseDspProcessor* p, float ms) {
  with<Recorder>(p, [&](DSP::bufferRecorder& f) { f.loopEnd(ms); });
}
YSE_C_API float yse_dsp_buffer_recorder_get_loop_end(YseDspProcessor* p) {
  return query<Recorder>(p, 0.f, [](DSP::bufferRecorder& f) { return f.loopEnd(); });
}
YSE_C_API void yse_dsp_buffer_recorder_reset(YseDspProcessor* p) {
  with<Recorder>(p, [](DSP::bufferRecorder& f) { f.reset(); });
}
YSE_C_API int yse_dsp_buffer_recorder_get_region(YseDspProcessor* p, unsigned int* start,
                                                 unsigned int* end) {
  return pinned<Recorder>(p, 0, [&](DSP::bufferRecorder& f, const DSP::sampleWriteView& view) {
    const DSP::sampleRegion r = f.region(view);
    if (start != nullptr) *start = r.start;
    if (end != nullptr) *end = r.end;
    return 1;
  });
}
YSE_C_API unsigned int yse_dsp_buffer_recorder_get_position(YseDspProcessor* p) {
  return query<Recorder>(p, 0u, [](DSP::bufferRecorder& f) { return f.position(); });
}
YSE_C_API unsigned int yse_dsp_buffer_recorder_process_channels(YseDspProcessor* p,
                                                                const float* const* ins,
                                                                unsigned int count, float* sync,
                                                                unsigned int length) {
  if (ins == nullptr && count > 0) return 0;
  const unsigned used = std::min<unsigned>(count, DSP::bufferRecorder::MAX_CHANNELS);
  return streamed<Recorder>(p, length,
                            [&](Recorder& h, DSP::sampleWriteView& view, unsigned o, unsigned n) {
                              std::array<DSP::buffer*, DSP::bufferRecorder::MAX_CHANNELS> inputs{};
                              for (unsigned c = 0; c < used; ++c) {
                                DSP::buffer& b = h.scratch[c];
                                if (ins[c] != nullptr) {
                                  stage(b, ins[c] + o, n);
                                } else {
                                  b.resize(n);
                                  std::memset(b.getPtr(), 0, sizeof(float) * n);
                                }
                                inputs[c] = &b;
                              }
                              DSP::buffer& out = h.object(view, inputs.data(), used);
                              emit(out, at(sync, o), n);
                            });
}
YSE_C_API unsigned int yse_dsp_buffer_recorder_process(YseDspProcessor* p, const float* in,
                                                       float* sync, unsigned int length) {
  if (in == nullptr) return 0;
  const float* one[1] = {in};
  return yse_dsp_buffer_recorder_process_channels(p, one, 1, sync, length);
}

// ─── bufferPlayer ───────────────────────────────────────────────────────

YSE_C_API YseDspProcessor* yse_dsp_buffer_player_create(unsigned int channels) {
  return make<Player>("yse_dsp_buffer_player_create", channels);
}
YSE_C_API YseStatus yse_dsp_buffer_player_set_buffer(YseDspProcessor* p,
                                                     YseDspSampleBuffer* buffer) {
  return bind_state<Player>("yse_dsp_buffer_player_set_buffer", p, buffer);
}
YSE_C_API YseStatus yse_dsp_buffer_player_set_channels(YseDspProcessor* p, unsigned int channels) {
  return set_channels<Player>("yse_dsp_buffer_player_set_channels", p, channels);
}
YSE_C_API unsigned int yse_dsp_buffer_player_get_channels(YseDspProcessor* p) {
  return query<Player>(p, 0u, [](DSP::bufferPlayer& f) { return f.channels(); });
}
YSE_C_API void yse_dsp_buffer_player_start(YseDspProcessor* p, float start_ms, float end_ms,
                                           float duration_ms) {
  with<Player>(p, [&](DSP::bufferPlayer& f) { f.start(start_ms, end_ms, duration_ms); });
  sync_done(p);
}
YSE_C_API void yse_dsp_buffer_player_stop(YseDspProcessor* p) {
  with<Player>(p, [](DSP::bufferPlayer& f) { f.stop(); });
  if (Player* h = get<Player>(p)) h->state.done = false;
}
YSE_C_API void yse_dsp_buffer_player_pause(YseDspProcessor* p) {
  with<Player>(p, [](DSP::bufferPlayer& f) { f.pause(); });
  if (Player* h = get<Player>(p)) h->state.done = false;
}
YSE_C_API void yse_dsp_buffer_player_resume(YseDspProcessor* p) {
  with<Player>(p, [](DSP::bufferPlayer& f) { f.resume(); });
  if (Player* h = get<Player>(p)) h->state.done = false;
}
YSE_C_API int yse_dsp_buffer_player_get_playing(YseDspProcessor* p) {
  return query<Player>(p, 0, [](DSP::bufferPlayer& f) { return f.playing() ? 1 : 0; });
}
YSE_C_API int yse_dsp_buffer_player_get_paused(YseDspProcessor* p) {
  return query<Player>(p, 0, [](DSP::bufferPlayer& f) { return f.paused() ? 1 : 0; });
}
YSE_C_API int yse_dsp_buffer_player_get_done(YseDspProcessor* p) {
  Player* h = get<Player>(p);
  return h != nullptr && h->state.done ? 1 : 0;
}
YSE_C_API double yse_dsp_buffer_player_get_position(YseDspProcessor* p) {
  return query<Player>(p, 0.0, [](DSP::bufferPlayer& f) { return f.position(); });
}
YSE_C_API void yse_dsp_buffer_player_set_loop(YseDspProcessor* p, int on) {
  with<Player>(p, [&](DSP::bufferPlayer& f) { f.loop(on != 0); });
}
YSE_C_API int yse_dsp_buffer_player_get_loop(YseDspProcessor* p) {
  return query<Player>(p, 0, [](DSP::bufferPlayer& f) { return f.loop() ? 1 : 0; });
}
YSE_C_API void yse_dsp_buffer_player_set_loop_interp(YseDspProcessor* p, int on) {
  with<Player>(p, [&](DSP::bufferPlayer& f) { f.loopInterp(on != 0); });
}
YSE_C_API int yse_dsp_buffer_player_get_loop_interp(YseDspProcessor* p) {
  return query<Player>(p, 0, [](DSP::bufferPlayer& f) { return f.loopInterp() ? 1 : 0; });
}
YSE_C_API void yse_dsp_buffer_player_set_interp_time(YseDspProcessor* p, float ms) {
  with<Player>(p, [&](DSP::bufferPlayer& f) { f.interpTime(ms); });
}
YSE_C_API float yse_dsp_buffer_player_get_interp_time(YseDspProcessor* p) {
  return query<Player>(p, 0.f, [](DSP::bufferPlayer& f) { return f.interpTime(); });
}
YSE_C_API unsigned int yse_dsp_buffer_player_process(YseDspProcessor* p, float* const* outs,
                                                     unsigned int count, unsigned int length) {
  return player_blocks(
      p, outs, count, length,
      [](Player& h, const DSP::sampleView& view, unsigned, unsigned n) { h.object(view, n); });
}
YSE_C_API unsigned int yse_dsp_buffer_player_process_positions(YseDspProcessor* p,
                                                               const float* positions_ms,
                                                               float* const* outs,
                                                               unsigned int count,
                                                               unsigned int length) {
  if (positions_ms == nullptr) return 0;
  return player_blocks(p, outs, count, length,
                       [&](Player& h, const DSP::sampleView& view, unsigned o, unsigned n) {
                         h.object(view, stage(h.scratch[0], positions_ms + o, n));
                       });
}

// ─── groovePlayer ───────────────────────────────────────────────────────

YSE_C_API YseDspProcessor* yse_dsp_groove_player_create(unsigned int channels) {
  return make<Groove>("yse_dsp_groove_player_create", channels);
}
YSE_C_API YseStatus yse_dsp_groove_player_set_buffer(YseDspProcessor* p,
                                                     YseDspSampleBuffer* buffer) {
  return bind_state<Groove>("yse_dsp_groove_player_set_buffer", p, buffer);
}
YSE_C_API YseStatus yse_dsp_groove_player_set_channels(YseDspProcessor* p, unsigned int channels) {
  return set_channels<Groove>("yse_dsp_groove_player_set_channels", p, channels);
}
YSE_C_API unsigned int yse_dsp_groove_player_get_channels(YseDspProcessor* p) {
  return query<Groove>(p, 0u, [](DSP::groovePlayer& f) { return f.channels(); });
}
YSE_C_API void yse_dsp_groove_player_set_position(YseDspProcessor* p, float ms) {
  with<Groove>(p, [&](DSP::groovePlayer& f) { f.position(ms); });
}
YSE_C_API double yse_dsp_groove_player_get_position(YseDspProcessor* p) {
  return query<Groove>(p, 0.0, [](DSP::groovePlayer& f) { return f.position(); });
}
YSE_C_API void yse_dsp_groove_player_start_loop(YseDspProcessor* p) {
  with<Groove>(p, [](DSP::groovePlayer& f) { f.startLoop(); });
}
YSE_C_API void yse_dsp_groove_player_end_loop(YseDspProcessor* p) {
  with<Groove>(p, [](DSP::groovePlayer& f) { f.endLoop(); });
}
YSE_C_API void yse_dsp_groove_player_stop(YseDspProcessor* p) {
  with<Groove>(p, [](DSP::groovePlayer& f) { f.stop(); });
}
YSE_C_API int yse_dsp_groove_player_get_playing(YseDspProcessor* p) {
  return query<Groove>(p, 0, [](DSP::groovePlayer& f) { return f.playing() ? 1 : 0; });
}
YSE_C_API void yse_dsp_groove_player_set_loop_points(YseDspProcessor* p, float start_ms,
                                                     float end_ms) {
  with<Groove>(p, [&](DSP::groovePlayer& f) { f.loopPoints(start_ms, end_ms); });
}
YSE_C_API void yse_dsp_groove_player_set_loop_start(YseDspProcessor* p, float ms) {
  with<Groove>(p, [&](DSP::groovePlayer& f) { f.loopStart(ms); });
}
YSE_C_API float yse_dsp_groove_player_get_loop_start(YseDspProcessor* p) {
  return query<Groove>(p, 0.f, [](DSP::groovePlayer& f) { return f.loopStart(); });
}
YSE_C_API void yse_dsp_groove_player_set_loop_end(YseDspProcessor* p, float ms) {
  with<Groove>(p, [&](DSP::groovePlayer& f) { f.loopEnd(ms); });
}
YSE_C_API float yse_dsp_groove_player_get_loop_end(YseDspProcessor* p) {
  return query<Groove>(p, 0.f, [](DSP::groovePlayer& f) { return f.loopEnd(); });
}
YSE_C_API void yse_dsp_groove_player_reset(YseDspProcessor* p) {
  with<Groove>(p, [](DSP::groovePlayer& f) { f.reset(); });
}
YSE_C_API void yse_dsp_groove_player_set_loop(YseDspProcessor* p, YseDspGrooveLoop mode) {
  if (!in_enum(mode, YSE_DSP_GROOVE_LOOP_PENDULUM)) return;
  with<Groove>(p, [&](DSP::groovePlayer& f) { f.loop(static_cast<DSP::GROOVE_LOOP>(mode)); });
}
YSE_C_API YseDspGrooveLoop yse_dsp_groove_player_get_loop(YseDspProcessor* p) {
  return query<Groove>(p, YSE_DSP_GROOVE_LOOP_OFF, [](DSP::groovePlayer& f) {
    return static_cast<YseDspGrooveLoop>(f.loop());
  });
}
YSE_C_API void yse_dsp_groove_player_set_loop_interp(YseDspProcessor* p, int on) {
  with<Groove>(p, [&](DSP::groovePlayer& f) { f.loopInterp(on != 0); });
}
YSE_C_API int yse_dsp_groove_player_get_loop_interp(YseDspProcessor* p) {
  return query<Groove>(p, 0, [](DSP::groovePlayer& f) { return f.loopInterp() ? 1 : 0; });
}
YSE_C_API void yse_dsp_groove_player_set_interp_time(YseDspProcessor* p, float ms) {
  with<Groove>(p, [&](DSP::groovePlayer& f) { f.interpTime(ms); });
}
YSE_C_API float yse_dsp_groove_player_get_interp_time(YseDspProcessor* p) {
  return query<Groove>(p, 0.f, [](DSP::groovePlayer& f) { return f.interpTime(); });
}
YSE_C_API unsigned int yse_dsp_groove_player_process(YseDspProcessor* p, const float* speed,
                                                     float* const* outs, unsigned int count,
                                                     float* sync, unsigned int length) {
  if (speed == nullptr) return 0;
  return play<Groove>(p, outs, count, sync, length,
                      [&](Groove& h, const DSP::sampleView& view, unsigned o, unsigned n) {
                        h.object(view, stage(h.scratch[0], speed + o, n));
                      });
}
YSE_C_API unsigned int yse_dsp_groove_player_process_speed(YseDspProcessor* p, float speed,
                                                           float* const* outs, unsigned int count,
                                                           float* sync, unsigned int length) {
  return play<Groove>(p, outs, count, sync, length,
                      [&](Groove& h, const DSP::sampleView& view, unsigned, unsigned n) {
                        h.object(view, speed, n);
                      });
}
YSE_C_API unsigned int yse_dsp_groove_player_process_phase(YseDspProcessor* p, const float* phases,
                                                           float* const* outs, unsigned int count,
                                                           float* sync, unsigned int length) {
  if (phases == nullptr) return 0;
  return play<Groove>(p, outs, count, sync, length,
                      [&](Groove& h, const DSP::sampleView& view, unsigned o, unsigned n) {
                        h.object.phase(view, stage(h.scratch[0], phases + o, n));
                      });
}
YSE_C_API unsigned int yse_dsp_groove_player_process_phase_value(YseDspProcessor* p, float at_phase,
                                                                 float* const* outs,
                                                                 unsigned int count, float* sync,
                                                                 unsigned int length) {
  return play<Groove>(p, outs, count, sync, length,
                      [&](Groove& h, const DSP::sampleView& view, unsigned, unsigned n) {
                        h.object.phase(view, at_phase, n);
                      });
}

// ─── timeStretch ────────────────────────────────────────────────────────

YSE_C_API YseDspProcessor* yse_dsp_time_stretch_create(void) {
  return make<Stretch>("yse_dsp_time_stretch_create");
}
YSE_C_API void yse_dsp_time_stretch_set_stretch(YseDspProcessor* p, float factor) {
  with<Stretch>(p, [&](DSP::timeStretch& f) { f.stretch(factor); });
}
YSE_C_API float yse_dsp_time_stretch_get_stretch(YseDspProcessor* p) {
  return query<Stretch>(p, 0.f, [](DSP::timeStretch& f) { return f.stretch(); });
}
YSE_C_API void yse_dsp_time_stretch_set_pitch(YseDspProcessor* p, float factor) {
  with<Stretch>(p, [&](DSP::timeStretch& f) { f.pitch(factor); });
}
YSE_C_API float yse_dsp_time_stretch_get_pitch(YseDspProcessor* p) {
  return query<Stretch>(p, 0.f, [](DSP::timeStretch& f) { return f.pitch(); });
}
YSE_C_API void yse_dsp_time_stretch_set_cents(YseDspProcessor* p, float cents) {
  with<Stretch>(p, [&](DSP::timeStretch& f) { f.cents(cents); });
}
YSE_C_API void yse_dsp_time_stretch_set_quality(YseDspProcessor* p, YseDspStretchQuality quality) {
  if (!in_enum(quality, YSE_DSP_STRETCH_BEST)) return;
  with<Stretch>(
      p, [&](DSP::timeStretch& f) { f.quality(static_cast<DSP::timeStretch::QUALITY>(quality)); });
}
YSE_C_API YseDspStretchQuality yse_dsp_time_stretch_get_quality(YseDspProcessor* p) {
  return query<Stretch>(p, YSE_DSP_STRETCH_BASIC, [](DSP::timeStretch& f) {
    return static_cast<YseDspStretchQuality>(f.quality());
  });
}
YSE_C_API void yse_dsp_time_stretch_set_mode(YseDspProcessor* p, YseDspStretchMode mode) {
  if (!in_enum(mode, YSE_DSP_STRETCH_EFFICIENT)) return;
  with<Stretch>(p, [&](DSP::timeStretch& f) { f.mode(static_cast<DSP::timeStretch::MODE>(mode)); });
}
YSE_C_API YseDspStretchMode yse_dsp_time_stretch_get_mode(YseDspProcessor* p) {
  return query<Stretch>(p, YSE_DSP_STRETCH_MODE_BASIC, [](DSP::timeStretch& f) {
    return static_cast<YseDspStretchMode>(f.mode());
  });
}
YSE_C_API void yse_dsp_time_stretch_set_pitch_correction(YseDspProcessor* p, int on) {
  with<Stretch>(p, [&](DSP::timeStretch& f) { f.pitchCorrection(on != 0); });
}
YSE_C_API int yse_dsp_time_stretch_get_pitch_correction(YseDspProcessor* p) {
  return query<Stretch>(p, 0, [](DSP::timeStretch& f) { return f.pitchCorrection() ? 1 : 0; });
}
YSE_C_API void yse_dsp_time_stretch_set_standard_pitch(YseDspProcessor* p, float hz) {
  with<Stretch>(p, [&](DSP::timeStretch& f) { f.standardPitch(hz); });
}
YSE_C_API float yse_dsp_time_stretch_get_standard_pitch(YseDspProcessor* p) {
  return query<Stretch>(p, 0.f, [](DSP::timeStretch& f) { return f.standardPitch(); });
}
YSE_C_API void yse_dsp_time_stretch_set_slur_time(YseDspProcessor* p, float ms) {
  with<Stretch>(p, [&](DSP::timeStretch& f) { f.slurTime(ms); });
}
YSE_C_API float yse_dsp_time_stretch_get_slur_time(YseDspProcessor* p) {
  return query<Stretch>(p, 0.f, [](DSP::timeStretch& f) { return f.slurTime(); });
}
YSE_C_API int yse_dsp_time_stretch_set_markers(YseDspProcessor* p,
                                               const YseDspStretchMarker* markers,
                                               unsigned int count, YseDspStretchMarkerError* error,
                                               size_t* at_index) {
  DSP::timeStretch* f = object<Stretch>(p);
  if (f == nullptr || (markers == nullptr && count > 0)) return 0;
  return guard<int>("yse_dsp_time_stretch_set_markers", 0, [&]() {
    std::vector<DSP::timeStretch::marker> list(count);
    for (unsigned i = 0; i < count; ++i) {
      list[i].source = markers[i].source;
      list[i].destination = markers[i].destination;
      list[i].pitch = markers[i].pitch;
    }
    const DSP::timeStretch::MARKER_ERROR e = f->markers(list, at_index);
    if (error != nullptr) *error = static_cast<YseDspStretchMarkerError>(e);
    return e == DSP::timeStretch::MARKERS_OK ? 1 : 0;
  });
}
YSE_C_API unsigned int yse_dsp_time_stretch_get_markers(YseDspProcessor* p,
                                                        YseDspStretchMarker* out,
                                                        unsigned int capacity) {
  return query<Stretch>(p, 0u, [&](DSP::timeStretch& f) {
    const auto& list = f.markers();
    const auto n = static_cast<unsigned>(list.size());
    if (out != nullptr) {
      for (unsigned i = 0; i < std::min(n, capacity); ++i) {
        out[i].source = list[i].source;
        out[i].destination = list[i].destination;
        out[i].pitch = list[i].pitch;
      }
    }
    return n;
  });
}
YSE_C_API void yse_dsp_time_stretch_clear_markers(YseDspProcessor* p) {
  with<Stretch>(p, [](DSP::timeStretch& f) { f.clearMarkers(); });
}
YSE_C_API const char* yse_dsp_time_stretch_describe(YseDspStretchMarkerError error) {
  if (!in_enum(error, YSE_DSP_MARKER_PITCH)) return "unknown marker error";
  return DSP::timeStretch::describe(static_cast<DSP::timeStretch::MARKER_ERROR>(error));
}
YSE_C_API unsigned int yse_dsp_time_stretch_output_frames(YseDspProcessor* p, unsigned int frames) {
  return query<Stretch>(p, 0u, [&](DSP::timeStretch& f) { return f.outputFrames(frames); });
}
YSE_C_API unsigned int yse_dsp_time_stretch_frame_size(YseDspProcessor* p, float rate) {
  return query<Stretch>(p, 0u, [&](DSP::timeStretch& f) { return f.frameSize(rate); });
}
YSE_C_API unsigned int yse_dsp_time_stretch_overlap(YseDspProcessor* p) {
  return query<Stretch>(p, 0u, [](DSP::timeStretch& f) { return f.overlap(); });
}
YSE_C_API unsigned int yse_dsp_time_stretch_render(YseDspProcessor* p, const float* input,
                                                   unsigned int frames, float rate, float* output,
                                                   unsigned int capacity,
                                                   YseDspStretchProgressCallback progress,
                                                   void* user_data) {
  DSP::timeStretch* f = object<Stretch>(p);
  if (f == nullptr || input == nullptr || frames == 0) return 0;
  return guard<unsigned int>("yse_dsp_time_stretch_render", 0u, [&]() -> unsigned {
    progressBridge bridge{progress, user_data};
    std::vector<float> result;
    const bool ok = f->render(input, frames, rate, result,
                              progress != nullptr ? &forward_progress : nullptr, &bridge);
    if (!ok) return 0;
    const auto n = static_cast<unsigned>(result.size());
    if (output != nullptr)
      std::memcpy(output, result.data(), sizeof(float) * std::min(n, capacity));
    return n;
  });
}
YSE_C_API YseStatus yse_dsp_time_stretch_process(YseDspProcessor* p, YseDspSampleBuffer* source,
                                                 YseDspSampleBuffer* target,
                                                 YseDspStretchProgressCallback progress,
                                                 void* user_data) {
  DSP::timeStretch* f = object<Stretch>(p);
  if (f == nullptr || source == nullptr || target == nullptr) return YSE_ERR_INVALID_HANDLE;
  return guard<YseStatus>("yse_dsp_time_stretch_process", YSE_ERR_EXCEPTION, [&]() {
    progressBridge bridge{progress, user_data};
    if (f->process(*source->buffer, *target->buffer,
                   progress != nullptr ? &forward_progress : nullptr, &bridge))
      return YSE_OK;
    yse_c::set_last_error("yse_dsp_time_stretch_process: empty source, or stopped by the callback");
    return YSE_ERR_GENERIC;
  });
}

// ─── waveformView ───────────────────────────────────────────────────────

YSE_C_API YseDspProcessor* yse_dsp_waveform_view_create(void) {
  return make<Waveform>("yse_dsp_waveform_view_create");
}
YSE_C_API void yse_dsp_waveform_view_set_shape(YseDspProcessor* p, unsigned int frames,
                                               float sample_rate) {
  with<Waveform>(p, [&](DSP::waveformView& v) { v.shape(frames, sample_rate); });
}
YSE_C_API unsigned int yse_dsp_waveform_view_get_frames(YseDspProcessor* p) {
  return query<Waveform>(p, 0u, [](DSP::waveformView& v) { return v.frames(); });
}
YSE_C_API float yse_dsp_waveform_view_get_sample_rate(YseDspProcessor* p) {
  return query<Waveform>(p, 0.f, [](DSP::waveformView& v) { return v.sampleRate(); });
}
YSE_C_API double yse_dsp_waveform_view_get_buffer_length(YseDspProcessor* p) {
  return query<Waveform>(p, 0.0, [](DSP::waveformView& v) { return v.bufferLength(); });
}
YSE_C_API int yse_dsp_waveform_view_set_display_start(YseDspProcessor* p, double ms,
                                                      YseDspWaveformEvent* event) {
  return view_event(p, event, [&](DSP::waveformView& v) { return v.displayStart(ms); });
}
YSE_C_API double yse_dsp_waveform_view_get_display_start(YseDspProcessor* p) {
  return query<Waveform>(p, 0.0, [](DSP::waveformView& v) { return v.displayStart(); });
}
YSE_C_API int yse_dsp_waveform_view_set_display_length(YseDspProcessor* p, double ms,
                                                       YseDspWaveformEvent* event) {
  return view_event(p, event, [&](DSP::waveformView& v) { return v.displayLength(ms); });
}
YSE_C_API double yse_dsp_waveform_view_get_display_length(YseDspProcessor* p) {
  return query<Waveform>(p, 0.0, [](DSP::waveformView& v) { return v.displayLength(); });
}
YSE_C_API int yse_dsp_waveform_view_get_whole_buffer(YseDspProcessor* p) {
  return query<Waveform>(p, 0, [](DSP::waveformView& v) { return v.wholeBuffer() ? 1 : 0; });
}
YSE_C_API int yse_dsp_waveform_view_set_selection_start(YseDspProcessor* p, double ms,
                                                        YseDspWaveformEvent* event) {
  return view_event(p, event, [&](DSP::waveformView& v) { return v.selectionStart(ms); });
}
YSE_C_API double yse_dsp_waveform_view_get_selection_start(YseDspProcessor* p) {
  return query<Waveform>(p, 0.0, [](DSP::waveformView& v) { return v.selectionStart(); });
}
YSE_C_API int yse_dsp_waveform_view_set_selection_end(YseDspProcessor* p, double ms,
                                                      YseDspWaveformEvent* event) {
  return view_event(p, event, [&](DSP::waveformView& v) { return v.selectionEnd(ms); });
}
YSE_C_API double yse_dsp_waveform_view_get_selection_end(YseDspProcessor* p) {
  return query<Waveform>(p, 0.0, [](DSP::waveformView& v) { return v.selectionEnd(); });
}
YSE_C_API int yse_dsp_waveform_view_link(YseDspProcessor* p, double start, double length,
                                         double selection_start, double selection_end,
                                         YseDspWaveformEvent* event) {
  return view_event(p, event, [&](DSP::waveformView& v) {
    return v.link(start, length, selection_start, selection_end);
  });
}
YSE_C_API int yse_dsp_waveform_view_reset(YseDspProcessor* p, YseDspWaveformEvent* event) {
  return view_event(p, event, [](DSP::waveformView& v) { return v.reset(); });
}
YSE_C_API int yse_dsp_waveform_view_undo(YseDspProcessor* p, YseDspWaveformEvent* event) {
  return view_event(p, event, [](DSP::waveformView& v) { return v.undo(); });
}
YSE_C_API int yse_dsp_waveform_view_mouse(YseDspProcessor* p, float x, float y,
                                          YseDspWaveformMouse state, YseDspProcessor* writer,
                                          YseDspWaveformEvent* event) {
  if (!in_enum(state, YSE_DSP_WAVEFORM_DRAG)) return 0;
  DSP::waveformView* v = object<Waveform>(p);
  const optionalWriter w = optional_writer(writer);
  if (v == nullptr || !w.ok) return 0;
  const auto mouse = static_cast<DSP::waveformView::MOUSE>(state);
  if (w.writer == nullptr) return put_event(v->mouse(x, y, mouse), event);
  DSP::sampleWriteView view = w.writer->pin();
  return put_event(v->mouse(x, y, mouse, &view), event);
}
YSE_C_API void yse_dsp_waveform_view_set_line(YseDspProcessor* p, double position) {
  with<Waveform>(p, [&](DSP::waveformView& v) { v.line(position); });
}
YSE_C_API double yse_dsp_waveform_view_get_line(YseDspProcessor* p) {
  return query<Waveform>(p, 0.0, [](DSP::waveformView& v) { return v.line(); });
}
YSE_C_API void yse_dsp_waveform_view_set_line_unit(YseDspProcessor* p, YseDspWaveformUnit unit) {
  if (!in_enum(unit, YSE_DSP_WAVEFORM_BPM)) return;
  with<Waveform>(
      p, [&](DSP::waveformView& v) { v.lineUnit(static_cast<DSP::waveformView::UNIT>(unit)); });
}
YSE_C_API YseDspWaveformUnit yse_dsp_waveform_view_get_line_unit(YseDspProcessor* p) {
  return query<Waveform>(p, YSE_DSP_WAVEFORM_MS, [](DSP::waveformView& v) {
    return static_cast<YseDspWaveformUnit>(v.lineUnit());
  });
}
YSE_C_API void yse_dsp_waveform_view_set_mode(YseDspProcessor* p, YseDspWaveformMode mode) {
  if (!in_enum(mode, YSE_DSP_WAVEFORM_DRAW)) return;
  with<Waveform>(p,
                 [&](DSP::waveformView& v) { v.mode(static_cast<DSP::waveformView::MODE>(mode)); });
}
YSE_C_API YseDspWaveformMode yse_dsp_waveform_view_get_mode(YseDspProcessor* p) {
  return query<Waveform>(p, YSE_DSP_WAVEFORM_NONE, [](DSP::waveformView& v) {
    return static_cast<YseDspWaveformMode>(v.mode());
  });
}
YSE_C_API void yse_dsp_waveform_view_set_output(YseDspProcessor* p, YseDspWaveformOutput output) {
  if (!in_enum(output, YSE_DSP_WAVEFORM_OUTPUT_CONTINUOUS)) return;
  with<Waveform>(
      p, [&](DSP::waveformView& v) { v.output(static_cast<DSP::waveformView::OUTPUT>(output)); });
}
YSE_C_API YseDspWaveformOutput yse_dsp_waveform_view_get_output(YseDspProcessor* p) {
  return query<Waveform>(p, YSE_DSP_WAVEFORM_OUTPUT_NONE, [](DSP::waveformView& v) {
    return static_cast<YseDspWaveformOutput>(v.output());
  });
}
YSE_C_API void yse_dsp_waveform_view_set_quiet(YseDspProcessor* p, int on) {
  with<Waveform>(p, [&](DSP::waveformView& v) { v.quiet(on != 0); });
}
YSE_C_API int yse_dsp_waveform_view_get_quiet(YseDspProcessor* p) {
  return query<Waveform>(p, 0, [](DSP::waveformView& v) { return v.quiet() ? 1 : 0; });
}
YSE_C_API void yse_dsp_waveform_view_set_snap(YseDspProcessor* p, YseDspWaveformSnap snap) {
  if (!in_enum(snap, YSE_DSP_WAVEFORM_SNAP_ZERO)) return;
  with<Waveform>(p,
                 [&](DSP::waveformView& v) { v.snap(static_cast<DSP::waveformView::SNAP>(snap)); });
}
YSE_C_API YseDspWaveformSnap yse_dsp_waveform_view_get_snap(YseDspProcessor* p) {
  return query<Waveform>(p, YSE_DSP_WAVEFORM_SNAP_NONE, [](DSP::waveformView& v) {
    return static_cast<YseDspWaveformSnap>(v.snap());
  });
}
YSE_C_API void yse_dsp_waveform_view_set_grid(YseDspProcessor* p, double spacing) {
  with<Waveform>(p, [&](DSP::waveformView& v) { v.grid(spacing); });
}
YSE_C_API double yse_dsp_waveform_view_get_grid(YseDspProcessor* p) {
  return query<Waveform>(p, 0.0, [](DSP::waveformView& v) { return v.grid(); });
}
YSE_C_API double yse_dsp_waveform_view_get_grid_spacing(YseDspProcessor* p) {
  return query<Waveform>(p, 0.0, [](DSP::waveformView& v) { return v.gridSpacing(); });
}
YSE_C_API void yse_dsp_waveform_view_set_ticks(YseDspProcessor* p, unsigned int ticks) {
  with<Waveform>(p, [&](DSP::waveformView& v) { v.ticks(ticks); });
}
YSE_C_API unsigned int yse_dsp_waveform_view_get_ticks(YseDspProcessor* p) {
  return query<Waveform>(p, 0u, [](DSP::waveformView& v) { return v.ticks(); });
}
YSE_C_API void yse_dsp_waveform_view_set_offset(YseDspProcessor* p, double ms) {
  with<Waveform>(p, [&](DSP::waveformView& v) { v.offset(ms); });
}
YSE_C_API double yse_dsp_waveform_view_get_offset(YseDspProcessor* p) {
  return query<Waveform>(p, 0.0, [](DSP::waveformView& v) { return v.offset(); });
}
YSE_C_API void yse_dsp_waveform_view_set_unit(YseDspProcessor* p, YseDspWaveformUnit unit) {
  if (!in_enum(unit, YSE_DSP_WAVEFORM_BPM)) return;
  with<Waveform>(p,
                 [&](DSP::waveformView& v) { v.unit(static_cast<DSP::waveformView::UNIT>(unit)); });
}
YSE_C_API YseDspWaveformUnit yse_dsp_waveform_view_get_unit(YseDspProcessor* p) {
  return query<Waveform>(p, YSE_DSP_WAVEFORM_MS, [](DSP::waveformView& v) {
    return static_cast<YseDspWaveformUnit>(v.unit());
  });
}
YSE_C_API void yse_dsp_waveform_view_set_tempo(YseDspProcessor* p, double bpm,
                                               unsigned int beats_per_bar) {
  with<Waveform>(p, [&](DSP::waveformView& v) { v.tempo(bpm, beats_per_bar); });
}
YSE_C_API double yse_dsp_waveform_view_get_tempo(YseDspProcessor* p) {
  return query<Waveform>(p, 0.0, [](DSP::waveformView& v) { return v.tempo(); });
}
YSE_C_API unsigned int yse_dsp_waveform_view_get_beats(YseDspProcessor* p) {
  return query<Waveform>(p, 0u, [](DSP::waveformView& v) { return v.beats(); });
}
YSE_C_API int yse_dsp_waveform_view_fit_tempo(YseDspProcessor* p, YseDspWaveformEvent* event) {
  return view_event(p, event, [](DSP::waveformView& v) { return v.fitTempo(); });
}
YSE_C_API void yse_dsp_waveform_view_set_vertical_zoom(YseDspProcessor* p, float zoom) {
  with<Waveform>(p, [&](DSP::waveformView& v) { v.verticalZoom(zoom); });
}
YSE_C_API float yse_dsp_waveform_view_get_vertical_zoom(YseDspProcessor* p) {
  return query<Waveform>(p, 0.f, [](DSP::waveformView& v) { return v.verticalZoom(); });
}
YSE_C_API void yse_dsp_waveform_view_set_vertical_offset(YseDspProcessor* p, float where) {
  with<Waveform>(p, [&](DSP::waveformView& v) { v.verticalOffset(where); });
}
YSE_C_API float yse_dsp_waveform_view_get_vertical_offset(YseDspProcessor* p) {
  return query<Waveform>(p, 0.f, [](DSP::waveformView& v) { return v.verticalOffset(); });
}
YSE_C_API void yse_dsp_waveform_view_set_clip_draw(YseDspProcessor* p, int on) {
  with<Waveform>(p, [&](DSP::waveformView& v) { v.clipDraw(on != 0); });
}
YSE_C_API int yse_dsp_waveform_view_get_clip_draw(YseDspProcessor* p) {
  return query<Waveform>(p, 0, [](DSP::waveformView& v) { return v.clipDraw() ? 1 : 0; });
}
YSE_C_API void yse_dsp_waveform_view_set_zoom_down(YseDspProcessor* p, int on) {
  with<Waveform>(p, [&](DSP::waveformView& v) { v.zoomDown(on != 0); });
}
YSE_C_API int yse_dsp_waveform_view_get_zoom_down(YseDspProcessor* p) {
  return query<Waveform>(p, 0, [](DSP::waveformView& v) { return v.zoomDown() ? 1 : 0; });
}
YSE_C_API void yse_dsp_waveform_view_set_channel(YseDspProcessor* p, unsigned int channel) {
  with<Waveform>(p, [&](DSP::waveformView& v) { v.channel(channel); });
}
YSE_C_API unsigned int yse_dsp_waveform_view_get_channel(YseDspProcessor* p) {
  return query<Waveform>(p, 0u, [](DSP::waveformView& v) { return v.channel(); });
}
YSE_C_API float yse_dsp_waveform_view_amplitude(YseDspProcessor* p, float y) {
  return query<Waveform>(p, 0.f, [&](DSP::waveformView& v) { return v.amplitude(y); });
}
YSE_C_API double yse_dsp_waveform_view_snapped(YseDspProcessor* p, double ms,
                                               YseDspProcessor* writer) {
  DSP::waveformView* v = object<Waveform>(p);
  const optionalWriter w = optional_writer(writer);
  if (v == nullptr || !w.ok) return 0.0;
  if (w.writer == nullptr) return v->snapped(ms);
  const DSP::sampleWriteView view = w.writer->pin();
  return v->snapped(ms, &view);
}

} // extern "C"
