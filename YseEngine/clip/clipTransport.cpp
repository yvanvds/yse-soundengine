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

  // Audio-thread sink that fans one fired note out to every synth the block
  // started with (transport::blockSynths, issue #1443). Each synth call is a
  // lock-free push onto the synth's inbox (RT-safe, mirrors MIDI-file
  // playback). advanceReleases() loaded the table inside its own fanoutScope.
  // advanceNotes() runs in a later one, so it sets `live` and skips a synth that
  // is no longer in its slot: disconnect() may have returned since (issue
  // #1439). Those loads are seq_cst to pair with it.
  struct synthFanout {
    const std::array<YSE::SYNTH::interfaceObject*, 8>* synths = nullptr;
    const std::array<std::atomic<YSE::SYNTH::interfaceObject*>, 8>* live = nullptr;

    template <class F> void each(F&& f) {
      for (std::size_t i = 0; i < synths->size(); ++i) {
        YSE::SYNTH::interfaceObject* s = (*synths)[i];
        if (s == nullptr) continue;
        if (live != nullptr && (*live)[i].load(std::memory_order_seq_cst) != s) continue;
        f(*s);
      }
    }
    void noteOn(int channel, int pitch, float velocity) {
      each([&](YSE::SYNTH::interfaceObject& s) { s.noteOn(channel, pitch, velocity); });
    }
    void noteOff(int channel, int pitch, float velocity) {
      each([&](YSE::SYNTH::interfaceObject& s) { s.noteOff(channel, pitch, velocity); });
    }
    void pitchWheel(int channel, float value) {
      each([&](YSE::SYNTH::interfaceObject& s) { s.pitchWheel(channel, value); });
    }
  };

#if YSE_ENABLE_MIDI_DEVICE
  // Audio-thread sink that fans one fired note out to every external MIDI-out
  // port the block started with (issue #350), as synthFanout does for synths
  // (issue #1443). Each call encodes the wire bytes, stamps them with the
  // block's absolute send deadline, and try_pushes onto the sender's bounded
  // lock-free queue — no allocation, no lock, no RtMidi on this thread. A full
  // queue drops the message rather than block. A note-on marks its slot in
  // `noted`, so disconnectMidiOut() knows the port may be owed a note-off.
  struct midiOutFanout {
    const std::array<RtMidiOut*, 4>* ports = nullptr;
    const std::array<std::atomic<RtMidiOut*>, 4>* live = nullptr;
    std::array<std::atomic<bool>, 4>* noted = nullptr;
    YSE::MIDI::outSender* sender = nullptr;
    std::int64_t dueNs = 0;

    template <class F> void each(F&& f) {
      for (std::size_t i = 0; i < ports->size(); ++i) {
        RtMidiOut* p = (*ports)[i];
        if (p == nullptr) continue;
        if (live != nullptr && (*live)[i].load(std::memory_order_seq_cst) != p) continue;
        f(p, i);
      }
    }
    void noteOn(int channel, int pitch, float velocity) {
      each([&](RtMidiOut* p, std::size_t i) {
        (*noted)[i].store(true, std::memory_order_relaxed);
        sender->tryEnqueue(YSE::MIDI::makeNoteOn(p, dueNs, channel, pitch, velocity));
      });
    }
    void noteOff(int channel, int pitch, float velocity) {
      each([&](RtMidiOut* p, std::size_t) {
        sender->tryEnqueue(YSE::MIDI::makeNoteOff(p, dueNs, channel, pitch, velocity));
      });
    }
    void pitchWheel(int channel, float value) {
      each([&](RtMidiOut* p, std::size_t) {
        sender->tryEnqueue(YSE::MIDI::makePitchWheel(p, dueNs, channel, value));
      });
    }
  };
#else
  struct midiOutFanout { // MIDI device backend compiled out — no-op sink half
    void noteOn(int, int, float) {}
    void noteOff(int, int, float) {}
    void pitchWheel(int, float) {}
  };
#endif

  // The message the synth interface's noteOff() pushes, sent straight to the
  // implementation, for a synth whose interface may be gone (issues #975,
  // #1443). The same bounded lock-free push.
  void pushNoteOff(YSE::SYNTH::implementationObject& impl, int channel, int pitch, float velocity) {
    YSE::SYNTH::messageObject m;
    m.ID = YSE::SYNTH::NOTE_OFF;
    m.noteOff.channel = channel;
    m.noteOff.note = pitch;
    m.noteOff.velocity = velocity;
    impl.sendMessage(m);
  }

  // retire()'s synth half: none. The synth interfaces may already be gone, so
  // retire() releases the notes in the implementations removeInterface()
  // queued instead (issues #975, #1447), before releaseAll() runs through this
  // sink for the ports.
  struct noSynthFanout {
    void noteOn(int, int, float) {}
    void noteOff(int, int, float) {}
    void pitchWheel(int, float) {}
  };

#if YSE_ENABLE_MIDI_DEVICE
  // Point the MIDI half of a sink at the block's ports and stamp the block's
  // send deadline: paced one block per rendered block, resynced to `now` when
  // the audio thread fell behind. Only stamped when a port is connected, or
  // let go of and still owed its note-offs (issue #1443) — no clock read on
  // the pure-synth path. Returns whether there is such a port.
  bool primeMidi(midiOutFanout& midi, const std::array<RtMidiOut*, 4>& ports,
                 std::array<std::atomic<bool>, 4>& noted, bool leaving, std::int64_t nextDueNs) {
    midi.ports = &ports;
    midi.noted = &noted;
    midi.sender = &YSE::MIDI::OutSender();
    bool anyMidi = leaving;
    for (RtMidiOut* p : ports) {
      if (p != nullptr) {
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
#if YSE_ENABLE_MIDI_DEVICE
  for (auto& slot : midiPorts)
    slot.store(nullptr, std::memory_order_relaxed);
  for (auto& flag : portNoted)
    flag.store(false, std::memory_order_relaxed);
  for (auto& slot : leavingPorts)
    slot.store(nullptr, std::memory_order_relaxed);
  for (auto& phase : leavingPhases)
    phase.store(LEAVING_FREE, std::memory_order_relaxed);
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
    // these buffers — safe to free here. `released` is left alone: retire()
    // emptied it, from the audio thread or the manager's clear() (issues
    // #1450, #1453), and at static destruction the synth manager may already
    // be gone.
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
    // Ports let go of (issue #1443): retire() queued their note-offs, if the
    // audio thread ran it.
    for (std::size_t j = 0; j < kMaxLeavingPorts; ++j) {
      if (leavingPhases[j].exchange(LEAVING_FREE, std::memory_order_seq_cst) != LEAVING_FREE)
        MIDI::DeviceManager().releaseMidiOutPort(leavingPorts[j].load(std::memory_order_seq_cst));
    }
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
  CLOCK::domainClock* const c = found.get();
  clock.store(c, std::memory_order_release);
  return c != nullptr;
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
      // Issue #1443: the notes the clip sounds in the synth still need their
      // note-offs, and only the audio thread may push them. Queued before the
      // slot is cleared, so the first block that starts without the synth
      // finds it in `released`.
      released.post(*target);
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
  reclaimFlushedPorts();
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
  // The slot's last port was let go of with a wait for the audio thread, so no
  // block can still mark it on that port's account.
  portNoted[static_cast<std::size_t>(freeIdx)].store(false, std::memory_order_relaxed);
  midiPorts[static_cast<std::size_t>(freeIdx)].store(port, std::memory_order_release);
}

void YSE::CLIP::transport::disconnectMidiOut(RtMidiOut* port) {
  if (port == nullptr) return;
  reclaimFlushedPorts();
  for (std::size_t i = 0; i < kMaxMidiOuts; ++i) {
    auto& slot = midiPorts[i];
    if (slot.load(std::memory_order_acquire) != port) continue;

    // Issue #1443: the notes the clip sounds on the port still need their
    // note-offs, and only the audio thread may queue them (the sender's
    // scheduled queue has one producer). The slot's reference moves to a
    // `leavingPorts` entry, made PENDING before the slot is cleared, so the
    // first block that starts without the port finds it there.
    std::size_t leaving = kMaxLeavingPorts;
    {
      const std::scoped_lock lk(leavingMutex);
      for (std::size_t j = 0; j < kMaxLeavingPorts; ++j) {
        if (leavingPhases[j].load(std::memory_order_seq_cst) == LEAVING_FREE) {
          leaving = j;
          leavingPorts[j].store(port, std::memory_order_seq_cst);
          leavingPhases[j].store(LEAVING_PENDING, std::memory_order_seq_cst);
          break;
        }
      }
    }
    if (leaving == kMaxLeavingPorts) {
      INTERNAL::LogImpl().emit(
          E_WARNING, "CLIP: too many MIDI-out ports let go of at once, one keeps its notes");
    }

    slot.store(nullptr, std::memory_order_seq_cst);
    // A fanout that read the slot before the store above may still be
    // queueing messages for the port. Wait it out — at most the rest of one
    // transport's block — so every message for it is queued before a release
    // below, and the sender's close comes after all of them. With no audio
    // thread running the flag is already false.
    awaitFanout();

    if (leaving == kMaxLeavingPorts) {
      MIDI::DeviceManager().releaseMidiOutPort(port);
    } else if (!portNoted[i].load(std::memory_order_relaxed)) {
      // The clip never sent the port a note-on, so it owes it no note-off:
      // give the reference back now rather than on the audio thread's
      // account, which may not run at all. Unless a block has claimed the
      // entry already: it queues its note-offs inside a fanout, so wait that
      // out and the entry is FLUSHED.
      bool claimed = false;
      {
        const std::scoped_lock lk(leavingMutex);
        int expected = LEAVING_PENDING;
        claimed = leavingPhases[leaving].compare_exchange_strong(expected, LEAVING_FREE,
                                                                 std::memory_order_seq_cst);
      }
      if (claimed) {
        MIDI::DeviceManager().releaseMidiOutPort(port);
      } else {
        awaitFanout();
        reclaimFlushedPorts();
      }
    }
    return;
  }
}

#endif // YSE_ENABLE_MIDI_DEVICE

void YSE::CLIP::transport::reclaimFlushedPorts() {
#if YSE_ENABLE_MIDI_DEVICE
  // The control thread and the delete pass may both get here; the mutex keeps
  // an entry from being freed and refilled between reading its port and
  // freeing it. The audio thread never takes it.
  std::array<RtMidiOut*, kMaxLeavingPorts> done{};
  {
    const std::scoped_lock lk(leavingMutex);
    for (std::size_t j = 0; j < kMaxLeavingPorts; ++j) {
      if (leavingPhases[j].load(std::memory_order_seq_cst) != LEAVING_FLUSHED) continue;
      // Read before the entry is FREE: disconnectMidiOut() may refill it then.
      done[j] = leavingPorts[j].load(std::memory_order_seq_cst);
      leavingPhases[j].store(LEAVING_FREE, std::memory_order_seq_cst);
    }
  }
  // The note-offs were queued before the entry turned FLUSHED, so the sender
  // closes the port only after them.
  for (RtMidiOut* port : done)
    MIDI::DeviceManager().releaseMidiOutPort(port);
#endif
}

void YSE::CLIP::transport::removeInterface() {
  // The synth interfaces are alive here (the documented contract: a synth
  // outlives its connection to a clip), so posting them is safe. The queue
  // takes a reference on each implementation (issue #1447): the host may
  // destroy the synth once this returns, and the synth manager may then retire
  // and free its implementation before retire() runs, even earlier in the same
  // callback. A block until `detached` keeps the entries, because the synths
  // are still in their slots.
  for (auto& slot : synths) {
    SYNTH::interfaceObject* s = slot.load(std::memory_order_acquire);
    if (s != nullptr) released.post(*s);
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
  clipSink<noSynthFanout> sink{};
  const fanoutScope fanout(fanoutBusy);
#if YSE_ENABLE_MIDI_DEVICE
  // The transport still holds its references on these ports, and on the ones
  // it let go of; it gives them back when it is freed, after these note-offs
  // are queued (issues #1407, #1443).
  loadBlockPorts();
  primeMidi(sink.midi, blockPorts, portNoted, true, nextDueNs);
#endif
  // Every synth, the connected ones included (removeInterface() queued them),
  // and the ports disconnected before the clip was destroyed. All of them:
  // nothing reads a slot after removeInterface(), and the synth interfaces may
  // be gone. Before releaseAll(), which ends the notes.
  releaseLetGo(true, sink.midi);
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

  const CLOCK::domainClock* const c = clock.load(std::memory_order_acquire);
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

void YSE::CLIP::transport::loadBlockSynths() {
  for (std::size_t i = 0; i < kMaxSynths; ++i)
    blockSynths[i] = synths[i].load(std::memory_order_seq_cst);
}

void YSE::CLIP::transport::loadBlockPorts() {
#if YSE_ENABLE_MIDI_DEVICE
  for (std::size_t i = 0; i < kMaxMidiOuts; ++i)
    blockPorts[i] = midiPorts[i].load(std::memory_order_seq_cst);
#endif
}

template <class Midi> void YSE::CLIP::transport::releaseLetGo(bool all, Midi& midi) {
  // A queued synth still in this block's table has not had its slot cleared
  // yet (or was connected again): it keeps hearing this clip, note-offs
  // included, so its entry waits. One that is not was in no table since its
  // slot was cleared, so every note this clip sounds in it is still sounding
  // here. Reading pimpl is safe: the interface is alive while in a slot, and
  // this runs inside the fanout that loaded it.
  released.drainUnless(
      [&](const SYNTH::implementationObject& impl) {
        if (all) return false;
        for (SYNTH::interfaceObject* s : blockSynths) {
          if (s != nullptr && s->pimpl == &impl) return true;
        }
        return false;
      },
      [&](SYNTH::implementationObject& impl) {
        releaseInto([&](int channel, int pitch) { pushNoteOff(impl, channel, pitch, 0.f); });
      });

#if YSE_ENABLE_MIDI_DEVICE
  // The same for the ports, with the slot's reference in the entry keeping
  // each one open. Claimed first, so disconnectMidiOut() cannot give a port
  // back while its note-offs are still being queued.
  for (std::size_t j = 0; j < kMaxLeavingPorts; ++j) {
    if (leavingPhases[j].load(std::memory_order_seq_cst) != LEAVING_PENDING) continue;
    RtMidiOut* port = leavingPorts[j].load(std::memory_order_seq_cst);
    bool connected = false;
    for (RtMidiOut* p : blockPorts)
      connected = connected || p == port;
    if (connected && !all) continue;
    int expected = LEAVING_PENDING;
    if (!leavingPhases[j].compare_exchange_strong(expected, LEAVING_FLUSHING,
                                                  std::memory_order_seq_cst))
      continue;
    releaseInto([&](int channel, int pitch) {
      midi.sender->tryEnqueue(MIDI::makeNoteOff(port, midi.dueNs, channel, pitch, 0.f));
    });
    leavingPhases[j].store(LEAVING_FLUSHED, std::memory_order_seq_cst);
    reclaimWanted = true;
  }
#else
  (void)midi;
#endif
}

void YSE::CLIP::transport::advanceReleases() {
  const fanoutScope fanout(fanoutBusy);
  if (detached.load(std::memory_order_seq_cst)) return; // retire() follows

  // The targets this block plays into, loaded once inside the fanout so that
  // a disconnect waits for all of it (issue #1443).
  loadBlockSynths();
  loadBlockPorts();

  clipSink<synthFanout> sink{};
  sink.synths.synths = &blockSynths;
#if YSE_ENABLE_MIDI_DEVICE
  // A port releaseLetGo() flushes is not in blockPorts, so its slot was
  // cleared before the load above and its entry is PENDING by now: this sees
  // it, and the note-offs get the block's deadline.
  bool leaving = false;
  for (const auto& phase : leavingPhases)
    leaving = leaving || phase.load(std::memory_order_seq_cst) == LEAVING_PENDING;
  // Absolute send deadline shared by every event this block fires.
  blockHasMidi = primeMidi(sink.midi, blockPorts, portNoted, leaving, nextDueNs);
  blockDueNs = sink.midi.dueNs;
#endif

  releaseLetGo(false, sink.midi);
  openBlock();
  releasePass(sink);
}

void YSE::CLIP::transport::advanceNotes() {
  if (!firing) return;
  const fanoutScope fanout(fanoutBusy);
  if (detached.load(std::memory_order_seq_cst)) return; // retire() follows

  // The block's targets that are still in their slot: one that has been let
  // go of since advanceReleases() may already be gone (issue #1439).
  clipSink<synthFanout> sink{};
  sink.synths.synths = &blockSynths;
  sink.synths.live = &synths;
#if YSE_ENABLE_MIDI_DEVICE
  sink.midi.ports = &blockPorts;
  sink.midi.live = &midiPorts;
  sink.midi.noted = &portNoted;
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
