#include "dPlaylist.h"
#include "sfCues.h"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <iterator>
#include <limits>
#include <mutex>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include "../math/gExprEval.h"
#include "../pListArgs.h"

using namespace YSE::PATCHER;
using YSE::DSP::filePlaylist;
using YSE::DSP::pitchShifter;

namespace {

  // The transport requests, as they travel in `request`.
  constexpr int REQUEST_NONE = 0;
  constexpr int REQUEST_PLAY = 1;
  constexpr int REQUEST_NEXT = 2;
  constexpr int REQUEST_STOP = 3;
  constexpr int REQUEST_PAUSE = 4;
  constexpr int REQUEST_RESUME = 5;

  // What a task does. Its fileResult::tag is TAG_BASE plus this.
  enum class PL_OP : std::uint8_t {
    APPEND,
    REMOVE,
    CLEAR,
    MOVE,
    SELECT,
    UNSELECT,
    SETCLIP,
    RELEASE,
    RESTORE, // a saved clip, through the host's resolver (issue #1392)
  };
  constexpr int TAG_BASE = 1158000;
  constexpr int OP_COUNT = 9;

  // Room for a notification or a content line: a name and a file of a path's
  // size each, and the numbers.
  constexpr std::size_t LINE_CAPACITY = 2 * fileScheduler::PATH_CAPACITY + 512;

  // The names `setclip` and the content lines use, by DSP::filePlaylist::SETTING.
  constexpr std::string_view SETTING_NAMES[filePlaylist::SETTINGS] = {
      "loop", "speed", "pitchshift", "pitchshiftcent", "timestretch", "quality"};

  // The playlists tasks find by id. Weak: a playlist lives while its object
  // or a task holds it. Control and background threads only (it locks).
  struct playlistTable {
    std::mutex mutex;
    std::unordered_map<std::uint64_t, std::weak_ptr<dPlaylist::state>> lists;
    std::uint64_t next = 1;
  };

  playlistTable& Lists() {
    // Never destroyed, so an object freed during static destruction still
    // finds it.
    static playlistTable* const instance =
        new playlistTable(); // NOLINT(cppcoreguidelines-owning-memory): leaked on purpose
    return *instance;
  }

  std::shared_ptr<dPlaylist::state> FindList(std::uint64_t id) {
    playlistTable& t = Lists();
    const std::lock_guard<std::mutex> lock(t.mutex);
    auto it = t.lists.find(id);
    return it == t.lists.end() ? nullptr : it->second.lock();
  }

  // A quality by name or number (0-3); -1 for neither.
  int QualityOf(const char* text, std::size_t begin, std::size_t end) {
    using sfcues::Is;
    if (Is(text, begin, end, "basic")) return pitchShifter::BASIC;
    if (Is(text, begin, end, "good")) return pitchShifter::GOOD;
    if (Is(text, begin, end, "better")) return pitchShifter::BETTER;
    if (Is(text, begin, end, "best")) return pitchShifter::BEST;
    float number = 0.f;
    if (sfcues::Number(text, begin, end, number) && number >= 0.f && number <= 3.f)
      return static_cast<int>(number);
    return -1;
  }

  // The SETTING a word names; SETTINGS for none.
  int SettingOf(const char* text, std::size_t begin, std::size_t end) {
    for (int k = 0; k < filePlaylist::SETTINGS; ++k)
      if (sfcues::Is(text, begin, end, SETTING_NAMES[k])) return k;
    return filePlaylist::SETTINGS;
  }

  void AppendNumber(std::string& out, float value) {
    char number[kExprValueTextMax];
    const int written = ExprFormatValue(ExprValue::Float(value), number, kExprValueTextMax);
    if (written > 0) out.append(number, static_cast<std::size_t>(written));
  }

  void AppendInt(std::string& out, int value) {
    char digits[FORMAT_INT_WIDTH];
    out.append(digits, WriteInt(value, digits));
  }

  // The last part of a name, after its final '/' or '\'.
  const char* LastPart(const char* name) {
    const char* last = name;
    for (const char* c = name; *c != '\0'; ++c)
      if (*c == '/' || *c == '\\') last = c + 1;
    return last;
  }

  // A clip's name is one word in the GUI value and the lines that carry it
  // (issue #1391): a restored name's whitespace becomes '_'.
  std::string OneWord(std::string name) {
    for (char& c : name)
      if (std::isspace(static_cast<unsigned char>(c)) != 0) c = '_';
    return name;
  }

} // namespace

// What the object and its tasks share, found by id (issue #1405): the list,
// and how far a load's restore has got, which a RESTORE task records under the
// same lock as it places its clip, so a save that copies the list under that
// lock knows exactly which saved clips the copy holds.
struct dPlaylist::state {
  explicit state(UInt channels) : list(channels) {}
  filePlaylist list;
  std::mutex restoreMutex;
  // The saved clips before this one have settled: restored (placed or not),
  // failed or refused. Raised by the RESTORE task under `restoreMutex`, and by
  // the audio thread before it sends the next.
  std::atomic<std::size_t> settled{0};
};

// The record a request becomes. Copied whole into a scheduler slot, so it
// stays trivially copyable.
struct dPlaylist::plTask {
  std::uint64_t id = 0;
  PL_OP op = PL_OP::RELEASE;
  std::uint8_t normalized = 0;
  std::uint8_t setting = 0;
  std::int32_t clip = 0;
  std::int32_t place = 0;
  // RESTORE: the saved clip's index in `restoring` (issue #1405).
  std::uint32_t entry = 0;
  float start = 0.f;
  float end = 0.f;
  float value = 0.f;
  // RESTORE: the saved selection, when `selected`, and settings (NaN: none).
  std::uint8_t selected = 0;
  float settings[filePlaylist::SETTINGS] = {};
  // A file, as the patch gave it. RESTORE: then, after its '\0', the clip's
  // name, when both fit.
  char name[fileScheduler::PATH_CAPACITY] = {};
};

// A saved clip a load restores through the host's resolver (issue #1392): its
// task, and its entry as saved, for a save made before it is restored.
struct dPlaylist::restoreEntry {
  plTask task;
  nlohmann::json saved;
};

#define className dPlaylist

CONSTRUCT_DSP() {
  backlog = std::make_unique<fileBacklog<plTask>>();
  loop = 0;
  speed = 1.f;
  timeStretch = 0;
  pitchShift = 1.f;
  pitchShiftCents = 0.f;
  quality = pitchShifter::BASIC;
  loopReport = 0;
  reportProgress = 0;
  line.reserve(LINE_CAPACITY);

  shared = std::make_shared<state>(2);
  list = &shared->list;
  {
    playlistTable& t = Lists();
    const std::lock_guard<std::mutex> lock(t.mutex);
    id = t.next++;
    t.lists[id] = shared;
  }

  // The outlets follow the channel count: built in ShapePorts.
  ShapePorts();

  REG_PARM_PARSE;
  ADD_PARAM(channelCount);
  ADD_PARAM(loop);
  ADD_PARAM(speed);
  ADD_PARAM(timeStretch);
  ADD_PARAM(pitchShift);
  ADD_PARAM(pitchShiftCents);
  ADD_PARAM(quality);
  ADD_PARAM(loopReport);
  ADD_PARAM(reportProgress);

  ADD_DESCRIPTION("A list of sound files, each a clip with a selection of its own, played from "
                  "disk one clip at a time, with speed, looping, pausing, pitch shift and time "
                  "stretch; reports clips starting, ending and looping. The host draws the list.");
  ADD_CATEGORY(pCategory::SAMPLING);
  ADD_DSP_CLASS(DSP::filePlaylist);
  PARAM_DOC("channelcount", "2",
            "The number of signal outlets, each playing the file channel of its number. File "
            "channels past the last outlet are not played.",
            "1 to 64");
  PARAM_DOC("loop", "0", "1 loops every clip that has no loop setting of its own.", "0 or 1");
  PARAM_DOC("speed", "1",
            "The playback speed of every clip that has none of its own: 1 normal, 2 twice as "
            "fast, below 0 backward, 0 holds.",
            "any float");
  PARAM_DOC("timestretch", "0",
            "1 keeps the pitch when the speed changes, so the speed only changes the tempo.",
            "0 or 1");
  PARAM_DOC("pitchshift", "1", "Shifts the pitch by this ratio, keeping the duration.", "above 0");
  PARAM_DOC("pitchshiftcent", "0", "Shifts the pitch by this many cents, on top of pitchshift.",
            "any float");
  PARAM_DOC("quality", "0",
            "How the pitch is shifted: 0 basic, 1 good, 2 better, 3 best (see ~pitchshift).",
            "0 to 3");
  PARAM_DOC("loopreport", "0", "1 sends loopnotify each time a clip loops.", "0 or 1");
  PARAM_DOC("reportprogress", "0",
            "1 sends progress, how far through its selection the clip is, every 50 ms of play.",
            "0 or 1");
}

dPlaylist::~dPlaylist() {
  playlistTable& t = Lists();
  const std::lock_guard<std::mutex> lock(t.mutex);
  t.lists.erase(id);
}

void dPlaylist::ShapePorts() {
  // Rebuilt rather than resized: the outlets follow the arguments, and the
  // object is new, so no cord starts on them yet.
  inputs.clear();
  outputs.clear();

  ADD_IN_0;
  REG_INT_IN(SetClip);
  REG_FLOAT_IN(SetClipFloat);
  REG_LIST_IN(SetList);
  INLET_DOC(0, "clips",
            "0 stops, 1 and up play that clip from the start of its selection. Also takes "
            "'append <file> [place]', 'remove <clip>', 'clear', 'move <clip> <place>', "
            "'selection [clip] <start> <end>' (0 to 1; without a clip every clip; a clip alone "
            "clears its selection), 'selectionms' (the same in ms), 'setclip <clip> <loop|speed|"
            "pitchshift|pitchshiftcent|timestretch|quality> [value]' (no value: follow the "
            "playlist again), 'next', 'pause', 'resume', 'getcontent', and 'loop', 'speed', "
            "'timestretch', 'pitchshift', 'pitchshiftcent', 'quality', 'loopreport' and "
            "'reportprogress' with a value.",
            "0 or higher");

  for (int i = 0; i < channelCount; i++) {
    ADD_OUT_BUFFER;
    const std::string n = std::to_string(i + 1);
    outputs.back().SetDoc(channelCount == 1 ? "out" : "out " + n,
                          "File channel " + n +
                              " of the clip that plays. Silence while stopped or paused, and for "
                              "a channel the file lacks.",
                          "any float");
  }
  ADD_OUT_BUFFER;
  outputs.back().SetDoc("position",
                        "The playhead: the number of the clip that plays plus how far into its "
                        "file it is, so 2.5 is halfway through clip 2. 0 while nothing plays.",
                        "0 or higher");
  ADD_OUT_LIST;
  outputs.back().SetDoc("notifications",
                        "'start <clip> <name>' when a clip starts, 'done <clip> <name>' when it "
                        "reaches its end or 0 stops it (not when another clip takes over, not on "
                        "pause), 'loopnotify <clip> <name>' when it loops (with loopreport) and "
                        "'progress <clip> <0-1>' while it plays (with reportprogress).",
                        "list");
  ADD_OUT_LIST;
  outputs.back().SetDoc("content",
                        "getcontent's answer: 'clips <count>', then for each clip 'clip <n> "
                        "<name> <file> <length ms> <start ms> <end ms>' and its own settings as "
                        "name and value pairs.",
                        "list");
}

void dPlaylist::SetParent(pObject* newParent) {
  pObject::SetParent(newParent);
  // The scheduler every list message goes through, built here so a message
  // on the audio thread finds it.
  EnableFileIO();
}

// Control thread, on an object no audio thread has seen yet (a change of
// argument rebuilds it).
PARM_PARSE() {
  const int most = static_cast<int>(filePlaylist::MAX_CHANNELS);
  channelCount = channelCount < 1 ? 1 : (channelCount > most ? most : channelCount);
  list->channels(static_cast<UInt>(channelCount)); // allocates: control thread
  ShapePorts();
}

// ─── requests ─────────────────────────────────────────────────────────────────

// Only an appended file has a name, and it goes to the host's resolver first
// (issue #1255).
FILE_REQUEST dPlaylist::Offer(fileScheduler& io, plTask& task, FILE_POLICY policy) {
  const int tag = TAG_BASE + static_cast<int>(task.op);
  // Bounded by the record's capacity: an unterminated name reads as
  // over-long, which the scheduler refuses.
  const std::size_t length = strnlen(task.name, sizeof(task.name));
  return length > 0 ? io.OfferPathTask(this, tag, PA_READ, task.name, length,
                                       &dPlaylist::RunPathTask, &task, sizeof(task), policy)
                    : io.OfferTask(this, tag, &dPlaylist::RunTask, &task, sizeof(task), policy);
}

bool dPlaylist::Submit(plTask& task, const std::string& text) {
  return Submit(task, text.c_str(), text.size());
}

bool dPlaylist::Submit(plTask& task, const char* text, std::size_t textLength) {
  fileScheduler* io = FileIO();
  if (io == nullptr) {
    failed.fetch_add(1, std::memory_order_relaxed);
    return false;
  }
  task.id = id;
  // A transport request waits for this one, also while it waits for a slot:
  // counted before it can complete.
  inFlight.fetch_add(1, std::memory_order_acq_rel);
  FILE_LOSS why = FILE_LOSS::REFUSED;
  switch (backlog->Submit(*io, task,
                          [&](plTask& t, FILE_POLICY policy) { return Offer(*io, t, policy); })) {
  case fileBacklog<plTask>::SUBMIT::ARMED:
  case fileBacklog<plTask>::SUBMIT::WAITING:
    return true;
  case fileBacklog<plTask>::SUBMIT::REFUSED:
    break;
  case fileBacklog<plTask>::SUBMIT::LOST:
    why = FILE_LOSS::QUEUE_FULL;
    break;
  }
  inFlight.fetch_sub(1, std::memory_order_acq_rel);
  failed.fetch_add(1, std::memory_order_relaxed);
  notice.Report("~playlist", nullptr, 0, text, textLength, why);
  return false;
}

// RestoreState, then the audio thread as each restored clip lands: the saved
// clips go to the host one at a time, so a long list never fills the
// scheduler and its backlog. Each goes after the clips restored before it.
// Sent before the one that landed is counted off `inFlight`, so a transport
// message waits for the whole list. Returns whether one was sent.
bool dPlaylist::ContinueRestore() {
  while (restoreNext < restoring.size()) {
    plTask task = restoring[restoreNext].task;
    task.place = restorePlaced + 1;
    task.entry = static_cast<std::uint32_t>(restoreNext);
    // Every one before it has settled: one refused here is never placed, so
    // a save leaves it out, as it leaves out one whose file failed.
    shared->settled.store(restoreNext, std::memory_order_release);
    ++restoreNext;
    if (Submit(task, task.name, strnlen(task.name, sizeof(task.name)))) return true;
  }
  shared->settled.store(restoreNext, std::memory_order_release);
  return false;
}

bool dPlaylist::SubmitRelease(plTask& task) {
  fileScheduler* io = FileIO();
  if (io == nullptr) {
    failed.fetch_add(1, std::memory_order_relaxed);
    return false;
  }
  task.id = id;
  const FILE_REQUEST outcome = Offer(*io, task);
  if (outcome == FILE_REQUEST::REFUSED) failed.fetch_add(1, std::memory_order_relaxed);
  return outcome == FILE_REQUEST::ARMED;
}

std::size_t dPlaylist::Waiting() const {
  return backlog->Waiting();
}

void dPlaylist::Post(int what, int clip) {
  // The clip first: a block that sees the request sees it.
  requestClip.store(clip, std::memory_order_relaxed);
  request.store(what, std::memory_order_release);
}

INT_IN(SetClip) {
  (void)inlet;
  (void)thread;
  if (value < 0) return;
  Post(value == 0 ? REQUEST_STOP : REQUEST_PLAY, value);
}

FLOAT_IN(SetClipFloat) {
  (void)inlet;
  (void)thread;
  if (!std::isfinite(value) || value < 0.f) return;
  const int clip = static_cast<int>(value);
  Post(clip == 0 ? REQUEST_STOP : REQUEST_PLAY, clip);
}

LIST_IN(SetList) {
  // A list of numbers: its first is the clip.
  std::size_t begin = 0;
  std::size_t end = 0;
  sfcues::NextToken(value.c_str(), value.size(), 0, begin, end);
  float number = 0.f;
  if (sfcues::Number(value.c_str(), begin, end, number)) SetClipFloat(number, inlet, thread);
}

// The word messages, on any thread. Read in place: nothing allocates.
MESSAGES() {
  (void)value;
  using sfcues::Is;
  using sfcues::NextToken;
  const char* text = message.c_str();
  const std::size_t length = message.size();
  std::size_t begin = 0;
  std::size_t end = 0;
  NextToken(text, length, 0, begin, end);
  if (begin == end) return;

  float first = 0.f;
  if (sfcues::Number(text, begin, end, first)) {
    SetClipFloat(first, 0, YSE::T_GUI);
    return;
  }

  // Up to three numbers after the word, and the word after it.
  std::size_t argBegin = 0;
  std::size_t argEnd = 0;
  NextToken(text, length, end, argBegin, argEnd);
  float numbers[3] = {0.f, 0.f, 0.f};
  int count = 0;
  {
    std::size_t pos = end;
    while (count < 3) {
      std::size_t b = 0;
      std::size_t e = 0;
      NextToken(text, length, pos, b, e);
      if (!sfcues::Number(text, b, e, numbers[count])) break;
      count++;
      pos = e;
    }
  }

  if (Is(text, begin, end, "append")) {
    // `append` alone opens a file dialog in Max: the host's to do.
    const std::size_t n = argEnd - argBegin;
    float number = 0.f;
    if (n == 0 || sfcues::Number(text, argBegin, argEnd, number)) return;
    plTask task;
    task.op = PL_OP::APPEND;
    if (n >= sizeof(task.name)) {
      failed.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    std::memcpy(task.name, text + argBegin, n);
    task.name[n] = '\0';
    std::size_t b = 0;
    std::size_t e = 0;
    NextToken(text, length, argEnd, b, e);
    float place = 0.f;
    if (sfcues::Number(text, b, e, place) && place >= 1.f) task.place = static_cast<int>(place);
    Submit(task, message);
  } else if (Is(text, begin, end, "remove")) {
    if (count < 1) return;
    plTask task;
    task.op = PL_OP::REMOVE;
    task.clip = static_cast<int>(numbers[0]);
    Submit(task, message);
  } else if (Is(text, begin, end, "clear")) {
    plTask task;
    task.op = PL_OP::CLEAR;
    Submit(task, message);
  } else if (Is(text, begin, end, "move")) {
    if (count < 2) return;
    plTask task;
    task.op = PL_OP::MOVE;
    task.clip = static_cast<int>(numbers[0]);
    task.place = static_cast<int>(numbers[1]);
    Submit(task, message);
  } else if (Is(text, begin, end, "selection") || Is(text, begin, end, "selectionms")) {
    if (count < 1) return;
    plTask task;
    task.normalized = Is(text, begin, end, "selection") ? 1 : 0;
    if (count == 1) {
      task.op = PL_OP::UNSELECT;
      task.clip = static_cast<int>(numbers[0]);
    } else {
      task.op = PL_OP::SELECT;
      // Two numbers: every clip.
      task.clip = count == 3 ? static_cast<int>(numbers[0]) : 0;
      task.start = count == 3 ? numbers[1] : numbers[0];
      task.end = count == 3 ? numbers[2] : numbers[1];
    }
    Submit(task, message);
  } else if (Is(text, begin, end, "setclip")) {
    if (count < 1) return;
    std::size_t clipBegin = 0;
    std::size_t clipEnd = 0;
    NextToken(text, length, end, clipBegin, clipEnd);
    std::size_t wordBegin = 0;
    std::size_t wordEnd = 0;
    NextToken(text, length, clipEnd, wordBegin, wordEnd);
    const int which = SettingOf(text, wordBegin, wordEnd);
    if (which >= filePlaylist::SETTINGS) return;
    std::size_t valueBegin = 0;
    std::size_t valueEnd = 0;
    NextToken(text, length, wordEnd, valueBegin, valueEnd);
    plTask task;
    task.op = PL_OP::SETCLIP;
    task.clip = static_cast<int>(numbers[0]);
    task.setting = static_cast<std::uint8_t>(which);
    task.value = std::numeric_limits<float>::quiet_NaN(); // no value: follow the playlist
    if (valueBegin < valueEnd) {
      float v = 0.f;
      if (which == filePlaylist::QUALITY) {
        const int q = QualityOf(text, valueBegin, valueEnd);
        if (q < 0) return;
        v = static_cast<float>(q);
      } else if (!sfcues::Number(text, valueBegin, valueEnd, v)) {
        return;
      }
      task.value = v;
    }
    Submit(task, message);
  } else if (Is(text, begin, end, "next")) {
    Post(REQUEST_NEXT);
  } else if (Is(text, begin, end, "pause")) {
    Post(REQUEST_PAUSE);
  } else if (Is(text, begin, end, "resume")) {
    Post(REQUEST_RESUME);
  } else if (Is(text, begin, end, "getcontent")) {
    contentWanted.store(true, std::memory_order_release);
  } else if (Is(text, begin, end, "quality")) {
    const int q = QualityOf(text, argBegin, argEnd);
    if (q >= 0) quality = q;
  } else if (count < 1) {
    return; // the attributes below need their number
  } else if (Is(text, begin, end, "loop")) {
    loop = numbers[0] != 0.f ? 1 : 0;
  } else if (Is(text, begin, end, "speed")) {
    speed = numbers[0];
  } else if (Is(text, begin, end, "timestretch")) {
    timeStretch = numbers[0] != 0.f ? 1 : 0;
  } else if (Is(text, begin, end, "pitchshift")) {
    if (numbers[0] > 0.f) pitchShift = numbers[0];
  } else if (Is(text, begin, end, "pitchshiftcent")) {
    pitchShiftCents = numbers[0];
  } else if (Is(text, begin, end, "loopreport")) {
    loopReport = numbers[0] != 0.f ? 1 : 0;
  } else if (Is(text, begin, end, "reportprogress")) {
    reportProgress = numbers[0] != 0.f ? 1 : 0;
  }
}

// ─── the block ────────────────────────────────────────────────────────────────

CALC() {
  // The block poll (WantsBlockPoll), after the file results have freed their
  // slots: move the waiting messages on (issue #1377), the queue's one
  // consumer. The render is told T_DSP.
  if (thread == YSE::T_GUI) {
    fileScheduler* io = FileIO();
    if (io == nullptr || backlog->Waiting() == 0) return;
    backlog->Drain([&](plTask& t, FILE_POLICY policy) { return Offer(*io, t, policy); },
                   [&](plTask& t) {
                     if (t.op == PL_OP::RESTORE) (void)ContinueRestore();
                     inFlight.fetch_sub(1, std::memory_order_acq_rel);
                     failed.fetch_add(1, std::memory_order_relaxed);
                     notice.Report("~playlist", nullptr, 0, nullptr, 0, FILE_LOSS::REFUSED);
                   });
    return;
  }

  filePlaylist& p = *list;
  p.loop(loop.load() != 0)
      .speed(speed.load())
      .timeStretch(timeStretch.load() != 0)
      .pitchShift(pitchShift.load())
      .pitchShiftCents(pitchShiftCents.load())
      .quality(static_cast<pitchShifter::QUALITY>(quality.load()))
      .reportProgress(reportProgress.load() != 0);

  // A transport request, and getcontent, wait while a task is in flight, so
  // they find what the task did.
  if (inFlight.load(std::memory_order_acquire) <= 0) {
    switch (request.exchange(REQUEST_NONE, std::memory_order_acquire)) {
    case REQUEST_PLAY:
      p.play(requestClip.load(std::memory_order_relaxed));
      break;
    case REQUEST_NEXT:
      p.next();
      break;
    case REQUEST_STOP:
      p.stop();
      break;
    case REQUEST_PAUSE:
      p.pause();
      break;
    case REQUEST_RESUME:
      p.resume();
      break;
    default:
      break;
    }
    if (contentWanted.exchange(false, std::memory_order_acq_rel)) contentPending = true;
  }

  p();
  for (int c = 0; c < channelCount; ++c)
    outputs[c].SendBuffer(&p.out(static_cast<UInt>(c)), thread);
  outputs[channelCount].SendBuffer(&p.position(), thread);

  // Never Send* a control message from CALC(): FlushArmedMessages sends
  // these after the traversal.
  startedClip = p.started();
  doneClip = p.done();
  loopedClip = loopReport.load() != 0 ? p.looped() : 0;
  progressClip = p.progressDue() ? p.playing() : 0;
  progressValue = p.progress();
  if (startedClip != 0 || doneClip != 0 || loopedClip != 0 || progressClip != 0 || contentPending)
    MarkOutletArmed();

  // What the block let go is freed in the background.
  if (p.releasePending() && !releaseQueued.exchange(true, std::memory_order_acq_rel)) {
    plTask task;
    task.op = PL_OP::RELEASE;
    if (!SubmitRelease(task)) releaseQueued.store(false, std::memory_order_release);
  }
}

// After the block's traversal, on the audio thread: the content outlet
// first (right to left), then the notifications in the order they happened.
void dPlaylist::FlushArmedMessages(YSE::THREAD thread) {
  filePlaylist& p = *list;
  outlet& notify = outputs[channelCount + 1];
  outlet& content = outputs[channelCount + 2];

  // Within the capacity reserved at construction: no allocation. A line
  // that would not fit is not sent.
  auto fits = [&](const filePlaylist::clip& c) {
    return c.name.size() + c.file.size() + 256 <= line.capacity();
  };
  auto event = [&](const char* word, Int number) {
    const filePlaylist::clip* c = p.clipAt(number);
    if (c == nullptr || !fits(*c)) return;
    line.assign(word);
    line.push_back(' ');
    AppendInt(line, static_cast<int>(number));
    line.push_back(' ');
    line.append(c->name);
    notify.SendList(line, thread);
  };

  if (contentPending) {
    contentPending = false;
    line.assign("clips ");
    AppendInt(line, static_cast<int>(p.clipCount()));
    content.SendList(line, thread);
    for (UInt n = 1; n <= p.clipCount(); ++n) {
      const filePlaylist::clip* c = p.clipAt(static_cast<Int>(n));
      if (c == nullptr || !fits(*c)) continue;
      line.assign("clip ");
      AppendInt(line, static_cast<int>(n));
      line.push_back(' ');
      line.append(c->name);
      line.push_back(' ');
      line.append(c->file);
      for (float v : {c->lengthMs, c->startMs, c->endMs}) {
        line.push_back(' ');
        AppendNumber(line, v);
      }
      for (int k = 0; k < filePlaylist::SETTINGS; ++k) {
        if (std::isnan(c->settings[k])) continue;
        line.push_back(' ');
        line.append(SETTING_NAMES[k]);
        line.push_back(' ');
        AppendNumber(line, c->settings[k]);
      }
      content.SendList(line, thread);
    }
  }

  if (startedClip != 0) event("start", startedClip);
  if (loopedClip != 0) event("loopnotify", loopedClip);
  if (progressClip != 0) {
    line.assign("progress ");
    AppendInt(line, static_cast<int>(progressClip));
    line.push_back(' ');
    AppendNumber(line, progressValue);
    notify.SendList(line, thread);
  }
  if (doneClip != 0) event("done", doneClip);
}

// The top of a block, on the audio thread.
void dPlaylist::DeliverFileResult(const fileResult& result, YSE::THREAD thread) {
  (void)thread;
  const int op = result.tag - TAG_BASE;
  if (op < 0 || op >= OP_COUNT) return;
  if (static_cast<PL_OP>(op) == PL_OP::RELEASE) {
    releaseQueued.store(false, std::memory_order_release);
    return;
  }
  if (static_cast<PL_OP>(op) == PL_OP::RESTORE) {
    // The task left the clip's number in its record: 0 when it placed none.
    plTask done;
    if (result.bytes != nullptr && result.byteCount == sizeof(done)) {
      std::memcpy(&done, result.bytes, sizeof(done));
      if (done.clip != 0) restorePlaced++;
    }
    (void)ContinueRestore();
  }
  inFlight.fetch_sub(1, std::memory_order_acq_rel);
  if (!result.ok) failed.fetch_add(1, std::memory_order_relaxed);
}

// ─── the background half ──────────────────────────────────────────────────────

bool dPlaylist::RunTask(char* args, std::size_t argBytes) {
  static_assert(sizeof(plTask) <= fileScheduler::SMALL_CAPACITY, "needs EnableLargeFileIO");
  return RunPathTask(args, argBytes, nullptr);
}

bool dPlaylist::RunPathTask(char* args, std::size_t argBytes, const char* path) {
  static_assert(std::is_trivially_copyable<plTask>::value,
                "a plTask is copied into a scheduler slot with memcpy");
  if (argBytes != sizeof(plTask)) return false;
  plTask task;
  std::memcpy(&task, args, sizeof(task));
  task.name[sizeof(task.name) - 1] = '\0';

  // By id, not through the object: it may have been deleted since.
  const std::shared_ptr<state> shared = FindList(task.id);
  if (shared == nullptr) return false;
  filePlaylist* found = &shared->list;

  switch (task.op) {
  case PL_OP::APPEND: {
    // The host resolver's answer, or the name as the patch gave it; the clip
    // is called by the last part of the name the patch gave.
    const std::string file = path != nullptr ? std::string(path) : std::string(task.name);
    // The name the patch gave is kept, for saving (issue #1392).
    return found->append(file, task.place, LastPart(task.name), task.name) != 0;
  }
  case PL_OP::RESTORE: {
    // The clip, its selection and settings, and the mark that this saved
    // clip has settled, as one step for a save (issue #1405). A save made
    // meanwhile waits for this file to load.
    const std::lock_guard<std::mutex> settling(shared->restoreMutex);
    shared->settled.store(task.entry + std::size_t{1}, std::memory_order_release);
    const std::string file = path != nullptr ? std::string(path) : std::string(task.name);
    const std::size_t sourceLength = strnlen(task.name, sizeof(task.name));
    // The clip's name after the file's '\0', terminated by the record's last
    // byte (above); none when the file fills the record.
    const char* label = sourceLength + 1 < sizeof(task.name) ? task.name + sourceLength + 1 : "";
    const Int n = found->append(file, task.place,
                                *label != '\0' ? std::string(label) : OneWord(LastPart(task.name)),
                                task.name);
    if (n == 0) return false;
    // A selection that no longer fits fails the request; the clip stays.
    const bool ok = task.selected == 0 || found->selectionMs(n, task.start, task.end);
    for (int k = 0; k < filePlaylist::SETTINGS; ++k)
      if (!std::isnan(task.settings[k]))
        found->setting(n, static_cast<filePlaylist::SETTING>(k), task.settings[k]);
    // The clip's number, for DeliverFileResult to place the next one after.
    task.clip = static_cast<std::int32_t>(n);
    std::memcpy(args, &task, sizeof(task));
    return ok;
  }
  case PL_OP::REMOVE:
    return found->remove(task.clip);
  case PL_OP::CLEAR:
    found->clear();
    return true;
  case PL_OP::MOVE:
    return found->move(task.clip, task.place);
  case PL_OP::SELECT:
    return task.normalized != 0 ? found->selection(task.clip, task.start, task.end)
                                : found->selectionMs(task.clip, task.start, task.end);
  case PL_OP::UNSELECT:
    return found->clearSelection(task.clip);
  case PL_OP::SETCLIP:
    return found->setting(task.clip, static_cast<filePlaylist::SETTING>(task.setting), task.value);
  case PL_OP::RELEASE:
    found->collect();
    return true;
  }
  return false;
}

// ─── the GUI value ────────────────────────────────────────────────────────────

namespace {

  // Clip cell `field` (0 to CLIP_CELLS - 1) of `c`.
  void AppendClipCell(std::string& out, const filePlaylist::clip& c, unsigned int field) {
    switch (field) {
    case 0:
      out.append(c.name);
      break;
    case 1:
      AppendNumber(out, c.lengthMs);
      break;
    case 2:
      AppendNumber(out, c.startMs);
      break;
    default:
      AppendNumber(out, c.endMs);
      break;
    }
  }

  // Head cell `index` (below HEAD_CELLS): the serial and the clip count as
  // given, the playhead from the atomics.
  void AppendHeadCell(std::string& out, const filePlaylist& list, unsigned int index,
                      std::uint64_t serial, std::size_t clips) {
    switch (index) {
    case 0:
      out.append(std::to_string(serial));
      break;
    case 1:
      out.append(std::to_string(clips));
      break;
    case 2:
      AppendInt(out, list.playing());
      break;
    case 3:
      out.push_back(list.paused() ? '1' : '0');
      break;
    default:
      AppendNumber(out, list.where());
      break;
    }
  }

} // namespace

// Host thread: one copy of the list, under its own lock only, so the clips
// are one state of it. The serial is read first: it may be older than the
// clips, never newer, so a host that redraws on a new serial misses no edit.
std::string dPlaylist::GetGuiValue() {
  const std::uint64_t serial = list->version();
  const std::vector<filePlaylist::clip> clips = list->clips();
  std::string out;
  for (unsigned int i = 0; i < HEAD_CELLS; ++i) {
    if (i > 0) out.push_back(' ');
    AppendHeadCell(out, *list, i, serial, clips.size());
  }
  for (const filePlaylist::clip& c : clips) {
    for (unsigned int field = 0; field < CLIP_CELLS; ++field) {
      out.push_back(' ');
      AppendClipCell(out, c, field);
    }
  }
  return out;
}

unsigned int dPlaylist::GetGuiValueCount() const {
  return HEAD_CELLS + CLIP_CELLS * list->count();
}

// Host thread: one cell, copying at most the one clip it is in (issue
// #1391). The cells are read one call at a time, so they can mix two states
// of the list, as the GUI value protocol allows; a cell past the clips the
// list holds now is "".
std::string dPlaylist::GetGuiValueAt(unsigned int index) {
  std::string out;
  if (index < HEAD_CELLS) {
    AppendHeadCell(out, *list, index, index == 0 ? list->version() : 0,
                   index == 1 ? list->count() : 0);
    return out;
  }
  const unsigned int cell = index - HEAD_CELLS;
  filePlaylist::clip c;
  if (list->clipCopy(static_cast<Int>(cell / CLIP_CELLS) + 1, c))
    AppendClipCell(out, c, cell % CLIP_CELLS);
  return out;
}

// ─── saving ───────────────────────────────────────────────────────────────────

// Control thread, under DumpJSON. Nothing for an empty list, so a new object
// dumps as it always did. A clip keeps the name the patch gave its file, not
// the path the host's resolver answered, so a moved project finds it again
// (issue #1392).
bool dPlaylist::DumpState(nlohmann::json::value_type& json) {
  // The list and the restore's progress as one state (issue #1405): a saved
  // clip has settled exactly when the copy holds what its task placed, whatever
  // messages have edited the list since.
  std::vector<filePlaylist::clip> clips;
  std::size_t from = 0;
  {
    const std::lock_guard<std::mutex> lock(shared->restoreMutex);
    clips = list->clips();
    from = shared->settled.load(std::memory_order_acquire);
  }
  for (const filePlaylist::clip& c : clips) {
    nlohmann::json entry;
    entry["file"] = c.source;
    entry["name"] = c.name;
    if (c.selected) {
      entry["start"] = c.startMs;
      entry["end"] = c.endMs;
    }
    for (int k = 0; k < filePlaylist::SETTINGS; ++k)
      if (!std::isnan(c.settings[k])) entry[std::string(SETTING_NAMES[k])] = c.settings[k];
    json["clips"].push_back(entry);
  }
  // The saved clips a load has not restored yet, as they were saved, so a
  // save before the host has answered keeps them (issue #1392).
  for (std::size_t k = from; k < restoring.size(); ++k)
    json["clips"].push_back(restoring[k].saved);
  return true;
}

// Control thread, on a fresh object the audio thread cannot see yet, after
// SetParent and PARM_PARSE. Without the host's path resolver the files are
// opened here and now. With one, each saved file goes to it as `append`'s
// does (issue #1392), one clip at a time (ContinueRestore).
void dPlaylist::RestoreState(const nlohmann::json::value_type& json) {
  const auto stored = json.find("clips");
  if (stored == json.end() || !stored->is_array()) return;
  fileScheduler* io = FileIO();
  const bool resolve = io != nullptr && io->HasResolver();
  for (const auto& entry : *stored) {
    if (!entry.is_object()) continue;
    const std::string file = entry.value("file", std::string());
    std::string name = entry.value("name", std::string());
    if (name.empty()) name = LastPart(file.c_str());
    name = OneWord(std::move(name));
    const bool selected = entry.find("start") != entry.end();
    const float start = entry.value("start", 0.f);
    const float end = entry.value("end", 0.f);
    float settings[filePlaylist::SETTINGS];
    for (int k = 0; k < filePlaylist::SETTINGS; ++k) {
      const auto v = entry.find(std::string(SETTING_NAMES[k]));
      settings[k] = v != entry.end() && v->is_number() ? v->get<float>()
                                                       : std::numeric_limits<float>::quiet_NaN();
    }

    if (resolve) {
      restoreEntry r;
      plTask& task = r.task;
      if (file.empty() || file.size() >= sizeof(task.name)) {
        failed.fetch_add(1, std::memory_order_relaxed);
        continue;
      }
      task.op = PL_OP::RESTORE;
      std::memcpy(task.name, file.c_str(), file.size() + 1);
      // The name after the file's '\0', when it fits; the task falls back to
      // the file's last part.
      if (file.size() + 1 + name.size() < sizeof(task.name))
        std::memcpy(task.name + file.size() + 1, name.c_str(), name.size() + 1);
      task.selected = selected ? 1 : 0;
      task.start = start;
      task.end = end;
      std::copy(std::begin(settings), std::end(settings), std::begin(task.settings));
      r.saved = entry;
      restoring.push_back(std::move(r));
      continue;
    }

    const Int n = list->append(file, 0, name);
    if (n == 0) {
      failed.fetch_add(1, std::memory_order_relaxed);
      continue;
    }
    if (selected && !list->selectionMs(n, start, end))
      failed.fetch_add(1, std::memory_order_relaxed);
    for (int k = 0; k < filePlaylist::SETTINGS; ++k)
      if (!std::isnan(settings[k]))
        list->setting(n, static_cast<filePlaylist::SETTING>(k), settings[k]);
  }
  if (!restoring.empty()) (void)ContinueRestore();
}

#undef className
