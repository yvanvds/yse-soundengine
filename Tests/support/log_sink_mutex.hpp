// The lock a test's YSE::logHandler takes inside AddMessage() (issue #1308).
//
// The engine calls AddMessage() with its own sink mutex held, so every lock a
// handler takes there is ordered after the sink mutex. The engine also logs
// while it holds locks of its own: filePlaylist::append() keeps `edit` while
// a soundFile constructor logs, so that lock is ordered before the sink mutex.
// Neither order is a problem until two such locks share an address.
//
// They do share one in the shared yse_unit_tests process, because both kinds
// usually live on a test case's stack: the filePlaylist in a playlist case,
// the LogCapture in a .dict.print case. A libstdc++ std::mutex has a trivial
// destructor that never calls pthread_mutex_destroy, and a stack frame is
// never freed, so ThreadSanitizer is never told the first mutex is gone. It
// keeps its lock-order edges and hands them to whatever mutex next lands on
// that slot. Every case's frame sits at the same depth under
// doctest::Context::run, so two mutexes at the same offset in different cases
// share an address on every run. When no reset of TSan's deadlock graph
// falls between them, TSan joins `edit -> sink` and `sink -> capture` into a
// cycle and reports a lock-order inversion (#1308) that no single object takes
// part in. When the graph resets depends on how many mutexes the run has
// locked so far, so this comes and goes as suites are added.
//
// This mutex keeps its state on the heap instead. When it is freed, TSan drops
// that address's sync state, and a later mutex at that address starts with no
// history. A handler's lock therefore can't take on the edges of a stack mutex
// the engine held while logging. Use it in place of std::mutex for any lock a
// test handler takes in AddMessage(), and for the accessors that read what the
// handler collected. It is BasicLockable, so std::lock_guard<LogSinkMutex>
// works with it.

#ifndef YSE_TESTS_SUPPORT_LOG_SINK_MUTEX_HPP
#define YSE_TESTS_SUPPORT_LOG_SINK_MUTEX_HPP

#include <memory>
#include <mutex>

namespace TestHelpers {

  class LogSinkMutex {
  public:
    void lock() {
      mutex_->lock();
    }
    void unlock() {
      mutex_->unlock();
    }

  private:
    std::unique_ptr<std::mutex> mutex_ = std::make_unique<std::mutex>();
  };

} // namespace TestHelpers

#endif // YSE_TESTS_SUPPORT_LOG_SINK_MUTEX_HPP
