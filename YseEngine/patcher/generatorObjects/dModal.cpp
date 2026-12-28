#include "dModal.h"
#include "../pListArgs.h"
#include "../pSelector.h"

#include <algorithm>
#include <cmath>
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

  // In the order of DSP::MODAL_TABLE.
  constexpr std::array<std::string_view, YSE::DSP::MODAL_TABLE_COUNT_> TABLES = {
      "string", "bar", "marimba", "bell", "plate", "membrane", "glass", "box", "own"};

  // The table called `name`, or -1.
  int FindTable(std::string_view name) {
    const auto* const found = std::find(TABLES.begin(), TABLES.end(), name);
    return found == TABLES.end() ? -1 : static_cast<int>(found - TABLES.begin());
  }
} // namespace

#define className dModal

CONSTRUCT_DSP() {
  frequency = fn.frequency();
  decay = fn.decay();
  position = fn.position();
  structure = fn.structure();
  brightness = fn.brightness();
  hardness = fn.hardness();
  damping = fn.damping();
  modes = static_cast<float>(fn.modes());
  spread = fn.spread();
  for (UInt i = 0; i < MODES; ++i) {
    ownRatio[i] = 1.f;
    ownLevel[i] = 0.f;
    ownDecay[i] = 1.f;
  }

  // in 0: strikes, the signal that drives it, and the messages
  ADD_IN_0;
  REG_SIGNAL_IN;
  REG_BANG_IN(Strike);
  REG_FLOAT_IN(StrikeFloat);
  REG_INT_IN(StrikeInt);
  REG_MESSAGE_WORDS_IN;

  // in 1: the frequency (signal, float or int)
  ADD_IN_1;
  REG_SIGNAL_IN;
  REG_FLOAT_IN(SetFrequency);
  REG_INT_IN(SetFrequencyInt);

  // in 2: the position (signal, float or int)
  ADD_IN_2;
  REG_SIGNAL_IN;
  REG_FLOAT_IN(SetPosition);
  REG_INT_IN(SetPositionInt);

  // out 0 and 1: left and right
  ADD_OUT_BUFFER;
  ADD_OUT_BUFFER;

  REG_PARM_PARSE;
  ADD_PARAM(tableName);
  ADD_PARAM(frequency);
  ADD_PARAM(decay);

  ADD_DESCRIPTION("A bar, a bell, a plate, a skin or a glass that is struck by a bang or a number, "
                  "or a body that a signal plays through: up to 64 resonances, each with its own "
                  "frequency, decay and level.");
  ADD_CATEGORY(pCategory::OSC);
  ADD_DSP_CLASS(DSP::modalResonator);
  INLET_DOC(0, "play",
            "A bang strikes it, a number strikes it at that velocity, at the next block. A signal "
            "drives it. Also takes 'strike' with a velocity, 'table' with a name, 'decay', "
            "'structure', 'brightness', 'hardness', 'damping', 'modes' and 'spread' with one "
            "number, 'mode <index> <ratio> <level> <decay>' for table 'own', and 'clear'.",
            "velocity, 0-1");
  INLET_DOC(1, "frequency",
            "What the ratios of the modes multiply: a signal, read every 32 samples, or a number "
            "used while no signal is connected.",
            "20-20000 Hz");
  INLET_DOC(2, "position",
            "Where it is struck or driven, from one end or edge to the other, or from the rim of a "
            "bell or glass: a signal, read every 32 samples, or a number used while no signal is "
            "connected.",
            "0-1");
  OUTLET_DOC(0, "left", "The sound. A full strike peaks at about 1.", "-4 to 4");
  OUTLET_DOC(1, "right", "The same, or other levels of the modes when 'spread' is not 0.",
             "-4 to 4");
  PARAM_DOC("table", "bar",
            "What it is: string, bar, marimba, bell, plate, membrane, glass, box or own.", "");
  PARAM_DOC("frequency", "220", "Frequency used while no signal is connected.", "20-20000 Hz");
  PARAM_DOC("decay", "2", "Seconds in which the mode with ratio 1 falls by 60 dB.", "0.02-60 s");
}

PARM_PARSE() {
  const int found = FindTable(tableName);
  table = found >= 0 ? found : static_cast<int>(DSP::MODAL_BAR);
}

BANG_IN(Strike) {
  (void)inlet;
  (void)thread;
  strike = 1.f;
}

FLOAT_IN(StrikeFloat) {
  (void)inlet;
  (void)thread;
  strike = value;
}

INT_IN(StrikeInt) {
  (void)inlet;
  (void)thread;
  strike = static_cast<float>(value);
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

FLOAT_IN(SetPosition) {
  (void)inlet;
  (void)thread;
  position = value;
}

INT_IN(SetPositionInt) {
  (void)inlet;
  (void)thread;
  position = static_cast<float>(value);
}

MESSAGES() {
  (void)value;
  std::size_t next = 0;
  const std::string_view word = Token(message, 0, next);
  const std::string_view token = Token(message, next, next);
  const auto read = [](std::string_view text, float& out) {
    return ReadNumericToken(text.data(), text.size(), out) && std::isfinite(out);
  };
  if (word == "clear") {
    clearRequested = true;
    return;
  }
  if (word == "table") {
    const int found = FindTable(token);
    if (found >= 0) table = found;
    return;
  }
  if (word == "strike" && token.empty()) {
    strike = 1.f;
    return;
  }

  float number = 0.f;
  if (!read(token, number)) return;
  if (word == "mode") {
    // '<index> <ratio> [<level> [<decay>]]'
    float ratio = 0.f;
    if (number < 0.f || number != std::floor(number) || number >= static_cast<float>(MODES) ||
        !read(Token(message, next, next), ratio))
      return;
    float level = 1.f;
    float longer = 1.f;
    const std::string_view third = Token(message, next, next);
    const std::string_view fourth = Token(message, next, next);
    if (!third.empty() && !read(third, level)) return;
    if (!fourth.empty() && !read(fourth, longer)) return;
    const auto index = static_cast<std::size_t>(number);
    ownRatio[index].store(ratio, std::memory_order_relaxed);
    ownLevel[index].store(level, std::memory_order_relaxed);
    ownDecay[index].store(longer, std::memory_order_relaxed);
    generation.fetch_add(1, std::memory_order_release);
    return;
  }
  if (word == "strike")
    strike = number;
  else if (word == "decay")
    decay = number;
  else if (word == "structure")
    structure = number;
  else if (word == "brightness")
    brightness = number;
  else if (word == "hardness")
    hardness = number;
  else if (word == "damping")
    damping = number;
  else if (word == "modes")
    modes = number;
  else if (word == "spread")
    spread = number;
}

CALC() {
  // The DSP class holds the values to their range.
  fn.table(static_cast<DSP::MODAL_TABLE>(table.load()));
  fn.decay(decay.load());
  fn.structure(structure.load());
  fn.brightness(brightness.load());
  fn.hardness(hardness.load());
  fn.damping(damping.load());
  fn.modes(static_cast<UInt>(std::clamp(modes.load(), 1.f, static_cast<float>(MODES))));
  fn.spread(spread.load());
  const std::uint32_t latest = generation.load(std::memory_order_acquire);
  if (latest != applied) {
    applied = latest;
    for (UInt i = 0; i < MODES; ++i)
      fn.mode(i, {ownRatio[i].load(std::memory_order_relaxed),
                  ownLevel[i].load(std::memory_order_relaxed),
                  ownDecay[i].load(std::memory_order_relaxed)});
  }

  // A connected signal wins over the number (issue #1036).
  DSP::buffer& hz = inputs[1].Signal(frequency.load());
  DSP::buffer& where = inputs[2].Signal(position.load());

  if (clearRequested.exchange(false)) fn.clear();
  fn.frequency(hz.getPtr()[0]); // that of the strike
  fn.strike(strike.exchange(0.f));

  fn(inputs[0].Signal(0.f), hz, where);
  outputs[0].SendBuffer(&fn.left(), thread);
  outputs[1].SendBuffer(&fn.right(), thread);
}

#undef className
