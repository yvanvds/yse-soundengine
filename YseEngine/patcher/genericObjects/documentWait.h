#pragma once
#include "../messageCause.h"

#include <atomic>
#include <cstdint>

namespace YSE {
  namespace PATCHER {

    /** @brief Say in @p store that the document of @p cause is in it, for the
     *         voices that wait for it. After the store's guard is released: a
     *         voice reads the store as soon as it sees this. Any thread;
     *         wait-free but for another thread that does the same. */
    template <class Store> void RecordDocument(Store& store, const messageCause& cause) {
      std::uint64_t last = store.document.load(std::memory_order_relaxed);
      while (last < cause.message &&
             !store.document.compare_exchange_weak(last, cause.message, std::memory_order_release,
                                                   std::memory_order_relaxed)) {}
    }

    /**
     *  @brief The documents that an object in a synth voice leaves to the patch
     *         (issue #1576).
     *
     *  ``.array.deserialize`` and ``.dict.deserialize`` in a voice do not parse a
     *  document that the host sent for a store with a name: the patch does, and
     *  installs it once. Nor one that a `.loadmess` sent and that the patch or
     *  another voice has parsed (issue #1577). The voice only sends the reference, and must not do
     * that before the store has the new contents. So it waits until ``RecordDocument`` has written
     * the number of the message, or of a later one: the patch refuses a document that comes while
     * it is still parsing another.
     */
    class documentWait {
    public:
      /** @brief Any thread; wait-free but for another call. */
      void Expect(const messageCause& cause) {
        if (cause.message == 0) return;
        depth_.store(cause.depth, std::memory_order_relaxed);
        start_.store(cause.start, std::memory_order_relaxed);
        std::uint64_t last = last_.load();
        while (last < cause.message && !last_.compare_exchange_weak(last, cause.message)) {}
        std::uint64_t none = 0;
        first_.compare_exchange_strong(none, cause.message);
      }

      /** @brief Whether one is waited for. Any thread. */
      bool Waits() const {
        return first_.load() != 0;
      }

      /** @brief Whether the store, which has the document @p installed, has one
       *         that was waited for. Any thread. */
      bool Due(std::uint64_t installed) const {
        const std::uint64_t first = first_.load();
        return first != 0 && installed >= first;
      }

      /** @brief When it has: stop waiting for it, and give what it came from. For
       *         the thread that polls the object. */
      bool Take(std::uint64_t installed, messageCause& cause) {
        if (!Due(installed)) return false;
        cause.depth = depth_.load(std::memory_order_relaxed);
        cause.start = start_.load(std::memory_order_relaxed);
        cause.message = installed;
        first_.store(0);
        // Of the messages after this one, the patch may have taken any. All
        // sequentially consistent: either this sees what Expect() adds now, or
        // Expect() sees that nothing is waited for.
        if (last_.load() > installed) {
          std::uint64_t none = 0;
          first_.compare_exchange_strong(none, installed + 1);
        }
        return true;
      }

    private:
      // The first message whose document has not been seen, or 0, and the last.
      std::atomic<std::uint64_t> first_{0};
      std::atomic<std::uint64_t> last_{0};
      std::atomic<int> depth_{0};
      std::atomic<std::uint64_t> start_{0};
    };

  } // namespace PATCHER
} // namespace YSE
