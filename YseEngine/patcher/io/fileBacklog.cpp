#include "fileBacklog.h"
#include <cstdio>
#include "../../implementations/logImplementation.h"
#include "../../internal/rtLogQueue.h"

using namespace YSE::PATCHER;

fileLossNotice::fileLossNotice() {
  // A lost request is logged through the real-time log queue, whose first use
  // allocates it: make that this control-thread call (issue #1374).
  (void)YSE::INTERNAL::RtLog().capacity();
}

void fileLossNotice::Report(const char* type, const char* name, std::size_t nameLength,
                            const char* text, std::size_t textLength, FILE_LOSS why) {
  // One line per log drain, claimed with one exchange. The rest are counted
  // by the caller.
  const std::uint64_t now = YSE::INTERNAL::RtLog().tick();
  if (tick.exchange(now, std::memory_order_relaxed) == now) return;

  // On the stack: this may be the audio thread. The name and the text are the
  // patch's own, so they are sanitized here, where they are formatted, into
  // fixed buffers (issue #1388), and again by the log sink (issue #1325): the
  // output is a fixed point, so the second pass changes nothing. Each is cut
  // at 64 bytes, never inside an escape or a UTF-8 sequence.
  constexpr std::size_t SHOWN = 64;
  char nameText[SHOWN + 1];
  const YSE::INTERNAL::sanitizedLogText named =
      YSE::INTERNAL::SanitizeLogTextInto(name, nameLength, nameText, sizeof(nameText));
  char body[SHOWN + 1];
  const YSE::INTERNAL::sanitizedLogText shown =
      YSE::INTERNAL::SanitizeLogTextInto(text, textLength, body, sizeof(body));
  const char* cut = shown.consumed < textLength ? "..." : "";
  const char* space = named.written > 0 ? " " : "";
  char line[YSE::INTERNAL::rtLogQueue::kLineCapacity + 1];
  int length = 0;
  if (text == nullptr) {
    // From the block poll, which no longer has the message's text: only a
    // refusal reaches it.
    length = std::snprintf(line, sizeof(line), "%s%s%s: a waiting message was refused", type, space,
                           nameText);
  } else if (why == FILE_LOSS::QUEUE_FULL) {
    length = std::snprintf(
        line, sizeof(line), "%s%s%s: message '%s%s' dropped, %u messages already waiting", type,
        space, nameText, body, cut, static_cast<unsigned>(FILE_BACKLOG_CAPACITY));
  } else if (why == FILE_LOSS::SLOTS_BUSY) {
    length = std::snprintf(line, sizeof(line),
                           "%s%s%s: message '%s%s' dropped, all %u file slots of the patch "
                           "are busy",
                           type, space, nameText, body, cut,
                           static_cast<unsigned>(fileScheduler::CAPACITY));
  } else {
    length = std::snprintf(line, sizeof(line), "%s%s%s: message '%s%s' refused", type, space,
                           nameText, body, cut);
  }
  if (length <= 0) return;
  const std::size_t written = static_cast<std::size_t>(length) < sizeof(line)
                                  ? static_cast<std::size_t>(length)
                                  : sizeof(line) - 1;
  YSE::INTERNAL::RtLog().post(line, written);
}

bool YSE::PATCHER::SettleFileRequest(fileScheduler& io, FILE_REQUEST outcome,
                                     fileLossNotice& notice, const char* type, const char* text,
                                     std::size_t textLength) {
  if (outcome == FILE_REQUEST::ARMED) return true;
  // A refusal is counted by the scheduler already; a full table only here.
  if (outcome == FILE_REQUEST::FULL) io.CountDropped();
  notice.Report(type, nullptr, 0, text, textLength,
                outcome == FILE_REQUEST::FULL ? FILE_LOSS::SLOTS_BUSY : FILE_LOSS::REFUSED);
  return false;
}
