#pragma once

#include "../headers/defines.hpp"
#if YSE_ENABLE_MIDI_DEVICE

#include <atomic>
#include <cstddef>
#include <string>
#include <vector>

#include "midiMessage.hpp"
#include "../headers/enums.hpp"
#include "../synth/synth.hpp" // YSE::synth / SYNTH::interfaceObject (device -> synth routing)

/// @cond INTERNAL
class RtMidiIn;
class RtMidiOut;
struct MidiInDispatchTester;
/// @endcond

namespace YSE {

  /// @cond INTERNAL
  namespace MIDI {
    class deviceManager;
  }
  /// @endcond

  /**
   *  @brief MIDI output port.
   *
   *  Open a port with ``create`` (using a device index obtained from
   *  ``System().getMidiOutDeviceName(...)``), then send MIDI messages to it.
   *  The class is non-copyable / non-movable — wrap in a ``unique_ptr`` if
   *  you need transferable ownership.
   *
   *  @note Windows / Linux only — backed by RtMidi.
   */
  class API midiOut {
  public:
    midiOut();

    /** @brief Give the port back. The device closes once nothing else holds
     *         it — another ``midiOut`` on the same index, or a clip connected
     *         to it — and every message already queued for it has been sent
     *         (issue #1407). When the process exits every port closes, so an
     *         object that is destroyed later than that no longer sends. */
    ~midiOut();

    midiOut(const midiOut&) = delete;
    midiOut& operator=(const midiOut&) = delete;
    midiOut(midiOut&&) = delete;
    midiOut& operator=(midiOut&&) = delete;

    /** @brief Open the MIDI device at the given port index.
     *
     *  ``midiOut`` objects that open the same index share one device port.
     *  Calling this again moves the object to the new index and gives the
     *  previous port back.
     *
     *  @note On PipeWire's JACK the first messages sent right after this
     *        returns can be lost, with no error (issue #1517): PipeWire lists
     *        the connection before it carries anything, and JACK has no call
     *        that says when it does. Before sending something that must
     *        arrive, such as a program change or bank select, wait a moment
     *        (300 ms was enough on a busy machine), or send it again later.
     *        RtMidi uses JACK only on Linux, when ALSA lists no ports; ALSA
     *        connections carry messages at once. */
    void create(unsigned int port);

    /** @brief Open a virtual output port of this process's own, called
     *         @p name (issue #1411).
     *
     *  Other applications, and this process's own ``midiIn`` objects, see the
     *  port in their MIDI input device lists and can open it by index; what
     *  this object sends reaches whoever has. On ALSA the port is listed as
     *  ``<name>:<name> <client>:<port>``. Each call opens a new port. Like
     *  ``create``, it gives the previous port back, and the port closes when
     *  this object (and any clip connected to it) lets go of it.
     *
     *  @return ``VP_OPENED``; ``VP_UNSUPPORTED`` on a MIDI backend without
     *          virtual ports (Windows MM); ``VP_FAILED`` when the backend
     *          refused it, with the reason logged. On failure no port is open. */
    MIDI::M_VIRTUAL_PORT createVirtual(const std::string& name);

    /** @brief Send a Note-On message with a typed pitch enum. */
    void NoteOn(MIDI::M_CHANNEL channel, MIDI::M_PITCH pitch, unsigned char velocity);

    /** @brief Send a Note-On message with a raw 0-127 pitch. */
    void NoteOn(MIDI::M_CHANNEL channel, unsigned char pitch, unsigned char velocity);

    /** @brief Send a Note-Off message with a typed pitch enum. */
    void NoteOff(MIDI::M_CHANNEL channel, MIDI::M_PITCH pitch, unsigned char velocity);

    /** @brief Send a Note-Off message with a raw 0-127 pitch. */
    void NoteOff(MIDI::M_CHANNEL channel, unsigned char pitch, unsigned char velocity);

    /** @brief Send a polyphonic key-pressure (aftertouch) message with a typed pitch enum. */
    void PolyPressure(MIDI::M_CHANNEL channel, MIDI::M_PITCH pitch, unsigned char velocity);

    /** @brief Send a polyphonic key-pressure (aftertouch) message with a raw 0-127 pitch. */
    void PolyPressure(MIDI::M_CHANNEL channel, unsigned char pitch, unsigned char velocity);

    /** @brief Send a channel-pressure message. */
    void ChannelPressure(MIDI::M_CHANNEL channel, unsigned char value);

    /** @brief Send a program-change message. */
    void ProgramChange(MIDI::M_CHANNEL channel, unsigned char value);

    /** @brief Send a control-change message. */
    void ControlChange(MIDI::M_CHANNEL channel, unsigned char controller, unsigned char value);

    /** @brief Send All-Notes-Off on a specific channel. */
    void AllNotesOff(MIDI::M_CHANNEL channel);

    /** @brief Send All-Notes-Off on every channel. */
    void AllNotesOff();

    /** @brief Send Reset-All-Controllers on a specific channel. */
    void Reset(MIDI::M_CHANNEL channel);

    /** @brief Send Reset-All-Controllers on every channel. */
    void Reset();

    /** @brief Toggle local-keyboard control on the receiving instrument. */
    void LocalControl(bool on);

    /** @brief Toggle Omni mode (receive on all channels) on the receiving instrument. */
    void Omni(bool on);

    /** @brief Toggle Poly (``true``) or Mono (``false``) mode on the receiving instrument. */
    void Poly(bool on);

    /** @brief Send three raw MIDI bytes. */
    void Raw(unsigned char a, unsigned char b, unsigned char c);

    /** @brief Send a raw MIDI message of exactly @p length bytes.
     *
     *  The length-honest form, and the one every MIDI message that is not
     *  three bytes long needs: a program change is two bytes and a
     *  system-exclusive dump is as many as it takes. Sends nothing when
     *  @p length is 0 or no port is open. Allocation-free — the bytes go
     *  straight to the port. */
    void Raw(const unsigned char* data, std::size_t length);

    /** @brief Send a raw MIDI byte string — every byte of it, whatever its
     *         length.
     *
     *  @note Up to issue #748 this always sent exactly three bytes,
     *        zero-padding a shorter string and truncating a longer one, which
     *        put a spurious third byte on every program change and made a
     *        system-exclusive dump unsendable. It now sends the string it was
     *        given; the three-byte callers in the patcher are unaffected,
     *        their strings being three bytes long. */
    void Raw(const std::string& value);

    /// @cond INTERNAL
    /** Engine-internal (issue #350): the underlying RtMidi port. Owned by the
        MIDI device manager, which keeps it open while this object (or a clip
        connected to it) holds a reference; nullptr until create() has opened
        a port. Used by the clip transport's MIDI-out sink. */
    RtMidiOut* rawPort() const {
      return device;
    }
    /// @endcond

  private:
    bool isPrepared();

    RtMidiOut* device;
  };

  /**
   *  @brief MIDI input port.
   *
   *  Open a port with ``create`` (using a device index obtained from
   *  ``System().getMidiInDeviceName(...)``), register one or both of the
   *  callbacks, then receive MIDI messages as they arrive on the device.
   *  The class is non-copyable / non-movable — wrap in a ``unique_ptr`` if
   *  you need transferable ownership.
   *
   *  Two callback styles are supported, independently. ``RawCallback``
   *  delivers the original byte sequence and is the right choice for
   *  full-protocol coverage (SysEx, clock, song-position). ``ParsedCallback``
   *  pre-decodes the common case (status nibble / channel nibble / two data
   *  bytes) and is the right choice for note-in / CC / pitch-bend handlers
   *  that just need typed fields. Either may be null to disable that path.
   *
   *  @note Callbacks fire on RtMidi's internal input thread. They must
   *        return quickly and may not block on I/O. The raw byte pointer
   *        is valid only for the duration of the call — copy it if you
   *        need to deliver it across threads. The C API exposes a
   *        ``yse_midi_in_*`` mirror that already does that copy for you.
   *  @note The dispatch path is internally decoupled from the registered
   *        host callbacks so that future engine-internal subscribers
   *        (patcher nodes, synth voices) can hook into the same port hub.
   *        See yvanvds/yse-soundengine#52.
   *  @note Windows / Linux only — backed by RtMidi.
   */
  class API midiIn {
  public:
    /** @brief Signature for raw-bytes MIDI input callbacks. */
    using RawCallback = void (*)(double timestampSec, const unsigned char* bytes, std::size_t len,
                                 void* user_data);

    /** @brief Signature for parsed MIDI input callbacks (status / channel / two data bytes). */
    using ParsedCallback = void (*)(double timestampSec, unsigned char status,
                                    unsigned char channel, unsigned char data1, unsigned char data2,
                                    void* user_data);

    midiIn();
    ~midiIn();

    midiIn(const midiIn&) = delete;
    midiIn& operator=(const midiIn&) = delete;
    midiIn(midiIn&&) = delete;
    midiIn& operator=(midiIn&&) = delete;

    /** @brief Open the MIDI input device at the given port index.
     *
     *  @note On PipeWire's JACK, what the device sends right after this
     *        returns can be lost, with no error (issue #1517): see
     *        ``midiOut::create``. */
    void create(unsigned int port);

    /** @brief Open a virtual input port of this process's own, called
     *         @p name, instead of a device (issue #1411).
     *
     *  Other applications, and this process's own ``midiOut`` objects (a
     *  patch's ``.midiout`` among them), see the port in their MIDI output
     *  device lists and can open it by index; what they send arrives here,
     *  through the callbacks and connected synths as from a device. On ALSA
     *  the port is listed as ``<name>:<name> <client>:<port>``. Closes the
     *  port open before, like ``create``.
     *
     *  @return ``VP_OPENED``; ``VP_UNSUPPORTED`` on a MIDI backend without
     *          virtual ports (Windows MM); ``VP_FAILED`` when the backend
     *          refused it, with the reason logged. On failure no port is open. */
    MIDI::M_VIRTUAL_PORT createVirtual(const std::string& name);

    /** @brief Close the currently open port. Safe to call when nothing is open.
     *
     *  Messages can still reach the callbacks and connected synths until this
     *  returns, and none do after. It waits for a callback in flight, so do not
     *  call it from a callback, or while holding a lock the callback may take. */
    void close();

    /** @brief Whether a port is currently open. */
    bool isOpen() const;

    /** @brief Install a raw-bytes callback. Pass ``nullptr`` to detach.
     *
     *  When a callback is replaced or detached, this waits for any call into
     *  it that is in flight on the input thread to return. Once the setter
     *  returns, no thread is inside the old callback or about to call it, so
     *  its ``user_data`` may be freed (issue #1176). Calling a setter from
     *  inside a callback on the same port does not wait for that call. Do not
     *  call it while holding a lock the callback may take. */
    void setRawCallback(RawCallback cb, void* user_data);

    /** @brief Install a parsed callback. Pass ``nullptr`` to detach.
     *
     *  Waits out an in-flight call to the replaced callback the same way
     *  ``setRawCallback`` does. */
    void setParsedCallback(ParsedCallback cb, void* user_data);

    /** @brief Route incoming device MIDI into a synth (issue #155).
     *
     *  Every channel-voice message received on the open port is delivered to
     *  ``synth`` — mapped to the synth's normalized note API and pushed
     *  lock-free onto its inbox, on RtMidi's input thread. ``channelFilter``
     *  is a 1..16 MIDI channel to accept, or 0 for every channel. May be
     *  called for several synths; calling it again for an already-connected
     *  synth just updates its channel filter.
     *
     *  @warning ``synth`` must outlive the connection — ``disconnect`` it (or
     *           close / destroy this port) before destroying the synth. This
     *           is a control-thread call; do not call it from the callbacks. */
    void connect(YSE::synth& synth, int channelFilter = 0);

    /** @brief Stop routing incoming device MIDI into ``synth``.
     *
     *  Waits for a message being delivered on the input thread, callbacks
     *  included. Once this returns, no thread is using ``synth`` through this
     *  port, so it may be destroyed (issue #1436). Do not call it while holding
     *  a lock a callback may take. */
    void disconnect(YSE::synth& synth);

  private:
    // create(), on the backend @p api (an RtMidi::Api) rather than the one the
    // device manager lists: the manager calls this holding its own lock, after
    // reading the index from its list (issue #1445).
    void open(unsigned int port, int api);
    friend class MIDI::deviceManager;

    // RtMidi's setCallback entry point. Forwards to dispatch() so the
    // raw / parsed subscribers are not coupled to the trampoline; this
    // leaves room for future internal subscribers (patcher midiIn node,
    // synth voices) without restructuring the RtMidi wiring.
    static void rtMidiTrampoline(double ts, std::vector<unsigned char>* msg, void* userData);

    // Fan-out point — host callbacks today, additive internal subscribers later.
    void dispatch(double timestampSec, const unsigned char* bytes, std::size_t len);

    RtMidiIn* device;

    // Whether `device` is a virtual port (#1411). RtMidi reports a virtual
    // port as not open, so isOpen() asks this instead.
    bool virtualPort = false;

    // Each host callback and its user_data are published together, as one
    // immutable pair behind one atomic pointer, so a dispatch can never call
    // one install's callback with another install's user_data (issue #917).
    // dispatch() copies both pairs out and calls both callbacks while it
    // holds `readers` raised; a setter frees the pair it replaced, and
    // returns, only once no other thread's dispatch holds `readers` (#1176).
    // close() (#1434) and disconnect() (#1436) wait for the same before they
    // return.
    // See the notes above awaitNoReaders() in device.cpp.
    struct rawPair {
      RawCallback cb;
      void* user_data;
    };
    struct parsedPair {
      ParsedCallback cb;
      void* user_data;
    };
    std::atomic<rawPair*> raw{nullptr};
    std::atomic<parsedPair*> parsed{nullptr};
    std::atomic<unsigned int> readers{0};

    // Blocks until no dispatch() on another thread (or further out on this
    // thread's stack for another port) is between its raise and drop of
    // `readers`. The calling thread's own dispatches of this port are skipped.
    void awaitNoReaders() const;

    // Internal synth subscribers (issue #155). A fixed-size atomic table so
    // connect/disconnect (control thread) never lock and dispatch() (RtMidi
    // input thread) never allocates. `channel` is 0 (all) or a 1..16 filter.
    // This is the "additive internal subscribers" hook the port fan-out was
    // left open for — see the dispatch() comment and yvanvds/yse-soundengine#52.
    static constexpr std::size_t kMaxSynthSubs = 8;
    struct synthSub {
      std::atomic<SYNTH::interfaceObject*> synth{nullptr};
      std::atomic<int> channel{0};
    };
    synthSub synthSubs[kMaxSynthSubs];

    // Test-only access to the private dispatch() path. Driven by
    // Tests/midi/test_midi_in.cpp to verify the parsed-callback nibble
    // split and the raw passthrough without needing an RtMidi virtual
    // port (which is unavailable on Windows).
    friend struct ::MidiInDispatchTester;
  };

} // namespace YSE

#endif