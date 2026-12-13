/*
  ==============================================================================

    midiOutSender.cpp
    Created for issue #350 — clip transport external MIDI-out sink.

  ==============================================================================
*/

#include "midiOutSender.h"

#if YSE_ENABLE_MIDI_DEVICE

#include <algorithm>
#include <cmath>
#include <type_traits>

#include "RtMidi.h"
#include "implementations/logImplementation.h"
#include "internal/threadName.h"
#include "midiDeviceManager.h"

namespace {

  unsigned char channelNibble(int channel) {
    // clipEvent channels are 1..16; the status low nibble is 0..15.
    return static_cast<unsigned char>(std::clamp(channel - 1, 0, 15));
  }

  unsigned char data7(int value) {
    return static_cast<unsigned char>(std::clamp(value, 0, 127));
  }

  unsigned char velocity7(float normalized) {
    return data7(static_cast<int>(std::lround(normalized * 127.f)));
  }

  // Whether a wrapping sent-count has caught up with a wrapping mark. The
  // counters are size_t, which is 32 bits on 32-bit Android.
  bool reached(std::size_t sent, std::size_t mark) {
    return static_cast<std::make_signed_t<std::size_t>>(sent - mark) >= 0;
  }

} // namespace

YSE::MIDI::outEvent YSE::MIDI::makeNoteOn(RtMidiOut* port, std::int64_t dueNs, int channel,
                                          int pitch, float velocity) {
  outEvent e;
  e.dueNs = dueNs;
  e.port = port;
  e.len = 3;
  e.bytes[0] = static_cast<unsigned char>(0x90 | channelNibble(channel));
  e.bytes[1] = data7(pitch);
  e.bytes[2] = velocity7(velocity);
  return e;
}

YSE::MIDI::outEvent YSE::MIDI::makeNoteOff(RtMidiOut* port, std::int64_t dueNs, int channel,
                                           int pitch, float velocity) {
  outEvent e;
  e.dueNs = dueNs;
  e.port = port;
  e.len = 3;
  e.bytes[0] = static_cast<unsigned char>(0x80 | channelNibble(channel));
  e.bytes[1] = data7(pitch);
  e.bytes[2] = velocity7(velocity);
  return e;
}

YSE::MIDI::outEvent YSE::MIDI::makePitchWheel(RtMidiOut* port, std::int64_t dueNs, int channel,
                                              float bend) {
  // Normalized [-1, 1] -> 14-bit 0..16383, center 8192.
  const int value = std::clamp(8192 + static_cast<int>(std::lround(bend * 8192.f)), 0, 16383);
  outEvent e;
  e.dueNs = dueNs;
  e.port = port;
  e.len = 3;
  e.bytes[0] = static_cast<unsigned char>(0xE0 | channelNibble(channel));
  e.bytes[1] = static_cast<unsigned char>(value & 0x7F);
  e.bytes[2] = static_cast<unsigned char>((value >> 7) & 0x7F);
  return e;
}

YSE::MIDI::outSender& YSE::MIDI::OutSender() {
  static outSender s;
  return s;
}

YSE::MIDI::outSender::~outSender() {
  // A destructor is implicitly noexcept, so anything escaping stop() would call
  // std::terminate() and take the host process down instead of shutting the
  // engine down (issue #414). stop() joins the worker and then drains the queue,
  // and the drain still touches RtMidi — neither is nothrow.
  try {
    // halt(), not stop(): no close pass here. This runs during static
    // destruction, where the device manager — another function-local static —
    // may already be gone, and its destructor closes every port regardless.
    halt();
  } catch (...) {
    // PR #432 had to leave this handler silent where the sibling manager
    // destructors logged: this one is reached through the function-local static
    // in OutSender() and runs during static destruction, when LogImpl() — an
    // equally function-local static with unspecified relative order — may
    // already be gone. EmitNoThrow() carries its own lifetime guard for exactly
    // that case (issue #433), so the report is safe to make now and the two
    // answers this codebase had for "how does a destructor log" become one.
    INTERNAL::EmitNoThrow(E_ERROR, "MIDI::outSender destructor swallowed exception");
  }
}

void YSE::MIDI::outSender::start() {
  if (running.exchange(true, std::memory_order_acq_rel)) return; // already running
  worker = std::thread(&outSender::run, this);
}

void YSE::MIDI::outSender::stop() {
  halt();
  // Everything queued is sent, so every port released meanwhile can close now.
  processCloses();
}

void YSE::MIDI::outSender::halt() {
  running.store(false, std::memory_order_seq_cst);
  // Never join the worker from the worker itself — that is the one join() error
  // a caller can actually provoke (std::system_error /
  // resource_deadlock_would_occur), reachable through the send hook, which runs
  // on this thread. Skipping it here leaves `worker` joinable for the eventual
  // control-thread stop() to join properly (issue #414).
  if (worker.joinable() && worker.get_id() != std::this_thread::get_id()) worker.join();
  // The worker is joined (or was never started), so this thread is now the
  // queue's only consumer. Flush what is still pending immediately — a stopping
  // clip's releaseAll note-offs must reach the hardware even at shutdown.
  drainImmediate();
  outEvent e;
  while (queue.try_pop(e)) {
    send(e);
    scheduledSent.fetch_add(1, std::memory_order_release);
  }
}

void YSE::MIDI::outSender::requestClose(RtMidiOut* port, std::uint64_t generation) {
  if (port == nullptr) return;
  closeRequest request;
  request.port = port;
  request.generation = generation;
  // Every message queued for this port before its release is counted here: the
  // releasing thread is ordered after the producers that queued them (a
  // `.midiout` is freed only once no handler can run on it; a clip transport
  // waits out its audio-thread fanout before releasing).
  request.scheduledMark = scheduledTaken.load(std::memory_order_acquire);
  request.immediateMark = immediate.claimed();
  {
    const std::scoped_lock lock(closeMutex);
    closes.push_back(request);
    closesWaiting.store(closes.size(), std::memory_order_release);
  }
  // A worker that is running closes it on its next pass. One that is not may
  // never run again — a `midiOut` used on its own never starts it — so try now:
  // with nothing owed to the wire the port closes here, and with messages still
  // queued from before a stop() it waits for the next start() or stop().
  if (!running.load(std::memory_order_seq_cst)) processCloses();
}

std::size_t YSE::MIDI::outSender::pendingCloses() {
  const std::scoped_lock lock(closeMutex);
  return closes.size();
}

void YSE::MIDI::outSender::processCloses() {
  const std::scoped_lock lock(closeMutex);
  if (closes.empty()) return;
  const std::size_t scheduled = scheduledSent.load(std::memory_order_acquire);
  const std::size_t immediateDone = immediateSent.load(std::memory_order_acquire);
  const CloseHook h = closeHook.load(std::memory_order_acquire);
  void* const user = closeHookUser.load(std::memory_order_acquire);

  auto due = [&](const closeRequest& r) {
    return reached(scheduled, r.scheduledMark) && reached(immediateDone, r.immediateMark);
  };
  for (const closeRequest& r : closes) {
    if (!due(r)) continue;
    if (h != nullptr) {
      h(r.port, r.generation, user);
    } else {
      // Lock order closeMutex -> deviceManager::mutex_; the device manager
      // never calls in here while holding its own.
      DeviceManager().finishMidiOutPortClose(r.port, r.generation);
    }
  }
  closes.erase(std::remove_if(closes.begin(), closes.end(), due), closes.end());
  closesWaiting.store(closes.size(), std::memory_order_release);
}

bool YSE::MIDI::outSender::tryEnqueueNow(RtMidiOut* port, const unsigned char* data,
                                         std::size_t length) {
  if (port == nullptr || data == nullptr || length == 0 || length > kRawEventMax) return false;
  rawEvent e;
  e.port = port;
  e.len = static_cast<std::uint16_t>(length);
  std::copy(data, data + length, e.bytes);
  return immediate.try_push(e);
}

void YSE::MIDI::outSender::drainImmediate() {
  rawEvent e;
  while (immediate.try_pop(e)) {
    sendRaw(e);
    // Counted after the send: a close waiting on this message must not see it
    // as done while the port is still in use.
    immediateSent.fetch_add(1, std::memory_order_release);
  }
}

void YSE::MIDI::outSender::run() {
  INTERNAL::setCurrentThreadName("YSE MIDI out"); // issue #1259
  // System::init raises the Windows timer resolution to 1 ms (timeBeginPeriod)
  // for the whole process, so the sleeps below wake with ~1 ms granularity.
  while (running.load(std::memory_order_acquire)) {
    // The immediate lane first: it has no deadline, and every sleep below is
    // capped at 1 ms, so a patcher message waits at most about that long.
    drainImmediate();
    if (closesWaiting.load(std::memory_order_acquire) != 0) processCloses();
    outEvent* next = queue.peek();
    if (next == nullptr) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
      continue;
    }
    const std::int64_t now = nowNs();
    if (next->dueNs > now) {
      // Sleep toward the deadline, but wake at least once per millisecond so
      // stop() stays responsive.
      const std::int64_t waitNs = std::min<std::int64_t>(next->dueNs - now, 1000000);
      std::this_thread::sleep_for(std::chrono::nanoseconds(waitNs));
      continue;
    }
    outEvent e;
    if (queue.try_pop(e)) {
      send(e);
      scheduledSent.fetch_add(1, std::memory_order_release);
    }
  }
}

void YSE::MIDI::outSender::send(const outEvent& e) {
  if (SendHook h = hook.load(std::memory_order_acquire)) {
    h(e, hookUser.load(std::memory_order_acquire));
    return;
  }
  if (e.port == nullptr || e.len == 0) return;
  try {
    e.port->sendMessage(e.bytes, e.len);
  } catch (RtMidiError& error) {
    GenerateMidiError(error);
  }
}

void YSE::MIDI::outSender::sendRaw(const rawEvent& e) {
  if (RawSendHook h = rawHook.load(std::memory_order_acquire)) {
    h(e, rawHookUser.load(std::memory_order_acquire));
    return;
  }
  if (e.port == nullptr || e.len == 0) return;
  try {
    e.port->sendMessage(e.bytes, e.len);
  } catch (RtMidiError& error) {
    GenerateMidiError(error);
  }
}

#endif // YSE_ENABLE_MIDI_DEVICE
