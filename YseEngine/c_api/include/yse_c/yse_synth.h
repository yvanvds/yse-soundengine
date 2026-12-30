/**
  @file
  yse_synth.h — polyphonic synthesiser voice pool rendered behind one sound.
  C ABI mirror of YseEngine/synth/synthInterface.hpp (YSE::synth) and
  §12 ("Public API surface") of docs/design/synth_core.md.

  A synth owns polyphony, voice allocation, stealing and keyboard/pedal
  state; you drive it with note, controller and pedal events. Build the
  voice pool from a built-in voice type with yse_synth_add_voices_*, attach
  it behind a positioned sound with yse_synth_attach_to_sound(), then play
  notes. Cloning happens off the audio thread on the engine's setup pool, so
  a synth becomes playable a short moment after it is attached (poll
  yse_synth_get_num_voices() for the cloned count) — exactly like a
  file-backed sound is not playable until its buffer finishes loading.
  Attaching seals the voice pool: every add-voices call made before
  yse_synth_attach_to_sound() is cloned, and one made after it returns
  YSE_ERR_GENERIC and adds nothing, whether or not the pool has been built
  yet. The same holds for yse_synth_set_position_handler (issue #1336). A
  synth that is never attached is never set up (issue #1177).

  Scope: the BUILT-IN voice types are exposed via yse_synth_add_voices_*: the
  reference sine + ADSR voice (issue #152), and the three instruments (issue
  #178) — the SFZ sampler (add_voices_sampler, fed a YseSfzInstrument loaded
  through yse_instrument.h), the virtual-analog + wavetable voice
  (add_voices_va, with per-parameter setters below), and the DX7-class 6-op FM
  voice (add_voices_fm, patched from a YseDx7Bank or the headline setters
  below). A patch can be the voice too: add_voices_patcher makes an instrument
  of a YsePatcher (issue #1481), and is the way to a sound of your own from C.
  Defining a CUSTOM dspVoice subclass from C is deliberately DEFERRED —
  it needs the same audio-thread dspSourceObject callback plumbing that keeps
  dspSourceObject unwrapped (see yse_dsp.h and docs/design/synth_core.md §1
  non-goals).

  yse_synth_add_voices adds any built-in type that needs nothing but its
  parameters, and yse_synth_set_parameter sets those by name, for every type
  that has them (issue #1586). A new voice type comes with one more
  YseVoiceType value and no functions of its own, except for what is not a
  number: yse_synth_load_wavetable_file, yse_synth_set_sample_buffer.

  Parameter reach (parity, #178): the VA voice's live patch (YSE::SYNTH::vaParams)
  is fully covered by the yse_synth_va_set_* setters below — every field is a
  glitch-free atomic, so each setter is safe to call while voices play. The FM
  voice's patch (YSE::SYNTH::fmPatch) is plain DX7 voice data; its full 155-
  parameter set is authored by importing a DX7 bank and selecting a patch
  (yse_synth_fm_set_patch), and the headline globals + per-operator level/
  frequency are also reachable directly via the yse_synth_fm_set_* setters. FM
  patch edits take effect on the NEXT note-on (the FM core bakes operator state
  at key-down, like the hardware between notes), so the FM setters are not
  glitch-free mid-note — unlike the VA ones. The sampler voice has no live tone
  parameters: its sound is the immutable SFZ instrument, authored at load time
  through yse_instrument.h (yse_sfz_load / yse_sfz_load_config).

  Per-note 3D positioning (issue #171, §14 of
  docs/design/per_note_positioning.md) is exposed by the same policy: only the
  BUILT-IN position handlers (static / random-spread / orbit) are selectable,
  via yse_synth_set_position_handler with the YseSynthPositionHandler enum.
  Defining a CUSTOM position handler (subclassing YSE::SYNTH::positionHandler
  from C) is DEFERRED for the same reason a custom dspVoice is — its noteOn /
  update / onRelease hooks run on the AUDIO THREAD, which needs the callback
  plumbing that keeps dspSourceObject unwrapped (see yse_dsp.h). Per-note
  position readback here is a single best-effort snapshot
  (yse_synth_get_voice_position), not a continuous readback stream.

  Convention: every void-returning function in this header is a null-safe
  no-op when called with a NULL handle. Status queries return 0 / false on
  NULL. Operations that can fail (add-voices, attach) return YseStatus and
  populate yse_last_error() on failure. Channels follow the engine's synth
  API: 0 = omni / all channels, 1..16 = a specific MIDI channel. Velocity,
  controller and aftertouch values are normalised to [0, 1]; the pitch wheel
  to [-1, 1].
*/

#ifndef YSE_C_SYNTH_H_INCLUDED
#define YSE_C_SYNTH_H_INCLUDED

#include "yse_common.h"
#include "yse_dsp_sample_buffer.h" /* YseDspSampleBuffer (YSE_VOICE_GRANULAR) */
#include "yse_enums.h" /* YseSynthPositionHandler, YseSynthHandlerParam, YseVaWaveform, YseLfoType, YseVoiceType, YseSynthMonoMode, YseSynthNotePriority, YseSynthGlideMode */
#include "yse_instrument.h" /* YseSfzInstrument, YseDx7Bank (sampler / FM assets) */

#ifdef __cplusplus
extern "C" {
#endif

#ifndef YSE_C_HANDLE_YseSynth
#define YSE_C_HANDLE_YseSynth
/** Owned — release with yse_synth_destroy. The handle also owns the built-in
   voice prototypes created by yse_synth_add_voices_*, freeing them on
   destroy; keep the synth alive until after any sound rendering it is
   destroyed (see yse_synth_attach_to_sound). */
typedef struct YseSynth YseSynth;
#endif

#ifndef YSE_C_HANDLE_YseSound
#define YSE_C_HANDLE_YseSound
/** Forward declarations — see yse_sound.h / yse_channel.h / yse_music.h for
   ownership. */
typedef struct YseSound YseSound;
#endif
#ifndef YSE_C_HANDLE_YseChannel
#define YSE_C_HANDLE_YseChannel
typedef struct YseChannel YseChannel;
#endif
#ifndef YSE_C_HANDLE_YsePatcher
#define YSE_C_HANDLE_YsePatcher
/** Forward declaration — see yse_patcher.h for ownership. */
typedef struct YsePatcher YsePatcher;
#endif
#ifndef YSE_C_HANDLE_YseNote
#define YSE_C_HANDLE_YseNote
typedef struct YseNote YseNote;
#endif

/** Audio-thread note-rewrite hook, mirroring YSE::synth::onNoteEvent
   (docs/design/synth_core.md §7). Invoked by the engine on the AUDIO THREAD
   for every note-on / note-off, before keyboard bookkeeping and voice
   allocation. It may rewrite *note_number and *velocity in place — the
   classic use is transposition, retuning, velocity curves or note filtering.

   note_on is 1 for a note-on, 0 for a note-off. Same real-time rules as a
   voice's render: no allocation, no locks, no blocking I/O. There is no
   user_data slot — the engine hook is a bare captureless function pointer,
   so state must be reached through globals (matches the C++ API, which
   accepts only a free function / captureless lambda). */
typedef void(YSE_C_CALLBACK* YseSynthNoteCallback)(int note_on, float* note_number,
                                                   float* velocity);

/* ─── lifecycle ───────────────────────────────────────────────────────── */

/** Create and register a synth. Ready to receive add-voices and note events
   immediately (runs the C++ constructor and YSE::synth::create()). Returns
   NULL on allocation failure with yse_last_error() set. */
YSE_C_API YseSynth* yse_synth_create(void);
YSE_C_API void yse_synth_destroy(YseSynth* h);

/** Whether the synth has a live implementation (registered with the engine). */
YSE_C_API int yse_synth_is_valid(YseSynth* h);

/** Assign a bus-addressable name to the synth (mirrors YSE::synth::name, issue
   #388). Once named "foo", the engine subscribes it to the global named bus
   addresses synth.foo.note / .off / .cc / .bend / .aftertouch / .alloff, so
   note and controller events published by name reach the synth engine-side
   with no host round-trip. The parameters of its voices have addresses too, such
   as synth.foo.param.filter_cutoff (see yse_synth_set_parameter). Payload shapes
   are locked by docs/design/live_coding_dsl.md ("Mapping to synth events");
   delivery of the events reuses the same RT-safe message inbox as the
   note/controller functions above. Anonymous synths (the default) are not
   addressable.

   NULL or "" clears the name and removes the subscriptions; renaming
   re-subscribes under the new name. Names are unique per synth: a duplicate
   is rejected and logged engine-side (first registration wins — there is no
   error return, matching the C++ API). Only effective while the engine is
   between init and close, and a name holds for one session: set it again after
   the next init. */
YSE_C_API void yse_synth_set_name(YseSynth* h, const char* name);

/* ─── voice groups ────────────────────────────────────────────────────── */

/** Add a group of `num_voices` built-in sine voices (sine oscillator shaped
   by an ADSR envelope) responding to note numbers in
   [lowest_note, highest_note] on `channel` (0 = omni). May be called several
   times to build layered or split keyboards. attack / decay / release are in
   seconds; sustain is a level in [0, 1]. Must be called before
   yse_synth_attach_to_sound(); once the synth is attached the call returns
   YSE_ERR_GENERIC (growing the pool at runtime is a non-goal, see
   docs/design/synth_core.md §1). Returns YseStatus; on failure yse_last_error()
   is set and no group is added. */
YSE_C_API YseStatus yse_synth_add_voices_sine(YseSynth* h, int num_voices, int channel,
                                              int lowest_note, int highest_note, float attack,
                                              float decay, float sustain, float release);

/* ─── instrument voice groups (issues #178, #390) ─────────────────────────
   Each adds `num_voices` clones of the named built-in instrument voice,
   responding to note numbers in [lowest_note, highest_note] on `channel`
   (0 = omni), mirroring YSE::synth::addVoices 1:1 — C has no default
   arguments, so pass 0, 0, 127 for the historical omni / full-key-range
   behaviour. The channel + note-range window is the voice group's allocation
   filter; within that window the SFZ regions / patch still decide how a note
   actually sounds. Like add_voices_sine, they may be called several times to
   build layered, split, or multitimbral pools, and must be called BEFORE
   yse_synth_attach_to_sound(); once the synth is attached they return
   YSE_ERR_GENERIC. Return YseStatus; on failure yse_last_error() is set and no
   group is added. */

/** Add a group of SFZ sampler voices rendering `instrument` (loaded via
   yse_sfz_load / yse_sfz_load_config). The instrument's region table and PCM
   are shared with the voice group, which retains its own reference — so the
   YseSfzInstrument handle may be destroyed right after this returns.
   The instrument's key switches (yse_sfz_get_key_switch_key) work through this
   synth's note-ons, so lowest_note..highest_note must hold them too; groups of
   one instrument on one channel are switched together.
   Its controllers (yse_sfz_get_controller_number) start at the values the file
   sets, on `channel` or on every channel; move them with
   yse_synth_controller().
   The voices have one output, so the pan of a region (pan, pan_onccN) is not
   applied and the channels of a stereo sample are summed (half of each): the
   whole instrument plays from the position of the note. Use
   yse_synth_add_voices_sampler_ex() with two outputs to hear both.
   YSE_ERR_INVALID_ARGUMENT if `instrument` is NULL or already destroyed. */
YSE_C_API YseStatus yse_synth_add_voices_sampler(YseSynth* h, YseSfzInstrument* instrument,
                                                 int num_voices, int channel, int lowest_note,
                                                 int highest_note);

/** yse_synth_add_voices_sampler, choosing the number of `outputs` of each voice
   (issue #1490): 1, which is what yse_synth_add_voices_sampler gives, or 2 for
   left and right. YSE_ERR_INVALID_ARGUMENT for any other number.

   With two outputs the left and right channel of a stereo sample play from the
   left and right output (issue #1521), and a mono sample plays from both. The pan
   of each region is applied (pan, plus pan_onccN as its controller moves), left =
   min(1, 1 - pan / 100) and right = min(1, 1 + pan / 100): for a stereo sample the
   balance of its channels.

   A note still has one position, from the sound, a position handler or
   yse_synth_note_position(). Its left and right output play to the left and right
   of that position, as seen from the listener:
   - At the listener or straight ahead, on a stereo device, a region with pan=-100
     is heard on the left speaker only.
   - A mono sample with pan 0 sounds exactly as with one output, in place and in
     level.
   - The further a note is to one side, the less its pan is heard. At the far left
     or right of a stereo device both outputs come from that one speaker, each at
     half its level, so nothing gets lost.
   - A note behind the listener has its left and right the other way round.
   Two outputs cost more to mix than one, and each voice needs a second buffer. A
   stereo sample in a region with a filter also needs a second filter. */
YSE_C_API YseStatus yse_synth_add_voices_sampler_ex(YseSynth* h, YseSfzInstrument* instrument,
                                                    int num_voices, int channel, int lowest_note,
                                                    int highest_note, int outputs);

/** Add a group of virtual-analog + wavetable voices with a fresh default patch.
   This establishes the synth's VA patch; the yse_synth_va_set_* setters below
   steer it. A second call replaces which patch the setters target;
   yse_synth_set_parameter reaches every group. Each voice plays its own
   YSE_VA_NOISE sequence; yse_random_seed() (yse_system.h) before this call
   repeats them (#1515). */
YSE_C_API YseStatus yse_synth_add_voices_va(YseSynth* h, int num_voices, int channel,
                                            int lowest_note, int highest_note);

/** Add a group of DX7-class 6-operator FM voices with the built-in sine test
   patch. This establishes the synth's FM patch; select a DX7 voice into it with
   yse_synth_fm_set_patch, or dial the headline params with yse_synth_fm_set_*.
   A second call replaces which patch those steer. */
YSE_C_API YseStatus yse_synth_add_voices_fm(YseSynth* h, int num_voices, int channel,
                                            int lowest_note, int highest_note);

/** Add a group of voices of a built-in type with its default settings (issue
   #1586, mirrors YSE::SYNTH::createVoice). For the types that need nothing but
   their parameters, which yse_synth_set_parameter sets. YSE_VOICE_VA and
   YSE_VOICE_FM do the same as yse_synth_add_voices_va and _fm.

   Each group has parameters of its own, also several of one type. Only the
   yse_synth_va_* and yse_synth_fm_* functions are limited to the VA and the FM
   group that was added last.
   YSE_ERR_INVALID_ARGUMENT for a value that is no type. */
YSE_C_API YseStatus yse_synth_add_voices(YseSynth* h, YseVoiceType type, int num_voices,
                                         int channel, int lowest_note, int highest_note);

/** The release limit of yse_synth_add_voices_patcher that suits most patches,
   in seconds. */
#define YSE_SYNTH_RELEASE_LIMIT_DEFAULT 30.0f

/** Add a group of voices that play a patch (issue #1481, mirrors
   YSE::SYNTH::patcherVoice). Every voice gets a copy of `patcher`, with the note
   in its `.voice` and `.voicectl` objects; what goes to the `~dac` is the voice,
   which is mono. The patcher needs yse_patcher_init first, not a sound.

   release_limit: seconds after its release at which a voice fades out and ends,
   whatever the patch does, so that a patch that never gets silent does not keep
   its voices. YSE_SYNTH_RELEASE_LIMIT_DEFAULT, or 0 for no limit.

   While the patcher exists, the voices follow it, those of every synth that has
   some:
   - yse_patcher_set_parameter, yse_patcher_pass_*, yse_phandle_set_* and a
     yse_phandle_set_params that only changes a number reach every voice by its
     next block. There is no call for a single voice.
   - An object or a cord more or less is there from the next note on. A note
     that sounds is played to its end as it was. This needs yse_system_update()
     to be called as usual.

   Ownership: you keep the patcher, and destroy the patcher and the synth in
   either order. The voices keep the patch as it was last edited, with the
   parameter values it had, also those that are not made yet. So the patcher may
   be destroyed right after this call, or while notes sound; only the edits end
   then. With a path resolver installed, the voices get no files any more after
   that. Destroying the synth leaves the patcher as it is.

   YSE_ERR_INVALID_ARGUMENT if `patcher` is NULL, num_voices is not positive, or
   release_limit is negative or not a number; YSE_ERR_NOT_INITIALIZED before
   yse_patcher_init; YSE_ERR_GENERIC once the synth is attached to a sound. */
YSE_C_API YseStatus yse_synth_add_voices_patcher(YseSynth* h, YsePatcher* patcher, int num_voices,
                                                 int channel, int lowest_note, int highest_note,
                                                 float release_limit);

/* ─── parameters of the voices (issue #1586) ──────────────────────────────── */

/** The parameters of the voices of a group, by name, so that a host can draw a
   control for each without knowing the voice type. They have the shape of the
   parameters of a patch (yse_patcher_get_parameter_count in yse_patcher.h).

   A `group` is one call that added voices, numbered from 0 in the order of the
   calls. Its parameters are there right after that call, before the synth is
   attached, and its list never changes. YSE_VOICE_VA, YSE_VOICE_STRING,
   YSE_VOICE_MODAL, YSE_VOICE_REED, YSE_VOICE_WAVETABLE, YSE_VOICE_DRUMS,
   YSE_VOICE_GRANULAR and YSE_VOICE_MATRIX_FM have parameters. A group of another type has
   none: its count is 0. The parameters of patch voices are those of their patcher.

   YSE_VOICE_MATRIX_FM is FM with six operators, which start as sines. Those of each are
   op1_* to op6_*, such as op2_ratio. mod_2_to_1 is how far the second moves the phase of
   the first, in radians, and so on for each pair. For the patches of a DX7 there is
   YSE_VOICE_FM.

   YSE_VOICE_DRUMS is a drum kit on the notes of General MIDI: 35 and 36 kick, 38 and
   40 snare, 39 clap, 42 and 44 closed hat, 46 open hat, 41, 43, 45, 47, 48 and 50 the
   toms from low to high. Another note does nothing. Its parameters start with the
   name of the drum: kick_*, snare_*, clap_*, hat_closed_*, hat_open_* and tom_*.

   While the synth is called "foo" (yse_synth_set_name), a number sent to the bus
   address synth.foo.param.filter_cutoff sets filter_cutoff in every group that
   has it, and so on for each parameter.

   Any thread but the audio callback, once the groups are added. */

/** How many voice groups the synth has. 0 on NULL. */
YSE_C_API int yse_synth_get_num_groups(YseSynth* h);

/** How many parameters the voices of `group` have. 0 on NULL, and for a group
   that does not exist. */
YSE_C_API unsigned int yse_synth_get_parameter_count(YseSynth* h, int group);

/** The name of parameter `index`, snprintf style: returns the full length and
   accepts a NULL buffer as a size query. "" and 0 past the last, for a group
   that does not exist and on NULL. */
YSE_C_API size_t yse_synth_get_parameter_name(YseSynth* h, int group, unsigned int index, char* buf,
                                              size_t cap);

/** What the number means, such as "Hz", in the same way. Also "" for a plain
   number and for a choice. */
YSE_C_API size_t yse_synth_get_parameter_unit(YseSynth* h, int group, unsigned int index, char* buf,
                                              size_t cap);

/** The value parameter `index` starts at, and the lowest and highest it takes.
   Pass NULL for what you do not need. YSE_ERR_INVALID_ARGUMENT, with nothing
   written, when there is no such group or parameter; YSE_ERR_INVALID_HANDLE on
   a NULL synth. */
YSE_C_API YseStatus yse_synth_get_parameter_range(YseSynth* h, int group, unsigned int index,
                                                  float* default_value, float* minimum,
                                                  float* maximum);

/** For a choice, such as a waveform, the number of its values; 0 for any other
   parameter, and when there is no such synth, group or parameter. The value of
   a choice is the index of its label. */
YSE_C_API unsigned int yse_synth_get_parameter_label_count(YseSynth* h, int group,
                                                           unsigned int index);

/** The name of value `label` of a choice, such as "saw", snprintf style. "" and 0
   when there is none. */
YSE_C_API size_t yse_synth_get_parameter_label(YseSynth* h, int group, unsigned int index,
                                               unsigned int label, char* buf, size_t cap);

/** Set a parameter of `group` by name. A value outside its range is brought into
   it, and for a choice it is rounded to the nearest index. All voices of the
   group have it at their next block, the notes that sound included.

   YSE_ERR_INVALID_ARGUMENT, reason in yse_last_error() and nothing changed, when
   there is no such group, its voices have no parameter with this name, or
   `value` is not a finite number. YSE_ERR_INVALID_HANDLE on a NULL synth. */
YSE_C_API YseStatus yse_synth_set_parameter(YseSynth* h, int group, const char* name, float value);

/** The current value of a parameter. yse_synth_va_set_* changes the same values,
   and does not keep them within the range. YSE_ERR_INVALID_ARGUMENT, with `value`
   untouched, when there is no such group or parameter; YSE_ERR_INVALID_HANDLE
   on a NULL synth. */
YSE_C_API YseStatus yse_synth_get_parameter(YseSynth* h, int group, const char* name, float* value);

/* ─── wavetables of YSE_VOICE_WAVETABLE (issue #1598) ─────────────────────── */

/** Give an oscillator of a YSE_VOICE_WAVETABLE group the wavetable of a sound file:
   WAV, FLAC or another format the engine reads. Mirrors
   YSE::SYNTH::wavetableParams::loadWavetable. `oscillator` is 0 or 1, for the
   parameters osc1_* and osc2_*.

   The left channel is used, up to 256 frames. A `clm ` chunk, which other
   synthesizers write, gives the length of a frame. Without one a file of up to 4096
   samples is one frame, and a longer one is cut in frames of 2048.

   All voices of the group get it. Notes may sound: they go on with the old wavetable
   and fade to the new one within a few blocks. It reads the file and calculates
   before it returns, so not from the audio callback.

   YSE_ERR_FILE_NOT_FOUND for a file that cannot be read or has no wavetable, reason
   in yse_last_error(); the old wavetable then stays. YSE_ERR_INVALID_ARGUMENT for a
   NULL path, a group that does not exist or has other voices, or no such oscillator.
   YSE_ERR_INVALID_HANDLE on a NULL synth. */
YSE_C_API YseStatus yse_synth_load_wavetable_file(YseSynth* h, int group, int oscillator,
                                                  const char* path);

/** The same, with a wavetable from memory: `count` samples, with the frames one after
   the other. `frame_length` is 4 to 8192 samples, or 0 for the rule above. Samples
   after the last whole frame are left out. They are copied.

   YSE_ERR_INVALID_ARGUMENT, with the old wavetable in place, also for NULL samples,
   for less than one frame or more than 256, and for a sample that is not a finite
   number. */
YSE_C_API YseStatus yse_synth_load_wavetable(YseSynth* h, int group, int oscillator,
                                             const float* samples, size_t count,
                                             unsigned int frame_length);

/* ─── the recording of YSE_VOICE_GRANULAR (issue #1601) ───────────────────── */

/** Let the voices of a YSE_VOICE_GRANULAR group play `buffer`; until then they are
   silent. NULL makes them silent again. Mirrors
   YSE::SYNTH::granularParams::setBuffer.

   Notes may sound: they go on in the new buffer at the same place, with a short fade.
   The group keeps a share of the buffer, so the handle may be destroyed right after
   this call. It allocates and locks, so not from the audio callback.

   YSE_ERR_INVALID_ARGUMENT, reason in yse_last_error(), for a group that does not
   exist or has other voices. YSE_ERR_INVALID_HANDLE on a NULL synth. */
YSE_C_API YseStatus yse_synth_set_sample_buffer(YseSynth* h, int group, YseDspSampleBuffer* buffer);

/** ─── VA patch parameters (issue #178) ─────────────────────────────────────
   Steer the synth's VA patch (established by yse_synth_add_voices_va). Every
   value is a glitch-free atomic read on the audio thread, so these are safe to
   call while voices play. All are null-safe no-ops on a NULL handle or a synth
   with no VA group. `osc` is the oscillator index 0..2 (out-of-range ignored).
   Times are in seconds; sustains and normalised depths in [0, 1] unless noted. */
YSE_C_API void yse_synth_va_set_osc_wave(YseSynth* h, int osc, YseVaWaveform wave);
YSE_C_API void yse_synth_va_set_osc_detune(YseSynth* h, int osc, float semitones);
YSE_C_API void yse_synth_va_set_osc_level(YseSynth* h, int osc, float level);
YSE_C_API void yse_synth_va_set_osc_pulse_width(YseSynth* h, int osc, float width);
YSE_C_API void yse_synth_va_set_wavetable_position(YseSynth* h, float position);
YSE_C_API void yse_synth_va_set_cutoff(YseSynth* h, float hz);
YSE_C_API void yse_synth_va_set_resonance(YseSynth* h, float resonance);
YSE_C_API void yse_synth_va_set_key_tracking(YseSynth* h, float amount);
YSE_C_API void yse_synth_va_set_filter_env_amount(YseSynth* h, float octaves);
YSE_C_API void yse_synth_va_set_filter_vel_amount(YseSynth* h, float octaves);
YSE_C_API void yse_synth_va_set_amp_attack(YseSynth* h, float seconds);
YSE_C_API void yse_synth_va_set_amp_decay(YseSynth* h, float seconds);
YSE_C_API void yse_synth_va_set_amp_sustain(YseSynth* h, float level);
YSE_C_API void yse_synth_va_set_amp_release(YseSynth* h, float seconds);
YSE_C_API void yse_synth_va_set_amp_vel_amount(YseSynth* h, float amount);
YSE_C_API void yse_synth_va_set_filter_attack(YseSynth* h, float seconds);
YSE_C_API void yse_synth_va_set_filter_decay(YseSynth* h, float seconds);
YSE_C_API void yse_synth_va_set_filter_sustain(YseSynth* h, float level);
YSE_C_API void yse_synth_va_set_filter_release(YseSynth* h, float seconds);
YSE_C_API void yse_synth_va_set_lfo_type(YseSynth* h, YseLfoType type);
YSE_C_API void yse_synth_va_set_lfo_rate(YseSynth* h, float hz);
YSE_C_API void yse_synth_va_set_lfo_to_pitch(YseSynth* h, float semitones);
YSE_C_API void yse_synth_va_set_lfo_to_cutoff(YseSynth* h, float octaves);
YSE_C_API void yse_synth_va_set_lfo_to_wavetable(YseSynth* h, float amount);
YSE_C_API void yse_synth_va_set_gain(YseSynth* h, float gain);

/** Install a single-cycle waveform into the VA wavetable morph bank at `slot`
   (used by YSE_VA_WAVETABLE mode). `cycle` points to `length` normalised
   samples (one period). SETUP-THREAD only — this reshapes table storage; call
   before the synth is played, not while voices render. Null-safe no-op on a
   NULL handle / cycle, an empty length, or a synth with no VA group. */
YSE_C_API void yse_synth_va_load_wavetable(YseSynth* h, int slot, const float* cycle,
                                           size_t length);

/* ─── FM patch (issue #178) ────────────────────────────────────────────────
   Author the synth's FM patch (established by yse_synth_add_voices_fm). Edits
   take effect on the NEXT note-on (the FM core bakes operator state at key-
   down), so these are not glitch-free mid-note. All are null-safe no-ops on a
   NULL handle or a synth with no FM group. */

/** Copy patch `index` from a DX7 bank (imported via yse_dx7_import_sysex) into
   the synth's FM patch — the way to reach the full 155-parameter DX7 voice from
   C. The patch is copied, so `bank` may be destroyed afterwards.
   YSE_ERR_INVALID_ARGUMENT for a NULL / destroyed bank or an out-of-range
   index; YSE_ERR_INVALID_HANDLE for a NULL synth or one with no FM group. */
YSE_C_API YseStatus yse_synth_fm_set_patch(YseSynth* h, YseDx7Bank* bank, int index);

/** Headline global params (DX7 ranges; clamped defensively engine-side). */
YSE_C_API void yse_synth_fm_set_algorithm(YseSynth* h, int algorithm); /**< 0..31 */
YSE_C_API void yse_synth_fm_set_feedback(YseSynth* h, int feedback); /**< 0..7  */
YSE_C_API void yse_synth_fm_set_transpose(YseSynth* h, int transpose); /**< 0..48, 24 = none */
YSE_C_API void yse_synth_fm_set_lfo_speed(YseSynth* h, int speed); /**< 0..99 */
YSE_C_API void yse_synth_fm_set_lfo_delay(YseSynth* h, int delay); /**< 0..99 */
YSE_C_API void yse_synth_fm_set_lfo_waveform(YseSynth* h, int waveform); /**< 0..5  */
YSE_C_API void yse_synth_fm_set_lfo_pitch_mod_depth(YseSynth* h, int depth); /**< 0..99 */
YSE_C_API void yse_synth_fm_set_lfo_amp_mod_depth(YseSynth* h, int depth); /**< 0..99 */
YSE_C_API void yse_synth_fm_set_pitch_mod_sens(YseSynth* h, int sensitivity); /**< 0..7 */

/** Headline per-operator params. `op` is the operator index 0..5 (OP1..OP6);
   out-of-range is ignored. */
YSE_C_API void yse_synth_fm_set_op_output_level(YseSynth* h, int op, int level); /**< 0..99 */
YSE_C_API void yse_synth_fm_set_op_freq_coarse(YseSynth* h, int op, int coarse); /**< 0..31 */
YSE_C_API void yse_synth_fm_set_op_freq_fine(YseSynth* h, int op, int fine); /**< 0..99 */
YSE_C_API void yse_synth_fm_set_op_detune(YseSynth* h, int op,
                                          int detune); /**< 0..14, 7 = centre */
YSE_C_API void yse_synth_fm_set_op_osc_mode(YseSynth* h, int op, int mode); /**< 0 ratio, 1 fixed */
YSE_C_API void yse_synth_fm_set_op_enabled(YseSynth* h, int op, int enabled); /**< 0/1 */

/** Total number of allocated (cloned) voices across every group. Zero until
   the synth is attached and the setup pool finishes cloning; poll it to know
   the synth is playable. */
YSE_C_API int yse_synth_get_num_voices(YseSynth* h);

/* ─── notes and control ───────────────────────────────────────────────── */

/** Start / release a note. velocity is normalised to [0, 1].
   While the synth's sound is paused, stopped, virtual or not started yet, or the
   engine is paused, no note starts. When the sound renders again, the notes that a
   key or a pedal still holds start; those released meanwhile are not heard. Notes
   sent before the voices are set up are all heard (issue #1502). */
YSE_C_API void yse_synth_note_on(YseSynth* h, int channel, int note_number, float velocity);
YSE_C_API void yse_synth_note_off(YseSynth* h, int channel, int note_number, float velocity);

/** Start / release a note described by a YseNote (see yse_music.h), mirroring
   synth::noteOn/noteOff(const MUSIC::note&) (issue #909): the note's channel
   is the channel, its pitch rounded to the nearest integer is the note number,
   and its volume is the velocity. The note is read, not retained. A NULL
   synth or note is a no-op. */
YSE_C_API void yse_synth_note_on_note(YseSynth* h, const YseNote* note);
YSE_C_API void yse_synth_note_off_note(YseSynth* h, const YseNote* note);

/** Release every held note on `channel` (0 = all channels). A bulk note-off:
   voices enter their normal release, they are not cut. It also releases the notes
   that a pedal holds; controller 123 does not. */
YSE_C_API void yse_synth_all_notes_off(YseSynth* h, int channel);

/** Bend every voice on `channel`. value is normalised to [-1, 1] (0 = centre).
   yse_synth_pitch_bend_range sets how far that is. */
YSE_C_API void yse_synth_pitch_wheel(YseSynth* h, int channel, float value);

/** Send a control-change. value is normalised to [0, 1]. The voices on the
   channel read it: a sampled instrument reacts to the controllers it lists
   (yse_sfz_get_controller_number). CC 64 / 66 / 67 also act as the sustain /
   sostenuto / soft pedals. From 120 up they are the channel mode messages of
   MIDI, whatever their value: 120 stops every note on the channel with a fade of
   5 ms, 121 puts the pitch wheel, the pressure, the pedals and most controllers
   back to rest, and 123 to 127 lift every key, while a pedal that is down keeps
   its notes (issue #1619). synth::controller in the C++ API has the details. */
YSE_C_API void yse_synth_controller(YseSynth* h, int channel, int number, float value);

/** Apply aftertouch pressure, normalised to [0, 1]. note_number == -1 is
   channel-wide; otherwise only the voice(s) sounding that note receive it. A
   new note starts at the channel's last channel-wide value, 0 by default. */
YSE_C_API void yse_synth_aftertouch(YseSynth* h, int channel, int note_number, float value);

/** Pedals (down is a boolean: non-zero = down). */
YSE_C_API void yse_synth_sustain(YseSynth* h, int channel, int down);
YSE_C_API void yse_synth_sostenuto(YseSynth* h, int channel, int down);
YSE_C_API void yse_synth_soft_pedal(YseSynth* h, int channel, int down);

/** Legato mode for sampled instruments (on is a boolean), off by default. While
   it is on, a note that starts while another one of the same instrument is held
   on its channel, by its key or by a pedal, takes over from it: it skips the
   attack, that is the first `offset` seconds of its recording and the attack of
   its envelope, and the two crossfade over `crossfade` seconds. With a `glide`
   above 0 the new note slides from the old pitch to its own in that many seconds.
   Each channel then plays one line, and the pool needs a voice for both notes of
   a crossfade. Typical values are 0.1, 0.05 and 0; they are held within
   0..10, 0.005..10 and 0..10. It counts for the notes that start after the call.
   Only sampler voices (yse_synth_add_voices_sampler / _ex) react to it (issue
   #1474). */
YSE_C_API void yse_synth_legato(YseSynth* h, int on, float offset, float crossfade, float glide);

/** Play one note at a time, as a bass or a lead does. Off by default. Each voice
   group then plays one line per channel: a new note takes over the voice of the
   one before, and so its position, and the envelopes go on from the level they
   have. With YSE_SYNTH_MONO_RETRIGGER each note restarts them; with
   YSE_SYNTH_MONO_LEGATO only the pitch moves while another key is down. With
   several keys down `priority` says which one sounds, also when that key goes up
   and the line goes back to one of the others. A pedal keeps the note that
   sounds. It counts for the notes that start after the call, for every voice
   type. A sampled note cannot take over the voice of another key: the old one is
   released, or slurred while yse_synth_legato is on, and the new one takes
   another voice of the group. A mode or priority that does not exist is ignored
   (issue #1588). */
YSE_C_API void yse_synth_mono(YseSynth* h, YseSynthMonoMode mode, YseSynthNotePriority priority);

/** Slide to the pitch of each note from that of the one before it on its channel,
   in `seconds` (0..10; 0 is off, the default), whatever the interval: a straight
   line in semitones. It starts from the pitch of that moment, and the first note
   does not slide. With YSE_SYNTH_GLIDE_HELD only a note slides that starts while
   another is held, by its key or by a pedal. It counts for the notes that start
   after the call, for every voice type but the sampler, which has the `glide` of
   yse_synth_legato. A mode that does not exist is ignored (issue #1588). */
YSE_C_API void yse_synth_glide(YseSynth* h, float seconds, YseSynthGlideMode mode);

/** How far a full turn of the pitch wheel bends on `channel` (1..16, others are
   ignored), in semitones, held within 0..96. MIDI sets the same with registered
   parameter 0. A channel that got no range bends as each voice type does by
   itself: 3 semitones for FM, bend_up and bend_down of the instrument for a
   sampler, 2 for the others. In an MPE zone the range of one member channel is that
   of all of them, and yse_synth_mpe sets both ranges: call this after it (issue
   #1591). */
YSE_C_API void yse_synth_pitch_bend_range(YseSynth* h, int channel, float semitones);

/** Play from an MPE keyboard (MIDI Polyphonic Expression), which sends each note on
   a channel of its own, so that it bends and sounds on its own. Off by default. The
   lower zone has master channel 1 and `lower_members` member channels from 2 up, the
   upper zone master 16 and `upper_members` from 15 down. Both are held within 0..15,
   where 0 is no zone; two zones have 14 members together, and the lower one goes
   first. For a keyboard that uses all channels: 15, 0.
   In a zone the pitch wheel of a member bends its note by 48 semitones and that of
   the master bends all notes by 2 more, pressure is the highest of both, and
   controller 74 is the timbre of the note. The other controllers, the pedals and
   yse_synth_all_notes_off on the master count for the whole zone. A voice group on
   channel 0 plays all zones, one on a master channel plays that zone. Once it is on,
   MIDI can change the zones with the MPE configuration message, which the synth
   ignores while it is off. Notes on channels that enter or leave a zone are released
   (issue #1591). */
YSE_C_API void yse_synth_mpe(YseSynth* h, int lower_members, int upper_members);

/** Install (or clear, with NULL) the audio-thread note-rewrite hook. The
   engine stores the hook atomically; passing NULL disables the hook.
   The callback is always invoked through its own YseSynthNoteCallback
   signature (note_on is a full int, 0 or 1) via an internal trampoline.
   At most 256 DISTINCT callback functions can be installed per process
   (synths sharing one callback share a trampoline); past that the call
   leaves the previous hook installed and sets yse_last_error().
   See the YseSynthNoteCallback contract above. */
YSE_C_API void yse_synth_set_note_callback(YseSynth* h, YseSynthNoteCallback cb);

/* ─── attachment ──────────────────────────────────────────────────────── */

/** Render this synth behind `sound`, which supplies the single 3D position,
   channel routing and master play/stop intent (mirrors the C++
   YSE::sound::create(synth&, channel*, volume)). Build the synth's voices
   with yse_synth_add_voices_* (and pick a position handler) before calling
   this: the attach seals both. `channel` may be NULL for
   the master channel. volume is a linear gain.

   Lifetime: the synth must outlive the sound — destroy the sound before the
   synth. Returns YseStatus; on failure (e.g. the sound could not be created)
   yse_last_error() is set. A `channel` that is not valid gives
   YSE_ERR_INVALID_ARGUMENT, as in yse_sound_load_file(), and seals nothing. */
YSE_C_API YseStatus yse_synth_attach_to_sound(YseSynth* h, YseSound* sound, YseChannel* channel,
                                              float volume);

/** ─── per-note 3D positioning (issue #171) ────────────────────────────────

   Configuration for yse_synth_set_position_handler. One flat, ffigen-friendly
   struct covering every built-in handler; only the fields belonging to the
   selected kind are read. Pass NULL to take the engine's defaults for that
   kind. Mirrors the chainable setters on YSE::SYNTH::staticHandler /
   randomSpreadHandler / orbitHandler. All positions are in the same coordinate
   frame as a sound position. */
typedef struct YseSynthPositionParams {
  /** YSE_POSITION_HANDLER_STATIC — the single fixed position. */
  float static_x;
  float static_y;
  float static_z;

  /** YSE_POSITION_HANDLER_RANDOM_SPREAD */
  float spread_radius; /**< radius of the scatter sphere around the centre */
  unsigned int spread_seed; /**< base RNG seed (a given seed reproduces the scatter) */

  /** YSE_POSITION_HANDLER_ORBIT */
  float orbit_radius; /**< base orbit radius */
  float orbit_velocity_radius; /**< extra radius added at full velocity */
  float orbit_aftertouch_widen; /**< fraction of extra radius at full aftertouch */
  float orbit_rate; /**< orbit angular speed, radians per second */
  float orbit_height; /**< vertical offset of the orbit plane */
  float orbit_release_slow; /**< rate multiplier once the note is released */
} YseSynthPositionParams;

/** Attach one of the built-in per-note position handlers, giving every voice its
   own 3D position and movement (mirrors YSE::synth::positionHandler with a
   shipped handler prototype). `kind` selects the handler; `params` configures
   it (NULL = engine defaults for that kind). The handle keeps the prototype
   alive; the engine clones it once per voice slot on the setup pool.

   Must be called BEFORE yse_synth_attach_to_sound() — like add-voices, a
   handler swap on an attached synth returns YSE_ERR_GENERIC and keeps the
   existing handler (issue #1336). Returns YSE_ERR_INVALID_ARGUMENT for an
   unknown `kind`; yse_last_error() is set on failure.

   Custom C-side handlers (subclassing YSE::SYNTH::positionHandler from C) are
   DEFERRED — the hooks run on the AUDIO THREAD, the same callback-plumbing gap
   that keeps custom dspVoice / dspSourceObject unwrapped (see yse_dsp.h and the
   scope note at the top of this header). Only the built-ins are reachable. */
YSE_C_API YseStatus yse_synth_set_position_handler(YseSynth* h, YseSynthPositionHandler kind,
                                                   const YseSynthPositionParams* params);

/** Update a shared handler parameter at runtime (message-based, RT-safe). All of
   the synth's live handlers read the block next audio block, so this steers the
   swarm / spread centre from the control thread. `index` is a
   YseSynthHandlerParam (0..2 = centre X / Y / Z); out-of-range indices are
   ignored engine-side. A bounded, allocation-free message — safe to call every
   control tick. */
YSE_C_API void yse_synth_handler_param(YseSynth* h, int index, float value);

/** Imperatively place the voice(s) sounding `note_number` on `channel` at
   (x, y, z) — app-driven trajectories (mirrors YSE::synth::notePosition). A
   bounded, allocation-free message. When a handler is attached it re-steers the
   voice next block, so this is primarily for the no-handler case. Right after
   yse_synth_note_on() it sets where the note starts. */
YSE_C_API void yse_synth_note_position(YseSynth* h, int channel, int note_number, float x, float y,
                                       float z);

/** Best-effort snapshot of the current position of a voice sounding
   (channel, note_number); writes the origin (0, 0, 0) if none is sounding
   (mirrors YSE::synth::getVoicePosition, intended for tests / metering). Any of
   the out pointers may be NULL. This is a single snapshot, not a per-note
   readback stream. On a NULL synth handle it writes the origin. */
YSE_C_API void yse_synth_get_voice_position(YseSynth* h, int channel, int note_number, float* x,
                                            float* y, float* z);

#ifdef __cplusplus
}
#endif

#endif
