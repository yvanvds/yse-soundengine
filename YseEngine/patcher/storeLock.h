#pragma once

#include "textTurns.h"
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace YSE {
  namespace PATCHER {

    /**
     *  @brief Who uses a store at this moment: one thread that changes it, or any number of
     *         threads that read it (issue #1717).
     *
     *  For the stores with a name (``storeBinding``), which objects of more than one patch can
     *  use on more than one thread. Nobody waits here. A thread that finds the store busy can
     *  - leave a change that needs no answer: ``Change``. The thread that has the store makes
     *    that change before it lets go;
     *  - come back later: ``textTurns::Again``.
     *
     *  Whoever gets the store finds every change that was left before, those of its own thread
     *  too. So while a change is left, no more readers come in, and the last one that is in
     *  makes it.
     *
     *  Only the store itself is touched for a change that was left, and never an object. So it
     *  does not matter which patch the change came from, or whether that is still there.
     *
     *  Never waits, never allocates. A state that another thread changed in between is read
     *  again, and that is all that is ever repeated.
     */
    class storeLock {
    public:
      /** @brief Makes @p change in @p store. Returns how much of it was refused: a value that
       *         is too long, an entry that is not there, or for which there is no room. */
      using maker = std::size_t (*)(void* store, const textMessage& change);

      /** @brief The most changes that can wait in one store. */
      static constexpr std::size_t LEFT_MAX = waitingText::PER_OBJECT;

      /** @brief For a store of which no changes are left. */
      storeLock() = default;
      storeLock(void* store, maker make) : store_(store), make_(make) {}
      /** @brief Nobody uses the store any more. */
      ~storeLock();
      storeLock(const storeLock&) = delete;
      storeLock& operator=(const storeLock&) = delete;
      storeLock(storeLock&&) = delete;
      storeLock& operator=(storeLock&&) = delete;

      /** @brief False when another thread changes the store, or has left a change in it that
       *         waits for the last reader. */
      bool TryRead();
      void DoneReading();

      /** @brief False when another thread reads or changes the store. */
      bool TryWrite();
      void DoneWriting();

      /** @brief Leaves a change, after ``TryWrite`` was false. When the store is free by now
       *         it is made right away. False when there is no place for it
       *         (``waitingText``), and then it is lost. */
      bool Leave(const textMessage& change);

      /** @brief What was refused of changes that were left. The object that left one is not
       *         told, as it can be gone. Any thread. */
      std::uint64_t Refused() const {
        return refused_.load(std::memory_order_relaxed);
      }

      /** @brief Whether nobody uses it and no change waits. Any thread; tests. */
      bool Free() const {
        return state_.load(std::memory_order_acquire) == 0;
      }

    private:
      // The number of readers, and above it:
      static constexpr std::uint32_t WRITER = 1U << 31U;
      static constexpr std::uint32_t LEFT = 1U << 30U; // a change waits

      // Makes what was left, no more than `most`, and returns how many that were. WRITER held.
      std::size_t MakeLeft(std::size_t most);

      std::atomic<std::uint32_t> state_{0};
      std::atomic<std::uint32_t> left_{0}; // how many places this store has
      waitingTexts changes_;
      std::atomic<std::uint64_t> refused_{0};
      void* store_ = nullptr;
      maker make_ = nullptr;
    };

  } // namespace PATCHER
} // namespace YSE
