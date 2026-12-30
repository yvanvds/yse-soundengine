#include "dDrums.h"
#include "../pListArgs.h"
#include "../pSelector.h"

#include <algorithm>
#include <cstdio>
#include <string_view>

using namespace YSE::PATCHER;

namespace {
  // The token starting at or after `from` in `text`, walked in place so
  // nothing allocates on whichever thread delivers the message. `next` is
  // set to where the token ends. Empty when there is none.
  std::string_view Token(const std::string& text, std::size_t from, std::size_t& next) {
    const std::size_t size = text.size();
    std::size_t begin = from;
    while (begin < size && IsSelectorSeparator(text[begin]))
      begin++;
    std::size_t end = begin;
    while (end < size && !IsSelectorSeparator(text[end]))
      end++;
    next = end;
    return std::string_view(text).substr(begin, end - begin);
  }

  std::string Written(float value) {
    std::array<char, 32> digits{};
    std::snprintf(digits.data(), digits.size(), "%g", static_cast<double>(value));
    return digits.data();
  }

  std::string Range(const YSE::DSP::drumSetting& setting) {
    return Written(setting.lowest) + "-" + Written(setting.highest) + " " + setting.unit;
  }
} // namespace

// ─── what they share ──────────────────────────────────────────────────────────

#define className dDrumBase

CONSTRUCT_DSP() {}

void dDrumBase::Build(const DSP::drum& fn, const std::string& pitch, const std::string& words) {
  static_assert(DSP::drum::PITCH == 0 && DSP::drum::DECAY == 1, "the order of the settings");
  count = std::min(fn.settings(), MOST_SETTINGS);
  names = &fn.setting(0);
  for (UInt i = 0; i < count; ++i)
    settings[i] = fn.get(i);

  // in 0: hits and messages
  ADD_IN_0;
  REG_BANG_IN(Hit);
  REG_FLOAT_IN(HitFloat);
  REG_INT_IN(HitInt);
  REG_MESSAGE_WORDS_IN;

  // in 1: the pitch
  ADD_IN_1;
  REG_FLOAT_IN(SetPitch);
  REG_INT_IN(SetPitchInt);

  // in 2: the decay
  ADD_IN_2;
  REG_FLOAT_IN(SetDecay);
  REG_INT_IN(SetDecayInt);

  ADD_OUT_BUFFER;

  ADD_PARAM(settings[DSP::drum::PITCH]);
  ADD_PARAM(settings[DSP::drum::DECAY]);

  ADD_CATEGORY(pCategory::OSC);
  const DSP::drumSetting& hertz = fn.setting(DSP::drum::PITCH);
  const DSP::drumSetting& seconds = fn.setting(DSP::drum::DECAY);
  INLET_DOC(0, "hit",
            "A bang hits it, a number hits it at that velocity, at the next block. Also takes "
            "'choke', and " +
                words + ", 'dynamics' and 'variation' with one number.",
            "velocity, 0-1");
  INLET_DOC(1, "pitch", pitch, Range(hertz));
  INLET_DOC(2, "decay", "The seconds in which it falls by 60 dB.", Range(seconds));
  OUTLET_DOC(0, "out", "The sound. A hit at velocity 1 peaks at about 1.", "-1 to 1");
  PARAM_DOC("pitch", Written(hertz.initial), pitch, Range(hertz));
  PARAM_DOC("decay", Written(seconds.initial), "The seconds in which it falls by 60 dB.",
            Range(seconds));
}

BANG_IN(Hit) {
  (void)inlet;
  (void)thread;
  hit = 1.f;
}

FLOAT_IN(HitFloat) {
  (void)inlet;
  (void)thread;
  if (value > 0.f) hit = value;
}

INT_IN(HitInt) {
  (void)inlet;
  (void)thread;
  if (value > 0) hit = static_cast<float>(value);
}

FLOAT_IN(SetPitch) {
  (void)inlet;
  (void)thread;
  settings[DSP::drum::PITCH] = value;
}

INT_IN(SetPitchInt) {
  (void)inlet;
  (void)thread;
  settings[DSP::drum::PITCH] = static_cast<float>(value);
}

FLOAT_IN(SetDecay) {
  (void)inlet;
  (void)thread;
  settings[DSP::drum::DECAY] = value;
}

INT_IN(SetDecayInt) {
  (void)inlet;
  (void)thread;
  settings[DSP::drum::DECAY] = static_cast<float>(value);
}

MESSAGES() {
  (void)value;
  std::size_t next = 0;
  const std::string_view word = Token(message, 0, next);
  if (word == "choke") {
    hit = -1.f;
    return;
  }
  const std::string_view token = Token(message, next, next);
  float number = 0.f;
  if (!ReadNumericToken(token.data(), token.size(), number)) return;
  for (UInt i = 0; i < count; ++i) {
    if (word == names[i].name) {
      settings[i] = number;
      return;
    }
  }
}

CALC() {
  // The DSP class holds the values to their range.
  DSP::drum& fn = Drum();
  for (UInt i = 0; i < count; ++i)
    fn.set(i, settings[i].load());
  const float velocity = hit.exchange(0.f);
  if (velocity < 0.f)
    fn.choke();
  else
    fn.trigger(velocity);
  outputs[0].SendBuffer(&fn.process(), thread);
}

#undef className

// ─── the drums ────────────────────────────────────────────────────────────────

dKick::dKick() {
  Build(fn, "The pitch after the drop.", "'drop', 'drop_time', 'click', 'drive'");
  ADD_DESCRIPTION("A synthesized kick drum: a sine that falls in pitch, with a click at the start "
                  "and a soft clip. A bang or a number hits it.");
  ADD_DSP_CLASS(DSP::kickDrum);
}

dSnare::dSnare() {
  Build(fn, "The pitch of the skin.", "'tone', 'snap', 'snap_decay', 'brightness'");
  ADD_DESCRIPTION("A synthesized snare drum: two modes of the skin, and noise for the snares with "
                  "a decay of its own. A bang or a number hits it.");
  ADD_DSP_CLASS(DSP::snareDrum);
}

dTom::dTom() {
  Build(fn, "The pitch after the drop.", "'drop', 'noise'");
  ADD_DESCRIPTION("A synthesized tom: a sine with a small fall in pitch, a second mode of the skin "
                  "and some noise of the stick. A bang or a number hits it.");
  ADD_DSP_CLASS(DSP::tomDrum);
}

dHat::dHat() {
  Build(fn, "The pitch of the lowest of its square waves.", "'metal', 'brightness'");
  ADD_DESCRIPTION("A synthesized hi-hat: six square waves out of tune with each other and noise, "
                  "through a high pass and a band pass. Closed with a short decay, open with a "
                  "long one. A bang or a number hits it.");
  ADD_DSP_CLASS(DSP::hiHat);
}

dClap::dClap() {
  Build(fn, "The middle of the band pass that the noise goes through.", "'spread', 'bursts'");
  ADD_DESCRIPTION(
      "A synthesized hand clap: a few bursts of noise close together, of which the last "
      "one decays, through a band pass. A bang or a number hits it.");
  ADD_DSP_CLASS(DSP::handClap);
}
