/*
  ==============================================================================

    synthReleaseQueue.h
    Synths an audio-thread producer has let go of, waiting for their release.

    Issue #1442. A producer that plays into synths on the audio thread (a MIDI
    file, a clip) stops using a synth when the host disconnects it or destroys
    the producer. Notes it started in that synth still need their note-offs,
    and two rules decide how they get there:

      * Only the audio thread may push them. A synth's inbox is SPSC, and the
        audio thread is the producer for a synth these objects play into.
      * The synth interface may be gone by the time the audio thread runs:
        disconnect() and the producer's destructor wait for the audio thread
        and return, and the host may destroy the synth right after.

    So the control thread posts the synth here while the interface is still
    alive. post() reads its implementation and takes a reference on it, the
    one a player holds (issue #1181), so the synth manager does not free the
    implementation while it waits. On its next block the audio thread drains
    the queue: the producer pushes its note-offs onto each implementation,
    then the queue drops the reference.

    One control thread posts, one audio thread drains. Lock-free and
    allocation-free on both sides.

  ==============================================================================
*/

#ifndef YSE_SYNTH_SYNTHRELEASEQUEUE_H
#define YSE_SYNTH_SYNTHRELEASEQUEUE_H

#include <array>
#include <atomic>
#include <cstddef>

#include "synth.hpp"

namespace YSE {
  namespace SYNTH {

    class releaseQueue {
    public:
      /** More than the producers' own synth tables (8), so a synth that is
          disconnected, reconnected and disconnected again before the audio
          thread runs still finds room. */
      static constexpr std::size_t kCapacity = 16;

      releaseQueue();
      ~releaseQueue() = default; // leaves its entries alone, see discard()
      releaseQueue(const releaseQueue&) = delete;
      releaseQueue& operator=(const releaseQueue&) = delete;
      releaseQueue(releaseQueue&&) = delete;
      releaseQueue& operator=(releaseQueue&&) = delete;

      /** Control thread, while ``target`` is alive. Queues its implementation
          and takes a reference on it. Post before the producer stops reading
          the synth (the slot store): the audio thread then finds the synth in
          one place or the other. Every access is seq_cst for that reason.
          @return false when ``target`` has no implementation (nothing can be
          sounding in it) or the queue is full (logged). */
      bool post(const interfaceObject& target);

      /** Audio thread. Calls ``release(implementationObject&)`` once for each
          posted synth, then drops the reference post() took. */
      template <class Release> void drain(Release&& release) {
        for (auto& entry : entries) {
          if (entry.load(std::memory_order_seq_cst) == nullptr) continue;
          implementationObject* impl = entry.exchange(nullptr, std::memory_order_seq_cst);
          release(*impl);
          letGo(*impl);
        }
      }

      /** Audio thread. As drain(), but an entry for which ``keep(impl)`` is
          true stays queued for a later drain: the producer is still playing
          into that synth, because the slot store that follows post() has not
          happened yet (issue #1443). Only drain() empties an entry and post()
          only fills an empty one, so the entry cannot change in between. */
      template <class Keep, class Release> void drainUnless(Keep&& keep, Release&& release) {
        for (auto& entry : entries) {
          implementationObject* impl = entry.load(std::memory_order_seq_cst);
          if (impl == nullptr || keep(*impl)) continue;
          entry.store(nullptr, std::memory_order_seq_cst);
          release(*impl);
          letGo(*impl);
        }
      }

      /** Control thread, with no audio thread running (session teardown),
          for a producer freed without its last drain (issue #1450). Empties
          every entry without releasing its notes, which only the audio thread
          may push, and drops the reference post() took, so the synth manager
          can reclaim the implementation.

          Not from the destructor: a producer freed at static destruction may
          outlive ``SYNTH::Manager()`` and the implementations it owns. There
          the entries are left alone, and the synth manager frees the
          implementations whatever their references. */
      void discard() {
        for (auto& entry : entries) {
          implementationObject* impl = entry.exchange(nullptr, std::memory_order_seq_cst);
          if (impl != nullptr) letGo(*impl);
        }
      }

    private:
      // Drops the reference and asks the synth manager for a delete pass: one
      // may already have skipped the implementation on our account.
      static void letGo(implementationObject& impl);

      // Written non-null only by post(), nulled only by drain() (and discard(),
      // when no drain can run).
      std::array<std::atomic<implementationObject*>, kCapacity> entries;
    };

  } // namespace SYNTH
} // namespace YSE

#endif // YSE_SYNTH_SYNTHRELEASEQUEUE_H
