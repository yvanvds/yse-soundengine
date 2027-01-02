/*
  ==============================================================================

    denormalGuard.h
    Flush-to-zero / denormals-are-zero for the audio thread.

    Without this, any IIR feedback path (one-pole filters, reverb tails) can
    decay into subnormal floats which slow x86/ARM FPU arithmetic by 10-100x,
    pegging the audio callback at high CPU even when the graph is effectively
    silent. See issue #53.

    Call enableFlushToZero() once at the top of every audio callback. It is a
    single MXCSR / FPCR write (per-thread state). Re-setting on every callback
    is safe and keeps us robust to backends that recycle callback threads.

    On a thread that belongs to the host, use a flushToZeroScope: it puts the
    thread's own mode back at the end (issue #1744).

  ==============================================================================
*/

#ifndef DENORMAL_GUARD_H_INCLUDED
#define DENORMAL_GUARD_H_INCLUDED

#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
#include <pmmintrin.h>
#include <xmmintrin.h>
#elif defined(__aarch64__) || defined(__arm__)
#include <cstdint>
#endif

namespace YSE {
  namespace INTERNAL {

    inline void enableFlushToZero() {
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
      _MM_SET_FLUSH_ZERO_MODE(_MM_FLUSH_ZERO_ON);
      _MM_SET_DENORMALS_ZERO_MODE(_MM_DENORMALS_ZERO_ON);
#elif defined(__aarch64__)
      std::uint64_t fpcr;
      asm volatile("mrs %0, fpcr" : "=r"(fpcr));
      fpcr |= (std::uint64_t(1) << 24);
      asm volatile("msr fpcr, %0" : : "r"(fpcr));
#elif defined(__arm__)
      std::uint32_t fpscr;
      asm volatile("vmrs %0, fpscr" : "=r"(fpscr));
      fpscr |= (std::uint32_t(1) << 24);
      asm volatile("vmsr fpscr, %0" : : "r"(fpscr));
#endif
    }

    // Flushes to zero on this thread for as long as it lives. Only the flush
    // bits go back to what they were: the rest of the register is not ours.
    class flushToZeroScope {
    public:
      flushToZeroScope() : before(flushBits()) {
        enableFlushToZero();
      }
      ~flushToZeroScope() {
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
        _mm_setcsr((_mm_getcsr() & ~FLUSH_MASK) | before);
#elif defined(__aarch64__)
        std::uint64_t fpcr;
        asm volatile("mrs %0, fpcr" : "=r"(fpcr));
        fpcr = (fpcr & ~FLUSH_MASK) | before;
        asm volatile("msr fpcr, %0" : : "r"(fpcr));
#elif defined(__arm__)
        std::uint32_t fpscr;
        asm volatile("vmrs %0, fpscr" : "=r"(fpscr));
        fpscr = (fpscr & ~FLUSH_MASK) | before;
        asm volatile("vmsr fpscr, %0" : : "r"(fpscr));
#endif
      }
      flushToZeroScope(const flushToZeroScope&) = delete;
      flushToZeroScope& operator=(const flushToZeroScope&) = delete;

    private:
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
      using bits = unsigned int;
      static constexpr bits FLUSH_MASK = _MM_FLUSH_ZERO_MASK | _MM_DENORMALS_ZERO_MASK;
#elif defined(__aarch64__)
      using bits = std::uint64_t;
      static constexpr bits FLUSH_MASK = bits(1) << 24;
#elif defined(__arm__)
      using bits = std::uint32_t;
      static constexpr bits FLUSH_MASK = bits(1) << 24;
#else
      using bits = unsigned int;
#endif

      static bits flushBits() {
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
        return _mm_getcsr() & FLUSH_MASK;
#elif defined(__aarch64__)
        std::uint64_t fpcr;
        asm volatile("mrs %0, fpcr" : "=r"(fpcr));
        return fpcr & FLUSH_MASK;
#elif defined(__arm__)
        std::uint32_t fpscr;
        asm volatile("vmrs %0, fpscr" : "=r"(fpscr));
        return fpscr & FLUSH_MASK;
#else
        return 0;
#endif
      }

      const bits before;
    };

  } // namespace INTERNAL
} // namespace YSE

#endif
