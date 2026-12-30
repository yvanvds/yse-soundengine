/*
  ==============================================================================

    sweep.cpp
    Created: 4 Sep 2015 10:49:34am
    Author:  yvan

  ==============================================================================
*/

#include "sweep.hpp"
#include "../../../utils/misc.hpp"
#include "../../math.hpp"

namespace {
  using YSE::DSP::buffer;
  using YSE::DSP::wavetable;
  using YSE::DSP::MODULES::sweepFilter;

  constexpr Int HARMONICS = 8;
  // An oscillator plays a table of any length at the right pitch, so this one
  // does not follow SAMPLERATE.
  constexpr Int TABLE_LENGTH = 48000;

  wavetable buildShape(sweepFilter::SHAPE shape) {
    wavetable table;
    switch (shape) {
    case sweepFilter::TRIANGLE:
      table.createTriangle(HARMONICS, TABLE_LENGTH);
      break;
    case sweepFilter::SAW:
      table.createSaw(HARMONICS, TABLE_LENGTH);
      break;
    case sweepFilter::SQUARE:
      table.createSquare(HARMONICS, TABLE_LENGTH);
      break;
    case sweepFilter::SHAPE_COUNT_:
      break; // sentinel, not a shape
    }
    return table;
  }

  // Built once and shared by all sweep filters, which only read them. The
  // first call allocates and takes milliseconds: from create() only.
  wavetable& shapeTable(sweepFilter::SHAPE shape) {
    switch (shape) {
    case sweepFilter::TRIANGLE: {
      static wavetable triangle = buildShape(sweepFilter::TRIANGLE);
      return triangle;
    }
    case sweepFilter::SQUARE: {
      static wavetable square = buildShape(sweepFilter::SQUARE);
      return square;
    }
    case sweepFilter::SAW:
    case sweepFilter::SHAPE_COUNT_:
      break;
    }
    static wavetable saw = buildShape(sweepFilter::SAW);
    return saw;
  }

  buffer& mtofTable() {
    static buffer table = [] {
      buffer notes(130);
      Flt* t = notes.getPtr();
      for (int i = 0; i < 130; i++) {
        *t++ = YSE::DSP::MidiToFreq((float)i);
      }
      return notes;
    }();
    return table;
  }

  // What every channel's filter gets.
  void resonance(YSE::DSP::vcf& f) {
    f.sharpness(2);
  }
} // namespace

YSE::DSP::MODULES::sweepFilter::sweepFilter(SHAPE shape)
  : parmSpeed(0), parmDepth(0), parmFrequency(0), shape(shape) {}

YSE::DSP::MODULES::sweepFilter& YSE::DSP::MODULES::sweepFilter::frequency(Int value) {
  Clamp(value, 0, 100);
  parmFrequency.store(value);
  return *this;
}

Int YSE::DSP::MODULES::sweepFilter::frequency() {
  return parmFrequency;
}

YSE::DSP::MODULES::sweepFilter& YSE::DSP::MODULES::sweepFilter::depth(Int value) {
  Clamp(value, 0, 100);
  parmDepth.store(value);
  return *this;
}

Int YSE::DSP::MODULES::sweepFilter::depth() {
  return parmDepth;
}

YSE::DSP::MODULES::sweepFilter& YSE::DSP::MODULES::sweepFilter::speed(Flt value) {
  parmSpeed.store(value);
  return *this;
}

Flt YSE::DSP::MODULES::sweepFilter::speed() {
  return parmSpeed;
}

void YSE::DSP::MODULES::sweepFilter::create() {
  osc.reset(new oscillator);
  osc->initialize(shapeTable(shape));
  interpolator.reset(new DSP::interpolate4);
  interpolator->source(mtofTable());
}

void YSE::DSP::MODULES::sweepFilter::prepare(UInt channels) {
  dspObject::prepare(channels);
  filter.reserve(channels, resonance);
}

void YSE::DSP::MODULES::sweepFilter::process(MULTICHANNELBUFFER& buffer) {
  createIfNeeded();

  if (buffer.empty()) return;

  // Follow the channel count. The filters are there since prepare().
  filter.ensure(buffer.size(), resonance);

  // The sweep LFO and its frequency mapping are identical across channels, so
  // compute the cutoff control signal once per block.
  if (buffer[0].getLength() != control.getLength()) {
    control.resize(buffer[0].getLength());
  }
  control = (*osc)(parmSpeed, buffer[0].getLength());
  control *= (float)parmDepth;
  control += (float)parmFrequency;
  DSP::buffer& interpolated = (*interpolator)(control);

  for (std::size_t ch = 0; ch < buffer.size(); ++ch) {
    if (buffer[ch].getLength() != result.getLength()) {
      result.resize(buffer[ch].getLength());
    }
    result = filter[ch](buffer[ch], interpolated).real();
    calculateImpact(buffer[ch], result, ch);
  }
}