/*
  ==============================================================================

    midiInHub.cpp
    Created for issue #529 — the patcher's MIDI input plumbing.

  ==============================================================================
*/

#include "midiInHub.h"

#if YSE_ENABLE_MIDI_DEVICE

#include <algorithm>
#include <string>
#include <thread>

#include "../implementations/logImplementation.h"
#include "midiDeviceManager.h"

YSE::MIDI::inHub& YSE::MIDI::InHub() {
  static inHub s;
  return s;
}

YSE::MIDI::inHub::~inHub() {
  // Nothing here can throw out: Close() only deletes YSE::midiIn objects, whose
  // destructors already swallow RtMidi's errors into the log.
  Close();
}

bool YSE::MIDI::inHub::SplitHandle(Handle handle, unsigned int& port, unsigned int& index) {
  if (handle == kNoHandle) return false;
  const unsigned int zero = handle - 1;
  port = zero / kMaxSubscriptionsPerPort;
  index = zero % kMaxSubscriptionsPerPort;
  return port < kMaxPorts;
}

void YSE::MIDI::inHub::RawTrampoline(double, const unsigned char* bytes, std::size_t len,
                                     void* user) {
  if (user == nullptr) return;
  const auto* from = static_cast<const connection*>(user);
  from->hub->Deliver(from->port, from, bytes, len);
}

YSE::MIDI::inHub::connection& YSE::MIDI::inHub::ConnectionFor(unsigned int port) {
  // An index only says where a port is listed now, so a connection is joined
  // only while the index still names the port it was opened on (issue #1430).
  for (const auto& open : connections[port]) {
    if (YSE::MIDI::DeviceManager().isMidiInPort(port, open->source)) return *open;
  }

  connection& added = *connections[port].emplace_back(std::make_unique<connection>());
  added.hub = this;
  added.port = port;
  // The raw callback rather than the parsed one: this hub is the *transport*
  // and must not decide what a message means. `.midiin` wants the bytes as they
  // arrived, `.sysexin` (issue #531) wants a stream the parsed nibble split
  // cannot express, and every channel-voice object can read its own fields out
  // of three bytes far more cheaply than a second fan-out would cost.
  added.device.setRawCallback(&inHub::RawTrampoline, &added);
  added.source = YSE::MIDI::DeviceManager().openMidiInPort(added.device, port);
  if (!added.device.isOpen()) {
    // Not fatal, and deliberately not a reason to refuse the subscription: a
    // machine with no MIDI hardware, or a port another client already holds
    // exclusively, leaves an object that receives nothing rather than an object
    // that could not be created. `create()` has already logged RtMidi's own
    // reason where there was one.
    INTERNAL::LogImpl().emit(E_MIDI_WARNING, "MIDI: could not open input port " +
                                                 std::to_string(port) +
                                                 "; patcher objects on it will receive nothing");
  }
  return added;
}

void YSE::MIDI::inHub::CloseConnection(unsigned int port, const connection* closing) {
  auto& open = connections[port];
  const auto it =
      std::find_if(open.begin(), open.end(), [&](const auto& c) { return c.get() == closing; });
  if (it == open.end()) return;
  // Detach before destroying, so the RtMidi thread cannot be inside the
  // trampoline with a connection that is about to go: this waits the callback
  // out, and `~midiIn` then ends the thread.
  (*it)->device.setRawCallback(nullptr, nullptr);
  open.erase(it);
}

YSE::MIDI::inHub::Handle YSE::MIDI::inHub::Subscribe(unsigned int port, const char* listener) {
  // Who is being refused, so a log reader can find the deaf object (#1246).
  // Both refusals are logged as errors rather than warnings: a release build's
  // default level drops warnings, and an object that loads and then never
  // hears anything is exactly what a host must be told about.
  const std::string who = (listener != nullptr && listener[0] != '\0')
                              ? std::string(listener) + " on input port "
                              : std::string("input port ");
  if (port >= kMaxPorts) {
    INTERNAL::LogImpl().emit(E_ERROR, "MIDI: " + who + std::to_string(port) +
                                          " receives nothing: the port is past the "
                                          "patcher's port limit (" +
                                          std::to_string(kMaxPorts) + ")");
    return kNoHandle;
  }

  std::scoped_lock lk(mtx);

  for (unsigned int i = 0; i < kMaxSubscriptionsPerPort; i++) {
    subscription& sub = subscriptions[port][i];
    if (sub.inUse.load(std::memory_order_relaxed)) continue;

    sub.queue.Reserve();
    connection& from = ConnectionFor(port);
    from.subscribers++;

    // Claimed but not yet live: the producer skips it while the previous
    // owner's leftovers are cleared out. The previous producer may still be
    // mid-push, and may be another connection's thread than the new one (issue
    // #1430), so wait it out. That is one bounded copy, with no log call in it.
    sub.inUse.store(true, std::memory_order_relaxed);
    while (sub.producers.load(std::memory_order_seq_cst) != 0)
      std::this_thread::yield();
    inEvent discard;
    while (sub.queue.TryPop(discard)) {}
    sub.dropped.store(0, std::memory_order_relaxed);
    sub.overflowReported.store(false, std::memory_order_relaxed);
    sub.source.store(&from, std::memory_order_seq_cst);
    sub.live.store(true, std::memory_order_seq_cst);
    return MakeHandle(port, i);
  }

  INTERNAL::LogImpl().emit(
      E_ERROR, "MIDI: " + who + std::to_string(port) + " receives nothing: the port already has " +
                   std::to_string(kMaxSubscriptionsPerPort) + " patcher listeners, the limit");
  return kNoHandle;
}

void YSE::MIDI::inHub::Unsubscribe(Handle handle) {
  unsigned int port = 0;
  unsigned int index = 0;
  if (!SplitHandle(handle, port, index)) return;

  std::scoped_lock lk(mtx);
  subscription& sub = subscriptions[port][index];
  if (!sub.inUse.load(std::memory_order_relaxed)) return;

  // live first: from here the producer skips this slot, save for a push it was
  // already in, which the next Subscribe waits out.
  sub.live.store(false, std::memory_order_seq_cst);
  sub.inUse.store(false, std::memory_order_relaxed);

  const connection* const from = sub.source.load(std::memory_order_relaxed);
  for (const auto& open : connections[port]) {
    if (open.get() != from) continue;
    if (--open->subscribers == 0) CloseConnection(port, from);
    break;
  }
}

bool YSE::MIDI::inHub::TryPop(Handle handle, inEvent& event) {
  unsigned int port = 0;
  unsigned int index = 0;
  if (!SplitHandle(handle, port, index)) return false;
  // No lock and no ownership check: the handle names a queue that exists for
  // the life of the hub, and only its owner ever pops from it.
  return subscriptions[port][index].queue.TryPop(event);
}

void YSE::MIDI::inHub::Deliver(unsigned int port, const unsigned char* bytes, std::size_t len) {
  Deliver(port, nullptr, bytes, len);
}

void YSE::MIDI::inHub::Deliver(unsigned int port, const connection* from,
                               const unsigned char* bytes, std::size_t len) {
  if (port >= kMaxPorts || bytes == nullptr || len == 0) return;

  const auto feeds = [from](const subscription& sub) {
    return sub.live.load(std::memory_order_seq_cst) &&
           (from == nullptr || sub.source.load(std::memory_order_seq_cst) == from);
  };

  const std::size_t chunks = (len + inEvent::kMaxBytes - 1) / inEvent::kMaxBytes;

  if (chunks > kQueueCapacity) {
    // Could never fit, however promptly the patch drains — a limit, not a
    // stall, so it gets its own report rather than the overflow one below.
    // Every listener loses it, and each counts the loss.
    bool anyone = false;
    for (unsigned int i = 0; i < kMaxSubscriptionsPerPort; i++) {
      subscription& sub = subscriptions[port][i];
      if (!feeds(sub)) continue;
      sub.dropped.fetch_add(1, std::memory_order_relaxed);
      anyone = true;
    }
    if (anyone) {
      // RtMidi's thread, not the audio callback, so a log line is allowed; one
      // per oversized message, which is one per dump a device sends.
      INTERNAL::LogImpl().emit(E_MIDI_WARNING,
                               "MIDI: dropped a " + std::to_string(len) +
                                   "-byte message on input port " + std::to_string(port) +
                                   "; the patcher's input limit is " +
                                   std::to_string(kMaxMessageBytes) + " bytes per message");
    }
    return;
  }

  for (unsigned int i = 0; i < kMaxSubscriptionsPerPort; i++) {
    subscription& sub = subscriptions[port][i];
    if (!feeds(sub)) continue;
    // Asked again with `producers` raised: the slot may have been handed to
    // another connection in between. See `subscription::producers`.
    sub.producers.fetch_add(1, std::memory_order_seq_cst);
    if (!feeds(sub)) {
      sub.producers.fetch_sub(1, std::memory_order_seq_cst);
      continue;
    }

    // Whole or not at all (issue #950). A dump cut where the queue ran out
    // would reach `.sysexin` / `.xmidiin` with no 247 and look like a message
    // the device sent; losing it entirely is what the overflow report can
    // describe honestly.
    const bool lost = sub.queue.Free() < chunks;
    if (lost) {
      sub.dropped.fetch_add(1, std::memory_order_relaxed);
    } else {
      for (std::size_t offset = 0; offset < len; offset += inEvent::kMaxBytes) {
        inEvent e;
        const std::size_t chunk =
            (len - offset) < inEvent::kMaxBytes ? (len - offset) : inEvent::kMaxBytes;
        for (std::size_t b = 0; b < chunk; b++) {
          e.bytes[b] = bytes[offset + b];
        }
        e.len = static_cast<unsigned char>(chunk);
        sub.queue.Push(e);
      }
    }
    sub.producers.fetch_sub(1, std::memory_order_seq_cst);

    if (lost) {
      // Once per episode. This is the RtMidi input thread, not the audio
      // callback, so a log line here is allowed — but a line per lost message
      // under a stall would be a torrent, and the flag below is what keeps the
      // report proportional to the fault rather than to its duration.
      if (!sub.overflowReported.exchange(true, std::memory_order_relaxed)) {
        INTERNAL::LogImpl().emit(E_MIDI_WARNING,
                                 "MIDI: input queue full on port " + std::to_string(port) +
                                     "; incoming messages are being dropped (the patcher is not "
                                     "draining — a stalled audio thread, or an object that stopped "
                                     "rendering)");
      }
    } else {
      sub.overflowReported.store(false, std::memory_order_relaxed);
    }
  }
}

std::uint64_t YSE::MIDI::inHub::Dropped(Handle handle) const {
  unsigned int port = 0;
  unsigned int index = 0;
  if (!SplitHandle(handle, port, index)) return 0;
  return subscriptions[port][index].dropped.load(std::memory_order_relaxed);
}

bool YSE::MIDI::inHub::PortIsOpen(unsigned int port) const {
  if (port >= kMaxPorts) return false;
  std::scoped_lock lk(mtx);
  return std::any_of(connections[port].begin(), connections[port].end(),
                     [](const auto& open) { return open->device.isOpen(); });
}

std::size_t YSE::MIDI::inHub::ConnectionCount(unsigned int port) const {
  if (port >= kMaxPorts) return 0;
  const std::scoped_lock lk(mtx);
  return connections[port].size();
}

void YSE::MIDI::inHub::Close() {
  std::scoped_lock lk(mtx);
  for (unsigned int p = 0; p < kMaxPorts; p++) {
    for (unsigned int i = 0; i < kMaxSubscriptionsPerPort; i++) {
      subscriptions[p][i].live.store(false, std::memory_order_seq_cst);
      subscriptions[p][i].inUse.store(false, std::memory_order_relaxed);
    }
    while (!connections[p].empty())
      CloseConnection(p, connections[p].back().get());
  }
}

#endif // YSE_ENABLE_MIDI_DEVICE
