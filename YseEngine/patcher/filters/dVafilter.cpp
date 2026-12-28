#include "dVafilter.h"
#include "../pListArgs.h"
#include "../pSelector.h"

#include <cctype>
#include <cmath>

using namespace YSE::PATCHER;
using YSE::DSP::analogFilter;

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

  // The model a word names, or -1.
  int ToModel(std::string_view word) {
    if (EqualsIgnoreCase(word, "transistor")) return analogFilter::TRANSISTOR_LADDER;
    if (EqualsIgnoreCase(word, "diode")) return analogFilter::DIODE_LADDER;
    if (EqualsIgnoreCase(word, "sallenkey")) return analogFilter::SALLEN_KEY;
    if (EqualsIgnoreCase(word, "statevariable")) return analogFilter::STATE_VARIABLE;
    return -1;
  }

  // The mode a word names, or -1. A plain low-pass is the steepest one the model has.
  int ToMode(std::string_view word) {
    if (EqualsIgnoreCase(word, "lowpass24")) return analogFilter::LOWPASS_24;
    if (EqualsIgnoreCase(word, "lowpass12")) return analogFilter::LOWPASS_12;
    if (EqualsIgnoreCase(word, "lowpass")) return analogFilter::LOWPASS_24;
    if (EqualsIgnoreCase(word, "bandpass")) return analogFilter::BANDPASS;
    if (EqualsIgnoreCase(word, "highpass")) return analogFilter::HIGHPASS;
    if (EqualsIgnoreCase(word, "notch")) return analogFilter::NOTCH;
    return -1;
  }
} // namespace

#define className dVafilter

CONSTRUCT_DSP() {
  // in 0: the signal to filter; messages
  ADD_IN_0;
  REG_SIGNAL_IN;
  REG_MESSAGE_LIST_IN;

  // in 1: the cutoff, a number or a signal; messages
  ADD_IN_1;
  REG_SIGNAL_IN;
  REG_FLOAT_IN(SetCutoff);
  REG_INT_IN(SetCutoffInt);
  REG_MESSAGE_LIST_IN;

  // in 2: the resonance, a number or a signal; messages
  ADD_IN_2;
  REG_SIGNAL_IN;
  REG_FLOAT_IN(SetResonance);
  REG_INT_IN(SetResonanceInt);
  REG_MESSAGE_LIST_IN;

  // in 3: the drive, a number or a signal; messages
  ADD_IN_3;
  REG_SIGNAL_IN;
  REG_FLOAT_IN(SetDrive);
  REG_INT_IN(SetDriveInt);
  REG_MESSAGE_LIST_IN;

  // out 0: the filtered signal
  ADD_OUT_BUFFER;

  REG_PARM_CLEAR;
  REG_PARM_PARSE;
  ADD_PARAM(arguments);

  ADD_DESCRIPTION("A resonant filter that behaves like an analog circuit: a transistor ladder, a "
                  "diode ladder, a Sallen-Key or a state variable filter. It saturates when it is "
                  "driven, and at full resonance it sings by itself.");
  ADD_CATEGORY(pCategory::FILTER);
  ADD_DSP_CLASS(DSP::analogFilter);
  INLET_DOC(0, "in",
            "The signal to filter (unconnected reads 0). Also takes a model and a mode by name, "
            "'cutoff <Hz>', 'resonance <x>', 'drive <dB>', 'makeup 0' or '1', 'oversampling 1', "
            "'2' or '4', a list of up to three numbers (cutoff, resonance, drive), and 'clear', "
            "which sets the filter state to 0.",
            "");
  INLET_DOC(1, "cutoff",
            "The cutoff, which is where it resonates: a signal, read per sample, or a number used "
            "while no signal is connected. A new number is reached in 128 samples. Takes the same "
            "words as the left inlet.",
            "20-20000 Hz");
  INLET_DOC(2, "resonance",
            "The resonance: a signal, read per sample, or a number used while no signal is "
            "connected. At 1 the filter sings at the cutoff. Takes the same words as the left "
            "inlet.",
            "0-1");
  INLET_DOC(3, "drive",
            "How hard the input is pushed into the filter: a signal, read per sample, or a number "
            "used while no signal is connected. Takes the same words as the left inlet.",
            "-24 to 48 dB");
  OUTLET_DOC(0, "out", "The filtered signal.", "");
  PARAM_DOC_REST("model", "transistor lowpass24",
                 "The model ('transistor', 'diode', 'sallenkey' or 'statevariable'), the mode "
                 "('lowpass24', 'lowpass12', 'lowpass', 'bandpass', 'highpass' or 'notch'), and up "
                 "to three numbers: the cutoff (1000), the resonance (0) and the drive (0), e.g. "
                 "'~vafilter diode lowpass24 800 0.7 12'. Also the other words of the left inlet. "
                 "Later numbers and messages do not change what is saved.",
                 "a model, a mode, then a cutoff, a resonance and a drive");
}

bool dVafilter::Read(std::string_view token, reader& at) {
  float number = 0.f;
  if (ReadNumericToken(token.data(), token.size(), number)) {
    std::atomic<float>* setting = at.named;
    at.named = nullptr;
    if (setting == nullptr) {
      switch (at.bare++) {
      case 0:
        setting = &cutoff;
        break;
      case 1:
        setting = &resonance;
        break;
      case 2:
        setting = &drive;
        break;
      default:
        break;
      }
    }
    if (setting == nullptr || !std::isfinite(number)) return false;
    *setting = number;
    return true;
  }
  at.named = nullptr;
  const int asModel = ToModel(token);
  const int asMode = ToMode(token);
  if (asModel >= 0)
    model = asModel;
  else if (asMode >= 0)
    mode = asMode;
  else if (token == "clear")
    clearRequested = true;
  else if (token == "cutoff")
    at.named = &cutoff;
  else if (token == "resonance")
    at.named = &resonance;
  else if (token == "drive")
    at.named = &drive;
  else if (token == "makeup")
    at.named = &makeup;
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
  model = analogFilter::TRANSISTOR_LADDER;
  mode = analogFilter::LOWPASS_24;
  cutoff = 1000.f;
  resonance = 0.f;
  drive = 0.f;
  makeup = 0.f;
  oversampling = static_cast<float>(analogFilter::DEFAULT_OVERSAMPLING);
}

PARM_PARSE() {
  reader at;
  for (const std::string& token : arguments)
    if (!Read(token, at)) return;
}

FLOAT_IN(SetCutoff) {
  (void)inlet;
  (void)thread;
  if (std::isfinite(value)) cutoff = value;
}

INT_IN(SetCutoffInt) {
  (void)inlet;
  (void)thread;
  cutoff = static_cast<float>(value);
}

FLOAT_IN(SetResonance) {
  (void)inlet;
  (void)thread;
  if (std::isfinite(value)) resonance = value;
}

INT_IN(SetResonanceInt) {
  (void)inlet;
  (void)thread;
  resonance = static_cast<float>(value);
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

MESSAGES() {
  (void)value;
  reader at;
  std::size_t next = 0;
  std::string_view token = Token(message, 0, next);
  while (!token.empty() && Read(token, at))
    token = Token(message, next, next);
}

CALC() {
  const auto wantedModel = static_cast<analogFilter::MODEL>(model.load());
  auto wantedMode = static_cast<analogFilter::MODE>(mode.load());
  if (!analogFilter::Has(wantedModel, wantedMode))
    wantedMode = analogFilter::Has(wantedModel, analogFilter::LOWPASS_24)
                     ? analogFilter::LOWPASS_24
                     : analogFilter::LOWPASS_12;
  fn.model(wantedModel).mode(wantedMode);
  // The DSP class holds the values to their range, and takes a number to its new value
  // in a straight line.
  fn.cutoff(cutoff.load()).resonance(resonance.load()).drive(drive.load());
  fn.makeup(makeup.load() > 0.f);
  const float times = oversampling.load();
  fn.oversampling(times >= 4.f ? 4 : (times >= 2.f ? 2 : 1));
  if (clearRequested.exchange(false)) fn.clear();

  // A connected signal wins over the number (issue #1036).
  const auto signal = [this](int inlet) {
    return inputs[inlet].IsConstant() ? nullptr : &inputs[inlet].Signal(0.f);
  };
  outputs[0].SendBuffer(&fn(inputs[0].Signal(0.f), signal(1), signal(2), signal(3)), thread);
}

#undef className
