// Voice instancing (issue #1040): `~poly`, `.in`, `.out`, `~in`, `~out`,
// `~thispoly`. See dPoly.h. Making the voices (copying and wiring the
// template) and compiling their render is the patcher's work
// (patcherImplementation::SyncPolyVoicesUnlocked, BuildRenderOrder); what is
// here is the per-block render of the voices, the routing of messages to
// them, and the boundary objects.
#include "dPoly.h"

#include <algorithm>
#include <cstring>
#include <iterator>
#include <string_view>
#include "../inlet.h"
#include "../pListArgs.h"
#include "../pSelector.h"
#include "../math/gExprEval.h"
#include "../patcherImplementation.h"

using namespace YSE::PATCHER;

namespace {
  int Clamp(int value, int lowest, int highest) {
    return value < lowest ? lowest : (value > highest ? highest : value);
  }

  // The token starting at or after `from`, walked in place so nothing
  // allocates on whichever thread delivers the message; `next` is where it
  // ends.
  std::string_view Token(const std::string& text, std::size_t from, std::size_t& next) {
    const char* chars = text.c_str();
    const std::size_t length = text.size();
    std::size_t begin = from;
    while (begin < length && IsSelectorSeparator(chars[begin]))
      begin++;
    std::size_t end = begin;
    while (end < length && !IsSelectorSeparator(chars[end]))
      end++;
    next = end;
    return std::string_view(chars + begin, end - begin);
  }

  // The token at or after `from` as a number; false when there is none.
  bool Number(const std::string& text, std::size_t from, std::size_t& next, float& value) {
    const std::string_view token = Token(text, from, next);
    return !token.empty() && ReadNumericToken(token.data(), token.size(), value);
  }

  std::size_t SkipSeparators(const std::string& text, std::size_t from) {
    while (from < text.size() && IsSelectorSeparator(text[from]))
      from++;
    return from;
  }

  // Up to `most` numbers from `from`, as ints, into `out`; how many there
  // were. Stops at the first token that is not a number.
  int Numbers(const std::string& text, std::size_t from, int* out, int most) {
    int given = 0;
    float value = 0.f;
    while (given < most && Number(text, from, from, value)) {
      out[given++] = ExprToInt(value);
    }
    return given;
  }

  // The MIDI wire format (issue #756), spelled locally as the midi/ objects
  // spell it.
  constexpr int kStatusMask = 0xF0;
  constexpr int kChannelMask = 0x0F;
  constexpr int kNoteOff = 0x80;
  constexpr int kNoteOn = 0x90;
  constexpr int kPolyPressure = 0xA0;
  constexpr int kProgramChange = 0xC0;
  constexpr int kChannelPressure = 0xD0;
  constexpr int kFirstSystem = 0xF0;

  // Data bytes after a channel status byte: one for program change and
  // channel pressure, two for the rest.
  int DataBytes(int status) {
    const int type = status & kStatusMask;
    return (type == kProgramChange || type == kChannelPressure) ? 1 : 2;
  }

  bool ChannelStatus(int status) {
    return status >= kNoteOff && status < kFirstSystem;
  }

  int Data7(int value) {
    return Clamp(value, 0, 127);
  }

  // What `messageTurns::Owe` gets, when the queue is full.
  constexpr unsigned kOwedOffs = 1u << 0;
  constexpr unsigned kOwedAll = 1u << 1;
  constexpr unsigned kOwedSteal = 1u << 2;
} // namespace

// ─── ~poly ────────────────────────────────────────────────────────────────────

#define className dPoly

CONSTRUCT_DSP() {
  busy = std::make_unique<std::atomic<bool>[]>(MAX_VOICES);
  pending = std::make_unique<std::atomic<bool>[]>(MAX_VOICES);
  excluded = std::make_unique<std::atomic<bool>[]>(MAX_VOICES);
  bypassed = std::make_unique<std::atomic<bool>[]>(MAX_VOICES);
  automute = std::make_unique<std::atomic<bool>[]>(MAX_VOICES);
  for (int v = 0; v < MAX_VOICES; v++) {
    busy[v].store(false);
    pending[v].store(false);
    excluded[v].store(false);
    bypassed[v].store(false);
    automute[v].store(false);
    noteChannel[v] = -1;
  }
  scratch.reserve(MAX_MESSAGE);

  REG_PARM_CLEAR;
  REG_PARM_PARSE;
  ADD_PARAM(name);
  ADD_PARAM(voiceCount);
  ADD_PARAM(ins);
  ADD_PARAM(outs);
  ADD_PARAM(messages);
  ADD_PARAM(stealArgument);
  Configure();

  ADD_DESCRIPTION("Plays several copies of the subpatch inside it, voices that notes and messages "
                  "are allocated to; their ~out signals are summed on the outlets.");
  ADD_CATEGORY(pCategory::ENCAPSULATION);
  ADD_DSP_CLASS(DSP::voiceAllocator);
  PARAM_DOC("name", "",
            "A name for the subpatch, for a host to show. The engine does not read it; the "
            "contents are placed inside with SetContainer.",
            "");
  PARAM_DOC("voices", "1",
            "How many copies of the subpatch play. Changing it rebuilds them; the voices message "
            "changes the count while it plays.",
            "1-128");
  PARAM_DOC("inlets", "1",
            "How many inlets: inlet N is the signal of the ~in N objects and the messages of the "
            ".in N objects inside.",
            "0-16");
  PARAM_DOC("outlets", "1",
            "How many signal outlets: outlet N is the sum over the voices of the ~out N objects "
            "inside.",
            "0-16");
  PARAM_DOC("messages", "0",
            "How many message outlets, after the signal outlets: what the .out objects inside "
            "send. The last outlet always sends the number of the voice that sent.",
            "0-16");
  PARAM_DOC("steal", "0",
            "0: a note, midinote or midievent note-on with no free voice is dropped. Any other "
            "value: it goes to the voice started longest ago. The steal message changes it.",
            "0 or non-zero");
}

// Control thread, on an object no audio thread has seen yet: every change of
// argument is a rebuild, so the pins come from the arguments here, before
// anything is wired, as ~pfft's do.
void dPoly::Configure() {
  voiceCount = Clamp(voiceCount, 1, MAX_VOICES);
  const int inCount = Clamp(ins, 0, MAX_PINS);
  const int outCount = Clamp(outs, 0, MAX_PINS);
  const int messageCount = Clamp(messages, 0, MAX_PINS);
  pool.voices(voiceCount).steal(stealArgument != 0);
  wanted.store(voiceCount, std::memory_order_release);
  live.store(voiceCount, std::memory_order_release);

  inputs.clear();
  for (int i = 0; i < inCount; i++) {
    inputs.emplace_back(this, false, i);
    REG_SIGNAL_IN;
    REG_BANG_IN(SetBang);
    REG_INT_IN(SetInt);
    REG_FLOAT_IN(SetFloat);
    REG_LIST_IN(SetList);
    inputs.back().SetDoc(i == 0 ? "in 0" : "in",
                         "A signal for the ~in objects with this index inside, and messages for "
                         "the .in objects with this index: to the target voice, or routed by "
                         "note, midinote, setvalue; midievent and mpeevent for .polymidiin. Also "
                         "target, mute, steal, allnotesoff, list, voices, busymap, mutemap, "
                         "exclude, bypass.",
                         "");
  }
  results.clear();
  outputs.clear();
  for (int o = 0; o < outCount; o++) {
    results.push_back(std::make_unique<DSP::buffer>(STANDARD_BUFFERSIZE));
    *results.back() = 0.f;
    ADD_OUT_BUFFER;
    outputs.back().SetDoc("out", "The sum over every voice of the ~out objects with this index.",
                          "");
  }
  for (int m = 0; m < messageCount; m++) {
    ADD_OUT_ANY;
    outputs.back().SetDoc("message", "What the .out objects with this index inside send.", "");
  }
  ADD_OUT_INT;
  outputs.back().SetDoc(
      "voice", "The number of the voice whose .out sends, before the message itself.", "1-128");
}

PARM_CLEAR() {
  name.clear();
  voiceCount = 1;
  ins = 1;
  outs = 1;
  messages = 0;
  stealArgument = 0;
  Configure();
}

PARM_PARSE() {
  Configure();
}

bool dPoly::Busy(int voice) const {
  if (voice < 1 || voice > MAX_VOICES) return false;
  return busy[voice - 1].load(std::memory_order_acquire);
}

void dPoly::SetBusy(int voice, bool on) {
  if (voice < 1 || voice > MAX_VOICES) return;
  busy[voice - 1].store(on, std::memory_order_release);
}

bool dPoly::Available(int voice) const {
  return !busy[voice].load(std::memory_order_acquire) &&
         !pending[voice].load(std::memory_order_acquire);
}

bool dPoly::Excluded(int voice) const {
  if (voice < 1 || voice > MAX_VOICES) return false;
  return excluded[voice - 1].load(std::memory_order_acquire);
}

bool dPoly::Bypassed(int voice) const {
  if (voice < 1 || voice > MAX_VOICES) return false;
  return bypassed[voice - 1].load(std::memory_order_acquire);
}

bool dPoly::AutoMute(int voice) const {
  if (voice < 1 || voice > MAX_VOICES) return false;
  return automute[voice - 1].load(std::memory_order_acquire);
}

void dPoly::SetAutoMute(int voice, bool on) {
  if (voice < 1 || voice > MAX_VOICES) return;
  automute[voice - 1].store(on, std::memory_order_release);
}

void dPoly::MuteVoice(int voice, bool on, YSE::THREAD thread) {
  const graphReadScope scope(this);
  const GraphState* g = scope.Graph();
  const GraphState::polyDomain* d = g != nullptr ? g->Poly(this) : nullptr;
  if (d != nullptr) Mute(*d, voice, on, thread);
}

void dPoly::SetFlag(std::atomic<bool>* flags, int voice, bool on) {
  const int count = Voices();
  if (voice < 0 || voice > count) return;
  for (int v = voice == 0 ? 0 : voice - 1; v < (voice == 0 ? count : voice); v++) {
    flags[v].store(on, std::memory_order_release);
  }
}

void dPoly::Start(const GraphState::polyDomain& d, int voice, YSE::THREAD thread) {
  // An automuted voice is muted while not busy; it is unmuted here, before
  // the note reaches it, so it runs the block its ~thispoly says busy in.
  if (!automute[voice - 1].load(std::memory_order_acquire)) return;
  for (const GraphState::polyVoiceDomain& v : d.voices) {
    auto* root = static_cast<polyVoice*>(v.root);
    if (root->Number() == voice && root->Muted()) Mute(d, voice, false, thread);
  }
}

// Control side, under the patcher's mutex, before the publish that adds the
// voices: nothing renders them yet, and the allocator's size (under the
// guard) is still at most the old count, so no note is put in them either.
void dPoly::ClearVoices(int from, int to) {
  for (int v = std::max(from, 0); v < std::min(to, MAX_VOICES); v++) {
    busy[v].store(false, std::memory_order_release);
    pending[v].store(false, std::memory_order_release);
    excluded[v].store(false, std::memory_order_release);
    bypassed[v].store(false, std::memory_order_release);
    automute[v].store(false, std::memory_order_release);
  }
}

void dPoly::PublishVoices(int count) {
  live.store(count, std::memory_order_release);
  int t = target.load(std::memory_order_relaxed);
  while (t > count && !target.compare_exchange_weak(t, count, std::memory_order_relaxed)) {}
}

int dPoly::PitchOfVoice(int voice) const {
  return pool.pitch(voice - 1);
}

// The allocator follows the published voice count (issue #1294). Voices that are
// gone take their notes with them; added ones start free.
void dPoly::Follow() {
  const int count = live.load(std::memory_order_acquire);
  if (pool.voices() == count) return;
  for (int v = count; v < pool.voices(); v++) {
    pool.release(v);
    noteChannel[v] = -1;
  }
  pool.voices(count);
}

void dPoly::Take(const Word& word, const std::string& text, std::size_t from, YSE::THREAD thread) {
  if (turns.Nested()) {
    // Sent back here by a voice, while the allocator is in use.
    dropped.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  if (turns.Enter()) {
    Do(word, text, from, thread);
    turns.Leave(*this, thread);
    return;
  }

  // Another thread is busy here. Never waited for: this can be the audio thread.
  bool placed = false;
  const std::size_t length = text.size() - std::min(from, text.size());
  if (length <= MAX_MESSAGE && !turns.Owing()) {
    Message message;
    message.word = word;
    message.length = static_cast<std::uint16_t>(length);
    std::copy_n(text.data() + (text.size() - length), length, message.text);
    placed = turns.Push(message);
  }
  if (!placed) {
    const bool noteOff = !word.on && (word.kind == Word::KIND::MIDINOTE ||
                                      (word.kind == Word::KIND::MIDIEVENT &&
                                       (word.event.data[0] & kStatusMask) != kPolyPressure));
    if (noteOff && word.number >= 0 && word.number < owedOffs::KEYS) {
      offInlets[static_cast<std::size_t>(word.number)].store(word.inlet, std::memory_order_relaxed);
      offs.Add(word.number);
      turns.Owe(kOwedOffs);
    } else if (noteOff || word.kind == Word::KIND::ALLNOTESOFF) {
      owedInlet.store(word.inlet, std::memory_order_relaxed);
      turns.Owe(kOwedAll);
    } else if (word.kind == Word::KIND::STEAL) {
      owedSteal.store(word.number != 0, std::memory_order_relaxed);
      turns.Owe(kOwedSteal);
    } else {
      dropped.fetch_add(1, std::memory_order_relaxed);
    }
  }
  turns.Settle(*this, thread);
}

void dPoly::Carry(const Message& message, YSE::THREAD thread) {
  scratch.assign(message.text, message.length);
  Do(message.word, scratch, 0, thread);
}

void dPoly::CatchUp(unsigned owed, YSE::THREAD thread) {
  Follow();
  if ((owed & kOwedSteal) != 0) pool.steal(owedSteal.load(std::memory_order_relaxed));
  if ((owed & kOwedOffs) != 0) {
    const graphReadScope scope(this);
    const GraphState* g = scope.Graph();
    const GraphState::polyDomain* d = g != nullptr ? g->Poly(this) : nullptr;
    offs.Send(turns, kOwedOffs, [&](int key) {
      const int v = pool.noteOff(key);
      if (v == DSP::voiceAllocator::NO_VOICE || d == nullptr) return;
      EndNote(*d, v, key, offInlets[static_cast<std::size_t>(key)].load(std::memory_order_relaxed),
              thread);
    });
  }
  if ((owed & kOwedAll) != 0) {
    Word all;
    all.kind = Word::KIND::ALLNOTESOFF;
    all.inlet = owedInlet.load(std::memory_order_relaxed);
    Do(all, scratch, 0, thread);
  }
}

void dPoly::EndNote(const GraphState::polyDomain& d, int voice, int pitch, int inlet,
                    YSE::THREAD thread) {
  const int channel = noteChannel[voice];
  noteChannel[voice] = -1;
  if (channel >= 0) {
    // A midievent note: a note-off on its channel, to .polymidiin.
    voiceEvent event;
    event.kind = voiceEvent::KIND::MIDI;
    event.count = 3;
    event.data[0] = kNoteOff | channel;
    event.data[1] = pitch;
    event.data[2] = 0;
    DeliverEvent(d, voice + 1, event, thread);
    return;
  }
  char digits[FORMAT_INT_WIDTH];
  const std::size_t written = WriteInt(pitch, digits);
  scratch.assign(digits, written);
  scratch.append(" 0");
  DeliverPart(d, voice + 1, inlet, scratch, 0, thread);
}

void dPoly::DeliverPart(const GraphState::polyDomain& d, int voice, int inlet,
                        const std::string& text, std::size_t from, YSE::THREAD thread) {
  for (const GraphState::polyVoiceDomain& v : d.voices) {
    if (voice != 0 && static_cast<polyVoice*>(v.root)->Number() != voice) continue;
    for (pObject* object : v.messageInputs) {
      auto* in = static_cast<gVoiceIn*>(object);
      if (in->Index() == inlet) in->Send(text, from, thread);
    }
  }
}

void dPoly::Mute(const GraphState::polyDomain& d, int voice, bool on, YSE::THREAD thread) {
  voiceEvent event;
  event.kind = voiceEvent::KIND::MUTE;
  event.count = 1;
  event.data[0] = on ? 1 : 0;
  for (const GraphState::polyVoiceDomain& v : d.voices) {
    auto* root = static_cast<polyVoice*>(v.root);
    if (voice != 0 && root->Number() != voice) continue;
    root->SetMute(on);
    for (pObject* sink : v.sinks) {
      sink->DeliverVoiceEvent(event, thread);
    }
  }
}

void dPoly::DeliverEvent(const GraphState::polyDomain& d, int voice, const voiceEvent& event,
                         YSE::THREAD thread) {
  for (const GraphState::polyVoiceDomain& v : d.voices) {
    if (voice != 0 && static_cast<polyVoice*>(v.root)->Number() != voice) continue;
    for (pObject* sink : v.sinks) {
      sink->DeliverVoiceEvent(event, thread);
    }
  }
}

// `midievent <status> <data> [<data>] [<detune>]` (issue #756): allocated by
// key like `midinote`, for the voices' .polymidiin. Notes touch the allocator,
// so they are under the guard, as `midinote` is; the rest go to the target.
void dPoly::MidiEvent(const GraphState::polyDomain& d, const std::string& text, std::size_t rest,
                      YSE::THREAD thread) {
  int n[3] = {};
  const int given = Numbers(text, rest, n, 3);
  if (given < 2 || !ChannelStatus(n[0])) return;
  const int status = n[0];
  const int bytes = 1 + DataBytes(status);
  if (given < bytes) return;

  voiceEvent event;
  event.kind = voiceEvent::KIND::MIDI;
  event.count = bytes;
  event.data[0] = status;
  event.data[1] = Data7(n[1]);
  if (bytes == 3) event.data[2] = Data7(n[2]);

  const int type = status & kStatusMask;
  if (type == kNoteOn || type == kNoteOff || type == kPolyPressure) {
    Word word;
    word.kind = Word::KIND::MIDIEVENT;
    word.number = event.data[1];
    word.on = type == kNoteOn && event.data[2] > 0;
    word.event = event;
    Take(word, text, text.size(), thread);
    return;
  }
  const int t = Target();
  if (t >= 0) DeliverEvent(d, t, event, thread);
}

// `mpeevent <master> <zone> <voice> <channel> <status> <data> [<data>]`
// (issue #756): straight to the voice the event names, Max's `mpemode 1`.
// Nothing shared is written, so no guard.
void dPoly::MpeEvent(const GraphState::polyDomain& d, const std::string& text, std::size_t rest,
                     YSE::THREAD thread) {
  int n[7] = {};
  const int given = Numbers(text, rest, n, 7);
  if (given < 6 || !ChannelStatus(n[4])) return;
  // The channel field decides the status byte's channel, so a message number
  // given without one (144 for every note-on) means the same as one with it.
  const int channel = n[3];
  const int status =
      (channel >= 1 && channel <= 16) ? ((n[4] & kStatusMask) | (channel - 1)) : n[4];
  const int count = 5 + DataBytes(status);
  if (given < count) return;

  const int voice = n[2];
  if (voice == 0 || voice > Voices()) return;

  voiceEvent event;
  event.kind = voiceEvent::KIND::MPE;
  event.count = count;
  for (int k = 0; k < 4; k++)
    event.data[k] = n[k];
  event.data[3] = (status & kChannelMask) + 1;
  event.data[4] = status;
  for (int k = 5; k < count; k++)
    event.data[k] = Data7(n[k]);
  DeliverEvent(d, voice < 0 ? 0 : voice, event, thread);
}

// `busymap` / `mutemap` (issue #1294): one 0 or 1 per voice of the snapshot,
// from voice 1, built in the scratch string (reserved at construction, far
// longer than 128 voices' "1 "), so nothing allocates. Under the guard.
void dPoly::Map(const GraphState::polyDomain& d, bool mute, int outlet, YSE::THREAD thread) {
  if (outlet < 0 || outlet >= MessageOutlets()) return;
  scratch.clear();
  for (const GraphState::polyVoiceDomain& v : d.voices) {
    const auto* root = static_cast<const polyVoice*>(v.root);
    const int n = root->Number() - 1;
    const bool on = mute ? root->Muted() : !Available(n);
    if (!scratch.empty()) scratch.push_back(' ');
    scratch.push_back(on ? '1' : '0');
  }
  outputs[static_cast<std::size_t>(SignalOutlets()) + static_cast<std::size_t>(outlet)].SendList(
      scratch, thread);
}

// The routing words (issue #1040). `rest` is where the text after `word`
// starts. The words that touch the allocator or the scratch string are read
// here and carried out by Do, under the guard.
bool dPoly::Route(std::string_view word, const std::string& text, std::size_t rest, int inlet,
                  YSE::THREAD thread) {
  const graphReadScope scope(this);
  const GraphState* g = scope.Graph();
  const GraphState::polyDomain* d = g != nullptr ? g->Poly(this) : nullptr;
  std::size_t next = rest;
  float a = 0.f;
  float b = 0.f;

  if (word == "target") {
    if (!Number(text, rest, next, a)) return true;
    const int n = ExprToInt(a);
    // Max: a number above the voice count is the highest voice.
    target.store(n < 0 ? -1 : std::min(n, Voices()), std::memory_order_relaxed);
    return true;
  }
  if (word == "voices") {
    // Built on the control side, as a ~send's `set` is applied: the voices
    // are copies the patcher makes under its mutex (issue #1294).
    if (!Number(text, rest, next, a)) return true;
    wanted.store(Clamp(ExprToInt(a), 1, MAX_VOICES), std::memory_order_release);
    if (Parent() != nullptr) static_cast<patcherImplementation*>(Parent())->RequestSignalBusSync();
    return true;
  }
  if (word == "exclude" || word == "bypass") {
    if (!Number(text, rest, next, a)) return true;
    if (!Number(text, next, next, b)) b = 1.f;
    SetFlag(word == "exclude" ? excluded.get() : bypassed.get(), ExprToInt(a), b != 0.f);
    return true;
  }
  Word job;
  job.inlet = inlet;
  if (word == "busymap" || word == "mutemap") {
    if (!Number(text, rest, next, a)) a = 0.f;
    if (d == nullptr) return true;
    job.kind = word == "mutemap" ? Word::KIND::MUTEMAP : Word::KIND::BUSYMAP;
    job.number = ExprToInt(a);
    Take(job, text, text.size(), thread);
    return true;
  }
  if (word == "mute") {
    if (!Number(text, rest, next, a)) return true;
    if (!Number(text, next, next, b)) b = 1.f;
    if (d != nullptr) Mute(*d, ExprToInt(a), b != 0.f, thread);
    return true;
  }
  if (word == "steal") {
    if (!Number(text, rest, next, a)) a = 1.f;
    job.kind = Word::KIND::STEAL;
    job.number = a != 0.f ? 1 : 0;
    Take(job, text, text.size(), thread);
    return true;
  }
  if (word == "note") {
    if (d == nullptr) return true;
    job.kind = Word::KIND::NOTE;
    Take(job, text, SkipSeparators(text, rest), thread);
    return true;
  }
  if (word == "midinote") {
    if (!Number(text, rest, next, a) || !Number(text, next, next, b)) return true;
    if (d == nullptr) return true;
    job.kind = Word::KIND::MIDINOTE;
    job.number = ExprToInt(a);
    job.on = ExprToInt(b) > 0;
    Take(job, text, SkipSeparators(text, rest), thread);
    return true;
  }
  if (word == "allnotesoff") {
    if (d == nullptr) return true;
    job.kind = Word::KIND::ALLNOTESOFF;
    Take(job, text, text.size(), thread);
    return true;
  }
  if (word == "midievent") {
    if (d != nullptr) MidiEvent(*d, text, rest, thread);
    return true;
  }
  if (word == "mpeevent") {
    if (d != nullptr) MpeEvent(*d, text, rest, thread);
    return true;
  }
  if (word == "setvalue") {
    if (!Number(text, rest, next, a)) return true;
    job.number = ExprToInt(a);
    if (d == nullptr || job.number < 0) return true;
    Take(job, text, SkipSeparators(text, next), thread);
    return true;
  }
  if (word == "list") {
    job.number = Target();
    if (d == nullptr || job.number < 0) return true;
    Take(job, text, SkipSeparators(text, rest), thread);
    return true;
  }
  return false;
}

// Under the guard. The graph of this block and this thread: a word that waited
// came in with another one.
void dPoly::Do(const Word& word, const std::string& text, std::size_t from, YSE::THREAD thread) {
  Follow();
  if (word.kind == Word::KIND::STEAL) {
    pool.steal(word.number != 0);
    return;
  }

  const graphReadScope scope(this);
  const GraphState* g = scope.Graph();
  const GraphState::polyDomain* d = g != nullptr ? g->Poly(this) : nullptr;
  if (d == nullptr) return;
  const auto occupied = [this](int voice) { return !Available(voice); };

  switch (word.kind) {
  case Word::KIND::STEAL:
    break;
  case Word::KIND::BUSYMAP:
  case Word::KIND::MUTEMAP:
    Map(*d, word.kind == Word::KIND::MUTEMAP, word.number, thread);
    break;
  case Word::KIND::NOTE: {
    const int v = pool.choose(occupied, Skip());
    if (v == DSP::voiceAllocator::NO_VOICE) break;
    pool.touch(v);
    pending[v].store(true, std::memory_order_release);
    Start(*d, v + 1, thread);
    DeliverPart(*d, v + 1, word.inlet, text, from, thread);
    break;
  }
  case Word::KIND::MIDINOTE: {
    const int v =
        word.on ? pool.noteOn(word.number, occupied, Skip()).voice : pool.noteOff(word.number);
    if (v == DSP::voiceAllocator::NO_VOICE) break;
    if (word.on) {
      pending[v].store(true, std::memory_order_release);
      noteChannel[v] = -1;
      Start(*d, v + 1, thread);
    }
    DeliverPart(*d, v + 1, word.inlet, text, from, thread);
    break;
  }
  case Word::KIND::MIDIEVENT: {
    const int status = word.event.data[0];
    if ((status & kStatusMask) == kPolyPressure) {
      for (int v = 0; v < pool.voices(); v++) {
        if (pool.pitch(v) == word.number) DeliverEvent(*d, v + 1, word.event, thread);
      }
      break;
    }
    const int v =
        word.on ? pool.noteOn(word.number, occupied, Skip()).voice : pool.noteOff(word.number);
    if (v == DSP::voiceAllocator::NO_VOICE) break;
    noteChannel[v] = word.on ? status & kChannelMask : -1;
    if (word.on) {
      pending[v].store(true, std::memory_order_release);
      Start(*d, v + 1, thread);
    }
    DeliverEvent(*d, v + 1, word.event, thread);
    break;
  }
  case Word::KIND::ALLNOTESOFF: {
    // Freed first, then sent, in ascending voice order, from a stack table:
    // a send may come back here, and the guard drops it.
    int voices[MAX_VOICES];
    int pitches[MAX_VOICES];
    int count = 0;
    pool.releaseAll([&](int voice, int pitch) {
      voices[count] = voice;
      pitches[count] = pitch;
      count++;
    });
    for (int n = 0; n < count; n++)
      EndNote(*d, voices[n], pitches[n], word.inlet, thread);
    break;
  }
  case Word::KIND::PART:
    DeliverPart(*d, word.number, word.inlet, text, from, thread);
    break;
  }
}

BANG_IN(SetBang) {
  const graphReadScope scope(this);
  const GraphState* g = scope.Graph();
  const GraphState::polyDomain* d = g != nullptr ? g->Poly(this) : nullptr;
  const int t = Target();
  if (d == nullptr || t < 0) return;
  for (const GraphState::polyVoiceDomain& v : d->voices) {
    if (t != 0 && static_cast<polyVoice*>(v.root)->Number() != t) continue;
    for (pObject* object : v.messageInputs) {
      auto* in = static_cast<gVoiceIn*>(object);
      if (in->Index() == inlet) in->SendBang(thread);
    }
  }
}

INT_IN(SetInt) {
  const graphReadScope scope(this);
  const GraphState* g = scope.Graph();
  const GraphState::polyDomain* d = g != nullptr ? g->Poly(this) : nullptr;
  const int t = Target();
  if (d == nullptr || t < 0) return;
  for (const GraphState::polyVoiceDomain& v : d->voices) {
    if (t != 0 && static_cast<polyVoice*>(v.root)->Number() != t) continue;
    for (pObject* object : v.messageInputs) {
      auto* in = static_cast<gVoiceIn*>(object);
      if (in->Index() == inlet) in->SendInt(value, thread);
    }
  }
}

FLOAT_IN(SetFloat) {
  const graphReadScope scope(this);
  const GraphState* g = scope.Graph();
  const GraphState::polyDomain* d = g != nullptr ? g->Poly(this) : nullptr;
  const int t = Target();
  if (d == nullptr || t < 0) return;
  for (const GraphState::polyVoiceDomain& v : d->voices) {
    if (t != 0 && static_cast<polyVoice*>(v.root)->Number() != t) continue;
    for (pObject* object : v.messageInputs) {
      auto* in = static_cast<gVoiceIn*>(object);
      if (in->Index() == inlet) in->SendFloat(value, thread);
    }
  }
}

LIST_IN(SetList) {
  std::size_t next = 0;
  const std::string_view word = Token(value, 0, next);
  if (word.empty()) return;
  float number = 0.f;
  // A number first is data; a word first may be a routing word.
  if (!ReadNumericToken(word.data(), word.size(), number) &&
      Route(word, value, next, inlet, thread)) {
    return;
  }
  const graphReadScope scope(this);
  const GraphState* g = scope.Graph();
  const GraphState::polyDomain* d = g != nullptr ? g->Poly(this) : nullptr;
  const int t = Target();
  if (d == nullptr || t < 0) return;
  for (const GraphState::polyVoiceDomain& v : d->voices) {
    if (t != 0 && static_cast<polyVoice*>(v.root)->Number() != t) continue;
    for (pObject* object : v.messageInputs) {
      auto* in = static_cast<gVoiceIn*>(object);
      if (in->Index() == inlet) in->SendList(value, thread);
    }
  }
}

void dPoly::VoiceBang(int voice, int index, YSE::THREAD thread) {
  if (index < 0 || index >= MessageOutlets()) return;
  outputs.back().SendInt(voice, thread);
  outputs[static_cast<std::size_t>(SignalOutlets()) + static_cast<std::size_t>(index)].SendBang(
      thread);
}

void dPoly::VoiceInt(int voice, int index, int value, YSE::THREAD thread) {
  if (index < 0 || index >= MessageOutlets()) return;
  outputs.back().SendInt(voice, thread);
  outputs[static_cast<std::size_t>(SignalOutlets()) + static_cast<std::size_t>(index)].SendInt(
      value, thread);
}

void dPoly::VoiceFloat(int voice, int index, float value, YSE::THREAD thread) {
  if (index < 0 || index >= MessageOutlets()) return;
  outputs.back().SendInt(voice, thread);
  outputs[static_cast<std::size_t>(SignalOutlets()) + static_cast<std::size_t>(index)].SendFloat(
      value, thread);
}

void dPoly::VoiceList(int voice, int index, const std::string& value, YSE::THREAD thread) {
  if (index < 0 || index >= MessageOutlets()) return;
  outputs.back().SendInt(voice, thread);
  outputs[static_cast<std::size_t>(SignalOutlets()) + static_cast<std::size_t>(index)].SendList(
      value, thread);
}

CALC() {
  const graphReadScope scope(this);
  const GraphState* g = scope.Graph();
  const GraphState::polyDomain* d = g != nullptr ? g->Poly(this) : nullptr;

  // The inputs; an unconnected one is silence (numbers sent to an inlet are
  // messages for the voices, not a constant).
  DSP::buffer* in[MAX_PINS] = {};
  UInt length = STANDARD_BUFFERSIZE;
  for (std::size_t k = 0; k < inputs.size(); k++) {
    in[k] = &inputs[k].Signal(0.f);
    length = std::min(length, in[k]->getLength());
  }
  for (auto& r : results) {
    // Within the capacity set at construction: no allocation.
    if (r->getLength() != length) r->resize(length);
    *r = 0.f;
  }

  if (d != nullptr) {
    // Arrivals store and wait for the walk, as in the patcher's own render
    // (issue #1185); normally already open around this step.
    const renderOrderScope order;
    for (const GraphState::polyVoiceDomain& voice : d->voices) {
      // A muted voice does not run at all (#1137's mute word, both bits).
      const auto* root = static_cast<const polyVoice*>(voice.root);
      if (root->Muted()) continue;
      // A bypassed voice (issue #1294) does not run either: inlet N's signal
      // goes to outlet N in its place.
      if (bypassed[root->Number() - 1].load(std::memory_order_acquire)) {
        for (std::size_t o = 0; o < results.size() && o < inputs.size(); o++) {
          Flt* to = results[o]->getPtr();
          const Flt* from = in[o]->getPtr();
          for (UInt i = 0; i < length; i++)
            to[i] += from[i];
        }
        continue;
      }
      for (pObject* object : voice.signalInputs) {
        auto* vin = static_cast<dVoiceIn*>(object);
        const int k = vin->Index();
        vin->Load(k >= 0 && static_cast<std::size_t>(k) < inputs.size()
                      ? in[static_cast<std::size_t>(k)]
                      : nullptr);
      }
      for (const GraphState::renderStep& step : voice.renderOrder) {
        if (g->Muted(step.muteBegin, step.muteEnd)) {
          step.object->SendSilence(thread);
        } else if (step.startPoint) {
          step.object->Calculate(thread);
        } else if (thread != YSE::T_GUI || !step.object->IsDSPObject()) {
          step.object->CalculateIfReady(thread);
        }
      }
      for (pObject* object : voice.signalOutputs) {
        const auto* out = static_cast<const dVoiceOut*>(object);
        const int o = out->Index();
        if (o >= 0 && static_cast<std::size_t>(o) < results.size()) {
          out->AddTo(*results[static_cast<std::size_t>(o)]);
        }
      }
    }
  }
  // A voice given a note counts as busy until it has run once, so its
  // ~thispoly has had a block to say so.
  for (int v = 0; v < Voices(); v++) {
    pending[v].store(false, std::memory_order_release);
  }

  for (std::size_t o = results.size(); o-- > 0;) {
    outputs[o].SendBuffer(results[o].get(), thread);
  }
}

#undef className

// ─── .in ──────────────────────────────────────────────────────────────────────

#define className gVoiceIn

CONSTRUCT() {
  part.reserve(dPoly::MAX_MESSAGE);
  ADD_OUT_ANY;
  ADD_PARAM(index);

  ADD_DESCRIPTION("Inside a ~poly: the messages sent to one of its inlets, as the ~poly routes "
                  "them to this voice.");
  ADD_CATEGORY(pCategory::ENCAPSULATION);
  OUTLET_DOC(0, "message", "Whatever the ~poly passes this voice on inlet index.", "");
  PARAM_DOC("index", "0", "Which inlet of the ~poly this reads, from 0.", "0-15");
}

void gVoiceIn::SendBang(YSE::THREAD thread) {
  outputs[0].SendBang(thread);
}

void gVoiceIn::SendInt(int value, YSE::THREAD thread) {
  outputs[0].SendInt(value, thread);
}

void gVoiceIn::SendFloat(float value, YSE::THREAD thread) {
  outputs[0].SendFloat(value, thread);
}

void gVoiceIn::SendList(const std::string& value, YSE::THREAD thread) {
  outputs[0].SendList(value, thread);
}

// What `text` from `from` spells, typed as inlet::SetMessage types a message
// box's text: nothing or `bang` a bang, one number an int or a float, anything
// else a list (word-first lists reach a command channel downstream).
void gVoiceIn::Send(const std::string& text, std::size_t from, YSE::THREAD thread) {
  std::size_t next = 0;
  const std::string_view first = Token(text, from, next);
  const bool single = SkipSeparators(text, next) == text.size();
  if (first.empty() || (single && first == "bang")) {
    SendBang(thread);
    return;
  }
  float number = 0.f;
  if (single && ReadNumericToken(first.data(), first.size(), number)) {
    if (TokenLooksLikeFloat(first.data(), first.size())) {
      SendFloat(number, thread);
    } else {
      SendInt(ExprToInt(number), thread);
    }
    return;
  }
  if (from == 0) {
    SendList(text, thread);
    return;
  }
  // A part of the ~poly's text (after `note`, `setvalue` ...): copied into a
  // string reserved at construction, never longer than that (dropped). Only
  // the ~poly's routing words send a part, under its guard, so one thread at
  // a time and never re-entrantly.
  const std::size_t start = static_cast<std::size_t>(first.data() - text.c_str());
  if (text.size() - start > dPoly::MAX_MESSAGE) return;
  part.assign(text, start, std::string::npos);
  SendList(part, thread);
}

#undef className

// ─── .out ─────────────────────────────────────────────────────────────────────

#define className gVoiceOut

CONSTRUCT() {
  ADD_IN_0;
  REG_BANG_IN(SetBang);
  REG_INT_IN(SetInt);
  REG_FLOAT_IN(SetFloat);
  REG_LIST_IN(SetList);
  ADD_PARAM(index);

  ADD_DESCRIPTION("Inside a ~poly: sends a message out of one of its message outlets, after the "
                  "voice's number on its last outlet.");
  ADD_CATEGORY(pCategory::ENCAPSULATION);
  INLET_DOC(0, "message", "Any message, sent out of the ~poly's message outlet index.", "");
  PARAM_DOC("index", "0", "Which message outlet of the ~poly this sends from, from 0.", "0-15");
}

BANG_IN(SetBang) {
  (void)inlet;
  if (voice_ != nullptr) voice_->Host()->VoiceBang(voice_->Number(), index.load(), thread);
}

INT_IN(SetInt) {
  (void)inlet;
  if (voice_ != nullptr) voice_->Host()->VoiceInt(voice_->Number(), index.load(), value, thread);
}

FLOAT_IN(SetFloat) {
  (void)inlet;
  if (voice_ != nullptr) voice_->Host()->VoiceFloat(voice_->Number(), index.load(), value, thread);
}

LIST_IN(SetList) {
  (void)inlet;
  if (voice_ != nullptr) voice_->Host()->VoiceList(voice_->Number(), index.load(), value, thread);
}

#undef className

// ─── ~in ──────────────────────────────────────────────────────────────────────

#define className dVoiceIn

CONSTRUCT_DSP() {
  silence.resize(STANDARD_BUFFERSIZE);
  silence = 0.f;
  ADD_OUT_BUFFER;
  ADD_PARAM(index);

  ADD_DESCRIPTION("Inside a ~poly: the signal on one of its inlets, the same in every voice.");
  ADD_CATEGORY(pCategory::ENCAPSULATION);
  OUTLET_DOC(0, "signal", "The ~poly's inlet index, passed on without a copy.", "");
  PARAM_DOC("index", "0", "Which inlet of the ~poly this reads, from 0.", "0-15");
}

CALC() {
  outputs[0].SendBuffer(loaded != nullptr ? loaded : &silence, thread);
}

#undef className

// ─── ~out ─────────────────────────────────────────────────────────────────────

#define className dVoiceOut

CONSTRUCT_DSP() {
  inputs.emplace_back(this, false, 0);
  REG_SIGNAL_IN;
  ADD_PARAM(index);

  ADD_DESCRIPTION("Inside a ~poly: a signal the ~poly adds, over every voice, to one of its "
                  "signal outlets.");
  ADD_CATEGORY(pCategory::ENCAPSULATION);
  INLET_DOC(0, "signal", "This voice's part of the ~poly's signal outlet index.", "");
  PARAM_DOC("index", "0", "Which signal outlet of the ~poly this adds to, from 0.", "0-15");
}

RESET()
in = nullptr;
}

CALC() {
  (void)thread;
  in = &inputs[0].Signal(0.f);
}

void dVoiceOut::AddTo(DSP::buffer& sum) const {
  if (in == nullptr) return;
  const UInt n = std::min(sum.getLength(), in->getLength());
  Flt* to = sum.getPtr();
  const Flt* from = in->getPtr();
  for (UInt i = 0; i < n; i++)
    to[i] += from[i];
}

#undef className

// ─── ~thispoly ────────────────────────────────────────────────────────────────

#define className dThisPoly

CONSTRUCT_DSP() {
  inputs.emplace_back(this, false, 0);
  REG_SIGNAL_IN;
  REG_BANG_IN(SetBang);
  REG_INT_IN(SetInt);
  REG_FLOAT_IN(SetFloat);
  REG_LIST_IN(SetList);
  ADD_OUT_INT;
  ADD_OUT_INT;
  ADD_OUT_INT;

  ADD_DESCRIPTION("Inside a ~poly: sets the voice busy or free for note allocation, mutes it, "
                  "and reports its number. In a patch that plays as a synth voice: tells the synth "
                  "when the note is over.");
  ADD_CATEGORY(pCategory::ENCAPSULATION);
  INLET_DOC(0, "busy",
            "A number: non-zero busy, 0 free; a busy voice gets no note, midinote or midievent "
            "note-on. A signal: "
            "busy while any sample is non-zero. 'mute 1' / 'mute 0' mutes and unmutes the "
            "voice; 'automute 1' mutes it whenever it is not busy. A bang reports the voice "
            "count and number. As a synth voice, the note ends when the voice is no longer busy "
            "or is muted, and 'automute' does nothing.",
            "");
  OUTLET_DOC(0, "voice", "The voice number on a bang, from 1; 0 outside a ~poly or a synth voice.",
             "0-128");
  OUTLET_DOC(1, "mute", "1 when the voice is muted, 0 when unmuted, as it changes.", "0 or 1");
  OUTLET_DOC(2, "voices",
             "The number of voices of the ~poly or the synth voice group on a bang, else 1.",
             "1-128");
}

voiceNote* dThisPoly::Note() const {
  if (voice_ != nullptr || parent == nullptr) return nullptr;
  return static_cast<const patcherImplementation*>(parent)->Note();
}

void dThisPoly::SetBusyFlag(bool on, YSE::THREAD thread) {
  if (voiceNote* note = Note()) note->SetBusy(on);
  if (voice_ == nullptr) return;
  dPoly* host = voice_->Host();
  const int number = voice_->Number();
  host->SetBusy(number, on);
  // automute (issue #1294): muted while not busy. Through the ~poly, so
  // every ~thispoly of the voice reports it.
  if (host->AutoMute(number) && voice_->Muted() == on) host->MuteVoice(number, !on, thread);
}

BANG_IN(SetBang) {
  (void)inlet;
  int voices = 1;
  int number = 0;
  if (voice_ != nullptr) {
    voices = voice_->Host()->Voices();
    number = voice_->Number();
  } else if (const voiceNote* note = Note()) {
    voices = note->voices;
    number = note->number;
  }
  outputs[2].SendInt(voices, thread);
  outputs[0].SendInt(number, thread);
}

INT_IN(SetInt) {
  (void)inlet;
  SetBusyFlag(value != 0, thread);
}

FLOAT_IN(SetFloat) {
  (void)inlet;
  SetBusyFlag(value != 0.f, thread);
}

LIST_IN(SetList) {
  (void)inlet;
  std::size_t next = 0;
  const std::string_view word = Token(value, 0, next);
  float number = 0.f;
  if (word == "mute") {
    if (!Number(value, next, next, number)) number = 1.f;
    voiceNote* note = Note();
    if (note == nullptr && voice_ == nullptr) return;
    if (note != nullptr) note->SetMuted(number != 0.f);
    if (voice_ != nullptr) voice_->SetMute(number != 0.f);
    outputs[1].SendInt(number != 0.f ? 1 : 0, thread);
    return;
  }
  if (word == "busy") {
    if (!Number(value, next, next, number)) number = 1.f;
    SetBusyFlag(number != 0.f, thread);
    return;
  }
  if (word == "automute") {
    if (!Number(value, next, next, number)) number = 1.f;
    if (voice_ == nullptr) return;
    dPoly* host = voice_->Host();
    const int n = voice_->Number();
    host->SetAutoMute(n, number != 0.f);
    // On: a voice that is not busy now is muted now. Off: left as it is.
    if (number != 0.f && !host->Busy(n) && !voice_->Muted()) host->MuteVoice(n, true, thread);
    return;
  }
  // A list of numbers: the first is the busy flag.
  if (!word.empty() && ReadNumericToken(word.data(), word.size(), number)) {
    SetBusyFlag(number != 0.f, thread);
  }
}

void dThisPoly::DeliverVoiceEvent(const voiceEvent& event, YSE::THREAD thread) {
  if (event.kind == voiceEvent::KIND::MUTE && event.count > 0) {
    outputs[1].SendInt(event.data[0] != 0 ? 1 : 0, thread);
  }
}

CALC() {
  (void)thread;
  // A signal sets the flag each block; with no signal cord the messages do.
  if (inputs[0].IsConstant()) return;
  DSP::buffer& b = inputs[0].Signal(0.f);
  const Flt* p = b.getPtr();
  bool any = false;
  for (UInt i = 0; i < b.getLength(); i++) {
    if (p[i] != 0.f) {
      any = true;
      break;
    }
  }
  SetBusyFlag(any, thread);
}

#undef className

// ─── .polymidiin ──────────────────────────────────────────────────────────────

#define className mPolyMidiIn

CONSTRUCT() {
  ADD_OUT_LIST;

  ADD_DESCRIPTION("Inside a ~poly: the MIDI messages its midievent and mpeevent messages give "
                  "this voice, as byte lists.");
  ADD_CATEGORY(pCategory::MIDI);
  OUTLET_DOC(0, "midi",
             "Each message as a list of bytes, the status byte with its channel first: \"145 60 "
             "100\". Read it with .mpeparse or .midiparse.",
             "0-255");
}

void mPolyMidiIn::DeliverVoiceEvent(const voiceEvent& event, YSE::THREAD thread) {
  // Every producer keeps `count` within `data`, but nothing here said so, and
  // FormatIntList reads up to FORMAT_LIST_MAX (8) values, one more than `data`
  // holds (#1312). Clamped to the array, so a producer bug sends a short list
  // rather than reading past the event.
  const int count = std::min(event.count, (int)std::size(event.data));
  // At most three bytes: short enough for small-string storage.
  if (event.kind == voiceEvent::KIND::MIDI && count > 0) {
    outputs[0].SendList(FormatIntList(event.data, count), thread);
  } else if (event.kind == voiceEvent::KIND::MPE && count > 4) {
    outputs[0].SendList(FormatIntList(event.data + 4, count - 4), thread);
  }
}

#undef className
