/**
  @file
  yse_dsp_sample_buffer.h — the shared sample buffers of the MSP port.
  C ABI mirror of YSE::DSP::sampleBuffer, sampleBufferInfo,
  sampleBufferRegistry, sampleBufferSet, sampleBufferReader / sampleView and
  sampleBufferWriter / sampleWriteView (dsp/sampling/sampleBuffer.hpp,
  sampleBufferSet.hpp; issue #1303, a follow-up of #1173). The processors that
  read and write these buffers (players, lookups, recorders, ...) are in
  yse_dsp_sampling.h.

  A sample buffer is a multichannel block of samples many readers share: the
  memory behind Max's buffer~. It is changed on a control or background
  thread (a file load, a resize, an edit) and read on the audio thread. A
  change builds new storage and publishes it in one atomic store; readers that
  are in a block finish it on the old storage, which the engine frees later,
  on a control thread, once no reader holds it. The audio thread never
  allocates or frees storage, and a reader never sees half a change.

  Ownership and lifetime. A YseDspSampleBuffer is one SHARE of a
  reference-counted buffer, not the buffer itself:

  - yse_dsp_sample_buffer_create makes a private buffer, _acquire the
    buffer of a name (the same flat namespace as a patch's `~buffer drums`,
    so the host and patches share buffers both ways), _find / _find_by_id an
    existing one, and _share another handle on the buffer a handle holds.
    Each returns a new handle; each handle is released with
    yse_dsp_sample_buffer_destroy, which drops that one share.
  - A buffer lives while anything holds a share: a handle, a processor bound
    to it (yse_dsp_*_set_buffer), a sample reader or writer, a sample set, a
    patch. So a player, reader or writer that outlives every buffer handle
    keeps the buffer and goes on reading it; destroying a handle never frees
    samples anything still reads. A name is free again once the last share of
    its buffer is gone, or once only patchers that gave their names up still
    hold it (yse_patcher_release_shared_names). Such a buffer lives on
    without its name: _find_by_id still finds it, _acquire makes a new one.

  Threads. Every call that changes a buffer, reads or writes a file, takes
  its info, copies samples in or out, computes peaks or collects (marked
  "Control thread" below) may allocate, lock or touch the disk: never call one
  from the audio callback. They are safe from several control threads at once
  (the engine serialises changes). The shape getters (_get_channels,
  _get_frames, _get_sample_rate, _get_length_ms, _get_version, _get_writes,
  _get_id, _get_name) are lock-free and safe from any thread; read one by one they can
  disagree for a moment during a change, which a sample reader's
  yse_dsp_sample_reader_get_shape never does. Handle constructors allocate.

  Reading and writing on the audio thread is what a sample reader and a
  sample writer are for. Each is a YseDspProcessor (released with
  yse_dsp_processor_destroy, class-checked like every processor): one claim on
  a buffer. Every call pins the buffer's current storage, reads or writes it
  and lets it go before returning, allocating nothing and taking no lock. A
  writer writes in place, into the published storage, and every reader sees
  the samples at once; a change of the buffer made meanwhile wins. One claim
  is used from one thread at a time: give each thread its own reader.

  Binding. yse_dsp_sample_reader_set_buffer and every processor's
  _set_buffer in yse_dsp_sampling.h share the same rule: the call allocates
  and locks (a control-thread call), may be made while another thread is
  processing with the handle, and takes effect at that thread's next call on
  the handle. The binding it replaces is let go on the control side by the
  next _set_buffer or by destroy, never on the audio thread. NULL unbinds: an
  unbound reader reads silence. A refused handle returns
  YSE_ERR_INVALID_HANDLE; out of memory returns YSE_ERR_EXCEPTION with
  yse_last_error() set, and the binding is as it was.

  Status. A change returns YSE_OK, YSE_ERR_INVALID_HANDLE for a NULL handle,
  YSE_ERR_INVALID_ARGUMENT for an argument the call states it refuses, or
  YSE_ERR_EXCEPTION with yse_last_error() set when the engine threw (out of
  memory); a buffer that fails a change is unchanged. A constructor returns
  NULL with yse_last_error() set when it fails (_find and _find_by_id also
  return NULL, without an error, when there is no such buffer). Queries on a
  NULL handle return 0. Strings are copied snprintf-style: the full length is
  returned and at most `capacity - 1` bytes plus a terminator are written.

  Not mirrored: sampleBuffer::storage (internal), sampleBufferInfo::framesToMs
  (frames * 1000 / sample_rate), sampleBufferSet::buffers (a list of shares;
  yse_dsp_sample_set_get_buffer gives each one), and the reader's and
  writer's buffer() getter (the binding in use belongs to the thread that
  reads with it; the host knows what it bound). sampleView and
  sampleWriteView are not handles: a view must not outlive a block, so every
  reader and writer call pins one and lets it go before it returns, and
  sampleView::channel, a raw pointer into the pinned storage, is replaced by
  yse_dsp_sample_reader_read, which copies.
*/

#ifndef YSE_C_DSP_SAMPLE_BUFFER_H_INCLUDED
#define YSE_C_DSP_SAMPLE_BUFFER_H_INCLUDED

#include "yse_common.h"
#include "yse_dsp_processor.h"
#include "yse_enums.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifndef YSE_C_HANDLE_YseDspSampleBuffer
#define YSE_C_HANDLE_YseDspSampleBuffer
/** Owned — release with yse_dsp_sample_buffer_destroy. One share of a
   reference-counted sample buffer: the buffer lives while any handle,
   processor, reader, writer, set or patch holds it. */
typedef struct YseDspSampleBuffer YseDspSampleBuffer;
#endif

#ifndef YSE_C_HANDLE_YseDspSampleSet
#define YSE_C_HANDLE_YseDspSampleSet
/** Owned — release with yse_dsp_sample_set_destroy. One share of a
   reference-counted sampleBufferSet, as YseDspSampleBuffer is of a buffer. */
typedef struct YseDspSampleSet YseDspSampleSet;
#endif

/** A loop a sound file defines, in frames of that file. */
typedef struct YseDspSampleLoop {
  int defined; /**< 1 when the file defines this loop */
  unsigned int start;
  unsigned int end;
} YseDspSampleLoop;

/** The instrument data a sound file carries (an AIFF INST or a WAV smpl
   chunk). */
typedef struct YseDspSampleInstrument {
  int defined; /**< 1 when the file has instrument data */
  int base_note; /**< the MIDI note the sample sounds at; 60 */
  int detune; /**< cents */
  int key_low;
  int key_high;
  int velocity_low;
  int velocity_high;
  int gain; /**< decibels in AIFF, 1 for WAV */
  YseDspSampleLoop sustain_loop;
  YseDspSampleLoop release_loop;
} YseDspSampleInstrument;

/** A buffer's shape and the file last read into it, taken at one moment
   (sampleBufferInfo). The file's path is yse_dsp_sample_buffer_get_file_path. */
typedef struct YseDspSampleBufferInfo {
  unsigned int channels;
  unsigned int frames; /**< per channel */
  float sample_rate; /**< Hz, never 0 */
  float length_ms;
  unsigned long long version;
  int has_file; /**< 1 when a file was read into the buffer */
  unsigned int file_channels; /**< that file's channels; 0 without one */
  YseDspSampleInstrument instrument;
} YseDspSampleBufferInfo;

/** The shape of the storage one call of a sample reader or writer pinned.
   Unbound or empty: channels and frames 0. */
typedef struct YseDspSampleShape {
  unsigned int channels;
  unsigned int frames;
  float sample_rate; /**< Hz; 0 when unbound */
  unsigned long long version;
} YseDspSampleShape;

/* ─── getting a buffer ───────────────────────────────────────────────────── */

/** A private buffer, not in the registry: `channels` channels of `frames`
   zero samples at `sample_rate` Hz (0: the engine rate, whatever it is when
   read). Control thread. */
YSE_C_API YseDspSampleBuffer* yse_dsp_sample_buffer_create(unsigned int channels,
                                                           unsigned int frames, float sample_rate);
/** The buffer called `name`, created empty (one channel, no samples) when
   nobody holds it. `created` (may be NULL) is set to 1 when this call made
   it. NULL `name`: NULL with yse_last_error() set. Control thread. */
YSE_C_API YseDspSampleBuffer* yse_dsp_sample_buffer_acquire(const char* name, int* created);
/** The buffer called `name`, or NULL (no error) when nobody holds it.
   Control thread. */
YSE_C_API YseDspSampleBuffer* yse_dsp_sample_buffer_find(const char* name);
/** The buffer with this id, named or not, or NULL (no error) when it no
   longer exists. Control thread. */
YSE_C_API YseDspSampleBuffer* yse_dsp_sample_buffer_find_by_id(unsigned long long id);
/** Another handle on the buffer `buffer` holds. NULL for NULL. */
YSE_C_API YseDspSampleBuffer* yse_dsp_sample_buffer_share(YseDspSampleBuffer* buffer);
/** Drop this handle's share. NULL is a no-op. Control thread: the last share
   of a buffer frees it. */
YSE_C_API void yse_dsp_sample_buffer_destroy(YseDspSampleBuffer* buffer);
/** 1 when both handles hold the same buffer. */
YSE_C_API int yse_dsp_sample_buffer_same(YseDspSampleBuffer* a, YseDspSampleBuffer* b);

/** How many buffer names are taken. Control thread. */
YSE_C_API size_t yse_dsp_sample_buffer_registry_count(void);
/** yse_dsp_sample_buffer_collect on every buffer with old storage waiting.
   yse_system_update() already does this; call it when the engine runs
   without update. Control thread. */
YSE_C_API void yse_dsp_sample_buffer_registry_collect(void);

/* ─── state ──────────────────────────────────────────────────────────────── */

/** The name the buffer was made with, also after it lost it
   (yse_patcher_release_shared_names); empty for a private buffer. Any
   thread. */
YSE_C_API size_t yse_dsp_sample_buffer_get_name(YseDspSampleBuffer* buffer, char* out,
                                                size_t capacity);
/** A number no other buffer in the process has, from 1. Any thread. */
YSE_C_API unsigned long long yse_dsp_sample_buffer_get_id(YseDspSampleBuffer* buffer);
YSE_C_API unsigned int yse_dsp_sample_buffer_get_channels(YseDspSampleBuffer* buffer);
YSE_C_API unsigned int yse_dsp_sample_buffer_get_frames(YseDspSampleBuffer* buffer);
/** The rate the samples are at: the file's after a load, else the engine's. */
YSE_C_API float yse_dsp_sample_buffer_get_sample_rate(YseDspSampleBuffer* buffer);
YSE_C_API float yse_dsp_sample_buffer_get_length_ms(YseDspSampleBuffer* buffer);
/** How many times the buffer has changed; 0 before the first change. A
   sample writer's writes do not count. Any thread. */
YSE_C_API unsigned long long yse_dsp_sample_buffer_get_version(YseDspSampleBuffer* buffer);
/** How many times the samples were written in place, by a sample writer or
   a patch's ~record, ~poke, ~peek or ~waveform; 0 before the first such
   write. Each call or block that writes at least one sample counts once.
   A host that draws the buffer compares it, with the version, against what
   it last drew. A thread that sees it move sees the samples it counts.
   Any thread. */
YSE_C_API unsigned long long yse_dsp_sample_buffer_get_writes(YseDspSampleBuffer* buffer);
/** The shape, rate and file details at one moment. Returns 1, or 0 (`out`
   untouched) for a NULL handle or `out`. Control thread. */
YSE_C_API int yse_dsp_sample_buffer_get_info(YseDspSampleBuffer* buffer,
                                             YseDspSampleBufferInfo* out);
/** The path of the file last read, as it was given; empty without one.
   Control thread. */
YSE_C_API size_t yse_dsp_sample_buffer_get_file_path(YseDspSampleBuffer* buffer, char* out,
                                                     size_t capacity);
/** The part of that path after its last / or \. Control thread. */
YSE_C_API size_t yse_dsp_sample_buffer_get_file_name(YseDspSampleBuffer* buffer, char* out,
                                                     size_t capacity);

/* ─── files: control thread ──────────────────────────────────────────────── */

/** Read an audio file into the buffer (Max's read). From `start_ms` into the
   file; a negative `duration_ms` reads to the end and resizes the buffer to
   fit, 0 or more keeps its length (cleared, then filled from the start). A
   negative `channels` keeps the buffer's count, 0 takes the file's. The
   buffer takes the file's rate. YSE_ERR_FILE_NOT_FOUND (yse_last_error()
   set) when the file cannot be read, or not to the end of the part asked for;
   the buffer is then unchanged. */
YSE_C_API YseStatus yse_dsp_sample_buffer_read(YseDspSampleBuffer* buffer, const char* path,
                                               float start_ms, float duration_ms, int channels);
/** Read a whole file and take its length and channels (Max's replace). */
YSE_C_API YseStatus yse_dsp_sample_buffer_replace(YseDspSampleBuffer* buffer, const char* path);
/** Save every channel to an audio file. YSE_ERR_GENERIC (yse_last_error()
   set) when the buffer is empty, the file cannot be written or the host's
   virtual file system is active (read-only). */
YSE_C_API YseStatus yse_dsp_sample_buffer_write(YseDspSampleBuffer* buffer, const char* path,
                                                YseDspSampleFile format);

/* ─── changes: control thread ────────────────────────────────────────────── */

/** The length in frames and, when `channels` is 0 or more, the channel
   count. What fits is kept; new samples are 0. */
YSE_C_API YseStatus yse_dsp_sample_buffer_set_size(YseDspSampleBuffer* buffer, unsigned int frames,
                                                   int channels);
/** The same in milliseconds at the buffer's rate. */
YSE_C_API YseStatus yse_dsp_sample_buffer_set_size_ms(YseDspSampleBuffer* buffer, float ms,
                                                      int channels);
/** The rate the samples are at, the samples unchanged; 0 is the engine's. */
YSE_C_API YseStatus yse_dsp_sample_buffer_set_sample_rate(YseDspSampleBuffer* buffer, float rate);
/** Keep frames `start` up to (not including) `end`. YSE_ERR_INVALID_ARGUMENT,
   and no change, when the range holds no frame. */
YSE_C_API YseStatus yse_dsp_sample_buffer_crop(YseDspSampleBuffer* buffer, unsigned int start,
                                               unsigned int end);
YSE_C_API YseStatus yse_dsp_sample_buffer_crop_ms(YseDspSampleBuffer* buffer, float start_ms,
                                                  float end_ms);
YSE_C_API YseStatus yse_dsp_sample_buffer_clear(YseDspSampleBuffer* buffer);
YSE_C_API YseStatus yse_dsp_sample_buffer_fill(YseDspSampleBuffer* buffer, float value);
/** `cycles` / `divisor` cycles of a sine, or a cosine, in every channel. */
YSE_C_API YseStatus yse_dsp_sample_buffer_fill_sine(YseDspSampleBuffer* buffer, float cycles,
                                                    float divisor, int cosine);
/** Multiply by a window; `half` uses its second half (a fade out), `beta`
   shapes KAISER. An out-of-range window: YSE_ERR_INVALID_ARGUMENT. */
YSE_C_API YseStatus yse_dsp_sample_buffer_apply_window(YseDspSampleBuffer* buffer,
                                                       YseDspSampleWindow window, int half,
                                                       float beta);
YSE_C_API YseStatus yse_dsp_sample_buffer_apply_gain(YseDspSampleBuffer* buffer, float gain);
YSE_C_API YseStatus yse_dsp_sample_buffer_apply_offset(YseDspSampleBuffer* buffer, float offset);
/** Each sample becomes its difference from the one before. */
YSE_C_API YseStatus yse_dsp_sample_buffer_apply_deltas(YseDspSampleBuffer* buffer);
/** Scale so the largest absolute sample is `peak`; silence stays silent. */
YSE_C_API YseStatus yse_dsp_sample_buffer_normalize(YseDspSampleBuffer* buffer, float peak);
/** Take the shape, rate, samples and file details of `source` (Max's
   duplicate). NULL `source`: YSE_ERR_INVALID_HANDLE. */
YSE_C_API YseStatus yse_dsp_sample_buffer_copy_from(YseDspSampleBuffer* buffer,
                                                    YseDspSampleBuffer* source);
/** Write `count` samples into `channel` from frame `start`; what falls
   outside the buffer is dropped. NULL `values` with a count: invalid. */
YSE_C_API YseStatus yse_dsp_sample_buffer_set_samples(YseDspSampleBuffer* buffer,
                                                      unsigned int channel, unsigned int start,
                                                      const float* values, unsigned int count);
/** Replace the shape and every sample in one change: `channels` channels of
   `frames` frames, planar (channel after channel). NULL `samples` gives
   silence. The rate and file details are kept. Returns the version the
   change was published as (at least 1), or 0 on failure. */
YSE_C_API unsigned long long yse_dsp_sample_buffer_set_contents(YseDspSampleBuffer* buffer,
                                                                unsigned int channels,
                                                                unsigned int frames,
                                                                const float* samples);
/** Copy up to `count` samples of `channel` from frame `start` to `out`.
   Returns how many: fewer at the end, 0 for a channel the buffer lacks. */
YSE_C_API unsigned int yse_dsp_sample_buffer_get_samples(YseDspSampleBuffer* buffer,
                                                         unsigned int channel, unsigned int start,
                                                         float* out, unsigned int count);
/** The smallest and largest sample of each of `buckets` equal parts of
   `frame_count` frames of `channel` from `start`: a waveform display's
   columns. Returns `buckets`, or 0 (nothing written) for a channel the buffer
   lacks, no buckets, no frames or a NULL output. */
YSE_C_API unsigned int yse_dsp_sample_buffer_peaks(YseDspSampleBuffer* buffer, unsigned int channel,
                                                   unsigned int start, unsigned int frame_count,
                                                   unsigned int buckets, float* minima,
                                                   float* maxima);
/** The same over `length_ms` from `start_ms` (to the end when 0 or less). */
YSE_C_API unsigned int yse_dsp_sample_buffer_peaks_ms(YseDspSampleBuffer* buffer,
                                                      unsigned int channel, float start_ms,
                                                      float length_ms, unsigned int buckets,
                                                      float* minima, float* maxima);
/** Free old storage no reader holds any more. */
YSE_C_API void yse_dsp_sample_buffer_collect(YseDspSampleBuffer* buffer);
/** How many old storages wait for collect. Diagnostics. */
YSE_C_API size_t yse_dsp_sample_buffer_get_retired_count(YseDspSampleBuffer* buffer);

/* ─── sample sets: numbered buffers that share a name (polybuffer~) ──────────
   The set called "kit" holds the named buffers kit.1, kit.2, ... in the order
   they were added; each is an ordinary buffer any name lookup reaches.
   Indexes count from 1. Every call is a control-thread call but _get_name,
   _get_id, _get_count and _get_version, which are safe from any thread. */

/** The set called `name`, created empty when nobody holds it; an empty name
   makes a new set named "polybuffer-" and its id. `created` may be NULL. */
YSE_C_API YseDspSampleSet* yse_dsp_sample_set_acquire(const char* name, int* created);
/** The set called `name`, or NULL (no error) when nobody holds it. */
YSE_C_API YseDspSampleSet* yse_dsp_sample_set_find(const char* name);
YSE_C_API YseDspSampleSet* yse_dsp_sample_set_find_by_id(unsigned long long id);
/** Drop this handle's share. NULL is a no-op. */
YSE_C_API void yse_dsp_sample_set_destroy(YseDspSampleSet* set);
YSE_C_API size_t yse_dsp_sample_set_get_name(YseDspSampleSet* set, char* out, size_t capacity);
YSE_C_API unsigned long long yse_dsp_sample_set_get_id(YseDspSampleSet* set);
YSE_C_API size_t yse_dsp_sample_set_get_count(YseDspSampleSet* set);
/** Counts the changes to the set (a buffer added, the set cleared). */
YSE_C_API unsigned long long yse_dsp_sample_set_get_version(YseDspSampleSet* set);
/** A new handle on the buffer at `index` (from 1), or NULL (no error) for
   an index past the count or 0. Release it with
   yse_dsp_sample_buffer_destroy. */
YSE_C_API YseDspSampleBuffer* yse_dsp_sample_set_get_buffer(YseDspSampleSet* set, size_t index);
/** The name of the buffer at `index` ("kit.3"), whether or not the set holds
   that many. */
YSE_C_API size_t yse_dsp_sample_set_get_buffer_name(YseDspSampleSet* set, size_t index, char* out,
                                                    size_t capacity);
/** The name the buffer at `index` of the set called `set_name` has, without
   a handle: "set_name.index". */
YSE_C_API size_t yse_dsp_sample_set_name_of(const char* set_name, size_t index, char* out,
                                            size_t capacity);
/** The name of the file read into the buffer at `index`, without its folder
   and extension; empty when none was read or there is no such buffer. */
YSE_C_API size_t yse_dsp_sample_set_get_short_name(YseDspSampleSet* set, size_t index, char* out,
                                                   size_t capacity);
/** The bytes the buffers' samples take. */
YSE_C_API size_t yse_dsp_sample_set_get_memory_bytes(YseDspSampleSet* set);
/** Read a sound file into a new buffer at the end (Max's append). Returns a
   new handle on it, or NULL with yse_last_error() set when the file cannot
   be read (the set then unchanged). */
YSE_C_API YseDspSampleBuffer* yse_dsp_sample_set_append(YseDspSampleSet* set, const char* path);
/** Add an empty buffer at the end: `ms` at the engine rate, `channels`
   channels (at least 1). Returns a new handle on it. */
YSE_C_API YseDspSampleBuffer* yse_dsp_sample_set_append_empty(YseDspSampleSet* set, float ms,
                                                              unsigned int channels);
/** Read every sound file in `folder`, in the natural order of their names.
   Returns how many buffers were added. */
YSE_C_API size_t yse_dsp_sample_set_read_folder(YseDspSampleSet* set, const char* folder);
/** Write every buffer to a file in `folder` (made when missing). Returns how
   many files were written. */
YSE_C_API size_t yse_dsp_sample_set_write_to_folder(YseDspSampleSet* set, const char* folder,
                                                    YseDspSampleFile format);
/** Empty every buffer and let go of them; the next one added is name.1. */
YSE_C_API YseStatus yse_dsp_sample_set_clear(YseDspSampleSet* set);

/* ─── sample reader: one claim to read a buffer (sampleBufferReader) ─────────
   Every call but create and set_buffer pins the current storage and lets it
   go before it returns: no allocation, no lock, safe on the audio thread. One
   thread at a time per reader. Separate calls may see different storage when
   the buffer changes between them. */

/** A reader of `buffer` (NULL: unbound). Control thread. */
YSE_C_API YseDspProcessor* yse_dsp_sample_reader_create(YseDspSampleBuffer* buffer);
/** Read `buffer` from the next call on (the binding rule in the file
   comment). */
YSE_C_API YseStatus yse_dsp_sample_reader_set_buffer(YseDspProcessor* p,
                                                     YseDspSampleBuffer* buffer);
/** The shape of the storage this call sees. Returns 1, or 0 for a refused
   handle or a NULL `out`. */
YSE_C_API int yse_dsp_sample_reader_get_shape(YseDspProcessor* p, YseDspSampleShape* out);
/** Copy up to `count` samples of `channel` from frame `start` to `out`, all
   from one storage. Returns how many: fewer at the end, 0 for a channel the
   buffer lacks, unbound, or a NULL `out`. */
YSE_C_API unsigned int yse_dsp_sample_reader_read(YseDspProcessor* p, unsigned int channel,
                                                  unsigned int start, float* out,
                                                  unsigned int count);
/** One sample; 0 outside the buffer. */
YSE_C_API float yse_dsp_sample_reader_at(YseDspProcessor* p, unsigned int channel,
                                         unsigned int frame);
/** `channel` at a fractional frame, linearly interpolated; 0 outside. */
YSE_C_API float yse_dsp_sample_reader_linear(YseDspProcessor* p, unsigned int channel,
                                             double position);
/** `channel` at a fractional frame through the 4-point cubic the players
   read with, the position held inside the buffer. */
YSE_C_API float yse_dsp_sample_reader_cubic(YseDspProcessor* p, unsigned int channel,
                                            double position);

/* ─── sample writer: one claim to write a buffer in place (sampleBufferWriter)
   The same rules as a reader. Writes keep the buffer's shape (a write outside
   it is dropped) and do not change its version. */

/** A writer of `buffer` (NULL: unbound). Control thread. */
YSE_C_API YseDspProcessor* yse_dsp_sample_writer_create(YseDspSampleBuffer* buffer);
YSE_C_API YseStatus yse_dsp_sample_writer_set_buffer(YseDspProcessor* p,
                                                     YseDspSampleBuffer* buffer);
YSE_C_API int yse_dsp_sample_writer_get_shape(YseDspProcessor* p, YseDspSampleShape* out);
YSE_C_API unsigned int yse_dsp_sample_writer_read(YseDspProcessor* p, unsigned int channel,
                                                  unsigned int start, float* out,
                                                  unsigned int count);
/** Write `count` samples into `channel` from frame `start`. Returns how many:
   fewer at the end, 0 for a channel the buffer lacks or a NULL `values`. */
YSE_C_API unsigned int yse_dsp_sample_writer_write(YseDspProcessor* p, unsigned int channel,
                                                   unsigned int start, const float* values,
                                                   unsigned int count);
YSE_C_API float yse_dsp_sample_writer_at(YseDspProcessor* p, unsigned int channel,
                                         unsigned int frame);
/** Set one sample. Returns 1, or 0 (nothing written) outside the buffer. */
YSE_C_API int yse_dsp_sample_writer_set(YseDspProcessor* p, unsigned int channel,
                                        unsigned int frame, float value);

#ifdef __cplusplus
}
#endif

#endif
