/*
  ==============================================================================

    clipTransport.cpp
    Created for issue #250 — clip transport.

  ==============================================================================
*/

#include "clipTransport.h"

#include "../clock/clockManager.h"
#include "../clock/domainClock.h"
#include "../implementations/logImplementation.h"
#if YSE_ENABLE_MIDI_DEVICE
#include "../midi/midiDeviceManager.h"
#endif
#include "../synth/synthImplementation.h"
#include "../synth/synthInterface.hpp"
#include "../synth/synthMessage.h"

#include <thread>

namespace {

  // Audio-thread sink that fans one fired note out to every connected synth.
  // Reads the transport's atomic synth table; each synth call is a lock-free
  // push onto the synth's inbox (RT-safe, mirrors MIDI-file playback). The loads
  // are seq_cst: they pair with disconnect() (issue #1439).
  struct synthFanout {
    std::array<std::atomic<YSE::SYNTH::interfaceObject*>, 8>* synths;

    void noteOn(int channel, int pitch, float velocity) {
      for (auto& slot : *synths) {
        YSE::SYNTH::interfaceObject* s = slot.load(std::memory_order_seq_cst);
        if (s != nullptr) s->noteOn(channel, pitch, velocity);
      }
    }
    void noteOff(int channel, int pitch, float velocity) {
      for (auto& slot : *synths) {
        YSE::SYNTH::interfaceObject* s = slot.load(std::memory_order_seq_cst);
        if (s != nullptr) s->noteOff(channel, pitch, velocity);
      }
    }
    void pitchWheel(int channel, float value) {
      for (auto& slot : *synths) {
        YSE::SYNTH::interfaceObject* s = slot.load(std::memory_order_seq_cst);
        if (s != nullptr) s->pitchWheel(channel, value);
      }
    }
  };

#if YSE_ENABLE_MIDI_DEVICE
  // Audio-thread sink that fans one fired note out to every connected external
  // MIDI-out port (issue #350). Each call encodes the wire bytes, stamps them
  // with the block's absolute send deadline, and try_pushes onto the sender's
  // bounded lock-free queue — no allocation, no lock, no RtMidi on this thread.
  // A full queue drops the message rather than block.
  struct midiOutFanout {
    std::array<std::atomic<RtMidiOut*>, 4>* ports;
    YSE::MIDI::outSender* sender;
    std::int64_t dueNs;

    void noteOn(int channel, int pitch, float velocity) {
      for (auto& slot : *ports) {
        RtMidiOut* p = slot.load(std::memory_order_acquire);
        if (p != nullptr)
          sender->tryEnqueue(YSE::MIDI::makeNoteOn(p, dueNs, channel, pitch, velocity));
      }
    }
    void noteOff(int channel, int pitch, float velocity) {
      for (auto& slot : *ports) {
        RtMidiOut* p = slot.load(std::memory_order_acquire);
        if (p != nullptr)
          sender->tryEnqueue(YSE::MIDI::makeNoteOff(p, dueNs, channel, pitch, velocity));
      }
    }
    void pitchWheel(int channel, float value) {
      for (auto& slot : *ports) {
        RtMidiOut* p = slot.load(std::memory_order_acquire);
        if (p != nullptr) sender->tryEnqueue(YSE::MIDI::makePitchWheel(p, dueNs, channel, value));
      }
    }
  };
#else
  struct midiOutFanout { // MIDI device backend compiled out — no-op sink half
    void noteOn(int, int, float) {}
    void noteOff(int, int, float) {}
    void pitchWheel(int, float) {}
  };
#endif

  // retire()'s synth half (issue #975): the same note-offs, pushed straight
  // onto the synth implementations snapshotted in removeInterface(), because
  // the synth interfaces may already be gone. sendMessage is the same bounded
  // lock-free push the interface's noteOff() makes. Only releaseAll() runs
  // through this sink, so the note-on / pitch-wheel halves never fire.
  struct synthImplFanout {
    std::array<std::atomic<YSE::SYNTH::implementationObject*>, 8>* synths;

    void noteOn(int, int, float) {}
    void noteOff(int channel, int pitch, float velocity) {
      YSE::SYNTH::messageObject m;
      m.ID = YSE::SYNTH::NOTE_OFF;
      m.noteOff.channel = channel;
      m.noteOff.note = pitch;
      m.noteOff.velocity = velocity;
      for (auto& slot : *synths) {
        YSE::SYNTH::implementationObject* s = slot.load(std::memory_order_acquire);
        if (s != nullptr) s->sendMessage(m);
      }
    }
    void pitchWheel(int, float) {}
  };

#if YSE_ENABLE_MIDI_DEVICE
  // Point the MIDI half of a sink at the transport's ports and stamp the
  // block's send deadline: paced one block per rendered block, resynced to
  // `now` when the audio thread fell behind. Only stamped when a port is
  // connected — no clock read on the pure-synth path. Returns whether any port
  // is connected.
  bool primeMidi(midiOutFanout& midi, std::array<std::atomic<RtMidiOut*>, 4>& ports,
                 std::int64_t nextDueNs) {
    midi.ports = &ports;
    midi.sender = &YSE::MIDI::OutSender();
    bool anyMidi = false;
    for (auto& slot : ports) {
      if (slot.load(std::memory_order_relaxed) != nullptr) {
        anyMidi = true;
        break;
      }
    }
    if (anyMidi) {
      const std::int64_t now = YSE::MIDI::nowNs();
      midi.dueNs = nextDueNs > now ? nextDueNs : now;
    }
    return anyMidi;
  }
#endif

  // Marks the audio thread as inside a transport's fanout for the scope of
  // advanceReleases() / advanceNotes() / retire(); see transport::fanoutBusy
  // (issues #1407, #1439). One seq_cst store on entry and one on exit, no lock
  // and no allocation.
  struct fanoutScope {
    std::atomic<bool>& busy;
    explicit fanoutScope(std::atomic<bool>& flag) : busy(flag) {
      busy.store(true, std::memory_order_seq_cst);
    }
    ~fanoutScope() {
      busy.store(false, std::memory_order_seq_cst);
    }
    fanoutScope(const fanoutScope&) = delete;
    fanoutScope& operator=(const fanoutScope&) = delete;
    fanoutScope(fanoutScope&&) = delete;
    fanoutScope& operator=(fanoutScope&&) = delete;
  };

  // The transport's real output sink: internal synths + external MIDI-out
  // queue, both fed from the same evaluateWindow firing.
  template <class Synths> struct clipSink {
    Synths synths;
    midiOutFanout midi;

    void noteOn(int channel, int pitch, float velocity) {
      synths.noteOn(channel, pitch, velocity);
      midi.noteOn(channel, pitch, velocity);
    }
    void noteOff(int channel, int pitch, float velocity) {
      synths.noteOff(channel, pitch, velocity);
      midi.noteOff(channel, pitch, velocity);
    }
    void pitchWheel(int channel, float value) {
      synths.pitchWheel(channel, value);
      midi.pitchWheel(channel, value);
    }
  };

} // namespace

YSE::CLIP::transport::transport(clip* head)
  : head(head), objectStatus(OBJECT_READY), intent(SS_STOPPED), loopBeats(0.0), incoming(nullptr) {
  // std::atomic has no zero-initializing default constructor (pre-C++20), so the
  // synth table must be explicitly cleared before the audio thread reads it.
  for (auto& slot : synths)
    slot.store(nullptr, std::memory_order_relaxed);
  for (auto& slot : retireSynths)
    slot.store(nullptr, std::memory_order_relaxed);
#if YSE_ENABLE_MIDI_DEVICE
  for (auto& slot : midiPorts)
    slot.store(nullptr, std::memory_order_relaxed);
#endif
}

YSE::CLIP::transport::~transport() {
  // A destructor is implicitly noexcept, so anything escaping here would call
  // std::terminate() and kill the host process instead of shutting the engine
  // down (issue #414). The deletes below are nothrow, but reclaimRetired() goes
  // through lfQueue::try_pop, which is not noexcept — its reentrancy guard can
  // throw. Guard the whole body so this stays true as the teardown grows.
  try {
    // The impl is only freed by the slow-pool delete job once the audio thread
    // has retired it from `inUse`, so nothing on the audio thread still touches
    // these buffers — safe to free here.
    reclaimRetired();
    delete current;
    current = nullptr;
    delete incoming.exchange(nullptr, std::memory_order_acquire);
#if YSE_ENABLE_MIDI_DEVICE
    // The audio thread is done with this transport, so its last messages are
    // already queued: give each port back, and the sender closes the ones
    // nothing else holds once those are sent (issue #1407).
    for (auto& slot : midiPorts)
      MIDI::DeviceManager().releaseMidiOutPort(slot.exchange(nullptr, std::memory_order_acq_rel));
#endif
  } catch (...) {
    INTERNAL::EmitNoThrow(E_ERROR, "CLIP::transport destructor swallowed exception");
  }
}

bool YSE::CLIP::transport::bind(const std::string& clockName) {
  std::shared_ptr<CLOCK::domainClock> found = CLOCK::Manager().lookup(clockName);
  // Take our share of the clock's lifetime *before* publishing the pointer the
  // audio thread reads, so the pointer is never live without the share behind
  // it (issue #707). Already-held clocks are not stored twice, so rebinding the
  // same clock repeatedly does not grow the list.
  if (found != nullptr) {
    bool held = false;
    for (const auto& c : boundClocks) {
      if (c == found) {
        held = true;
        break;
      }
    }
    if (!held) boundClocks.push_back(found);
  }
  // An unknown name unbinds, as before.
  clock = found.get();
  return clock != nullptr;
}

void YSE::CLIP::transport::reclaimRetired() {
  const EventList* p;
  while (retired.try_pop(p))
    delete p;
}

void YSE::CLIP::transport::setEvents(const EventList& events) {
  // Reclaim any buffers the audio thread has already displaced.
  reclaimRetired();
  auto* fresh = new EventList(events);
  // Publish. If a previous list was still pending (never adopted by the audio
  // thread) exchange returns it — delete it right away; the audio thread never
  // saw it.
  const EventList* stale = incoming.exchange(fresh, std::memory_order_release);
  delete stale;
}

void YSE::CLIP::transport::connect(SYNTH::interfaceObject* target) {
  if (target == nullptr) return;
  int freeIdx = -1;
  for (std::size_t i = 0; i < kMaxSynths; ++i) {
    SYNTH::interfaceObject* cur = synths[i].load(std::memory_order_acquire);
    if (cur == target) return; // already connected
    if (cur == nullptr && freeIdx < 0) freeIdx = static_cast<int>(i);
  }
  if (freeIdx < 0) return; // table full — ignore rather than grow a lock-free table
  synths[static_cast<std::size_t>(freeIdx)].store(target, std::memory_order_release);
}

void YSE::CLIP::transport::disconnect(SYNTH::interfaceObject* target) {
  if (target == nullptr) return;
  for (auto& slot : synths) {
    if (slot.load(std::memory_order_acquire) == target) {
      // Issue #1439: the host may destroy the synth once this returns, so wait
      // for a fanout that read the slot before the store.
      slot.store(nullptr, std::memory_order_seq_cst);
      awaitFanout();
      return;
    }
  }
}

void YSE::CLIP::transport::awaitFanout() const {
  while (fanoutBusy.load(std::memory_order_seq_cst))
    std::this_thread::yield();
}

#if YSE_ENABLE_MIDI_DEVICE

void YSE::CLIP::transport::connectMidiOut(RtMidiOut* port) {
  if (port == nullptr) return;
  int freeIdx = -1;
  for (std::size_t i = 0; i < kMaxMidiOuts; ++i) {
    RtMidiOut* cur = midiPorts[i].load(std::memory_order_acquire);
    if (cur == port) return; // already connected
    if (cur == nullptr && freeIdx < 0) freeIdx = static_cast<int>(i);
  }
  if (freeIdx < 0) return; // table full — ignore rather than grow a lock-free table
  // The slot's own reference (issue #1407), taken before the audio thread can
  // see the port, so the `midiOut` that opened it may go away while connected.
  MIDI::DeviceManager().retainMidiOutPort(port);
  // Spin up the sender before the audio thread can see the port, so the first
  // fired events find a live consumer (they would only be delayed, not lost,
  // but the ordering keeps the contract simple).
  MIDI::OutSender().start();
  midiPorts[static_cast<std::size_t>(freeIdx)].store(port, std::memory_order_release);
}

void YSE::CLIP::transport::disconnectMidiOut(RtMidiOut* port) {
  if (port == nullptr) return;
  for (auto& slot : midiPorts) {
    if (slot.load(std::memory_order_acquire) == port) {
      slot.store(nullptr, std::memory_order_seq_cst);
      // A fanout that read the slot before the store above may still be
      // queueing messages for the port. Wait it out — at most the rest of one
      // transport's block — so every message for it is queued before the
      // release below, and the sender's close comes after all of them. With no
      // audio thread running the flag is already false.
      awaitFanout();
      MIDI::DeviceManager().releaseMidiOutPort(port);
      return;
    }
  }
}

#endif // YSE_ENABLE_MIDI_DEVICE

void YSE::CLIP::transport::removeInterface() {
  // The synth interfaces are alive here (the documented contract: a synth
  // outlives its connection to a clip), so reading their implementation
  // pointers is safe. Relaxed stores: the head store below is the release that
  // publishes them.
  for (std::size_t i = 0; i < kMaxSynths; ++i) {
    SYNTH::interfaceObject* s = synths[i].load(std::memory_order_acquire);
    retireSynths[i].store(s != nullptr ? s->pimpl : nullptr, std::memory_order_relaxed);
  }
  // Issue #1439: a block in progress has already seen the head, and still uses
  // the synth interfaces, which the host may destroy once this returns. From
  // here on it leaves the transport alone. The slots are not cleared instead: a
  // note-off due in that block would then reach nobody and its note would hang,
  // while retire() now finds it still sounding.
  detached.store(true, std::memory_order_seq_cst);
  awaitFanout();
  // Last: from here on the manager may retire and free this transport.
  head.store(nullptr, std::memory_order_release);
}

void YSE::CLIP::transport::retire() {
  clipSink<synthImplFanout> sink{};
  sink.synths.synths = &retireSynths;
  const fanoutScope fanout(fanoutBusy);
#if YSE_ENABLE_MIDI_DEVICE
  // The transport still holds its references on these ports; it gives them
  // back when it is freed, after these note-offs are queued (issue #1407).
  primeMidi(sink.midi, midiPorts, nextDueNs);
#endif
  releaseAll(sink);
  running = false;
  intent.store(SS_STOPPED, std::memory_order_release);
}

void YSE::CLIP::transport::openBlock() {
  // Adopt a pending event list at this block boundary. Push the displaced
  // buffer to `retired` for the control thread to delete — never free here.
  const EventList* pending = incoming.exchange(nullptr, std::memory_order_acquire);
  if (pending != nullptr) {
    if (current != nullptr) retired.try_push(current);
    current = pending;
  }

  const CLOCK::domainClock* const c = clock;
  windowOpen = c != nullptr;
  if (windowOpen) {
    // The window is followed while the clip is stopped too, so a start can fall
    // anywhere inside the block that picks it up. On a clock this transport has
    // not read before, the window is the clock's own last block.
    window.from = c == windowClock ? window.to : c->blockStartBeat();
    window.to = c->beatPosition();
  }
  windowClock = c;
}

void YSE::CLIP::transport::advanceReleases() {
  const fanoutScope fanout(fanoutBusy);
  if (detached.load(std::memory_order_seq_cst)) return; // retire() follows

  clipSink<synthFanout> sink{};
  sink.synths.synths = &synths;
#if YSE_ENABLE_MIDI_DEVICE
  // Absolute send deadline shared by every event this block fires.
  blockHasMidi = primeMidi(sink.midi, midiPorts, nextDueNs);
  blockDueNs = sink.midi.dueNs;
#endif

  openBlock();
  releasePass(sink);
}

void YSE::CLIP::transport::advanceNotes() {
  if (!firing) return;
  const fanoutScope fanout(fanoutBusy);
  if (detached.load(std::memory_order_seq_cst)) return; // retire() follows

  clipSink<synthFanout> sink{};
  sink.synths.synths = &synths;
#if YSE_ENABLE_MIDI_DEVICE
  sink.midi.ports = &midiPorts;
  sink.midi.sender = &YSE::MIDI::OutSender();
  sink.midi.dueNs = blockDueNs;
#endif

  startPass(sink);

#if YSE_ENABLE_MIDI_DEVICE
  if (blockHasMidi) {
    // Pace the next block's deadline one block ahead. Block duration derives
    // from the beat window at the clock's current tempo (a ramping tempo makes
    // this approximate — well within the block-accurate contract).
    const double tempo = windowClock->currentTempo();
    if (tempo > 0.0) {
      nextDueNs =
          blockDueNs + static_cast<std::int64_t>((window.to - window.from) * 60.0e9 / tempo);
    }
  }
#endif
}
