#include "pBandpass.h"
#include "../pObjectList.hpp"

using namespace YSE::PATCHER;

#define className pBandpass

CONSTRUCT_DSP() {

  // in 0: audio buffer
  // in 1: frequency (float or int)
  // in 2: Q (float or int)

  // out 0: audio output
  ADD_IN_0;
  REG_SIGNAL_IN;

  ADD_IN_1;
  REG_FLOAT_IN(SetFrequency);
  REG_INT_IN(SetFrequencyInt);

  ADD_IN_2;
  REG_FLOAT_IN(SetQ);
  REG_INT_IN(SetQInt);

  ADD_OUT_BUFFER;

  ADD_PARAM(frequency);
  ADD_PARAM(Q);

  // Q 1, as DSP::MODULES::bandPassFilter: at Q 0 DSP::bandPass stops filtering
  // and passes the input at twice its level (#1020).
  frequency = 0.f;
  Q = 1.f;

  ADD_DESCRIPTION("Bandpass filter. Passes a frequency band centered on 'frequency' with bandwidth "
                  "shaped by 'Q' (resonance).");
  ADD_CATEGORY(pCategory::FILTER);
  ADD_DSP_CLASS(DSP::bandPass);
  INLET_DOC(0, "in", "Audio input buffer.", "-1.0 to 1.0");
  INLET_DOC(1, "freq", "Center frequency in Hz.", "0-20000 Hz");
  INLET_DOC(2, "Q", "Resonance / inverse bandwidth — higher narrows the band.", "0.1-100");
  OUTLET_DOC(0, "out", "Filtered audio output.", "-1.0 to 1.0");
  PARAM_DOC("frequency", "0", "Initial center frequency in Hz.", "0-20000 Hz");
  PARAM_DOC("Q", "1", "Initial Q / resonance.", "0.1-100");
}

FLOAT_IN(SetFrequency) {
  frequency = value;
}

INT_IN(SetFrequencyInt) {
  frequency = static_cast<float>(value);
}

FLOAT_IN(SetQ) {
  Q = value;
}

INT_IN(SetQInt) {
  Q = static_cast<float>(value);
}

CALC() {
  // Unconnected, the input reads as silence (issue #1036).
  DSP::buffer& in = inputs[0].Signal(0.f);
  filter.set(frequency, Q);
  outputs[0].SendBuffer(&filter(in), thread);
}
