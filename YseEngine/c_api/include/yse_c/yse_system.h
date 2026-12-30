/**
  @file
  yse_system.h — engine lifecycle, audio device control, global settings.
  C ABI mirror of YseEngine/system.hpp (YSE::system class + YSE::System() singleton accessor).
*/

#ifndef YSE_C_SYSTEM_H_INCLUDED
#define YSE_C_SYSTEM_H_INCLUDED

#include "yse_common.h"
#include "yse_enums.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifndef YSE_C_HANDLE_YseSystem
#define YSE_C_HANDLE_YseSystem
/** Borrowed singleton — owned by the engine, never destroy.
   Obtain via yse_system_get(). */
typedef struct YseSystem YseSystem;
#endif
#ifndef YSE_C_HANDLE_YseChannel
#define YSE_C_HANDLE_YseChannel
/** Forward declarations — see yse_channel.h / yse_reverb.h / yse_device.h
   for ownership semantics. */
typedef struct YseChannel YseChannel;
#endif
#ifndef YSE_C_HANDLE_YseReverb
#define YSE_C_HANDLE_YseReverb
typedef struct YseReverb YseReverb;
#endif
#ifndef YSE_C_HANDLE_YseDevice
#define YSE_C_HANDLE_YseDevice
typedef struct YseDevice YseDevice;
#endif
#ifndef YSE_C_HANDLE_YseDeviceSetup
#define YSE_C_HANDLE_YseDeviceSetup
typedef struct YseDeviceSetup YseDeviceSetup;
#endif

/** Borrowed singleton pointer — never destroy. */
YSE_C_API YseSystem* yse_system_get(void);

/** Lifecycle.

   yse_system_init() returns YSE_OK only when a stream on the default output
   device is running. With no default device, or one that refuses to open or
   start the stream, it returns YSE_ERR_AUDIO_DEVICE and leaves the engine
   closed; yse_system_init_offline() runs the engine without a device
   (issue #973), at the rate set with yse_system_request_sample_rate() or at
   48000 Hz when none is requested, whatever rate an earlier session in the
   process ran at (issue #1033).

   yse_system_render_offline() renders `blocks` blocks on the calling thread. A
   sound, channel or synth that is created before yse_system_update() starts in
   the next block that it renders: it waits for the background thread that
   prepares them and loads their files (issue #1680). It also waits for what a
   streamed sound reads, so that never drops out (issue #1683), and for what a
   patcher asks of that thread, such as a file or a buffer (issue #1684). The
   path-resolve and send callbacks of a patcher can run on that thread, so they
   must not wait for the thread that renders. Sounds that share a sample buffer
   take turns, so that what one writes there is heard by the others in the same
   block in every render (issue #1686), and so do sounds whose patchers have one
   name and share a .value, .coll, .dict or .array (issue #1689). What several
   patchers send with .s in a block arrives in the same order in every render
   (issue #1690), and when several set the tempo of one clock in a block, the
   same one wins in every render (issue #1694). A ~sfplay plays what another
   patcher changes in its ~sflist from the next block on (issue #1695). Time
   goes by the samples that are rendered, also for the speed at which sounds and
   the listener move, which sets the doppler shift (issue #1681), and for the
   milliseconds of a .metro, .clocker, .timer or .borax in a patcher (issue
   #1685). Such a .metro ticks in this call, and so does the send callback that
   it reaches. */
YSE_C_API YseStatus yse_system_init(YseSystem* sys);
YSE_C_API YseStatus yse_system_init_offline(YseSystem* sys);
YSE_C_API void yse_system_render_offline(YseSystem* sys, int blocks);
YSE_C_API void yse_system_update(YseSystem* sys);
YSE_C_API void yse_system_close(YseSystem* sys);
YSE_C_API void yse_system_pause(YseSystem* sys);
/** Restarts the device this session already had. A session brought up with
   yse_system_init_offline() has none, so this is a no-op there rather than an
   open of the platform default; yse_system_open_device() is the deliberate way
   to give such a session a device (issue #719). */
YSE_C_API void yse_system_resume(YseSystem* sys);

/** Diagnostics.

   yse_system_missed_callbacks() counts consecutive yse_system_update() ticks
   during which the device delivered no audio callback; 0 means audio is
   flowing right now. A stream that has just been started reads non-zero until
   its first callback lands (the backend's start call returns before the device
   runs), so poll this until it reaches 0 to wait for a device to come up — a
   value that keeps climbing is a starved audio thread or a disconnected
   device. yse_system_auto_reconnect() does not act on this counter; it
   distinguishes start-up from a stall itself (issue #681). */
YSE_C_API int yse_system_missed_callbacks(YseSystem* sys);

/** How often a sampled note fell silent since init, because its sound was not
   there in time. An instrument that is larger than its memory budget
   (yse_sfz_load_budget) is read from the disk while it plays. Each time a layer
   of a note fades out because the disk is too slow, the count goes up by one,
   over all instruments; the layer comes back when there is data. It also goes up
   when more than 512 layers play from the disk at once, or a file cannot be read
   any more: that layer stays silent. The log names the file, at most once per
   second. Rendering offline waits for the disk. Any thread. 0 for a NULL
   handle. */
YSE_C_API unsigned int yse_system_sample_dropouts(YseSystem* sys);
YSE_C_API float yse_system_cpu_load(YseSystem* sys);

/** Request the audio sample rate for the next engine session (issue #646).
   The sample rate is an application setting, fixed per session: call this
   before yse_system_init / yse_system_init_offline. The device may refuse or
   negotiate a different rate — the negotiated result stays authoritative and
   is reported by yse_system_get_sample_rate(); a refused request is a log
   line plus the negotiated fallback, never an error. Offline / headless
   sessions run exactly at the requested rate. Pass 0 to clear the request:
   the backend then opens at the device default, and an offline session runs
   at 48000 Hz, whatever rate an earlier session in the process ran at
   (issue #1033). Changing a running session's rate means yse_system_close()
   followed by a new init; calling this mid-session only stores the request
   for the next session. The request survives close. */
YSE_C_API void yse_system_request_sample_rate(YseSystem* sys, unsigned int rate_hz);

/** Currently requested sample rate in Hz, or 0 when no request is set. */
YSE_C_API unsigned int yse_system_get_requested_sample_rate(YseSystem* sys);

/** Render thread count (issue #861): how many worker threads help the audio
   thread render the mix. count < 0 (default -1) is auto — physical cores minus
   one, capped at 8; 0 is serial — the audio thread renders alone and no
   worker is started (constrained hardware, Android); n > 0 is exactly n
   workers (at most 64). Whatever the count, no worker is woken for a block
   estimated to cost less than the wake (in real-time rendering the audio
   thread renders it alone); the setting decides only which thread renders
   each part of the mix, never how it is summed. Call before yse_system_init /
   yse_system_init_offline: with no session or an offline one it applies at once; during a device
   session it is stored for the next init. The setting survives close. Returns YSE_ERR_EXCEPTION
   (see yse_last_error) if the workers could not be started.

   yse_system_get_render_threads() returns the setting (-1 = auto);
   yse_system_get_active_render_threads() the workers currently running. Both
   return 0 on a NULL handle. */
YSE_C_API YseStatus yse_system_set_render_threads(YseSystem* sys, int count);
YSE_C_API int yse_system_get_render_threads(YseSystem* sys);
YSE_C_API int yse_system_get_active_render_threads(YseSystem* sys);

/** Engine session sample rate in Hz. Stays constant for the lifetime of an
   init()/close() session, including across pause/resume cycles where the
   live "active" rate transiently drops to 0. Returns 0 before init(). Use
   this for sample-count-driven scheduling that must outlive a pause; use
   yse_system_get_active_sample_rate() for live device-state UI. */
YSE_C_API double yse_system_get_sample_rate(YseSystem* sys);

/** Live state of the currently open audio device. Returns 0 when no device
   is open (pre-init, after close, or initOffline path). Buffer size is the
   device's frames-per-callback, NOT the engine block size. Output latency
   is in samples; convert to ms with (latency / sample_rate) * 1000. */
YSE_C_API double yse_system_get_active_sample_rate(YseSystem* sys);
YSE_C_API int yse_system_get_active_buffer_size(YseSystem* sys);
YSE_C_API int yse_system_get_active_output_latency(YseSystem* sys);

/** Convenience. */
YSE_C_API void yse_system_sleep(YseSystem* sys, unsigned int ms);

/** Settings. */
YSE_C_API void yse_system_set_max_sounds(YseSystem* sys, int value);
YSE_C_API int yse_system_get_max_sounds(YseSystem* sys);
YSE_C_API void yse_system_audio_test(YseSystem* sys, int on);

/** Re-open the audio output stream when the device stops delivering callbacks
   (headphones unplugged, device removed). delay_ms is what its name has always
   said and now is: milliseconds of silence before an attempt, and the interval
   between further attempts while the device stays unavailable. Negative values
   are clamped to 0. Up to and including v2.4.0 the value was compared against a
   count of yse_system_update() calls instead, so the same number meant a
   different wait per host (issue #681).

   A stream that has been started but has not delivered its first callback yet
   is not stalled, and is never torn down for it: it gets a half-second start-up
   grace regardless of delay_ms.

   The stream is reopened on the device the session had (issue #1027): the
   device of the last successful yse_system_open_device(), looked up again by
   name and host, with the channel count and buffer size it was opened with. A
   session that never opened a device reopens the current default device. When
   the session's device cannot be reopened nothing is opened and the watchdog
   tries again later. Same as yse_system_auto_reconnect_config() with no
   fallback and no attempt limit. */
YSE_C_API void yse_system_auto_reconnect(YseSystem* sys, int on, int delay_ms);

/** yse_system_auto_reconnect() with a fallback policy and an attempt limit
   (issue #1027). fallback_to_default != 0 opens the default output device when
   the session's own device cannot be reopened (the speaker layout is narrowed
   if the default device has fewer outputs); the session does not move back by
   itself when its device returns. max_attempts > 0 stops the watchdog after
   that many consecutive failed attempts, with the state then reading
   YSE_RS_FAILED; 0 or less retries forever. Every call resets the state to
   YSE_RS_NONE and re-arms a watchdog that gave up.

   On desktop the device is looked up in the audio backend's enumeration as it
   stands; a device unplugged and plugged back in may only be found after
   yse_system_refresh_devices(), which a host can call while the state reads
   YSE_RS_RECONNECTING (no stream is open then). */
YSE_C_API void yse_system_auto_reconnect_config(YseSystem* sys, int on, int delay_ms,
                                                int fallback_to_default, int max_attempts);

/** What the reconnection watchdog last did, and how many attempts it has made
   this session (successful or not; reset by init). The state goes back to
   YSE_RS_NONE on init, a successful yse_system_open_device() and every
   auto_reconnect call. Both may be read from any thread. A NULL handle reads
   YSE_RS_NONE / 0. */
YSE_C_API YseReconnectState yse_system_get_reconnect_state(YseSystem* sys);
YSE_C_API unsigned int yse_system_get_reconnect_count(YseSystem* sys);

/** Name and host API of the device whose output stream is open right now —
   empty when none is. Compare with yse_device_get_name() /
   yse_device_get_type_name() to see which device the session is actually on,
   e.g. after a fallback (issue #1027). snprintf-style: returns the full
   length, writes at most cap - 1 bytes plus NUL. Call from the thread that
   drives yse_system_update(). */
YSE_C_API size_t yse_system_active_device(YseSystem* sys, char* buf, size_t cap);
YSE_C_API size_t yse_system_active_host(YseSystem* sys, char* buf, size_t cap);

/** Devices. Returned YseDevice* pointers are borrowed from the engine and
   must not be destroyed. See yse_device.h for the descriptor accessors.

   yse_system_get_device() is bound-checked: an idx at or beyond
   yse_system_num_devices() returns NULL and sets the last error, so probing
   or iterating with a stale count is safe. yse_system_init() enumerates the
   devices; yse_system_init_offline() enumerates none, so an offline session
   lists nothing until yse_system_refresh_devices() is called, and a headless
   host may list nothing at all. An empty list makes index 0 out of range. */
YSE_C_API unsigned int yse_system_num_devices(YseSystem* sys);
YSE_C_API YseDevice* yse_system_get_device(YseSystem* sys, unsigned int idx);
/** Enumerate the audio devices without opening a stream (issue #1026). Valid
   before yse_system_init(), on an offline session and on a running device
   session. On desktop it starts the audio backend if it is not running, which
   also lets yse_system_open_device() work on an offline session in a process
   that never called yse_system_init(). With no stream open the backend is
   restarted so hot-plugged devices show up; an open stream is never touched,
   and the list is then re-read from the backend's current enumeration.

   The list is replaced: YseDevice pointers obtained earlier, and setups built
   from them, are invalid afterwards, and an index may now name a different
   device. Resolve a stored device by name and host again.

   Returns YSE_OK when the list is current (it may be empty), or
   YSE_ERR_AUDIO_DEVICE when the backend could not start, with an empty list,
   the failure in yse_last_error() and the backend's own error text in the
   log. Starting PortAudio can hang a bare
   headless Linux runner, so headless tools should not call this. */
YSE_C_API YseStatus yse_system_refresh_devices(YseSystem* sys);
/** yse_system_open_device() returns YSE_OK only when a stream was opened for
   `setup`. A setup the engine refuses — no output device, an output device
   whose id is -1 or no longer resolves, a stream open error, or an offline
   session with no audio backend — returns YSE_ERR_AUDIO_DEVICE and sets
   yse_last_error(); the running stream and the speaker layout are left
   untouched (issue #900).

   On desktop, yse_system_init_offline() does not start the audio backend and
   open_device does not start it on demand: call yse_system_refresh_devices()
   first to start it and pick the device from a current list. The
   stream opens at the locked session rate; a device that refuses that rate is
   a logged YSE_ERR_AUDIO_DEVICE (issue #972).

   The stream opens with the outputs `layout` uses, never more than the device
   has (issue #1214): YSE_CT_MONO to YSE_CT_71 take their own speaker count,
   YSE_CT_AUTO takes every output when the count has a layout of its own (1,
   2, 4, 6, 7 or 8) and two otherwise, and YSE_CT_CUSTOM takes every output.
   A device's count can be a plugin ceiling rather than speakers — ALSA's
   `default` and `pipewire` PCMs report 128 on a PipeWire desktop. */
YSE_C_API YseStatus yse_system_open_device(YseSystem* sys, const YseDeviceSetup* setup,
                                           YseChannelType layout);
YSE_C_API void yse_system_close_current_device(YseSystem* sys);

/** Set the speaker layout without opening a device (issue #668).

   yse_system_open_device() derives the layout from the device it actually
   opened, so a session with no device — yse_system_init_offline(), headless
   CI, yse_system_render_offline() benchmarks — otherwise stays on the stereo
   layout init installs. Call this after init/init_offline (initialisation
   installs the stereo default itself, so an earlier call is overwritten). This
   call makes the buffers that the new layout needs, and the next audio callback
   or render_offline block switches to them. Until then
   yse_channel_get_num_outputs() reports the previous layout.

   `outputs` is the number of output channels and must be at least 1; a
   zero-output layout would silence the engine, so it is refused with a log
   line. YSE_CT_AUTO derives a layout from `outputs`; YSE_CT_CUSTOM allocates
   `outputs` speakers whose positions are set afterwards. */
YSE_C_API void yse_system_set_channel_configuration(YseSystem* sys, YseChannelType layout,
                                                    int outputs);
YSE_C_API size_t yse_system_default_device(YseSystem* sys, char* buf, size_t cap);
YSE_C_API size_t yse_system_default_host(YseSystem* sys, char* buf, size_t cap);

/** MIDI devices (Windows / Linux only — Android builds report 0).

   The name getters write an empty, NUL-terminated buffer and return 0 when
   there is no such device: an `id` at or past the matching count, or any `id`
   at all on a host whose MIDI backend failed to initialise (issue #585). A
   non-empty name therefore always means a real port. */
YSE_C_API unsigned int yse_system_num_midi_in_devices(YseSystem* sys);
YSE_C_API unsigned int yse_system_num_midi_out_devices(YseSystem* sys);
YSE_C_API size_t yse_system_midi_in_device_name(YseSystem* sys, unsigned int id, char* buf,
                                                size_t cap);
YSE_C_API size_t yse_system_midi_out_device_name(YseSystem* sys, unsigned int id, char* buf,
                                                 size_t cap);

/** Domain clocks (issue #249). A set of named musical (beat) clocks, each a
   beat accumulator derived from the audio callback: every audio block a clock
   advances by blockSeconds * tempo / 60 at its current tempo, so beat position
   is the running integral of tempo (no absolute-time schedule). All clocks
   derive from the single sample clock, keeping polytemporal relationships
   exact. Tempo is a playable, rampable control and is not clamped: 0 pauses a
   clock, a negative tempo runs it backwards.

   Threading: create/destroy/set_tempo/set_clock_host_owned are control-thread
   calls; beat_position
   and current_tempo may be read from the UI thread at frame rate. None run on
   or block the audio callback. `name` is a NUL-terminated UTF-8 string. */

/** YSE_OK on success; YSE_ERR_INVALID_HANDLE on a NULL `sys`,
   YSE_ERR_INVALID_ARGUMENT when `name` is NULL or empty or a live clock
   already owns it (first registration wins — the existing clock is left
   unchanged). Every failure leaves its reason in yse_last_error(). */
YSE_C_API YseStatus yse_system_create_clock(YseSystem* sys, const char* name, float initial_tempo);

/** Destroy the named clock. No-op for an unknown name or NULL args. */
YSE_C_API void yse_system_destroy_clock(YseSystem* sys, const char* name);

/** Returns 1 if a live clock with `name` exists, else 0. */
YSE_C_API int yse_system_clock_exists(YseSystem* sys, const char* name);

/** Ramp the named clock's tempo toward `bpm` over `ramp_seconds` (0 = instant).
   No-op for an unknown name or NULL args. */
YSE_C_API void yse_system_set_tempo(YseSystem* sys, const char* name, float bpm,
                                    float ramp_seconds);

/** Make the named clock's tempo the host's alone (`host_owned` non-zero), or
   share it again (0) (issue #1254). Patch objects (.transport, .setclock,
   .tempo) cannot set the tempo of a host-owned clock: their writes are ignored
   and each object logs one warning naming the clock. Patches can still bind to
   it and read and count on it, and yse_system_set_tempo still works. Works on
   any live clock, including one a patch created first; a clock destroyed and
   created again starts shared.

   YSE_OK on success; YSE_ERR_INVALID_HANDLE on a NULL `sys`;
   YSE_ERR_INVALID_ARGUMENT when `name` is NULL or empty or no live clock has
   it. Every failure leaves its reason in yse_last_error(). */
YSE_C_API YseStatus yse_system_set_clock_host_owned(YseSystem* sys, const char* name,
                                                    int host_owned);

/** Returns 1 if the named clock is host-owned, else 0 (also for an unknown
   name or NULL args). */
YSE_C_API int yse_system_clock_host_owned(YseSystem* sys, const char* name);

/** Current beat position (running integral of tempo) of the named clock, or 0
   for an unknown name or NULL args. */
YSE_C_API double yse_system_beat_position(YseSystem* sys, const char* name);

/** Current tempo in BPM of the named clock, or 0 for an unknown name or NULL
   args. */
YSE_C_API float yse_system_current_tempo(YseSystem* sys, const char* name);

/** Global reverb — fallback wherever no positioned reverb zone reaches.
   Returned pointer is borrowed; never destroy. */
YSE_C_API YseReverb* yse_system_get_global_reverb(YseSystem* sys);

/** Underwater effect: attaches the engine's underwater insert module to the
   channel's insert slot (the same slot yse_channel_set_dsp uses; the two
   replace each other). Depth is the listener's distance below the water
   surface in world units: <= 0 disables the effect, the low-passed
   position-neutral treatment fades in above 1 and saturates at 5. A positive
   depth also enables the built-in underwater reverb zone. */
YSE_C_API void yse_system_underwater_fx(YseSystem* sys, const YseChannel* target);
YSE_C_API void yse_system_set_underwater_depth(YseSystem* sys, float depth);

/** Sound occlusion (issue #906). The callback returns how much geometry sits
   between `src` and `listener`, 0 (clear line of sight) to 1 (fully blocked);
   the result is clamped to that range and applied as a gain duck
   (gain *= 1 - occlusion) to every sound with yse_sound_set_occlusion(s, 1).
   Typical hosts raycast through their world geometry here.

   Threading: the callback runs on the thread that calls yse_system_update(),
   once per occlusion-enabled sound per update — never on the audio callback
   thread, so it may lock, allocate or query a physics engine. `src` and
   `listener` point to stack copies valid only for the duration of the call;
   positions are already multiplied by the engine's distance factor.

   There is one occlusion callback per process. Installing replaces the
   previous callback + user_data as one unit; NULL `cb` removes it (sounds
   then keep the last occlusion value they received). Install and remove may
   be called from any host thread, including from inside the callback itself.
   A dispatch never pairs one install's callback with another's user_data, and
   every update that starts after the install returns uses the new pair; an
   update already running on another thread may finish its current call with
   the old one, so keep old user_data alive until that update has returned.
   A NULL `sys` is a no-op. */
typedef float(YSE_C_CALLBACK* YseOcclusionCallback)(const yse_pos_t* src, const yse_pos_t* listener,
                                                    void* user_data);
YSE_C_API void yse_system_set_occlusion_callback(YseSystem* sys, YseOcclusionCallback cb,
                                                 void* user_data);

/** Engine block size in frames (issue #908): the fixed number of samples the
   engine renders per block (128). yse_system_render_offline(sys, blocks)
   renders blocks * yse_block_size() frames. Independent of the device's
   frames-per-callback reported by yse_system_get_active_buffer_size(). */
YSE_C_API unsigned int yse_block_size(void);

/** Engine random generator (issue #908) — the one behind the patcher's .random
   object, granulator jitter, the LFO random shapes, the SFZ sampler's random
   layers (lorand / hirand), the seed-0 stream of the seedable patcher
   objects and the sequence each new noise or random signal generator (~noise,
   ~pink, ~rand and the like) starts from. These run inside the engine library, so they
   seed the engine's own generator even when the host links it as a shared
   library (the C++ YSE::Randomize() inline would seed the host's copy).

   Without either call the engine is reproducible by default. yse_randomize()
   seeds from the system clock; yse_random_seed() seeds with a fixed value, so
   the same seed replays the same sequence on the n-th thread to draw after
   the call — in particular on the audio thread when it is the only one
   drawing. Every engine thread re-seeds on its next draw, so the audio
   thread's running stream is affected too. Call from a control thread (not
   from an audio callback), typically before creating the patch or sounds
   whose output should be reproducible; objects that drew their stream at
   construction keep it. */
YSE_C_API void yse_randomize(void);
YSE_C_API void yse_random_seed(unsigned int seed);

#ifdef __cplusplus
}
#endif

#endif
