
#include "pMidiToFrequency.h"
#include "../pObjectList.hpp"
#include "../../dsp/math.hpp"

using namespace YSE::PATCHER;

#define className pMidiToFrequency

CONSTRUCT() {
  ADD_IN_0;
  REG_FLOAT_IN(SetMidi);
  REG_INT_IN(SetMidiInt);

  ADD_OUT_FLOAT;

  ADD_DESCRIPTION("Converts a MIDI note number to a frequency in Hz, with note 69 (A4) at 440 Hz. "
                  "Fractional note numbers give the frequencies in between.");
  ADD_CATEGORY(pCategory::MATH);
  INLET_DOC(0, "midi", "MIDI note number, fractional values included; sends the result.", "0-127");
  OUTLET_DOC(0, "freq", "Frequency in Hz.", "8.18-12543 Hz");
}

FLOAT_IN(SetMidi) {
  // The number is not kept: another thread can send here at the same moment (#1716).
  outputs[0].SendFloat(YSE::DSP::MidiToFreq(value), thread);
}

INT_IN(SetMidiInt) {
  SetMidi((float)value, inlet, thread);
}
