/**
  @file
  yse_clip.h — clip transport (issue #250).
  C ABI mirror of YseEngine/clip/clip.hpp.

  A clip transport loops a flat, beat-timed note-event list against a domain
  clock (see yse_system_create_clock in yse_system.h), dispatched from the audio
  thread — so the FFI/UI side never dispatches a note. The event list is
  replaceable while playing; the swap is lock-free with respect to the audio
  thread and sounding notes still receive their note-off across the swap.

  Output targets one or more YseSynth instances (RT-safe internal event queues)
  and — on builds with MIDI device support — one or more external MIDI output
  ports (issue #350): the audio thread stamps fired messages with an absolute
  send time and a dedicated sender thread performs the RtMidi sends, so the
  audio callback never touches the device. Channels are 1..16; pitches are
  0..127; velocity and pitch bend are normalized (see YseClipEvent).
*/

#ifndef YSE_C_CLIP_H_INCLUDED
#define YSE_C_CLIP_H_INCLUDED

#include "yse_common.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifndef YSE_C_HANDLE_YseClip
#define YSE_C_HANDLE_YseClip
/** Owned — release with yse_clip_destroy. */
typedef struct YseClip YseClip;
#endif
#ifndef YSE_C_HANDLE_YseSynth
#define YSE_C_HANDLE_YseSynth
/** Opaque synth handle (defined in yse_synth.h). */
typedef struct YseSynth YseSynth;
#endif
#ifndef YSE_C_HANDLE_YseMidiOut
#define YSE_C_HANDLE_YseMidiOut
/** Opaque MIDI-out handle (defined in yse_midi.h). */
typedef struct YseMidiOut YseMidiOut;
#endif

/** One timed note event, positioned in beats on the bound domain clock.
   Layout-compatible with YSE::clipEvent. */
typedef struct YseClipEvent {
  double start_beat; /**< beat within the loop at which the note starts (>= 0) */
  double duration_beats; /**< note length in beats */
  int channel; /**< MIDI channel, 1..16 */
  int pitch; /**< MIDI note number, 0..127 */
  float velocity; /**< normalized to [0, 1] */
  float pitch_bend; /**< optional per-note bend, [-1, 1]; 0 = none */
} YseClipEvent;

YSE_C_API YseClip* yse_clip_create(void);
/** Destroy the clip and stop its playback. Waits for the audio thread to finish
   the block it is playing from this clip, if any: once this returns, the clip no
   longer uses any connected synth, so they may be destroyed (issue #1439). This
   is a control-thread call; do not call it from the audio thread. */
YSE_C_API void yse_clip_destroy(YseClip* c);

/** Bind the clip to a live domain clock by name. YSE_OK on success;
   YSE_ERR_INVALID_HANDLE on a NULL clip, YSE_ERR_INVALID_ARGUMENT on a NULL
   name or when no live clock owns the name — which also unbinds the clip
   from any clock it was bound to. Every failure leaves its reason in
   yse_last_error(). Binding shares the clock's lifetime, so
   yse_system_destroy_clock() on a bound clock is safe in any order: the
   clock stops advancing and the clip simply stops firing. */
YSE_C_API YseStatus yse_clip_bind(YseClip* c, const char* clock_name);

/** Replace the event list (copied). Takes effect at the next audio block
   boundary. `events` may be NULL only when `count` is 0 (clears the list). */
YSE_C_API void yse_clip_set_events(YseClip* c, const YseClipEvent* events, size_t count);

/** Loop length in beats. Values <= 0 disable looping (events fire once). */
YSE_C_API void yse_clip_set_loop_length(YseClip* c, double beats);

/** Route this clip's playback into a synth (may be called for several synths).
   The synth must outlive the connection. */
YSE_C_API void yse_clip_connect_synth(YseClip* c, YseSynth* synth);
/** Stop routing this clip's playback into `synth`. Waits for the audio thread to
   finish the block it is playing from this clip, if any: once this returns, the
   clip no longer uses the synth, so it may be destroyed (issue #1439). The
   notes the clip was sounding in it are released on the next block, as
   yse_clip_stop would (issue #1443). This is a control-thread call; do not
   call it from the audio thread. */
YSE_C_API void yse_clip_disconnect_synth(YseClip* c, YseSynth* synth);

/** Route this clip's playback to an external MIDI output port (issue #350).
   `m` must already have opened a port (yse_midi_out_open); connecting an
   unopened handle is ignored. The underlying device port is engine-owned and
   stays open, so `m` itself may be destroyed after connecting. May be called
   for several ports. The audio thread stamps fired messages with an absolute
   send time and hands them to a dedicated sender thread over a bounded
   lock-free queue — timing stays block-accurate, and the audio callback never
   performs the send. On builds without MIDI device support these set
   last_error and no-op. */
YSE_C_API void yse_clip_connect_midi_out(YseClip* c, YseMidiOut* m);
/** Stop routing this clip's playback to `m`'s port. The notes the clip was
   sounding on it get their note-offs on the next block (issue #1443), and the
   clip holds the port open until they are queued. */
YSE_C_API void yse_clip_disconnect_midi_out(YseClip* c, YseMidiOut* m);

/** Start now, in step with the clock: event times count from the clock's
   beat 0. Replaces a pending yse_clip_play_at. */
YSE_C_API void yse_clip_play(YseClip* c);
/** Stop now and release every sounding note. Also drops a pending
   yse_clip_play_at or yse_clip_stop_at. */
YSE_C_API void yse_clip_stop(YseClip* c);

/** Start when the bound clock reaches `beat`, with the clip's beat 0 at `beat`
   (issue #1428). Event times and loop passes count from there, and an event at
   start_beat 0 plays. A beat already passed starts at once, in phase with that
   origin, without the events it missed. A clip that is playing plays on until
   `beat`, releases its notes and starts over. A new call replaces the pending
   beat; a beat that is not finite is ignored. */
YSE_C_API void yse_clip_play_at(YseClip* c, double beat);
/** Drop a pending yse_clip_play_at. No effect once the start happened. */
YSE_C_API void yse_clip_cancel_play_at(YseClip* c);

/** Stop when the bound clock reaches `beat` (issue #1428): no note starts at or
   after `beat`, and notes still sounding are released there. A beat already
   passed stops at once. A pending yse_clip_play_at on the same or a later beat
   stays. With one clip stopping and another starting on the same beat, the
   note-offs of the first reach a shared synth or MIDI port before the note-ons
   of the second. A new call replaces the pending beat; a beat that is not
   finite is ignored. */
YSE_C_API void yse_clip_stop_at(YseClip* c, double beat);
/** Drop a pending yse_clip_stop_at. No effect once the stop happened. */
YSE_C_API void yse_clip_cancel_stop_at(YseClip* c);

/** 1 while the clip plays. A scheduled start or stop counts from the moment it
   happens, not from the call that scheduled it. */
YSE_C_API int yse_clip_is_playing(YseClip* c);

#ifdef __cplusplus
}
#endif

#endif
