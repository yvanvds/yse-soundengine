// Single definition of the test-suite heap-allocation probe (see
// support/alloc_probe.hpp). The replaceable global operator new/delete live
// here — in exactly one TU — so including the header from many test files
// cannot produce a multiple-definition link error.

#include "support/alloc_probe.hpp"

#include <cstdlib>
#include <cstring>
#include <new>
#include <string>
#include <vector>

namespace TestHelpers {
  namespace {
    // Probe state, per thread (issue #701). A replaced `operator new` is
    // process-wide and runs on every thread in the process, including ones that
    // allocate long before any probe exists; the *counting* is what has to be
    // scoped, so that a probe reports its own thread's allocations and not the
    // background pool's.
    //
    // Every one of these is a trivially destructible type with a constant
    // initializer on purpose. That is what makes the TLS access a plain slot
    // read: no lazy-init guard and no __cxa_thread_atexit registration, either
    // of which could allocate and re-enter the very operator that is reading
    // the slot.
    thread_local bool t_probe_active = false;
    thread_local int t_alloc_count = 0;
    thread_local std::size_t t_alloc_largest = 0;

    // Single-block size watch — see the header (issue #662).
    thread_local bool t_watch_arm = false;
    thread_local void* t_watch_ptr = nullptr;
    thread_local std::size_t t_watch_new_size = 0;
    thread_local std::size_t t_watch_delete_size = 0;
    thread_local bool t_watch_sized_delete = false;

    // Allocation failure — see AllocFailScope in the header (issue #1314).
    thread_local bool t_fail_active = false;

    // Filled allocations — see AllocFillScope in the header (issue #1608).
    thread_local bool t_fill_active = false;
    thread_local unsigned char t_fill_byte = 0;
  } // namespace

  namespace detail {
    void probeArm() noexcept {
      t_alloc_count = 0;
      t_alloc_largest = 0;
      t_probe_active = true;
    }
    void probeDisarm() noexcept {
      t_probe_active = false;
    }
    int probeCount() noexcept {
      return t_alloc_count;
    }
    std::size_t probeLargest() noexcept {
      return t_alloc_largest;
    }

    void watchArm() noexcept {
      t_watch_ptr = nullptr;
      t_watch_new_size = 0;
      t_watch_delete_size = 0;
      t_watch_sized_delete = false;
      t_watch_arm = true;
    }
    void watchDisarm() noexcept {
      t_watch_arm = false;
      t_watch_ptr = nullptr;
    }
    std::size_t watchNewSize() noexcept {
      return t_watch_new_size;
    }
    std::size_t watchDeleteSize() noexcept {
      return t_watch_delete_size;
    }
    bool watchSawSizedDelete() noexcept {
      return t_watch_sized_delete;
    }

    void failArm() noexcept {
      t_fail_active = true;
    }
    void failDisarm() noexcept {
      t_fail_active = false;
    }

    void fillArm(unsigned char byte) noexcept {
      t_fill_byte = byte;
      t_fill_active = true;
    }
    void fillDisarm() noexcept {
      t_fill_active = false;
    }
  } // namespace detail
} // namespace TestHelpers

// ThreadSanitizer ships its own replaceable operator new/delete in
// libclang_rt.tsan_cxx, so defining ours too is a multiple-definition link
// error (issue #229 wired a TSan build of the test binary). Skip the probe
// under TSan: the audio-path checks assert g_alloc_count == 0, which then holds
// trivially because the counter is never touched.
#if defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define YSE_UNDER_TSAN 1
#endif
#endif
#if defined(__SANITIZE_THREAD__)
#define YSE_UNDER_TSAN 1
#endif

#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define YSE_UNDER_ASAN 1
#endif
#endif
#if defined(__SANITIZE_ADDRESS__)
#define YSE_UNDER_ASAN 1
#endif

// AddressSanitizer ships operators too, and whether they collide with ours is
// an object-format question (issue #671).
//
// On ELF the runtime's are weak and the executable's definition preempts them,
// so the replacements below are simply used and the probe works as it does in
// a plain build — that is what the Linux `tests-asan` gate has always run.
//
// On PE/COFF there is no preemption: libclang_rt.asan_dynamic *exports*
// operator new/delete, and its import library defines the same symbols this TU
// does, so the link fails outright with `duplicate symbol: operator new`. There
// was therefore no ASan build of the test binary on Windows at all — the
// platform most of the development happens on.
//
// So on Windows the probe steps aside and lets the runtime own the operators,
// then counts through `__sanitizer_install_malloc_and_free_hooks` instead:
// every ASan allocation, including the ones its operator new makes, runs the
// malloc hook. The counter keeps working — this is deliberately *not* the TSan
// carve-out, which would turn every `g_alloc_count == 0` assertion vacuous —
// and handing new/delete back to the runtime buys the thing the whole exercise
// is for: ASan can see `new-delete-type-mismatch` again (issue #662), which it
// cannot when our operators funnel every new and delete into malloc/free.
//
// Two consequences of counting mallocs rather than `operator new` calls, both
// in the safe direction: raw `malloc`/`realloc`/`strdup` on a probed path now
// count too (a wider net, never a narrower one), and the AllocWatch stays
// inert, because the free hook carries no size and a watch that cannot compare
// the two halves has nothing to report. ASan itself reports that mismatch as a
// hard error there, which is strictly the better instrument.
#if defined(YSE_UNDER_ASAN) && defined(_WIN32)
#define YSE_PROBE_VIA_ASAN_HOOKS 1
#endif

#if defined(YSE_PROBE_VIA_ASAN_HOOKS)
#include <sanitizer/allocator_interface.h>

namespace {
  // The whole cost imposed on every allocation in the process, same as the
  // replaced operator below: one thread-local flag test. The counters live in
  // this TU (see the top of the file), so the hook reads them directly.
  void probeMallocHook(const volatile void* p, std::size_t n) {
    if (!p || !TestHelpers::t_probe_active) return;
    ++TestHelpers::t_alloc_count;
    if (n > TestHelpers::t_alloc_largest) TestHelpers::t_alloc_largest = n;
  }
  void probeFreeHook(const volatile void*) {}

  // Installed during static initialisation of this TU, so the hook is live
  // before any test opens a scope. Nothing else in the suite reads the flag;
  // it exists to give the call a home at namespace scope.
  [[maybe_unused]] const bool g_asan_hooks_installed =
      __sanitizer_install_malloc_and_free_hooks(probeMallocHook, probeFreeHook) != 0;
} // namespace
#endif

#if !defined(YSE_UNDER_TSAN) && !defined(YSE_PROBE_VIA_ASAN_HOOKS)
namespace TestHelpers {
  namespace {
    // The whole cost the probe imposes on every allocation in the process: one
    // thread-local flag test. A thread with no probe open — the slow pool's
    // worker, PortAudio's callback thread — falls straight through.
    inline void count_new(std::size_t n) noexcept {
      if (!t_probe_active) return;
      ++t_alloc_count;
      if (n > t_alloc_largest) t_alloc_largest = n;
    }
    // std::malloc, with the block filled while an AllocFillScope is open.
    inline void* allocate(std::size_t n) noexcept {
      if (n == 0) n = 1;
      void* p = std::malloc(n);
      if (p && t_fill_active) std::memset(p, t_fill_byte, n);
      return p;
    }
    // Claim the first allocation made after a watch was armed, on the thread
    // that armed it.
    inline void watch_new(void* p, std::size_t n) noexcept {
      if (!p || !t_watch_arm) return;
      t_watch_arm = false;
      t_watch_new_size = n;
      t_watch_ptr = p;
    }
    inline void watch_delete(void* p, std::size_t n, bool sized) noexcept {
      if (!p || t_watch_ptr != p) return;
      t_watch_sized_delete = sized;
      t_watch_delete_size = n;
    }
  } // namespace
} // namespace TestHelpers

void* operator new(std::size_t n) {
  TestHelpers::count_new(n);
  if (TestHelpers::t_fail_active) throw std::bad_alloc{};
  if (void* p = TestHelpers::allocate(n)) {
    TestHelpers::watch_new(p, n);
    return p;
  }
  throw std::bad_alloc{};
}

// Route the nothrow form through malloc too. libsndfile's sndfile.hh allocates
// SNDFILE_ref with `new (std::nothrow)`; without this override that allocation
// would go through the default (ASan-instrumented) operator new while the
// matching delete below frees it with std::free, which AddressSanitizer flags
// as an alloc-dealloc-mismatch (issue #219).
void* operator new(std::size_t n, const std::nothrow_t&) noexcept {
  TestHelpers::count_new(n);
  if (TestHelpers::t_fail_active) return nullptr;
  void* p = TestHelpers::allocate(n);
  TestHelpers::watch_new(p, n);
  return p;
}

// The array forms (issue #697). They are separately replaceable, and leaving
// them out was a second blind spot: on PE/COFF the default `operator new[]`
// lives in the C++ runtime, so `new T[n]` from a test or from engine code
// counted 0. Each one counts and allocates on its own rather than delegating
// to the scalar form above — on ELF that delegation is preempted too, so
// forwarding would count one `new T[n]` twice.
//
// Deliberately not wired into the AllocWatch: that watch exists to catch a
// sized-delete mismatch from deleting a subclass through a non-virtual base
// pointer, which is a scalar-delete story. Claiming an array allocation as
// "the next operator new" would only let unrelated traffic steal the watch.
void* operator new[](std::size_t n) {
  TestHelpers::count_new(n);
  if (TestHelpers::t_fail_active) throw std::bad_alloc{};
  if (void* p = TestHelpers::allocate(n)) return p;
  throw std::bad_alloc{};
}

void* operator new[](std::size_t n, const std::nothrow_t&) noexcept {
  TestHelpers::count_new(n);
  if (TestHelpers::t_fail_active) return nullptr;
  return TestHelpers::allocate(n);
}

void operator delete(void* p) noexcept {
  TestHelpers::watch_delete(p, 0, false);
  std::free(p);
}
void operator delete(void* p, std::size_t n) noexcept {
  TestHelpers::watch_delete(p, n, true);
  std::free(p);
}
void operator delete(void* p, const std::nothrow_t&) noexcept {
  TestHelpers::watch_delete(p, 0, false);
  std::free(p);
}
// Matching array deletes: every block above came from std::malloc, so it has
// to come back to std::free. Without these the runtime's own operator delete[]
// would free it, which AddressSanitizer reports as an alloc-dealloc-mismatch
// (the same reason the nothrow scalar form is replaced — issue #219).
void operator delete[](void* p) noexcept {
  std::free(p);
}
void operator delete[](void* p, std::size_t) noexcept {
  std::free(p);
}
void operator delete[](void* p, const std::nothrow_t&) noexcept {
  std::free(p);
}
#endif // YSE_UNDER_TSAN

// ── Capability measurement (issue #697) ─────────────────────────────────────
//
// Deliberately measured rather than deduced from #ifdefs: the answer depends
// on the object format *and* on how this binary happened to be linked, and a
// probe that guesses wrong about its own reach is exactly the failure the
// issue describes. See support/test_alloc_probe.cpp for the gate that reads
// these.
namespace {
  // Kept volatile so neither the canary allocation nor its size can be
  // constant-folded away: an elided allocation would look like a blind probe,
  // and [expr.new]/12 lets a compiler drop one. Escaping the buffer's address
  // into g_canary_ptr makes the storage observably used, which is what keeps
  // the allocation.
  volatile std::size_t g_canary_size = 4096;
  volatile char g_canary_sink = 0;
  void* volatile g_canary_ptr = nullptr;
} // namespace

namespace TestHelpers {

  // Measured on whichever thread asks first and cached: the probe's reach is a
  // property of how the binary was linked, not of the calling thread. The
  // measurement itself allocates on the calling thread, inside its own scope,
  // so it is correct wherever it runs.
  bool probeCountsAllocations() {
    static const bool counted = [] {
      ProbeScope probe;
      std::vector<char> v;
      v.resize(g_canary_size);
      v[0] = 'y';
      g_canary_ptr = v.data();
      g_canary_sink = v[0];
      return g_alloc_count.load() > 0;
    }();
    return counted;
  }

  bool probeSeesStringAllocations() {
    static const bool counted = [] {
      ProbeScope probe;
      // Well past any small-string buffer, so the heap is the only place this
      // can live.
      std::string s(g_canary_size, 'y');
      g_canary_ptr = s.data();
      g_canary_sink = s[0];
      return g_alloc_count.load() > 0;
    }();
    return counted;
  }

  bool probeCanFailAllocations() {
    static const bool fails = [] {
      bool threw = false;
      {
        AllocFailScope refuse;
        try {
          g_canary_ptr = ::operator new(g_canary_size);
          ::operator delete(g_canary_ptr);
          g_canary_ptr = nullptr;
        } catch (const std::bad_alloc&) {
          threw = true;
        }
      }
      return threw;
    }();
    return fails;
  }

} // namespace TestHelpers
