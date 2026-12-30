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
  its audio thread is processing, so a processor holds a `binding<R>`:
  DSP::detail::rebindable (dsp/sampling/rebindable.hpp), which explains the
  hand-over, bound to the buffer of a handle. bind() runs on a control thread,
  take() at the start of every call that pins, on the processing thread.
  yse_dsp_processor_destroy() must not overlap any call on the handle, as for
  every processor. TSan sees the hand-over through the exchanges.
*/

#pragma once

#include "yse_c/yse_dsp_sample_buffer.h"
#include "yse_dsp_processor_internal.hpp"

#include "../dsp/sampling/rebindable.hpp"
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
    template <class R, template <class> class Atomic = std::atomic>
    class binding : public YSE::DSP::detail::rebindable<R, Atomic> {
      using base = YSE::DSP::detail::rebindable<R, Atomic>;

    public:
      // Control thread: NULL unbinds. As rebindable::bind.
      template <typename F> void bind(YseDspSampleBuffer* buffer, F&& setup) {
        base::bind(buffer != nullptr ? buffer->buffer : nullptr, std::forward<F>(setup));
      }
      void bind(YseDspSampleBuffer* buffer) {
        base::bind(buffer != nullptr ? buffer->buffer : nullptr);
      }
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
