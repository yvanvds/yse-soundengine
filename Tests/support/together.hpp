// Runs two functions at the same moment, again and again: `other` on a thread of its own and
// `here` on the calling one. For a collision that takes far less than a block, such as a message
// that comes in while a block is rendered (issue #1699). Between two rounds the other thread
// only waits, so the test may read and change everything.

#ifndef YSE_TESTS_SUPPORT_TOGETHER_HPP
#define YSE_TESTS_SUPPORT_TOGETHER_HPP

#include <atomic>
#include <functional>
#include <thread>
#include <utility>

namespace TestHelpers {

  class Together {
  public:
    explicit Together(std::function<void()> other)
      : other_(std::move(other)), thread_([this] { Loop(); }) {}
    ~Together() {
      quit_ = true;
      begun_.fetch_add(1, std::memory_order_release);
      thread_.join();
    }
    Together(const Together&) = delete;
    Together& operator=(const Together&) = delete;
    Together(Together&&) = delete;
    Together& operator=(Together&&) = delete;

    // `here` starts `wait` empty turns after `other`: vary it from round to round, so that
    // the two meet at every point of a block.
    template <typename Here> void operator()(int wait, Here&& here) {
      const int round = begun_.fetch_add(1, std::memory_order_acq_rel) + 1;
      while (started_.load(std::memory_order_acquire) != round)
        std::this_thread::yield();
      for (int i = 0; i < wait; i++)
        (void)started_.load(std::memory_order_acquire);
      std::forward<Here>(here)();
      while (done_.load(std::memory_order_acquire) != round)
        std::this_thread::yield();
    }

  private:
    void Loop() {
      for (int round = 1;; round++) {
        while (begun_.load(std::memory_order_acquire) != round)
          std::this_thread::yield();
        if (quit_) return;
        started_.store(round, std::memory_order_release);
        other_();
        done_.store(round, std::memory_order_release);
      }
    }

    std::function<void()> other_;
    // Written before the last round begins, and read after that.
    bool quit_ = false;
    std::atomic<int> begun_{0};
    std::atomic<int> started_{0};
    std::atomic<int> done_{0};
    std::thread thread_; // last: it runs as soon as it exists
  };

} // namespace TestHelpers

#endif // YSE_TESTS_SUPPORT_TOGETHER_HPP
