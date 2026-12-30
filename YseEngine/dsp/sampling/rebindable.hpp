/*
  ==============================================================================

    rebindable.hpp
    A claim on a sample buffer that a control thread can replace while another
    thread reads through it (issues #1303, #1606, #1601). Internal.

  ==============================================================================
*/

#ifndef YSE_DSP_SAMPLING_REBINDABLE_HPP
#define YSE_DSP_SAMPLING_REBINDABLE_HPP

#include <atomic>
#include <memory>
#include <utility>

#include "sampleBuffer.hpp"

namespace YSE {
  namespace DSP {
    namespace detail {

      /**
       *  @brief A ``sampleBufferReader`` or ``sampleBufferWriter`` that can be bound to
       *         another buffer while the audio thread uses it.
       *
       *  A reader is bound on a control thread (``bind`` allocates and locks) and pinned on
       *  the audio thread. So a rebind makes a new one, and three pointers hand it over:
       *
       *  - ``bind``, control thread: builds a new R bound to the buffer (on a throw nothing
       *    changed), publishes it in ``pending`` with one exchange, then frees what the
       *    processing side let go (``retired``). An R left pending by an earlier bind that
       *    was never taken comes back from that exchange and is freed here.
       *  - ``take``, the processing thread, before each pin: when an R is pending and
       *    ``retired`` is empty, it moves the one in use to ``retired`` and then swaps the
       *    new one in: one store and one exchange, no allocation, no lock. The R it lets go
       *    is not pinned and not touched again.
       *
       *  First ``retired``, then ``pending``: with a ``bind`` and a ``take`` at the same
       *  time, either ``take`` gets the new R, or ``bind`` empties ``retired`` and the next
       *  ``take`` gets it. In any other order ``retired`` can stay full, and the last
       *  binding then waits for the next ``bind`` (#1606). Each side writes the one and then
       *  reads the other, which takes seq_cst.
       *
       *  One control thread at a time. The destructor frees all three, so it must not
       *  overlap any call. The buffer before the last one stays alive until the next
       *  ``bind``, or the end.
       *
       *  @tparam R      A reader or a writer, or a type derived from one that carries
       *                 settings which must change together with the binding.
       *  @tparam Atomic For the test, which runs one side between two steps of the other.
       */
      template <class R, template <class> class Atomic = std::atomic> class rebindable {
      public:
        rebindable() = default;
        ~rebindable() {
          delete current; // NOLINT(cppcoreguidelines-owning-memory)
          delete pending.exchange(nullptr, std::memory_order_acq_rel);
          delete retired.exchange(nullptr, std::memory_order_acq_rel);
        }
        rebindable(const rebindable&) = delete;
        rebindable& operator=(const rebindable&) = delete;
        rebindable(rebindable&&) = delete;
        rebindable& operator=(rebindable&&) = delete;

        // Control thread: bind a new R to `buffer` (null unbinds), `setup` filling in its
        // settings first. Throws on allocation failure, with nothing changed.
        template <typename F> void bind(std::shared_ptr<sampleBuffer> buffer, F&& setup) {
          auto next = std::make_unique<R>();
          setup(*next);
          if (buffer != nullptr) next->bind(std::move(buffer));
          delete pending.exchange(next.release(), std::memory_order_seq_cst);
          release();
        }
        void bind(std::shared_ptr<sampleBuffer> buffer) {
          bind(std::move(buffer), [](R&) {});
        }

        // Control thread: free the R the processing side let go, if any.
        void release() noexcept {
          delete retired.exchange(nullptr, std::memory_order_seq_cst);
        }

        // Processing thread: swap in a pending binding, then return the one in use (an
        // unbound one before the first bind). `swapped` reports a swap.
        R& take(bool* swapped = nullptr) noexcept {
          if (swapped != nullptr) *swapped = false;
          if (pending.load(std::memory_order_relaxed) != nullptr &&
              retired.load(std::memory_order_acquire) == nullptr) {
            // From here on bind() may free the old R.
            retired.store(current, std::memory_order_seq_cst);
            // Never null: only take() empties `pending`.
            current = pending.exchange(nullptr, std::memory_order_seq_cst);
            if (swapped != nullptr) *swapped = true;
          }
          return current != nullptr ? *current : idle;
        }

      private:
        R* current = nullptr; // the processing thread's
        R idle; // never bound: pins an empty view
        Atomic<R*> pending{nullptr};
        Atomic<R*> retired{nullptr};
      };

    } // namespace detail
  } // namespace DSP
} // namespace YSE

#endif // YSE_DSP_SAMPLING_REBINDABLE_HPP
