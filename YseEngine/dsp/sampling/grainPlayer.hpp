/*
  ==============================================================================

    grainPlayer.hpp
    A sample buffer played as a cloud of grains (issue #1601).

  ==============================================================================
*/

#ifndef YSE_DSP_SAMPLING_GRAINPLAYER_HPP
#define YSE_DSP_SAMPLING_GRAINPLAYER_HPP

#include <array>
#include <cstdint>
#include <vector>

#include "../../headers/constants.hpp"
#include "../../headers/defines.hpp"
#include "../../headers/types.hpp"
#include "../buffer.hpp"

namespace YSE {
  namespace DSP {

    class sampleView;

    /**
     *  @brief Plays a ``sampleBuffer`` as a cloud of short grains: hold one moment of a
     *         recording, crawl through it at its own pitch, or scatter it.
     *
     *  The patcher's ``~grains`` and ``SYNTH::granularVoice`` play it.
     *  ``MODULES::granulator`` is something else: an effect on what comes in.
     *
     *  @code
     *  // control thread
     *  DSP::sampleBufferReader reader(DSP::sampleBufferRegistry::acquire("voice"));
     *  DSP::grainPlayer cloud;
     *  cloud.position(0.4f).speed(0.1f).size(120.f).density(40.f).spread(0.8f);
     *
     *  // audio thread, once per block
     *  DSP::sampleView view = reader.pin();
     *  cloud(view);
     *  DSP::buffer& left = cloud.out(0);
     *  DSP::buffer& right = cloud.out(1);
     *  @endcode
     *
     *  **The place in the buffer.** A grain begins at ``position()``, plus or minus the
     *  ``spray()``. ``speed()`` moves the position along; at an end of the buffer it goes on
     *  from the other end. A grain always fits: near the end of the buffer it begins
     *  earlier, and one that is longer than the buffer is made as short as that.
     *
     *  **When grains start.** ``density()`` times per second, between two samples if need
     *  be, whatever the block size. ``jitter()`` moves each one within its share of the
     *  time, so their number stays the same. At most ``MOST_GRAINS`` sound at once. When
     *  they all do, a new one is left out.
     *
     *  **Pitch.** With a jitter of 1, the default, the cloud has the pitch of the recording
     *  times ``pitch()``. Without jitter, a cloud that stands still repeats itself
     *  ``density()`` times per second, and that is then the pitch one hears.
     *
     *  **Changes.** Each grain keeps the values it started with. So a new value is heard in
     *  the next grain, and does not click.
     *
     *  **Level.** The output is divided by the root of the expected overlap (``size()``
     *  times ``density()``), so a denser cloud is about as loud. Grains that run in step
     *  add up to more: at normal speed and pitch without jitter or spray, 8 of them are 7
     *  dB louder than the recording.
     *
     *  **Channels.** The first output plays the first channel of the buffer and the second
     *  output the second one. A mono buffer goes to both. One output plays the mean of the
     *  first two channels. Other channels are not heard.
     *
     *  **Aliasing.** Samples are read with the four-point kernel of the other players
     *  (``sampleView::cubic``), without a filter. A grain that plays above its own pitch
     *  folds back what then comes above half the sample rate. More than an octave up, that
     *  can be heard in a bright recording.
     *
     *  **The buffer.** It may be edited, loaded again or replaced by another one at any
     *  time. Grains that sound go on in the new samples, if they fit, with a fade of
     *  ``BRIDGE`` samples over the jump. No buffer or an empty one is silence, and the
     *  position waits.
     *
     *  A value outside its range is brought into it, and one that is not a finite number is
     *  ignored. ``YSE::RandomSeed()`` before it is built repeats the random values.
     *
     *  Nothing here allocates or locks but the constructor. Not thread-safe: use it on one
     *  thread.
     */
    class API grainPlayer {
    public:
      /** @brief The most grains that sound at once. */
      static constexpr UInt MOST_GRAINS = 64;
      /** @brief In how many samples a jump to other samples is smoothed. */
      static constexpr UInt BRIDGE = 256;

      static constexpr Flt FASTEST = 16.f; ///< The highest ``speed()``, both ways.
      static constexpr Flt SHORTEST = 5.f; ///< The lowest ``size()``, in ms.
      static constexpr Flt LONGEST = 1000.f; ///< The highest ``size()``, in ms.
      static constexpr Flt DENSEST = 1000.f; ///< The highest ``density()``.
      static constexpr Flt WIDEST = 10000.f; ///< The highest ``spray()``, in ms.
      static constexpr Flt HIGHEST = 120.f; ///< The highest ``pitch()``, both ways.
      static constexpr Flt MOST_DETUNE = 24.f; ///< The highest ``randomPitch()``.

      /** @brief A cloud with 1 or 2 outputs, at the start of the buffer. Allocates. */
      explicit grainPlayer(UInt outputs = 2);

      /** @brief Go to a place in the buffer, from 0 (the start) to 1 (the end). */
      grainPlayer& position(Flt value);
      /** @brief Where the next grain begins, without the spray. ``speed()`` moves it. */
      Flt position() const {
        return static_cast<Flt>(head);
      }

      /** @brief How fast the position moves: 0 stands still, 1 is the normal speed of the
       *         recording, and below 0 it goes back. */
      grainPlayer& speed(Flt value);
      Flt speed() const {
        return travel;
      }

      /** @brief The length of a grain, in ms. */
      grainPlayer& size(Flt ms);
      Flt size() const {
        return length;
      }

      /** @brief How many grains start in a second. 0 starts none. */
      grainPlayer& density(Flt perSecond);
      Flt density() const {
        return rate;
      }

      /** @brief How far from the position a grain may begin, before or after it, in ms of
       *         the recording. */
      grainPlayer& spray(Flt ms);
      Flt spray() const {
        return scatter;
      }

      /** @brief Semitones above the pitch of the recording. */
      grainPlayer& pitch(Flt semitones);
      Flt pitch() const {
        return transposition;
      }

      /** @brief How far a grain may be off that pitch, up or down, in semitones. */
      grainPlayer& randomPitch(Flt semitones);
      Flt randomPitch() const {
        return detune;
      }

      /** @brief The share of the grains that plays backward, from 0 to 1. */
      grainPlayer& reverse(Flt share);
      Flt reverse() const {
        return backward;
      }

      /** @brief How random the moments are at which grains start: 0 is a steady stream, 1
       *         is random. */
      grainPlayer& jitter(Flt amount);
      Flt jitter() const {
        return randomness;
      }

      /** @brief The shape of a grain, from almost square (0, a twentieth of its length for
       *         each edge) to a bell (1). */
      grainPlayer& window(Flt shape);
      Flt window() const {
        return roundness;
      }

      /** @brief How far a grain may be to one side: 0 is in the middle, 1 up to one output
       *         alone. Does nothing with one output. */
      grainPlayer& spread(Flt amount);
      Flt spread() const {
        return width;
      }

      /** @brief Start the random values again from @p value. */
      grainPlayer& seed(std::uint32_t value) {
        random = value;
        return *this;
      }

      /** @brief Drop all grains at once. The next one starts with the next block. The
       *         position stays. */
      grainPlayer& clear();

      /** @brief One block of @p samples samples, up to ``STANDARD_BUFFERSIZE``. Returns
       *         the first output. */
      buffer& operator()(const sampleView& view, UInt samples = STANDARD_BUFFERSIZE);

      /** @brief Output @p channel of the last block; the last one past their number. */
      buffer& out(UInt channel = 0) {
        return outputs[channel < outputs.size() ? channel : outputs.size() - 1];
      }
      /** @brief 1 or 2. */
      UInt channels() const {
        return static_cast<UInt>(outputs.size());
      }

      /** @brief How many grains sound now. */
      UInt grains() const {
        return sounding;
      }
      /** @brief How many grains have started, without those that were left out. */
      std::uint64_t started() const {
        return births;
      }

    private:
      struct grain {
        Dbl frame = 0.0; // where in the buffer it reads next
        Dbl step = 0.0; // frames per sample; below 0 for a reversed one
        Flt at = 0.f; // samples since it began
        Flt length = 0.f; // in samples
        Flt edge = 0.f; // 1 over the length of a fade
        std::array<Flt, 2> gain{};
      };

      // From -1 to 1.
      Dbl Random();
      // Starts the grain that begins `offset` samples into the block, with the position at
      // `where`.
      void Start(const sampleView& view, Dbl offset, Dbl where);
      // Adds the grain to the outputs, from sample `from` on. False when it is over.
      bool Play(grain& g, const sampleView& view, UInt from, UInt samples);
      // After other samples took the place of those that the grains began in.
      void Refit(const sampleView& view);

      std::vector<buffer> outputs;
      std::array<grain, MOST_GRAINS> pool; // the first `sounding` ones
      UInt sounding = 0;
      std::uint64_t births = 0;
      std::uint32_t random;

      Dbl head = 0.0;
      Dbl until = 0.0; // to the next grain, as a part of the time between two
      Dbl late = 0.0; // what the jitter added to the last one, in the same unit

      Flt travel = 0.f;
      Flt length = 100.f;
      Flt rate = 30.f;
      Flt scatter = 0.f;
      Flt transposition = 0.f;
      Flt detune = 0.f;
      Flt backward = 0.f;
      Flt randomness = 1.f;
      Flt roundness = 1.f;
      Flt width = 0.f;

      // The samples of the last block, only to compare.
      const Flt* source = nullptr;
      std::uint64_t version = 0;
      std::array<Flt, 2> last{}; // what each output ended with
      std::array<Flt, 2> jump{};
      UInt bridging = 0; // samples to go
    };

  } // namespace DSP
} // namespace YSE

#endif // YSE_DSP_SAMPLING_GRAINPLAYER_HPP
