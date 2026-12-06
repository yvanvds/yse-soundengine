#include "yse_c/yse_dsp_sample_buffer.h"
#include "yse_dsp_sample_buffer_internal.hpp"

#include <cstring>
#include <string>

namespace {
  namespace DSP = YSE::DSP;
  using yse_c::guard;
  using yse_c::guard_string;
  using yse_c::processor::get;
  using yse_c::processor::in_enum;
  using yse_c::processor::make;
  using yse_c::sampling::claim;
  using yse_c::sampling::sample_reader;
  using yse_c::sampling::sample_writer;
  using yse_c::sampling::wrap;

  static_assert(sizeof(unsigned long long) >= sizeof(std::uint64_t),
                "yse_dsp_sample_buffer.h: an id or version must fit unsigned long long");

  // snprintf-style copy: at most cap - 1 bytes and a terminator; returns the
  // full length.
  size_t copy_string(const std::string& src, char* out, size_t cap) noexcept {
    if (out != nullptr && cap > 0) {
      const size_t n = src.size() < cap - 1 ? src.size() : cap - 1;
      std::memcpy(out, src.data(), n);
      out[n] = '\0';
    }
    return src.size();
  }

  size_t empty_string(char* out, size_t cap) noexcept {
    if (out != nullptr && cap > 0) out[0] = '\0';
    return 0;
  }

  // A string getter: `body()` gives the string; NULL handles and throws are
  // the empty string.
  template <typename T, typename F>
  size_t string_of(const char* where, T* handle, char* out, size_t cap, F&& body) noexcept {
    if (handle == nullptr) return empty_string(out, cap);
    return guard_string(where, out, cap, [&]() { return copy_string(body(), out, cap); });
  }

  // A change of the buffer behind `h`: YSE_OK after `body(buffer)`, or the
  // status the documented refusals and the exception barrier give.
  template <typename F> YseStatus change(const char* where, YseDspSampleBuffer* h, F&& body) {
    if (h == nullptr) return YSE_ERR_INVALID_HANDLE;
    return guard<YseStatus>(where, YSE_ERR_EXCEPTION,
                            [&]() -> YseStatus { return body(*h->buffer); });
  }

  // The same for a set.
  template <typename F> YseStatus change_set(const char* where, YseDspSampleSet* h, F&& body) {
    if (h == nullptr) return YSE_ERR_INVALID_HANDLE;
    return guard<YseStatus>(where, YSE_ERR_EXCEPTION, [&]() -> YseStatus { return body(*h->set); });
  }

  YseDspSampleSet* wrap_set(std::shared_ptr<DSP::sampleBufferSet> set) {
    if (set == nullptr) return nullptr;
    return new YseDspSampleSet{std::move(set)}; // NOLINT(cppcoreguidelines-owning-memory)
  }

  void copy_loop(const DSP::sampleLoop& from, YseDspSampleLoop& to) noexcept {
    to.defined = from.defined ? 1 : 0;
    to.start = from.start;
    to.end = from.end;
  }

  // A reader or writer bound to `buffer`, NULL with yse_last_error() set
  // when it could not be made or bound.
  template <typename H> YseDspProcessor* make_bound(const char* where, YseDspSampleBuffer* buffer) {
    YseDspProcessor* p = make<H>(where);
    if (p == nullptr || buffer == nullptr) return p;
    const bool bound = guard<bool>(where, false, [&]() {
      get<H>(p)->object.bind(buffer);
      return true;
    });
    if (bound) return p;
    yse_dsp_processor_destroy(p);
    return nullptr;
  }

  template <typename H>
  YseStatus rebind(const char* where, YseDspProcessor* p, YseDspSampleBuffer* buffer) {
    H* h = get<H>(p);
    if (h == nullptr) return YSE_ERR_INVALID_HANDLE;
    return guard<YseStatus>(where, YSE_ERR_EXCEPTION, [&]() {
      h->object.bind(buffer);
      return YSE_OK;
    });
  }

  template <typename View> int shape_of(const View& view, YseDspSampleShape* out) noexcept {
    out->channels = view.channels();
    out->frames = view.frames();
    out->sample_rate = view.sampleRate();
    out->version = view.version();
    return 1;
  }

  // The reads a reader and a writer share: one pin, one copy.
  template <typename View>
  unsigned copy_out(const View& view, unsigned channel, unsigned start, float* out,
                    unsigned count) noexcept {
    if (out == nullptr || channel >= view.channels() || start >= view.frames()) return 0;
    const unsigned n = std::min(count, view.frames() - start);
    for (unsigned i = 0; i < n; ++i)
      out[i] = view.at(channel, start + i);
    return n;
  }
} // namespace

extern "C" {

// ─── getting a buffer ───────────────────────────────────────────────────

YSE_C_API YseDspSampleBuffer* yse_dsp_sample_buffer_create(unsigned int channels,
                                                           unsigned int frames, float sample_rate) {
  return guard<YseDspSampleBuffer*>("yse_dsp_sample_buffer_create", nullptr, [&]() {
    return wrap(DSP::sampleBuffer::create(channels, frames, sample_rate));
  });
}
YSE_C_API YseDspSampleBuffer* yse_dsp_sample_buffer_acquire(const char* name, int* created) {
  if (created != nullptr) *created = 0;
  if (name == nullptr) {
    yse_c::set_last_error("yse_dsp_sample_buffer_acquire: NULL name");
    return nullptr;
  }
  return guard<YseDspSampleBuffer*>("yse_dsp_sample_buffer_acquire", nullptr, [&]() {
    bool made = false;
    YseDspSampleBuffer* h = wrap(DSP::sampleBufferRegistry::acquire(name, &made));
    if (created != nullptr) *created = made ? 1 : 0;
    return h;
  });
}
YSE_C_API YseDspSampleBuffer* yse_dsp_sample_buffer_find(const char* name) {
  if (name == nullptr) return nullptr;
  return guard<YseDspSampleBuffer*>("yse_dsp_sample_buffer_find", nullptr,
                                    [&]() { return wrap(DSP::sampleBufferRegistry::find(name)); });
}
YSE_C_API YseDspSampleBuffer* yse_dsp_sample_buffer_find_by_id(unsigned long long id) {
  return guard<YseDspSampleBuffer*>("yse_dsp_sample_buffer_find_by_id", nullptr, [&]() {
    return wrap(DSP::sampleBufferRegistry::findById(static_cast<std::uint64_t>(id)));
  });
}
YSE_C_API YseDspSampleBuffer* yse_dsp_sample_buffer_share(YseDspSampleBuffer* buffer) {
  if (buffer == nullptr) return nullptr;
  return guard<YseDspSampleBuffer*>("yse_dsp_sample_buffer_share", nullptr,
                                    [&]() { return wrap(buffer->buffer); });
}
YSE_C_API void yse_dsp_sample_buffer_destroy(YseDspSampleBuffer* buffer) {
  delete buffer; // NOLINT(cppcoreguidelines-owning-memory)
}
YSE_C_API int yse_dsp_sample_buffer_same(YseDspSampleBuffer* a, YseDspSampleBuffer* b) {
  return a != nullptr && b != nullptr && a->buffer == b->buffer ? 1 : 0;
}
YSE_C_API size_t yse_dsp_sample_buffer_registry_count(void) {
  return guard<size_t>("yse_dsp_sample_buffer_registry_count", 0,
                       []() { return DSP::sampleBufferRegistry::count(); });
}
YSE_C_API void yse_dsp_sample_buffer_registry_collect(void) {
  yse_c::guard_void("yse_dsp_sample_buffer_registry_collect",
                    []() { DSP::sampleBufferRegistry::collect(); });
}

// ─── state ──────────────────────────────────────────────────────────────

YSE_C_API size_t yse_dsp_sample_buffer_get_name(YseDspSampleBuffer* buffer, char* out,
                                                size_t capacity) {
  if (buffer == nullptr) return empty_string(out, capacity);
  return copy_string(buffer->buffer->name(), out, capacity);
}
YSE_C_API unsigned long long yse_dsp_sample_buffer_get_id(YseDspSampleBuffer* buffer) {
  return buffer != nullptr ? buffer->buffer->id() : 0ULL;
}
YSE_C_API unsigned int yse_dsp_sample_buffer_get_channels(YseDspSampleBuffer* buffer) {
  return buffer != nullptr ? buffer->buffer->channels() : 0u;
}
YSE_C_API unsigned int yse_dsp_sample_buffer_get_frames(YseDspSampleBuffer* buffer) {
  return buffer != nullptr ? buffer->buffer->frames() : 0u;
}
YSE_C_API float yse_dsp_sample_buffer_get_sample_rate(YseDspSampleBuffer* buffer) {
  return buffer != nullptr ? buffer->buffer->sampleRate() : 0.f;
}
YSE_C_API float yse_dsp_sample_buffer_get_length_ms(YseDspSampleBuffer* buffer) {
  return buffer != nullptr ? buffer->buffer->lengthMs() : 0.f;
}
YSE_C_API unsigned long long yse_dsp_sample_buffer_get_version(YseDspSampleBuffer* buffer) {
  return buffer != nullptr ? buffer->buffer->version() : 0ULL;
}
YSE_C_API unsigned long long yse_dsp_sample_buffer_get_writes(YseDspSampleBuffer* buffer) {
  return buffer != nullptr ? buffer->buffer->writes() : 0ULL;
}
YSE_C_API int yse_dsp_sample_buffer_get_info(YseDspSampleBuffer* buffer,
                                             YseDspSampleBufferInfo* out) {
  if (buffer == nullptr || out == nullptr) return 0;
  return guard<int>("yse_dsp_sample_buffer_get_info", 0, [&]() {
    const DSP::sampleBufferInfo info = buffer->buffer->info();
    YseDspSampleBufferInfo c{};
    c.channels = info.channels;
    c.frames = info.frames;
    c.sample_rate = info.sampleRate;
    c.length_ms = info.lengthMs;
    c.version = info.version;
    c.has_file = info.hasFile() ? 1 : 0;
    c.file_channels = info.fileChannels;
    const DSP::sampleInstrument& in = info.instrument;
    c.instrument.defined = in.defined ? 1 : 0;
    c.instrument.base_note = in.baseNote;
    c.instrument.detune = in.detune;
    c.instrument.key_low = in.keyLow;
    c.instrument.key_high = in.keyHigh;
    c.instrument.velocity_low = in.velocityLow;
    c.instrument.velocity_high = in.velocityHigh;
    c.instrument.gain = in.gain;
    copy_loop(in.sustainLoop, c.instrument.sustain_loop);
    copy_loop(in.releaseLoop, c.instrument.release_loop);
    *out = c;
    return 1;
  });
}
YSE_C_API size_t yse_dsp_sample_buffer_get_file_path(YseDspSampleBuffer* buffer, char* out,
                                                     size_t capacity) {
  return string_of("yse_dsp_sample_buffer_get_file_path", buffer, out, capacity,
                   [&]() { return buffer->buffer->info().filePath; });
}
YSE_C_API size_t yse_dsp_sample_buffer_get_file_name(YseDspSampleBuffer* buffer, char* out,
                                                     size_t capacity) {
  return string_of("yse_dsp_sample_buffer_get_file_name", buffer, out, capacity,
                   [&]() { return buffer->buffer->info().fileName(); });
}

// ─── files ──────────────────────────────────────────────────────────────

YSE_C_API YseStatus yse_dsp_sample_buffer_read(YseDspSampleBuffer* buffer, const char* path,
                                               float start_ms, float duration_ms, int channels) {
  if (path == nullptr && buffer != nullptr) return YSE_ERR_INVALID_ARGUMENT;
  return change("yse_dsp_sample_buffer_read", buffer, [&](DSP::sampleBuffer& b) {
    if (b.read(path, start_ms, duration_ms, channels)) return YSE_OK;
    yse_c::set_last_error(std::string("yse_dsp_sample_buffer_read: cannot read ") + path);
    return YSE_ERR_FILE_NOT_FOUND;
  });
}
YSE_C_API YseStatus yse_dsp_sample_buffer_replace(YseDspSampleBuffer* buffer, const char* path) {
  if (path == nullptr && buffer != nullptr) return YSE_ERR_INVALID_ARGUMENT;
  return change("yse_dsp_sample_buffer_replace", buffer, [&](DSP::sampleBuffer& b) {
    if (b.replace(path)) return YSE_OK;
    yse_c::set_last_error(std::string("yse_dsp_sample_buffer_replace: cannot read ") + path);
    return YSE_ERR_FILE_NOT_FOUND;
  });
}
YSE_C_API YseStatus yse_dsp_sample_buffer_write(YseDspSampleBuffer* buffer, const char* path,
                                                YseDspSampleFile format) {
  if (buffer != nullptr && (path == nullptr || !in_enum(format, YSE_DSP_SAMPLE_FILE_FLAC)))
    return YSE_ERR_INVALID_ARGUMENT;
  return change("yse_dsp_sample_buffer_write", buffer, [&](DSP::sampleBuffer& b) {
    if (b.write(path, static_cast<DSP::SAMPLE_FILE>(format))) return YSE_OK;
    yse_c::set_last_error(std::string("yse_dsp_sample_buffer_write: cannot write ") + path);
    return YSE_ERR_GENERIC;
  });
}

// ─── changes ────────────────────────────────────────────────────────────

YSE_C_API YseStatus yse_dsp_sample_buffer_set_size(YseDspSampleBuffer* buffer, unsigned int frames,
                                                   int channels) {
  return change("yse_dsp_sample_buffer_set_size", buffer, [&](DSP::sampleBuffer& b) {
    b.setSize(frames, channels);
    return YSE_OK;
  });
}
YSE_C_API YseStatus yse_dsp_sample_buffer_set_size_ms(YseDspSampleBuffer* buffer, float ms,
                                                      int channels) {
  return change("yse_dsp_sample_buffer_set_size_ms", buffer, [&](DSP::sampleBuffer& b) {
    b.setSizeMs(ms, channels);
    return YSE_OK;
  });
}
YSE_C_API YseStatus yse_dsp_sample_buffer_set_sample_rate(YseDspSampleBuffer* buffer, float rate) {
  return change("yse_dsp_sample_buffer_set_sample_rate", buffer, [&](DSP::sampleBuffer& b) {
    b.setSampleRate(rate);
    return YSE_OK;
  });
}
YSE_C_API YseStatus yse_dsp_sample_buffer_crop(YseDspSampleBuffer* buffer, unsigned int start,
                                               unsigned int end) {
  return change("yse_dsp_sample_buffer_crop", buffer, [&](DSP::sampleBuffer& b) {
    return b.crop(start, end) ? YSE_OK : YSE_ERR_INVALID_ARGUMENT;
  });
}
YSE_C_API YseStatus yse_dsp_sample_buffer_crop_ms(YseDspSampleBuffer* buffer, float start_ms,
                                                  float end_ms) {
  return change("yse_dsp_sample_buffer_crop_ms", buffer, [&](DSP::sampleBuffer& b) {
    return b.cropMs(start_ms, end_ms) ? YSE_OK : YSE_ERR_INVALID_ARGUMENT;
  });
}
YSE_C_API YseStatus yse_dsp_sample_buffer_clear(YseDspSampleBuffer* buffer) {
  return change("yse_dsp_sample_buffer_clear", buffer, [&](DSP::sampleBuffer& b) {
    b.clear();
    return YSE_OK;
  });
}
YSE_C_API YseStatus yse_dsp_sample_buffer_fill(YseDspSampleBuffer* buffer, float value) {
  return change("yse_dsp_sample_buffer_fill", buffer, [&](DSP::sampleBuffer& b) {
    b.fill(value);
    return YSE_OK;
  });
}
YSE_C_API YseStatus yse_dsp_sample_buffer_fill_sine(YseDspSampleBuffer* buffer, float cycles,
                                                    float divisor, int cosine) {
  return change("yse_dsp_sample_buffer_fill_sine", buffer, [&](DSP::sampleBuffer& b) {
    b.fillSine(cycles, divisor, cosine != 0);
    return YSE_OK;
  });
}
YSE_C_API YseStatus yse_dsp_sample_buffer_apply_window(YseDspSampleBuffer* buffer,
                                                       YseDspSampleWindow window, int half,
                                                       float beta) {
  if (buffer != nullptr && !in_enum(window, YSE_DSP_WINDOW_KAISER)) return YSE_ERR_INVALID_ARGUMENT;
  return change("yse_dsp_sample_buffer_apply_window", buffer, [&](DSP::sampleBuffer& b) {
    b.applyWindow(static_cast<DSP::SAMPLE_WINDOW>(window), half != 0, beta);
    return YSE_OK;
  });
}
YSE_C_API YseStatus yse_dsp_sample_buffer_apply_gain(YseDspSampleBuffer* buffer, float gain) {
  return change("yse_dsp_sample_buffer_apply_gain", buffer, [&](DSP::sampleBuffer& b) {
    b.applyGain(gain);
    return YSE_OK;
  });
}
YSE_C_API YseStatus yse_dsp_sample_buffer_apply_offset(YseDspSampleBuffer* buffer, float offset) {
  return change("yse_dsp_sample_buffer_apply_offset", buffer, [&](DSP::sampleBuffer& b) {
    b.applyOffset(offset);
    return YSE_OK;
  });
}
YSE_C_API YseStatus yse_dsp_sample_buffer_apply_deltas(YseDspSampleBuffer* buffer) {
  return change("yse_dsp_sample_buffer_apply_deltas", buffer, [&](DSP::sampleBuffer& b) {
    b.applyDeltas();
    return YSE_OK;
  });
}
YSE_C_API YseStatus yse_dsp_sample_buffer_normalize(YseDspSampleBuffer* buffer, float peak) {
  return change("yse_dsp_sample_buffer_normalize", buffer, [&](DSP::sampleBuffer& b) {
    b.normalize(peak);
    return YSE_OK;
  });
}
YSE_C_API YseStatus yse_dsp_sample_buffer_copy_from(YseDspSampleBuffer* buffer,
                                                    YseDspSampleBuffer* source) {
  if (source == nullptr) return YSE_ERR_INVALID_HANDLE;
  return change("yse_dsp_sample_buffer_copy_from", buffer, [&](DSP::sampleBuffer& b) {
    b.copyFrom(*source->buffer);
    return YSE_OK;
  });
}
YSE_C_API YseStatus yse_dsp_sample_buffer_set_samples(YseDspSampleBuffer* buffer,
                                                      unsigned int channel, unsigned int start,
                                                      const float* values, unsigned int count) {
  if (buffer != nullptr && values == nullptr && count > 0) return YSE_ERR_INVALID_ARGUMENT;
  return change("yse_dsp_sample_buffer_set_samples", buffer, [&](DSP::sampleBuffer& b) {
    b.setSamples(channel, start, values, count);
    return YSE_OK;
  });
}
YSE_C_API unsigned long long yse_dsp_sample_buffer_set_contents(YseDspSampleBuffer* buffer,
                                                                unsigned int channels,
                                                                unsigned int frames,
                                                                const float* samples) {
  if (buffer == nullptr) return 0ULL;
  return guard<unsigned long long>("yse_dsp_sample_buffer_set_contents", 0ULL, [&]() {
    return static_cast<unsigned long long>(buffer->buffer->setContents(channels, frames, samples));
  });
}
YSE_C_API unsigned int yse_dsp_sample_buffer_get_samples(YseDspSampleBuffer* buffer,
                                                         unsigned int channel, unsigned int start,
                                                         float* out, unsigned int count) {
  if (buffer == nullptr || out == nullptr) return 0u;
  return guard<unsigned int>("yse_dsp_sample_buffer_get_samples", 0u, [&]() {
    return buffer->buffer->getSamples(channel, start, out, count);
  });
}
YSE_C_API unsigned int yse_dsp_sample_buffer_peaks(YseDspSampleBuffer* buffer, unsigned int channel,
                                                   unsigned int start, unsigned int frame_count,
                                                   unsigned int buckets, float* minima,
                                                   float* maxima) {
  if (buffer == nullptr) return 0u;
  return guard<unsigned int>("yse_dsp_sample_buffer_peaks", 0u, [&]() {
    return buffer->buffer->peaks(channel, start, frame_count, buckets, minima, maxima);
  });
}
YSE_C_API unsigned int yse_dsp_sample_buffer_peaks_ms(YseDspSampleBuffer* buffer,
                                                      unsigned int channel, float start_ms,
                                                      float length_ms, unsigned int buckets,
                                                      float* minima, float* maxima) {
  if (buffer == nullptr) return 0u;
  return guard<unsigned int>("yse_dsp_sample_buffer_peaks_ms", 0u, [&]() {
    return buffer->buffer->peaksMs(channel, start_ms, length_ms, buckets, minima, maxima);
  });
}
YSE_C_API void yse_dsp_sample_buffer_collect(YseDspSampleBuffer* buffer) {
  if (buffer == nullptr) return;
  yse_c::guard_void("yse_dsp_sample_buffer_collect", [&]() { buffer->buffer->collect(); });
}
YSE_C_API size_t yse_dsp_sample_buffer_get_retired_count(YseDspSampleBuffer* buffer) {
  if (buffer == nullptr) return 0;
  return guard<size_t>("yse_dsp_sample_buffer_get_retired_count", 0,
                       [&]() { return buffer->buffer->retiredCount(); });
}

// ─── sample sets ────────────────────────────────────────────────────────

YSE_C_API YseDspSampleSet* yse_dsp_sample_set_acquire(const char* name, int* created) {
  if (created != nullptr) *created = 0;
  if (name == nullptr) {
    yse_c::set_last_error("yse_dsp_sample_set_acquire: NULL name");
    return nullptr;
  }
  return guard<YseDspSampleSet*>("yse_dsp_sample_set_acquire", nullptr, [&]() {
    bool made = false;
    YseDspSampleSet* h = wrap_set(DSP::sampleBufferSet::acquire(name, &made));
    if (created != nullptr) *created = made ? 1 : 0;
    return h;
  });
}
YSE_C_API YseDspSampleSet* yse_dsp_sample_set_find(const char* name) {
  if (name == nullptr) return nullptr;
  return guard<YseDspSampleSet*>("yse_dsp_sample_set_find", nullptr,
                                 [&]() { return wrap_set(DSP::sampleBufferSet::find(name)); });
}
YSE_C_API YseDspSampleSet* yse_dsp_sample_set_find_by_id(unsigned long long id) {
  return guard<YseDspSampleSet*>("yse_dsp_sample_set_find_by_id", nullptr, [&]() {
    return wrap_set(DSP::sampleBufferSet::findById(static_cast<std::uint64_t>(id)));
  });
}
YSE_C_API void yse_dsp_sample_set_destroy(YseDspSampleSet* set) {
  delete set; // NOLINT(cppcoreguidelines-owning-memory)
}
YSE_C_API size_t yse_dsp_sample_set_get_name(YseDspSampleSet* set, char* out, size_t capacity) {
  if (set == nullptr) return empty_string(out, capacity);
  return copy_string(set->set->name(), out, capacity);
}
YSE_C_API unsigned long long yse_dsp_sample_set_get_id(YseDspSampleSet* set) {
  return set != nullptr ? set->set->id() : 0ULL;
}
YSE_C_API size_t yse_dsp_sample_set_get_count(YseDspSampleSet* set) {
  return set != nullptr ? set->set->count() : 0;
}
YSE_C_API unsigned long long yse_dsp_sample_set_get_version(YseDspSampleSet* set) {
  return set != nullptr ? set->set->version() : 0ULL;
}
YSE_C_API YseDspSampleBuffer* yse_dsp_sample_set_get_buffer(YseDspSampleSet* set, size_t index) {
  if (set == nullptr) return nullptr;
  return guard<YseDspSampleBuffer*>("yse_dsp_sample_set_get_buffer", nullptr,
                                    [&]() { return wrap(set->set->buffer(index)); });
}
YSE_C_API size_t yse_dsp_sample_set_get_buffer_name(YseDspSampleSet* set, size_t index, char* out,
                                                    size_t capacity) {
  return string_of("yse_dsp_sample_set_get_buffer_name", set, out, capacity,
                   [&]() { return set->set->bufferName(index); });
}
YSE_C_API size_t yse_dsp_sample_set_name_of(const char* set_name, size_t index, char* out,
                                            size_t capacity) {
  return string_of("yse_dsp_sample_set_name_of", set_name, out, capacity,
                   [&]() { return DSP::sampleBufferSet::bufferName(set_name, index); });
}
YSE_C_API size_t yse_dsp_sample_set_get_short_name(YseDspSampleSet* set, size_t index, char* out,
                                                   size_t capacity) {
  return string_of("yse_dsp_sample_set_get_short_name", set, out, capacity,
                   [&]() { return set->set->shortName(index); });
}
YSE_C_API size_t yse_dsp_sample_set_get_memory_bytes(YseDspSampleSet* set) {
  if (set == nullptr) return 0;
  return guard<size_t>("yse_dsp_sample_set_get_memory_bytes", 0,
                       [&]() { return set->set->memoryBytes(); });
}
YSE_C_API YseDspSampleBuffer* yse_dsp_sample_set_append(YseDspSampleSet* set, const char* path) {
  if (set == nullptr || path == nullptr) return nullptr;
  return guard<YseDspSampleBuffer*>("yse_dsp_sample_set_append", nullptr, [&]() {
    YseDspSampleBuffer* h = wrap(set->set->append(path));
    if (h == nullptr)
      yse_c::set_last_error(std::string("yse_dsp_sample_set_append: cannot read ") + path);
    return h;
  });
}
YSE_C_API YseDspSampleBuffer* yse_dsp_sample_set_append_empty(YseDspSampleSet* set, float ms,
                                                              unsigned int channels) {
  if (set == nullptr) return nullptr;
  return guard<YseDspSampleBuffer*>("yse_dsp_sample_set_append_empty", nullptr,
                                    [&]() { return wrap(set->set->appendEmpty(ms, channels)); });
}
YSE_C_API size_t yse_dsp_sample_set_read_folder(YseDspSampleSet* set, const char* folder) {
  if (set == nullptr || folder == nullptr) return 0;
  return guard<size_t>("yse_dsp_sample_set_read_folder", 0,
                       [&]() { return set->set->readFolder(folder); });
}
YSE_C_API size_t yse_dsp_sample_set_write_to_folder(YseDspSampleSet* set, const char* folder,
                                                    YseDspSampleFile format) {
  if (set == nullptr || folder == nullptr || !in_enum(format, YSE_DSP_SAMPLE_FILE_FLAC)) return 0;
  return guard<size_t>("yse_dsp_sample_set_write_to_folder", 0, [&]() {
    return set->set->writeToFolder(folder, static_cast<DSP::SAMPLE_FILE>(format));
  });
}
YSE_C_API YseStatus yse_dsp_sample_set_clear(YseDspSampleSet* set) {
  return change_set("yse_dsp_sample_set_clear", set, [](DSP::sampleBufferSet& s) {
    s.clear();
    return YSE_OK;
  });
}

// ─── sample reader ──────────────────────────────────────────────────────

YSE_C_API YseDspProcessor* yse_dsp_sample_reader_create(YseDspSampleBuffer* buffer) {
  return make_bound<sample_reader>("yse_dsp_sample_reader_create", buffer);
}
YSE_C_API YseStatus yse_dsp_sample_reader_set_buffer(YseDspProcessor* p,
                                                     YseDspSampleBuffer* buffer) {
  return rebind<sample_reader>("yse_dsp_sample_reader_set_buffer", p, buffer);
}
YSE_C_API int yse_dsp_sample_reader_get_shape(YseDspProcessor* p, YseDspSampleShape* out) {
  if (out == nullptr) return 0;
  auto* r = claim<sample_reader>(p);
  return r != nullptr ? shape_of(r->pin(), out) : 0;
}
YSE_C_API unsigned int yse_dsp_sample_reader_read(YseDspProcessor* p, unsigned int channel,
                                                  unsigned int start, float* out,
                                                  unsigned int count) {
  auto* r = claim<sample_reader>(p);
  return r != nullptr ? copy_out(r->pin(), channel, start, out, count) : 0u;
}
YSE_C_API float yse_dsp_sample_reader_at(YseDspProcessor* p, unsigned int channel,
                                         unsigned int frame) {
  auto* r = claim<sample_reader>(p);
  return r != nullptr ? r->pin().at(channel, frame) : 0.f;
}
YSE_C_API float yse_dsp_sample_reader_linear(YseDspProcessor* p, unsigned int channel,
                                             double position) {
  auto* r = claim<sample_reader>(p);
  return r != nullptr ? r->pin().linear(channel, position) : 0.f;
}
YSE_C_API float yse_dsp_sample_reader_cubic(YseDspProcessor* p, unsigned int channel,
                                            double position) {
  auto* r = claim<sample_reader>(p);
  return r != nullptr ? r->pin().cubic(channel, position) : 0.f;
}

// ─── sample writer ──────────────────────────────────────────────────────

YSE_C_API YseDspProcessor* yse_dsp_sample_writer_create(YseDspSampleBuffer* buffer) {
  return make_bound<sample_writer>("yse_dsp_sample_writer_create", buffer);
}
YSE_C_API YseStatus yse_dsp_sample_writer_set_buffer(YseDspProcessor* p,
                                                     YseDspSampleBuffer* buffer) {
  return rebind<sample_writer>("yse_dsp_sample_writer_set_buffer", p, buffer);
}
YSE_C_API int yse_dsp_sample_writer_get_shape(YseDspProcessor* p, YseDspSampleShape* out) {
  if (out == nullptr) return 0;
  auto* w = claim<sample_writer>(p);
  return w != nullptr ? shape_of(w->pin(), out) : 0;
}
YSE_C_API unsigned int yse_dsp_sample_writer_read(YseDspProcessor* p, unsigned int channel,
                                                  unsigned int start, float* out,
                                                  unsigned int count) {
  auto* w = claim<sample_writer>(p);
  return w != nullptr ? copy_out(w->pin(), channel, start, out, count) : 0u;
}
YSE_C_API unsigned int yse_dsp_sample_writer_write(YseDspProcessor* p, unsigned int channel,
                                                   unsigned int start, const float* values,
                                                   unsigned int count) {
  auto* w = claim<sample_writer>(p);
  return w != nullptr ? w->pin().write(channel, start, values, count) : 0u;
}
YSE_C_API float yse_dsp_sample_writer_at(YseDspProcessor* p, unsigned int channel,
                                         unsigned int frame) {
  auto* w = claim<sample_writer>(p);
  return w != nullptr ? w->pin().at(channel, frame) : 0.f;
}
YSE_C_API int yse_dsp_sample_writer_set(YseDspProcessor* p, unsigned int channel,
                                        unsigned int frame, float value) {
  auto* w = claim<sample_writer>(p);
  return w != nullptr && w->pin().set(channel, frame, value) ? 1 : 0;
}

} // extern "C"
