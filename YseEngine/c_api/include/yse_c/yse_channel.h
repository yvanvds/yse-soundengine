/**
  @file
  yse_channel.h — mixer-tree channels.
  C ABI mirror of YseEngine/channel/channelInterface.hpp (YSE::channel + pre-built
  free-function accessors ChannelMaster, ChannelFX, ChannelMusic, ChannelAmbient,
  ChannelVoice, ChannelGui).

  Convention: every void-returning function in this header is a null-safe
  no-op when called with a NULL handle. Status queries (is_valid, get_*)
  return 0 / false / NULL on NULL.

  Outside a session — before yse_system_init / _init_offline, after
  yse_system_close, or on a channel that outlived its session — a channel
  handle is not valid (yse_channel_is_valid returns 0) and the setters
  (set_volume, move_to, set_virtual, attach_reverb, set_dsp, the send calls)
  are no-ops that leave the getters unchanged. move_to is also a no-op when the
  new parent is not valid, and refuses some that are: see there. Calling
  yse_channel_master() and the other pre-built accessors is safe at any time.
*/

#ifndef YSE_C_CHANNEL_H_INCLUDED
#define YSE_C_CHANNEL_H_INCLUDED

#include "yse_common.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifndef YSE_C_HANDLE_YseChannel
#define YSE_C_HANDLE_YseChannel
/** Owned via yse_channel_create / _create_with_sends / _create_return —
   release with yse_channel_destroy. Borrowed via the yse_channel_master /
   _fx / _music / _ambient / _voice / _gui pre-built accessors — never
   destroy those. */
typedef struct YseChannel YseChannel;
#endif

#ifndef YSE_C_HANDLE_YseDspObject
#define YSE_C_HANDLE_YseDspObject
/** Forward declaration — see yse_dsp_modules.h for ownership (a channel
   insert effect is owned by the caller, never by the channel). */
typedef struct YseDspObject YseDspObject;
#endif

/** Pre-built channels — borrowed pointers, never destroy. */
YSE_C_API YseChannel* yse_channel_master(void);
YSE_C_API YseChannel* yse_channel_fx(void);
YSE_C_API YseChannel* yse_channel_music(void);
YSE_C_API YseChannel* yse_channel_ambient(void);
YSE_C_API YseChannel* yse_channel_voice(void);
YSE_C_API YseChannel* yse_channel_gui(void);

/** User-created channels. yse_channel_create allocates a channel with the
   default 4 aux-send slots; yse_channel_create_with_sends chooses the slot
   count (sized once off the audio thread and never resized — raise it for a
   channel that fans out to many return buses). Both return NULL and set
   yse_last_error() on a NULL name/parent, and for a parent that is not valid
   (yse_channel_is_valid() is 0), as every channel is outside a session.
   `parent` may be destroyed right after this: the new channel then goes on to the
   parent of that one (issue #1657). */
YSE_C_API YseChannel* yse_channel_create(const char* name, YseChannel* parent);
YSE_C_API YseChannel* yse_channel_create_with_sends(const char* name, YseChannel* parent,
                                                    int send_slots);
YSE_C_API void yse_channel_destroy(YseChannel* ch);

/** ─── send/return buses (issue #165; design docs/design/send_return_buses.md) ──
 *
 * A return bus is an ordinary channel (it keeps set_dsp inserts, attach_reverb,
 * set_volume, and metering) excluded from the normal mix tree; other channels
 * route scaled copies of their signal into it and its output folds into the
 * master mix after the source tree — the classic aux-send topology. A return
 * may itself send into another return (an acyclic delay→reverb chain); cycles
 * are rejected at wiring time.
 *
 * yse_channel_create_return allocates and flags a return in one call (the C
 * mirror of makeReturn) — call it INSTEAD of yse_channel_create. Destroy it
 * with yse_channel_destroy like any channel. Returns NULL and sets
 * yse_last_error() on a NULL name, and outside a session, such as before
 * yse_system_init() (issue #1659). */
YSE_C_API YseChannel* yse_channel_create_return(const char* name, int send_slots);

/** 1 if the channel is a send/return bus, else 0 (also 0 on NULL). */
YSE_C_API int yse_channel_is_return(YseChannel* ch);

/** Wire send slot `slot` (in [0, send_slots)) of `ch` to `return_bus` at
 * `level`. Post-fader by default; pass pre_fader != 0 for a cue-style send
 * independent of the channel fader. Illegal wirings (target not a return, a
 * self-send, a return→return edge that would close a cycle, an out-of-range
 * slot) are rejected on the calling thread and logged — never reaching the
 * audio thread. `return_bus` may be destroyed right after this: the send then
 * does nothing (issue #1657). Null-safe no-op. */
YSE_C_API void yse_channel_send(YseChannel* ch, int slot, YseChannel* return_bus, float level,
                                int pre_fader);

/** Set a send slot's level, ramped and click-free. Safe to call every control
 * tick — send levels are designed as modulation targets, so continuous writes
 * fuse into the per-block ramp without zippering. Null-safe no-op. */
YSE_C_API void yse_channel_set_send_level(YseChannel* ch, int slot, float level);

/** Detach send slot `slot`, fully disconnecting it from its return. Null-safe
 * no-op. */
YSE_C_API void yse_channel_clear_send(YseChannel* ch, int slot);

/** Current target level of send slot `slot`, or 0 if unset/invalid/NULL. */
YSE_C_API float yse_channel_get_send_level(YseChannel* ch, int slot);

/** ─── channel insert DSP (issue #159) ─────────────────────────────────────
 *
 * Attach a pre-fader insert effect chain to this channel — the DAW "insert"
 * slot, mirroring yse_sound_set_dsp at the channel level. The effect processes
 * the channel's summed output in place, before reverb and the channel volume.
 * Chain effects with yse_dsp_object_link. Pass NULL to detach. The channel
 * takes no ownership. Once this or yse_channel_destroy() returns, the
 * engine no longer runs or touches the chain that was here before, so
 * yse_dsp_object_destroy() may follow at once (issue #1636). It takes effect as
 * yse_sound_set_dsp does. Null-safe no-op. */
YSE_C_API void yse_channel_set_dsp(YseChannel* ch, YseDspObject* dsp);

/** The currently attached insert effect chain head, or NULL if none/NULL. */
YSE_C_API YseDspObject* yse_channel_get_dsp(YseChannel* ch);

YSE_C_API void yse_channel_set_volume(YseChannel* ch, float value);
YSE_C_API float yse_channel_get_volume(YseChannel* ch);
/** Move the channel, with its sounds and subchannels, under another one. `parent`
 * may be destroyed right after this: the channel then goes on to the parent of
 * that one (issue #1652).
 * What plays on the channel is not interrupted: when `parent` was just created, the
 * channel stays where it is until that one is ready (issue #1661).
 * Logs an error and does nothing for a return bus, which is not in the tree, and
 * when `parent` is `ch` itself or is anywhere below it, as every channel is below
 * yse_channel_master(). What counts is the tree after all earlier calls, also when
 * they have not taken effect yet (issue #1658). */
YSE_C_API void yse_channel_move_to(YseChannel* ch, YseChannel* parent);
/** Move the engine's single reverb (the global reverb blended with any
 * positioned reverb zones) onto this channel. By default it is attached to no
 * channel, so it is computed but not heard until a host calls this; pass
 * yse_channel_master() to reverb the whole mix. It processes the channel's
 * summed bus (own sounds and every subchannel) after the insert DSP and before
 * the channel volume. Only one channel holds it at a time: calling this on
 * another channel moves it there, and yse_channel_destroy on the holding
 * channel detaches it, back to no channel. Null-safe no-op. */
YSE_C_API void yse_channel_attach_reverb(YseChannel* ch);
YSE_C_API void yse_channel_set_virtual(YseChannel* ch, int value);
YSE_C_API int yse_channel_get_virtual(YseChannel* ch);
YSE_C_API int yse_channel_is_valid(YseChannel* ch);

/** Copy the channel's log name (the `name` passed at create — not the bus name
   set by yse_channel_set_name) into buf, snprintf-style: writes at most cap-1
   bytes plus a NUL, returns the full length. Pass buf=NULL/cap=0 to size the
   buffer first. Returns 0 (and clears buf) on a NULL handle. */
YSE_C_API size_t yse_channel_get_name(YseChannel* ch, char* buf, size_t cap);

/** Assign a bus-addressable name to the channel (mirrors YSE::channel::name,
   issue #905). Once named "foo", the channel subscribes to the global named
   bus address channel.foo.volume (float, also accepts int), so a host can set
   its volume with yse_bus_publish_float("channel.foo.volume", v). Independent
   of the log name. NULL or "" clears the name and removes the subscription;
   renaming re-subscribes under the new name. Names are unique per channel: a
   duplicate is rejected and logged engine-side (first registration wins — no
   error return, matching yse_synth_set_name). Only effective while the engine
   is between init and close, and a name holds for one session: set it again
   after the next init. */
YSE_C_API void yse_channel_set_name(YseChannel* ch, const char* name);

/** Output peak metering — see channelInterface.hpp for semantics.
 *
 * A peak is the block's largest absolute sample value, so a signal below 0
 * reads its magnitude, not silence.
 * "Pre" reads the peak measured at the end of dsp() (after inserts and reverb,
 * before the channel volume is applied); "Post" reads the peak measured
 * immediately after adjustVolume() — what listeners hear. Per-output overloads
 * take an index in [0, yse_channel_get_num_outputs()); out-of-range indices
 * return 0. dB getters convert the linear value on the fly with a -120 dB
 * floor for silence. All getters return 0 on a NULL or invalid channel. A
 * channel that renders nothing in a block (no sound or subchannel connected,
 * or no sound left in the session) reads 0, not the last block it rendered. */
YSE_C_API int yse_channel_get_num_outputs(YseChannel* ch);

YSE_C_API float yse_channel_get_peak_linear_pre(YseChannel* ch);
YSE_C_API float yse_channel_get_peak_linear_post(YseChannel* ch);
YSE_C_API float yse_channel_get_peak_db_pre(YseChannel* ch);
YSE_C_API float yse_channel_get_peak_db_post(YseChannel* ch);

YSE_C_API float yse_channel_get_peak_linear_pre_output(YseChannel* ch, int output_idx);
YSE_C_API float yse_channel_get_peak_linear_post_output(YseChannel* ch, int output_idx);
YSE_C_API float yse_channel_get_peak_db_pre_output(YseChannel* ch, int output_idx);
YSE_C_API float yse_channel_get_peak_db_post_output(YseChannel* ch, int output_idx);

#ifdef __cplusplus
}
#endif

#endif
