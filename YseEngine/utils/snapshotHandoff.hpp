/*
  ==============================================================================

    snapshotHandoff.hpp
    Created: for issue #1566 — a scale's pitches and a motif's notes on their
    way to the audio thread.

  ==============================================================================
*/

#ifndef YSE_UTILS_SNAPSHOTHANDOFF_HPP_INCLUDED
#define YSE_UTILS_SNAPSHOTHANDOFF_HPP_INCLUDED

#include <atomic>
#include <memory>
#include <utility>

namespace YSE {

  // Hands a T of any size from one control thread to the audio thread, as a whole
  // and without a lock: publish() passes a finished T, and the last one wins. The
  // T that the audio thread lets go of waits in `retired` until the control
  // thread frees it, so the audio thread neither allocates nor frees.
  // `Atomic` is there for the test, which runs one side between two steps of the
  // other.
  template <class T, template <class> class Atomic = std::atomic> class snapshotHandoff {
  public:
    snapshotHandoff() = default;
    // With neither side running any more.
    ~snapshotHandoff() {
      delete current; // NOLINT(cppcoreguidelines-owning-memory)
      delete incoming.load(std::memory_order_acquire); // NOLINT(cppcoreguidelines-owning-memory)
      delete retired.load(std::memory_order_acquire); // NOLINT(cppcoreguidelines-owning-memory)
    }
    snapshotHandoff(const snapshotHandoff&) = delete;
    snapshotHandoff& operator=(const snapshotHandoff&) = delete;

    // Control thread. `retired` is emptied after the exchange, and take() fills it
    // before its own exchange. So of a publish() and a take() at the same time,
    // either take() gets the new T, or publish() empties `retired` and the next
    // take() gets it. In any other order `retired` can stay full, and the T
    // published last then waits for the next publish() (issue #1604). Each side
    // writes the one and then reads the other, which takes seq_cst.
    void publish(T value) {
      auto next = std::make_unique<const T>(std::move(value));
      const T* unread = incoming.exchange(next.release(), std::memory_order_seq_cst);
      delete unread; // NOLINT(cppcoreguidelines-owning-memory)
      const T* old = retired.exchange(nullptr, std::memory_order_seq_cst);
      delete old; // NOLINT(cppcoreguidelines-owning-memory)
    }

    // Audio thread: switch to the T published last, if there is a new one.
    void take() noexcept {
      if (incoming.load(std::memory_order_relaxed) == nullptr) return;
      if (retired.load(std::memory_order_acquire) != nullptr) return;
      // From here on publish() may free the old T.
      retired.store(current, std::memory_order_seq_cst);
      // Never null: only take() empties `incoming`.
      current = incoming.exchange(nullptr, std::memory_order_seq_cst);
    }

    // Audio thread: the T in use, an empty one before the first take(). Valid
    // until the next take().
    const T& get() const noexcept {
      return current != nullptr ? *current : empty;
    }

  private:
    const T empty{};
    const T* current = nullptr; // the audio thread's
    Atomic<const T*> incoming{nullptr};
    Atomic<const T*> retired{nullptr};
  };

} // namespace YSE

#endif // YSE_UTILS_SNAPSHOTHANDOFF_HPP_INCLUDED
