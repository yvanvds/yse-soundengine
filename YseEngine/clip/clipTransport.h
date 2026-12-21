/*
  ==============================================================================

    clipTransport.h
    Created for issue #250 — clip transport.

  ==============================================================================
*/

#ifndef YSE_CLIP_CLIPTRANSPORT_H
#define YSE_CLIP_CLIPTRANSPORT_H

#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "clip.hpp"
#include "../headers/defines.hpp"
#include "../headers/enums.hpp"
#include "../utils/lfQueue.hpp"
#include "../synth/synth.hpp"
#include "../synth/synthReleaseQueue.h"
#if YSE_ENABLE_MIDI_DEVICE
#include "../midi/midiOutSender.h" // outEvent encoders + the sender hand-off (#350)
#endif

namespace YSE {
  namespace CLOCK {
    class domainClock;
  }

  namespace CLIP {

    /** @brief Audio-thread-owned playback engine for one clip.
     *
     *  Mirrors the MIDI-file playback impl (``MIDI::fileImpl``): the control
     *  thread creates it through the manager and hands it over lock-free, the
     *  audio thread owns the working state and advances it every block, and a
     *  slow-pool job reaps it once the interface is destroyed. The transport
     *  never allocates, locks, or blocks on the audio thread.
     */
    class transport {
    public:
      using EventList = std::vector<clipEvent>;

      explicit transport(clip* head);
      ~transport();

      // ---- control thread --------------------------------------------------

      /** Bind to a domain clock by name. Returns false for an unknown name. */
      bool bind(const std::string& clockName);

      /** Publish a new event list; the audio thread swaps it in at the next
          block boundary. Reclaims buffers the audio thread has retired. */
      void setEvents(const EventList& events);

      void loopLength(double beats) {
        loopBeats.store(beats, std::memory_order_relaxed);
      }

      void connect(SYNTH::interfaceObject* target);
      /** Queue the synth in `released`, clear the slot, then wait out an
          audio-thread fanout that may still be using the synth (issue #1439).
          The next block releases the notes the clip is sounding in it (issue
          #1443). The audio thread never waits. */
      void disconnect(SYNTH::interfaceObject* target);

#if YSE_ENABLE_MIDI_DEVICE
      /** Route playback to an external MIDI-out port (issue #350). `port` is a
          device-manager-owned RtMidi port, resolved on the control thread; the
          transport takes its own reference on it (issue #1407), so the port
          stays open while connected even if the `midiOut` that opened it is
          destroyed. Lazily starts the engine-wide sender thread.
          The audio thread never touches RtMidi: fired events are stamped with
          the block's absolute send time and handed to MIDI::OutSender()'s
          bounded lock-free queue. */
      void connectMidiOut(RtMidiOut* port);
      /** Control thread. Move the slot's reference to `leavingPorts`, clear
          the slot and wait out an audio-thread fanout that may still have read
          it. The next block queues a note-off for each note the clip is
          sounding, and the reference is given back after that (issue #1443):
          here, if the clip never sent the port a note, otherwise by
          reclaimFlushedPorts(). */
      void disconnectMidiOut(RtMidiOut* port);
#endif

      /** Give back the references of let-go ports whose note-offs the audio
          thread has queued (issue #1443). Control thread or slow pool: the
          CLIP manager's delete pass runs it for every transport it keeps. A
          no-op without the MIDI device backend. */
      void reclaimFlushedPorts();

      /** Audio thread: whether a block since the last call queued note-offs
          for a let-go port, so a reclaimFlushedPorts() pass is due. */
      bool takeReclaimRequest() {
        const bool wanted = reclaimWanted;
        reclaimWanted = false;
        return wanted;
      }

      void play() {
        intent.store(SS_WANTSTOPLAY, std::memory_order_release);
        post(commandType::PLAY);
      }
      void stop() {
        intent.store(SS_WANTSTOSTOP, std::memory_order_release);
        post(commandType::STOP);
      }
      // Scheduled start and stop (issue #1428); see YSE::clip for the rules.
      void playAt(double beat) {
        if (std::isfinite(beat)) post(commandType::PLAY_AT, beat);
      }
      void stopAt(double beat) {
        if (std::isfinite(beat)) post(commandType::STOP_AT, beat);
      }
      void cancelPlayAt() {
        post(commandType::CANCEL_PLAY_AT);
      }
      void cancelStopAt() {
        post(commandType::CANCEL_STOP_AT);
      }
      bool isPlaying() const {
        const SOUND_STATUS s = intent.load(std::memory_order_acquire);
        return s == SS_PLAYING || s == SS_WANTSTOPLAY;
      }

      // ---- audio thread ----------------------------------------------------

      /** Advance one audio block: read the clock's beat window and fire the
          events (and note-offs) that fall inside it. The two halves below, for
          a transport that shares its targets with no other. */
      void advance() {
        advanceReleases();
        advanceNotes();
      }

      /** First half of a block: act on the commands, starts and stops that are
          due and send the note-offs. The manager runs it for every transport
          before any advanceNotes(), so a clip that stops on a beat releases its
          notes ahead of the note-ons of a clip that starts there, whatever
          order the transports are in (issue #1428). */
      void advanceReleases();

      /** Second half: send the note-ons of a transport that plays on. */
      void advanceNotes();

      /** Last block of an orphaned transport (interface destroyed, issue #975):
          release every note still sounding, as a processed stop() does.
          Called by the manager on the audio thread just before it retires the
          transport. Synth note-offs go to the implementations in `released`,
          never through the synth interfaces: the caller may destroy a synth
          right after the clip, before this block runs. That holds the synths
          connected when the clip went, which removeInterface() queued (issue
          #1447), and those disconnected before and not yet released (issue
          #1443). */
      void retire();

      // ---- lifecycle (mirrors MIDI::fileImpl) ------------------------------

      /** Orphan the transport (control thread, from ~clip). Queues the
          connected synths in `released` for retire() first, while their
          interfaces are alive (issue #1447), then stops the audio thread using
          the synth interfaces and waits for a block that still may (issue
          #1439). Last, the head store: the transport may be freed once that is
          stored. */
      void removeInterface();
      bool hasInterface() const {
        return head.load() != nullptr;
      }
      /** Session teardown, for an orphan freed without retire() (issue
          #1450): gives back the synth references `released` holds, without
          the note-offs. Control thread, no audio thread running, before the
          transport is freed. The destructor does not: at static destruction
          the synth manager may be gone already. */
      void discardReleases() {
        released.discard();
      }
      void setStatus(OBJECT_IMPLEMENTATION_STATE value) {
        objectStatus.store(value);
      }
      /** The CLIP manager's delete-pass predicate. A transport that stays
          gives back the ports it has finished with on the way (issue #1443):
          the pass is the slow-pool visit the audio thread asks for through
          takeReclaimRequest(). */
      static bool canBeDeleted(transport& t) {
        if (t.objectStatus.load() == OBJECT_DELETE) return true;
        t.reclaimFlushedPorts();
        return false;
      }

      // ---- timing core (audio thread; templated for unit tests) ------------

      /** Fire every note-off and note-on whose crossing falls in the half-open
          beat window ``(from, to]`` on ``sink``. Note-offs are emitted before
          note-ons so a same-block retrigger releases the old note first.
          ``sink`` must expose the YSE::synth note API (noteOn / noteOff /
          pitchWheel) — the real audio path passes a synth fan-out; tests pass a
          recording sink. Pure function of the audio-thread-owned state; no
          allocation, no locking. The block path below runs the same two steps
          apart, with the scheduled starts and stops in between. */
      template <class Sink> void evaluateWindow(Sink& sink, double from, double to) {
        releaseDue(sink, to);
        fireRange(sink, {from, false}, {to, true});
      }

      /** Read the bound clock's beat window for this block and adopt a pending
          event list. First step of a block; releasePass and startPass follow. */
      void openBlock();

      /** Apply the queued commands, then walk the block's beat window: send the
          note-offs that are due and act on a scheduled start or stop inside it
          (issue #1428). Playback that ends in this block fires its last
          note-ons here as well, because they have to go out before the
          note-offs that end it. */
      template <class Sink> void releasePass(Sink& sink) {
        firing = false;
        bool seeding = false; // play() in this block: firing starts with the next
        command c;
        while (commands.try_pop(c))
          apply(sink, c, seeding);

        if (windowOpen) {
          if (window.to > window.from) {
            walkWindow(sink, seeding);
          } else if (stopPending && stopBeat <= window.to) {
            // Clock paused (tempo 0) or running backwards: nothing new fires and
            // a start keeps waiting, but a stop whose beat has been reached must
            // not leave its notes hanging until the clock moves on.
            if (startPending && startBeat < stopBeat) startPending = false;
            stopPending = false;
            if (running) releaseAll(sink);
            running = false;
          }
        }
        publishRunning();
      }

      /** Fire the note-ons of a transport that is still playing at the end of
          the block. Last step of a block. */
      template <class Sink> void startPass(Sink& sink) {
        if (!firing) return;
        firing = false;
        fireRange(sink, fireFrom, {window.to, true});
      }

      /** Release every sounding note (stop / teardown). */
      template <class Sink> void releaseAll(Sink& sink) {
        for (auto& n : sounding) {
          if (n.active) {
            sink.noteOff(n.channel, n.pitch, 0.f);
            n.active = false;
          }
        }
      }

      /** Call ``noteOff(channel, pitch)`` for every sounding note, which stays
          sounding: the targets the clip still plays into end it as usual. For
          a target the clip has let go of (issue #1443). */
      template <class NoteOff> void releaseInto(NoteOff&& noteOff) const {
        for (const auto& n : sounding) {
          if (n.active) noteOff(n.channel, n.pitch);
        }
      }

      // Test seam: drive the audio-thread window directly.
      void setLoopForTest(double beats) {
        loopBeats.store(beats, std::memory_order_relaxed);
      }
      void adoptEventsForTest(const EventList& events) {
        delete current;
        current = new EventList(events);
      }

    private:
      // One end of a beat range, and whether the beat itself belongs to it.
      struct beatEdge {
        double beat = 0.0;
        bool inclusive = false;
      };
      struct beatWindow {
        double from = 0.0; // exclusive
        double to = 0.0; // inclusive
      };

      enum class commandType { PLAY, STOP, PLAY_AT, STOP_AT, CANCEL_PLAY_AT, CANCEL_STOP_AT };
      struct command {
        commandType type = commandType::STOP;
        double beat = 0.0;
      };

      void post(commandType type, double beat = 0.0) {
        std::scoped_lock lk(commandMutex);
        commands.push({type, beat});
      }

      // Release notes whose scheduled off-beat has passed. Driven by each note's
      // own recorded off-beat, so a note dropped from a swapped-in list is still
      // released on time.
      template <class Sink> void releaseDue(Sink& sink, double to) {
        for (auto& n : sounding) {
          if (n.active && n.offBeat <= to) {
            sink.noteOff(n.channel, n.pitch, 0.f);
            n.active = false;
          }
        }
      }

      // Fire note-ons for every event occurrence between two clock beats. Event
      // times count from `origin`. A clip started with playAt has no
      // occurrences before its origin, also when the clock is run back past it.
      template <class Sink> void fireRange(Sink& sink, beatEdge from, beatEdge to) {
        if (current == nullptr) return;
        if (anchored && origin > from.beat) from = {origin, true};
        const auto started = [&](double b) {
          return from.inclusive ? b >= from.beat : b > from.beat;
        };
        const auto ended = [&](double b) { return to.inclusive ? b > to.beat : b >= to.beat; };

        const double loop = loopBeats.load(std::memory_order_relaxed);
        for (const clipEvent& e : *current) {
          if (loop > 0.0) {
            double s0 = std::fmod(e.startBeat, loop);
            if (s0 < 0.0) s0 += loop;
            const double first = origin + s0;
            // The last occurrence at or before `from`, give or take one when the
            // division rounds; step on to the first one in range.
            double k = std::floor((from.beat - first) / loop);
            for (int step = 0; step < 2 && !started(first + k * loop); ++step)
              k += 1.0;
            for (int guard = 0; guard < kMaxOccurrencesPerBlock; ++guard) {
              const double occ = first + k * loop;
              if (ended(occ)) break;
              fireNoteOn(sink, e, occ + e.durationBeats);
              k += 1.0;
            }
          } else {
            // No looping: fire once when its start falls in the range.
            const double start = origin + e.startBeat;
            if (started(start) && !ended(start)) fireNoteOn(sink, e, start + e.durationBeats);
          }
        }
      }

      template <class Sink> void apply(Sink& sink, const command& c, bool& seeding) {
        switch (c.type) {
        case commandType::PLAY:
          running = true;
          anchored = false;
          origin = 0.0;
          startPending = false;
          seeding = true;
          settle(SS_WANTSTOPLAY, SS_PLAYING);
          break;
        case commandType::STOP:
          releaseAll(sink);
          running = false;
          startPending = false;
          stopPending = false;
          settle(SS_WANTSTOSTOP, SS_STOPPED);
          break;
        case commandType::PLAY_AT:
          startBeat = c.beat;
          startPending = true;
          break;
        case commandType::STOP_AT:
          stopBeat = c.beat;
          stopPending = true;
          break;
        case commandType::CANCEL_PLAY_AT:
          startPending = false;
          break;
        case commandType::CANCEL_STOP_AT:
          stopPending = false;
          break;
        }
      }

      // Act on the starts and stops due in this block, in beat order. A stop and
      // a start on the same beat restart the clip, so the stop goes first.
      template <class Sink> void walkWindow(Sink& sink, bool seeding) {
        if (running) releaseDue(sink, window.to);
        fireFrom = {seeding ? window.to : window.from, false};
        for (;;) {
          const bool stopDue = stopPending && stopBeat <= window.to;
          const bool startDue = startPending && startBeat <= window.to;
          if (stopDue && (!startDue || stopBeat <= startBeat)) {
            stopPending = false;
            endRun(sink, stopBeat);
          } else if (startDue) {
            startPending = false;
            endRun(sink, startBeat); // a clip that plays already starts over here
            running = true;
            anchored = true;
            origin = startBeat;
            // A start at or after the window's first beat plays its own beat 0;
            // one further back joins in phase, without the events it missed.
            fireFrom = {window.from, startBeat >= window.from};
          } else {
            break;
          }
        }
        firing = running;
      }

      // End the current run at `beat`: fire what this block still holds before
      // it, then release everything.
      template <class Sink> void endRun(Sink& sink, double beat) {
        if (!running) return;
        fireRange(sink, fireFrom, {beat, false});
        releaseAll(sink);
        running = false;
      }

      // Move `intent` on from `from`, unless the control thread has asked for
      // something else in the meantime: its command is still in the queue then.
      void settle(SOUND_STATUS from, SOUND_STATUS to) {
        intent.compare_exchange_strong(from, to, std::memory_order_acq_rel);
      }
      // Show a scheduled start or stop that took effect in isPlaying().
      void publishRunning() {
        if (running)
          settle(SS_STOPPED, SS_PLAYING);
        else
          settle(SS_PLAYING, SS_STOPPED);
      }

      struct soundingNote {
        bool active = false;
        int channel = 0;
        int pitch = 0;
        double offBeat = 0.0;
      };

      // Bounded — no allocation on the audio thread. 256 simultaneous notes is
      // far beyond any musical clip; extra note-ons past capacity are dropped.
      static constexpr std::size_t kMaxSounding = 256;
      std::array<soundingNote, kMaxSounding> sounding;
      // Caps the per-event occurrence loop so a pathological tiny loop length /
      // huge tempo can't spin unbounded on the audio thread.
      static constexpr int kMaxOccurrencesPerBlock = 64;

      template <class Sink> void fireNoteOn(Sink& sink, const clipEvent& e, double offBeat) {
        soundingNote* slot = nullptr;
        for (auto& n : sounding) {
          if (!n.active) {
            slot = &n;
            break;
          }
        }
        if (slot == nullptr) return; // table full — drop rather than allocate
        if (e.pitchBend != 0.f) sink.pitchWheel(e.channel, e.pitchBend);
        sink.noteOn(e.channel, e.pitch, e.velocity);
        slot->active = true;
        slot->channel = e.channel;
        slot->pitch = e.pitch;
        slot->offBeat = offBeat;
      }

      // Wait until the audio thread is out of any fanout that may have read a
      // slot, or `detached`, before this call changed it (control thread only).
      void awaitFanout() const;

      // Audio thread, first thing in a fanout: copy the slots into
      // `blockSynths` / `blockPorts`.
      void loadBlockSynths();
      void loadBlockPorts();

      // Audio thread: release the clip's sounding notes in the synths and ports
      // it has let go of (issue #1443). A target still in this block's tables
      // keeps its entry, unless `all` (retire(), which reads no slot).
      template <class Midi> void releaseLetGo(bool all, Midi& midi);

      // Drain the audio-thread-retired buffers and delete them (control thread).
      void reclaimRetired();

      // Interface backpointer. Nulled by the control thread in removeInterface()
      // while the audio thread reads it in hasInterface() (mirrors #190).
      std::atomic<clip*> head;
      std::atomic<OBJECT_IMPLEMENTATION_STATE> objectStatus;

      // Bound domain clock. Stored with release on the control thread in bind()
      // and loaded with acquire on the audio thread in openBlock(): a clip hands
      // its transport to the audio thread in its constructor, so a block can
      // read this while create() writes it (issue #1444). The acquire load also
      // orders the clock's construction before the audio thread's first use.
      std::atomic<CLOCK::domainClock*> clock{nullptr};

      // The transport's share of the lifetime of every clock it has bound
      // (issue #707). Holding a share is what stops `destroyClock` freeing the
      // clock `clock` points at; a destroyed clock stops advancing, so
      // advance() reads a frozen beat instead of freed memory.
      //
      // Append-only, and released as a whole in the destructor rather than per
      // rebind: bind() publishes the new pointer without any handshake, so the
      // audio thread may still read a displaced one for a block, and dropping
      // that share here is precisely the free this member exists to prevent.
      // The destructor runs on the slow pool after the audio thread has retired
      // the transport, which is the one moment nobody can still be reading.
      // Growth is bounded by the number of *distinct* clocks one transport ever
      // binds — rebinding the same clock adds nothing. Control thread only.
      std::vector<std::shared_ptr<CLOCK::domainClock>> boundClocks;

      // What isPlaying() reports. The control thread stores the WANTS* values,
      // the audio thread settles them; what to do travels through `commands`.
      std::atomic<SOUND_STATUS> intent;

      // Transport commands (control -> audio), applied in the order they were
      // given at the top of the next block (issue #1428). A queue rather than
      // one atomic per setting, because a start and a stop only mean something
      // in order: stop() cancels the playAt before it and not the one after.
      // The mutex serialises the producers only, the audio thread never takes
      // it; pushing may allocate, which is fine on a control thread.
      lfQueue<command> commands;
      std::mutex commandMutex;

      // ---- audio-thread playback state ---------------------------------------
      bool running = false; // between a start and a stop
      bool anchored = false; // started by playAt, so nothing lies before `origin`
      double origin = 0.0; // clock beat the event times count from
      bool startPending = false;
      double startBeat = 0.0;
      bool stopPending = false;
      double stopBeat = 0.0;

      // This block's window on the clock, set by openBlock().
      const CLOCK::domainClock* windowClock = nullptr; // clock `window` was read from
      bool windowOpen = false; // a clock is bound
      beatWindow window;
      bool firing = false; // startPass has note-ons to look for ...
      beatEdge fireFrom; // ... from here to the end of the window

      std::atomic<double> loopBeats;

      // ---- event-list double buffer ----------------------------------------
      // Control thread publishes into `incoming`; the audio thread swaps it into
      // `current` at a block boundary and pushes the displaced buffer into
      // `retired` for the control thread to delete. No free ever on the audio
      // thread.
      std::atomic<const EventList*> incoming;
      const EventList* current = nullptr; // audio-thread owned
      lfQueue<const EventList*> retired;

      // Connected synths (caller-owned lifetime; fixed atomic table so
      // connect/disconnect never lock and advance() never allocates).
      static constexpr std::size_t kMaxSynths = 8;
      std::array<std::atomic<SYNTH::interfaceObject*>, kMaxSynths> synths;

      // Audio thread: the synth slots as advanceReleases() loaded them. The
      // whole of advanceReleases() plays into these, and advanceNotes() into
      // those that are still in their slot. So a synth has every note-off this
      // clip sends until the first block that starts without it, and that
      // block finds it in `released` (issue #1443).
      std::array<SYNTH::interfaceObject*, kMaxSynths> blockSynths{};

      // Synths disconnect() let go of, waiting for the audio thread to release
      // the notes this clip sounds in them (issue #1443). Holds their
      // implementations, since the host may destroy the interfaces once
      // disconnect() returns. An entry stays while its synth is still in
      // `blockSynths`: disconnect() queues it before clearing the slot.
      // removeInterface() queues every connected synth here too, for retire()
      // (issue #1447). The queue's reference is what keeps each implementation
      // alive until then: the synth manager may retire a destroyed synth's
      // implementation, and its delete job free it, earlier in the very
      // callback that runs retire().
      SYNTH::releaseQueue released;

      // Audio thread: a block queued note-offs for a let-go port since the
      // last takeReclaimRequest().
      bool reclaimWanted = false;

      // True while the audio thread is inside advanceReleases(), advanceNotes()
      // or retire(), the only places that read `synths` and `midiPorts` and
      // deliver to them. A disconnect clears its slot and then waits for this to
      // read false: after that the audio thread no longer uses the synth (issue
      // #1439), and no message for a port can still be queued, which is what
      // lets the sender close the port once its queue has drained (issue #1407).
      // Both sides are seq_cst: the store-then-load pairs on the two threads
      // need a single total order to rule out both missing each other.
      std::atomic<bool> fanoutBusy{false};

      // Set by removeInterface(), same handshake: from then on the audio thread
      // only runs retire() on this transport (issue #1439). `head` cannot play
      // this part, because the manager may free the transport once it is null.
      std::atomic<bool> detached{false};

#if YSE_ENABLE_MIDI_DEVICE
      // Connected external MIDI-out ports (issue #350). Device-manager-owned
      // RtMidi ports; same fixed atomic table pattern as `synths`. Each slot
      // holds one device-manager reference, given back by disconnectMidiOut or
      // the destructor (issue #1407).
      static constexpr std::size_t kMaxMidiOuts = 4;
      std::array<std::atomic<RtMidiOut*>, kMaxMidiOuts> midiPorts;

      // Audio thread: the port slots as advanceReleases() loaded them, used as
      // `blockSynths` is (issue #1443).
      std::array<RtMidiOut*, kMaxMidiOuts> blockPorts{};

      // Set by the audio thread when it sends a note-on to the port in the
      // same slot, cleared by connectMidiOut(). A port that never had one is
      // owed no note-off, so disconnectMidiOut() can give it back at once.
      std::array<std::atomic<bool>, kMaxMidiOuts> portNoted;

      // Ports disconnectMidiOut() let go of, each with the slot's reference,
      // until the audio thread has queued their note-offs (issue #1443). The
      // phase says who may touch an entry: the control thread fills a FREE one
      // and makes it PENDING; the audio thread claims a PENDING one
      // (FLUSHING), queues the note-offs and leaves it FLUSHED; whoever moves
      // it from FLUSHED (or, for a port owed nothing, from PENDING) back to
      // FREE gives the reference back. More entries than slots, so a port
      // let go of, reconnected and let go of again before a block still finds
      // room.
      enum leavingPhase : int { LEAVING_FREE, LEAVING_PENDING, LEAVING_FLUSHING, LEAVING_FLUSHED };
      static constexpr std::size_t kMaxLeavingPorts = 8;
      std::array<std::atomic<RtMidiOut*>, kMaxLeavingPorts> leavingPorts;
      std::array<std::atomic<int>, kMaxLeavingPorts> leavingPhases;
      // Serialises the control thread and the delete pass over the entries.
      std::mutex leavingMutex;

      // Audio-thread: absolute send deadline for the next firing block. All
      // events fired in one block share the block's deadline — block-accurate,
      // the same granularity as the internal synth sink, and it preserves the
      // note-off-before-note-on ordering evaluateWindow guarantees (per-event
      // sub-block stamps could reorder same-pitch off/on pairs in the sender
      // and hang notes). Paced forward one block per rendered block (#944),
      // resynced to `now` when the audio thread fell behind, so the blocks of
      // one large callback, or a burst of catch-up callbacks, do not bunch
      // messages on the wire.
      std::int64_t nextDueNs = 0;
      // This block's deadline, carried from advanceReleases() to advanceNotes().
      std::int64_t blockDueNs = 0;
      bool blockHasMidi = false;
#endif
    };

  } // namespace CLIP
} // namespace YSE

#endif // YSE_CLIP_CLIPTRANSPORT_H
