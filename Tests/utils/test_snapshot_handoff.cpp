// Unit tests for YSE::snapshotHandoff (issue #1566), which carries the pitches of
// a scale and the notes of a motif to the audio thread:
//   - the audio thread gets the value published last, as a whole, and without
//     another publish() after it (issue #1604);
//   - it neither allocates nor frees;
//   - every value is freed in the end.

#include <doctest/doctest.h>

#include <atomic>
#include <cstddef>
#include <memory>
#include <thread>
#include <vector>

#include "utils/snapshotHandoff.hpp"
#include "support/alloc_probe.hpp"
#include "support/stepped_atomic.hpp"

using TestHelpers::Interrupt;
using TestHelpers::steppedAtomic;

TEST_SUITE("utils") {

  TEST_CASE("snapshotHandoff: take() switches to the value published last") {
    YSE::snapshotHandoff<std::vector<int>> h;
    CHECK(h.get().empty());
    h.take();
    CHECK(h.get().empty());

    h.publish({1});
    h.publish({1, 2});
    CHECK(h.get().empty()); // only take() changes what is in use
    h.take();
    CHECK(h.get() == std::vector<int>{1, 2});
    h.take(); // nothing new
    CHECK(h.get() == std::vector<int>{1, 2});

    // Each published value is taken by the next take(), however often.
    for (int i = 3; i < 10; ++i) {
      h.publish({i});
      h.take();
      CHECK(h.get() == std::vector<int>{i});
    }
  }

  TEST_CASE("snapshotHandoff: a value is freed by publish() or the destructor, not by take()") {
    std::weak_ptr<int> first;
    std::weak_ptr<int> unread;
    std::weak_ptr<int> second;
    {
      YSE::snapshotHandoff<std::shared_ptr<int>> h;
      auto value = std::make_shared<int>(1);
      first = value;
      h.publish(std::move(value));
      h.take();

      value = std::make_shared<int>(2);
      unread = value;
      h.publish(std::move(value));
      value = std::make_shared<int>(3);
      second = value;
      h.publish(std::move(value));
      CHECK(unread.expired()); // never taken
      CHECK_FALSE(first.expired()); // in use

      {
        TestHelpers::ProbeScope probe;
        h.take();
      }
      CHECK(TestHelpers::g_alloc_count.load() == 0);
      CHECK(*h.get() == 3);
      CHECK_FALSE(first.expired()); // let go, but not freed here
      h.publish(nullptr);
      CHECK(first.expired());
      CHECK_FALSE(second.expired()); // still in use
    }
    CHECK(second.expired());
  }

  TEST_CASE("snapshotHandoff: the value published last does not wait for another one (#1604)") {
    using handoff = YSE::snapshotHandoff<std::vector<int>, steppedAtomic>;
    // With 2 still to be taken, or taken and 1 not freed yet.
    for (const bool taken : {false, true}) {
      CAPTURE(taken);
      const auto start = [taken](handoff& h) {
        h.publish({1});
        h.take();
        h.publish({2});
        if (taken) h.take();
      };

      int step = 0;
      for (;; ++step) {
        CAPTURE(step);
        handoff h;
        start(h);
        if (!Interrupt([&] { h.take(); }, step, [&] { h.publish({3}); })) break;
        REQUIRE(h.get().size() == 1);
        h.take();
        REQUIRE(h.get().size() == 1);
        CHECK(h.get().front() == 3);
      }
      CHECK(step > 0);

      for (step = 0;; ++step) {
        CAPTURE(step);
        handoff h;
        start(h);
        if (!Interrupt([&] { h.publish({3}); }, step, [&] { h.take(); })) break;
        REQUIRE(h.get().size() == 1);
        h.take();
        REQUIRE(h.get().size() == 1);
        CHECK(h.get().front() == 3);
      }
      CHECK(step > 0);
    }
  }

  TEST_CASE("snapshotHandoff: values cross between two threads whole (#1566)") {
    constexpr int kLast = 20000;
    YSE::snapshotHandoff<std::vector<int>> h;
    std::atomic<bool> published{false};
    bool whole = true;
    bool ordered = true;
    int seen = 0;
    std::thread reader([&] {
      const auto read = [&] {
        h.take();
        const std::vector<int>& v = h.get();
        if (v.empty()) return;
        ordered &= v.front() >= seen;
        seen = v.front();
        whole &= v.size() == static_cast<std::size_t>(1 + seen % 7);
        for (const int i : v)
          whole &= i == seen;
      };
      while (!published.load(std::memory_order_acquire))
        read();
      read(); // whatever happened before, this one gets the last value
    });
    for (int i = 1; i <= kLast; ++i)
      h.publish(std::vector<int>(static_cast<std::size_t>(1 + i % 7), i));
    published.store(true, std::memory_order_release);
    reader.join();
    CHECK(whole);
    CHECK(ordered);
    CHECK(seen == kLast);
  }

} // TEST_SUITE("utils")
