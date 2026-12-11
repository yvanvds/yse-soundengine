// See guarded_bytes.hpp (issues #1323, #1387).

#include "guarded_bytes.hpp"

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

TestHelpers::GuardedBytes::GuardedBytes(std::size_t count, char fill) : count_(count) {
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

TestHelpers::GuardedBytes::~GuardedBytes() {
  release(base_);
}

void TestHelpers::GuardedBytes::release(char* base) const {
  if (base == nullptr) return;
#if defined(_WIN32)
  VirtualFree(base, 0, MEM_RELEASE);
#else
  munmap(base, page_ * 2);
#endif
}
