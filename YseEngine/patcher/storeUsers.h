#pragma once
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <mutex>
#include <utility>
#include <vector>

namespace YSE {
  namespace PATCHER {

    /**
     *  @brief A patch with the synth voices made from it, as the user of a store with
     *         a name (issue #1689). Its `voiceSource` has it.
     */
    struct storeUser {
      /** @brief What renders it: a sound, an insert, a synth that has its voices. */
      std::atomic<int> players{0};
    };

    /**
     *  @brief Which patches use a store with a name (issue #1689).
     *
     *  In an offline render the sounds that share a store take turns. One that only a
     *  single patch uses, which is what most of them are, must not make its sound wait,
     *  so the store counts the patches that have an object bound to it.
     *
     *  It is part of the store. ``Add`` and ``Remove`` lock and allocate, so never on
     *  the audio thread.
     */
    class storeUsers {
    public:
      void Add(const storeUser* user) {
        const std::scoped_lock lock(mutex_);
        const auto at = Find(user);
        if (at != bindings_.end()) {
          ++at->second;
        } else {
          bindings_.emplace_back(user, 1);
        }
        several_.store(bindings_.size() > 1, std::memory_order_relaxed);
      }
      void Remove(const storeUser* user) {
        const std::scoped_lock lock(mutex_);
        const auto at = Find(user);
        if (at != bindings_.end() && --at->second == 0) bindings_.erase(at);
        several_.store(bindings_.size() > 1, std::memory_order_relaxed);
      }

      /** @brief Whether more than one patch uses it. Any thread. */
      bool Several() const {
        return several_.load(std::memory_order_relaxed);
      }

    private:
      using binding = std::pair<const storeUser*, std::size_t>; // and how many objects
      std::vector<binding>::iterator Find(const storeUser* user) {
        return std::find_if(bindings_.begin(), bindings_.end(),
                            [user](const binding& b) { return b.first == user; });
      }

      std::mutex mutex_;
      std::vector<binding> bindings_; // under mutex_
      std::atomic<bool> several_{false};
    };

  } // namespace PATCHER
} // namespace YSE
