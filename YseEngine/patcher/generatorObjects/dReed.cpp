#include "dReed.h"
#include "../pListArgs.h"
#include "../pSelector.h"

#include <string_view>

using namespace YSE::PATCHER;

namespace {
  // The token starting at or after `from` in `text`, walked in place so
  // nothing allocates on whichever thread delivers the message. `next` is
  // set to where the token ends. Empty when there is none.
  std::string_view Token(const std::string& text, std::size_t from, std::size_t& next) {
    const char* chars = text.c_str();
    const std::size_t size = text.size();
    std::size_t begin = from;
    while (begin < size && IsSelectorSeparator(chars[begin]))
      begin++;
    std::size_t end = begin;
    while (end < size && !IsSelectorSeparator(chars[end]))
      end++;
    next = end;
    return std::string_view(chars + begin, end - begin);
  }
} // namespace

#define className dReed

CONSTRUCT_DSP() {
  breath = fn.breath();
  frequency = fn.frequency();
  stiffness = fn.stiffness();
  embouchure = fn.embouchure();
  noise = fn.noise();
  bell = fn.bell();
  vibratoDepth = fn.vibratoDepth();
  vibratoRate = fn.vibratoRate();

  // in 0: the breath (signal, float or int), and the messages
  ADD_IN_0;
  REG_SIGNAL_IN;
  REG_FLOAT_IN(SetBreath);
  REG_INT_IN(SetBreathInt);
  REG_MESSAGE_WORDS_IN;

  // in 1: the frequency (signal, float or int)
  ADD_IN_1;
  REG_SIGNAL_IN;
  REG_FLOAT_IN(SetFrequency);
  REG_INT_IN(SetFrequencyInt);

  // in 2: the stiffness of the reed (signal, float or int)
  ADD_IN_2;
  REG_SIGNAL_IN;
  REG_FLOAT_IN(SetStiffness);
  REG_INT_IN(SetStiffnessInt);

  // in 3: the embouchure (signal, float or int)
  ADD_IN_3;
  REG_SIGNAL_IN;
  REG_FLOAT_IN(SetEmbouchure);
  REG_INT_IN(SetEmbouchureInt);

  // out 0: the sound
  ADD_OUT_BUFFER;

  ADD_PARAM(frequency);

  ADD_DESCRIPTION("A clarinet that sounds for as long as it is blown. More breath is louder and "
                  "brighter, and with too little there is no tone.");
  ADD_CATEGORY(pCategory::OSC);
  ADD_DSP_CLASS(DSP::reedModel);
  INLET_DOC(0, "breath",
            "How hard it is blown: a signal, or a number used while no signal is connected. The "
            "tone begins at about 0.25. Also takes 'noise' and 'bell' with one number, 'vibrato "
            "<cents> <Hz>', and 'clear'.",
            "0-1");
  INLET_DOC(1, "frequency",
            "The pitch: a signal, read every 32 samples, or a number used while no signal is "
            "connected.",
            "20-4000 Hz");
  INLET_DOC(2, "stiffness",
            "How stiff the reed is. A stiff one needs more breath and has a rounder tone. A "
            "signal, read every 32 samples, or a number used while no signal is connected.",
            "0-1");
  INLET_DOC(3, "embouchure",
            "How far the reed is open at rest. An open one needs more breath and has a brighter "
            "tone. A signal, read every 32 samples, or a number used while no signal is "
            "connected.",
            "0-1");
  OUTLET_DOC(0, "out", "The sound. At full breath it peaks between about 0.4 and 1.", "-2 to 2");
  PARAM_DOC("frequency", "220", "Pitch used while no signal is connected.", "20-4000 Hz");
}

FLOAT_IN(SetBreath) {
  (void)inlet;
  (void)thread;
  breath = value;
}

INT_IN(SetBreathInt) {
  (void)inlet;
  (void)thread;
  breath = static_cast<float>(value);
}

FLOAT_IN(SetFrequency) {
  (void)inlet;
  (void)thread;
  frequency = value;
}

INT_IN(SetFrequencyInt) {
  (void)inlet;
  (void)thread;
  frequency = static_cast<float>(value);
}

FLOAT_IN(SetStiffness) {
  (void)inlet;
  (void)thread;
  stiffness = value;
}

INT_IN(SetStiffnessInt) {
  (void)inlet;
  (void)thread;
  stiffness = static_cast<float>(value);
}

FLOAT_IN(SetEmbouchure) {
  (void)inlet;
  (void)thread;
  embouchure = value;
}

INT_IN(SetEmbouchureInt) {
  (void)inlet;
  (void)thread;
  embouchure = static_cast<float>(value);
}

MESSAGES() {
  (void)value;
  // '<word> <number>', and for 'vibrato' a second number that may be left out.
  std::size_t next = 0;
  const std::string_view word = Token(message, 0, next);
  if (word == "clear") {
    clearRequested = true;
    return;
  }
  const std::string_view token = Token(message, next, next);
  float number = 0.f;
  if (!ReadNumericToken(token.data(), token.size(), number)) return;
  if (word == "noise") {
    noise = number;
  } else if (word == "bell") {
    bell = number;
  } else if (word == "vibrato") {
    const std::string_view second = Token(message, next, next);
    float hz = 0.f;
    if (!second.empty() && !ReadNumericToken(second.data(), second.size(), hz)) return;
    vibratoDepth = number;
    if (!second.empty()) vibratoRate = hz;
  }
}

CALC() {
  // The DSP class holds the values to their range.
  fn.noise(noise.load());
  fn.bell(bell.load());
  fn.vibratoDepth(vibratoDepth.load());
  fn.vibratoRate(vibratoRate.load());
  if (clearRequested.exchange(false)) fn.clear();

  // A connected signal wins over the number (issue #1036).
  outputs[0].SendBuffer(&fn(inputs[0].Signal(breath.load()), inputs[1].Signal(frequency.load()),
                            inputs[2].Signal(stiffness.load()),
                            inputs[3].Signal(embouchure.load())),
                        thread);
}

#undef className
