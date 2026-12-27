/*
  ==============================================================================

    midiOutSender.h
    Created for issue #350 — clip transport external MIDI-out sink.

    The clip transport decides event timing block-accurately on the audio
    thread, but an RtMidi send cannot happen on the audio callback without
    reintroducing the jitter the transport exists to remove. This module is
    the hand-off: the audio thread pushes absolute-time-stamped MIDI messages
    onto a bounded lock-free SPSC queue (wait-free, no allocation), and a
    dedicated sender thread drains the queue and performs the RtMidi sends
    when each message comes due.

    Producer/consumer contract: every clip transport advances on the single
    audio thread (CLIP::Manager().update()), so the audio thread is the sole
    producer; the sender thread is the sole consumer. That satisfies the SPSC
    requirement of lfQueue with any number of concurrent clips.

    Immediate lane (issue #949): the patcher's `.midiout` sends a message the
    moment its inlet receives one, on whichever thread dispatched it —
    routinely the audio callback, but not only. Those messages have no
    deadline and may be any length up to a system-exclusive dump, and there is
    more than one possible producer thread, so they travel on a second,
    multi-producer queue of full-length messages that the same worker drains
    first on every pass. Sends from one producer keep their order.

    Closing a port (issue #1407): a port's last holder releasing it does not
    close it, because messages for it may still be queued here. The release
    asks this sender instead (``requestClose``), which closes the port once
    it has sent everything either queue held when the request was made.

  ==============================================================================
*/

#ifndef YSE_MIDI_MIDIOUTSENDER_H
#define YSE_MIDI_MIDIOUTSENDER_H

#include "../headers/defines.hpp"
#if YSE_ENABLE_MIDI_DEVICE

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <thread>
#include <vector>

#include "../utils/lfQueue.hpp"
#include "../utils/mpmcQueue.hpp"

/// @cond INTERNAL
class RtMidiOut;
/// @endcond

namespace YSE {
  namespace MIDI {

    /** @brief steady_clock now, in nanoseconds — the timebase for outEvent::dueNs. */
    inline std::int64_t nowNs() {
      return std::chrono::duration_cast<std::chrono::nanoseconds>(
                 std::chrono::steady_clock::now().time_since_epoch())
          .count();
    }

    /** @brief One scheduled outbound MIDI message.
     *
     *  ``port`` is a device-manager-owned RtMidi port (see
     *  ``MIDI::deviceManager::acquireMidiOutPort``). It stays open while this
     *  event is queued even if every holder releases it, because the device
     *  manager leaves the close to the sender, which makes it only after the
     *  event is sent (issue #1407). ``dueNs`` is an absolute
     *  steady_clock deadline (see ``nowNs()``); the sender never sends early. */
    struct outEvent {
      std::int64_t dueNs = 0;
      RtMidiOut* port = nullptr;
      unsigned char bytes[3] = {0, 0, 0};
      unsigned char len = 0;
    };

    /** @brief Longest message the immediate lane carries — the patcher's
     *         byte-list limit, so anything `.midiout` can read fits whole. */
    constexpr std::size_t kRawEventMax = 256;

    /** @brief One outbound MIDI message of any length up to ``kRawEventMax``,
     *         sent as soon as the sender reaches it (issue #949).
     *
     *  ``port`` carries the same lifetime guarantee as ``outEvent::port``: a
     *  device-manager-owned port that is not closed while this is queued. */
    struct rawEvent {
      RtMidiOut* port = nullptr;
      std::uint16_t len = 0;
      unsigned char bytes[kRawEventMax] = {};
    };

    // ---- message encoders (pure functions; RT-safe) --------------------------
    // `channel` is 1..16 (the YSE::clipEvent convention), clamped; `pitch` is
    // clamped to 0..127; `velocity` is normalized [0, 1] and mapped to 0..127;
    // `bend` is normalized [-1, 1] and mapped to the 14-bit pitch-wheel range
    // (0 -> center 8192).
    outEvent makeNoteOn(RtMidiOut* port, std::int64_t dueNs, int channel, int pitch,
                        float velocity);
    outEvent makeNoteOff(RtMidiOut* port, std::int64_t dueNs, int channel, int pitch,
                         float velocity);
    outEvent makePitchWheel(RtMidiOut* port, std::int64_t dueNs, int channel, float bend);

    /** @brief Dedicated MIDI-out sender thread + bounded hand-off queue.
     *
     *  ``tryEnqueue`` is the audio-thread side: wait-free, never allocates,
     *  returns false (dropping the message) when the queue is full. The worker
     *  thread pops messages, waits until each one's ``dueNs``, and sends it on
     *  its RtMidi port. Messages with equal deadlines are sent in queue (FIFO)
     *  order, which preserves the transport's note-off-before-note-on ordering
     *  within a block.
     *
     *  ``start`` / ``stop`` are control-thread calls. ``stop`` joins the worker
     *  and then flushes everything still queued immediately (chiefly the
     *  note-offs a stopping clip released), so shutdown never leaves notes
     *  hanging on external hardware.
     *
     *  ``requestClose`` is how a released port gets closed (issue #1407): the
     *  request records how many messages each queue had taken in, and the
     *  port is closed once that many have been sent — both queues are FIFO, so
     *  that covers every message queued for it before the release.
     */
    class outSender {
    public:
      /** Test seam: when installed, messages are delivered to the hook (on the
          sender thread, or on the flushing thread during stop()) instead of
          being sent to RtMidi — the event's port is never dereferenced. */
      using SendHook = void (*)(const outEvent&, void* user);

      outSender();
      ~outSender();

      outSender(const outSender&) = delete;
      outSender& operator=(const outSender&) = delete;

      /** Control thread. Spawn the worker; idempotent while running. */
      void start();

      /** Control thread. Stop + join the worker, then flush the queue and
          close every released port it held up. Safe to call when never
          started; a later start() spawns a fresh worker. */
      void stop();

      /** The exit of the process, for the one ``OutSender()`` returns (issue
          #1580): stop the worker and send what is queued, for good. A later
          start() does nothing. Closes no port, as
          ``deviceManager::shutdown`` follows. */
      void finish();

      bool isRunning() const {
        return running.load(std::memory_order_acquire);
      }

      /** Audio thread. Wait-free enqueue; false = queue full, message dropped. */
      bool tryEnqueue(const outEvent& e) {
        if (!queue.try_push(e)) return false;
        scheduledTaken.fetch_add(1, std::memory_order_release);
        return true;
      }

      /** Any thread, including the audio callback (issue #949). Queue
          @p length bytes for @p port to be sent as soon as the worker reaches
          them. Lock-free, never allocates. Returns false — nothing queued — for
          a null port, an empty message, one longer than ``kRawEventMax``, or a
          full queue; the caller has already refused the first three. */
      bool tryEnqueueNow(RtMidiOut* port, const unsigned char* data, std::size_t length);

      /** Never the audio thread (it takes a lock and may allocate). Close
          @p port once every message either queue took in before this call
          has been sent, by calling
          ``deviceManager::finishMidiOutPortClose(port, generation)`` — on the
          worker, or right here when the worker is not running and nothing
          queued is still owed to the wire. Called by
          ``deviceManager::releaseMidiOutPort`` (issue #1407). */
      void requestClose(RtMidiOut* port, std::uint64_t generation);

      /** Close requests still waiting for their messages to be sent.
          Diagnostics / tests. */
      std::size_t pendingCloses();

      /** Test seam for the immediate lane, like ``setSendHookForTest``. */
      using RawSendHook = void (*)(const rawEvent&, void* user);

      /** Test seam: when installed, a due close is delivered to the hook
          instead of the device manager. */
      using CloseHook = void (*)(RtMidiOut* port, std::uint64_t generation, void* user);

      void setSendHookForTest(SendHook h, void* user) {
        hookUser.store(user, std::memory_order_release);
        hook.store(h, std::memory_order_release);
      }

      void setRawSendHookForTest(RawSendHook h, void* user) {
        rawHookUser.store(user, std::memory_order_release);
        rawHook.store(h, std::memory_order_release);
      }

      void setCloseHookForTest(CloseHook h, void* user) {
        closeHookUser.store(user, std::memory_order_release);
        closeHook.store(h, std::memory_order_release);
      }

    private:
      void run();
      void send(const outEvent& e);
      void sendRaw(const rawEvent& e);
      // Pop and send everything on the immediate lane. Sole consumer: the
      // worker, or stop() once the worker is joined.
      void drainImmediate();
      // stop() without the close pass: what finish() and the destructor run.
      void halt();
      // Close every requested port whose messages have all been sent.
      void processCloses();

      // Bounded: the audio thread only ever try_pushes. 1024 in-flight messages
      // is far beyond a block's worth of clip events; overflow drops.
      static constexpr std::size_t kQueueCapacity = 1024;
      lfQueue<outEvent> queue{kQueueCapacity};

      // The immediate lane: multi-producer because a patcher handler runs on
      // whichever thread dispatched it. Drained on every worker pass (at most
      // ~1 ms apart), so 512 messages is several hundred per millisecond of
      // headroom; overflow drops and the producer counts it.
      static constexpr std::size_t kImmediateCapacity = 512;
      mpmcQueue<rawEvent> immediate{kImmediateCapacity};

      // Messages taken in by `queue` (producer side) and sent from each queue
      // (consumer side), all wrapping. A close request snapshots the two
      // taken-in counts; the port closes once the sent counts reach them.
      std::atomic<std::size_t> scheduledTaken{0};
      std::atomic<std::size_t> scheduledSent{0};
      std::atomic<std::size_t> immediateSent{0};

      struct closeRequest {
        RtMidiOut* port = nullptr;
        std::uint64_t generation = 0;
        std::size_t scheduledMark = 0;
        std::size_t immediateMark = 0;
      };
      std::mutex closeMutex;
      std::vector<closeRequest> closes; // guarded by closeMutex
      // closes.size(), readable without the lock so the worker's pass costs
      // one load when nothing is waiting.
      std::atomic<std::size_t> closesWaiting{0};

      std::thread worker;
      std::atomic<bool> running{false};
      // Held over the spawn in start(), so none can follow finish().
      std::mutex startMutex;
      bool finished = false; // guarded by startMutex

      std::atomic<SendHook> hook{nullptr};
      std::atomic<void*> hookUser{nullptr};
      std::atomic<RawSendHook> rawHook{nullptr};
      std::atomic<void*> rawHookUser{nullptr};
      std::atomic<CloseHook> closeHook{nullptr};
      std::atomic<void*> closeHookUser{nullptr};
    };

    /** @brief The engine-wide sender instance. Lazily started by the first
     *         clip-transport MIDI-out connect; stopped from global::close(), and
     *         finished at exit by ``DeviceManager()``, just before the ports close. */
    outSender& OutSender();

  } // namespace MIDI
} // namespace YSE

#endif // YSE_ENABLE_MIDI_DEVICE
#endif // YSE_MIDI_MIDIOUTSENDER_H
