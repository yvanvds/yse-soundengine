/*
  ==============================================================================

    reedModel.hpp
    A clarinet: a tube with a reed, played by breath (issue #1596).

    No code was taken over. The tube is a digital waveguide with the reed as a
    junction that is not linear: J. Smith, "Physical Audio Signal Processing", the
    part about the single reed. The idea is older; from memory, it is that of
    M. McIntyre, R. Schumacher and J. Woodhouse, "On the oscillations of musical
    instruments", 1983. The curve of the reed, the bell and the numbers are our own,
    see reedModel.cpp.

  ==============================================================================
*/

#ifndef YSE_DSP_PHYSICAL_REEDMODEL_HPP
#define YSE_DSP_PHYSICAL_REEDMODEL_HPP

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "../../headers/constants.hpp"
#include "../../headers/defines.hpp"
#include "../../headers/types.hpp"
#include "../buffer.hpp"

namespace YSE {
  namespace DSP {

    /**
     *  @brief A clarinet that sounds for as long as it is blown.
     *
     *  Breath goes past the reed into a tube that is as wide at the end as at the
     *  beginning. The pressure in the tube bends the reed, which lets in more or less
     *  breath, and that keeps the air in the tube going back and forth. The bell sends
     *  the low part of the sound back into the tube and gives off the high part.
     *
     *  @code
     *  DSP::reedModel reed;
     *  reed.frequency(220.f).breath(0.7f);
     *  DSP::buffer& out = reed();       // each block
     *  reed.breath(0.f);                // it stops
     *  @endcode
     *
     *  **Breath.** With too little there is no tone, only some noise. With the default
     *  settings the tone begins at a breath of about 0.25, and more breath makes it
     *  louder and brighter. Breath can come from ``breath()``, or from a signal, such as
     *  an envelope or a breath controller. Either way it is followed in about 10 ms.
     *
     *  **Settings.** All of them can change while it sounds. They move smoothly, in
     *  about 20 ms, and at once while it is quiet. A value outside its range is brought
     *  into it, and one that is not a finite number is ignored.
     *
     *  **Register.** It plays the pitch that was asked for, however hard it is blown. A
     *  tone that starts in a higher register, as the noise in the breath can make it do, is
     *  brought back while it comes up.
     *
     *  **Level.** At full breath it peaks between about 0.4 and 1.
     *
     *  **Memory.** The constructor allocates the tube for a whole period of
     *  ``LOWEST_FREQUENCY`` at the highest sample rate it supports. Nothing allocates
     *  after that. At more than twice that rate the lowest note is higher.
     *
     *  Below a sample rate of 80 kHz the reed and the tube run at twice the rate. The reed
     *  makes partials up to far above what can be heard, and they would come back as false
     *  tones.
     *
     *  Each call processes at most ``STANDARD_BUFFERSIZE`` samples. Use it from one
     *  thread at a time.
     */
    class API reedModel {
    public:
      /** @brief The sample rate the default constructor sizes the tube for. */
      static constexpr UInt HIGHEST_SAMPLERATE = 192000;

      /** @brief The lowest and the highest frequency, in Hz. */
      static constexpr Flt LOWEST_FREQUENCY = 20.f;
      static constexpr Flt HIGHEST_FREQUENCY = 4000.f;

      /** @brief The deepest vibrato, in cents. */
      static constexpr Flt DEEPEST_VIBRATO = 100.f;

      /** @brief The fastest vibrato, in Hz. */
      static constexpr Flt FASTEST_VIBRATO = 12.f;

      /** @brief A quiet reed instrument of 220 Hz that is not blown.
       *
       *  Allocates.
       *
       *  @param highestSampleRate  The highest rate the memory is sized for. */
      explicit reedModel(UInt highestSampleRate = HIGHEST_SAMPLERATE);

      /** @brief The pitch, in Hz. A new one while it sounds is a slur: the tube gets
       *         longer or shorter, and the tone goes on. */
      reedModel& frequency(Flt hz);

      /** @brief How hard it is blown, from 0 (not) to 1. */
      reedModel& breath(Flt amount);

      /** @brief How stiff the reed is, from 0 to 1. A stiff one needs more breath, and
       *         has a rounder tone. */
      reedModel& stiffness(Flt amount);

      /** @brief How far the reed is open at rest, from 0 (the lips press it nearly shut)
       *         to 1. An open one needs more breath, and has a brighter tone. */
      reedModel& embouchure(Flt amount);

      /** @brief How much the breath rustles, from 0 to 1. */
      reedModel& noise(Flt amount);

      /** @brief How much of the high part goes out, from 0 (a dark tone) to 1 (a bright
       *         one). */
      reedModel& bell(Flt amount);

      /** @brief How far the vibrato moves the pitch to either side, in cents. */
      reedModel& vibratoDepth(Flt cents);

      /** @brief The speed of the vibrato, in Hz. */
      reedModel& vibratoRate(Flt hz);

      /** @brief Silence it at once. The settings stay, the breath too. */
      reedModel& clear();

      /** @brief The settings, as last given and held to their range. */
      Flt frequency() const {
        return hertz;
      }
      Flt breath() const {
        return blown;
      }
      Flt stiffness() const {
        return stiff;
      }
      Flt embouchure() const {
        return open;
      }
      Flt noise() const {
        return rustle;
      }
      Flt bell() const {
        return bright;
      }
      Flt vibratoDepth() const {
        return depth;
      }
      Flt vibratoRate() const {
        return speed;
      }

      /** @brief Whether nothing sounds any more: it was not blown in the last block, and
       *         what is left in the tube is more than 90 dB down. */
      bool quiet() const {
        return resting;
      }

      /** @brief One block of ``STANDARD_BUFFERSIZE`` samples, blown by ``breath()``. */
      buffer& operator()();

      /** @brief One block with the breath from a signal. */
      buffer& operator()(buffer& breathSignal);

      /** @brief One block with everything from signals. The frequency (Hz), the stiffness
       *         and the embouchure are read every 32 samples. Each is at least as long as
       *         @p breathSignal; they also set the getters. */
      buffer& operator()(buffer& breathSignal, buffer& frequencySignal, buffer& stiffnessSignal,
                         buffer& embouchureSignal);

    private:
      // The tube: a cylinder, with the reed at one end and the bell at the other. What
      // the reed sends in comes back upside down, later and duller, and the bell gives
      // off the rest. It is on its own so that a cone can take its place.
      struct cylinder {
        // They move in a straight line from one step to the next.
        enum {
          DELAY, // there and back, in samples
          LOSS, // what the wall leaves
          BELL_1, // a low-pass filter of the second order
          BELL_2,
          BELL_3,
          COEFFICIENTS
        };
        using coefficients = std::array<Flt, COEFFICIENTS>;

        std::vector<Flt> memory; // `size` samples, and the first three again
        std::size_t size = 0;
        std::size_t next = 0; // where the next sample goes
        coefficients now{};
        coefficients to{}; // at the end of the next step
        std::array<Flt, 2> low{}; // the state of the bell filter
        Flt half = 0.f; // half a period, in samples

        // The odd partials of the last period, which is what a clarinet has.
        struct tone {
          Flt cosine = 0.f; // of the first one
          Flt sine = 0.f;
          Flt level = 0.f; // of them all (RMS)
        };

        void clear();
        // Sound at `turn` radians per sample, with a bell that turns over at `bell`
        // radians per sample and a wall that takes `loss` nepers.
        void aim(Dbl turn, Dbl bell, Dbl loss);
        // The level is 0 for a note that is too high to need it.
        tone listen() const;
        // Gives the odd partials of `heard` to the first one, as loud.
        void mend(const tone& heard);
        class walk; // through a number of samples
      };

      static constexpr UInt STEP = 32;
      static constexpr UInt FASTER = 2; // the tube runs at most so many times as fast
      static constexpr UInt HALF_TAPS = 16; // of the filter that takes that back

      void set(Flt& setting, Flt value, Flt lowest, Flt highest);
      void followRate();
      // The settings move on by `count` samples, and the tube after them.
      void move(UInt count);
      // The pressure in the mouth and its noise, for `count` samples at the rate of the
      // tube. `signal` is null for a breath that stays as it is.
      void blow(const Flt* signal, UInt count);
      template <bool MOVES> Flt render(UInt count);
      // Brings a tone in a higher register back, `count` samples of the tube later.
      void keepRegister(UInt count);
      // From the rate of the tube to that of the output.
      void radiate(Flt* out, UInt count);
      buffer& run(buffer* breathSignal, buffer* frequencySignal, buffer* stiffnessSignal,
                  buffer* embouchureSignal, UInt length);

      Flt hertz = 220.f;
      Flt blown = 0.f;
      Flt stiff = 0.5f;
      Flt open = 0.5f;
      Flt rustle = 0.2f;
      Flt bright = 0.5f;
      Flt depth = 0.f;
      Flt speed = 5.f;

      UInt rate = 0; // the sample rate that the values below are for
      UInt times = 1; // how much faster the tube runs
      cylinder tube;

      // The settings where they are now.
      Dbl hertzNow = 0.0;
      Dbl stiffNow = 0.0;
      Dbl openNow = 0.0;
      Dbl rustleNow = 0.0;
      Dbl brightNow = 0.0;
      Dbl depthNow = 0.0;
      Dbl toneNow = 0.0; // follows the breath, slower
      Dbl vibrato = 0.0; // where it is, from 0 to 1
      std::array<Dbl, 6> last{}; // what the coefficients are for
      bool moves = false; // they go somewhere in this step

      // What the reed does with the pressure, now and at the end of the step.
      struct reed {
        Flt curve = 0.f; // where between the curves of the table
        Flt most = 0.f; // pressure = most * breath / (breath + bend)
        Flt bend = 1.f;
        Flt level = 0.f; // of the output
        Flt rough = 0.f; // of the noise
      };
      reed mouth;
      reed mouthTo;

      Flt air = 0.f; // the breath after its smoothing
      Flt pressure = 0.f; // of the last sample
      Flt gust = 0.f; // the noise in the last sample
      Flt soft = 0.f; // the state of its filter
      std::uint32_t random;

      bool resting = true;
      bool jumps = true; // nothing sounds, so the settings need not be smooth
      UInt silentFor = 0; // samples
      UInt unheard = 0; // samples of the tube since the register was looked at
      Flt astray = 0.f; // how long, and how far, the tone is in another register

      std::array<Flt, STEP * FASTER> pressures{};
      std::array<Flt, STEP * FASTER> gusts{};
      // What the bell gives off; before it what the filter needs of the last step.
      std::array<Flt, HALF_TAPS * 4 + STEP * FASTER> radiated{};
      buffer output;
    };

  } // namespace DSP
} // namespace YSE

#endif // YSE_DSP_PHYSICAL_REEDMODEL_HPP
