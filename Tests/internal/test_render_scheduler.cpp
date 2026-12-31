// Tests for YSE::INTERNAL::renderScheduler — the task-graph render scheduler
// (issue #859, epic #856). These drive the scheduler directly with synthetic
// task graphs (no engine session): every task runs exactly once per block, a
// continuation runs only after all of its dependencies, the calling thread
// steals whatever the workers do not run, parked workers are woken for every
// block that needs them, and the graph can be rebuilt between blocks.
//
// The channel-level oracle — bit-identical mixes at 0/1/2/N workers — is the
// rendergolden suite (Tests/channel/test_render_golden.cpp).

#include <doctest/doctest.h>
#include "internal/renderScheduler.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <thread>
#include <vector>

using YSE::INTERNAL::renderScheduler;
using YSE::INTERNAL::renderTask;

namespace {

  // A graph node that checks, when it runs, that every dependency has already
  // run in this block, then arrives at its successor.
  struct Node : renderTask {
    std::vector<Node*> deps;
    Node* successor = nullptr;
    std::atomic<int> runs{0};
    std::atomic<int>* violations = nullptr;
    std::atomic<std::thread::id> ranOn{};

    void execute(renderScheduler& s) override {
      // Runs before this one = this block's index; each dependency must have
      // completed this block already.
      const int block = runs.load(std::memory_order_relaxed);
      for (Node* d : deps)
        if (d->runs.load(std::memory_order_acquire) != block + 1) violations->fetch_add(1);
      ranOn.store(std::this_thread::get_id(), std::memory_order_relaxed);
      runs.fetch_add(1, std::memory_order_release);
      if (successor != nullptr) s.arrive(*successor);
    }
  };

  // A two-level channel-shaped graph: `groups` sub-roots, each fed by `leaves`
  // leaves, all feeding one root (plus one leaf directly under the root, like
  // a channel's own sounds).
  struct TreeGraph {
    std::vector<std::unique_ptr<Node>> nodes;
    Node* root = nullptr;
    std::atomic<int> violations{0};

    Node* make() {
      nodes.push_back(std::make_unique<Node>());
      nodes.back()->violations = &violations;
      return nodes.back().get();
    }

    TreeGraph(int groups, int leaves) {
      root = make();
      Node* own = make();
      own->successor = root;
      root->deps.push_back(own);
      for (int g = 0; g < groups; ++g) {
        Node* sub = make();
        sub->successor = root;
        root->deps.push_back(sub);
        for (int l = 0; l < leaves; ++l) {
          Node* leaf = make();
          leaf->successor = sub;
          sub->deps.push_back(leaf);
        }
      }
    }

    void build(renderScheduler& s) {
      s.beginBuild();
      for (auto& n : nodes) {
        if (n->deps.empty())
          s.addLeaf(*n);
        else
          s.setDependencies(*n, static_cast<Int>(n->deps.size()));
      }
      s.endBuild();
    }

    bool allRan(int blocks) const {
      for (const auto& n : nodes)
        if (n->runs.load() != blocks) return false;
      return true;
    }
  };

  // A task that writes its number in a list that several of them share, with no
  // more protection than its turn (issue #1686). Every other time it takes a
  // while first, so that tasks after it get to the list sooner.
  struct TurnTask : renderTask {
    int number = 0;
    bool uses = false; // whether it needs the list at all
    std::chrono::microseconds rest{0};
    std::vector<int>* list = nullptr;
    std::vector<renderTask*> successors;
    void execute(renderScheduler& s) override {
      if (rest.count() > 0) std::this_thread::sleep_for(rest);
      if (uses) {
        renderScheduler::awaitTurn();
        list->push_back(number);
        renderScheduler::awaitTurn(); // it still has it
        list->push_back(number);
      }
      for (renderTask* t : successors)
        s.arrive(*t);
    }
  };

  // Poll `pred` until it holds or `timeout` elapses; returns the final value.
  template <typename Pred>
  bool waitFor(Pred pred, std::chrono::milliseconds timeout = std::chrono::milliseconds(2000)) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!pred()) {
      if (std::chrono::steady_clock::now() > deadline) return pred();
      std::this_thread::yield();
    }
    return true;
  }

  // A leaf that holds its thread until `expected` leaves are inside at the
  // same time (or a timeout), proving that many threads are working the block.
  struct BarrierLeaf : renderTask {
    std::atomic<int>* inside = nullptr;
    std::atomic<int>* timeouts = nullptr;
    int expected = 0;
    renderTask* successor = nullptr;

    void execute(renderScheduler& s) override {
      inside->fetch_add(1, std::memory_order_acq_rel);
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
      while (inside->load(std::memory_order_acquire) < expected) {
        if (std::chrono::steady_clock::now() > deadline) {
          timeouts->fetch_add(1);
          break;
        }
        std::this_thread::yield();
      }
      s.arrive(*successor);
    }
  };

  struct CountRoot : renderTask {
    std::atomic<int> runs{0};
    void execute(renderScheduler&) override {
      runs.fetch_add(1, std::memory_order_relaxed);
    }
  };

  void busyWait(std::chrono::microseconds d) {
    const auto until = std::chrono::steady_clock::now() + d;
    while (std::chrono::steady_clock::now() < until) {}
  }

  // A task that burns a fixed wall time, records the thread it ran on, and
  // arrives at its successor (if any).
  struct BusyTask : renderTask {
    std::chrono::microseconds work{0};
    renderTask* successor = nullptr;
    std::atomic<std::thread::id> ranOn{};
    void execute(renderScheduler& s) override {
      busyWait(work);
      ranOn.store(std::this_thread::get_id(), std::memory_order_relaxed);
      if (successor != nullptr) s.arrive(*successor);
    }
  };

  // A task that works only off the calling thread: a stand-in for a task
  // that a worker just out of its park runs on cold caches (issue #1399),
  // much slower than the calling thread would.
  struct ColdTask : renderTask {
    std::chrono::microseconds coldWork{0};
    std::thread::id caller;
    renderTask* successor = nullptr;
    std::atomic<int>* started = nullptr;
    std::atomic<std::thread::id> ranOn{};
    void execute(renderScheduler& s) override {
      started->fetch_add(1, std::memory_order_relaxed);
      if (std::this_thread::get_id() != caller) busyWait(coldWork);
      ranOn.store(std::this_thread::get_id(), std::memory_order_relaxed);
      if (successor != nullptr) s.arrive(*successor);
    }
  };

  // A BusyTask that, the first time it runs, also holds its thread until
  // `expected` ColdTasks have started (or a timeout). The calling thread is
  // then busy while the workers wake, so it cannot take their leaves itself.
  struct HoldingTask : renderTask {
    std::chrono::microseconds work{0};
    renderTask* successor = nullptr;
    std::atomic<int>* started = nullptr;
    int expected = 0;
    bool held = false;
    void execute(renderScheduler& s) override {
      busyWait(work);
      if (!held) {
        held = true;
        waitFor([this] { return started->load(std::memory_order_relaxed) >= expected; });
      }
      s.arrive(*successor);
    }
  };

} // namespace

TEST_SUITE("internal") {

  TEST_CASE("renderScheduler: every task runs once per block, after its dependencies (#859)") {
    for (int workers : {0, 1, 2, 4}) {
      INFO("workers: " << workers);
      renderScheduler s(workers);
      // These tasks are far cheaper than a wake, so the serial gate (#861)
      // would keep every block on the calling thread; this case is about the
      // parallel protocol.
      s.setSerialGating(false);
      CHECK(s.workerCount() == workers);
      TreeGraph g(6, 5);
      g.build(s);
      constexpr int kBlocks = 400;
      for (int b = 0; b < kBlocks; ++b)
        s.run(*g.root);
      CHECK(g.allRan(kBlocks)); // nothing lost, nothing run twice
      CHECK(g.violations.load() == 0); // no continuation ran early
    }
  }

  TEST_CASE("renderScheduler: tasks that use the same thing take turns (#1686)") {
    // A mixer in the order one thread runs it: four groups of three leaves and
    // the task that waits for them, two returns that wait for the groups, the
    // second one also for the first, and the root.
    constexpr int kGroups = 4;
    constexpr int kLeaves = 3;
    constexpr int kTasks = kGroups * (kLeaves + 1) + 3;
    std::vector<TurnTask> tasks(kTasks);
    std::vector<int> list;
    std::vector<int> expected;
    for (int i = 0; i < kTasks; ++i) {
      tasks[i].number = i;
      tasks[i].list = &list;
      tasks[i].uses = i % 5 != 1;
      if (tasks[i].uses) expected.insert(expected.end(), {i, i});
    }
    TurnTask& root = tasks[kTasks - 1];
    TurnTask& second = tasks[kTasks - 2];
    TurnTask& first = tasks[kTasks - 3];
    auto build = [&](renderScheduler& s) {
      s.beginBuild();
      for (int g = 0; g < kGroups; ++g) {
        TurnTask& group = tasks[g * (kLeaves + 1) + kLeaves];
        for (int l = 0; l < kLeaves; ++l) {
          tasks[g * (kLeaves + 1) + l].successors = {&group};
          s.addLeaf(tasks[g * (kLeaves + 1) + l]);
        }
        group.successors = {&first, &second, &root};
        s.setDependencies(group, kLeaves);
      }
      first.successors = {&second, &root};
      s.setDependencies(first, kGroups);
      second.successors = {&root};
      s.setDependencies(second, kGroups + 1);
      s.setDependencies(root, kGroups + 2);
      s.endBuild();
    };

    for (int workers : {0, 1, 2, 4, 8}) {
      CAPTURE(workers);
      renderScheduler s(workers);
      s.setSerialGating(false);
      s.setTurns(true);
      CHECK(s.isDirty());
      build(s);
      for (int b = 0; b < 200; ++b) {
        for (int i = 0; i < kTasks; ++i)
          tasks[i].rest = std::chrono::microseconds((i * 7 + b * 3) % 4 == 0 ? 60 : 0);
        if (s.isDirty()) build(s); // the deal of the first one was blind
        list.clear();
        s.run(root);
        const bool inOrder = list == expected;
        CHECK(inOrder);
        if (!inOrder) break;
      }
    }
  }

  TEST_CASE("renderScheduler: a position says where a task is in the order (#1690)") {
    // Two groups of three leaves with a task that waits for them, and the root.
    // The first leaves take the longest, so with threads the order in which the
    // tasks run is another one.
    struct PlacedTask : renderTask {
      std::chrono::microseconds rest{0};
      std::uint64_t at = 0;
      renderTask* successor = nullptr;
      void execute(renderScheduler& s) override {
        if (rest.count() > 0) std::this_thread::sleep_for(rest);
        at = renderScheduler::position();
        if (successor != nullptr) s.arrive(*successor);
      }
    };
    constexpr int kGroups = 2;
    constexpr int kLeaves = 3;
    constexpr int kPerGroup = kLeaves + 1;
    std::array<PlacedTask, kGroups * kPerGroup + 1> tasks;
    const auto build = [&](renderScheduler& s) {
      s.beginBuild();
      for (int g = 0; g < kGroups; ++g) {
        PlacedTask& group = tasks[g * kPerGroup + kLeaves];
        for (int l = 0; l < kLeaves; ++l) {
          PlacedTask& leaf = tasks[g * kPerGroup + l];
          leaf.rest = std::chrono::microseconds(100 * (kLeaves - l));
          leaf.successor = &group;
          s.addLeaf(leaf);
        }
        group.successor = &tasks.back();
        s.setDependencies(group, kLeaves);
      }
      s.setDependencies(tasks.back(), kGroups);
      s.endBuild();
    };

    for (int workers : {0, 1, 3}) {
      INFO("workers: " << workers);
      renderScheduler s(workers);
      s.setSerialGating(false);
      s.setTurns(true);
      build(s);
      bool rises = true;
      std::uint64_t before = renderScheduler::position();
      for (int b = 0; b < 50; ++b) {
        s.run(tasks.back());
        for (const PlacedTask& task : tasks) {
          rises = rises && task.at > before;
          before = task.at;
        }
        // The thread that rendered it goes on after the block.
        rises = rises && renderScheduler::position() > before;
        before = renderScheduler::position();
      }
      CHECK(rises);
    }

    // As on a device: turns are off, and nobody has a place.
    std::thread([&] {
      renderScheduler s(1);
      s.setSerialGating(false);
      build(s);
      for (int b = 0; b < 20; ++b)
        s.run(tasks.back());
      for (const PlacedTask& task : tasks)
        CHECK(task.at == 0);
      CHECK(renderScheduler::position() == 0);
    }).join();
  }

  TEST_CASE("renderScheduler: another thread goes on with the order (#1696)") {
    struct PlacedTask : renderTask {
      std::uint64_t at = 0;
      void execute(renderScheduler&) override {
        at = renderScheduler::position();
      }
    };
    PlacedTask only;
    renderScheduler s(0);
    s.setTurns(true);
    s.beginBuild();
    s.addLeaf(only);
    s.endBuild();
    std::uint64_t last = 0;
    bool rises = true;
    for (int i = 0; i < 4; ++i) {
      std::thread([&] {
        s.continueOrder();
        rises = rises && renderScheduler::position() > last;
        last = renderScheduler::position();
        for (int b = 0; b < 10; ++b) {
          s.run(only);
          rises = rises && only.at > last && renderScheduler::position() > only.at;
          last = renderScheduler::position();
        }
      }).join();
    }
    CHECK(rises);
  }

  TEST_CASE("renderScheduler: a thread has the number of the one before it (#1696)") {
    // Every leaf stays in the block until all are there, so each has a thread.
    struct NumberedTask : renderTask {
      std::atomic<int>* there = nullptr;
      int all = 0;
      Int number = -2;
      renderTask* successor = nullptr;
      void execute(renderScheduler& s) override {
        number = renderScheduler::threadIndex();
        if (there != nullptr) {
          ++*there;
          const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(5);
          while (*there < all && std::chrono::steady_clock::now() < end)
            std::this_thread::sleep_for(std::chrono::microseconds(50));
        }
        if (successor != nullptr) s.arrive(*successor);
      }
    };
    renderScheduler s(0);
    s.setSerialGating(false);
    for (const int workers : {3, 1, 0, 3, 2}) {
      CAPTURE(workers);
      s.setWorkerCount(workers);
      std::atomic<int> there{0};
      std::array<NumberedTask, 4> leaves;
      NumberedTask root;
      s.beginBuild();
      for (int i = 0; i <= workers; ++i) {
        leaves[i].there = &there;
        leaves[i].all = workers + 1;
        leaves[i].successor = &root;
        s.addLeaf(leaves[i]);
      }
      s.setDependencies(root, workers + 1);
      s.endBuild();

      CHECK(renderScheduler::threadIndex() == -1);
      {
        const renderScheduler::drivingThread driving;
        CHECK(renderScheduler::threadIndex() == 0);
        s.run(root);
      }
      CHECK(renderScheduler::threadIndex() == -1);

      std::array<int, 4> times{};
      for (int i = 0; i <= workers; ++i) {
        const Int number = leaves[i].number;
        CHECK(number >= 0);
        CHECK(number <= workers);
        if (number >= 0 && number <= workers) ++times[number];
      }
      for (int i = 0; i <= workers; ++i)
        CHECK(times[i] == 1);
    }
  }

  TEST_CASE("renderScheduler: only tasks that ask for their turn wait for it (#1686)") {
    // Both leaves stay in the block until the other one is there too.
    constexpr int kThreads = 2;
    struct AskingLeaf : BarrierLeaf {
      bool asks = false;
      void execute(renderScheduler& s) override {
        if (asks) renderScheduler::awaitTurn();
        BarrierLeaf::execute(s);
      }
    };
    std::atomic<int> inside{0};
    std::atomic<int> timeouts{0};
    std::array<AskingLeaf, kThreads> leaves;
    CountRoot root;
    renderScheduler s(kThreads - 1);
    s.setSerialGating(false);
    auto blocks = [&](bool turns, bool ask) {
      s.setTurns(turns);
      s.beginBuild();
      for (AskingLeaf& leaf : leaves) {
        leaf.inside = &inside;
        leaf.timeouts = &timeouts;
        leaf.expected = kThreads;
        leaf.successor = &root;
        leaf.asks = ask;
        s.addLeaf(leaf);
      }
      s.setDependencies(root, kThreads);
      s.endBuild();
      for (int b = 0; b < 20; ++b) {
        inside.store(0);
        s.run(root);
      }
      return timeouts.load();
    };
    CHECK(blocks(true, false) == 0);
    // As on a device: turns are off, and asking for one costs nothing.
    CHECK(blocks(false, true) == 0);
    CHECK(root.runs.load() == 40);
    renderScheduler::awaitTurn(); // outside a task, nothing to wait for
  }

  TEST_CASE("renderScheduler: with zero workers the calling thread runs the whole graph (#859)") {
    renderScheduler s(0);
    TreeGraph g(3, 4);
    g.build(s);
    for (int b = 0; b < 10; ++b)
      s.run(*g.root);
    CHECK(g.allRan(10));
    // Compared outside CHECK: doctest cannot stringify std::thread::id on
    // libstdc++.
    for (const auto& n : g.nodes) {
      const bool onCaller = n->ranOn.load() == std::this_thread::get_id();
      CHECK(onCaller);
    }
  }

  TEST_CASE("renderScheduler: the calling thread steals every leaf no worker takes (#859)") {
    // Leaves are dealt out to three worker lists, but the workers are shut
    // down: the only way a leaf on their lists can run is the calling thread
    // stealing it. Without stealing, run() would never see the root finish.
    renderScheduler s(3);
    s.shutdown();
    TreeGraph g(4, 3);
    g.build(s);
    for (int b = 0; b < 5; ++b)
      s.run(*g.root);
    CHECK(g.allRan(5));
    CHECK(g.violations.load() == 0);
    for (const auto& n : g.nodes) {
      const bool onCaller = n->ranOn.load() == std::this_thread::get_id();
      CHECK(onCaller);
    }
  }

  TEST_CASE("renderScheduler: parked workers are woken for every block that needs them (#859)") {
    // Four leaves, one per list (the calling thread + three workers), each
    // holding its thread until all four are running at once. A lost wake —
    // a worker sleeping through a block — leaves one leaf unclaimed by a
    // distinct thread and trips the barrier's timeout. The gap between blocks
    // sweeps across the workers' post-block spin window (50 us), so blocks
    // open in every phase of a worker's spin -> announce -> park sequence.
    constexpr int kWorkers = 3;
    renderScheduler s(kWorkers);
    s.setSerialGating(false); // every block must open to the workers
    std::atomic<int> inside{0};
    std::atomic<int> timeouts{0};
    CountRoot root;
    std::vector<std::unique_ptr<BarrierLeaf>> leaves;
    s.beginBuild();
    for (int i = 0; i <= kWorkers; ++i) {
      leaves.push_back(std::make_unique<BarrierLeaf>());
      leaves.back()->inside = &inside;
      leaves.back()->timeouts = &timeouts;
      leaves.back()->expected = kWorkers + 1;
      leaves.back()->successor = &root;
      s.addLeaf(*leaves.back());
    }
    s.setDependencies(root, kWorkers + 1);
    s.endBuild();

    constexpr int kBlocks = 300;
    for (int b = 0; b < kBlocks; ++b) {
      inside.store(0);
      s.run(root);
      const auto gap = (b % 10 == 0) ? std::chrono::nanoseconds(0)
                                     : std::chrono::nanoseconds(20000 + (b * 173) % 80000);
      const auto until = std::chrono::steady_clock::now() + gap;
      while (std::chrono::steady_clock::now() < until) {}
      if (timeouts.load() != 0) break; // one lost wake is enough to fail
    }
    CHECK(timeouts.load() == 0);
    CHECK(root.runs.load() > 0);
  }

  TEST_CASE("renderScheduler: idle workers park, shutdown wakes them, startup revives (#859)") {
    renderScheduler s(4);
    const bool allParked = waitFor([&] { return s.parkedWorkers() == 4; });
    CHECK(allParked);

    // A block wakes them and they go back to sleep afterwards.
    TreeGraph g(4, 2);
    g.build(s);
    s.run(*g.root);
    CHECK(g.allRan(1));
    const bool reParked = waitFor([&] { return s.parkedWorkers() == 4; });
    CHECK(reParked);

    // A parked worker blocks in the kernel with no timeout: shutdown() must
    // unpark it or joining the worker threads hangs.
    const auto t0 = std::chrono::steady_clock::now();
    s.shutdown();
    const auto elapsed = std::chrono::steady_clock::now() - t0;
    CHECK(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count() < 1000);
    CHECK(s.parkedWorkers() == 0);

    s.startup();
    const bool revived = waitFor([&] { return s.parkedWorkers() == 4; });
    CHECK(revived);
    s.run(*g.root);
    CHECK(g.allRan(2));
  }

  TEST_CASE("renderScheduler: setWorkerCount re-sizes and marks the graph dirty (#859)") {
    renderScheduler s(2);
    TreeGraph g(5, 3);
    g.build(s);
    CHECK_FALSE(s.isDirty());
    s.run(*g.root);

    // Re-sizing re-deals the leaves, so the caller must rebuild first.
    s.setWorkerCount(0);
    CHECK(s.workerCount() == 0);
    CHECK(s.isDirty());
    g.build(s);
    s.run(*g.root);

    s.setWorkerCount(3);
    CHECK(s.workerCount() == 3);
    g.build(s);
    s.run(*g.root);

    CHECK(s.requestedWorkerCount() == 3);

    // -1 re-applies the auto-sizing rule (#861): physical cores - 1, capped.
    s.setWorkerCount(-1);
    CHECK(s.requestedWorkerCount() == -1);
    CHECK(s.workerCount() == renderScheduler::autoWorkerCount());
    CHECK(s.workerCount() >= 0);
    CHECK(s.workerCount() <= renderScheduler::MAX_AUTO_WORKERS);
    g.build(s);
    s.run(*g.root);

    // Any negative request is auto; an absurd one is clamped.
    s.setWorkerCount(-7);
    CHECK(s.requestedWorkerCount() == -1);
    CHECK(s.workerCount() == renderScheduler::autoWorkerCount());
    s.setWorkerCount(0);
    g.build(s);
    s.run(*g.root);

    CHECK(g.allRan(5));
    CHECK(g.violations.load() == 0);

    s.markDirty();
    CHECK(s.isDirty());
  }

  TEST_CASE("renderScheduler: a rebuilt graph replaces the old one between blocks (#859)") {
    renderScheduler s(2);
    TreeGraph first(3, 3);
    TreeGraph second(2, 6);
    first.build(s);
    for (int b = 0; b < 20; ++b)
      s.run(*first.root);
    second.build(s);
    for (int b = 0; b < 30; ++b)
      s.run(*second.root);
    CHECK(first.allRan(20)); // untouched after the rebuild
    CHECK(second.allRan(30));
    CHECK(first.violations.load() == 0);
    CHECK(second.violations.load() == 0);
  }

  TEST_CASE("renderScheduler: a block cheaper than a wake renders serially (#861)") {
    // Serial gating: in real-time cadence, a scene whose block could save
    // less than opening it costs is rendered by the calling thread alone, and
    // no worker is signalled. These nodes cost well under a microsecond; a
    // park/wake round trip costs microseconds at best.
    renderScheduler s(2);
    TreeGraph g(2, 2);
    g.build(s);

    // Back to back (offline rendering), a light block still opens: to the
    // workers still in their post-block spin, who join for a cache miss, and,
    // when they have all parked, once the run has forgone an open's worth of
    // saving alone (#1398). The open is pinned at 2 us so that a run of these
    // blocks gets there; with 6f6e0c3d's pinned 50 ms it never could, and a
    // worker descheduled past its spin window left the rest of the run serial
    // (~1 run in 4 on a busy host read a serial last block).
    constexpr int kRun = 256;
    int opened = 0;
    for (int b = 0; b < kRun; ++b) {
      s.setWakeCost(2000.f);
      s.run(*g.root);
      if (b > 0 && !s.lastBlockSerial()) ++opened; // block 0 opens unmeasured
    }
    CHECK(g.allRan(kRun));
    CHECK(g.violations.load() == 0);
    CHECK(s.blockCost() > 0.f);
    CHECK(opened > 0);

    // Pin "light": a sanitizer build can make even these nodes cost more than
    // this machine's measured wake. A 50 ms open keeps them far below it.
    s.setWakeCost(50.0e6f);
    // Real-time cadence: blocks far apart, every worker parked. Now the light
    // block is rendered by this thread alone and nobody is woken for it.
    const bool parked = waitFor([&s] { return s.parkedWorkers() == 2; });
    REQUIRE(parked);
    for (int b = 0; b < 32; ++b) {
      busyWait(std::chrono::microseconds(200)); // past the 50 us spin window
      s.run(*g.root);
      CHECK(s.lastBlockSerial());
    }
    CHECK(s.parallelSaving() < s.openCost());
    CHECK(s.parkedWorkers() == 2);
    CHECK(g.allRan(kRun + 32));
    CHECK(g.violations.load() == 0);
    // The last block ran entirely on this thread.
    for (const auto& n : g.nodes) {
      const bool onCaller = n->ranOn.load() == std::this_thread::get_id();
      CHECK(onCaller);
    }

    // Gating off, the same block opens to the workers.
    s.setSerialGating(false);
    s.run(*g.root);
    CHECK_FALSE(s.lastBlockSerial());
    CHECK(g.allRan(kRun + 33));
  }

  TEST_CASE("renderScheduler: a callback's back-to-back light blocks wake nobody (#1398)") {
    // A device callback larger than one block renders its blocks back to
    // back (1136 frames, ~9 blocks of 128, on the Windows host of #1398),
    // with the workers parked since the previous callback. Each of those
    // light blocks used to open and wake every parked worker: a real wake per
    // block, which outlasted the block, so the workers parked again and the
    // next block woke them again. A light block now wakes nobody until its
    // back-to-back run has rendered a wake's worth of work alone.
    renderScheduler s(2);
    TreeGraph g(2, 2);
    g.build(s);
    s.setWakeCost(50.0e6f); // pinned light, as in the case above
    // Measure the block (the first one opens unmeasured), then let the
    // workers park.
    for (int b = 0; b < 4; ++b)
      s.run(*g.root);
    REQUIRE(s.blockCost() > 0.f);
    REQUIRE(s.blockCost() < s.wakeCost());
    const bool parked = waitFor([&s] { return s.parkedWorkers() == 2; });
    REQUIRE(parked);

    int opened = 0;
    for (int cb = 0; cb < 16; ++cb) {
      busyWait(std::chrono::microseconds(200)); // the gap between callbacks
      for (int b = 0; b < 8; ++b) { // one callback: 8 blocks back to back
        s.run(*g.root);
        if (!s.lastBlockSerial()) ++opened;
      }
    }
    CHECK(opened == 0);
    CHECK(s.parkedWorkers() == 2);
    CHECK(g.allRan(4 + 16 * 8));
    CHECK(g.violations.load() == 0);
  }

  TEST_CASE("renderScheduler: a back-to-back run wakes the parked workers once (#1398)") {
    // The other side of the rule above: offline rendering is one long
    // back-to-back run, and joining spinning workers beats rendering alone
    // there. A run that starts with every worker parked renders alone until
    // its serial work reaches one wake (here 1 ms against ~100 us blocks),
    // then wakes them once; from there blocks open to the spinning workers.
    renderScheduler s(2);
    s.setWakeCost(1.0e6f);
    CountRoot root;
    std::vector<std::unique_ptr<BusyTask>> leaves;
    s.beginBuild();
    for (int i = 0; i < 4; ++i) {
      leaves.push_back(std::make_unique<BusyTask>());
      leaves.back()->work = std::chrono::microseconds(25);
      leaves.back()->successor = &root;
      s.addLeaf(*leaves.back());
    }
    s.setDependencies(root, 4);
    s.endBuild();
    for (int b = 0; b < 4; ++b)
      s.run(root);
    REQUIRE(s.blockCost() < s.wakeCost());
    const bool parked = waitFor([&s] { return s.parkedWorkers() == 2; });
    REQUIRE(parked);

    // The first block of the run (not back to back) and the next few (well
    // under a wake of work so far) render alone.
    for (int b = 0; b < 4; ++b) {
      s.run(root);
      CHECK(s.lastBlockSerial());
    }
    // Some block within a few wakes' worth of work opens: the run holds more
    // saving than the short measuring run before it, so it buys once it has
    // outgrown that by two opens (#1399).
    bool opened = false;
    for (int b = 0; b < 80 && !opened; ++b) {
      s.run(root);
      opened = !s.lastBlockSerial();
    }
    CHECK(opened);
    CHECK(root.runs.load() >= 9);
  }

  TEST_CASE("renderScheduler: callbacks too short to win back a wake stop buying one (#1399)") {
    // The rental above pays at most one wake per run, which is still a wake
    // per device callback: on the Windows host of #1399 the #82 scene's
    // ~9-block callbacks reached an open's worth of forgone saving near their
    // end, so each paid a wake it could not win back. Here: 100 us blocks
    // that could save ~67 us each with every worker in, an open pinned at
    // 300 us, and callbacks of 8 blocks — ~530 us of saving, past one open
    // but short of the three a run must typically hold to buy. So after the
    // first callback (whose history is the short measuring run) none does.
    renderScheduler s(2);
    CountRoot root;
    std::vector<std::unique_ptr<BusyTask>> leaves;
    s.beginBuild();
    for (int i = 0; i < 4; ++i) {
      leaves.push_back(std::make_unique<BusyTask>());
      leaves.back()->work = std::chrono::microseconds(25);
      leaves.back()->successor = &root;
      s.addLeaf(*leaves.back());
    }
    s.setDependencies(root, 4);
    s.endBuild();
    for (int b = 0; b < 4; ++b) {
      s.setWakeCost(300000.f);
      s.run(root);
    }
    REQUIRE(s.parallelSaving() < s.openCost());
    REQUIRE(s.parallelSaving() * 8.f > s.openCost());
    const bool parked = waitFor([&s] { return s.parkedWorkers() == 2; });
    REQUIRE(parked);

    int openedAfterFirst = 0;
    for (int cb = 0; cb < 12; ++cb) {
      busyWait(std::chrono::microseconds(200)); // the gap between callbacks
      for (int b = 0; b < 8; ++b) { // one callback: 8 blocks back to back
        s.setWakeCost(300000.f);
        s.run(root);
        if (cb > 0 && !s.lastBlockSerial()) ++openedAfterFirst;
      }
      // Whatever the callback woke parks again before the next one.
      const bool reparked = waitFor([&s] { return s.parkedWorkers() == 2; });
      REQUIRE(reparked);
    }
    INFO("saving ns: " << s.parallelSaving() << ", open cost ns: " << s.openCost());
    CHECK(openedAfterFirst == 0);
    CHECK(root.runs.load() == 4 + 12 * 8);
  }

  TEST_CASE("renderScheduler: a block heavier than a wake fans out to the workers (#861)") {
    // Four 300 us leaves (1.2 ms of work) under one root: above the pinned
    // 100 us wake cost, so the gate keeps opening blocks and the workers take
    // leaves.
    renderScheduler s(3);
    s.setWakeCost(100000.f);
    CountRoot root;
    std::vector<std::unique_ptr<BusyTask>> leaves;
    s.beginBuild();
    for (int i = 0; i < 4; ++i) {
      leaves.push_back(std::make_unique<BusyTask>());
      leaves.back()->work = std::chrono::microseconds(300);
      leaves.back()->successor = &root;
      s.addLeaf(*leaves.back());
    }
    s.setDependencies(root, 4);
    s.endBuild();

    bool sawWorker = false;
    for (int b = 0; b < 24; ++b) {
      s.run(root);
      for (const auto& l : leaves)
        if (l->ranOn.load() != std::this_thread::get_id()) sawWorker = true;
    }
    CHECK(root.runs.load() == 24);
    CHECK(s.blockCost() > 1000000.f * 0.9f);
    CHECK(s.blockCost() > s.wakeCost());
    CHECK_FALSE(s.lastBlockSerial());
    CHECK(sawWorker);
  }

  TEST_CASE("renderScheduler: only work off the critical path counts as parallel (#1399)") {
    // a (200 us) -> mid (100 us) -> root, and b (50 us) -> root. The block is
    // ~350 us of work, but a, mid and root form a ~300 us chain that no
    // number of threads can shorten: only b's ~50 us could leave the calling
    // thread. With no workers there is nothing to share at all.
    //
    // A gap in which the OS deschedules this thread only ever adds to a
    // sample, and the estimate takes a higher sample at once, so one gap while
    // b runs lifts parallelCost() past any tight bound (issue #1448). Each
    // fresh scheduler below takes one sample, the forced one of its first
    // block, and the upper bound is put on the smallest. Were the chain
    // counted, every sample would be at least 340 us.
    CountRoot root;
    BusyTask mid;
    mid.work = std::chrono::microseconds(100);
    mid.successor = &root;
    BusyTask a;
    a.work = std::chrono::microseconds(200);
    a.successor = &mid;
    BusyTask b;
    b.work = std::chrono::microseconds(50);
    b.successor = &root;
    constexpr int kSamples = 16;
    float minParallel = 1.0e30f;
    for (int i = 0; i < kSamples; ++i) {
      renderScheduler s(0);
      s.beginBuild();
      s.addLeaf(a);
      s.addLeaf(b);
      s.setDependencies(mid, 1);
      s.setDependencies(root, 2);
      s.endBuild();
      s.run(root); // a fresh build is always sampled
      INFO("sample " << i << ", block cost ns: " << s.blockCost()
                     << ", parallel cost ns: " << s.parallelCost());
      CHECK(s.blockCost() >= 340000.f);
      CHECK(s.parallelCost() >= 45000.f);
      CHECK(s.parallelSaving() == 0.f);
      minParallel = std::min(minParallel, s.parallelCost());
    }
    INFO("smallest parallel cost ns: " << minParallel);
    CHECK(root.runs.load() == kSamples);
    CHECK(minParallel < 120000.f); // at least 340 us if the chain counted
  }

  TEST_CASE(
      "renderScheduler: a block whose work is one task renders alone, however heavy (#1399)") {
    // The #82 scene's shape: one sound (~27 us on the Windows host of #1399)
    // in one voice slice, beside the empty slices of the default channels.
    // Its whole cost was weighed against a wake, so it opened and woke the
    // workers every block — and rendered ~3x slower than alone, since nobody
    // can share a single task. Here: one 300 us leaf and three empty ones,
    // with an open pinned at 100 us. The workers could take nothing worth
    // that off the calling thread, so the block renders alone.
    renderScheduler s(2);
    CountRoot root;
    std::vector<std::unique_ptr<BusyTask>> leaves;
    s.beginBuild();
    for (int i = 0; i < 4; ++i) {
      leaves.push_back(std::make_unique<BusyTask>());
      leaves.back()->work = std::chrono::microseconds(i == 0 ? 300 : 0);
      leaves.back()->successor = &root;
      s.addLeaf(*leaves.back());
    }
    s.setDependencies(root, 4);
    s.endBuild();
    // Measure it (the first block opens unmeasured), then let the workers park.
    for (int b = 0; b < 4; ++b) {
      s.setWakeCost(100000.f);
      s.run(root);
    }
    REQUIRE(s.blockCost() > s.wakeCost()); // heavier than a wake...
    const bool parked = waitFor([&s] { return s.parkedWorkers() == 2; });
    REQUIRE(parked);

    // ...yet at real-time cadence it never opens.
    int opened = 0;
    for (int b = 0; b < 32; ++b) {
      busyWait(std::chrono::microseconds(200)); // past the 50 us spin window
      s.setWakeCost(100000.f);
      s.run(root);
      if (!s.lastBlockSerial()) ++opened;
    }
    INFO("block cost ns: " << s.blockCost() << ", parallel cost ns: " << s.parallelCost()
                           << ", saving ns: " << s.parallelSaving());
    CHECK(opened == 0);
    CHECK(s.parkedWorkers() == 2);
    CHECK(root.runs.load() == 36);
  }

  TEST_CASE("renderScheduler: a block that is parallel only on cold workers returns to serial "
            "(#1399)") {
    // A sample taken while the block ran in parallel times each task on the
    // thread that ran it: a worker just out of its park runs on cold caches.
    // That overstates the work the workers could take, the block stays open,
    // and the next parallel sample overstates it again — the #82 scene never
    // left parallel rendering on the Windows host of #1399. ColdTask makes it
    // explicit: free on the calling thread, 150 us on a worker. The block is
    // a 200 us leaf on the calling thread's list and two cold leaves on the
    // workers' lists. In parallel it samples as 500 us with 300 us off the
    // critical path; alone it is 200 us with nothing to share. A sampled
    // block near the threshold is rendered alone (a solo sample), which
    // returns it to serial.
    renderScheduler s(2);
    CountRoot root;
    std::atomic<int> coldStarted{0};
    HoldingTask heavy; // the first block always gets its cold sample (#1431)
    heavy.work = std::chrono::microseconds(200);
    heavy.successor = &root;
    heavy.started = &coldStarted;
    heavy.expected = 2;
    std::array<ColdTask, 2> cold;
    s.beginBuild();
    s.addLeaf(heavy); // dealt round-robin while unmeasured: list 0
    for (ColdTask& c : cold) {
      c.coldWork = std::chrono::microseconds(150);
      c.caller = std::this_thread::get_id();
      c.successor = &root;
      c.started = &coldStarted;
      s.addLeaf(c); // lists 1 and 2
    }
    s.setDependencies(root, 3);
    s.endBuild();

    // The longest sampled block that ran no cold leaf on a worker: the ceiling
    // for a warm estimate. A block's cost is the sum of its tasks' own times,
    // so such a block cannot cost more than the time run() took, and a gap in
    // which the OS deschedules this thread counts in both (issue #1431).
    float warmWallNs = 0.f;
    const std::thread::id caller = std::this_thread::get_id();
    std::vector<int> serial;
    for (int b = 0; b < 64; ++b) {
      // Real-time cadence: past the spin window, so every block that opens
      // wakes parked workers. On a loaded machine a worker can be descheduled
      // in its spin and park much later, and a light block opens while one is
      // still spinning, so wait until both really are parked (issue #1431).
      busyWait(std::chrono::microseconds(200));
      const bool parked = waitFor([&s] { return s.parkedWorkers() == 2; });
      REQUIRE(parked);
      s.setWakeCost(100000.f);
      const auto start = std::chrono::steady_clock::now();
      s.run(root);
      const std::chrono::duration<float, std::nano> wall = std::chrono::steady_clock::now() - start;
      serial.push_back(s.lastBlockSerial() ? 1 : 0);
      const bool sampled = b % static_cast<int>(renderScheduler::COST_SAMPLE_PERIOD) == 0;
      const bool warm = cold[0].ranOn.load() == caller && cold[1].ranOn.load() == caller;
      if (sampled && warm && wall.count() > warmWallNs) warmWallNs = wall.count();
      if (sampled && s.lastBlockSerial()) {
        // Back in serial on the warm estimate, not the cold 500 us. Checked at
        // every sample, since a gap in a later one raises the ceiling.
        INFO("block " << b << ", warm wall ns: " << warmWallNs);
        CHECK(s.blockCost() <= warmWallNs);
      }
    }
    INFO("block cost ns: " << s.blockCost() << ", parallel cost ns: " << s.parallelCost()
                           << ", saving ns: " << s.parallelSaving()
                           << ", warm wall ns: " << warmWallNs);
    CHECK(root.runs.load() == 64);
    CHECK(serial.front() == 0); // the unmeasured first block opens
    // Within a sample period or two it renders alone, and stays there.
    int tailSerial = 0;
    for (std::size_t b = 40; b < serial.size(); ++b)
      tailSerial += serial[b];
    CHECK(tailSerial == 24);
  }

  TEST_CASE("renderScheduler: a task's cost is its own time, not its continuations' (#861)") {
    // leaf (200 us) -> root (400 us), run by the calling thread. The root runs
    // inline inside the leaf's arrive(), so the leaf's elapsed time includes
    // it; the measured cost must not.
    //
    // A gap in which the OS deschedules this thread only ever adds to a
    // sample, so a tight bound on one sample assumes the thread was not
    // preempted (issue #1448). Each sampled block is read on its own (the
    // estimates are cleared before it, so it stores its sample as is) and the
    // upper bounds are put on the smallest: one sample in kSamples without a
    // long gap is enough. Were the root charged to the leaf, every leaf sample
    // would be at least 600 us.
    renderScheduler s(0);
    BusyTask root;
    root.work = std::chrono::microseconds(400);
    BusyTask leaf;
    leaf.work = std::chrono::microseconds(200);
    leaf.successor = &root;
    s.beginBuild();
    s.addLeaf(leaf);
    s.setDependencies(root, 1);
    s.endBuild();
    CHECK(leaf.cost() == 0.f); // never timed yet
    constexpr int kSamples = 16;
    float minLeaf = 1.0e30f;
    float minRoot = 1.0e30f;
    for (int i = 0; i < kSamples; ++i) {
      leaf.setCost(0.f);
      root.setCost(0.f);
      // At most one sample period of blocks: the first sampled one times both.
      for (std::uint32_t b = 0; b < renderScheduler::COST_SAMPLE_PERIOD && leaf.cost() == 0.f; ++b)
        s.run(root);
      INFO("sample " << i << ", leaf cost ns: " << leaf.cost()
                     << ", root cost ns: " << root.cost());
      REQUIRE(leaf.cost() > 0.f);
      CHECK(leaf.cost() >= 190000.f);
      CHECK(root.cost() >= 380000.f);
      minLeaf = std::min(minLeaf, leaf.cost());
      minRoot = std::min(minRoot, root.cost());
    }
    INFO("smallest leaf cost ns: " << minLeaf << ", smallest root cost ns: " << minRoot);
    CHECK(minLeaf < 400000.f); // at least 600 us if the root were charged to it
    CHECK(minRoot < 590000.f);
    // The block estimate is the sum of both.
    CHECK(s.blockCost() >= 590000.f);
  }

  TEST_CASE("renderScheduler: leaves are dealt by measured cost (#861)") {
    // Two lists (calling thread + one worker). Round-robin would put both
    // expensive leaves on list 0; the cost-driven deal balances them.
    renderScheduler s(1);
    CountRoot root;
    std::array<BusyTask, 4> leaves;
    const float costs[] = {1000.f, 1000.f, 10.f, 10.f};
    for (std::size_t i = 0; i < leaves.size(); ++i) {
      leaves[i].successor = &root;
      leaves[i].setCost(costs[i]);
    }
    s.beginBuild();
    for (auto& l : leaves)
      s.addLeaf(l);
    s.setDependencies(root, 4);
    s.endBuild();
    CHECK(s.assignedCost(0) == doctest::Approx(1010.f));
    CHECK(s.assignedCost(1) == doctest::Approx(1010.f));
    CHECK_FALSE(s.isDirty()); // every leaf was measured: no rebalance pending
    s.run(root);
    CHECK_FALSE(s.isDirty());

    // Unmeasured leaves weigh 1 ns each: round-robin, and one rebuild is asked
    // for once the first sample has measured them.
    for (auto& l : leaves)
      l.setCost(0.f);
    s.beginBuild();
    for (auto& l : leaves)
      s.addLeaf(l);
    s.setDependencies(root, 4);
    s.endBuild();
    CHECK(s.assignedCost(0) == doctest::Approx(2.f));
    CHECK(s.assignedCost(1) == doctest::Approx(2.f));
    s.run(root); // a fresh build is always sampled
    CHECK(s.isDirty());
    for (const auto& l : leaves)
      CHECK(l.cost() > 0.f);
    CHECK(root.runs.load() == 2);
  }

  TEST_CASE("renderScheduler: auto worker count is physical cores - 1, capped (#861)") {
    const Int n = renderScheduler::autoWorkerCount();
    CHECK(n >= 0);
    CHECK(n <= renderScheduler::MAX_AUTO_WORKERS);
    const auto logical = static_cast<Int>(std::thread::hardware_concurrency());
    if (logical > 0) CHECK(n < logical); // never more workers than logical CPUs - 1
    renderScheduler s(-1);
    CHECK(s.workerCount() == n);
    CHECK(s.requestedWorkerCount() == -1);
    renderScheduler big(1000);
    CHECK(big.workerCount() == renderScheduler::MAX_WORKERS);
  }

  TEST_CASE("renderScheduler: workers are placed on performance cores first (#862)") {
    using YSE::INTERNAL::cpuTopology;
    const cpuTopology& topo = cpuTopology::machine();
    const auto order = topo.placementOrder();
    // One more worker than there are cores, so the plan wraps around.
    const Int count = static_cast<Int>(order.size()) + 1;
    renderScheduler s(count > renderScheduler::MAX_WORKERS ? renderScheduler::MAX_WORKERS : count);
    const Int n = s.workerCount();
    for (Int i = 1; i <= n; ++i) {
      if (order.empty()) {
        CHECK(s.workerCore(i) == nullptr);
      } else {
        // Worker i takes entry i % size: entry 0 — the first performance
        // core — is the calling thread's until every other core has a worker.
        CHECK(s.workerCore(i) == order[static_cast<std::size_t>(i) % order.size()]);
      }
    }
    CHECK(s.workerCore(0) == nullptr);
    CHECK(s.workerCore(n + 1) == nullptr);

    // Each worker tries its hint first thing on its own thread.
    const bool settled = waitFor([&s] { return s.placementHintsPending() == 0; });
    REQUIRE(settled);
    const Int accepted = s.placementHintsAccepted();
    INFO(s.describePlacement());
    CHECK(s.describePlacement().rfind("render workers: " + std::to_string(n) + " (requested)", 0) ==
          0);
#if defined(_WIN32)
    // An ideal processor within the process's own affinity is always
    // accepted.
    if (!order.empty()) CHECK(accepted == n);
#elif defined(__linux__)
    // Uniform machine: no hint (a single-core mask would be a hard pin).
    // Hybrid: every worker on a performance core narrows itself to that
    // cluster; the wrapped-around ones on efficiency cores are left alone.
    if (!topo.hybrid) {
      CHECK(accepted == 0);
    } else {
      CHECK(accepted <= topo.performanceCores());
    }
#else
    CHECK(accepted == 0);
#endif

    // Performance cores fill first: a worker lands on an efficiency core only
    // once every performance core but the calling thread's has one, and the
    // auto count gives every worker a physical core of its own.
    renderScheduler a(-1);
    const Int perf = topo.performanceCores();
    for (Int i = 1; i <= a.workerCount(); ++i) {
      const auto* c = a.workerCore(i);
      if (c == nullptr) continue;
      CHECK(c->efficient == (i >= perf));
      for (Int j = 1; j < i; ++j)
        CHECK(a.workerCore(j) != c);
    }

    // A re-size re-plans; the blocks still run.
    TreeGraph g(2, 3);
    s.setWorkerCount(2);
    g.build(s);
    for (int b = 0; b < 8; ++b)
      s.run(*g.root);
    CHECK(g.allRan(8));
    CHECK(g.violations.load() == 0);
    if (!order.empty()) CHECK(s.workerCore(1) == order[1 % order.size()]);
  }

  TEST_CASE("renderScheduler: a graph without leaves is refused, not spun on (#859)") {
    renderScheduler s(1);
    CountRoot root;
    s.beginBuild();
    s.setDependencies(root, 1); // nothing will ever arrive
    s.endBuild();
    s.run(root); // must return
    CHECK(root.runs.load() == 0);
  }

} // TEST_SUITE
