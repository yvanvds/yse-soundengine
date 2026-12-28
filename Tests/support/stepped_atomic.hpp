// Runs one side of a lock-free hand-over between two steps of the other, on one
// thread (issues #1604, #1606, #1607). A window of a few instructions is hit once in
// many thousand rounds with real threads; here every step gets its turn.
//
// The class under test takes its atomic as a template parameter, std::atomic by
// default, and the test passes steppedAtomic. This checks the order of the
// operations, not their memory orders: those are for TSan and the threaded tests.

#ifndef YSE_TESTS_SUPPORT_STEPPED_ATOMIC_HPP
#define YSE_TESTS_SUPPORT_STEPPED_ATOMIC_HPP

#include <atomic>
#include <functional>
#include <utility>

namespace TestHelpers {

  // What runs before one chosen step of a call: each operation on a
  // steppedAtomic is a step.
  struct interruption {
    int steps = 0; // until `other` runs
    std::function<void()> other;
  };
  inline interruption* g_interruption = nullptr;

  inline void Step() {
    if (g_interruption == nullptr || g_interruption->steps-- > 0) return;
    // Its own steps are not interrupted.
    const std::function<void()> other = std::move(g_interruption->other);
    g_interruption = nullptr;
    other();
  }

  template <class V> class steppedAtomic {
  public:
    steppedAtomic(V v) : value(v) {}
    V load(std::memory_order order) const {
      Step();
      return value.load(order);
    }
    void store(V v, std::memory_order order) {
      Step();
      value.store(v, order);
    }
    V exchange(V v, std::memory_order order) {
      Step();
      return value.exchange(v, order);
    }
    bool compare_exchange_strong(V& expected, V v, std::memory_order success,
                                 std::memory_order failure) {
      Step();
      return value.compare_exchange_strong(expected, v, success, failure);
    }

  private:
    std::atomic<V> value;
  };

  // Calls `call`, with all of `other` just before step `step` of it (from 0).
  // False when `call` does not have that many steps.
  inline bool Interrupt(const std::function<void()>& call, int step, std::function<void()> other) {
    interruption at{step, std::move(other)};
    g_interruption = &at;
    call();
    const bool ran = g_interruption == nullptr;
    g_interruption = nullptr;
    return ran;
  }

} // namespace TestHelpers

#endif // YSE_TESTS_SUPPORT_STEPPED_ATOMIC_HPP
