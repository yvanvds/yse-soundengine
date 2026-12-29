/*
  ==============================================================================

    oscillators.h
    Created: 31 Jan 2014 2:54:59pm
    Author:  yvan

  ==============================================================================
*/

#ifndef OSCILLATORS_H_INCLUDED
#define OSCILLATORS_H_INCLUDED

#include <cstdint>
#include "../headers/defines.hpp"
#include "../headers/types.hpp"
#include "../headers/constants.hpp"
#include "buffer.hpp"
#include "wavetable.hpp"

/**
 * @note Apart from their constructors, the oscillator and ``vcf`` classes
 *       must only be invoked from inside a DSP callback / ``process`` body.
 */

namespace YSE {
  namespace DSP {

    /**
     *  @brief Naive (non band-limited) rising ramp, like Pd's ``phasor~``.
     *
     *  Outputs 0 to 1, not -1 to 1: callers use it as a phase (the reverb
     *  feeds it to ``cosine``). Cheap; aliases at high pitches. For an audio
     *  sawtooth use ``blSaw`` (antialiased, -1..1), which the patcher's
     *  ``~saw`` wraps.
     */
    class API saw {
    public:
      /** @brief Generate a fresh block at ``frequency`` Hz. */
      YSE::DSP::buffer& operator()(Flt frequency, UInt length = STANDARD_BUFFERSIZE);

      /** @brief Generate one block driven by per-sample frequency in ``in``. */
      YSE::DSP::buffer& operator()(YSE::DSP::buffer& in);
      saw();

    private:
      Dbl phase;
      Flt conv;
      Flt frequency;
      YSE::DSP::buffer buffer;

      Flt* inPtr;
      void calc(Bool useFrequency);
    };

    /**
     *  @brief Cosine wave oscillator.
     *
     *  Use as a building block for FM synthesis, modulators, or filter sweeps.
     */
    class API cosine {
    public:
      /** @brief Generate one block driven by per-sample frequency in ``in``. */
      YSE::DSP::buffer& operator()(YSE::DSP::buffer& in);
      cosine();

    private:
      YSE::DSP::buffer buffer;
    };

    /**
     *  @brief Sine wave oscillator.
     *
     *  The fundamental building block for additive synthesis, vibrato, and
     *  test tones.
     */
    class API sine {
    public:
      /** @brief Generate a fresh block at ``frequency`` Hz. */
      YSE::DSP::buffer& operator()(Flt frequency, UInt length = STANDARD_BUFFERSIZE);

      /** @brief Generate one block driven by per-sample frequency in ``in``. */
      YSE::DSP::buffer& operator()(YSE::DSP::buffer& in);
      sine();

      /** @brief Reset the phase to zero. */
      void reset();

    private:
      YSE::DSP::buffer buffer;
      Dbl phase;
      Flt conv;
      Flt frequency;

      Flt* inPtr;
      void calc(Bool useFrequency);
    };

    /**
     *  @brief Wavetable-driven oscillator.
     *
     *  The general-purpose oscillator — supply a ``wavetable`` via
     *  ``initialize`` and the oscillator plays it back at any frequency.
     *  Combine with ``wavetable::createSaw`` / ``createSquare`` /
     *  ``createTriangle`` for band-limited classic shapes, or with
     *  ``createFourierTable`` for custom timbres.
     */
    class API oscillator {
    public:
      oscillator();

      /** @brief Generate a fresh block at ``frequency`` Hz. */
      YSE::DSP::buffer& operator()(Flt frequency, UInt length = STANDARD_BUFFERSIZE);

      /** @brief Generate one block driven by per-sample frequency in ``in``. */
      YSE::DSP::buffer& operator()(YSE::DSP::buffer& in);

      /** @brief Attach a wavetable as the oscillator's waveform source. */
      void initialize(wavetable& source);

      /** @brief Reset the phase to zero. */
      void reset();

    private:
      YSE::DSP::buffer buffer;
      Dbl phase;
      Flt conv;
      Flt frequency;
      wavetable* table;

      Flt* inPtr;
      void calc(Bool useFrequency);
    };

    /**
     *  @brief White-noise generator.
     *
     *  Useful as a percussion source, for granular textures, or as a test
     *  signal for filters.
     *
     *  Every new generator has a sequence of its own (issue #1493): two of
     *  them on the left and the right channel are independent noise. For a
     *  repeatable render, call ``seed`` on each, or ``YSE::RandomSeed()``
     *  before they are built. A copy continues the sequence of the original.
     */
    class API noise {
    public:
      /** @brief Generate a fresh noise block of ``length`` samples. */
      YSE::DSP::buffer& operator()(UInt length = STANDARD_BUFFERSIZE);
      noise();

      /** @brief Restart the random sequence from @p value: two generators with
       *         the same seed produce the same samples. */
      noise& seed(std::uint32_t value);

    private:
      YSE::DSP::buffer buffer;
      std::uint32_t value;
    };

    /**
     *  @brief Voltage-controlled (variable-cutoff) filter.
     *
     *  A resonant filter whose centre frequency tracks a control buffer. Use
     *  it for filter sweeps driven by an LFO, an envelope, or any other DSP
     *  buffer.
     */
    class API vcf {
    public:
      /** @brief Set the resonance (Q factor). Higher values give a sharper peak. */
      vcf& sharpness(Flt q);

      /** @brief Filter ``in`` with cutoff tracked from ``center``. */
      vcf& operator()(YSE::DSP::buffer& in, YSE::DSP::buffer& center);

      /** @brief Set the filter's memory to 0. It keeps its resonance. */
      void clear();

      /** @brief Most recent real-part output buffer. */
      YSE::DSP::buffer& real();

      /** @brief Most recent imaginary-part output buffer. */
      YSE::DSP::buffer& imag();
      vcf();

    private:
      Flt re;
      Flt im;
      Flt q;
      Flt isr;
      YSE::DSP::buffer realBuffer;
      YSE::DSP::buffer imagBuffer;
    };

  } // namespace DSP
} // namespace YSE

#endif // OSCILLATORS_H_INCLUDED
