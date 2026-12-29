#include "dWavetable.h"
#include "../pListArgs.h"
#include "../pSelector.h"
#include "../../implementations/logImplementation.h"

#include <cctype>
#include <cmath>
#include <cstring>
#include <mutex>
#include <type_traits>
#include <unordered_map>

using namespace YSE::PATCHER;
using YSE::DSP::wavetableOscillator;
using YSE::DSP::wavetableSet;

// What the object shares with its tasks, which may outlive it.
struct dWavetable::shared {
  wavetableOscillator oscillator;

  std::mutex mutex; // for what follows: what the oscillator plays, as the patch named it
  std::string file; // empty for a built-in set
  UInt frame = 0;
  int builtIn = wavetableSet::SINE_TO_SAW;

  void Play(wavetableSet::pointer set, const std::string& name, UInt length, int which) {
    const std::lock_guard<std::mutex> lock(mutex);
    oscillator.set(std::move(set));
    file = name;
    frame = length;
    builtIn = which;
  }

  // Off the audio thread. `path` is where the file is. What plays stays when it fails.
  bool Read(const std::string& path, const std::string& name, UInt length) {
    std::string error;
    wavetableSet::pointer set = wavetableSet::load(path.c_str(), length, &error);
    if (set == nullptr) {
      YSE::INTERNAL::LogImpl().emit(YSE::E_ERROR,
                                    "~wavetable: cannot use \"" + name + "\": " + error);
      return false;
    }
    Play(std::move(set), name, length, -1);
    return true;
  }
};

namespace {
  // The name of each BUILT_IN and each WARP, by its number.
  constexpr std::string_view SETS[] = {"saw", "pulse", "vowels"};
  constexpr std::string_view WARPS[] = {"none", "bend", "sync", "mirror", "phase"};

  enum class SET_OP : std::uint8_t {
    READ,
    BUILT_IN,
    COLLECT,
  };

  // The states that tasks find by id. Weak: one lives while its object or a task holds it.
  // Control and background threads only (it locks). T is dWavetable::shared, which is
  // private.
  template <class T> struct stateTable {
    std::mutex mutex;
    std::unordered_map<std::uint64_t, std::weak_ptr<T>> states;
    std::uint64_t next = 1;

    static stateTable& Get() {
      // Never destroyed, so an object freed during static destruction still finds it.
      static stateTable* const instance =
          new stateTable(); // NOLINT(cppcoreguidelines-owning-memory): leaked on purpose
      return *instance;
    }
    std::shared_ptr<T> Find(std::uint64_t id) {
      const std::lock_guard<std::mutex> lock(mutex);
      auto it = states.find(id);
      return it == states.end() ? nullptr : it->second.lock();
    }
  };

  // The token starting at or after `from` in `text`, walked in place so nothing allocates on
  // whichever thread delivers the message. `next` is set to where the token ends. Empty when
  // there is none.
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

  bool Is(std::string_view word, std::string_view lower) {
    if (word.size() != lower.size()) return false;
    for (std::size_t i = 0; i < word.size(); ++i)
      if (std::tolower(static_cast<unsigned char>(word[i])) != lower[i]) return false;
    return true;
  }

  // Which of `names` a word is, or -1.
  template <std::size_t SIZE>
  int Which(std::string_view word, const std::string_view (&names)[SIZE]) {
    for (std::size_t i = 0; i < SIZE; ++i)
      if (Is(word, names[i])) return static_cast<int>(i);
    return -1;
  }

  // A length of a frame. One that can't be stays that, so it is refused.
  UInt FrameLength(float samples) {
    if (!(samples >= 1.f)) return samples == 0.f ? 0U : 1U;
    return samples > 1e6f ? 1000000U : static_cast<UInt>(samples);
  }
} // namespace

// The record a request becomes. Copied whole into a scheduler slot, so it stays trivially
// copyable.
struct dWavetable::setTask {
  std::uint64_t id = 0;
  SET_OP op = SET_OP::COLLECT;
  std::int32_t builtIn = 0;
  std::uint32_t frame = 0;
  char name[fileScheduler::PATH_CAPACITY] = {};
};

#define className dWavetable

CONSTRUCT_DSP() {
  state = std::make_shared<shared>();
  {
    auto& table = stateTable<shared>::Get();
    const std::lock_guard<std::mutex> lock(table.mutex);
    id = table.next++;
    table.states[id] = state;
  }
  state->oscillator.set(wavetableSet::builtIn(wavetableSet::SINE_TO_SAW));

  // Each inlet: a number or a signal, and the messages.
  for (int inlet = 0; inlet < 4; ++inlet) {
    inputs.emplace_back(this, inlet == 0, inlet);
    REG_SIGNAL_IN;
    REG_FLOAT_IN(SetNumber);
    REG_INT_IN(SetNumberInt);
    REG_MESSAGE_LIST_IN;
  }

  // out 0: the oscillator
  ADD_OUT_BUFFER;

  REG_PARM_CLEAR;
  REG_PARM_PARSE;
  ADD_PARAM(arguments);

  ADD_DESCRIPTION("A wavetable oscillator that moves through a set of waveforms, built in or from "
                  "a sound file, with hardly any aliasing. It can bend, sync, mirror and "
                  "phase-modulate the cycle.");
  ADD_CATEGORY(pCategory::OSC);
  ADD_DSP_CLASS(DSP::wavetableOscillator);
  ADD_DSP_CLASS(DSP::wavetableSet);
  INLET_DOC(0, "freq",
            "The frequency: a signal, or a number used while no signal is connected. Also takes "
            "a set by name ('saw', 'pulse' or 'vowels'), 'read <file>' with 'frame <samples>' "
            "after it if the file does not say how long a frame is, a warp ('none', 'bend', "
            "'sync', 'mirror' or 'phase'), 'frequency <Hz>', 'position <0-1>', 'amount <0-1>', "
            "'reset', which starts the cycle again, and a list of up to three numbers "
            "(frequency, position, amount).",
            "Hz");
  INLET_DOC(1, "position",
            "The place in the set, from the first frame to the last: a signal, or a number used "
            "while no signal is connected. Both are smoothed over 128 samples. Takes the same "
            "words as the left inlet.",
            "0 to 1");
  INLET_DOC(2, "amount",
            "How strong the warp is: a signal, or a number used while no signal is connected. "
            "Both are smoothed over 128 samples. Takes the same words as the left inlet.",
            "0 to 1");
  INLET_DOC(3, "phase",
            "Added to the phase, in cycles, for phase modulation: a signal, or a number used "
            "while no signal is connected. The warp 'phase' multiplies it by the amount. Takes "
            "the same words as the left inlet.",
            "any number");
  OUTLET_DOC(0, "out", "The oscillator.", "-1 to 1");
  PARAM_DOC_REST("set", "saw",
                 "The set ('saw', 'pulse', 'vowels' or a sound file) and up to three numbers: the "
                 "frequency (440), the position (0) and the amount (0), e.g. '~wavetable bell.wav "
                 "110 0.5'. Also a warp, and the other words of the left inlet. A set from a "
                 "later message is saved with the patch, other messages are not.",
                 "a set, then a frequency, a position and an amount");
}

dWavetable::~dWavetable() {
  auto& table = stateTable<shared>::Get();
  const std::lock_guard<std::mutex> lock(table.mutex);
  table.states.erase(id);
}

wavetableOscillator& dWavetable::Oscillator() {
  return state->oscillator;
}

// ─── words and numbers ────────────────────────────────────────────────────────

std::atomic<float>* dWavetable::Number(int inlet) {
  switch (inlet) {
  case 0:
    return &frequency;
  case 1:
    return &position;
  case 2:
    return &amount;
  default:
    return &phase;
  }
}

bool dWavetable::Read(std::string_view token, reader& at) {
  if (at.wantsFile) {
    at.wantsFile = false;
    at.set.file = token;
    at.set.builtIn = -1;
    return true;
  }
  float number = 0.f;
  if (ReadNumericToken(token.data(), token.size(), number)) {
    if (!std::isfinite(number)) return false;
    if (at.wantsFrame) {
      at.wantsFrame = false;
      at.set.frame = number;
      return true;
    }
    std::atomic<float>* setting = at.named;
    at.named = nullptr;
    if (setting == nullptr) {
      if (at.bare > 2) return false;
      setting = Number(at.bare++);
    }
    *setting = number;
    return true;
  }
  at.named = nullptr;
  at.wantsFrame = false;
  const int asSet = Which(token, SETS);
  const int asWarp = Which(token, WARPS);
  if (asSet >= 0) {
    at.set.builtIn = asSet;
    at.set.file = {};
  } else if (asWarp >= 0)
    warp = asWarp;
  else if (Is(token, "frequency"))
    at.named = &frequency;
  else if (Is(token, "position"))
    at.named = &position;
  else if (Is(token, "amount"))
    at.named = &amount;
  else if (Is(token, "read"))
    at.wantsFile = true;
  else if (Is(token, "frame"))
    at.wantsFrame = true;
  else if (Is(token, "reset"))
    resetRequested = true;
  else
    return false;
  return true;
}

// Control thread: a list parameter rebuilds the object, so these run on one no audio thread
// has seen. Clear runs first on every Set, parse only when there are arguments.
PARM_CLEAR() {
  arguments.clear();
  argumentFile.clear();
  argumentSet = wavetableSet::SINE_TO_SAW;
  argumentFrame = 0.f;
  filePending = false;
  frequency = wavetableOscillator::DEFAULT_FREQUENCY;
  position = 0.f;
  amount = 0.f;
  phase = 0.f;
  warp = wavetableOscillator::NONE;
}

PARM_PARSE() {
  reader at;
  bool first = true;
  for (const std::string& token : arguments) {
    if (!Read(token, at)) {
      float number = 0.f;
      if (!first || ReadNumericToken(token, number)) break;
      at.set.file = token;
    }
    first = false;
  }
  argumentFile = std::string(at.set.file);
  argumentFrame = at.set.frame;
  if (at.set.builtIn >= 0) argumentSet = at.set.builtIn;
  if (!argumentFile.empty()) {
    // Silent until SetParent has read it, or if it can't be read.
    argumentSet = -1;
    filePending = true;
    state->Play(nullptr, std::string(), 0, -1);
  } else {
    state->Play(wavetableSet::builtIn(static_cast<wavetableSet::BUILT_IN>(argumentSet)),
                std::string(), 0, argumentSet);
  }
}

FLOAT_IN(SetNumber) {
  (void)thread;
  if (std::isfinite(value)) *Number(inlet) = value;
}

INT_IN(SetNumberInt) {
  (void)thread;
  *Number(inlet) = static_cast<float>(value);
}

MESSAGES() {
  (void)value;
  reader at;
  std::size_t next = 0;
  std::string_view token = Token(message, 0, next);
  while (!token.empty() && Read(token, at))
    token = Token(message, next, next);
  if (at.set.Any()) Submit(at.set, message.c_str(), message.size());
}

// ─── sets ─────────────────────────────────────────────────────────────────────

void dWavetable::SetParent(pObject* newParent) {
  pObject::SetParent(newParent);
  // The scheduler that messages go through, built here so a message on the audio thread
  // finds it.
  EnableFileIO();
  // The file waits until now, the first moment the object knows whether its patcher's host
  // resolves paths (issue #1255).
  if (newParent == nullptr || !filePending) return;
  filePending = false;
  request set;
  set.file = argumentFile;
  set.frame = argumentFrame;
  Load(set);
}

void dWavetable::Load(const request& set) {
  if (set.builtIn >= 0) {
    state->Play(wavetableSet::builtIn(static_cast<wavetableSet::BUILT_IN>(set.builtIn)),
                std::string(), 0, set.builtIn);
    return;
  }
  // While the host resolves paths, the name is the host's to place: read it the way a
  // message does.
  fileScheduler* io = FileIO();
  if (io != nullptr && io->HasResolver()) {
    Submit(set, set.file.data(), set.file.size());
    return;
  }
  // Now: this is the control thread, and a patch that has just been loaded should have its
  // sound.
  const std::string name(set.file);
  if (!state->Read(name, name, FrameLength(set.frame)))
    failed.fetch_add(1, std::memory_order_relaxed);
}

bool dWavetable::Submit(const request& set, const char* text, std::size_t textLength) {
  setTask task;
  if (set.builtIn >= 0) {
    task.op = SET_OP::BUILT_IN;
    task.builtIn = set.builtIn;
    return Submit(task, false, text, textLength);
  }
  if (set.file.size() >= sizeof(task.name)) {
    failed.fetch_add(1, std::memory_order_relaxed);
    return false;
  }
  task.op = SET_OP::READ;
  task.frame = FrameLength(set.frame);
  std::memcpy(task.name, set.file.data(), set.file.size());
  return Submit(task, true, text, textLength);
}

bool dWavetable::Submit(setTask& task, bool resolve, const char* text, std::size_t textLength) {
  const bool collecting = task.op == SET_OP::COLLECT;
  fileScheduler* io = FileIO();
  if (io == nullptr) {
    if (!collecting) failed.fetch_add(1, std::memory_order_relaxed);
    return false;
  }
  task.id = id;
  const int tag = static_cast<int>(task.op);
  const FILE_REQUEST outcome =
      resolve ? io->OfferPathTask(this, tag, PA_READ, task.name, std::strlen(task.name),
                                  &dWavetable::RunPathTask, &task, sizeof(task))
              : io->OfferTask(this, tag, &dWavetable::RunTask, &task, sizeof(task));
  if (outcome == FILE_REQUEST::ARMED) return true;
  // COLLECT is asked again by a later block: a full table loses nothing (issue #1377).
  if (collecting) return false;
  failed.fetch_add(1, std::memory_order_relaxed);
  (void)SettleFileRequest(*io, outcome, notice, "~wavetable", text, textLength);
  return false;
}

// The top of a block, on the audio thread.
void dWavetable::DeliverFileResult(const fileResult& result, YSE::THREAD thread) {
  (void)thread;
  if (result.tag == static_cast<int>(SET_OP::COLLECT))
    collectQueued.store(false, std::memory_order_release);
  else if (!result.ok)
    failed.fetch_add(1, std::memory_order_relaxed);
}

bool dWavetable::RunTask(char* args, std::size_t argBytes) {
  static_assert(sizeof(setTask) <= fileScheduler::SMALL_CAPACITY, "needs EnableLargeFileIO");
  return RunPathTask(args, argBytes, nullptr);
}

bool dWavetable::RunPathTask(char* args, std::size_t argBytes, const char* path) {
  static_assert(std::is_trivially_copyable<setTask>::value,
                "a setTask is copied into a scheduler slot with memcpy");
  if (argBytes != sizeof(setTask)) return false;
  setTask task;
  std::memcpy(&task, args, sizeof(task));
  task.name[sizeof(task.name) - 1] = '\0';

  // By id, not through the object: it may have been deleted since.
  const std::shared_ptr<shared> found = stateTable<shared>::Get().Find(task.id);
  if (found == nullptr) return false;
  switch (task.op) {
  case SET_OP::READ:
    // The host resolver's answer, or the name as the patch gave it.
    return found->Read(path != nullptr ? path : task.name, task.name, task.frame);
  case SET_OP::BUILT_IN:
    found->Play(wavetableSet::builtIn(static_cast<wavetableSet::BUILT_IN>(task.builtIn)),
                std::string(), 0, task.builtIn);
    return true;
  case SET_OP::COLLECT:
    found->oscillator.collect();
    return true;
  }
  return false;
}

// ─── saving ───────────────────────────────────────────────────────────────────

bool dWavetable::DumpState(nlohmann::json::value_type& json) {
  const std::lock_guard<std::mutex> lock(state->mutex);
  if (state->builtIn >= 0) {
    if (state->builtIn != argumentSet)
      json["set"] = std::string(SETS[static_cast<std::size_t>(state->builtIn)]);
  } else if (!state->file.empty() &&
             (state->file != argumentFile || state->frame != FrameLength(argumentFrame))) {
    json["file"] = state->file;
    if (state->frame != 0) json["frame"] = state->frame;
  }
  return true;
}

// Control thread, on a fresh object the audio thread cannot see yet, after SetParent and
// PARM_PARSE.
void dWavetable::RestoreState(const nlohmann::json::value_type& json) {
  request set;
  const std::string name = json.value("set", std::string());
  const std::string file = json.value("file", std::string());
  set.builtIn = Which(name, SETS);
  set.file = file;
  set.frame = json.value("frame", 0.f);
  if (set.Any()) Load(set);
}

// ─── the block ────────────────────────────────────────────────────────────────

CALC() {
  wavetableOscillator& osc = state->oscillator;
  // The DSP class holds the values to their range, and smooths the numbers.
  osc.frequency(frequency.load()).position(position.load()).amount(amount.load());
  osc.phase(phase.load()).warp(static_cast<wavetableOscillator::WARP>(warp.load()));
  if (resetRequested.exchange(false)) osc.reset();

  // A connected signal wins over the number (issue #1036).
  const auto signal = [this](int inlet) {
    return inputs[inlet].IsConstant() ? nullptr : &inputs[inlet].Signal(0.f);
  };
  outputs[0].SendBuffer(&osc(STANDARD_BUFFERSIZE, signal(0), signal(1), signal(2), signal(3)),
                        thread);

  // The set that the block let go is freed in the background.
  if (osc.collectPending() && !collectQueued.exchange(true, std::memory_order_acq_rel)) {
    setTask task;
    if (!Submit(task, false, nullptr, 0)) collectQueued.store(false, std::memory_order_release);
  }
}

#undef className
