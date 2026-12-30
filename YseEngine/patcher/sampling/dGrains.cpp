#include "dGrains.h"
#include <cmath>
#include <string_view>
#include "../pListArgs.h"
#include "../pSelector.h"

using namespace YSE::PATCHER;

namespace {

  constexpr std::array<std::string_view, 8> NAMES = {"speed",   "size",   "spray",  "random_pitch",
                                                     "reverse", "jitter", "window", "spread"};

  // The token starting at or after `from` in `text`, walked in place so nothing allocates
  // on whichever thread delivers the message. `next` is set to where it ends. Empty when
  // there is none.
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

  // A connected signal's first sample this block, else the inlet's number.
  float FirstSample(inlet& in, float number) {
    if (in.IsConstant()) return number;
    YSE::DSP::buffer& block = in.Signal(number);
    return block.getLength() > 0 ? block.getPtr()[0] : number;
  }

} // namespace

#define className dGrains

CONSTRUCT_DSP() {
  static_assert(NAMES.size() == WORDS, "a name for each setting");
  position = player.position();
  pitch = player.pitch();
  density = player.density();
  settings[SPEED] = player.speed();
  settings[SIZE] = player.size();
  settings[SPRAY] = player.spray();
  settings[RANDOM_PITCH] = player.randomPitch();
  settings[REVERSE] = player.reverse();
  settings[JITTER] = player.jitter();
  settings[WINDOW] = player.window();
  settings[SPREAD] = player.spread();

  ADD_IN_0;
  REG_SIGNAL_IN;
  REG_FLOAT_IN(SetPosition);
  REG_INT_IN(SetPositionInt);
  REG_MESSAGE_WORDS_IN;
  ADD_IN_1;
  REG_SIGNAL_IN;
  REG_FLOAT_IN(SetPitch);
  REG_INT_IN(SetPitchInt);
  ADD_IN_2;
  REG_SIGNAL_IN;
  REG_FLOAT_IN(SetDensity);
  REG_INT_IN(SetDensityInt);
  ADD_OUT_BUFFER;
  ADD_OUT_BUFFER;

  REG_PARM_PARSE;
  ADD_PARAM(bufferName);
  ADD_PARAM(position);
  ADD_PARAM(settings[SIZE]);
  ADD_PARAM(density);

  ADD_DESCRIPTION("Plays a named sample buffer as a cloud of short grains: hold one moment of a "
                  "sound, crawl through it without changing its pitch, or scatter it.");
  ADD_CATEGORY(pCategory::SAMPLING);
  ADD_DSP_CLASS(DSP::grainPlayer);
  INLET_DOC(0, "position",
            "Where in the buffer grains begin: 0 is its start and 1 its end. A connected signal "
            "sets it once per block, from the block's first sample. Also takes 'speed' (how fast "
            "the position moves, 1 is the normal speed), 'size' (of a grain, in ms), 'spray' "
            "(how far from the position a grain may begin, in ms), 'random_pitch' (in "
            "semitones), 'reverse' (the share that plays backward), 'jitter' (0 is a steady "
            "stream, 1 a random one), 'window' (0 is almost square, 1 a bell) and 'spread' (over "
            "the outlets), each with one number, 'clear' (drop all grains) and 'set <name>' "
            "(another buffer, from a later block). None of them is saved.",
            "0-1");
  INLET_DOC(1, "pitch",
            "Semitones above the pitch of the recording. A connected signal sets it once per "
            "block, from the block's first sample.",
            "-120 to 120");
  INLET_DOC(2, "density",
            "How many grains start in a second; 0 starts none. A connected signal sets it once "
            "per block, from the block's first sample.",
            "0-1000");
  OUTLET_DOC(0, "left", "The left side of the cloud: buffer channel 1.", "any float");
  OUTLET_DOC(1, "right",
             "The right side of the cloud: buffer channel 2, or channel 1 of a mono buffer.",
             "any float");
  PARAM_DOC("name", "", "The buffer to play. A set message does not change what is saved.",
            "buffer name");
  PARAM_DOC("position", "0", "Where in the buffer grains begin: 0 is its start and 1 its end.",
            "0-1");
  PARAM_DOC("size", "100", "The length of a grain, in ms.", "5-1000");
  PARAM_DOC("density", "30", "How many grains start in a second; 0 starts none.", "0-1000");
}

void dGrains::SetParent(pObject* newParent) {
  pObject::SetParent(newParent);
  // The scheduler `set` goes through, built here so a message on the audio thread finds it.
  EnableFileIO();
}

// Control thread, on an object that no audio thread has seen: the name is a string
// parameter, so a change of argument rebuilds the object.
PARM_PARSE() {
  binding.Bind(*this, bufferName);
  moved = true;
}

FLOAT_IN(SetPosition) {
  (void)inlet;
  (void)thread;
  if (std::isnan(value)) return;
  position = value;
  moved = true; // after the position, so that the block that sees it has the new one
}

INT_IN(SetPositionInt) {
  SetPosition(static_cast<float>(value), inlet, thread);
}

FLOAT_IN(SetPitch) {
  (void)inlet;
  (void)thread;
  pitch = value;
}

INT_IN(SetPitchInt) {
  SetPitch(static_cast<float>(value), inlet, thread);
}

FLOAT_IN(SetDensity) {
  (void)inlet;
  (void)thread;
  density = value;
}

INT_IN(SetDensityInt) {
  SetDensity(static_cast<float>(value), inlet, thread);
}

MESSAGES() {
  (void)value;
  if (binding.HandleSet(*this, message)) return;
  std::size_t next = 0;
  const std::string_view word = Token(message, 0, next);
  if (word == "clear") {
    cleared = true;
    return;
  }
  const std::string_view token = Token(message, next, next);
  float number = 0.f;
  if (!ReadNumericToken(token.data(), token.size(), number)) return;
  for (std::size_t i = 0; i < WORDS; ++i) {
    if (word == NAMES[i]) {
      settings[i] = number;
      return;
    }
  }
}

CALC() {
  binding.Take(*this); // a `set` waiting since the last block
  const DSP::sampleView view = binding.Current().pin();

  // The DSP class holds the values to their range.
  if (cleared.exchange(false)) player.clear();
  if (!inputs[0].IsConstant())
    player.position(FirstSample(inputs[0], position));
  else if (moved.exchange(false))
    player.position(position);
  player.pitch(FirstSample(inputs[1], pitch))
      .density(FirstSample(inputs[2], density))
      .speed(settings[SPEED])
      .size(settings[SIZE])
      .spray(settings[SPRAY])
      .randomPitch(settings[RANDOM_PITCH])
      .reverse(settings[REVERSE])
      .jitter(settings[JITTER])
      .window(settings[WINDOW])
      .spread(settings[SPREAD]);

  player(view);
  outputs[0].SendBuffer(&player.out(0), thread);
  outputs[1].SendBuffer(&player.out(1), thread);
}

#undef className
