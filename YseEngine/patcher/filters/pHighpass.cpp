#include "pHighpass.h"

using namespace YSE::PATCHER;

#define className pHighpass

CONSTRUCT_DSP() {

  // in 0: audio buffer
  // in 1: frequency (float or int)

  // out 0: audio output
  ADD_IN_0;
  REG_SIGNAL_IN;

  ADD_IN_1;
  REG_FLOAT_IN(SetFrequency);
  REG_INT_IN(SetFrequencyInt);

  ADD_OUT_BUFFER;

  ADD_PARAM(frequency);

  frequency = 0.f;

  ADD_DESCRIPTION("Single-pole highpass filter. Attenuates content below the cutoff frequency.");
  ADD_CATEGORY(pCategory::FILTER);
  ADD_DSP_CLASS(DSP::highPass);
  INLET_DOC(0, "in", "Audio input buffer.", "-1.0 to 1.0");
  INLET_DOC(1, "cutoff", "Cutoff frequency in Hz.", "0-20000 Hz");
  OUTLET_DOC(0, "out", "Filtered audio output.", "-1.0 to 1.0");
  PARAM_DOC("frequency", "0", "Initial cutoff frequency in Hz.", "0-20000 Hz");
}

FLOAT_IN(SetFrequency) {
  frequency = value;
}

INT_IN(SetFrequencyInt) {
  frequency = static_cast<float>(value);
}

CALC() {
  // Unconnected, the input reads as silence (issue #1036).
  DSP::buffer& in = inputs[0].Signal(0.f);
  filter.setFrequency(frequency);
  outputs[0].SendBuffer(&filter(in), thread);
}