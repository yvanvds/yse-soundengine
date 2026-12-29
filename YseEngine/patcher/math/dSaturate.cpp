#include "dSaturate.h"
#include "../pListArgs.h"
#include "../pSelector.h"

#include <cctype>
#include <cmath>

using namespace YSE::PATCHER;
using YSE::DSP::saturator;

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

  bool EqualsIgnoreCase(std::string_view word, std::string_view lower) {
    if (word.size() != lower.size()) return false;
    for (std::size_t i = 0; i < word.size(); ++i)
      if (std::tolower(static_cast<unsigned char>(word[i])) != lower[i]) return false;
    return true;
  }

  // The shape a word names, or -1.
  int ToShape(std::string_view word) {
    if (EqualsIgnoreCase(word, "soft")) return saturator::SOFT;
    if (EqualsIgnoreCase(word, "hard")) return saturator::HARD;
    if (EqualsIgnoreCase(word, "asymmetric")) return saturator::ASYMMETRIC;
    if (EqualsIgnoreCase(word, "fold")) return saturator::FOLD;
    return -1;
  }
} // namespace

#define className dSaturate

CONSTRUCT_DSP() {
  // in 0: the signal to saturate; messages
  ADD_IN_0;
  REG_SIGNAL_IN;
  REG_MESSAGE_LIST_IN;

  // in 1: the drive, a number or a signal; messages
  ADD_IN_1;
  REG_SIGNAL_IN;
  REG_FLOAT_IN(SetDrive);
  REG_INT_IN(SetDriveInt);
  REG_MESSAGE_LIST_IN;

  // in 2: the bias, a number or a signal; messages
  ADD_IN_2;
  REG_SIGNAL_IN;
  REG_FLOAT_IN(SetBias);
  REG_INT_IN(SetBiasInt);
  REG_MESSAGE_LIST_IN;

  // out 0: the saturated signal
  ADD_OUT_BUFFER;

  REG_PARM_CLEAR;
  REG_PARM_PARSE;
  ADD_PARAM(arguments);

  ADD_DESCRIPTION("Saturation, distortion or wavefolding: pushes the signal into a curve, with "
                  "hardly any of the tones out of tune that a plain waveshaper makes.");
  ADD_CATEGORY(pCategory::MATH);
  ADD_DSP_CLASS(DSP::saturator);
  INLET_DOC(0, "in",
            "The signal to saturate (unconnected reads 0). Also takes a shape by name ('soft', "
            "'hard', 'asymmetric' or 'fold'), 'drive <dB>', 'bias <x>', 'output <dB>', "
            "'oversampling 1', '2' or '4', a list of up to two numbers (drive, bias), and "
            "'clear', which forgets the signal so far.",
            "");
  INLET_DOC(1, "drive",
            "How hard the signal is pushed into the curve: a signal, read per sample, or a number "
            "used while no signal is connected. A new number is reached in 128 samples. Takes the "
            "same words as the left inlet.",
            "-24 to 48 dB");
  INLET_DOC(2, "bias",
            "Where on the curve silence is, for even harmonics: a signal, read per sample, or a "
            "number used while no signal is connected. Takes the same words as the left inlet.",
            "-2 to 2");
  OUTLET_DOC(0, "out", "The saturated signal.", "");
  PARAM_DOC_REST("shape", "soft",
                 "The shape ('soft', 'hard', 'asymmetric' or 'fold') and up to two numbers: the "
                 "drive (0) and the bias (0), e.g. '~saturate asymmetric 18 0.2'. Also the other "
                 "words of the left inlet. Later numbers and messages do not change what is "
                 "saved.",
                 "a shape, then a drive and a bias");
}

bool dSaturate::Read(std::string_view token, reader& at) {
  float number = 0.f;
  if (ReadNumericToken(token.data(), token.size(), number)) {
    std::atomic<float>* setting = at.named;
    at.named = nullptr;
    if (setting == nullptr) {
      if (at.bare == 0)
        setting = &drive;
      else if (at.bare == 1)
        setting = &bias;
      at.bare++;
    }
    if (setting == nullptr || !std::isfinite(number)) return false;
    *setting = number;
    return true;
  }
  at.named = nullptr;
  const int asShape = ToShape(token);
  if (asShape >= 0)
    shape = asShape;
  else if (token == "clear")
    clearRequested = true;
  else if (token == "drive")
    at.named = &drive;
  else if (token == "bias")
    at.named = &bias;
  else if (token == "output")
    at.named = &output;
  else if (token == "oversampling")
    at.named = &oversampling;
  else
    return false;
  return true;
}

// Control thread: a list parameter rebuilds the object, so these run on one
// no audio thread has seen. Clear runs first on every Set, parse only when
// there are arguments.
PARM_CLEAR() {
  arguments.clear();
  shape = saturator::SOFT;
  drive = 0.f;
  bias = 0.f;
  output = 0.f;
  oversampling = static_cast<float>(saturator::DEFAULT_OVERSAMPLING);
}

PARM_PARSE() {
  reader at;
  for (const std::string& token : arguments)
    if (!Read(token, at)) return;
}

FLOAT_IN(SetDrive) {
  (void)inlet;
  (void)thread;
  if (std::isfinite(value)) drive = value;
}

INT_IN(SetDriveInt) {
  (void)inlet;
  (void)thread;
  drive = static_cast<float>(value);
}

FLOAT_IN(SetBias) {
  (void)inlet;
  (void)thread;
  if (std::isfinite(value)) bias = value;
}

INT_IN(SetBiasInt) {
  (void)inlet;
  (void)thread;
  bias = static_cast<float>(value);
}

MESSAGES() {
  (void)value;
  reader at;
  std::size_t next = 0;
  std::string_view token = Token(message, 0, next);
  while (!token.empty() && Read(token, at))
    token = Token(message, next, next);
}

CALC() {
  // The DSP class holds the values to their range, and takes a number to its new value
  // in 128 samples.
  fn.shape(static_cast<saturator::SHAPE>(shape.load()));
  fn.drive(drive.load()).bias(bias.load()).output(output.load());
  const float times = oversampling.load();
  fn.oversampling(times >= 4.f ? 4 : (times >= 2.f ? 2 : 1));
  if (clearRequested.exchange(false)) fn.clear();

  // A connected signal wins over the number (issue #1036).
  const auto signal = [this](int inlet) {
    return inputs[inlet].IsConstant() ? nullptr : &inputs[inlet].Signal(0.f);
  };
  outputs[0].SendBuffer(&fn(inputs[0].Signal(0.f), signal(1), signal(2)), thread);
}

#undef className
