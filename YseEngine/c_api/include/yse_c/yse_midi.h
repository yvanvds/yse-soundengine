/**
  @file
  yse_midi.h — MIDI file playback + MIDI device output + MIDI device input
               + midiNote helper.
  C ABI mirror of YseEngine/midi/{midifile,midiNote,device}.hpp.

  MIDI device input and output are Windows/Linux-only upstream
  (RtMidi-backed). Querying device counts/names lives in yse_system.h
  (yse_system_num_midi_{in,out}_devices, yse_system_midi_{in,out}_device_name).

  ── MIDI CHANNEL NUMBERING: TWO BASES IN THIS API ──
  The wire-level functions here count channels from ZERO: yse_midi_out_*
  takes 0..15 (the YSE::MIDI::M_CHANNEL indexing; out-of-range values are
  clamped), and the parsed input callback reports the raw 0..15 nibble.
  The musical layer counts from ONE: yse_synth_* (yse_synth.h), clip events
  (yse_clip.h) and the `channel_filter` of yse_midi_in_connect_synth take
  1..16; on the synth calls and the filter, 0 means omni / every channel.
  So MIDI channel 1 is 0 on a yse_midi_out_* call and 1 on a synth or clip
  call — and a 0 passed to a synth is not channel 1 but all of them.
  Convert with +1 / -1 at the boundary. (A clip bound to a MIDI output
  does that conversion itself: its events stay 1..16.)

  Pitches are 0..127 raw MIDI note numbers.

  Input callbacks fire on RtMidi's internal input thread. They MUST return
  quickly and MUST NOT block on I/O. The raw-bytes callback receives a
  malloc-allocated buffer that ownership transfers to the receiver — release
  it with yse_midi_in_free_message when finished. The parsed callback uses
  scalar arguments and transfers no ownership. The pre-decode of a parsed
  message takes the status nibble (bytes[0] & 0xF0) and channel nibble
  (bytes[0] & 0x0F); 1- and 2-byte messages report missing data bytes as 0.
*/

#ifndef YSE_C_MIDI_H_INCLUDED
#define YSE_C_MIDI_H_INCLUDED

#include "yse_common.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifndef YSE_C_HANDLE_YseMidiFile
#define YSE_C_HANDLE_YseMidiFile
/** Owned — release with yse_midi_file_destroy. */
typedef struct YseMidiFile YseMidiFile;
#endif
#ifndef YSE_C_HANDLE_YseMidiOut
#define YSE_C_HANDLE_YseMidiOut
/** Owned — release with yse_midi_out_destroy. */
typedef struct YseMidiOut YseMidiOut;
#endif
#ifndef YSE_C_HANDLE_YseMidiIn
#define YSE_C_HANDLE_YseMidiIn
/** Owned — release with yse_midi_in_destroy. */
typedef struct YseMidiIn YseMidiIn;
#endif
#ifndef YSE_C_HANDLE_YseMidiNote
#define YSE_C_HANDLE_YseMidiNote
/** Owned — release with yse_midi_note_destroy. */
typedef struct YseMidiNote YseMidiNote;
#endif
#ifndef YSE_C_HANDLE_YseSynth
#define YSE_C_HANDLE_YseSynth
/** Opaque synth handle (defined in yse_synth.h) — target of
   yse_midi_file_connect_synth / yse_midi_in_connect_synth. */
typedef struct YseSynth YseSynth;
#endif

/* ─── standard MIDI file playback ─────────────────────────────────── */

YSE_C_API YseMidiFile* yse_midi_file_create(void);
/** Destroy the file and stop its playback. Waits for the audio thread to finish
   the block it is playing from this file, if any: once this returns, the file no
   longer uses any connected synth, so they may be destroyed (issue #1440). The
   notes the file was sounding in them are released on the next block, as
   yse_midi_file_stop would (issue #1442). This is a control-thread call; do not
   call it from the audio thread. */
YSE_C_API void yse_midi_file_destroy(YseMidiFile* f);
YSE_C_API YseStatus yse_midi_file_load(YseMidiFile* f, const char* filename);
YSE_C_API void yse_midi_file_play(YseMidiFile* f);
YSE_C_API void yse_midi_file_pause(YseMidiFile* f);
YSE_C_API void yse_midi_file_stop(YseMidiFile* f);

/** Route this file's playback into a synth (issue #372, mirrors
   YSE::MIDI::file::connect). While the file plays, every note / controller /
   pitch-bend event it contains is delivered to `synth` block-accurately on the
   audio thread; may be called for several synths (up to a small fixed cap) to
   drive them together. Calling it again for an already-connected synth is a
   no-op. `synth` is the opaque handle from yse_synth_create; a NULL file or a
   NULL / never-created synth is a no-op. connect only records the pointer in the
   file's lock-free synth table, so no loaded file or active playback is required
   here. The synth must outlive the connection — disconnect it (or destroy this
   file) before destroying the synth. This is a control-thread call; do not call
   it from the audio thread. */
YSE_C_API void yse_midi_file_connect_synth(YseMidiFile* f, YseSynth* synth);

/** Stop routing this file's playback into `synth` (issue #372). Safe to call for
   a synth that was never connected. Waits for the audio thread to finish the
   block it is playing from this file, if any: once this returns, the file no
   longer uses the synth, so it may be destroyed (issue #1436). The notes the
   file was sounding in it are released on the next block, as yse_midi_file_stop
   would (issue #1442). This is a control-thread call; do not call it from the
   audio thread. */
YSE_C_API void yse_midi_file_disconnect_synth(YseMidiFile* f, YseSynth* synth);

/* ─── MIDI device output ──────────────────────────────────────────── */

YSE_C_API YseMidiOut* yse_midi_out_create(void);
YSE_C_API void yse_midi_out_destroy(YseMidiOut* m);

/** Open the MIDI output device at index `port` (mirrors YSE::midiOut::create).
   Handles that open the same index share one device port. Calling this again
   gives the previous port back.

   On PipeWire's JACK the first messages sent right after this returns can be
   lost, with no error (issue #1517): PipeWire lists the connection before it
   carries anything, and JACK has no call that says when it does. Before sending
   something that must arrive, such as a program change or bank select, wait a
   moment (300 ms was enough on a busy machine), or send it again later. RtMidi
   uses JACK only on Linux, when ALSA lists no ports; ALSA connections carry
   messages at once. */
YSE_C_API void yse_midi_out_open(YseMidiOut* m, unsigned int port);

/** Open a virtual output port of this process's own, called `name`, instead
   of a device (issue #1411, mirrors YSE::midiOut::createVirtual). Other
   applications, and this process's own input ports, see it in their MIDI
   input device lists (yse_system_num_midi_in_devices /
   yse_system_midi_in_device_name) and can open it by index; what this handle
   sends reaches whoever has. The listed name contains `name`; on ALSA it is
   "<name>:<name> <client>:<port>". Each call opens a new port and gives back
   the one open before; yse_midi_out_open and yse_midi_out_destroy give it
   back like a device port.

   Returns YSE_OK when the port is open; YSE_ERR_INVALID_HANDLE for a NULL
   handle; YSE_ERR_INVALID_ARGUMENT for a NULL or empty name;
   YSE_ERR_UNSUPPORTED where the MIDI backend has no virtual ports (RtMidi has
   them on ALSA, JACK and CoreMIDI, not on Windows MM) or the build has no
   MIDI device support; YSE_ERR_MIDI when the backend refused the port (no
   ALSA sequencer, for one). On failure no port is open. */
YSE_C_API YseStatus yse_midi_out_open_virtual(YseMidiOut* m, const char* name);

YSE_C_API void yse_midi_out_note_on(YseMidiOut* m, int channel, int pitch, int velocity);
YSE_C_API void yse_midi_out_note_off(YseMidiOut* m, int channel, int pitch, int velocity);
YSE_C_API void yse_midi_out_poly_pressure(YseMidiOut* m, int channel, int pitch, int value);
YSE_C_API void yse_midi_out_channel_pressure(YseMidiOut* m, int channel, int value);
YSE_C_API void yse_midi_out_program_change(YseMidiOut* m, int channel, int value);
YSE_C_API void yse_midi_out_control_change(YseMidiOut* m, int channel, int controller, int value);

YSE_C_API void yse_midi_out_all_notes_off_channel(YseMidiOut* m, int channel);
YSE_C_API void yse_midi_out_all_notes_off(YseMidiOut* m);
YSE_C_API void yse_midi_out_reset_channel(YseMidiOut* m, int channel);
YSE_C_API void yse_midi_out_reset(YseMidiOut* m);

YSE_C_API void yse_midi_out_local_control(YseMidiOut* m, int on);
YSE_C_API void yse_midi_out_omni(YseMidiOut* m, int on);
YSE_C_API void yse_midi_out_poly(YseMidiOut* m, int on);

YSE_C_API void yse_midi_out_raw3(YseMidiOut* m, unsigned char a, unsigned char b, unsigned char c);

/** Send `length` bytes from `data` as one message, exactly as given — no
   padding and no truncation (issue #903, mirrors
   YSE::midiOut::Raw(const unsigned char*, size_t)). Use it for two-byte
   messages (program change, channel pressure) and for SysEx. The bytes are
   copied out before the call returns. A NULL handle, NULL data or a zero
   length is a no-op. */
YSE_C_API void yse_midi_out_raw(YseMidiOut* m, const unsigned char* data, size_t length);

/* ─── MIDI device input ───────────────────────────────────────────── */

/** Raw-bytes callback. `bytes` is malloc'd by the engine; the receiver owns
   it and must release with yse_midi_in_free_message. Length is in bytes. */
typedef void(YSE_C_CALLBACK* YseMidiInRawCallback)(double timestamp_sec, unsigned char* bytes,
                                                   size_t len, void* user_data);

/** Parsed callback. status/channel are pre-split from the first byte; data1
   and data2 are zero for messages shorter than 3 bytes. No ownership
   transfer. */
typedef void(YSE_C_CALLBACK* YseMidiInParsedCallback)(double timestamp_sec, unsigned char status,
                                                      unsigned char channel, unsigned char data1,
                                                      unsigned char data2, void* user_data);

YSE_C_API YseMidiIn* yse_midi_in_create(void);
YSE_C_API void yse_midi_in_destroy(YseMidiIn* m);

/** Open the MIDI input device at index `port` (mirrors YSE::midiIn::create).
   On PipeWire's JACK, what the device sends right after this returns can be
   lost, with no error (issue #1517): see yse_midi_out_open. */
YSE_C_API void yse_midi_in_open(YseMidiIn* m, unsigned int port);

/** Open a virtual input port of this process's own, called `name`, instead of
   a device (issue #1411, mirrors YSE::midiIn::createVirtual). Other
   applications, and this process's own output ports (a patch's .midiout
   among them), see it in their MIDI output device lists
   (yse_system_num_midi_out_devices / yse_system_midi_out_device_name) and can
   open it by index; what they send arrives on this handle's callbacks and
   connected synths as from a device. The listed name contains `name`; on
   ALSA it is "<name>:<name> <client>:<port>". Closes the port open before;
   yse_midi_in_close closes it.

   Returns YSE_OK when the port is open; YSE_ERR_INVALID_HANDLE for a NULL
   handle; YSE_ERR_INVALID_ARGUMENT for a NULL or empty name;
   YSE_ERR_UNSUPPORTED where the MIDI backend has no virtual ports (RtMidi has
   them on ALSA, JACK and CoreMIDI, not on Windows MM) or the build has no
   MIDI device support; YSE_ERR_MIDI when the backend refused the port (no
   ALSA sequencer, for one). On failure no port is open. */
YSE_C_API YseStatus yse_midi_in_open_virtual(YseMidiIn* m, const char* name);
YSE_C_API void yse_midi_in_close(YseMidiIn* m);
YSE_C_API int yse_midi_in_is_open(YseMidiIn* m);

/** Register a raw callback. Pass NULL to detach.

   When this replaces or detaches a callback, it first waits for any call into
   the old callback that is in flight on the input thread to return. Once it
   returns, no thread is inside the old callback or about to call it, so the
   host may free the old user_data or close the old callback (e.g. a Dart
   NativeCallable) right away. Calling a setter from inside a callback on the
   same handle does not wait for that call. Do not call a setter while holding
   a lock the callback may take: the wait would deadlock. */
YSE_C_API void yse_midi_in_set_raw_callback(YseMidiIn* m, YseMidiInRawCallback cb, void* user_data);

/** Register a parsed callback. Pass NULL to detach. Gives the same guarantee
   as yse_midi_in_set_raw_callback: once it returns, the old parsed callback is
   neither running nor about to run. */
YSE_C_API void yse_midi_in_set_parsed_callback(YseMidiIn* m, YseMidiInParsedCallback cb,
                                               void* user_data);

/** Release a byte buffer previously delivered to a YseMidiInRawCallback. */
YSE_C_API void yse_midi_in_free_message(unsigned char* bytes);

/** Route incoming device MIDI into a synth (issue #155). Every channel-voice
   message received on the open port is mapped to the synth's normalized note
   API and pushed lock-free onto its inbox, on RtMidi's input thread.
   `channel_filter` is a 1..16 MIDI channel to accept, or 0 for every channel.
   May be called for several synths (up to a small fixed cap); calling it again
   for an already-connected synth just updates its channel filter. The synth
   must outlive the connection — disconnect it (or close/destroy this port)
   before destroying the synth. This is a control-thread call; do not call it
   from the input callbacks. On builds without MIDI device support it no-ops. */
YSE_C_API void yse_midi_in_connect_synth(YseMidiIn* m, YseSynth* synth, int channel_filter);

/** Stop routing incoming device MIDI into `synth` (issue #155). Safe to call for
   a synth that was never connected. Waits for a message being delivered on the
   input thread, callbacks included: once this returns, the port no longer uses
   the synth, so it may be destroyed (issue #1436). Do not call it while holding
   a lock a callback may take. */
YSE_C_API void yse_midi_in_disconnect_synth(YseMidiIn* m, YseSynth* synth);

/** Hand `length` bytes to the patcher's MIDI input objects (.notein, .ctlin,
   .midiin, .sysexin, ...) listening on `port`, as if they had arrived on that
   input port (issue #1247). It is the entry point a real port's input thread
   uses, so the objects decode, filter and emit exactly as they would for
   hardware: the message reaches them on the next audio block that runs their
   patcher. This is the hook a host uses to test or drive a patch's MIDI input
   without a device or a loopback port.

   `port` is the number the objects were given (their `port` argument), 0..7.
   Pass one complete message per call; a SysEx dump may be long and is
   delivered whole or, if it does not fit an object's queue, not at all. A port
   no object listens to accepts the message and drops it.

   Threading: call it from one non-audio thread at a time per port. Each
   object's input queue has a single producer, so the call is refused with
   YSE_ERR_MIDI on a port the engine holds open on a real device, whose input
   thread is already that producer — inject on a port with no device behind it.

   Returns YSE_OK when the message was handed over, YSE_ERR_INVALID_ARGUMENT
   for NULL / empty bytes or a port past 7, and YSE_ERR_MIDI for an open port
   or a build without MIDI device support. */
YSE_C_API YseStatus yse_midi_in_inject(unsigned int port, const unsigned char* bytes,
                                       size_t length);

/* ─── midiNote convenience value ──────────────────────────────────── */

YSE_C_API YseMidiNote* yse_midi_note_create(unsigned char note, unsigned int velocity);
YSE_C_API void yse_midi_note_destroy(YseMidiNote* n);
YSE_C_API void yse_midi_note_set_note(YseMidiNote* n, unsigned char note);
YSE_C_API unsigned char yse_midi_note_get_note(YseMidiNote* n);
YSE_C_API void yse_midi_note_set_velocity(YseMidiNote* n, unsigned char velocity);
YSE_C_API unsigned char yse_midi_note_get_velocity(YseMidiNote* n);

#ifdef __cplusplus
}
#endif

#endif
