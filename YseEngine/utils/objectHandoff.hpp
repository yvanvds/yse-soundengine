/*
  ==============================================================================

    objectHandoff.hpp
    Created: for issue #1607 — a player's streams, a playlist's clips and a
    sampler's voices on their way to the audio thread.

  ==============================================================================
*/

#ifndef YSE_UTILS_OBJECTHANDOFF_HPP_INCLUDED
#define YSE_UTILS_OBJECTHANDOFF_HPP_INCLUDED

#include <atomic>
#include <memory>

namespace YSE {

  // Hands objects from the control side to the audio thread, without a lock, for
  // an audio thread that needs the new object and the old one at the same time:
  // take() gives it the new one, and it lets go of the old one with retire() when
  // it is done with both. (snapshotHandoff is the simpler one, for a value that
  // is only read.) The audio thread neither allocates nor frees.
  //
  // What it let go waits in a list, linked through `T::older` (a T*, null in a new
  // T), until the control side frees it. So take() never waits for the control
  // side, and the object published last is always the next one taken (issue
  // #1607). The list is short: each publish() frees it, and until the next one the
  // audio side can let go of three at most.
  //
  // The control side is one thread at a time, and so is the audio side.
  // `Atomic` is there for the test, which runs one side between two steps of the
  // other.
  template <class T, template <class> class Atomic = std::atomic> class objectHandoff {
  public:
    objectHandoff() = default;
    // With neither side running any more. What the audio side has in use is its own.
    ~objectHandoff() {
      delete incoming.load(std::memory_order_acquire); // NOLINT(cppcoreguidelines-owning-memory)
      collect();
    }
    objectHandoff(const objectHandoff&) = delete;
    objectHandoff& operator=(const objectHandoff&) = delete;

    // Control side: `next` is what take() gives from now on. One that was not
    // taken yet is replaced and freed: the last one wins.
    void publish(std::unique_ptr<T> next) {
      collect();
      T* unread = incoming.exchange(next.release(), std::memory_order_acq_rel);
      delete unread; // NOLINT(cppcoreguidelines-owning-memory)
    }

    // Control side: free what the audio side let go.
    void collect() {
      T* old = retired.exchange(nullptr, std::memory_order_acquire);
      while (old != nullptr) {
        T* older = old->older;
        delete old; // NOLINT(cppcoreguidelines-owning-memory)
        old = older;
      }
    }

    // Whether there is something for collect(). Any thread.
    bool pending() const noexcept {
      return retired.load(std::memory_order_acquire) != nullptr;
    }

    // Audio side: the object published last, which is the caller's from now on,
    // or null when it was taken already.
    T* take() noexcept {
      if (incoming.load(std::memory_order_relaxed) == nullptr) return nullptr;
      return incoming.exchange(nullptr, std::memory_order_acquire);
    }

    // Audio side: let go of `old` (null: nothing). The control side may free it at
    // once.
    void retire(T* old) noexcept {
      if (old == nullptr) return;
      T* newest = retired.load(std::memory_order_relaxed);
      // The exchange fails only when collect() emptied the list in between. The list
      // then stays empty, as only this thread adds to it, and the second try
      // succeeds.
      do {
        old->older = newest;
      } while (!retired.compare_exchange_strong(newest, old, std::memory_order_release,
                                                std::memory_order_relaxed));
    }

  private:
    Atomic<T*> incoming{nullptr};
    Atomic<T*> retired{nullptr};
  };

} // namespace YSE

#endif // YSE_UTILS_OBJECTHANDOFF_HPP_INCLUDED
