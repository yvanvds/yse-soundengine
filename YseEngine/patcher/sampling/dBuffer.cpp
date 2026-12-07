#include "dBuffer.h"
#include "../pListArgs.h"
#include "../pSelector.h"
#include "../../implementations/logImplementation.h"
#include "../../internal/rtLogQueue.h"
#include <cstdio>
#include <cstring>
#include <string_view>

using namespace YSE::PATCHER;

#define className dBuffer

namespace {

  constexpr std::size_t REPLY_CAPACITY = 64;

  // Whether the message's first word is `word`. In place: no allocation.
  bool FirstWordIs(const std::string& message, std::string_view word) {
    std::size_t at = 0;
    while (at < message.size() && IsSelectorSeparator(message[at]))
      at++;
    const std::size_t n = word.size();
    if (message.compare(at, n, word) != 0) return false;
    return at + n == message.size() || IsSelectorSeparator(message[at + n]);
  }

} // namespace

CONSTRUCT_DSP() {
  reply.reserve(REPLY_CAPACITY);
  // A lost message is logged through the real-time log queue, whose first
  // use allocates it: make that this control-thread call (issue #1374).
  (void)YSE::INTERNAL::RtLog().capacity();

  // in 0: the buffer messages
  ADD_IN_0;
  REG_MESSAGE_LIST_IN;

  ADD_OUT_BANG;
  ADD_OUT_LIST;

  REG_PARM_CLEAR;
  REG_PARM_PARSE;
  ADD_PARAM(bufferName);
  ADD_PARAM(rest);

  // A private buffer until the arguments name one, so Buffer() is never null.
  Bind();

  ADD_DESCRIPTION("A named buffer of audio samples that sampling objects play, record and "
                  "read. Loads and saves audio files, resizes, clears, fills and normalizes. "
                  "Buffers are shared by name across every patch and the host program.");
  ADD_CATEGORY(pCategory::SAMPLING);
  ADD_DSP_CLASS(DSP::sampleBuffer);
  INLET_DOC(0, "messages",
            "read, replace, readagain, write (writewave, writeaiff, writeflac), clear, fill, "
            "apply, normalize, setsize, sizeinsamps, crop, crop_samples, duplicate, sr, and "
            "the queries getsamps, getsize, getsr, getchans. Each runs in the background, in "
            "the order sent.",
            "");
  OUTLET_DOC(0, "loaded", "A bang when a read, replace or readagain has finished.", "bang");
  OUTLET_DOC(1, "info",
             "The answer to a query: samps <samples>, size <ms>, sr <Hz> or chans <count>.",
             "list");
  PARAM_DOC("name", "",
            "The name sampling objects and the host use for this buffer. Without one the "
            "buffer is private.",
            "any symbol");
  PARAM_DOC_REST("file", "",
                 "Optional: an audio file to load when the object is created, then the size in ms "
                 "and the number of channels. A number in the file's place is the size.",
                 "file, ms, count");
}

PARM_CLEAR() {
  bufferName.clear();
  rest.clear();
  argFile.clear();
  argChannels = -1;
}

// Control thread: a change of argument rebuilds the object (the callbacks
// make ParamsNeedRebuild() true), so this runs on an object no audio thread
// has seen yet. The names are process-wide, so nothing here needs the patcher.
PARM_PARSE() {
  Bind();
  ApplyArguments();
}

void dBuffer::SetParent(pObject* newParent) {
  pObject::SetParent(newParent);
  // The scheduler every message goes through, built here so a message on the
  // audio thread finds it.
  EnableFileIO();
  // The file argument waits until now, the first moment the object knows
  // whether its patcher's host resolves paths (issue #1255).
  if (newParent != nullptr) LoadArgumentFile();
}

void dBuffer::Bind() {
  if (bufferName.empty()) {
    if (buffer == nullptr || !buffer->name().empty()) buffer = DSP::sampleBuffer::create();
  } else if (buffer == nullptr || buffer->name() != bufferName) {
    buffer = DSP::sampleBufferRegistry::acquire(bufferName);
  }
  bufferId = buffer->id();
}

void dBuffer::ApplyArguments() {
  std::size_t i = 0;
  float number = 0.f;
  const std::string* file = nullptr;
  if (i < rest.size() && !ReadNumericToken(rest[i], number)) file = &rest[i++];
  float duration = -1.f;
  int channels = -1;
  if (i < rest.size() && ReadNumericToken(rest[i], number)) {
    duration = number;
    i++;
  }
  if (i < rest.size() && ReadNumericToken(rest[i], number)) {
    channels = static_cast<int>(number);
    i++;
  }

  if (duration >= 0.f || channels > 0) {
    buffer->setSizeMs(duration >= 0.f ? duration : buffer->lengthMs(),
                      channels > 0 ? channels : -1);
  }
  // The file's channel count wins unless a channel argument was given.
  argFile = file != nullptr ? *file : std::string();
  argChannels = channels > 0 ? channels : 0;
}

void dBuffer::LoadArgumentFile() {
  if (argFile.empty()) return;
  const std::string file = std::move(argFile);
  argFile.clear();

  // While the host resolves paths (issue #1255), the name is the host's to
  // place, and its answer may come later: read it the way a `read` message
  // does. The file outlet bangs when it has loaded.
  fileScheduler* io = FileIO();
  if (io != nullptr && io->HasResolver()) {
    bufferMessage task;
    if (file.size() >= sizeof(task.text)) {
      failed.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    std::memcpy(task.text, file.c_str(), file.size() + 1);
    task.op = BUFFER_OP::READ;
    task.channels = argChannels;
    if (!Submit(task, file.c_str(), file.size())) failed.fetch_add(1, std::memory_order_relaxed);
    return;
  }

  // Synchronous: this is the control thread, and a patch that has just been
  // loaded should have its samples.
  if (!buffer->read(file.c_str(), 0.f, -1.f, argChannels)) {
    failed.fetch_add(1, std::memory_order_relaxed);
    YSE::INTERNAL::LogImpl().emit(YSE::E_ERROR, "~buffer: cannot read \"" + file + "\"");
  }
}

// ─── messages ─────────────────────────────────────────────────────────────────

FILE_REQUEST dBuffer::Offer(fileScheduler& io, bufferMessage& task) {
  // A read or a write names a file, which the host's path resolver gets to
  // place (issue #1255). Every other task carries a buffer name or nothing.
  if (BufferMessageOpensFile(task)) {
    // Bounded by the record's own capacity; a name that fills it unterminated
    // is refused as over-long rather than read past.
    return io.OfferPathTask(this, 0, BufferMessageAccess(task), task.text,
                            strnlen(task.text, sizeof(task.text)), &dBuffer::RunPathTask, &task,
                            sizeof(task));
  }
  return io.OfferTask(this, 0, &dBuffer::RunTask, &task, sizeof(task));
}

bool dBuffer::Submit(bufferMessage& task, const char* text, std::size_t textLength) {
  fileScheduler* io = FileIO();
  if (io == nullptr) return false;
  task.id = bufferId;

  // Straight to the scheduler while nothing waits. Once one message waits,
  // every later one queues behind it, so none overtakes another (issue #1374).
  if (waiting.load(std::memory_order_acquire) == 0) {
    const FILE_REQUEST outcome = Offer(*io, task);
    if (outcome == FILE_REQUEST::ARMED) return true;
    if (outcome == FILE_REQUEST::REFUSED) {
      // Counted in the scheduler's Dropped() already.
      ReportDrop(text, textLength, false);
      return false;
    }
  }

  // Every slot is taken: wait for one. A bounded copy into a ring allocated
  // at construction, so this is as free of the heap as the offer.
  waiting.fetch_add(1, std::memory_order_acq_rel);
  if (backlog.try_push(task)) return true;
  waiting.fetch_sub(1, std::memory_order_acq_rel);
  io->CountDropped();
  ReportDrop(text, textLength, true);
  return false;
}

void dBuffer::DrainBacklog() {
  if (waiting.load(std::memory_order_acquire) == 0) return;
  fileScheduler* io = FileIO();
  if (io == nullptr) return;
  while (waiting.load(std::memory_order_acquire) > 0) {
    // A sender may have raised the count and not pushed yet: its message
    // moves next block.
    if (!hasHead && !backlog.try_pop(head)) return;
    hasHead = true;
    const FILE_REQUEST outcome = Offer(*io, head);
    if (outcome == FILE_REQUEST::FULL) return; // the next block, then
    // Armed, or refused for good (counted in the scheduler's Dropped()).
    // Lowered only now, after the arm, so a sender that reads 0 next comes
    // after this message.
    if (outcome == FILE_REQUEST::REFUSED) ReportDrop(nullptr, 0, false);
    hasHead = false;
    waiting.fetch_sub(1, std::memory_order_acq_rel);
  }
}

void dBuffer::ReportDrop(const char* text, std::size_t textLength, bool queueFull) {
  dropped.fetch_add(1, std::memory_order_relaxed);

  // One line per log drain, claimed with one exchange, so a flood cannot
  // fill the process-wide queue. The rest are counted above.
  const std::uint64_t now = YSE::INTERNAL::RtLog().tick();
  if (dropNoticeTick.exchange(now, std::memory_order_relaxed) == now) return;

  // On the stack: this may be the audio thread. The log sink sanitizes the
  // patch's text.
  constexpr int SHOWN = 64;
  const int shown =
      textLength > static_cast<std::size_t>(SHOWN) ? SHOWN : static_cast<int>(textLength);
  const char* body = text != nullptr ? text : "";
  const char* cut = shown < static_cast<int>(textLength) ? "..." : "";
  const char* space = bufferName.empty() ? "" : " ";
  char line[YSE::INTERNAL::rtLogQueue::kLineCapacity + 1];
  int length = 0;
  if (queueFull) {
    length = std::snprintf(
        line, sizeof(line), "~buffer%s%s: message '%.*s%s' dropped, %u messages already waiting",
        space, bufferName.c_str(), shown, body, cut, static_cast<unsigned>(BACKLOG_CAPACITY));
  } else if (textLength > 0) {
    length = std::snprintf(line, sizeof(line), "~buffer%s%s: message '%.*s%s' refused", space,
                           bufferName.c_str(), shown, body, cut);
  } else {
    // From the block poll, which no longer has the message's text.
    length = std::snprintf(line, sizeof(line), "~buffer%s%s: a waiting message was refused", space,
                           bufferName.c_str());
  }
  if (length <= 0) return;
  const std::size_t written = static_cast<std::size_t>(length) < sizeof(line)
                                  ? static_cast<std::size_t>(length)
                                  : sizeof(line) - 1;
  YSE::INTERNAL::RtLog().post(line, written);
}

// Every message becomes one task. No allocation here: the record lives on
// the stack and the scheduler copies it into a slot it already owns.
MESSAGES() {
  (void)value;
  bufferMessage task;
  if (FirstWordIs(message, "readagain")) {
    if (lastPath[0] == '\0') return;
    task.op = BUFFER_OP::READ;
    std::memcpy(task.text, lastPath, sizeof(task.text));
    task.flag = lastReplace ? 1 : 0;
    task.a = lastStart;
    task.b = lastDuration;
    task.channels = lastChannels;
  } else {
    if (!ParseBufferMessage(message.c_str(), message.size(), task)) return;
    if (task.op == BUFFER_OP::READ) {
      // Remembered for readagain, which repeats it as sent.
      std::memcpy(lastPath, task.text, sizeof(lastPath));
      lastStart = task.a;
      lastDuration = task.b;
      lastChannels = task.channels;
      lastReplace = task.flag != 0;
    }
  }

  Submit(task, message.c_str(), message.size());
}

// The block poll (WantsBlockPoll), after the file results have freed their
// slots: the one consumer of the wait queue. The poll calls with T_GUI. A
// ~buffer is a DSP object with no signal input, so the render and a T_DSP
// message reach this too; they leave the queue to the poll.
CALC() {
  if (thread != YSE::T_GUI) return;
  DrainBacklog();
}

// ─── the background half ──────────────────────────────────────────────────────

bool dBuffer::RunTask(char* args, std::size_t argBytes) {
  return RunPathTask(args, argBytes, nullptr);
}

bool dBuffer::RunPathTask(char* args, std::size_t argBytes, const char* path) {
  if (argBytes != sizeof(bufferMessage)) return false;
  bufferMessage task;
  std::memcpy(&task, args, sizeof(task));

  // By id, not through the object: it may have been deleted since.
  std::shared_ptr<DSP::sampleBuffer> buf = DSP::sampleBufferRegistry::findById(task.id);
  if (buf == nullptr) return false;

  const bool ok = ApplyBufferMessage(*buf, task, path);
  std::memcpy(args, &task, sizeof(task));
  return ok;
}

// The top of a block, on the audio thread, inside its own dispatch frame.
void dBuffer::DeliverFileResult(const fileResult& result, YSE::THREAD thread) {
  if (result.op != FILE_OP::TASK || result.bytes == nullptr ||
      result.byteCount != sizeof(bufferMessage)) {
    return;
  }
  if (!result.ok) {
    failed.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  bufferMessage task;
  std::memcpy(&task, result.bytes, sizeof(task));

  if (task.op == BUFFER_OP::READ) {
    outputs[0].SendBang(thread);
    return;
  }
  if (task.op != BUFFER_OP::QUERY) return;

  char text[REPLY_CAPACITY];
  int length = 0;
  switch (static_cast<BUFFER_QUERY>(task.which)) {
  case BUFFER_QUERY::SAMPS:
    length = std::snprintf(text, sizeof(text), "samps %u", static_cast<unsigned>(task.replyFrames));
    break;
  case BUFFER_QUERY::SIZE:
    length = std::snprintf(text, sizeof(text), "size %g", static_cast<double>(task.replyMs));
    break;
  case BUFFER_QUERY::SR:
    length = std::snprintf(text, sizeof(text), "sr %g", static_cast<double>(task.replyRate));
    break;
  case BUFFER_QUERY::CHANS:
    length =
        std::snprintf(text, sizeof(text), "chans %u", static_cast<unsigned>(task.replyChannels));
    break;
  }
  if (length <= 0) return;
  // Within the capacity reserved at construction: no allocation.
  reply.assign(text, static_cast<std::size_t>(length));
  outputs[1].SendList(reply, thread);
}

#undef className
