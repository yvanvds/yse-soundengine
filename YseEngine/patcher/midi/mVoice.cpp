#include "mVoice.h"

#include "../pObjectList.hpp"
#include "../voiceNote.h"

#include <algorithm>

using namespace YSE::PATCHER;

// ─── .voice ───────────────────────────────────────────────────────────────────

#define className mVoice

namespace {
  // The outlets, from left to right.
  constexpr std::size_t PITCH = 0;
  constexpr std::size_t VELOCITY = 1;
  constexpr std::size_t GATE = 2;
  constexpr std::size_t PRESSURE = 3;
  constexpr std::size_t BEND = 4;
  constexpr std::size_t TIMBRE = 5;
  constexpr std::size_t SEMITONES = 6;
} // namespace

CONSTRUCT() {
  ADD_OUT_FLOAT;
  ADD_OUT_FLOAT;
  ADD_OUT_INT;
  ADD_OUT_FLOAT;
  ADD_OUT_FLOAT;
  ADD_OUT_FLOAT;
  ADD_OUT_FLOAT;

  ADD_DESCRIPTION("The note a synth plays with this patch as its voice: pitch, velocity, gate, "
                  "pressure, bend and timbre. Sends nothing in a patch that is not a synth voice.");
  ADD_CATEGORY(pCategory::MIDI);
  OUTLET_DOC(0, "pitch",
             "The MIDI note number, when the note starts and as the synth moves it in a glide or a "
             "mono mode. .mtof makes it a frequency.",
             "0-127");
  OUTLET_DOC(1, "velocity", "How hard the key was struck, when the note starts.", "0-1");
  OUTLET_DOC(2, "gate",
             "1 when the note starts and 0 when it is released, after every other value of the "
             "block. 0 and then 1 when a mono mode starts a note while another one sounds.",
             "0 or 1");
  OUTLET_DOC(3, "pressure", "The pressure on the key, when the note starts and as it changes.",
             "0-1");
  OUTLET_DOC(4, "bend",
             "The pitch wheel, when the note starts and as it moves. The patch decides how far it "
             "bends.",
             "-1 to 1");
  OUTLET_DOC(5, "timbre",
             "Controller 74, when the note starts and as it moves. On an MPE keyboard it is the "
             "place of the finger on the key, for each note apart. 0.5 until it is received.",
             "0-1");
  OUTLET_DOC(6, "semitones",
             "How far to bend the note, when it starts and as that changes. Unlike bend it follows "
             "the bend range of the synth and MPE. Add it to the pitch.",
             "-192 to 192");
}

void mVoice::SendValues(const voiceNote& note, YSE::THREAD thread) {
  const bool all = note.start || fresh_;
  fresh_ = false;
  // Right to left, as every object sends.
  static constexpr std::size_t outlet[VALUES] = {SEMITONES, TIMBRE,   BEND,
                                                 PRESSURE,  VELOCITY, PITCH};
  const float now[VALUES] = {note.semitones, note.timbre,   note.bend,
                             note.pressure,  note.velocity, note.pitch};
  for (std::size_t i = 0; i < VALUES; i++) {
    if (!all && sent_[i] == now[i]) continue;
    sent_[i] = now[i];
    const messageEventScope event;
    outputs[outlet[i]].SendFloat(now[i], thread);
  }
}

void mVoice::SendGate(bool on, bool force, YSE::THREAD thread) {
  if (!force && !freshGate_ && gate_ == on) return;
  freshGate_ = false;
  gate_ = on;
  const messageEventScope event;
  outputs[GATE].SendInt(on ? 1 : 0, thread);
}

bool mVoice::GateConnected() const {
  return !outputs[GATE].Targets().empty();
}

#undef className

// ─── .voicectl ────────────────────────────────────────────────────────────────

#define className mVoiceCtl

CONSTRUCT() {
  ADD_OUT_FLOAT;

  ADD_PARAM(number_);
  ADD_PARAM(start_);
  number_ = 1;
  start_ = -1.f;

  ADD_DESCRIPTION("One MIDI controller of the note a synth plays with this patch as its voice. "
                  "Sends nothing in a patch that is not a synth voice.");
  ADD_CATEGORY(pCategory::MIDI);
  OUTLET_DOC(0, "value", "The controller, when a note starts and as it moves.", "0-1");
  PARAM_DOC("number", "1",
            "The controller number: 1 is the modulation wheel, 11 expression. Any other number "
            "than 0-127 sends nothing.",
            "0-127");
  PARAM_DOC("start", "-1",
            "The value until the controller is received for the first time; below 0 it is 0. An "
            "expression pedal wants 1 here, or the patch is silent without one.",
            "0-1, or -1");
}

int mVoiceCtl::Number() const {
  const int number = number_.load();
  return number >= 0 && number <= 127 ? number : -1;
}

float mVoiceCtl::StartValue() const {
  const float start = start_.load();
  return start >= 0.f ? std::min(start, 1.f) : -1.f;
}

void mVoiceCtl::SendValue(const voiceNote& note, YSE::THREAD thread) {
  const int number = Number();
  if (number < 0) return;
  const float now = note.Controller(number);
  if (!note.start && sent_ == now) return;
  sent_ = now;
  const messageEventScope event;
  outputs[0].SendFloat(now, thread);
}
