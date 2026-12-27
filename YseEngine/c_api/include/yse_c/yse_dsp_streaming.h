/**
  @file
  yse_dsp_streaming.h — the MSP port's processors that stream sound files from
  disk, record to disk and play an SFZ instrument. C ABI mirror of
  fileStreamCues and fileStreamPlayer (sampling/fileStreamPlayer.hpp),
  filePlaylist, fileRecorder and sfzSampler (issue #1304, a follow-up of
  #1173): the engines of the patcher's ~sflist, ~sfplay, ~playlist,
  ~sfrecord and ~sfizz.

  Every processor here is a YseDspProcessor and follows yse_dsp_processor.h:
  its own constructor, yse_dsp_processor_destroy, a class-checked handle (a
  handle of another class is refused like NULL), host float arrays processed
  in 128-sample engine blocks. A cue table, YseDspFileStreamCues, is a share
  of a table, like a YseDspSampleBuffer.

  Two sides. Each class has a CONTROL side, which opens and reads files and
  allocates, and an AUDIO side, which plays: the transport calls, the
  settings, the process call and the getters of what the last block did. The
  two sides may run on two threads at once; that is what these classes are
  for. The audio side is one thread at a time, as for every processor, and it
  allocates nothing, takes no lock, touches no file and never sets
  yse_last_error(). The control side is any thread but the audio thread.

  File tasks. The control calls that open a file, or that take the engine's
  control lock a file call may hold for a while, do not run on the calling
  thread. They are FILE TASKS: the call copies its arguments into one of the
  processor's YSE_DSP_FILE_TASK_CAPACITY task slots and returns at once, and
  the engine's background file thread (the one that fills every stream)
  makes the engine call. A processor's tasks run one at a time, in the order
  they were submitted, because that thread is one thread.

  - A task call returns YSE_OK and, when `task` is not NULL, the task's id in
    `*task` (never 0). YSE_ERR_INVALID_HANDLE for a NULL handle or one of
    another class, YSE_ERR_INVALID_ARGUMENT for a NULL argument the call
    needs, YSE_ERR_GENERIC when every slot is taken (the call is then counted
    by yse_dsp_file_task_dropped), YSE_ERR_EXCEPTION when copying the
    arguments ran out of memory; yse_last_error() says why, and no task was
    made.
  - yse_dsp_file_task_poll asks where a task is without waiting. A finished
    task keeps its slot until poll has reported it DONE or FAILED once: the
    host takes every result it asked for, or the slots run out. A task
    submitted with `task` NULL is detached instead: its slot is freed when it
    finishes, and only yse_dsp_file_task_failed counts a failure.
  - Order is the host's guarantee to rely on, results the way to learn them:
    a transport call that needs what a task opens (play cue 1 after
    yse_dsp_file_stream_player_open) waits until poll has said DONE. A cue
    the player has no stream for yet is ignored, as in the engine.
  - Destroying a processor waits for the task that runs, if one does, and
    fails the ones that wait without running them.
  - While the engine is shut down (between yse_system_close and the next
    init) no background thread runs: a task submitted then fails at once.

  Names are opened as the host gives them: relative names against the working
  directory, through the engine's virtual file system (YSE::IO) when a C++
  host installed one. A standalone processor is not in a patch, so a
  YsePatcherPathResolverCallback is not asked: the host names the file
  itself, and resolves it first, as for yse_dsp_sample_buffer_read.

  Cleanup. What the audio side lets go (a stream set, a playlist, a voice
  pool) is freed on the control side, never on the audio thread. The process
  call queues a background job for it when there is something to free, and
  the next control call of the class frees it too; the CLASS_collect calls
  free it at once, on the calling thread. A recorder's process call queues
  the background write of what it recorded in the same way. These jobs are
  one per processor and never use a task slot.

  Getters that read the control side take the engine's control lock: they may
  wait while a task of the same processor runs. Each says so. The counters
  marked "any thread" are atomic reads.

  Planar channels, as in yse_dsp_sampling.h: multichannel outputs are an
  array of `count` channel pointers, a NULL entry is not written and an entry
  past the class's channels is written as silence; a NULL input entry is
  silence.

  Events gathered over a call: a process call that spans several engine blocks
  reports the whole call (done is 1 when any block of the call stopped,
  looped counts every loop of the call, a playlist's started / done / looped
  clip is the last one any block reported).

  Not mirrored, with reason:
  - fileStreamPlayer::out() / position(), filePlaylist::out() / position(),
    fileRecorder::out() and sfzSampler::left() / right(): the process calls'
    output arrays.
  - filePlaylist::clipCount() / clipAt(): the audio thread's view of the list;
    yse_dsp_file_playlist_get_clips gives the host the same clips.
  - sfzSampler::instrument() with a samplerInstrument built in code: a C host
    builds an instrument as a YseSfzInstrument (yse_instrument.h) and hands it
    over with yse_dsp_sfz_sampler_set_instrument.
  - sfzSampler::load() with a budget: the same way, from yse_sfz_load_budget.
*/

#ifndef YSE_C_DSP_STREAMING_H_INCLUDED
#define YSE_C_DSP_STREAMING_H_INCLUDED

#include "yse_common.h"
#include "yse_dsp_processor.h"
#include "yse_enums.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifndef YSE_C_HANDLE_YseSfzInstrument
#define YSE_C_HANDLE_YseSfzInstrument
/** Forward declaration — see yse_instrument.h for ownership. */
typedef struct YseSfzInstrument YseSfzInstrument;
#endif

#ifndef YSE_C_HANDLE_YseDspFileStreamCues
#define YSE_C_HANDLE_YseDspFileStreamCues
/** Owned — release with yse_dsp_file_stream_cues_destroy. ONE SHARE of an
   engine cue table, not the table: a table lives while any handle or player
   holds it, and while one does, every acquire of its name gives the same
   table. A patcher that gave its names up does not count
   (yse_patcher_release_shared_names). */
typedef struct YseDspFileStreamCues YseDspFileStreamCues;
#endif

/* ─── file tasks ───────────────────────────────────────────────────────────── */

/** Task slots a streaming processor has: tasks in flight plus finished ones
   whose result was not taken yet. The patcher's file scheduler holds as many
   requests (fileScheduler::CAPACITY). */
#define YSE_DSP_FILE_TASK_CAPACITY 4

/** Where task `task` of processor `p` is. Never waits: any thread, no
   allocation, no lock. PENDING while it waits or runs. DONE or FAILED once
   it has finished: `*value` (when not NULL) receives its result (what the
   call says, else 0), and the slot is freed, so the next poll of that id
   says UNKNOWN. UNKNOWN for an id `p` never issued or already reported, a
   NULL handle and a processor of a class without tasks. */
YSE_C_API YseDspFileTaskState yse_dsp_file_task_poll(YseDspProcessor* p, unsigned int task,
                                                     int* value);
/** Tasks of `p` waiting or running. Any thread. */
YSE_C_API unsigned int yse_dsp_file_task_pending(YseDspProcessor* p);
/** Task calls refused because every slot was taken. Any thread. */
YSE_C_API unsigned long long yse_dsp_file_task_dropped(YseDspProcessor* p);
/** Tasks that finished FAILED, detached ones included. Any thread. */
YSE_C_API unsigned long long yse_dsp_file_task_failed(YseDspProcessor* p);

/* ─── fileStreamCues: a table of cues (~sflist) ──────────────────────────── */

/** The first cue number a table holds (cue 1 is a player's open file). */
#define YSE_DSP_STREAM_FIRST_CUE 2
/** The last. */
#define YSE_DSP_STREAM_LAST_CUE 32767

/** One cue of a table: a span of a file, by number. `end_ms` 0 or below is
   the end of the file; `start_frame` / `end_frame` are the span in the file's
   own frames. `reverse` 1: buffered from its end, for playing backward. The
   file is yse_dsp_file_stream_cues_get_cue_file. */
typedef struct YseDspStreamCue {
  int number;
  float start_ms;
  float end_ms;
  float speed;
  long long start_frame;
  long long end_frame;
  int reverse;
} YseDspStreamCue;

/** The table called `name`, made when nobody holds it; a new, unnamed table
   for NULL or "". A new handle: destroy it. NULL with yse_last_error() set if
   it could not allocate. */
YSE_C_API YseDspFileStreamCues* yse_dsp_file_stream_cues_acquire(const char* name);
/** The table called `name` while somebody holds it, as a new handle; else
   NULL. */
YSE_C_API YseDspFileStreamCues* yse_dsp_file_stream_cues_find(const char* name);
/** Another share of the same table. */
YSE_C_API YseDspFileStreamCues* yse_dsp_file_stream_cues_share(YseDspFileStreamCues* cues);
/** Drop this share. NULL is a no-op. */
YSE_C_API void yse_dsp_file_stream_cues_destroy(YseDspFileStreamCues* cues);
/** 1 when both handles are shares of one table. */
YSE_C_API int yse_dsp_file_stream_cues_same(YseDspFileStreamCues* a, YseDspFileStreamCues* b);
YSE_C_API size_t yse_dsp_file_stream_cues_get_name(YseDspFileStreamCues* cues, char* buf,
                                                   size_t cap);

/* The edits below lock the table and are control-thread calls. open and
   preload open the file's header: they block on the disk, on the calling
   thread. A player follows an edit at its next sync
   (yse_dsp_file_stream_player_sync; _get_stale tells). */

/** Make `file` the open file, the one preload uses when it names none.
   YSE_ERR_FILE_NOT_FOUND, and no change, when it cannot be opened. */
YSE_C_API YseStatus yse_dsp_file_stream_cues_open(YseDspFileStreamCues* cues, const char* file);
YSE_C_API size_t yse_dsp_file_stream_cues_get_file(YseDspFileStreamCues* cues, char* buf,
                                                   size_t cap);
/** Define cue `number` as `file` (NULL or "": the open file) from `start_ms`
   to `end_ms` at `speed`, replacing a cue of that number; with `normalized`
   the span is fractions of the file (0 to 1). YSE_ERR_INVALID_ARGUMENT, and
   no change, for a number outside FIRST_CUE .. LAST_CUE, a speed that is not
   a number above 0, a file that cannot be opened or a span that holds
   nothing; yse_last_error() says which. */
YSE_C_API YseStatus yse_dsp_file_stream_cues_preload(YseDspFileStreamCues* cues, int number,
                                                     const char* file, float start_ms, float end_ms,
                                                     float speed, int normalized, int reverse);
/** Remove cue `number`. 1, or 0 when there was none. */
YSE_C_API int yse_dsp_file_stream_cues_remove(YseDspFileStreamCues* cues, int number);
/** Remove every cue of `file` and forget it as the open file. The cues
   removed. */
YSE_C_API unsigned int yse_dsp_file_stream_cues_close(YseDspFileStreamCues* cues, const char* file);
/** Remove every cue. The cues removed. */
YSE_C_API unsigned int yse_dsp_file_stream_cues_clear(YseDspFileStreamCues* cues);
/** The cues by number, up to `capacity` of them; returns how many there are
   ((NULL, 0) asks). */
YSE_C_API unsigned int yse_dsp_file_stream_cues_get_cues(YseDspFileStreamCues* cues,
                                                         YseDspStreamCue* out,
                                                         unsigned int capacity);
/** The file of cue `number`; 0 and an empty string for no such cue. */
YSE_C_API size_t yse_dsp_file_stream_cues_get_cue_file(YseDspFileStreamCues* cues, int number,
                                                       char* buf, size_t cap);
YSE_C_API unsigned int yse_dsp_file_stream_cues_get_count(YseDspFileStreamCues* cues);
/** Counts the changes. Any thread. */
YSE_C_API unsigned long long yse_dsp_file_stream_cues_get_version(YseDspFileStreamCues* cues);

/* ─── fileStreamPlayer: sound files streamed from disk (~sfplay) ─────────── */

/** The most outputs. */
#define YSE_DSP_STREAM_MAX_CHANNELS 64
/** The most cues a list plays. */
#define YSE_DSP_STREAM_MAX_LIST 128

/** A stopped player with `outputs` outputs (1 .. YSE_DSP_STREAM_MAX_CHANNELS,
   held there) and a cue table of its own. */
YSE_C_API YseDspProcessor* yse_dsp_file_stream_player_create(unsigned int outputs);
/** The number of outputs. Allocates: only while no other thread processes
   the player. */
YSE_C_API YseStatus yse_dsp_file_stream_player_set_channels(YseDspProcessor* p,
                                                            unsigned int outputs);
YSE_C_API unsigned int yse_dsp_file_stream_player_get_channels(YseDspProcessor* p);

/* Tasks (see "File tasks"). Each fails when the engine call returns false. */

/** Open `file` as cue 1, replacing the open file. */
YSE_C_API YseStatus yse_dsp_file_stream_player_open(YseDspProcessor* p, const char* file,
                                                    unsigned int* task);
/** Close `file` (NULL or "": the open file only): cue 1 if it is the open
   file, and its cues in the cue table. Fails when nothing was closed. */
YSE_C_API YseStatus yse_dsp_file_stream_player_close(YseDspProcessor* p, const char* file,
                                                     unsigned int* task);
/** Define a cue in the cue table (yse_dsp_file_stream_cues_preload) and
   sync. `file` NULL or "" is the open file. */
YSE_C_API YseStatus yse_dsp_file_stream_player_preload(YseDspProcessor* p, int number,
                                                       const char* file, float start_ms,
                                                       float end_ms, float speed, int normalized,
                                                       int reverse, unsigned int* task);
/** Remove every cue from the cue table and sync; the open file stays. */
YSE_C_API YseStatus yse_dsp_file_stream_player_clear(YseDspProcessor* p, unsigned int* task);
/** Remove the `count` cues `numbers` names from the cue table and sync. */
YSE_C_API YseStatus yse_dsp_file_stream_player_clear_cues(YseDspProcessor* p, const int* numbers,
                                                          unsigned int count, unsigned int* task);
/** Play the cues of `cues` (NULL: a table of the player's own) and sync. The
   player takes its own share. */
YSE_C_API YseStatus yse_dsp_file_stream_player_set_cue_list(YseDspProcessor* p,
                                                            YseDspFileStreamCues* cues,
                                                            unsigned int* task);
/** Open streams for the cue table as it is now, keeping those of unchanged
   cues. Fails when a cue's file no longer opens. */
YSE_C_API YseStatus yse_dsp_file_stream_player_sync(YseDspProcessor* p, unsigned int* task);

/* Control side, on the calling thread. */

/** The open file. Takes the control lock. */
YSE_C_API size_t yse_dsp_file_stream_player_get_file(YseDspProcessor* p, char* buf, size_t cap);
/** The cue table, as a new share; NULL for a refused handle. Takes the
   control lock. */
YSE_C_API YseDspFileStreamCues* yse_dsp_file_stream_player_get_cue_list(YseDspProcessor* p);
/** Free the streams the audio side let go. Takes the control lock. */
YSE_C_API void yse_dsp_file_stream_player_collect(YseDspProcessor* p);
/** 1 while streams the audio side let go wait to be freed. Any thread. */
YSE_C_API int yse_dsp_file_stream_player_get_release_pending(YseDspProcessor* p);

/* Audio side. The transport calls take effect at the top of the next
   process call, after the streams the last task made are taken. */

/** Play cue `number` from its start: 0 stops, 1 is the open file. */
YSE_C_API void yse_dsp_file_stream_player_play(YseDspProcessor* p, int number);
/** Play `count` cues one after the other (at most YSE_DSP_STREAM_MAX_LIST;
   the rest is ignored). */
YSE_C_API void yse_dsp_file_stream_player_play_list(YseDspProcessor* p, const int* numbers,
                                                    unsigned int count);
/** Play the open file from `start_ms` to `end_ms` (0 or below: its end). */
YSE_C_API void yse_dsp_file_stream_player_seek(YseDspProcessor* p, float start_ms, float end_ms);
YSE_C_API void yse_dsp_file_stream_player_stop(YseDspProcessor* p);
YSE_C_API void yse_dsp_file_stream_player_pause(YseDspProcessor* p);
YSE_C_API void yse_dsp_file_stream_player_resume(YseDspProcessor* p);
/** Whether every cue loops. 0. */
YSE_C_API void yse_dsp_file_stream_player_set_loop(YseDspProcessor* p, int on);
YSE_C_API int yse_dsp_file_stream_player_get_loop(YseDspProcessor* p);
/** The one cue that loops; 0 none. */
YSE_C_API void yse_dsp_file_stream_player_set_loop_one(YseDspProcessor* p, int number);
YSE_C_API int yse_dsp_file_stream_player_get_loop_one(YseDspProcessor* p);
/** The speed, 1 normal, below 0 backward; not a number is 0. */
YSE_C_API void yse_dsp_file_stream_player_set_speed(YseDspProcessor* p, float speed);
YSE_C_API float yse_dsp_file_stream_player_get_speed(YseDspProcessor* p);
/** 1: outputs past the file's channels repeat them. 0. */
YSE_C_API void yse_dsp_file_stream_player_set_modout(YseDspProcessor* p, int on);
YSE_C_API int yse_dsp_file_stream_player_get_modout(YseDspProcessor* p);
/** The pitch shift as a ratio; not a finite number above 0 is ignored. 1. */
YSE_C_API void yse_dsp_file_stream_player_set_pitch_shift(YseDspProcessor* p, float ratio);
YSE_C_API float yse_dsp_file_stream_player_get_pitch_shift(YseDspProcessor* p);
/** The pitch shift in cents, on top; not finite is ignored. 0. */
YSE_C_API void yse_dsp_file_stream_player_set_pitch_shift_cents(YseDspProcessor* p, float cents);
YSE_C_API float yse_dsp_file_stream_player_get_pitch_shift_cents(YseDspProcessor* p);
/** 1: the speed changes only the tempo. 0. */
YSE_C_API void yse_dsp_file_stream_player_set_time_stretch(YseDspProcessor* p, int on);
YSE_C_API int yse_dsp_file_stream_player_get_time_stretch(YseDspProcessor* p);
/** The pitch shifters' algorithm; a value outside the enum is ignored. */
YSE_C_API void yse_dsp_file_stream_player_set_quality(YseDspProcessor* p,
                                                      YseDspPitchQuality quality);
YSE_C_API YseDspPitchQuality yse_dsp_file_stream_player_get_quality(YseDspProcessor* p);
/** `length` samples into planar `outs`; `position` (may be NULL) receives
   where the cue that plays is at each sample, in ms into its file (0 while
   stopped). */
YSE_C_API unsigned int yse_dsp_file_stream_player_process(YseDspProcessor* p, float* const* outs,
                                                          unsigned int count, float* position,
                                                          unsigned int length);
/** 1 when playback stopped in the last process call (an end, or stop). */
YSE_C_API int yse_dsp_file_stream_player_get_done(YseDspProcessor* p);
/** The loops the cue that plays made in the last process call. */
YSE_C_API unsigned int yse_dsp_file_stream_player_get_looped(YseDspProcessor* p);
YSE_C_API int yse_dsp_file_stream_player_get_playing(YseDspProcessor* p);
YSE_C_API int yse_dsp_file_stream_player_get_paused(YseDspProcessor* p);
/** The cue that plays, 0 none. */
YSE_C_API int yse_dsp_file_stream_player_get_cue(YseDspProcessor* p);
/** 1 when the player has a stream for cue `number` (1: an open file), as of
   the last process call. */
YSE_C_API int yse_dsp_file_stream_player_has_cue(YseDspProcessor* p, int number);
/** 1 when the cue table changed since the streams in use were opened: time
   to sync. */
YSE_C_API int yse_dsp_file_stream_player_get_stale(YseDspProcessor* p);

/* ─── filePlaylist: clips played from disk one at a time (~playlist) ─────── */

/** The most clips a list holds. */
#define YSE_DSP_PLAYLIST_MAX_CLIPS 1024
/** How often a progress report is due while a clip plays, in ms. */
#define YSE_DSP_PLAYLIST_PROGRESS_MS 50.f

/** One clip as yse_dsp_file_playlist_get_clips gives it: the file's length,
   the selection it plays in ms into the file (the whole file without one),
   whether a selection was set, and its own settings by YseDspPlaylistSetting
   (NaN: it follows the playlist). Its file and name are
   yse_dsp_file_playlist_get_clip_file / _name. */
typedef struct YseDspPlaylistClip {
  float length_ms;
  float start_ms;
  float end_ms;
  int selected;
  float settings[YSE_DSP_PLAYLIST_SETTINGS];
} YseDspPlaylistClip;

/** An empty list with `outputs` outputs (1 .. YSE_DSP_STREAM_MAX_CHANNELS). */
YSE_C_API YseDspProcessor* yse_dsp_file_playlist_create(unsigned int outputs);
/** The number of outputs. Allocates: only while no other thread processes
   the playlist. */
YSE_C_API YseStatus yse_dsp_file_playlist_set_channels(YseDspProcessor* p, unsigned int outputs);
YSE_C_API unsigned int yse_dsp_file_playlist_get_channels(YseDspProcessor* p);

/* Tasks. A clip number is its place in the list, from 1; 0 in selection,
   selection_ms, clear_selection and set_setting is every clip. Each fails
   when the engine call returns false (a number that is not a clip, a file
   that cannot be opened, an empty selection, a value out of range). */

/** Add `file` as a clip at place `at` (0 or past the end: the end), reported
   by `name` (NULL or "": the last part of the path). Its result value is the
   clip's number. Fails when the file cannot be opened or the list is full. */
YSE_C_API YseStatus yse_dsp_file_playlist_append(YseDspProcessor* p, const char* file, int at,
                                                 const char* name, unsigned int* task);
YSE_C_API YseStatus yse_dsp_file_playlist_remove(YseDspProcessor* p, int number,
                                                 unsigned int* task);
/** Take every clip out. Its result value is how many there were. */
YSE_C_API YseStatus yse_dsp_file_playlist_clear(YseDspProcessor* p, unsigned int* task);
/** Put clip `from` at place `to`. */
YSE_C_API YseStatus yse_dsp_file_playlist_move(YseDspProcessor* p, int from, int to,
                                               unsigned int* task);
/** Play from `start` to `end` as fractions of the file (0 to 1; an end of 0
   or below is the end). */
YSE_C_API YseStatus yse_dsp_file_playlist_selection(YseDspProcessor* p, int number, float start,
                                                    float end, unsigned int* task);
/** The same in ms into the file. */
YSE_C_API YseStatus yse_dsp_file_playlist_selection_ms(YseDspProcessor* p, int number,
                                                       float start_ms, float end_ms,
                                                       unsigned int* task);
/** Play the whole file again. */
YSE_C_API YseStatus yse_dsp_file_playlist_clear_selection(YseDspProcessor* p, int number,
                                                          unsigned int* task);
/** Give a clip a setting of its own; NaN follows the playlist again. LOOP
   and TIMESTRETCH take 0 or not 0, SPEED and PITCHSHIFTCENT a finite number,
   PITCHSHIFT a number above 0, QUALITY 0 to 3. */
YSE_C_API YseStatus yse_dsp_file_playlist_set_setting(YseDspProcessor* p, int number,
                                                      YseDspPlaylistSetting which, float value,
                                                      unsigned int* task);

/* Control side, on the calling thread. The list getters take a lock of
   their own that no file call holds, so they never wait on the disk. */

/** The clips in order, up to `capacity`; returns how many there are. */
YSE_C_API unsigned int yse_dsp_file_playlist_get_clips(YseDspProcessor* p, YseDspPlaylistClip* out,
                                                       unsigned int capacity);
/** The file of clip `number`; 0 and an empty string for no such clip. */
YSE_C_API size_t yse_dsp_file_playlist_get_clip_file(YseDspProcessor* p, int number, char* buf,
                                                     size_t cap);
/** The name clip `number` is reported by. */
YSE_C_API size_t yse_dsp_file_playlist_get_clip_name(YseDspProcessor* p, int number, char* buf,
                                                     size_t cap);
YSE_C_API unsigned int yse_dsp_file_playlist_get_count(YseDspProcessor* p);
/** Counts the changes to the list. Any thread. */
YSE_C_API unsigned long long yse_dsp_file_playlist_get_version(YseDspProcessor* p);
/** Free the lists and streams the audio side let go. Takes the control
   lock. */
YSE_C_API void yse_dsp_file_playlist_collect(YseDspProcessor* p);
/** 1 while something the audio side let go waits to be freed. Any thread. */
YSE_C_API int yse_dsp_file_playlist_get_release_pending(YseDspProcessor* p);

/* Audio side; the transport calls take effect at the next process call. */

/** Play clip `number` from the start of its selection: 0 stops. */
YSE_C_API void yse_dsp_file_playlist_play(YseDspProcessor* p, int number);
/** Play the clip after the one that plays or last played. */
YSE_C_API void yse_dsp_file_playlist_next(YseDspProcessor* p);
YSE_C_API void yse_dsp_file_playlist_stop(YseDspProcessor* p);
YSE_C_API void yse_dsp_file_playlist_pause(YseDspProcessor* p);
YSE_C_API void yse_dsp_file_playlist_resume(YseDspProcessor* p);
/** The playlist's settings, which a clip's own override. */
YSE_C_API void yse_dsp_file_playlist_set_loop(YseDspProcessor* p, int on);
YSE_C_API int yse_dsp_file_playlist_get_loop(YseDspProcessor* p);
/** Not a finite number is ignored. 1. */
YSE_C_API void yse_dsp_file_playlist_set_speed(YseDspProcessor* p, float speed);
YSE_C_API float yse_dsp_file_playlist_get_speed(YseDspProcessor* p);
YSE_C_API void yse_dsp_file_playlist_set_pitch_shift(YseDspProcessor* p, float ratio);
YSE_C_API float yse_dsp_file_playlist_get_pitch_shift(YseDspProcessor* p);
YSE_C_API void yse_dsp_file_playlist_set_pitch_shift_cents(YseDspProcessor* p, float cents);
YSE_C_API float yse_dsp_file_playlist_get_pitch_shift_cents(YseDspProcessor* p);
YSE_C_API void yse_dsp_file_playlist_set_time_stretch(YseDspProcessor* p, int on);
YSE_C_API int yse_dsp_file_playlist_get_time_stretch(YseDspProcessor* p);
YSE_C_API void yse_dsp_file_playlist_set_quality(YseDspProcessor* p, YseDspPitchQuality quality);
YSE_C_API YseDspPitchQuality yse_dsp_file_playlist_get_quality(YseDspProcessor* p);
/** 1: a progress report is due every YSE_DSP_PLAYLIST_PROGRESS_MS of play. */
YSE_C_API void yse_dsp_file_playlist_set_report_progress(YseDspProcessor* p, int on);
YSE_C_API int yse_dsp_file_playlist_get_report_progress(YseDspProcessor* p);
/** `length` samples into planar `outs`; `position` (may be NULL) receives
   the playhead: the clip number plus how far into its file it is (2.5 is
   halfway through clip 2's file), 0 while nothing plays. */
YSE_C_API unsigned int yse_dsp_file_playlist_process(YseDspProcessor* p, float* const* outs,
                                                     unsigned int count, float* position,
                                                     unsigned int length);
/** The clip that started in the last process call, 0 none. */
YSE_C_API int yse_dsp_file_playlist_get_started(YseDspProcessor* p);
/** The clip that stopped (its end, or stop; not when another took over). */
YSE_C_API int yse_dsp_file_playlist_get_done(YseDspProcessor* p);
/** The clip that went on from its start. */
YSE_C_API int yse_dsp_file_playlist_get_looped(YseDspProcessor* p);
/** 1 when a progress report fell due in the last process call. */
YSE_C_API int yse_dsp_file_playlist_get_progress_due(YseDspProcessor* p);
/** How far through its selection the clip that plays is, 0 to 1. */
YSE_C_API float yse_dsp_file_playlist_get_progress(YseDspProcessor* p);
/** The clip that plays, paused or not; 0 none. Any thread. */
YSE_C_API int yse_dsp_file_playlist_get_playing(YseDspProcessor* p);
/** Any thread. */
YSE_C_API int yse_dsp_file_playlist_get_paused(YseDspProcessor* p);
/** How far into its file the clip that plays is, 0 to below 1. Any thread. */
YSE_C_API float yse_dsp_file_playlist_get_where(YseDspProcessor* p);

/* ─── fileRecorder: signals recorded to a sound file (~sfrecord) ─────────── */

/** The most inputs, and file channels. */
#define YSE_DSP_FILE_RECORDER_MAX_CHANNELS 64
/** The ring's length when none is given, in frames. */
#define YSE_DSP_FILE_RECORDER_DEFAULT_RING 65536
/** The shortest ring: a shorter one is made this long. */
#define YSE_DSP_FILE_RECORDER_MIN_RING 4096

/** A recorder for `inputs` inputs (1 .. YSE_DSP_FILE_RECORDER_MAX_CHANNELS)
   with a ring of `ring_frames` frames (0: the default). The audio side
   copies each block into the ring; the background write moves it to the
   file. A ring that fills drops frames (_get_dropped) rather than wait. */
YSE_C_API YseDspProcessor* yse_dsp_file_recorder_create(unsigned int inputs,
                                                        unsigned int ring_frames);
/** Another input count and ring length (0: the default); closes an open
   file, keeping what it holds. Allocates and blocks on the disk: only while
   no other thread processes the recorder. */
YSE_C_API YseStatus yse_dsp_file_recorder_resize(YseDspProcessor* p, unsigned int inputs,
                                                 unsigned int ring_frames);
YSE_C_API unsigned int yse_dsp_file_recorder_get_inputs(YseDspProcessor* p);
YSE_C_API unsigned int yse_dsp_file_recorder_get_ring_frames(YseDspProcessor* p);

/* Settings for the next file, any thread. Enum values outside the enum are
   ignored. */

/** How the next open stores samples. INT16. */
YSE_C_API void yse_dsp_file_recorder_set_sample_type(YseDspProcessor* p,
                                                     YseDspRecorderSampleType type);
YSE_C_API YseDspRecorderSampleType yse_dsp_file_recorder_get_sample_type(YseDspProcessor* p);
/** 1: a raw file has the byte order opposite to this machine's. */
YSE_C_API void yse_dsp_file_recorder_set_byte_swap(YseDspProcessor* p, int on);
YSE_C_API int yse_dsp_file_recorder_get_byte_swap(YseDspProcessor* p);
/** The next file's channels (held at the most); 0 is the input count. */
YSE_C_API void yse_dsp_file_recorder_set_file_channels(YseDspProcessor* p, unsigned int channels);
YSE_C_API unsigned int yse_dsp_file_recorder_get_file_channels(YseDspProcessor* p);
/** The dither of integer samples, from the next write. */
YSE_C_API void yse_dsp_file_recorder_set_dither(YseDspProcessor* p, YseDspRecorderDither mode);
YSE_C_API YseDspRecorderDither yse_dsp_file_recorder_get_dither(YseDspProcessor* p);
YSE_C_API void yse_dsp_file_recorder_set_quantization(YseDspProcessor* p,
                                                      YseDspRecorderQuantize rule);
YSE_C_API YseDspRecorderQuantize yse_dsp_file_recorder_get_quantization(YseDspProcessor* p);
/** 1: a loop recording is put in order, oldest frame first, when its file
   is finished. */
YSE_C_API void yse_dsp_file_recorder_set_sort_loop(YseDspProcessor* p, int on);
YSE_C_API int yse_dsp_file_recorder_get_sort_loop(YseDspProcessor* p);

/* Tasks. */

/** Create `path` to record into, of `type` (AUTO: by the extension),
   closing an open file first. Fails when it cannot be created (no such
   folder, a type that does not take the sample type, the host's read-only
   virtual file system installed). */
YSE_C_API YseStatus yse_dsp_file_recorder_open(YseDspProcessor* p, const char* path,
                                               YseDspRecorderFileType type, unsigned int* task);
/** Write what was recorded and close the open file, cutting a recording
   that still runs. Fails when no file was open. */
YSE_C_API YseStatus yse_dsp_file_recorder_close(YseDspProcessor* p, unsigned int* task);

/* Control side, on the calling thread. */

/** Move what the ring holds into the file now, and finish it after a stop;
   returns the frames written. Blocks on the disk and takes the control lock.
   The background write does the same after each process call that recorded,
   so a host calls this only to flush at a moment of its choosing. */
YSE_C_API unsigned int yse_dsp_file_recorder_write(YseDspProcessor* p);
/** The open file. Takes the control lock. */
YSE_C_API size_t yse_dsp_file_recorder_get_file(YseDspProcessor* p, char* buf, size_t cap);
/** Frames the file holds, of the file open or the last one closed. Takes the
   control lock. */
YSE_C_API long long yse_dsp_file_recorder_get_frames_written(YseDspProcessor* p);
/** 1 while a file is open (an open made it, no stop or close has finished it
   yet). Any thread. */
YSE_C_API int yse_dsp_file_recorder_get_open(YseDspProcessor* p);
/** 1 while there is something to write. Any thread. */
YSE_C_API int yse_dsp_file_recorder_get_pending(YseDspProcessor* p);
/** Files that could not be written to the end. Any thread. */
YSE_C_API unsigned long long yse_dsp_file_recorder_get_failures(YseDspProcessor* p);
/** Frames of the current or last recording dropped because the ring was
   full. Any thread. */
YSE_C_API unsigned long long yse_dsp_file_recorder_get_dropped(YseDspProcessor* p);

/* Audio side; a start or stop takes effect at the next process call. */

/** 1 records into the open file until stopped; 0 stops (closing the open
   file when nothing records). Each open records once. */
YSE_C_API void yse_dsp_file_recorder_record(YseDspProcessor* p, int on);
/** Record for `ms`, then stop; 0 or less: until stopped. */
YSE_C_API void yse_dsp_file_recorder_record_for(YseDspProcessor* p, float ms);
/** Record until stopped, keeping the last `ms` (not FLAC or OGG). */
YSE_C_API void yse_dsp_file_recorder_loop(YseDspProcessor* p, float ms);
/** The fade-in at a recording's start, in ms; below 0 is 0. */
YSE_C_API void yse_dsp_file_recorder_set_begin_ramp(YseDspProcessor* p, float ms);
YSE_C_API float yse_dsp_file_recorder_get_begin_ramp(YseDspProcessor* p);
/** The fade-out at a recording's end, in ms; a stop records on that long. */
YSE_C_API void yse_dsp_file_recorder_set_end_ramp(YseDspProcessor* p, float ms);
YSE_C_API float yse_dsp_file_recorder_get_end_ramp(YseDspProcessor* p);
/** Record `length` samples of planar `ins` (input k into file channel k;
   inputs past the recorder's are not recorded, the recorder's past `count`
   record silence). `time` (may be NULL) receives how long the recording has
   run at each sample, in ms. Queues the background write when there is
   something to write. */
YSE_C_API unsigned int yse_dsp_file_recorder_process(YseDspProcessor* p, const float* const* ins,
                                                     unsigned int count, float* time,
                                                     unsigned int length);
/** 1 while a recording runs, its fade-out included. */
YSE_C_API int yse_dsp_file_recorder_get_recording(YseDspProcessor* p);

/* ─── sfzSampler: a polyphonic SFZ instrument (~sfizz) ───────────────────── */

/** The voices a new sampler holds. */
#define YSE_DSP_SFZ_DEFAULT_VOICES 64
/** The most voices. */
#define YSE_DSP_SFZ_MAX_VOICES 1024
/** The most degrees a scale has, its period included. */
#define YSE_DSP_SFZ_MAX_DEGREES 128

/** A sampler with `voices` voices (1 .. YSE_DSP_SFZ_MAX_VOICES) and no
   instrument: silent. */
YSE_C_API YseDspProcessor* yse_dsp_sfz_sampler_create(unsigned int voices);

/* Tasks. The new instrument or voice pool plays from the next process call;
   notes sounding from the one it replaces stop. */

/** Read the .sfz file `path` and its samples (sample paths are relative to the
   file), with a memory budget of 256 MB: a larger instrument is streamed from
   the disk while it plays. For another budget, give an instrument from
   yse_sfz_load_budget to yse_dsp_sfz_sampler_set_instrument. Fails, keeping
   the instrument that plays, when the file cannot be read or has no playable
   region. */
YSE_C_API YseStatus yse_dsp_sfz_sampler_load(YseDspProcessor* p, const char* path,
                                             unsigned int* task);
/** Read the last file load read again. Fails without one. */
YSE_C_API YseStatus yse_dsp_sfz_sampler_reload(YseDspProcessor* p, unsigned int* task);
/** Hold `count` voices (held to 1 .. YSE_DSP_SFZ_MAX_VOICES). Its result
   value is 1 when that changed the count, 0 when it was already that. */
YSE_C_API YseStatus yse_dsp_sfz_sampler_set_voices(YseDspProcessor* p, unsigned int count,
                                                   unsigned int* task);
/** Play `instrument`, whatever made it (yse_sfz_load, yse_sfz_load_config):
   the sampler takes its own share, so the handle may be destroyed at once.
   `name` (may be NULL) is what _get_file says. YSE_ERR_INVALID_ARGUMENT for
   a NULL or destroyed instrument handle; the task fails for an instrument
   that is not valid. */
YSE_C_API YseStatus yse_dsp_sfz_sampler_set_instrument(YseDspProcessor* p,
                                                       YseSfzInstrument* instrument,
                                                       const char* name, unsigned int* task);

/* Control side, on the calling thread. */

/** The file of the instrument handed over last. Takes the control lock. */
YSE_C_API size_t yse_dsp_sfz_sampler_get_file(YseDspProcessor* p, char* buf, size_t cap);
/** The voices the sampler holds. Any thread. */
YSE_C_API unsigned int yse_dsp_sfz_sampler_get_voices(YseDspProcessor* p);
/** 1 once an instrument was handed over. Any thread. */
YSE_C_API int yse_dsp_sfz_sampler_get_loaded(YseDspProcessor* p);
/** The regions of the instrument handed over last. Any thread. */
YSE_C_API unsigned int yse_dsp_sfz_sampler_get_regions(YseDspProcessor* p);
/** Counts the pools handed over. Any thread. */
YSE_C_API unsigned long long yse_dsp_sfz_sampler_get_version(YseDspProcessor* p);
/** Free the pool the audio side let go. Takes the control lock. */
YSE_C_API void yse_dsp_sfz_sampler_collect(YseDspProcessor* p);
/** 1 while a pool waits to be freed. Any thread. */
YSE_C_API int yse_dsp_sfz_sampler_get_collect_pending(YseDspProcessor* p);

/** 1 when the host does not render in real time: a note then waits for samples
   that come from the disk, instead of falling silent when they are late. 0 by
   default. Any thread; from the next process call on. */
YSE_C_API void yse_dsp_sfz_sampler_set_offline(YseDspProcessor* p, int on);
YSE_C_API int yse_dsp_sfz_sampler_get_offline(YseDspProcessor* p);

/* Audio side. */

/** Start key `note` (0 .. 127) at `velocity` (0 to 1; 0 is a note off). */
YSE_C_API void yse_dsp_sfz_sampler_note_on(YseDspProcessor* p, int note, float velocity);
/** Release key `note` (held while the pedal is down). */
YSE_C_API void yse_dsp_sfz_sampler_note_off(YseDspProcessor* p, int note);
/** The sustain pedal: 1 down, 0 up (releasing the notes it held). */
YSE_C_API void yse_dsp_sfz_sampler_set_sustain(YseDspProcessor* p, int down);
YSE_C_API int yse_dsp_sfz_sampler_get_sustain(YseDspProcessor* p);
/** MIDI controller `number` (0 .. 127) at `value` (held to 0 .. 1). 64 is the
   sustain pedal, down from 0.5 up. */
YSE_C_API void yse_dsp_sfz_sampler_set_controller(YseDspProcessor* p, int number, float value);
YSE_C_API float yse_dsp_sfz_sampler_get_controller(YseDspProcessor* p, int number);
/** The pitch wheel, -1 to 1 (held there): two semitones either way, unless the
   instrument sets bend_up / bend_down. */
YSE_C_API void yse_dsp_sfz_sampler_set_pitch_bend(YseDspProcessor* p, float position);
YSE_C_API float yse_dsp_sfz_sampler_get_pitch_bend(YseDspProcessor* p);
/** Release every note, the pedal's too. */
YSE_C_API void yse_dsp_sfz_sampler_all_notes_off(YseDspProcessor* p);
/** Silence every voice at once. */
YSE_C_API void yse_dsp_sfz_sampler_all_sound_off(YseDspProcessor* p);
/** One raw MIDI channel message (any channel): note on / off, controllers (64
   sustain, 120 all sound off, 121 reset, 123 all notes off), the pitch wheel. */
YSE_C_API void yse_dsp_sfz_sampler_midi(YseDspProcessor* p, int status, int data1, int data2);
/** The output volume in dB, smoothed. 0. */
YSE_C_API void yse_dsp_sfz_sampler_set_volume(YseDspProcessor* p, float decibels);
YSE_C_API float yse_dsp_sfz_sampler_get_volume(YseDspProcessor* p);
/** The frequency of key `reference`, in Hz; 0 or less, or not finite, is
   ignored. 440. */
YSE_C_API void yse_dsp_sfz_sampler_set_base(YseDspProcessor* p, float hz);
YSE_C_API float yse_dsp_sfz_sampler_get_base(YseDspProcessor* p);
/** The key that sounds at the base frequency, 0 .. 127. 69. */
YSE_C_API void yse_dsp_sfz_sampler_set_reference(YseDspProcessor* p, int note);
YSE_C_API int yse_dsp_sfz_sampler_get_reference(YseDspProcessor* p);
/** The key a scale starts on, 0 .. 127. 60. */
YSE_C_API void yse_dsp_sfz_sampler_set_middle(YseDspProcessor* p, int note);
YSE_C_API int yse_dsp_sfz_sampler_get_middle(YseDspProcessor* p);
/** The scale: `count` degrees above the middle key in cents, the last the
   period (at most YSE_DSP_SFZ_MAX_DEGREES); 0 degrees is equal temperament.
   Returns 1, or 0 (no change) for a refused handle or a NULL array with a
   count. */
YSE_C_API int yse_dsp_sfz_sampler_set_scale(YseDspProcessor* p, const float* cents,
                                            unsigned int count);
/** The degrees of the scale; 0 for equal temperament. */
YSE_C_API unsigned int yse_dsp_sfz_sampler_get_scale_size(YseDspProcessor* p);
/** The frequency key `note` sounds at under the tuning, in Hz. */
YSE_C_API float yse_dsp_sfz_sampler_pitch(YseDspProcessor* p, int note);
/** Render `length` samples into `left` and `right` (both required). */
YSE_C_API unsigned int yse_dsp_sfz_sampler_process(YseDspProcessor* p, float* left, float* right,
                                                   unsigned int length);
/** The voices sounding after the last process call. */
YSE_C_API unsigned int yse_dsp_sfz_sampler_get_active(YseDspProcessor* p);

/** One pitch of a Scala scale, in cents: a number with a decimal point is
   cents, an integer or `a/b` a ratio. Returns 1 with `*cents` set, or 0. */
YSE_C_API int yse_dsp_sfz_scala_pitch(const char* text, size_t length, float* cents);
/** The degrees of the text of a Scala .scl file, in cents, up to `capacity`
   of them into `cents`; returns how many the scale has, at most
   YSE_DSP_SFZ_MAX_DEGREES ((NULL, 0) asks), 0 when the text is no scale. */
YSE_C_API unsigned int yse_dsp_sfz_scala_degrees(const char* text, float* cents,
                                                 unsigned int capacity);

#ifdef __cplusplus
}
#endif

#endif
