#include "headers/defines.hpp"
#if YSE_ENABLE_MIDI_DEVICE
#include "device.hpp"
#include "RtMidi.h"
#include "midiDeviceManager.h"
#include "synth/synthInterface.hpp"
#include "midi/midiSynthRouting.hpp"
#include "internal/threadName.h"
#include "implementations/logImplementation.h"
#include <memory>
#include <thread>

YSE::midiOut::midiOut() : device(nullptr) {}

YSE::midiOut::~midiOut() {
  if (device == nullptr) return;
  // Issue #1407: this object's reference on the port. The last one closes the
  // device, but only after MIDI::outSender has sent what is queued for it.
  // A destructor is implicitly noexcept and the release takes locks and may
  // allocate a close request, so nothing may escape (issue #414).
  try {
    MIDI::DeviceManager().releaseMidiOutPort(device);
  } catch (...) {
    INTERNAL::EmitNoThrow(E_ERROR, "midiOut destructor swallowed exception");
  }
}

void YSE::midiOut::create(unsigned int port) {
  // Acquire before releasing, so reopening the same index keeps the device
  // open rather than closing and reopening it.
  RtMidiOut* previous = device;
  device = MIDI::DeviceManager().acquireMidiOutPort(port);
  MIDI::DeviceManager().releaseMidiOutPort(previous);
}

YSE::MIDI::M_VIRTUAL_PORT YSE::midiOut::createVirtual(const std::string& name) {
  // Every virtual port is a new one, so there is nothing to keep open across
  // the swap: give the previous port back once the new one is in place.
  MIDI::M_VIRTUAL_PORT result = MIDI::VP_FAILED;
  RtMidiOut* previous = device;
  device = MIDI::DeviceManager().acquireVirtualMidiOutPort(name, result);
  MIDI::DeviceManager().releaseMidiOutPort(previous);
  return result;
}

void YSE::midiOut::NoteOn(MIDI::M_CHANNEL channel, MIDI::M_PITCH pitch, unsigned char velocity) {
  if (isPrepared()) {
    unsigned char message[3];
    message[0] = MIDI::MSG_NOTE_ON + channel;
    message[1] = pitch;
    message[2] = velocity;
    device->sendMessage(message, 3);
  }
}

void YSE::midiOut::NoteOn(MIDI::M_CHANNEL channel, unsigned char pitch, unsigned char velocity) {
  if (isPrepared()) {
    unsigned char message[3];
    message[0] = MIDI::MSG_NOTE_ON + channel;
    message[1] = pitch;
    message[2] = velocity;
    device->sendMessage(message, 3);
  }
}

void YSE::midiOut::NoteOff(MIDI::M_CHANNEL channel, MIDI::M_PITCH pitch, unsigned char velocity) {
  if (isPrepared()) {
    unsigned char message[3];
    message[0] = MIDI::MSG_NOTE_OFF + channel;
    message[1] = pitch;
    message[2] = velocity;
    device->sendMessage(message, 3);
  }
}

void YSE::midiOut::NoteOff(MIDI::M_CHANNEL channel, unsigned char pitch, unsigned char velocity) {
  if (isPrepared()) {
    unsigned char message[3];
    message[0] = MIDI::MSG_NOTE_OFF + channel;
    message[1] = pitch;
    message[2] = velocity;
    device->sendMessage(message, 3);
  }
}

void YSE::midiOut::PolyPressure(MIDI::M_CHANNEL channel, MIDI::M_PITCH pitch,
                                unsigned char velocity) {
  if (isPrepared()) {
    unsigned char message[3];
    message[0] = MIDI::MSG_POLY_AFTERTOUCH + channel;
    message[1] = pitch;
    message[2] = velocity;
    device->sendMessage(message, 3);
  }
}

void YSE::midiOut::PolyPressure(MIDI::M_CHANNEL channel, unsigned char pitch,
                                unsigned char velocity) {
  if (isPrepared()) {
    unsigned char message[3];
    message[0] = MIDI::MSG_POLY_AFTERTOUCH + channel;
    message[1] = pitch;
    message[2] = velocity;
    device->sendMessage(message, 3);
  }
}

void YSE::midiOut::ChannelPressure(MIDI::M_CHANNEL channel, unsigned char value) {
  if (isPrepared()) {
    unsigned char message[3];
    message[0] = MIDI::MSG_CHANNEL_AFTERTOUCH + channel;
    message[1] = value;
    message[2] = 0;
    device->sendMessage(message, 3);
  }
}

void YSE::midiOut::ProgramChange(MIDI::M_CHANNEL channel, unsigned char value) {
  if (isPrepared()) {
    unsigned char message[3];
    message[0] = MIDI::MSG_PROGRAM_CHANGE + channel;
    message[1] = value;
    message[2] = 0;
    device->sendMessage(message, 3);
  }
}

void YSE::midiOut::ControlChange(MIDI::M_CHANNEL channel, unsigned char controller,
                                 unsigned char value) {
  if (isPrepared()) {
    unsigned char message[3];
    message[0] = MIDI::MSG_CONTROL_CHANGE + channel;
    message[1] = controller;
    message[2] = value;
    device->sendMessage(message, 3);
  }
}

void YSE::midiOut::AllNotesOff(MIDI::M_CHANNEL channel) {
  if (isPrepared()) {
    unsigned char message[3];
    message[0] = MIDI::MSG_CONTROL_CHANGE + channel;
    message[1] = MIDI::CC_ALL_NOTES_OFF;
    message[2] = 0;
    device->sendMessage(message, 3);
  }
}

void YSE::midiOut::AllNotesOff() {
  if (isPrepared()) {
    unsigned char message[3];
    message[1] = MIDI::CC_ALL_NOTES_OFF;
    message[2] = 0;

    for (unsigned char i = 0; i < 16; i++) {
      message[0] = MIDI::MSG_CONTROL_CHANGE + i;
      device->sendMessage(message, 3);
    }
  }
}

void YSE::midiOut::Reset(MIDI::M_CHANNEL channel) {
  if (isPrepared()) {
    unsigned char message[3];
    message[0] = MIDI::MSG_CONTROL_CHANGE + channel;
    message[1] = MIDI::CC_RESET_ALL_CONTROLLERS;
    message[2] = 0;
    device->sendMessage(message, 3);
  }
}

void YSE::midiOut::Reset() {
  if (isPrepared()) {
    unsigned char message[3];
    message[1] = MIDI::CC_RESET_ALL_CONTROLLERS;
    message[2] = 0;

    for (unsigned char i = 0; i < 16; i++) {
      message[0] = MIDI::MSG_CONTROL_CHANGE + i;
      device->sendMessage(message, 3);
    }
  }
}

void YSE::midiOut::LocalControl(bool on) {
  if (isPrepared()) {
    unsigned char message[3];
    message[0] = MIDI::MSG_CONTROL_CHANGE;
    message[1] = MIDI::CC_LOCAL_CONTROL;
    message[2] = on ? 127 : 0;
    device->sendMessage(message, 3);
  }
}

void YSE::midiOut::Omni(bool on) {
  if (isPrepared()) {
    unsigned char message[3];
    message[0] = MIDI::MSG_CONTROL_CHANGE;
    message[1] = on ? MIDI::CC_OMNI_MODE_ON : MIDI::CC_OMNI_MODE_OFF;
    message[2] = 0;
    device->sendMessage(message, 3);
  }
}

void YSE::midiOut::Poly(bool on) {
  if (isPrepared()) {
    unsigned char message[3];
    message[0] = MIDI::MSG_CONTROL_CHANGE;
    message[1] = on ? MIDI::CC_POLY_MODE_ON : MIDI::CC_MONO_MODE_ON;
    message[2] = 0;
    device->sendMessage(message, 3);
  }
}

void YSE::midiOut::Raw(unsigned char a, unsigned char b, unsigned char c) {
  if (isPrepared()) {
    unsigned char message[3];
    message[0] = a;
    message[1] = b;
    message[2] = c;
    device->sendMessage(message, 3);
  }
}

void YSE::midiOut::Raw(const unsigned char* data, std::size_t length) {
  // An empty message is not a message: RtMidi reads message[0] to decide what
  // it is looking at, so handing it a zero-length buffer is the one input this
  // must refuse rather than forward.
  if (data == nullptr || length == 0) return;
  if (isPrepared()) {
    device->sendMessage(data, length);
  }
}

void YSE::midiOut::Raw(const std::string& value) {
  // Issue #748: the whole string, not the first three bytes of it. Padding a
  // two-byte program change to three put a byte on the wire the caller never
  // wrote, and cutting a system-exclusive dump to three made it unsendable.
  Raw(reinterpret_cast<const unsigned char*>(value.data()), value.size());
}

bool YSE::midiOut::isPrepared() {
  // The ports close at exit, before a midiOut in a static of the host may be
  // destroyed (issue #1580).
  return device != nullptr && !MIDI::DeviceManager().isShutDown();
}

// ─── midiIn ──────────────────────────────────────────────────────────────────

YSE::midiIn::midiIn() : device(nullptr) {}

YSE::midiIn::~midiIn() {
  // Stop input delivery before freeing the last installed pairs.
  close();
  delete raw.load(std::memory_order_acquire);
  delete parsed.load(std::memory_order_acquire);
}

void YSE::midiIn::create(unsigned int port) {
  // The backend the device list comes from, so the index names the port it
  // names there (issue #1445).
  open(port, MIDI::DeviceManager().backend());
}

void YSE::midiIn::open(unsigned int port, int api) {
  // One RtMidiIn per midiIn instance: RtMidi keeps a single callback per
  // instance, and each midiIn carries its own subscribers — sharing a
  // single RtMidiIn across multiple midiIn objects would lose callbacks.
  close();

  try {
    auto in = std::make_unique<RtMidiIn>(static_cast<RtMidi::Api>(api));
    // Everything the input thread reads is set before openPort() starts it
    // (issue #1434). RtMidi guards none of it with a lock.
    in->setCallback(&rtMidiTrampoline, this);
    // Ignore active-sensing / system-realtime traffic by default — most
    // hosts don't want a torrent of 0xFE messages flooding their queue.
    // Note 4th arg is "ignoreActiveSense", 3rd is "ignoreSysEx",
    // 2nd is "ignoreTime" (timing clock). Match the historical
    // dispatch behaviour of pure host-side MIDI parsers.
    in->ignoreTypes(false, false, true);
    in->openPort(port);
    device = in.release();
  } catch (RtMidiError& error) {
    MIDI::GenerateMidiError(error);
    device = nullptr;
  }
}

YSE::MIDI::M_VIRTUAL_PORT YSE::midiIn::createVirtual(const std::string& name) {
  close();

  std::unique_ptr<RtMidiIn> in;
  try {
    // The client takes the port's name too, so the port is listed as
    // "<name>:<name> ..." on ALSA rather than under RtMidi's default client.
    // On the backend this process lists (issue #1445), so it finds its own
    // port.
    in = std::make_unique<RtMidiIn>(MIDI::DeviceManager().backend(), name);
  } catch (RtMidiError& error) {
    MIDI::GenerateMidiError(error);
    return MIDI::VP_FAILED;
  }
  // Windows MM only warns that it has no virtual ports, so ask the backend
  // rather than wait for an error that never comes.
  if (!MIDI::ApiHasVirtualPorts(in->getCurrentApi())) return MIDI::VP_UNSUPPORTED;

  try {
    // Before the port opens, and with the same filter, as create() does.
    in->setCallback(&rtMidiTrampoline, this);
    in->ignoreTypes(false, false, true);
    in->openVirtualPort(name);
  } catch (RtMidiError& error) {
    MIDI::GenerateMidiError(error);
    return MIDI::VP_FAILED;
  }
  device = in.release();
  virtualPort = true;
  return MIDI::VP_OPENED;
}

void YSE::midiIn::close() {
  if (device == nullptr) return;
  // No cancelCallback() here (issue #1434): it clears the callback with no
  // lock, so an input thread that is still running can call a null pointer.
  // The thread is sure to be gone only once the RtMidiIn is deleted. ALSA and
  // Windows MM end it in closePort(), JACK in its destructor, and a virtual
  // port does not count as open here.
  try {
    if (device->isPortOpen()) {
      device->closePort();
    }
  } catch (RtMidiError& error) {
    MIDI::GenerateMidiError(error);
  }
  delete device;
  device = nullptr;
  virtualPort = false;
  // RtMidi does not join an ALSA input thread that finishes just as the port
  // closes, so nothing would order its last dispatch before the caller frees
  // this object or what the callbacks use. Reading its drop of `readers` does.
  awaitNoReaders();
}

bool YSE::midiIn::isOpen() const {
  return device != nullptr && (virtualPort || device->isPortOpen());
}

// ### One pair, one pointer (issue #917)
//
// The host callbacks and their user_data used to be four separate atomics,
// stored one after the other. A message dispatched between the two stores of
// a re-install could call the old callback with the new user_data. Each
// install now builds an immutable pair and publishes it with one atomic
// exchange, so a dispatch sees either the whole old pair or the whole new one
// — the shape the log bridge got in #902 and the C API raw bridge in #916.
//
// ### Reclaiming the old pair, and waiting out the old callback (#1176)
//
// RtMidi's input thread holds no lock a setter could wait on, so this uses a
// seq_cst reader-count handshake: dispatch() raises `readers`, loads both
// pairs, copies their fields onto its stack, calls the callbacks and only
// then drops `readers`. A setter exchanges the pointer, then waits for
// `readers` to read zero before deleting what it swapped out. Every access is
// seq_cst, so either the setter's read of the counter sees a dispatcher's
// raise (and waits for its drop), or the dispatcher's load of the pair comes
// after the exchange in the single total order and sees the new pair.
//
// Keeping `readers` raised across the callback calls (not just across the
// load, as #916 / #917 had it) is what lets a setter promise that once it
// returns no thread is inside the replaced callback or about to call it, so
// the host may free what that callback points into — the guarantee the log
// bridge gives by holding its sink mutex across the call.
//
// A callback that re-installs from inside itself would then wait on its own
// raise. dispatch() records each port it is dispatching for on a
// thread_local chain of stack frames, and a setter waits only for the
// readers that are not its own thread's frames for this port. The chain
// lives on the dispatcher's stack, so the dispatch path still never
// allocates or locks.

namespace {
  struct dispatchFrame {
    const YSE::midiIn* port;
    dispatchFrame* outer;
  };
  thread_local dispatchFrame* tlsDispatchFrames = nullptr;

  // Raises `readers` and pushes a frame for `port` for the lifetime of the
  // scope; drops both on exit (exception-safe, in case a C++ host callback
  // throws).
  struct dispatchScope {
    std::atomic<unsigned int>& readers;
    dispatchFrame frame;
    dispatchScope(const YSE::midiIn* port, std::atomic<unsigned int>& count)
      : readers(count), frame{port, tlsDispatchFrames} {
      readers.fetch_add(1, std::memory_order_seq_cst);
      tlsDispatchFrames = &frame;
    }
    ~dispatchScope() {
      tlsDispatchFrames = frame.outer;
      readers.fetch_sub(1, std::memory_order_release);
    }
    dispatchScope(const dispatchScope&) = delete;
    dispatchScope& operator=(const dispatchScope&) = delete;
    dispatchScope(dispatchScope&&) = delete;
    dispatchScope& operator=(dispatchScope&&) = delete;
  };

  // How many of `port`'s raised readers belong to the calling thread.
  unsigned int ownReaders(const YSE::midiIn* port) {
    unsigned int n = 0;
    for (const dispatchFrame* f = tlsDispatchFrames; f != nullptr; f = f->outer)
      if (f->port == port) ++n;
    return n;
  }
} // namespace

void YSE::midiIn::awaitNoReaders() const {
  const unsigned int own = ownReaders(this);
  while (readers.load(std::memory_order_seq_cst) > own)
    std::this_thread::yield();
}

void YSE::midiIn::setRawCallback(RawCallback cb, void* user_data) {
  rawPair* next = cb != nullptr ? new rawPair{cb, user_data} : nullptr;
  rawPair* old = raw.exchange(next, std::memory_order_seq_cst);
  if (old == nullptr) return;
  awaitNoReaders();
  delete old;
}

void YSE::midiIn::setParsedCallback(ParsedCallback cb, void* user_data) {
  parsedPair* next = cb != nullptr ? new parsedPair{cb, user_data} : nullptr;
  parsedPair* old = parsed.exchange(next, std::memory_order_seq_cst);
  if (old == nullptr) return;
  awaitNoReaders();
  delete old;
}

void YSE::midiIn::connect(YSE::synth& synth, int channelFilter) {
  // Already connected? Just refresh its channel filter.
  for (auto& sub : synthSubs) {
    if (sub.synth.load(std::memory_order_acquire) == &synth) {
      sub.channel.store(channelFilter, std::memory_order_relaxed);
      return;
    }
  }
  // Claim a free slot. The CAS publishes the pointer with release ordering so
  // the RtMidi thread's acquire-load in dispatch() sees a valid synth.
  for (auto& sub : synthSubs) {
    SYNTH::interfaceObject* expected = nullptr;
    if (sub.synth.compare_exchange_strong(expected, &synth, std::memory_order_acq_rel)) {
      sub.channel.store(channelFilter, std::memory_order_relaxed);
      return;
    }
  }
  // Table full (>kMaxSynthSubs synths on one port) — a rare misconfiguration;
  // ignore rather than grow a table the RtMidi thread reads lock-free.
}

void YSE::midiIn::disconnect(YSE::synth& synth) {
  for (auto& sub : synthSubs) {
    if (sub.synth.load(std::memory_order_acquire) == &synth) {
      sub.channel.store(0, std::memory_order_relaxed); // reset filter for reuse
      // Issue #1436: the host may destroy the synth once this returns, so wait
      // for a dispatch that loaded the pointer before it was cleared.
      sub.synth.store(nullptr, std::memory_order_seq_cst);
      awaitNoReaders();
      return;
    }
  }
}

void YSE::midiIn::rtMidiTrampoline(double ts, std::vector<unsigned char>* msg, void* userData) {
  // Name the MIDI driver's input thread, once per thread (issue #1259).
  INTERNAL::nameForeignThreadOnce(INTERNAL::MIDI_IN_THREAD_NAME);
  if (msg == nullptr || msg->empty() || userData == nullptr) return;
  auto* self = static_cast<midiIn*>(userData);
  self->dispatch(ts, msg->data(), msg->size());
}

void YSE::midiIn::dispatch(double timestampSec, const unsigned char* bytes, std::size_t len) {
  // Zero-length payloads can't be interpreted at any level; the trampoline
  // already short-circuits these but guard defensively in case dispatch()
  // is reached via another path.
  if (bytes == nullptr || len == 0) return;

  // Raw subscriber sees the byte pointer as-is; ownership stays with the
  // RtMidi vector that survives the call. Consumers that need to forward
  // across threads must copy (the C API bridge already does).
  //
  // Both host pairs are copied out, and both callbacks run, with `readers`
  // raised (issues #917, #1176 — see the notes above awaitNoReaders()). It
  // stays raised for the synths below too: close() relies on it for everything
  // a dispatch reads from this object (issue #1434), and disconnect() for the
  // synth it lets go of (issue #1436).
  const dispatchScope scope(this, readers);
  const rawPair* rp = raw.load(std::memory_order_seq_cst);
  const parsedPair* pp = parsed.load(std::memory_order_seq_cst);
  const RawCallback rcb = rp != nullptr ? rp->cb : nullptr;
  void* const rawUser = rp != nullptr ? rp->user_data : nullptr;
  const ParsedCallback pcb = pp != nullptr ? pp->cb : nullptr;
  void* const parsedUser = pp != nullptr ? pp->user_data : nullptr;

  if (rcb != nullptr) {
    rcb(timestampSec, bytes, len, rawUser);
  }

  // Parsed subscriber wants the typed nibbles. For 1- and 2-byte messages
  // (real-time clock, channel pressure, program change) the missing data
  // bytes are reported as zero.
  if (pcb != nullptr) {
    const unsigned char status = static_cast<unsigned char>(bytes[0] & 0xF0);
    const unsigned char channel = static_cast<unsigned char>(bytes[0] & 0x0F);
    const unsigned char data1 = len > 1 ? bytes[1] : 0;
    const unsigned char data2 = len > 2 ? bytes[2] : 0;
    pcb(timestampSec, status, channel, data1, data2, parsedUser);
  }

  // Internal synth subscribers (issue #155). This is the additive fan-out the
  // port hub was left open for: route every channel-voice message to each
  // connected synth whose channel filter matches. Each routed call maps raw
  // MIDI onto the synth's normalized note API and lock-free try_pushes onto its
  // inbox — safe to run here on RtMidi's input thread.
  const unsigned char statusNibble = static_cast<unsigned char>(bytes[0] & 0xF0);
  if (MIDI::isChannelVoiceStatus(statusNibble)) {
    const unsigned char channelNibble = static_cast<unsigned char>(bytes[0] & 0x0F);
    const int synthChannel = static_cast<int>(channelNibble) + 1;
    const unsigned char d1 = len > 1 ? bytes[1] : 0;
    const unsigned char d2 = len > 2 ? bytes[2] : 0;
    for (auto& sub : synthSubs) {
      // seq_cst: pairs with disconnect(), as the loads of the pairs above do
      // with their setters.
      SYNTH::interfaceObject* s = sub.synth.load(std::memory_order_seq_cst);
      if (s == nullptr) continue;
      const int filter = sub.channel.load(std::memory_order_relaxed);
      if (filter == 0 || filter == synthChannel)
        MIDI::routeChannelVoiceMessage(*s, statusNibble, channelNibble, d1, d2);
    }
  }
}

#endif