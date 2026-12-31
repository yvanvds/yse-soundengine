#include "mMidiPolyPressure.h"
#include "../pObjectList.hpp"
#include <algorithm>

using namespace YSE::PATCHER;

#define className mMidiPolyPressure

CONSTRUCT() {
  ADD_IN_0;
  REG_INT_IN(SetIntPitch);

  ADD_IN_1;
  REG_INT_IN(SetIntPressure);

  ADD_OUT_LIST;

  ADD_PARAM(channel);

  ADD_DESCRIPTION("Builds a MIDI polyphonic key-pressure message for .midiout. A pitch on the left "
                  "inlet sends it, with the pressure stored on the right inlet.");
  ADD_CATEGORY(pCategory::MIDI);
  INLET_DOC(0, "pitch", "Note number of the pressed key; sends the message.", "0-127");
  INLET_DOC(1, "pressure", "Pressure on that key, stored for the next pitch.", "0-127");
  OUTLET_DOC(0, "midi", "The poly-pressure message, for .midiout.", "");
  PARAM_DOC("channel", "0", "MIDI channel, counted from 0: 0 is channel 1.", "0-15");
}

INT_IN(SetIntPitch) {
  // The number is not kept: another thread can send here at the same moment (#1707).
  std::string message = "000";
  // A channel outside 0-15 would carry into the status nibble and make
  // another message; clamped as on .bendout (#532, #1014).
  message[0] = (char)(0xA0 + std::clamp(channel.load(), 0, 15));
  message[1] = (char)std::clamp(value, 0, 127);
  message[2] = (char)pressure.Get();
  outputs[0].SendList(message, thread);
}

INT_IN(SetIntPressure) {
  pressure.Set(std::clamp(value, 0, 127));
}
