/*
  ==============================================================================

    residentSample.hpp
    One sample of an SFZ instrument in memory (issues #174, #1570, #1477).

    A loaded sample stays in the format of its file, 16 or 24 bits or 32-bit
    float, so an instrument takes no more memory than its audio needs. A voice
    reads it as float, a run of frames at a time.

    Of a sample that is streamed from the disk only parts are in memory: its
    heads. A voice that plays past them reads on through a stream.

    Design: docs/design/sampler_streaming.md ("What stays in RAM", "Samples keep
    their file format").

  ==============================================================================
*/

#ifndef YSE_SYNTH_RESIDENTSAMPLE_HPP
#define YSE_SYNTH_RESIDENTSAMPLE_HPP

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "../dsp/fileBuffer.hpp"
#include "../dsp/sfzModel.hpp"
#include "../headers/types.hpp"

namespace YSE {
  namespace SYNTH {

    class streamedFile;

    /** @brief How ``residentSample::data`` holds a value. */
    enum sampleFormat {
      SAMPLE_FLOAT, ///< 32-bit float, also for what is neither of the others.
      SAMPLE_INT16, ///< 16-bit integers.
      SAMPLE_INT24, ///< 24-bit integers, three bytes each, the lowest first.
    };

    /** @brief A run of frames of a sample that is in memory. */
    struct sampleHead {
      long first = 0; ///< Its first frame, counted in the file.
      long count = 0; ///< Its length in frames.
      long at = 0; ///< Where that first frame is in ``residentSample::data``, in frames.
    };

    /**
     *  @brief One de-duplicated sample: whole, or its heads.
     *
     *  Built once on the setup / slow-pool thread by ``samplerInstrument::load``
     *  and immutable thereafter, so any number of voices read it concurrently on
     *  the audio thread without synchronisation (spec §10). Parallel to
     *  ``sfzInstrument::samples`` (index == sampleIndex).
     *
     *  The audio is in ``data`` for a sample that was loaded. A sample built in
     *  code can put it in ``channels`` instead.
     *
     *  With ``heads``, ``data`` holds only those frames, and ``file`` is where a
     *  voice reads the others while it plays (issue #1477).
     */
    struct API residentSample {
      std::vector<std::uint8_t> data; ///< Interleaved frames, in ``format``.
      sampleFormat format = SAMPLE_FLOAT; ///< Of ``data``.
      int dataChannels = 0; ///< Channels in ``data``: the first two of the file at most.
      std::vector<DSP::fileBuffer> channels; ///< Used without ``data``: a buffer per channel.
      std::vector<sampleHead> heads; ///< What ``data`` holds, in file order; empty = everything.
      std::shared_ptr<const streamedFile> file; ///< For the frames outside ``heads``.
      long frames = 0; ///< Frame count (per channel) of the whole sample.
      Flt sampleRateAdjustment = 1.0f; ///< fileRate / deviceRate (spec §6).
      /** Native rate of the source file in Hz; 0 = unknown. When set, the
       *  playback-speed adjustment is re-derived from the *live* SAMPLERATE at
       *  every note-on, so an instrument that survives a ``system::close()`` /
       *  ``init()`` cycle at another device rate keeps its pitch (issue #637).
       *  When 0 (e.g. a hand-built instrument), the fixed
       *  ``sampleRateAdjustment`` above is used unchanged. */
      Flt fileRate = 0.0f;
      /** The loop that the file marks, in frames, the end included; SFZ_UNSET =
       *  none. For what a region's loop opcodes leave open (issue #1522). */
      long loopStart = DSP::SFZ_UNSET, loopEnd = DSP::SFZ_UNSET;
      bool silence = false; ///< sample=*silence — produces silence, no PCM.
      bool loaded = false; ///< PCM decoded (or silence), ready to render.

      /** @brief Read a sound file into ``data``, with its rate and loop: all of
       *         it, or only @p parts, which are apart and in file order (their
       *         ``at`` is ignored). Setup / slow-pool thread only. Returns whether
       *         it could be read to its end; if not, the sample is left as it
       *         was. Does not set ``file``. */
      bool load(const std::string& path, std::vector<sampleHead> parts = {});

      /** @brief How many channels ``read`` gives, 0 to 2. */
      int channelCount() const;

      /** @brief The memory that the audio takes, in bytes. */
      std::size_t bytes() const;

      /** @brief The memory that the audio would take with all of it loaded, in
       *         bytes. */
      std::size_t size() const;

      /** @brief How many frames from @p frame on are in memory, itself included;
       *         0 if it is not. */
      long resident(long frame) const;

      /** @brief Copy @p count frames from frame @p first on as float, the second
       *         channel to @p right if there is one. All of them have to be
       *         ``resident``. Allocates nothing. */
      void read(long first, int count, Flt* left, Flt* right) const;
    };

  } // namespace SYNTH
} // namespace YSE

#endif // YSE_SYNTH_RESIDENTSAMPLE_HPP
