/**
  @file
  yse_sound.h — playable audio source.
  C ABI mirror of YseEngine/sound/soundInterface.hpp (YSE::sound).
  A sound loads from a file, a YseDspBuffer, a YseDspMultiBuffer, or a
  YsePatcher. The
  dspSourceObject overload (a user-written DSP source) is not wrapped: its
  callback runs on the audio thread and needs a design of its own.

  Convention: every void-returning function in this header is a null-safe
  no-op when called with a NULL handle. Status queries return 0 / false
  on NULL. Loads that can fail return YseStatus and populate
  yse_last_error() on failure.

  The same rule covers a valid handle that has not been loaded yet, or whose
  yse_sound_load_* call failed: setters and transport calls are no-ops and
  queries return 0 / false until a load succeeds (issue #579). Check
  yse_sound_is_valid() to tell the two apart.
*/

#ifndef YSE_C_SOUND_H_INCLUDED
#define YSE_C_SOUND_H_INCLUDED

#include "yse_common.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifndef YSE_C_HANDLE_YseSound
#define YSE_C_HANDLE_YseSound
/** Owned — release with yse_sound_destroy. */
typedef struct YseSound YseSound;
#endif
#ifndef YSE_C_HANDLE_YseChannel
#define YSE_C_HANDLE_YseChannel
/** Forward declarations — see yse_channel.h / yse_dsp.h / yse_dsp_modules.h /
   yse_patcher.h for ownership semantics. */
typedef struct YseChannel YseChannel;
#endif
#ifndef YSE_C_HANDLE_YseDspBuffer
#define YSE_C_HANDLE_YseDspBuffer
typedef struct YseDspBuffer YseDspBuffer;
#endif
#ifndef YSE_C_HANDLE_YseDspMultiBuffer
#define YSE_C_HANDLE_YseDspMultiBuffer
typedef struct YseDspMultiBuffer YseDspMultiBuffer;
#endif
#ifndef YSE_C_HANDLE_YseDspObject
#define YSE_C_HANDLE_YseDspObject
typedef struct YseDspObject YseDspObject;
#endif
#ifndef YSE_C_HANDLE_YsePatcher
#define YSE_C_HANDLE_YsePatcher
typedef struct YsePatcher YsePatcher;
#endif

YSE_C_API YseSound* yse_sound_create(void);
YSE_C_API void yse_sound_destroy(YseSound* s);

/** Initialize a sound from a file on disk. Must be called once after
   yse_sound_create() and before any other method.

   The `loop` and `volume` arguments of the load functions below seed the
   sound's state: after a successful load, yse_sound_get_looping() and
   yse_sound_get_volume() report them back until a setter overrides them
   (issue #583). A failed load leaves the sound at its defaults.

   `ch` is the channel of the sound, or NULL for the main mix. For a channel that
   is not valid (yse_channel_is_valid() is 0) the load functions return
   YSE_ERR_INVALID_ARGUMENT, and so does NULL outside a session (issue #1652).

   A sound can be loaded again when yse_sound_is_valid() is 0: in a new session,
   or when its source was refused. It then starts afresh: position 0, speed 1,
   size 1 and every other setting at its default, so set them again
   (issue #1644). */
YSE_C_API YseStatus yse_sound_load_file(YseSound* s, const char* filename, YseChannel* ch, int loop,
                                        float volume, int streaming);

/** Initialize a sound from an in-memory DSP buffer. The buffer must outlive
   the sound — the engine reads it in place for as long as the sound is live.
   Destroying the sound is enough: once yse_sound_destroy() returns, the engine
   no longer reads the buffer, so yse_dsp_buffer_destroy() may follow at once
   (issue #1337). A sound destroyed while it plays fades out over the next
   block without reading the buffer again. Same lifetime contract as the C++
   overload. */
YSE_C_API YseStatus yse_sound_load_buffer(YseSound* s, YseDspBuffer* buf, YseChannel* ch, int loop,
                                          float volume);

/** Initialize a sound from an in-memory multichannel buffer (the
   sound::create(MULTICHANNELBUFFER&) overload, issue #909): channel i of `mb`
   feeds the sound's channel i, so a two-channel buffer plays as a stereo
   source. Build `mb` with yse_dsp_multi_buffer_create() (see yse_dsp.h). The
   engine reads `mb` for as long as the sound plays, so it must outlive the
   sound — the same lifetime contract as yse_sound_load_buffer(): once
   yse_sound_destroy() returns, `mb` may be destroyed. */
YSE_C_API YseStatus yse_sound_load_multi_buffer(YseSound* s, YseDspMultiBuffer* mb, YseChannel* ch,
                                                int loop, float volume);

/** Initialize a sound from a patcher graph. The patcher must outlive the
   sound. */
YSE_C_API YseStatus yse_sound_load_patcher(YseSound* s, YsePatcher* patch, YseChannel* ch,
                                           float volume);

YSE_C_API int yse_sound_is_valid(YseSound* s);
YSE_C_API int yse_sound_is_ready(YseSound* s);
YSE_C_API int yse_sound_is_streaming(YseSound* s);

/** Assign a bus-addressable name to the sound (mirrors YSE::sound::name, issue
   #905). Once named "foo", the sound subscribes to the global named bus
   addresses sound.foo.volume and sound.foo.speed (float, also accept int) and
   sound.foo.position (list of 3 floats), so a host can drive it with
   yse_bus_publish_*. Values that arrive before a load succeeds are dropped.
   NULL or "" clears the name and removes the subscriptions; renaming
   re-subscribes under the new name. Names are unique per sound: a duplicate
   is rejected and logged engine-side (first registration wins — no error
   return, matching yse_synth_set_name). Only effective while the engine is
   between init and close, and a name holds for one session: set it again after
   the next init. */
YSE_C_API void yse_sound_set_name(YseSound* s, const char* name);

/** Transport. Every stop rewinds: once the sound is stopped its time is 0, and
    the next play starts at the beginning, or at a time set after the stop. */
YSE_C_API void yse_sound_play(YseSound* s);
YSE_C_API void yse_sound_pause(YseSound* s);
YSE_C_API void yse_sound_stop(YseSound* s);
YSE_C_API void yse_sound_toggle(YseSound* s);
YSE_C_API void yse_sound_restart(YseSound* s);
YSE_C_API int yse_sound_is_playing(YseSound* s);
YSE_C_API int yse_sound_is_paused(YseSound* s);
YSE_C_API int yse_sound_is_stopped(YseSound* s);

/** 3D + mixing. */
YSE_C_API void yse_sound_set_pos(YseSound* s, const yse_pos_t* p);
YSE_C_API yse_pos_t yse_sound_get_pos(YseSound* s);
YSE_C_API void yse_sound_set_volume(YseSound* s, float v, unsigned int fade_ms);
YSE_C_API float yse_sound_get_volume(YseSound* s);
/** Playback speed; negative plays backward. An infinity or a NaN is ignored. */
YSE_C_API void yse_sound_set_speed(YseSound* s, float v);
YSE_C_API float yse_sound_get_speed(YseSound* s);
YSE_C_API void yse_sound_set_size(YseSound* s, float v);
YSE_C_API float yse_sound_get_size(YseSound* s);
YSE_C_API void yse_sound_set_spread(YseSound* s, float v);
YSE_C_API float yse_sound_get_spread(YseSound* s);
YSE_C_API void yse_sound_set_looping(YseSound* s, int v);
YSE_C_API int yse_sound_get_looping(YseSound* s);
YSE_C_API void yse_sound_set_relative(YseSound* s, int v);
YSE_C_API int yse_sound_get_relative(YseSound* s);
YSE_C_API void yse_sound_set_doppler(YseSound* s, int v);
YSE_C_API int yse_sound_get_doppler(YseSound* s);
YSE_C_API void yse_sound_set_pan2d(YseSound* s, int v);
YSE_C_API int yse_sound_get_pan2d(YseSound* s);
YSE_C_API void yse_sound_set_occlusion(YseSound* s, int v);
YSE_C_API int yse_sound_get_occlusion(YseSound* s);

/** Fade out over time_ms milliseconds, then stop. With 0 the sound stops at once,
    faded out over a few milliseconds so that no click is heard. This sets the
    volume to 0, and yse_sound_get_volume() reports 0 from this call on.
    yse_sound_play() does not bring the old volume back: set a volume first, or
    the sound plays silently. Setting a volume other than 0 before the fade has
    ended cancels both the fade and the stop. */
YSE_C_API void yse_sound_fade_and_stop(YseSound* s, unsigned int time_ms);

/** Playhead, in samples. On a stopped or paused sound a new one takes effect at
    the next play, and the getter reports the old one until then. Setting it does
    nothing on a sound without a file or buffer (a synth or a patcher): its time
    and length stay 0. A NaN is ignored. */
YSE_C_API void yse_sound_set_time(YseSound* s, float samples);
YSE_C_API float yse_sound_get_time(YseSound* s);
YSE_C_API unsigned int yse_sound_length(YseSound* s);

/** Move the sound to another channel. No-op when `target` is not valid
    (yse_channel_is_valid() is 0). `target` may be destroyed right after this: the
    sound then goes on to the parent of that channel (issue #1652). A sound that plays
    is not interrupted: when `target` was just created, the sound stays where it is
    until that channel is ready (issue #1661). */
YSE_C_API void yse_sound_move_to(YseSound* s, YseChannel* target);

/** DSP effect chain. The dspObject pointer is borrowed; the engine runs it
   on the audio thread, so it must outlive its attachment. Pass NULL to clear.
   Once this or yse_sound_destroy() returns, the engine no longer runs or
   touches the chain that was here before, so yse_dsp_object_destroy() may
   follow at once. They wait for a block that is inside it (issues #1340,
   #1636). To clear or replace a chain takes effect at once; one on a sound
   that has none starts with the next yse_system_update(). A chain that is
   still on another sound or channel moves here. */
YSE_C_API void yse_sound_set_dsp(YseSound* s, YseDspObject* dsp);
YSE_C_API YseDspObject* yse_sound_get_dsp(YseSound* s);

#ifdef __cplusplus
}
#endif

#endif
