// Bytes that end exactly where readable memory does (issue #1323).
//
// A test of a bounded read hands the code a string that never terminates and
// checks that nothing reads past the bytes it was given. A heap buffer only
// proves that under ASan; an unbounded scan of one in a plain build walks on
// into whatever follows and usually finds a zero. Here the bytes are placed at
// the end of a page whose successor is mapped inaccessible, so one byte too
// many faults in every build, sanitized or not.
//
// The platform code lives in guarded_bytes.cpp, so <windows.h> stays out of
// the test files that include this (issue #1387): its wingdi.h defines
// RELATIVE, which clobbers YSE::SOUND::RELATIVE in any engine header that
// comes after it.

#ifndef YSE_TESTS_SUPPORT_GUARDED_BYTES_HPP
#define YSE_TESTS_SUPPORT_GUARDED_BYTES_HPP

#include <cstddef>

namespace TestHelpers {

  class GuardedBytes {
  public:
    // `count` copies of `fill`, no terminator, the last one right before the
    // inaccessible page. `count` must fit one page.
    GuardedBytes(std::size_t count, char fill);
    ~GuardedBytes();

    GuardedBytes(const GuardedBytes&) = delete;
    GuardedBytes& operator=(const GuardedBytes&) = delete;
    GuardedBytes(GuardedBytes&&) = delete;
    GuardedBytes& operator=(GuardedBytes&&) = delete;

    // Null when the platform refused the mapping.
    const char* data() const {
      return data_;
    }
    std::size_t size() const {
      return count_;
    }

  private:
    void release(char* base) const;

    std::size_t count_ = 0;
    std::size_t page_ = 0;
    char* base_ = nullptr;
    char* data_ = nullptr;
  };

} // namespace TestHelpers

#endif // YSE_TESTS_SUPPORT_GUARDED_BYTES_HPP
