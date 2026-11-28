/**
  @file
  yse_dsp_sampling.h — the MSP port's processors that read and write shared
  sample buffers. C ABI mirror of sampleAccess, sampleIndexWriter,
  sampleIndexReader (sampling/sampleAccess.hpp), tableLookup, transferLookup,
  waveReader, firFilter, stutter, bufferRecorder, bufferPlayer, groovePlayer
  (with their playerOutputs), timeStretch and waveformView (issue #1303, a
  follow-up of #1173). The buffers themselves, and the sample reader and
  writer handles, are in yse_dsp_sample_buffer.h.

  Every class is a YseDspProcessor and follows yse_dsp_processor.h: its own
  constructor, yse_dsp_processor_destroy, a class-checked handle (a handle of
  another class is refused like NULL), host float arrays processed in
  128-sample engine blocks, and no allocation, lock or yse_last_error() in a
  process, sample or setter call unless the call says so.

  How a processor reaches a buffer. Two shapes, one per kind of call:

  - A class that reads or writes a buffer block after block (the index
    reader and writer, tableLookup, transferLookup, waveReader, firFilter,
    bufferRecorder, bufferPlayer, groovePlayer) BINDS it with its
    yse_dsp_CLASS_set_buffer: the handle takes its own claim and its own
    share of the buffer, so it goes on reading a buffer whose every
    YseDspSampleBuffer handle was destroyed. set_buffer follows the binding
    rule of yse_dsp_sample_buffer.h: a control-thread call (it allocates and
    locks) that may run while another thread processes the handle, taken by
    that thread's next call; NULL unbinds. Unbound, or bound to an empty
    buffer, a class reads silence and writes nothing. Each process call pins
    the buffer once per 128-sample block, so an edit or a reload made
    meanwhile is heard from the next block on and never half.
  - A call that touches a buffer once (sampleAccess's read and write,
    stutter's copy_to, waveformView's mouse and snapped, and plotData's
    buffer frame in yse_dsp_analysis.h) takes a sample reader or writer
    handle for that call and holds nothing afterwards. It pins the buffer
    once for the call. A reader or writer handle of another class refuses the
    call.

  Planar channels. Multichannel outputs are an array of `count` channel
  pointers. Output k is the class's output k; an entry that is NULL is not
  written, and an entry past the class's channels is written as silence.
  Multichannel inputs follow yse_dsp_dynamics.h: a NULL entry, or a channel
  past the count, is silence.

  Events gathered over a call. A player's done, a stutter's state and the
  like are the engine's report of its last block; where a host call spans
  several blocks, the C getter reports the whole call (done is 1 when any
  block of the call reached the end point).

  Setters that allocate say so (the players' and waveReader's channel counts,
  timeStretch's markers): they return YSE_OK, YSE_ERR_INVALID_HANDLE, or
  YSE_ERR_EXCEPTION with yse_last_error() set and the processor unchanged.
  timeStretch's render and process allocate and take as long as the audio is
  long: a worker thread's calls, never the audio callback.

  Not mirrored: playerOutputs is the players' output stage, reached through
  their process calls rather than a handle; loopCrossfade and sampleRegion are
  the players' internal value types (bufferRecorder's region is
  yse_dsp_buffer_recorder_get_region). The engine's out() / sync() buffer
  accessors are the process calls' output arrays.
*/

#ifndef YSE_C_DSP_SAMPLING_H_INCLUDED
#define YSE_C_DSP_SAMPLING_H_INCLUDED

#include "yse_common.h"
#include "yse_dsp_processor.h"
#include "yse_dsp_sample_buffer.h"
#include "yse_enums.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ─── sampleAccess: one sample at a time by index (~peek) ────────────────── */

YSE_C_API YseDspProcessor* yse_dsp_sample_access_create(void);
/** The channel read and written, from 0. 0. */
YSE_C_API void yse_dsp_sample_access_set_channel(YseDspProcessor* p, unsigned int channel);
YSE_C_API unsigned int yse_dsp_sample_access_get_channel(YseDspProcessor* p);
/** 1 limits a written value to -1 .. 1 first. 1. */
YSE_C_API void yse_dsp_sample_access_set_clip(YseDspProcessor* p, int on);
YSE_C_API int yse_dsp_sample_access_get_clip(YseDspProcessor* p);
/** The sample at `index` of the channel, through the sample writer `writer`,
   to `out`. Returns 1, or 0 (`out` untouched) outside the buffer, for a
   refused handle or writer, or a NULL `out`. */
YSE_C_API int yse_dsp_sample_access_read(YseDspProcessor* p, YseDspProcessor* writer, int index,
                                         float* out);
/** Write `value` at `index` of the channel. Returns 1, or 0 (nothing
   written). */
YSE_C_API int yse_dsp_sample_access_write(YseDspProcessor* p, YseDspProcessor* writer, int index,
                                          float value);

/* ─── sampleIndexWriter: a signal written at indexes (~poke) ─────────────── */

YSE_C_API YseDspProcessor* yse_dsp_sample_index_writer_create(void);
/** The buffer written (binding rule above). */
YSE_C_API YseStatus yse_dsp_sample_index_writer_set_buffer(YseDspProcessor* p,
                                                           YseDspSampleBuffer* buffer);
YSE_C_API void yse_dsp_sample_index_writer_set_channel(YseDspProcessor* p, unsigned int channel);
YSE_C_API unsigned int yse_dsp_sample_index_writer_get_channel(YseDspProcessor* p);
/** Sample i of `values` to the frame sample i of `indexes` gives (truncated;
   below 0, NaN or past the end writes nothing). Returns how many samples
   were written over the call; 0 for a refused handle or a NULL array. */
YSE_C_API unsigned int yse_dsp_sample_index_writer_process(YseDspProcessor* p, const float* values,
                                                           const float* indexes,
                                                           unsigned int length);
/** A constant value at per-sample indexes. */
YSE_C_API unsigned int yse_dsp_sample_index_writer_process_value(YseDspProcessor* p, float value,
                                                                 const float* indexes,
                                                                 unsigned int length);
/** Per-sample values at one index: each engine block writes its last value,
   so the call leaves the last value of `values` there. */
YSE_C_API unsigned int yse_dsp_sample_index_writer_process_index(YseDspProcessor* p,
                                                                 const float* values, float index,
                                                                 unsigned int length);
/** One write. Returns 1, or 0 when nothing was written. */
YSE_C_API unsigned int yse_dsp_sample_index_writer_write(YseDspProcessor* p, float value,
                                                         float index);

/* ─── sampleIndexReader: a buffer read at indexes (~index) ───────────────── */

YSE_C_API YseDspProcessor* yse_dsp_sample_index_reader_create(void);
YSE_C_API YseStatus yse_dsp_sample_index_reader_set_buffer(YseDspProcessor* p,
                                                           YseDspSampleBuffer* buffer);
YSE_C_API void yse_dsp_sample_index_reader_set_channel(YseDspProcessor* p, unsigned int channel);
YSE_C_API unsigned int yse_dsp_sample_index_reader_get_channel(YseDspProcessor* p);
/** The channel's sample at `index`, truncated and held inside the buffer; 0
   for a channel the buffer lacks or an empty buffer. */
YSE_C_API float yse_dsp_sample_index_reader_read(YseDspProcessor* p, float index);
YSE_C_API unsigned int yse_dsp_sample_index_reader_process(YseDspProcessor* p, const float* indexes,
                                                           float* out, unsigned int length);
/** Every sample read at `index`. */
YSE_C_API unsigned int yse_dsp_sample_index_reader_process_index(YseDspProcessor* p, float index,
                                                                 float* out, unsigned int length);

/* ─── tableLookup: a buffer as a table at signal rate (~table) ───────────── */

/** Max's default value range. */
#define YSE_DSP_TABLE_DEFAULT_RANGE 128

YSE_C_API YseDspProcessor* yse_dsp_table_lookup_create(void);
YSE_C_API YseStatus yse_dsp_table_lookup_set_buffer(YseDspProcessor* p, YseDspSampleBuffer* buffer);
YSE_C_API void yse_dsp_table_lookup_set_channel(YseDspProcessor* p, unsigned int channel);
YSE_C_API unsigned int yse_dsp_table_lookup_get_channel(YseDspProcessor* p);
YSE_C_API void yse_dsp_table_lookup_set_interp(YseDspProcessor* p, YseDspTableInterp interp);
YSE_C_API YseDspTableInterp yse_dsp_table_lookup_get_interp(YseDspProcessor* p);
YSE_C_API void yse_dsp_table_lookup_set_extend(YseDspProcessor* p, YseDspTableExtend extend);
YSE_C_API YseDspTableExtend yse_dsp_table_lookup_get_extend(YseDspProcessor* p);
YSE_C_API void yse_dsp_table_lookup_set_mode(YseDspProcessor* p, YseDspTableMode mode);
YSE_C_API YseDspTableMode yse_dsp_table_lookup_get_mode(YseDspProcessor* p);
YSE_C_API void yse_dsp_table_lookup_set_trigger(YseDspProcessor* p, YseDspTableTrigger trigger);
YSE_C_API YseDspTableTrigger yse_dsp_table_lookup_get_trigger(YseDspProcessor* p);
/** Scale the input range `lo` .. `hi` to the table's length; equal ends, or
   one not finite, clear it. */
YSE_C_API void yse_dsp_table_lookup_set_input_map(YseDspProcessor* p, float lo, float hi);
YSE_C_API void yse_dsp_table_lookup_clear_input_map(YseDspProcessor* p);
YSE_C_API int yse_dsp_table_lookup_has_input_map(YseDspProcessor* p);
/** Scale the table's value range to `lo` .. `hi`; equal ends, or one not
   finite, clear it. */
YSE_C_API void yse_dsp_table_lookup_set_output_scale(YseDspProcessor* p, float lo, float hi);
YSE_C_API void yse_dsp_table_lookup_clear_output_scale(YseDspProcessor* p);
YSE_C_API int yse_dsp_table_lookup_has_output_scale(YseDspProcessor* p);
/** The value range the output scale maps from; below 1 is 1. 128. */
YSE_C_API void yse_dsp_table_lookup_set_range(YseDspProcessor* p, int range);
YSE_C_API int yse_dsp_table_lookup_get_range(YseDspProcessor* p);
/** 1: the value range is -range .. range, not 0 .. range - 1. 0. */
YSE_C_API void yse_dsp_table_lookup_set_signed_range(YseDspProcessor* p, int on);
YSE_C_API int yse_dsp_table_lookup_get_signed_range(YseDspProcessor* p);
/** Restart the random draws. */
YSE_C_API void yse_dsp_table_lookup_seed(YseDspProcessor* p, unsigned int seed);
/** A number for the input while no signal drives it (Max's float): the
   position in LOOKUP, a trigger test in INCREMENT and RANDOM. Reads the
   bound buffer. */
YSE_C_API void yse_dsp_table_lookup_set_value(YseDspProcessor* p, float value);
/** Where the next next / prev goes, read itself rather than stepped to. */
YSE_C_API void yse_dsp_table_lookup_go_to(YseDspProcessor* p, float index);
/** Step the position one entry up (past the end to the start). */
YSE_C_API void yse_dsp_table_lookup_next(YseDspProcessor* p);
/** Step the position one entry down (below 0 to the end). */
YSE_C_API void yse_dsp_table_lookup_prev(YseDspProcessor* p);
/** Make the position an entry drawn at random, in proportion to its value. */
YSE_C_API void yse_dsp_table_lookup_draw(YseDspProcessor* p);
/** The position, as a table index. */
YSE_C_API double yse_dsp_table_lookup_get_position(YseDspProcessor* p);
/** A block driven by `in`: an index per sample in LOOKUP, triggers in the
   other modes. */
YSE_C_API unsigned int yse_dsp_table_lookup_process(YseDspProcessor* p, const float* in, float* out,
                                                    unsigned int length);
/** A block with no input signal: the position read for each sample. */
YSE_C_API unsigned int yse_dsp_table_lookup_process_position(YseDspProcessor* p, float* out,
                                                             unsigned int length);
/** One sample: the table at `index` (no input map) through the
   interpolation, the out-of-range rule and the output scale. */
YSE_C_API float yse_dsp_table_lookup_read(YseDspProcessor* p, double index);

/* ─── transferLookup: a buffer as a transfer function (~lookup) ──────────── */

/** The table size a new handle starts with. */
#define YSE_DSP_TRANSFER_DEFAULT_SIZE 512

YSE_C_API YseDspProcessor* yse_dsp_transfer_lookup_create(void);
YSE_C_API YseStatus yse_dsp_transfer_lookup_set_buffer(YseDspProcessor* p,
                                                       YseDspSampleBuffer* buffer);
YSE_C_API void yse_dsp_transfer_lookup_set_channel(YseDspProcessor* p, unsigned int channel);
YSE_C_API unsigned int yse_dsp_transfer_lookup_get_channel(YseDspProcessor* p);
/** The frame -1 reads; below 0 is 0. 0. */
YSE_C_API void yse_dsp_transfer_lookup_set_offset(YseDspProcessor* p, int frames);
YSE_C_API int yse_dsp_transfer_lookup_get_offset(YseDspProcessor* p);
/** The frame the table ends before, from the start of the buffer; below 0 is
   0. 512. */
YSE_C_API void yse_dsp_transfer_lookup_set_size(YseDspProcessor* p, int frames);
YSE_C_API int yse_dsp_transfer_lookup_get_size(YseDspProcessor* p);
/** The table at input `x` (-1 .. 1); 0 outside or without a table. */
YSE_C_API float yse_dsp_transfer_lookup_read(YseDspProcessor* p, float x);
YSE_C_API unsigned int yse_dsp_transfer_lookup_process(YseDspProcessor* p, const float* in,
                                                       float* out, unsigned int length);
YSE_C_API unsigned int yse_dsp_transfer_lookup_process_value(YseDspProcessor* p, float x,
                                                             float* out, unsigned int length);

/* ─── waveReader: a buffer region as one cycle (~wave, ~2d.wave) ─────────── */

#define YSE_DSP_WAVE_MAX_CHANNELS 64

/** `channels` outputs (1 .. YSE_DSP_WAVE_MAX_CHANNELS, held there). */
YSE_C_API YseDspProcessor* yse_dsp_wave_reader_create(unsigned int channels);
YSE_C_API YseStatus yse_dsp_wave_reader_set_buffer(YseDspProcessor* p, YseDspSampleBuffer* buffer);
/** The number of outputs. Allocates (see the file comment). */
YSE_C_API YseStatus yse_dsp_wave_reader_set_channels(YseDspProcessor* p, unsigned int channels);
YSE_C_API unsigned int yse_dsp_wave_reader_get_channels(YseDspProcessor* p);
/** The region's start in ms into the buffer. 0. */
YSE_C_API void yse_dsp_wave_reader_set_start(YseDspProcessor* p, float ms);
YSE_C_API float yse_dsp_wave_reader_get_start(YseDspProcessor* p);
/** The region's end in ms; 0 is the end of the buffer. 0. */
YSE_C_API void yse_dsp_wave_reader_set_end(YseDspProcessor* p, float ms);
YSE_C_API float yse_dsp_wave_reader_get_end(YseDspProcessor* p);
/** The rows the region is cut into; 0 and 1 are one row. 1. */
YSE_C_API void yse_dsp_wave_reader_set_rows(YseDspProcessor* p, unsigned int rows);
YSE_C_API unsigned int yse_dsp_wave_reader_get_rows(YseDspProcessor* p);
YSE_C_API void yse_dsp_wave_reader_set_interp(YseDspProcessor* p, YseDspWaveInterp interp);
YSE_C_API YseDspWaveInterp yse_dsp_wave_reader_get_interp(YseDspProcessor* p);
/** The Hermite curve's bias and tension. 0 and 0. */
YSE_C_API void yse_dsp_wave_reader_set_bias(YseDspProcessor* p, float bias);
YSE_C_API float yse_dsp_wave_reader_get_bias(YseDspProcessor* p);
YSE_C_API void yse_dsp_wave_reader_set_tension(YseDspProcessor* p, float tension);
YSE_C_API float yse_dsp_wave_reader_get_tension(YseDspProcessor* p);
/** One sample of buffer channel `channel` at `phase`, in the row `row_phase`
   picks. */
YSE_C_API float yse_dsp_wave_reader_read(YseDspProcessor* p, unsigned int channel, float phase,
                                         float row_phase);
/** A block at the phases of `phase`, in the first row; planar outputs. */
YSE_C_API unsigned int yse_dsp_wave_reader_process(YseDspProcessor* p, const float* phase,
                                                   float* const* outs, unsigned int count,
                                                   unsigned int length);
/** A block in the rows `row_phase` picks, sample by sample. */
YSE_C_API unsigned int yse_dsp_wave_reader_process_rows(YseDspProcessor* p, const float* phase,
                                                        const float* row_phase, float* const* outs,
                                                        unsigned int count, unsigned int length);

/* ─── firFilter: taps read from a buffer (~buffir) ───────────────────────── */

#define YSE_DSP_FIR_MAX_TAPS 4096

YSE_C_API YseDspProcessor* yse_dsp_fir_filter_create(void);
/** The buffer the taps are read from, at the start of every block. */
YSE_C_API YseStatus yse_dsp_fir_filter_set_buffer(YseDspProcessor* p, YseDspSampleBuffer* buffer);
YSE_C_API void yse_dsp_fir_filter_set_channel(YseDspProcessor* p, unsigned int channel);
YSE_C_API unsigned int yse_dsp_fir_filter_get_channel(YseDspProcessor* p);
/** The frame of the first tap; below 0 is 0. 0. */
YSE_C_API void yse_dsp_fir_filter_set_offset(YseDspProcessor* p, int frames);
YSE_C_API int yse_dsp_fir_filter_get_offset(YseDspProcessor* p);
/** The taps, 0 .. YSE_DSP_FIR_MAX_TAPS (held there). 0: silence. */
YSE_C_API void yse_dsp_fir_filter_set_size(YseDspProcessor* p, int taps);
YSE_C_API int yse_dsp_fir_filter_get_size(YseDspProcessor* p);
/** Set the input history to 0. */
YSE_C_API void yse_dsp_fir_filter_clear(YseDspProcessor* p);
/** The taps the last block used: the size cut at the end of the buffer. */
YSE_C_API unsigned int yse_dsp_fir_filter_get_taps(YseDspProcessor* p);
YSE_C_API unsigned int yse_dsp_fir_filter_process(YseDspProcessor* p, const float* in, float* out,
                                                  unsigned int length);
YSE_C_API unsigned int yse_dsp_fir_filter_process_value(YseDspProcessor* p, float x, float* out,
                                                        unsigned int length);

/* ─── stutter: replays the last fragment recorded (~stutter) ─────────────── */

#define YSE_DSP_STUTTER_MAX_OUTPUTS 30
#define YSE_DSP_STUTTER_MAX_CAPACITY 4194304
#define YSE_DSP_STUTTER_DEFAULT_CAPACITY 88200
#define YSE_DSP_STUTTER_DEFAULT_SIZE 4410

/** A record buffer of `capacity` samples (1 .. YSE_DSP_STUTTER_MAX_CAPACITY)
   and `outputs` outputs and phases (1 .. YSE_DSP_STUTTER_MAX_OUTPUTS), both
   held in range. */
YSE_C_API YseDspProcessor* yse_dsp_stutter_create(unsigned int capacity, unsigned int outputs);
YSE_C_API unsigned int yse_dsp_stutter_get_capacity(YseDspProcessor* p);
YSE_C_API unsigned int yse_dsp_stutter_get_outputs(YseDspProcessor* p);
/** The largest size, at most the capacity. The capacity. */
YSE_C_API void yse_dsp_stutter_set_max_size(YseDspProcessor* p, unsigned int samples);
YSE_C_API unsigned int yse_dsp_stutter_get_max_size(YseDspProcessor* p);
/** The samples a trigger copies, at most the max size. */
YSE_C_API void yse_dsp_stutter_set_size(YseDspProcessor* p, unsigned int samples);
YSE_C_API unsigned int yse_dsp_stutter_get_size(YseDspProcessor* p);
/** 1 for positive triggers (the default), 0 for negative ones. */
YSE_C_API void yse_dsp_stutter_set_polarity(YseDspProcessor* p, int positive);
YSE_C_API int yse_dsp_stutter_get_polarity(YseDspProcessor* p);
/** Samples copied per engine block after a trigger; 0 copies at once. */
YSE_C_API void yse_dsp_stutter_set_copy_rate(YseDspProcessor* p, unsigned int samples);
YSE_C_API unsigned int yse_dsp_stutter_get_copy_rate(YseDspProcessor* p);
/** The random gain variation, 0 .. 1. 0. */
YSE_C_API void yse_dsp_stutter_set_amp_variation(YseDspProcessor* p, float amount);
YSE_C_API float yse_dsp_stutter_get_amp_variation(YseDspProcessor* p);
/** The chance in percent that a trigger silences the outputs. 0. */
YSE_C_API void yse_dsp_stutter_set_dropout_chance(YseDspProcessor* p, float percent);
YSE_C_API float yse_dsp_stutter_get_dropout_chance(YseDspProcessor* p);
/** The chance in percent that a trigger keeps the fragment it has. 0. */
YSE_C_API void yse_dsp_stutter_set_repeat_chance(YseDspProcessor* p, float percent);
YSE_C_API float yse_dsp_stutter_get_repeat_chance(YseDspProcessor* p);
YSE_C_API void yse_dsp_stutter_seed(YseDspProcessor* p, unsigned int seed);
/** Copy at the first sample of the next block (Max's bang). */
YSE_C_API void yse_dsp_stutter_trigger(YseDspProcessor* p);
/** Zero the record buffer and the fragment, stop a copy. */
YSE_C_API void yse_dsp_stutter_clear(YseDspProcessor* p);
/** The fragment's length: the size at the last trigger that copied. */
YSE_C_API unsigned int yse_dsp_stutter_get_length(YseDspProcessor* p);
/** 1 when the last trigger dropped the outputs out. */
YSE_C_API int yse_dsp_stutter_get_dropped_out(YseDspProcessor* p);
/** The gain the last trigger drew. */
YSE_C_API float yse_dsp_stutter_get_gain(YseDspProcessor* p);
/** 1 while a copy spread over blocks still runs. */
YSE_C_API int yse_dsp_stutter_get_copying(YseDspProcessor* p);
/** The fragment, a list getter: returns its length. */
YSE_C_API unsigned int yse_dsp_stutter_get_fragment(YseDspProcessor* p, float* out,
                                                    unsigned int capacity);
/** A block: `in` recorded (required), `trigger` tested for edges (NULL: no
   triggers), output k read at phase `phases[k]` (a NULL entry, or one past
   `phase_count`, reads phase 0). Planar outputs. */
YSE_C_API unsigned int yse_dsp_stutter_process(YseDspProcessor* p, const float* in,
                                               const float* trigger, const float* const* phases,
                                               unsigned int phase_count, float* const* outs,
                                               unsigned int count, unsigned int length);
/** The same with one phase for every output (NULL: phase 0). */
YSE_C_API unsigned int yse_dsp_stutter_process_phase(YseDspProcessor* p, const float* in,
                                                     const float* trigger, const float* phase,
                                                     float* const* outs, unsigned int count,
                                                     unsigned int length);
/** Write the fragment into `channel` from `frame`, through the sample writer
   `writer` (Max's setbuf). Returns how many samples were written. */
YSE_C_API unsigned int yse_dsp_stutter_copy_to(YseDspProcessor* p, YseDspProcessor* writer,
                                               unsigned int channel, unsigned int frame);

/* ─── bufferRecorder: signals recorded into a buffer (~record) ───────────── */

#define YSE_DSP_RECORDER_MAX_CHANNELS 64

YSE_C_API YseDspProcessor* yse_dsp_buffer_recorder_create(void);
YSE_C_API YseStatus yse_dsp_buffer_recorder_set_buffer(YseDspProcessor* p,
                                                       YseDspSampleBuffer* buffer);
/** Start recording (at the start point, or with append where the last
   recording stopped), or stop. */
YSE_C_API void yse_dsp_buffer_recorder_record(YseDspProcessor* p, int on);
/** 1 while a recording runs; 0 once it stopped at the end point. */
YSE_C_API int yse_dsp_buffer_recorder_get_recording(YseDspProcessor* p);
YSE_C_API void yse_dsp_buffer_recorder_set_append(YseDspProcessor* p, int on);
YSE_C_API int yse_dsp_buffer_recorder_get_append(YseDspProcessor* p);
YSE_C_API void yse_dsp_buffer_recorder_set_loop(YseDspProcessor* p, int on);
YSE_C_API int yse_dsp_buffer_recorder_get_loop(YseDspProcessor* p);
/** Both loop points in ms; an end of 0 is the end of the buffer. */
YSE_C_API void yse_dsp_buffer_recorder_set_loop_points(YseDspProcessor* p, float start_ms,
                                                       float end_ms);
YSE_C_API void yse_dsp_buffer_recorder_set_loop_start(YseDspProcessor* p, float ms);
YSE_C_API float yse_dsp_buffer_recorder_get_loop_start(YseDspProcessor* p);
YSE_C_API void yse_dsp_buffer_recorder_set_loop_end(YseDspProcessor* p, float ms);
YSE_C_API float yse_dsp_buffer_recorder_get_loop_end(YseDspProcessor* p);
/** Both loop points back to 0: the whole buffer. */
YSE_C_API void yse_dsp_buffer_recorder_reset(YseDspProcessor* p);
/** The loop points in frames of the bound buffer, as the next block uses
   them. Returns 1, or 0 for a refused handle (start and end untouched). */
YSE_C_API int yse_dsp_buffer_recorder_get_region(YseDspProcessor* p, unsigned int* start,
                                                 unsigned int* end);
/** The frame the next sample goes to. */
YSE_C_API unsigned int yse_dsp_buffer_recorder_get_position(YseDspProcessor* p);
/** One input into channel 0; the sync output (0 .. 1 over the loop while
   recording) to the optional `sync`. */
YSE_C_API unsigned int yse_dsp_buffer_recorder_process(YseDspProcessor* p, const float* in,
                                                       float* sync, unsigned int length);
/** `count` inputs, input i into channel i (planar; a NULL entry records
   silence; inputs past YSE_DSP_RECORDER_MAX_CHANNELS are dropped). */
YSE_C_API unsigned int yse_dsp_buffer_recorder_process_channels(YseDspProcessor* p,
                                                                const float* const* ins,
                                                                unsigned int count, float* sync,
                                                                unsigned int length);

/* ─── bufferPlayer: start-to-end playback (~play) ────────────────────────── */

#define YSE_DSP_PLAYER_MAX_CHANNELS 64
#define YSE_DSP_PLAYER_DEFAULT_INTERP_TIME 50.f

/** A stopped player with `channels` outputs (1 .. YSE_DSP_PLAYER_MAX_CHANNELS,
   held there). */
YSE_C_API YseDspProcessor* yse_dsp_buffer_player_create(unsigned int channels);
YSE_C_API YseStatus yse_dsp_buffer_player_set_buffer(YseDspProcessor* p,
                                                     YseDspSampleBuffer* buffer);
/** The number of outputs. Allocates. */
YSE_C_API YseStatus yse_dsp_buffer_player_set_channels(YseDspProcessor* p, unsigned int channels);
YSE_C_API unsigned int yse_dsp_buffer_player_get_channels(YseDspProcessor* p);
/** Play from `start_ms` to `end_ms` (below 0: the buffer's end) over
   `duration_ms` (0 or below: normal speed); an end before the start plays
   backward. */
YSE_C_API void yse_dsp_buffer_player_start(YseDspProcessor* p, float start_ms, float end_ms,
                                           float duration_ms);
/** Stop. Not an end: done stays 0. */
YSE_C_API void yse_dsp_buffer_player_stop(YseDspProcessor* p);
YSE_C_API void yse_dsp_buffer_player_pause(YseDspProcessor* p);
YSE_C_API void yse_dsp_buffer_player_resume(YseDspProcessor* p);
YSE_C_API int yse_dsp_buffer_player_get_playing(YseDspProcessor* p);
YSE_C_API int yse_dsp_buffer_player_get_paused(YseDspProcessor* p);
/** 1 when a block of the last process call reached the end point (not in a
   loop). A start, stop, pause or resume clears it. */
YSE_C_API int yse_dsp_buffer_player_get_done(YseDspProcessor* p);
/** Where playback is, in ms into the buffer. */
YSE_C_API double yse_dsp_buffer_player_get_position(YseDspProcessor* p);
YSE_C_API void yse_dsp_buffer_player_set_loop(YseDspProcessor* p, int on);
YSE_C_API int yse_dsp_buffer_player_get_loop(YseDspProcessor* p);
YSE_C_API void yse_dsp_buffer_player_set_loop_interp(YseDspProcessor* p, int on);
YSE_C_API int yse_dsp_buffer_player_get_loop_interp(YseDspProcessor* p);
/** The loop crossfade in ms; below 0 or NaN is 0. 50. */
YSE_C_API void yse_dsp_buffer_player_set_interp_time(YseDspProcessor* p, float ms);
YSE_C_API float yse_dsp_buffer_player_get_interp_time(YseDspProcessor* p);
/** A block playing on its own; planar outputs. */
YSE_C_API unsigned int yse_dsp_buffer_player_process(YseDspProcessor* p, float* const* outs,
                                                     unsigned int count, unsigned int length);
/** A block at the positions of `positions_ms`; playback on its own neither
   moves nor ends meanwhile. */
YSE_C_API unsigned int yse_dsp_buffer_player_process_positions(YseDspProcessor* p,
                                                               const float* positions_ms,
                                                               float* const* outs,
                                                               unsigned int count,
                                                               unsigned int length);

/* ─── groovePlayer: variable-rate looping playback (~groove) ─────────────── */

/** A player at position 0 with `channels` outputs, playing as soon as its
   speed is not 0. */
YSE_C_API YseDspProcessor* yse_dsp_groove_player_create(unsigned int channels);
YSE_C_API YseStatus yse_dsp_groove_player_set_buffer(YseDspProcessor* p,
                                                     YseDspSampleBuffer* buffer);
/** The number of outputs. Allocates. */
YSE_C_API YseStatus yse_dsp_groove_player_set_channels(YseDspProcessor* p, unsigned int channels);
YSE_C_API unsigned int yse_dsp_groove_player_get_channels(YseDspProcessor* p);
/** Jump to `ms` and play from there; below 0 or NaN is 0. */
YSE_C_API void yse_dsp_groove_player_set_position(YseDspProcessor* p, float ms);
YSE_C_API double yse_dsp_groove_player_get_position(YseDspProcessor* p);
/** Jump to the loop start (end) and play from there. */
YSE_C_API void yse_dsp_groove_player_start_loop(YseDspProcessor* p);
YSE_C_API void yse_dsp_groove_player_end_loop(YseDspProcessor* p);
/** Stop until the next set_position, start_loop or end_loop. */
YSE_C_API void yse_dsp_groove_player_stop(YseDspProcessor* p);
YSE_C_API int yse_dsp_groove_player_get_playing(YseDspProcessor* p);
/** Both loop points in ms; an end of 0 is the end of the buffer. */
YSE_C_API void yse_dsp_groove_player_set_loop_points(YseDspProcessor* p, float start_ms,
                                                     float end_ms);
YSE_C_API void yse_dsp_groove_player_set_loop_start(YseDspProcessor* p, float ms);
YSE_C_API float yse_dsp_groove_player_get_loop_start(YseDspProcessor* p);
YSE_C_API void yse_dsp_groove_player_set_loop_end(YseDspProcessor* p, float ms);
YSE_C_API float yse_dsp_groove_player_get_loop_end(YseDspProcessor* p);
/** Both loop points back to 0: the whole buffer. */
YSE_C_API void yse_dsp_groove_player_reset(YseDspProcessor* p);
YSE_C_API void yse_dsp_groove_player_set_loop(YseDspProcessor* p, YseDspGrooveLoop mode);
YSE_C_API YseDspGrooveLoop yse_dsp_groove_player_get_loop(YseDspProcessor* p);
YSE_C_API void yse_dsp_groove_player_set_loop_interp(YseDspProcessor* p, int on);
YSE_C_API int yse_dsp_groove_player_get_loop_interp(YseDspProcessor* p);
YSE_C_API void yse_dsp_groove_player_set_interp_time(YseDspProcessor* p, float ms);
YSE_C_API float yse_dsp_groove_player_get_interp_time(YseDspProcessor* p);
/** A block at the speeds of `speed`; planar outputs and the optional sync
   (0 .. 1 over the loop). */
YSE_C_API unsigned int yse_dsp_groove_player_process(YseDspProcessor* p, const float* speed,
                                                     float* const* outs, unsigned int count,
                                                     float* sync, unsigned int length);
/** A block at the constant `speed`. */
YSE_C_API unsigned int yse_dsp_groove_player_process_speed(YseDspProcessor* p, float speed,
                                                           float* const* outs, unsigned int count,
                                                           float* sync, unsigned int length);
/** A block read where `phases` says, as a fraction of the loop (~phasegroove). */
YSE_C_API unsigned int yse_dsp_groove_player_process_phase(YseDspProcessor* p, const float* phases,
                                                           float* const* outs, unsigned int count,
                                                           float* sync, unsigned int length);
/** A block at the constant phase `at`: holds the sample there. */
YSE_C_API unsigned int yse_dsp_groove_player_process_phase_value(YseDspProcessor* p, float at,
                                                                 float* const* outs,
                                                                 unsigned int count, float* sync,
                                                                 unsigned int length);

/* ─── timeStretch: offline stretching and pitch shifting (~stretch) ──────────
   Settings are plain values. render and process allocate and run as long as
   the audio is long: a worker thread's calls. The progress callback is called
   on that same thread, during the call, with the share done (0 .. 1); it
   returns 0 to stop, which makes the call fail and leaves the target as it
   was. */

#define YSE_DSP_STRETCH_MIN_STRETCH 0.0625f
#define YSE_DSP_STRETCH_MAX_STRETCH 16.f
#define YSE_DSP_STRETCH_MIN_PITCH 0.25f
#define YSE_DSP_STRETCH_MAX_PITCH 4.f
#define YSE_DSP_STRETCH_MIN_STANDARD_PITCH 400.f
#define YSE_DSP_STRETCH_MAX_STANDARD_PITCH 500.f

/** Called during render / process on the calling thread; return 0 to stop. */
typedef int(YSE_C_CALLBACK* YseDspStretchProgressCallback)(float done, void* user_data);

/** One point of the time map: source frame `source` lands on result frame
   `destination`, and the pitch is `pitch` times the original up to the next
   marker (0: the handle's pitch). Frames at the buffer's own rate. */
typedef struct YseDspStretchMarker {
  double source;
  double destination;
  float pitch;
} YseDspStretchMarker;

YSE_C_API YseDspProcessor* yse_dsp_time_stretch_create(void);
/** The length factor, held to the min .. max; not finite or not above 0:
   ignored. 1. */
YSE_C_API void yse_dsp_time_stretch_set_stretch(YseDspProcessor* p, float factor);
YSE_C_API float yse_dsp_time_stretch_get_stretch(YseDspProcessor* p);
/** The pitch factor, held to the min .. max. 1. */
YSE_C_API void yse_dsp_time_stretch_set_pitch(YseDspProcessor* p, float factor);
YSE_C_API float yse_dsp_time_stretch_get_pitch(YseDspProcessor* p);
/** The pitch in cents: set_pitch(2^(cents / 1200)). */
YSE_C_API void yse_dsp_time_stretch_set_cents(YseDspProcessor* p, float cents);
YSE_C_API void yse_dsp_time_stretch_set_quality(YseDspProcessor* p, YseDspStretchQuality quality);
YSE_C_API YseDspStretchQuality yse_dsp_time_stretch_get_quality(YseDspProcessor* p);
YSE_C_API void yse_dsp_time_stretch_set_mode(YseDspProcessor* p, YseDspStretchMode mode);
YSE_C_API YseDspStretchMode yse_dsp_time_stretch_get_mode(YseDspProcessor* p);
/** 1 pulls the result onto the nearest semitone. 0. */
YSE_C_API void yse_dsp_time_stretch_set_pitch_correction(YseDspProcessor* p, int on);
YSE_C_API int yse_dsp_time_stretch_get_pitch_correction(YseDspProcessor* p);
/** The A the correction tunes from, held to 400 .. 500 Hz. 440. */
YSE_C_API void yse_dsp_time_stretch_set_standard_pitch(YseDspProcessor* p, float hz);
YSE_C_API float yse_dsp_time_stretch_get_standard_pitch(YseDspProcessor* p);
/** How long the correction takes to reach full strength, in ms. 0. */
YSE_C_API void yse_dsp_time_stretch_set_slur_time(YseDspProcessor* p, float ms);
YSE_C_API float yse_dsp_time_stretch_get_slur_time(YseDspProcessor* p);
/** A time map instead of the one stretch factor, in source order; an empty
   list clears it. A list setter that allocates: returns 1 when applied, 0
   when refused (handle, NULL list with a count, out of memory, or a list
   that breaks a rule). `error` (may be NULL) gets the reason
   (YSE_DSP_MARKERS_OK when applied) and `at` (may be NULL) the index of the
   marker at fault. A refused list leaves the markers as they were. */
YSE_C_API int yse_dsp_time_stretch_set_markers(YseDspProcessor* p,
                                               const YseDspStretchMarker* markers,
                                               unsigned int count, YseDspStretchMarkerError* error,
                                               size_t* at);
/** The time map, a list getter. */
YSE_C_API unsigned int yse_dsp_time_stretch_get_markers(YseDspProcessor* p,
                                                        YseDspStretchMarker* out,
                                                        unsigned int capacity);
YSE_C_API void yse_dsp_time_stretch_clear_markers(YseDspProcessor* p);
/** `error` in words, for a log line (static storage). */
YSE_C_API const char* yse_dsp_time_stretch_describe(YseDspStretchMarkerError error);
/** How many frames the result of `frames` source frames has. */
YSE_C_API unsigned int yse_dsp_time_stretch_output_frames(YseDspProcessor* p, unsigned int frames);
/** The frame size and overlap a buffer at `rate` Hz is analysed with. */
YSE_C_API unsigned int yse_dsp_time_stretch_frame_size(YseDspProcessor* p, float rate);
YSE_C_API unsigned int yse_dsp_time_stretch_overlap(YseDspProcessor* p);
/** One channel: `frames` samples of `input` at `rate` Hz, the result to
   `output` up to `capacity` samples. Returns the result's full length
   (output_frames), or 0 when `frames` is 0, `input` is NULL, the callback
   stopped it (nothing written then) or it failed (yse_last_error() set). */
YSE_C_API unsigned int yse_dsp_time_stretch_render(YseDspProcessor* p, const float* input,
                                                   unsigned int frames, float rate, float* output,
                                                   unsigned int capacity,
                                                   YseDspStretchProgressCallback progress,
                                                   void* user_data);
/** Every channel of `source` into `target` in one change (they may be the
   same buffer); readers of the target hear the old samples until the new
   ones are published, never a mix. YSE_ERR_GENERIC (yse_last_error() set)
   for an empty source or when the callback stopped it. */
YSE_C_API YseStatus yse_dsp_time_stretch_process(YseDspProcessor* p, YseDspSampleBuffer* source,
                                                 YseDspSampleBuffer* target,
                                                 YseDspStretchProgressCallback progress,
                                                 void* user_data);

/* ─── waveformView: a waveform display's state (~waveform) ───────────────────
   Times are ms at the buffer's own rate. Every call that can change what a
   display shows writes the optional `event` (what to report) and returns 1,
   or 0 for a refused handle (`event` untouched). Nothing allocates. */

#define YSE_DSP_WAVEFORM_DEFAULT_GRID 1000.0
#define YSE_DSP_WAVEFORM_DEFAULT_TEMPO 120.0
#define YSE_DSP_WAVEFORM_DEFAULT_BEATS 4
#define YSE_DSP_WAVEFORM_MAX_ZERO_SEARCH 65536
#define YSE_DSP_WAVEFORM_MIN_VERTICAL_ZOOM 1e-6f

/** What a call changed, and so what to report (waveformView::event). */
typedef struct YseDspWaveformEvent {
  int display; /**< report the display start and length */
  int selection; /**< report the selection start and end */
  int link; /**< report all four together */
  int mouse; /**< report the mouse */
  int edited; /**< samples were written */
  int tempo; /**< the tempo changed */
  float x; /**< the mouse across the display, 0 .. 1 */
  float y; /**< the amplitude under the mouse */
  YseDspWaveformMouse state;
} YseDspWaveformEvent;

YSE_C_API YseDspProcessor* yse_dsp_waveform_view_create(void);
/** The buffer's length and rate (0 or less: the engine's). */
YSE_C_API void yse_dsp_waveform_view_set_shape(YseDspProcessor* p, unsigned int frames,
                                               float sample_rate);
YSE_C_API unsigned int yse_dsp_waveform_view_get_frames(YseDspProcessor* p);
YSE_C_API float yse_dsp_waveform_view_get_sample_rate(YseDspProcessor* p);
YSE_C_API double yse_dsp_waveform_view_get_buffer_length(YseDspProcessor* p);
YSE_C_API int yse_dsp_waveform_view_set_display_start(YseDspProcessor* p, double ms,
                                                      YseDspWaveformEvent* event);
YSE_C_API double yse_dsp_waveform_view_get_display_start(YseDspProcessor* p);
/** 0 or less is the whole buffer. */
YSE_C_API int yse_dsp_waveform_view_set_display_length(YseDspProcessor* p, double ms,
                                                       YseDspWaveformEvent* event);
YSE_C_API double yse_dsp_waveform_view_get_display_length(YseDspProcessor* p);
YSE_C_API int yse_dsp_waveform_view_get_whole_buffer(YseDspProcessor* p);
YSE_C_API int yse_dsp_waveform_view_set_selection_start(YseDspProcessor* p, double ms,
                                                        YseDspWaveformEvent* event);
YSE_C_API double yse_dsp_waveform_view_get_selection_start(YseDspProcessor* p);
YSE_C_API int yse_dsp_waveform_view_set_selection_end(YseDspProcessor* p, double ms,
                                                      YseDspWaveformEvent* event);
YSE_C_API double yse_dsp_waveform_view_get_selection_end(YseDspProcessor* p);
/** All four, as a linked view reports them; NaN leaves one as it is. */
YSE_C_API int yse_dsp_waveform_view_link(YseDspProcessor* p, double start, double length,
                                         double selection_start, double selection_end,
                                         YseDspWaveformEvent* event);
/** The whole buffer from 0 and an empty selection at 0. */
YSE_C_API int yse_dsp_waveform_view_reset(YseDspProcessor* p, YseDspWaveformEvent* event);
/** Swap the selection with the one before its last change. */
YSE_C_API int yse_dsp_waveform_view_undo(YseDspProcessor* p, YseDspWaveformEvent* event);
/** One mouse event at `x` across the display (0 .. 1) and `y` up it (-1 ..
   1). `writer` (may be NULL) is a sample writer on the buffer shown: its
   shape is taken, DRAW writes into it and a zero-crossing snap reads it. */
YSE_C_API int yse_dsp_waveform_view_mouse(YseDspProcessor* p, float x, float y,
                                          YseDspWaveformMouse state, YseDspProcessor* writer,
                                          YseDspWaveformEvent* event);
/** The line at `position` in the line unit; negative or NaN hides it. */
YSE_C_API void yse_dsp_waveform_view_set_line(YseDspProcessor* p, double position);
/** The line in ms, -1 when hidden. */
YSE_C_API double yse_dsp_waveform_view_get_line(YseDspProcessor* p);
YSE_C_API void yse_dsp_waveform_view_set_line_unit(YseDspProcessor* p, YseDspWaveformUnit unit);
YSE_C_API YseDspWaveformUnit yse_dsp_waveform_view_get_line_unit(YseDspProcessor* p);
YSE_C_API void yse_dsp_waveform_view_set_mode(YseDspProcessor* p, YseDspWaveformMode mode);
YSE_C_API YseDspWaveformMode yse_dsp_waveform_view_get_mode(YseDspProcessor* p);
YSE_C_API void yse_dsp_waveform_view_set_output(YseDspProcessor* p, YseDspWaveformOutput output);
YSE_C_API YseDspWaveformOutput yse_dsp_waveform_view_get_output(YseDspProcessor* p);
YSE_C_API void yse_dsp_waveform_view_set_quiet(YseDspProcessor* p, int on);
YSE_C_API int yse_dsp_waveform_view_get_quiet(YseDspProcessor* p);
YSE_C_API void yse_dsp_waveform_view_set_snap(YseDspProcessor* p, YseDspWaveformSnap snap);
YSE_C_API YseDspWaveformSnap yse_dsp_waveform_view_get_snap(YseDspProcessor* p);
/** The grid in the unit; NaN is ignored. 1000. */
YSE_C_API void yse_dsp_waveform_view_set_grid(YseDspProcessor* p, double spacing);
YSE_C_API double yse_dsp_waveform_view_get_grid(YseDspProcessor* p);
/** The grid in ms; 0 when there is none. */
YSE_C_API double yse_dsp_waveform_view_get_grid_spacing(YseDspProcessor* p);
YSE_C_API void yse_dsp_waveform_view_set_ticks(YseDspProcessor* p, unsigned int ticks);
YSE_C_API unsigned int yse_dsp_waveform_view_get_ticks(YseDspProcessor* p);
/** Where the grid starts, in ms. */
YSE_C_API void yse_dsp_waveform_view_set_offset(YseDspProcessor* p, double ms);
YSE_C_API double yse_dsp_waveform_view_get_offset(YseDspProcessor* p);
YSE_C_API void yse_dsp_waveform_view_set_unit(YseDspProcessor* p, YseDspWaveformUnit unit);
YSE_C_API YseDspWaveformUnit yse_dsp_waveform_view_get_unit(YseDspProcessor* p);
/** The tempo (0 or less, or NaN, keeps it) and the beats in a bar (0 keeps
   them). */
YSE_C_API void yse_dsp_waveform_view_set_tempo(YseDspProcessor* p, double bpm,
                                               unsigned int beats_per_bar);
YSE_C_API double yse_dsp_waveform_view_get_tempo(YseDspProcessor* p);
YSE_C_API unsigned int yse_dsp_waveform_view_get_beats(YseDspProcessor* p);
/** The tempo that makes the selection one bar; the unit becomes BPM. */
YSE_C_API int yse_dsp_waveform_view_fit_tempo(YseDspProcessor* p, YseDspWaveformEvent* event);
YSE_C_API void yse_dsp_waveform_view_set_vertical_zoom(YseDspProcessor* p, float zoom);
YSE_C_API float yse_dsp_waveform_view_get_vertical_zoom(YseDspProcessor* p);
YSE_C_API void yse_dsp_waveform_view_set_vertical_offset(YseDspProcessor* p, float where);
YSE_C_API float yse_dsp_waveform_view_get_vertical_offset(YseDspProcessor* p);
YSE_C_API void yse_dsp_waveform_view_set_clip_draw(YseDspProcessor* p, int on);
YSE_C_API int yse_dsp_waveform_view_get_clip_draw(YseDspProcessor* p);
YSE_C_API void yse_dsp_waveform_view_set_zoom_down(YseDspProcessor* p, int on);
YSE_C_API int yse_dsp_waveform_view_get_zoom_down(YseDspProcessor* p);
/** The channel shown and drawn, from 0. */
YSE_C_API void yse_dsp_waveform_view_set_channel(YseDspProcessor* p, unsigned int channel);
YSE_C_API unsigned int yse_dsp_waveform_view_get_channel(YseDspProcessor* p);
/** The amplitude at `y`. */
YSE_C_API float yse_dsp_waveform_view_amplitude(YseDspProcessor* p, float y);
/** `ms` snapped and held within the buffer; a zero-crossing snap reads the
   optional sample writer `writer`. 0 for a refused handle or writer. */
YSE_C_API double yse_dsp_waveform_view_snapped(YseDspProcessor* p, double ms,
                                               YseDspProcessor* writer);

#ifdef __cplusplus
}
#endif

#endif
