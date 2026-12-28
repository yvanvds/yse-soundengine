#include "dString.h"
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

#define className dString

CONSTRUCT_DSP() {
  frequency = fn.frequency();
  decay = fn.decay();
  damping = fn.damping();
  brightness = fn.brightness();
  stiffness = fn.stiffness();
  position = fn.position();
  hardness = fn.hardness();
  detune = fn.detune();

  // in 0: plucks, the signal that plays the string, and the messages
  ADD_IN_0;
  REG_SIGNAL_IN;
  REG_BANG_IN(Pluck);
  REG_FLOAT_IN(PluckFloat);
  REG_INT_IN(PluckInt);
  REG_MESSAGE_WORDS_IN;

  // in 1: the frequency (signal, float or int)
  ADD_IN_1;
  REG_SIGNAL_IN;
  REG_FLOAT_IN(SetFrequency);
  REG_INT_IN(SetFrequencyInt);

  // in 2: the damping (signal, float or int)
  ADD_IN_2;
  REG_SIGNAL_IN;
  REG_FLOAT_IN(SetDamping);
  REG_INT_IN(SetDampingInt);

  // out 0: the string
  ADD_OUT_BUFFER;

  ADD_PARAM(frequency);
  ADD_PARAM(decay);

  ADD_DESCRIPTION("A string that is plucked by a bang or a number, struck by a message, or played "
                  "by a signal. It rings on, and can be damped, bent and played again while it "
                  "sounds.");
  ADD_CATEGORY(pCategory::OSC);
  ADD_DSP_CLASS(DSP::stringModel);
  INLET_DOC(0, "play",
            "A bang plucks the string, a number plucks it at that velocity, at the next block. A "
            "signal plays it too. Also takes 'pluck' and 'strike' with a velocity, 'decay', "
            "'brightness', 'stiffness', 'position', 'hardness' and 'detune' with one number, and "
            "'clear'.",
            "velocity, 0-1");
  INLET_DOC(1, "frequency",
            "The pitch: a signal, read every 32 samples, or a number used while no signal is "
            "connected.",
            "20 Hz to an eighth of the sample rate");
  INLET_DOC(2, "damping",
            "A hand on the string, from 0 (it rings) to 1 (it stops): a signal, read every 32 "
            "samples, or a number used while no signal is connected.",
            "0-1");
  OUTLET_DOC(0, "out", "The string. A full pluck peaks at about 1.", "-4 to 4");
  PARAM_DOC("frequency", "220", "Pitch used while no signal is connected.",
            "20 Hz to an eighth of the sample rate");
  PARAM_DOC("decay", "4", "Seconds in which the first partial falls by 60 dB.", "0.02-60 s");
}

BANG_IN(Pluck) {
  (void)inlet;
  (void)thread;
  pluck = 1.f;
}

FLOAT_IN(PluckFloat) {
  (void)inlet;
  (void)thread;
  pluck = value;
}

INT_IN(PluckInt) {
  (void)inlet;
  (void)thread;
  pluck = static_cast<float>(value);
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

FLOAT_IN(SetDamping) {
  (void)inlet;
  (void)thread;
  damping = value;
}

INT_IN(SetDampingInt) {
  (void)inlet;
  (void)thread;
  damping = static_cast<float>(value);
}

MESSAGES() {
  (void)value;
  // '<word> <number>'. 'pluck' and 'strike' do without the number, any other
  // setting is ignored then.
  std::size_t next = 0;
  const std::string_view word = Token(message, 0, next);
  const std::string_view token = Token(message, next, next);
  if (word == "clear") {
    clearRequested = true;
    return;
  }
  float number = 1.f;
  const bool plays = word == "pluck" || word == "strike";
  if (!ReadNumericToken(token.data(), token.size(), number) && !(plays && token.empty())) return;
  if (word == "pluck")
    pluck = number;
  else if (word == "strike")
    strike = number;
  else if (word == "decay")
    decay = number;
  else if (word == "brightness")
    brightness = number;
  else if (word == "stiffness")
    stiffness = number;
  else if (word == "position")
    position = number;
  else if (word == "hardness")
    hardness = number;
  else if (word == "detune")
    detune = number;
}

CALC() {
  // The DSP class holds the values to their range.
  fn.decay(decay.load());
  fn.brightness(brightness.load());
  fn.stiffness(stiffness.load());
  fn.position(position.load());
  fn.hardness(hardness.load());
  fn.detune(detune.load());

  // A connected signal wins over the number (issue #1036).
  DSP::buffer& hz = inputs[1].Signal(frequency.load());
  DSP::buffer& hand = inputs[2].Signal(damping.load());

  if (clearRequested.exchange(false)) fn.clear();
  fn.frequency(hz.getPtr()[0]); // that of the pluck
  fn.pluck(pluck.exchange(0.f));
  fn.strike(strike.exchange(0.f));

  outputs[0].SendBuffer(&fn(inputs[0].Signal(0.f), hz, hand), thread);
}

#undef className
