/*
  ==============================================================================

    analogFilter.hpp
    Filters that behave like analog circuits: two ladders, a Sallen-Key filter and
    a state variable filter, with drive (issue #1590).

    No code was taken over. The circuits are described in Vadim Zavalishin, "The Art
    of VA Filter Design", revision 2.1.2; see analogFilter.cpp for the chapters and
    for what is our own.

  ==============================================================================
*/

#ifndef YSE_DSP_FILTERS_ANALOGFILTER_HPP
#define YSE_DSP_FILTERS_ANALOGFILTER_HPP

#include <array>

#include "../../headers/constants.hpp"
#include "../../headers/defines.hpp"
#include "../../headers/types.hpp"
#include "../buffer.hpp"
#include "../oversampling/oversampler.hpp"

namespace YSE {
  namespace DSP {

    /**
     *  @brief A resonant filter that behaves like an analog circuit: it saturates when it
     *         is driven, and its resonance can sing by itself.
     *
     *  @code
     *  DSP::analogFilter filter(DSP::analogFilter::DIODE_LADDER);  // setup: allocates
     *  filter.cutoff(800.f).resonance(0.7f).drive(12.f);
     *  DSP::buffer& output = filter(input);                        // each block
     *  @endcode
     *
     *  **Models and modes.** Each model saturates in another place, and that is what
     *  makes them sound different from each other:
     *
     *  - ``TRANSISTOR_LADDER``: four stages in a row that each saturate, with feedback
     *    around them. ``LOWPASS_24``, ``LOWPASS_12``, ``BANDPASS`` (12 dB per octave on
     *    both sides) and ``HIGHPASS`` (24 dB).
     *  - ``DIODE_LADDER``: stages that load each other. The slope bends down slowly and
     *    the resonance is softer. ``LOWPASS_24``.
     *  - ``SALLEN_KEY``: only the feedback saturates, so the sound itself stays clear
     *    while a loud input pushes the resonance aside. ``LOWPASS_12`` and ``HIGHPASS``
     *    (12 dB).
     *  - ``STATE_VARIABLE``: two integrators that saturate. ``LOWPASS_12``,
     *    ``BANDPASS`` (6 dB), ``HIGHPASS`` (12 dB) and ``NOTCH``.
     *
     *  **Cutoff.** In Hz, from 20 to 20000. It is the frequency of the resonance, also for
     *  the diode ladder, which is 24 dB down there without resonance and a transistor
     *  ladder 12 dB.
     *
     *  **Resonance.** From 0 to 1. Just below 1 the filter begins to sing at the cutoff,
     *  as soon as something has set it off. It is within 13 cents of the cutoff from 50 Hz
     *  to 8 kHz.
     *
     *  **Response.** A small signal gets the response of the circuit, within 1 dB up to
     *  10 kHz and for a cutoff up to 8 kHz. With a higher cutoff a high-pass or band-pass
     *  is lower than that: at 14 kHz by 3 dB for the 24 dB high-pass and by 1.5 dB for the
     *  others. Oversampling by 4 brings that down to a quarter.
     *
     *  **Drive.** In dB, from -24 to 48: how hard the input is pushed into an amplifier
     *  before the filter, as the mixer in front of an analog filter does. What comes
     *  out of that amplifier stays within 1.5, whatever goes in, so more drive is more
     *  distortion and not much more level. At 0 dB a signal with peaks of 0.3 is almost
     *  clean, and one with peaks of 1 is a little warmer.
     *
     *  **Level.** A ladder with a low-pass loses level below the cutoff as the resonance
     *  goes up: 14 dB at the top for the transistor ladder and 25 dB for the diode
     *  ladder. That is how these circuits are. ``makeup(true)`` raises the output by as
     *  much.
     *
     *  **Changes.** A cutoff, resonance or drive that is set as a number moves there in
     *  a straight line over 128 samples. Each of them can also be a signal, which is
     *  read for each sample. The first block after the constructor or ``clear()`` starts
     *  at the values as they are set.
     *
     *  **Oversampling.** The inside runs at 1, 2 or 4 times the sample rate, see
     *  ``oversampling()``.
     *
     *  **Latency.** ``latency()`` samples: 27 at the default factor.
     *
     *  Only the constructors allocate. A block has at most ``STANDARD_BUFFERSIZE``
     *  samples, and how a signal is cut into blocks makes no difference as long as the
     *  settings stay the same. Each channel needs a filter of its own. Use it from one
     *  thread at a time.
     */
    class API analogFilter {
    public:
      /** @brief The circuit; see the class description. */
      enum MODEL {
        TRANSISTOR_LADDER = 0,
        DIODE_LADDER = 1,
        SALLEN_KEY = 2,
        STATE_VARIABLE = 3,
      };

      /** @brief What it lets through; see the class description for what each model has. */
      enum MODE {
        LOWPASS_24 = 0,
        LOWPASS_12 = 1,
        BANDPASS = 2,
        HIGHPASS = 3,
        NOTCH = 4,
      };

      static constexpr Flt LOWEST_CUTOFF = 20.f; ///< In Hz.
      static constexpr Flt HIGHEST_CUTOFF = 20000.f; ///< In Hz.
      static constexpr Flt LOWEST_DRIVE = -24.f; ///< In dB.
      static constexpr Flt HIGHEST_DRIVE = 48.f; ///< In dB.

      /** @brief The oversampling until it is set. */
      static constexpr UInt DEFAULT_OVERSAMPLING = 2;

      /** @brief A filter at 1000 Hz, without resonance or drive. Allocates. */
      explicit analogFilter(MODEL model = TRANSISTOR_LADDER);

      /** @brief One with the same settings, but without the signal so far: for a voice that
       *         is cloned. Allocates. */
      analogFilter(const analogFilter& other);
      analogFilter& operator=(const analogFilter&) = delete;

      /** @brief Whether @p model has @p mode. */
      static bool Has(MODEL model, MODE mode);

      /** @brief Another circuit. If it does not have the current mode, it becomes a low-pass.
       *
       *  This clears the state, so there can be a click. The same one again does nothing. */
      analogFilter& model(MODEL which);

      /** @brief What it lets through. A mode that the model does not have is ignored.
       *
       *  This clears the state, so there can be a click. The same one again does nothing. */
      analogFilter& mode(MODE which);

      /** @brief The cutoff in Hz, held to 20 to 20000 and to 0.46 times the inner rate. A
       *         number that is not finite is ignored, here and below. */
      analogFilter& cutoff(Flt hz);

      /** @brief The resonance, held to 0 to 1. */
      analogFilter& resonance(Flt amount);

      /** @brief The drive in dB, held to -24 to 48. */
      analogFilter& drive(Flt decibels);

      /** @brief Whether to make up for the level that the low-pass modes of the ladders lose
       *         to the resonance. Off by default. It has no effect elsewhere. */
      analogFilter& makeup(bool on);

      /** @brief How many times faster the inside runs: 1, 2 or 4. Another number is brought
       *         down to the nearest of these, and 0 becomes 1.
       *
       *  The default is 2, chosen from measurements. For a sine of 5 kHz at 24 dB of drive
       *  with the filter open, the strongest tone that is not in tune is then at -42 dB or
       *  less, 17 dB or more below that with 1. The transistor ladder costs a little less
       *  than a whole ``SYNTH::vaVoice``, the diode ladder a third more than one. With 4
       *  that tone is 8 dB or more lower still, at twice the cost. With 1 the response bends
       *  from about 5 kHz.
       *
       *  With a low-pass far below such a sine it depends on where those tones land, as the
       *  filter then takes away more of the sine than of them. For the transistor ladder at
       *  2 kHz, 2 is 21 dB better than 1 at a sample rate of 44.1 kHz and 5 dB worse at
       *  48 kHz. There 4 is 20 dB or more better than 1 at both.
       *
       *  A new factor clears the state and changes the latency. The same one again does
       *  nothing. */
      analogFilter& oversampling(UInt times);

      /** @brief Forget the signal so far. The next block starts at the values as set. */
      analogFilter& clear();

      MODEL model() const {
        return circuit;
      }
      MODE mode() const {
        return response;
      }
      /** @brief The cutoff as last set. A signal does not change it, here and below. */
      Flt cutoff() const {
        return hertz.target;
      }
      Flt resonance() const {
        return amount.target;
      }
      Flt drive() const {
        return decibels;
      }
      bool makeup() const {
        return lift.target > 0.f;
      }
      UInt oversampling() const {
        return over.factor();
      }

      /** @brief The delay in samples, on top of what the filter itself does to the phase. */
      UInt latency() const {
        return over.latency();
      }

      /** @brief One block.
       *
       *  @param in               Not changed. A sample that is NaN counts as 0, and one that
       *                          is infinite as very loud.
       *  @param cutoffSignal     The cutoff in Hz for each sample, or null for the number.
       *  @param resonanceSignal  The resonance, likewise.
       *  @param driveSignal      The drive in dB, likewise.
       *  @return  As many samples as the shortest of these. It belongs to this object, and is
       *           valid until the next call. */
      buffer& operator()(buffer& in, buffer* cutoffSignal = nullptr,
                         buffer* resonanceSignal = nullptr, buffer* driveSignal = nullptr);

    private:
      // A setting: a number that it moves to, or a signal.
      struct control {
        explicit control(Flt start) : target(start), now(start) {}
        void Set(Flt value);
        void StartFrom(Flt value); // also after a signal, with its last value
        void Settle();
        void Fill(Flt* out, UInt length);

        Flt target;
        Flt now; // the value of the last sample
        Flt step = 0.f;
        UInt left = 0; // samples to go
      };

      // The states of the circuits. s is what an integrator holds. The rest is about the
      // parts that saturate: see analogFilter.cpp.
      struct transistor {
        void Start(Flt g);
        void Step(Flt x, Flt g, Flt k);
        std::array<Flt, 4> s{};
        std::array<Flt, 4> y{};
        std::array<Flt, 4> gain{};
        Flt u = 0.f;
      };
      struct diode {
        void Start(Flt g);
        void Step(Flt x, Flt g, Flt k);
        std::array<Flt, 4> s{};
        std::array<Flt, 4> across{};
        std::array<Flt, 4> gain{};
        Flt y = 0.f;
      };
      struct sallenKey {
        void Step(Flt x, Flt g, Flt k);
        std::array<Flt, 2> s{};
        Flt share = 1.f;
        Flt y = 0.f;
        bool isHigh = false;
      };
      struct stateVariable {
        void Start(Flt g);
        void Step(Flt x, Flt g, Flt k);
        std::array<Flt, 2> s{};
        Flt low = 0.f;
        Flt band = 0.f;
        Flt high = 0.f;
        Flt gBand = 0.f;
        Flt gHigh = 0.f;
        Flt share = 1.f;
      };

      void Amplify(Flt* x, UInt length);
      void Filter(const Flt* g, const Flt* k, Flt* x, UInt length);

      MODEL circuit = TRANSISTOR_LADDER;
      MODE response = LOWPASS_24;
      Flt decibels = 0.f;
      control hertz;
      control amount;
      control gain; // the drive, as a factor
      control lift; // 1 with makeup
      bool fresh = true; // no block since clear()

      oversampler over;
      buffer driven; // the input at the sample rate, with the drive

      // The amplifier: the last input, and what came of it.
      Flt fed = 0.f;
      Flt bent = 0.f;
      Flt root = 1.f;

      transistor ladder;
      diode loaded;
      sallenKey pair;
      stateVariable loop;
    };

  } // namespace DSP
} // namespace YSE

#endif // YSE_DSP_FILTERS_ANALOGFILTER_HPP
