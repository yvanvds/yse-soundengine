/*
  yse_dsp_sample_buffer_internal.hpp — what the C bridge's sample buffer
  handles are, and how a processor binds one (issue #1303). Shared by
  yse_dsp_sample_buffer.cpp, yse_dsp_sampling.cpp and the two earlier category
  files with a buffer call: yse_dsp_oscillators.cpp (cycle's table) and
  yse_dsp_analysis.cpp (plotData's buffer frame).

  Ownership. YseDspSampleBuffer and YseDspSampleSet hold one std::shared_ptr
  each: a handle is a share of the engine's reference-counted buffer, never the
  buffer itself. The engine already makes the buffer safe across threads
  (atomic publish of new storage, hazard claims per reader, retired storage
  freed on a control thread by collect), so the bridge adds nothing to the
  buffer. What it adds is how a C processor holds a claim.

  Binding. An engine reader (sampleBufferReader / sampleBufferWriter) is one
  claim: bound on a control thread (bind() allocates a hazard slot and locks),
  pinned once per block on the audio thread. A C host may want to rebind while
  its audio thread is processing, so `binding<R>` is the patcher's
  bufferBinding (#1256) without the scheduler: a mailbox of three pointers.

  * bind() — control thread. Builds a new R bound to the buffer (allocates;
    on a throw nothing changed), publishes it in `pending` with one exchange,
    then frees what the processing side let go (`retired`). An R left pending
    by an earlier bind that was never taken comes back from that exchange and
    is freed here, on the control side.
  * take() — the processing thread, at the start of every call that pins.
    When an R is pending and `retired` is empty, it moves the one in use to
    `retired` and then swaps the new one in: one store and one exchange, no
    allocation, no lock. The R it lets go is not pinned (views never outlive a
    call) and not touched again, and it is freed by a bind() or by the
    destructor, on the control side.
    A swap waits while `retired` is still full. bind() empties `retired`
    after it publishes, and take() fills it before its exchange. So of a
    bind() and a take() at the same time, either take() gets the new R, or
    bind() empties `retired` and the next take() gets it. In any other order
    `retired` can stay full, and the last binding then waits for the next
    bind() (#1606). Each side writes the one and then reads the other, which
    takes seq_cst.
  * The destructor frees all three: yse_dsp_processor_destroy() must not
    overlap any call on the handle, as for every processor.

  So no R is ever freed on the processing thread, and none is freed while a
  view of it exists. TSan sees the hand-over through the exchanges.
*/

#pragma once

#include "yse_c/yse_dsp_sample_buffer.h"
#include "yse_dsp_processor_internal.hpp"

#include "../dsp/sampling/sampleBuffer.hpp"
#include "../dsp/sampling/sampleBufferSet.hpp"

#include <atomic>
#include <memory>
#include <utility>

// The C handle types themselves, defined here so every bridge file sees one
// definition. A handle is one share; destroy deletes the handle, which drops
// the share.
struct YseDspSampleBuffer {
  std::shared_ptr<YSE::DSP::sampleBuffer> buffer;
};
struct YseDspSampleSet {
  std::shared_ptr<YSE::DSP::sampleBufferSet> set;
};

namespace yse_c {
  namespace sampling {

    // A new handle holding `buffer`, or NULL for a NULL buffer. Throws
    // bad_alloc: call it inside guard().
    inline YseDspSampleBuffer* wrap(std::shared_ptr<YSE::DSP::sampleBuffer> buffer) {
      if (buffer == nullptr) return nullptr;
      return new YseDspSampleBuffer{std::move(buffer)}; // NOLINT(cppcoreguidelines-owning-memory)
    }

    // A processor's claim on a buffer, rebindable from a control thread while
    // another thread processes (see the file comment). R is
    // DSP::sampleBufferReader, DSP::sampleBufferWriter, or a type derived from
    // one that carries settings which must change together with the binding.
    // `Atomic` is there for the test, which runs one side between two steps of
    // the other.
    template <class R, template <class> class Atomic = std::atomic> class binding {
    public:
      binding() = default;
      ~binding() {
        delete current; // NOLINT(cppcoreguidelines-owning-memory)
        delete pending.exchange(nullptr, std::memory_order_acq_rel);
        delete retired.exchange(nullptr, std::memory_order_acq_rel);
      }
      binding(const binding&) = delete;
      binding& operator=(const binding&) = delete;
      binding(binding&&) = delete;
      binding& operator=(binding&&) = delete;

      // Control thread: bind a new R to `buffer` (NULL unbinds), `setup`
      // filling in its settings first. Throws on allocation failure, with
      // nothing changed.
      template <typename F> void bind(YseDspSampleBuffer* buffer, F&& setup) {
        auto next = std::make_unique<R>();
        setup(*next);
        if (buffer != nullptr) next->bind(buffer->buffer);
        delete pending.exchange(next.release(), std::memory_order_seq_cst);
        release();
      }
      void bind(YseDspSampleBuffer* buffer) {
        bind(buffer, [](R&) {});
      }

      // Control thread: free the R the processing side let go, if any.
      void release() noexcept {
        delete retired.exchange(nullptr, std::memory_order_seq_cst);
      }

      // Processing thread: swap in a pending binding, then return the one in
      // use (an unbound one before the first bind). `swapped` reports a swap.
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

    using reader_binding = binding<YSE::DSP::sampleBufferReader>;
    using writer_binding = binding<YSE::DSP::sampleBufferWriter>;

    // The standalone sample reader and writer processors
    // (yse_dsp_sample_reader_*, _writer_*). Here, not in their own file,
    // because plotData's buffer call (yse_dsp_analysis.cpp) and the sampling
    // classes' one-shot calls take a reader or writer handle, and the class
    // tag must be the same type everywhere.
    using sample_reader = processor::handle<reader_binding, 0>;
    using sample_writer = processor::handle<writer_binding, 0>;

    // The binding of `p` if it is an H (sample_reader / sample_writer),
    // taken for this call; NULL otherwise.
    template <typename H> auto* claim(YseDspProcessor* p) noexcept {
      H* h = processor::get<H>(p);
      return h != nullptr ? &h->object.take() : nullptr;
    }

    // Bind the buffer of a processor whose State has a `buffer` binding.
    template <typename H>
    YseStatus bind_state(const char* where, YseDspProcessor* p, YseDspSampleBuffer* buffer) {
      H* h = processor::get<H>(p);
      if (h == nullptr) return YSE_ERR_INVALID_HANDLE;
      return guard<YseStatus>(where, YSE_ERR_EXCEPTION, [&]() {
        h->state.buffer.bind(buffer);
        return YSE_OK;
      });
    }

  } // namespace sampling
} // namespace yse_c
