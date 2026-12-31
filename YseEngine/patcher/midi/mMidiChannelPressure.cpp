#include "mMidiChannelPressure.h"
#include "../pObjectList.hpp"
#include <algorithm>

using namespace YSE::PATCHER;

#define className mMidiChannelPressure

CONSTRUCT() {
  ADD_IN_0;
  REG_INT_IN(SetIntValue);

  ADD_OUT_LIST;

  ADD_PARAM(channel);

  ADD_DESCRIPTION("Builds a MIDI channel-aftertouch message for .midiout. Each pressure value on "
                  "the inlet sends one message.");
  ADD_CATEGORY(pCategory::MIDI);
  INLET_DOC(0, "pressure", "Pressure for the whole channel; sends the message.", "0-127");
  OUTLET_DOC(0, "midi", "The channel-pressure message, for .midiout.", "");
  PARAM_DOC("channel", "0", "MIDI channel, counted from 0: 0 is channel 1.", "0-15");
}

INT_IN(SetIntValue) {
  // The number is not kept: another thread can send here at the same moment (#1707).
  // One data byte: two bytes on the wire, no padding (#1014).
  std::string message(2, '\0');
  // A channel outside 0-15 would carry into the status nibble and make
  // another message; clamped as on .bendout (#532, #1014).
  message[0] = (char)(0xD0 + std::clamp(channel.load(), 0, 15));
  message[1] = (char)std::clamp(value, 0, 127);
  outputs[0].SendList(message, thread);
}
