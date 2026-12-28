#pragma once
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace YSE {
  namespace PATCHER {

    /**
     *  @brief Which patcher made the changes that the start of a patch makes to a
     *         store with a name (issue #1577).
     *
     *  A `.loadbang`, a `.loadmess` and a `.param` send in the patch and in every
     *  copy that a synth voice plays, but the store is one for all of them. So the
     *  first patcher whose object gets to the store changes it, and the store
     *  remembers that. Usually that is the patch itself. It is a copy when the
     *  patch never sent, because it was built with `CreateObject`.
     *
     *  It is part of the store, so it is forgotten with the contents. A `.s`, a
     *  `.forward`, a `.bag` and a `.table` have one too, for what they send on the
     *  bus (issues #1581, #1584, ``pObject::LoadSends()``). Any thread; no lock and
     *  no allocation.
     */
    class startWrites {
    public:
      /** @brief The patch itself, which may always change its stores. The copies
       *         have numbers from 1 up. */
      static constexpr std::uint64_t PATCH = ~std::uint64_t{0};
      /** @brief Objects remembered. Past this the oldest is forgotten, and may
       *         change the store once more. */
      static constexpr std::size_t CAPACITY = 64;

      /** @brief Whether @p patcher makes the changes of the object @p start,
       *         which is its ``pObject::StartsAs()``. */
      bool Claim(std::uint64_t start, std::uint64_t patcher) {
        for (entry& e : entries_) {
          std::uint64_t held = e.start.load();
          if (held == 0 && e.start.compare_exchange_strong(held, start)) held = start;
          if (held != start) continue;
          if (patcher == PATCH) {
            e.by.store(PATCH);
            return true;
          }
          std::uint64_t by = 0;
          return e.by.compare_exchange_strong(by, patcher) || by == patcher;
        }
        entry& oldest = entries_[next_.fetch_add(1) % CAPACITY];
        oldest.by.store(patcher);
        oldest.start.store(start);
        return true;
      }

    private:
      struct entry {
        std::atomic<std::uint64_t> start{0};
        std::atomic<std::uint64_t> by{0};
      };
      std::array<entry, CAPACITY> entries_;
      std::atomic<std::size_t> next_{0};
    };

  } // namespace PATCHER
} // namespace YSE
