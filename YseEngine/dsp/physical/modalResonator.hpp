/*
  ==============================================================================

    modalResonator.hpp
    A bank of resonances as a physical model of bars, bells, plates and skins,
    and as a body for another signal (issue #1595).

    Written from the literature; no code was taken over. modalResonator.cpp gives
    the source of each table of modes.

  ==============================================================================
*/

#ifndef YSE_DSP_PHYSICAL_MODALRESONATOR_HPP
#define YSE_DSP_PHYSICAL_MODALRESONATOR_HPP

#include <array>
#include <cstddef>

#include "../../headers/constants.hpp"
#include "../../headers/defines.hpp"
#include "../../headers/types.hpp"
#include "../buffer.hpp"

namespace YSE {
  namespace DSP {

    /** @brief The tables of modes of ``modalResonator``: what is struck. */
    enum MODAL_TABLE {
      MODAL_STRING, ///< An ideal string: 1, 2, 3, 4 ...
      MODAL_BAR, ///< A bar of one thickness, free at its ends: 1, 2.76, 5.40, 8.93 ...
      MODAL_MARIMBA, ///< A bar that is cut away below, to tune it: 1, 4, 10 ...
      MODAL_BELL, ///< A church bell: 0.5, 1, 1.2, 1.5, 2, 3 ... The strike note is 1.
      MODAL_PLATE, ///< A thin rectangular plate, held along its edges.
      MODAL_MEMBRANE, ///< A round skin: 1, 1.59, 2.14, 2.30 ...
      MODAL_GLASS, ///< A wine glass: 1, 2.29, 4.26, 6.83 ...
      MODAL_BOX, ///< A wooden box with a hole, such as the body of a guitar.
      MODAL_OWN, ///< The modes that ``modalResonator::mode`` sets.
      MODAL_TABLE_COUNT_, ///< Sentinel: number of tables, not a valid value. Keep last.
    };

    /** @brief One resonance of ``modalResonator``. */
    struct modalMode {
      Flt ratio = 1.f; ///< Its frequency, as a multiple of ``frequency()``.
      Flt level = 0.f; ///< How loud a full strike makes it, from -1 to 1.
      Flt decay = 1.f; ///< How long it rings, as a multiple of ``decay()``.
    };

    /**
     *  @brief Up to 64 resonances, each with its own frequency, decay and level,
     *         that are struck by a mallet or driven by a signal.
     *
     *  @code
     *  DSP::modalResonator bell;
     *  bell.table(DSP::MODAL_BELL).frequency(440.f).decay(6.f);
     *  bell.strike(0.8f);               // once
     *  DSP::buffer& out = bell();       // each block
     *  @endcode
     *
     *  **Playing.** ``strike()`` hits it with a mallet, and adds to what still
     *  rings. ``hardness()`` counts from the next strike.
     *
     *  **As a body.** A signal at the input makes it ring too. At the frequency of
     *  a mode it comes out at the level of that mode, whatever the decay, and
     *  between the modes it is softer. Add some of the signal itself for the part
     *  above the highest mode. A click or a short burst is over before a mode with
     *  a long decay has built up, so it needs a lot more level: a click of one
     *  sample needs about ``decay * sample rate / 14`` to sound like a strike.
     *
     *  **Settings.** All others can change while it sounds. They move smoothly, in
     *  about 20 ms, and at once while it is quiet. What rings keeps its level when
     *  the frequency, the structure or the decay changes. A value outside its range
     *  is brought into it, and one that is not a finite number is ignored.
     *
     *  **Level.** A full strike peaks at about 1 or below. No sample is larger than
     *  ``LOUDEST``: over half of that, the output is held back more and more.
     *
     *  A mode above 0.45 times the sample rate is silent. The class allocates in its
     *  constructor only. Each call processes at most ``STANDARD_BUFFERSIZE``
     *  samples. Use it from one thread at a time.
     */
    class API modalResonator {
    public:
      /** @brief The most modes. */
      static constexpr UInt MAX_MODES = 64;

      /** @brief The lowest and the highest frequency, in Hz. */
      static constexpr Flt LOWEST_FREQUENCY = 20.f;
      static constexpr Flt HIGHEST_FREQUENCY = 20000.f;

      /** @brief The shortest and the longest decay, in seconds. */
      static constexpr Flt SHORTEST_DECAY = 0.02f;
      static constexpr Flt LONGEST_DECAY = 60.f;

      /** @brief No sample of the output is larger than this. */
      static constexpr Flt LOUDEST = 4.f;

      /** @brief A quiet bar of 220 Hz with all modes, that decays in 2 seconds.
       *         Allocates. */
      modalResonator();

      /** @brief Which modes it has. */
      modalResonator& table(MODAL_TABLE which);

      /** @brief Set mode @p index, from 0, of the table ``MODAL_OWN``. All of them
       *         are silent until they are set. The ratio is from 0.01 to 1000, the
       *         level from -1 to 1 and the decay from 0.001 to 1000. */
      modalResonator& mode(UInt index, const modalMode& value);

      /** @brief What the ratios of the table are a multiple of, in Hz. */
      modalResonator& frequency(Flt hz);

      /** @brief From 0 to 1: how far the modes are on their way from those of the
       *         table to those of the next one in ``MODAL_TABLE``. After
       *         ``MODAL_BOX`` and ``MODAL_OWN`` comes ``MODAL_STRING``. */
      modalResonator& structure(Flt amount);

      /** @brief The seconds in which a mode with a ratio and a decay of 1 falls by
       *         60 dB. */
      modalResonator& decay(Flt seconds);

      /** @brief How long the high modes ring, from 0 (dull) to 1 (bright).
       *
       *  A mode with ratio ``r`` dies ``(1 + t * r * r) / (1 + t)`` times as fast as
       *  its decay says, with ``t`` = ``10 ^ (1 - 5 * brightness)``. No mode dies
       *  sooner than in 1 ms. */
      modalResonator& brightness(Flt amount);

      /** @brief Where it is struck or driven, from 0 to 1. That changes the level of
       *         each mode, since a mode is not set off where it does not move.
       *
       *  For a string, a bar, a plate, a skin and a box it goes from one end or edge
       *  to the other, and 0.5 is the middle. On a bell and a glass 0 is the rim and
       *  1 is the top or the foot. The own modes do not depend on it. */
      modalResonator& position(Flt place);

      /** @brief The mallet, from 0 (soft and wide) to 1 (metal). A soft one is longer
       *         in touch, and does not set off the high modes. */
      modalResonator& hardness(Flt amount);

      /** @brief A hand on it, from 0 (it rings) to 1 (it stops in about 60 ms). */
      modalResonator& damping(Flt amount);

      /** @brief How many modes sound, from 1 to ``MAX_MODES``, the lowest first. Fewer
       *         take less time to compute. */
      modalResonator& modes(UInt count);

      /** @brief How far the modes are apart in the two outputs, from 0 (both are the
       *         same) to 1. The lowest mode stays in the middle. */
      modalResonator& spread(Flt amount);

      /** @brief Strike it with the mallet. @p velocity is from 0 (nothing) to 1; a
       *         harder strike is louder and a little brighter. */
      modalResonator& strike(Flt velocity = 1.f);

      /** @brief Silence it at once. The settings stay. */
      modalResonator& clear();

      /** @brief The settings, as last given and held to their range. */
      MODAL_TABLE table() const {
        return which;
      }
      Flt frequency() const {
        return hertz;
      }
      Flt structure() const {
        return between;
      }
      Flt decay() const {
        return seconds;
      }
      Flt brightness() const {
        return bright;
      }
      Flt position() const {
        return place;
      }
      Flt hardness() const {
        return hard;
      }
      Flt damping() const {
        return damp;
      }
      UInt modes() const {
        return count;
      }
      Flt spread() const {
        return wide;
      }

      /** @brief Mode @p index, from 0, of a built-in table. The level is that where
       *         the mode moves most. A silent mode when there is none, and for
       *         ``MODAL_OWN``. */
      static modalMode tableMode(MODAL_TABLE table, UInt index);

      /** @brief How much mode @p index of a table is set off at @p position, from -1
       *         to 1. */
      static Flt shape(MODAL_TABLE table, UInt index, Flt position);

      /** @brief Whether nothing sounds any more: it is more than 90 dB below a full
       *         strike, and nothing is about to set it off. */
      bool quiet() const {
        return resting;
      }

      /** @brief One block of ``STANDARD_BUFFERSIZE`` samples without an input. It
       *         fills both outputs and returns ``left()``. */
      buffer& operator()();

      /** @brief One block with a signal that drives it. */
      buffer& operator()(buffer& in);

      /** @brief One block with the frequency (Hz) and the position from signals, read
       *         every 32 samples. Each is at least as long as @p in; they also set
       *         the getters. */
      buffer& operator()(buffer& in, buffer& frequencySignal, buffer& positionSignal);

      /** @brief The two outputs of the last block. */
      buffer& left() {
        return leftOut;
      }
      buffer& right() {
        return rightOut;
      }

    private:
      static constexpr UInt STEP = 32; // samples
      static constexpr UInt LANES = 16; // the modes that are computed together

      template <class T> using perMode = std::array<T, MAX_MODES>;

      // What a mode has to sound like, and what it sounds like now.
      struct settings {
        perMode<Flt> angle{}; // radians per sample
        perMode<Flt> loss{}; // nepers per sample
        perMode<Flt> drive{}; // of the input
        perMode<Flt> left{};
        perMode<Flt> right{};
      };

      // The mallet against it.
      struct push {
        Dbl at = 0.0; // samples since it began
        Dbl width = 0.0;
        Dbl size = 0.0;
        bool active = false;
      };

      void set(Flt& setting, Flt value, Flt lowest, Flt highest);
      void followRate();
      void reshape(); // the modes of the table, the structure and the position
      void aim(); // `target`, from those and the other settings
      void move(UInt length); // `now` goes on by `length` samples
      void turn(); // the rotations, from `now`
      bool excite(const Flt* in, UInt length);
      void step(const Flt* in, Flt* leftTo, Flt* rightTo, UInt length);
      template <bool DRIVEN, bool MOVES, bool STEREO> void render(UInt first, UInt length);
      buffer& run(buffer* in, buffer* frequencySignal, buffer* positionSignal, UInt length);

      MODAL_TABLE which = MODAL_BAR;
      Flt hertz = 220.f;
      Flt between = 0.f;
      Flt seconds = 2.f;
      Flt bright = 0.5f;
      Flt place = 0.3f;
      Flt hard = 0.5f;
      Flt damp = 0.f;
      UInt count = MAX_MODES;
      Flt wide = 0.f;
      std::array<modalMode, MAX_MODES> own{};

      UInt rate = 0; // the sample rate that the values below are for
      Dbl glide = 1.0; // how far a setting goes to its value in a step
      bool shapeChanged = true;
      bool changed = true;
      bool jumps = true; // nothing sounds, so the settings need not be smooth
      bool resting = true;
      UInt movingFor = 0; // samples until the settings are there

      perMode<Flt> ratio{}; // of the table, the structure and the position
      perMode<Flt> level{};
      perMode<Flt> length{};
      settings target;
      settings now;
      perMode<Flt> struck{}; // how much of a strike a mode gets

      // A mode is a vector that turns by `angle` and shrinks by `loss` in each
      // sample. The second part of it is what sounds.
      perMode<Flt> first{};
      perMode<Flt> second{};
      perMode<Flt> cosine{};
      perMode<Flt> sine{};
      perMode<Flt> leftFrom{}; // the levels at the start of a step
      perMode<Flt> rightFrom{};
      std::array<bool, MAX_MODES / LANES> rings{}; // a group of modes has something in it

      std::array<push, 4> pushes;
      std::array<Flt, STEP> mallet{};
      std::array<Flt, STEP> input{};
      std::array<Flt, STEP * LANES> leftSum{};
      std::array<Flt, STEP * LANES> rightSum{};
      buffer leftOut;
      buffer rightOut;
    };

  } // namespace DSP
} // namespace YSE

#endif // YSE_DSP_PHYSICAL_MODALRESONATOR_HPP
