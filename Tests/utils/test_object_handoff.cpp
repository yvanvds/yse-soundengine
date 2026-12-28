// Unit tests for YSE::objectHandoff (issue #1607), which carries a player's
// streams, a playlist's clips and a sampler's voices to the audio thread:
//   - the audio side gets the object published last, without another publish()
//     or a collect() after it;
//   - it neither allocates nor frees;
//   - every object is freed in the end, and by the control side.

#include <doctest/doctest.h>

#include <atomic>
#include <functional>
#include <memory>
#include <thread>

#include "utils/objectHandoff.hpp"
#include "support/alloc_probe.hpp"
#include "support/stepped_atomic.hpp"

namespace {

  // Counts the ones that exist.
  struct item {
    static inline std::atomic<int> alive{0};
    explicit item(int v) : value(v) {
      ++alive;
    }
    ~item() {
      --alive;
    }
    item(const item&) = delete;
    item& operator=(const item&) = delete;
    int value;
    item* older = nullptr;
  };

  // The audio side of the three classes: it uses the old object and the new one
  // together, then lets go of the old one.
  template <class Handoff> struct reader {
    Handoff& handoff;
    item* current = nullptr;
    int sum = 0;

    explicit reader(Handoff& h) : handoff(h) {}
    ~reader() {
      delete current;
    }
    reader(const reader&) = delete;
    reader& operator=(const reader&) = delete;

    void take() {
      item* next = handoff.take();
      if (next == nullptr) return;
      sum += next->value + value();
      handoff.retire(current);
      current = next;
    }
    int value() const {
      return current != nullptr ? current->value : 0;
    }
  };

} // namespace

TEST_SUITE("utils") {

  TEST_CASE("objectHandoff: take() gives the object published last, once (#1607)") {
    {
      YSE::objectHandoff<item> h;
      CHECK(h.take() == nullptr);
      CHECK_FALSE(h.pending());
      h.retire(nullptr); // nothing was in use yet
      CHECK_FALSE(h.pending());

      h.publish(std::make_unique<item>(1));
      h.publish(std::make_unique<item>(2));
      CHECK(item::alive == 1); // 1 was never taken
      item* taken = h.take();
      REQUIRE(taken != nullptr);
      CHECK(taken->value == 2);
      CHECK(h.take() == nullptr);

      h.retire(taken);
      CHECK(h.pending());
      CHECK(item::alive == 1);
      h.publish(std::make_unique<item>(3)); // frees it too
      CHECK_FALSE(h.pending());
      CHECK(item::alive == 1);
    }
    CHECK(item::alive == 0); // 3 was never taken
  }

  TEST_CASE("objectHandoff: the audio side never waits, allocates or frees (#1607)") {
    {
      YSE::objectHandoff<item> h;
      h.publish(std::make_unique<item>(1));
      item* first = nullptr;
      item* second = nullptr;
      {
        const TestHelpers::ProbeScope probe;
        first = h.take();
      }
      CHECK(TestHelpers::g_alloc_count.load() == 0);
      h.publish(std::make_unique<item>(2));
      {
        // Two are let go with no collect() in between.
        const TestHelpers::ProbeScope probe;
        h.retire(first);
        second = h.take();
        h.retire(second);
      }
      CHECK(TestHelpers::g_alloc_count.load() == 0);
      REQUIRE(second != nullptr);
      CHECK(second->value == 2);
      CHECK(first->value == 1); // still there
      CHECK(item::alive == 2);
      h.collect();
      CHECK(item::alive == 0); // both at once
      CHECK_FALSE(h.pending());
    }
    CHECK(item::alive == 0);
  }

  TEST_CASE("objectHandoff: the object published last does not wait for a collect() (#1607)") {
    using handoff = YSE::objectHandoff<item, TestHelpers::steppedAtomic>;
    // With 2 still to be taken, or taken and 1 not freed yet.
    for (const bool taken : {false, true}) {
      CAPTURE(taken);
      // The one call that is interrupted, and what runs in between.
      enum class CALL { TAKE, PUBLISH, COLLECT };
      const struct {
        CALL call;
        CALL other;
      } pairs[] = {{CALL::TAKE, CALL::PUBLISH},
                   {CALL::PUBLISH, CALL::TAKE},
                   {CALL::TAKE, CALL::COLLECT},
                   {CALL::COLLECT, CALL::TAKE}};
      for (const auto& pair : pairs) {
        CAPTURE(static_cast<int>(pair.call));
        CAPTURE(static_cast<int>(pair.other));
        int step = 0;
        for (;; ++step) {
          CAPTURE(step);
          handoff h;
          reader<handoff> r(h);
          h.publish(std::make_unique<item>(1));
          r.take();
          h.publish(std::make_unique<item>(2));
          if (taken) r.take();

          const auto call = [&](CALL which) -> std::function<void()> {
            if (which == CALL::TAKE) return [&] { r.take(); };
            if (which == CALL::COLLECT) return [&] { h.collect(); };
            return [&] { h.publish(std::make_unique<item>(3)); };
          };
          if (!TestHelpers::Interrupt(call(pair.call), step, call(pair.other))) break;
          r.take();
          const bool third = pair.call == CALL::PUBLISH || pair.other == CALL::PUBLISH;
          CHECK(r.value() == (third ? 3 : 2));
          h.collect();
          CHECK(item::alive == 1); // the one in use
        }
        CHECK(step > 0);
        CHECK(item::alive == 0);
      }
    }
  }

  TEST_CASE("objectHandoff: objects cross between two threads (#1607)") {
    constexpr int kLast = 20000;
    {
      using handoff = YSE::objectHandoff<item>;
      handoff h;
      reader<handoff> r(h);
      std::atomic<bool> published{false};
      bool ordered = true;
      std::thread audio([&] {
        while (!published.load(std::memory_order_acquire)) {
          const int before = r.value();
          r.take();
          ordered &= r.value() >= before;
        }
        r.take(); // whatever happened before, this one gets the last object
      });
      int most = 0;
      for (int i = 1; i <= kLast; ++i) {
        h.publish(std::make_unique<item>(i));
        if (i % 3 == 0) h.collect();
        const int now = item::alive.load();
        if (now > most) most = now;
      }
      published.store(true, std::memory_order_release);
      audio.join();
      CHECK(ordered);
      CHECK(r.value() == kLast);
      // When publish() empties the list, the audio side has two at most (in the
      // middle of a switch) and one waits for it. With the new one that is four:
      // nothing piles up.
      CHECK(most <= 4);
      h.collect();
      CHECK(item::alive == 1);
    }
    CHECK(item::alive == 0);
  }

} // TEST_SUITE("utils")
