// Break into a call between two of its machine instructions, for tests of
// lock-free code. What the interruption does is what another thread did while
// this one was off the CPU at that point, so a race a few instructions wide is
// hit on purpose, at every point it could happen, instead of being waited for
// (issue #1507).
//
// x86-64 Linux only: a thread can set the CPU's trap flag on itself there, and
// gets a SIGTRAP after each instruction. Not under ThreadSanitizer, whose
// runtime would be interrupted inside its own locks. Elsewhere
// YSE_TESTS_SINGLE_STEP is 0 and the header holds nothing else.

#ifndef YSE_TESTS_SUPPORT_SINGLE_STEP_HPP
#define YSE_TESTS_SUPPORT_SINGLE_STEP_HPP

#if defined(__linux__) && defined(__x86_64__)
#define YSE_TESTS_SINGLE_STEP 1
#else
#define YSE_TESTS_SINGLE_STEP 0
#endif

#if defined(__has_feature)
#if __has_feature(thread_sanitizer)
#undef YSE_TESTS_SINGLE_STEP
#define YSE_TESTS_SINGLE_STEP 0
#endif
#endif
#if defined(__SANITIZE_THREAD__)
#undef YSE_TESTS_SINGLE_STEP
#define YSE_TESTS_SINGLE_STEP 0
#endif

#if YSE_TESTS_SINGLE_STEP

#include <signal.h>
#include <ucontext.h>
#include <functional>

namespace TestHelpers {

  // The call being stepped. One at a time in the process, on one thread.
  struct SingleStep {
    static constexpr long long TRAP_FLAG = 0x100; // EFLAGS.TF

    static inline volatile long left = 0;
    static inline const std::function<void()>* interruption = nullptr;

    static void OnTrap(int /*signal*/, siginfo_t* /*info*/, void* context) {
      const long now = left - 1;
      left = now;
      if (now > 0) return;
      (*interruption)();
      // Let the rest of the call run at full speed.
      static_cast<ucontext_t*>(context)->uc_mcontext.gregs[REG_EFL] &= ~TRAP_FLAG;
    }
  };

  // Run `call`, and `interruption` once inside it, after `steps` instructions.
  // The interruption runs in a signal handler on the calling thread, so it must
  // not lock or allocate anything the call does. False when the call was over
  // before that, so a loop over `steps` from 1 up to the first false covers
  // every point of it.
  template <typename Call>
  bool InterruptAfter(long steps, Call&& call, const std::function<void()>& interruption) {
    struct sigaction action = {};
    struct sigaction previous = {};
    action.sa_sigaction = &SingleStep::OnTrap;
    action.sa_flags = SA_SIGINFO;
    sigemptyset(&action.sa_mask);
    SingleStep::left = steps;
    SingleStep::interruption = &interruption;
    sigaction(SIGTRAP, &action, &previous);

    // Below the red zone, which the pushes would overwrite.
    __asm__ __volatile__("lea -128(%%rsp), %%rsp\n\t"
                         "pushfq\n\t"
                         "orq $0x100, (%%rsp)\n\t"
                         "popfq\n\t"
                         "lea 128(%%rsp), %%rsp"
                         :
                         :
                         : "cc", "memory");
    call();
    const bool interrupted = SingleStep::left <= 0;
    __asm__ __volatile__("lea -128(%%rsp), %%rsp\n\t"
                         "pushfq\n\t"
                         "andq $~0x100, (%%rsp)\n\t"
                         "popfq\n\t"
                         "lea 128(%%rsp), %%rsp"
                         :
                         :
                         : "cc", "memory");

    sigaction(SIGTRAP, &previous, nullptr);
    return interrupted;
  }

} // namespace TestHelpers

#endif // YSE_TESTS_SINGLE_STEP

#endif // YSE_TESTS_SUPPORT_SINGLE_STEP_HPP
