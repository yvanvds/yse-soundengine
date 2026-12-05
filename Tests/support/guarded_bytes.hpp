// Bytes that end exactly where readable memory does (issue #1323).
//
// A test of a bounded read hands the code a string that never terminates and
// checks that nothing reads past the bytes it was given. A heap buffer only
// proves that under ASan; an unbounded scan of one in a plain build walks on
// into whatever follows and usually finds a zero. Here the bytes are placed at
// the end of a page whose successor is mapped inaccessible, so one byte too
// many faults in every build, sanitized or not.

#ifndef YSE_TESTS_SUPPORT_GUARDED_BYTES_HPP
#define YSE_TESTS_SUPPORT_GUARDED_BYTES_HPP

#include <cstddef>
#include <cstring>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace TestHelpers {

  class GuardedBytes {
  public:
    // `count` copies of `fill`, no terminator, the last one right before the
    // inaccessible page. `count` must fit one page.
    GuardedBytes(std::size_t count, char fill) : count_(count) {
#if defined(_WIN32)
      SYSTEM_INFO info;
      GetSystemInfo(&info);
      page_ = info.dwPageSize;
      auto* base = static_cast<char*>(
          VirtualAlloc(nullptr, page_ * 2, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
      if (base != nullptr) {
        DWORD old = 0;
        if (VirtualProtect(base + page_, page_, PAGE_NOACCESS, &old) == 0) {
          VirtualFree(base, 0, MEM_RELEASE);
          base = nullptr;
        }
      }
#else
      page_ = static_cast<std::size_t>(sysconf(_SC_PAGESIZE));
      void* mapped =
          mmap(nullptr, page_ * 2, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
      auto* base = mapped == MAP_FAILED ? nullptr : static_cast<char*>(mapped);
      if (base != nullptr && mprotect(base + page_, page_, PROT_NONE) != 0) {
        munmap(base, page_ * 2);
        base = nullptr;
      }
#endif
      if (base == nullptr || count_ > page_) {
        release(base);
        return;
      }
      base_ = base;
      data_ = base_ + page_ - count_;
      std::memset(data_, fill, count_);
    }

    ~GuardedBytes() {
      release(base_);
    }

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
    void release(char* base) const {
      if (base == nullptr) return;
#if defined(_WIN32)
      VirtualFree(base, 0, MEM_RELEASE);
#else
      munmap(base, page_ * 2);
#endif
    }

    std::size_t count_ = 0;
    std::size_t page_ = 0;
    char* base_ = nullptr;
    char* data_ = nullptr;
  };

} // namespace TestHelpers

#endif // YSE_TESTS_SUPPORT_GUARDED_BYTES_HPP
