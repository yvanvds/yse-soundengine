/*
  ==============================================================================

    logImplementation.cpp
    Created: 28 Jan 2014 4:13:48pm
    Author:  yvan

  ==============================================================================
*/

#include "logImplementation.h"
#include "../internalHeaders.h"
#include <array>
#include <atomic>
#include <iostream>

#ifdef YSE_ANDROID
#include <android/log.h>
#endif

namespace {
  // True once ~logImplementation() has begun. Constant-initialized, so unlike
  // the object it describes this flag is valid for the whole process — which
  // is the point: a destructor reaching EmitNoThrow() during static teardown
  // needs an answer to "is the logger still there?" from *outside* the
  // logger's own lifetime (issues #433, #298).
  std::atomic<bool> logImplDestroyed{false};

  // A C0 control character or DEL: anything a terminal, a log viewer or a
  // line-oriented reader of YSElog.txt could take for structure rather than
  // text (issue #1316).
  bool isLogControl(unsigned char byte) {
    return byte < 0x20 || byte == 0x7F;
  }

  // A decoded code point that must not reach a sink as itself (issue #1325):
  // the C1 controls (U+0080-U+009F, NEL U+0085 among them; U+009B is CSI), the
  // Unicode line and paragraph separators, which log viewers and text widgets
  // break lines on, and the bidi controls, which reorder how a line displays
  // against what its bytes say ("Trojan Source").
  bool isLogHazard(char32_t cp) {
    return (cp >= 0x80 && cp <= 0x9F) || cp == 0x2028 || cp == 0x2029 ||
           (cp >= 0x202A && cp <= 0x202E) || (cp >= 0x2066 && cp <= 0x2069) || cp == 0x200E ||
           cp == 0x200F || cp == 0x061C;
  }

  bool isContinuation(unsigned char byte) {
    return (byte & 0xC0) == 0x80;
  }

  // The length of the well-formed UTF-8 sequence that starts at `at`, or 0 if
  // there is none: a stray continuation byte, an overlong lead (0xC0, 0xC1, or
  // 0xE0/0xF0 with too small a second byte), an encoded surrogate (0xED with a
  // second byte above 0x9F), anything past U+10FFFF, or a sequence cut short by
  // the end of the message. The second-byte ranges are Table 3-7 (well-formed
  // UTF-8 byte sequences) in section 3.9 of the Unicode Standard.
  std::size_t utf8SequenceLength(const char* message, std::size_t size, std::size_t at) {
    const auto lead = static_cast<unsigned char>(message[at]);
    std::size_t length = 0;
    unsigned char low = 0x80;
    unsigned char high = 0xBF;
    if (lead >= 0xC2 && lead <= 0xDF) {
      length = 2;
    } else if (lead >= 0xE0 && lead <= 0xEF) {
      length = 3;
      if (lead == 0xE0) low = 0xA0;
      if (lead == 0xED) high = 0x9F;
    } else if (lead >= 0xF0 && lead <= 0xF4) {
      length = 4;
      if (lead == 0xF0) low = 0x90;
      if (lead == 0xF4) high = 0x8F;
    } else {
      return 0;
    }
    if (size - at < length) return 0;
    const auto second = static_cast<unsigned char>(message[at + 1]);
    if (second < low || second > high) return 0;
    for (std::size_t k = 2; k < length; k++) {
      if (!isContinuation(static_cast<unsigned char>(message[at + k]))) return 0;
    }
    return length;
  }

  char32_t decodeUtf8(const char* message, std::size_t at, std::size_t length) {
    static const unsigned char leadMask[] = {0, 0, 0x1F, 0x0F, 0x07};
    char32_t cp = static_cast<unsigned char>(message[at]) & leadMask[length];
    for (std::size_t k = 1; k < length; k++) {
      cp = (cp << 6) | (static_cast<unsigned char>(message[at + k]) & 0x3F);
    }
    return cp;
  }

  // The bytes a sanitized line may carry as themselves, each mapped to itself;
  // every other byte (C0 controls, DEL, and 0xC0, 0xC1, 0xF5-0xFF, which never
  // occur in well-formed UTF-8) maps to 0. sanitizeInto() writes every byte
  // it lets through from this table, never from the raw message, so each
  // output byte is a constant chosen by the sanitizer rather than a copy of
  // the input. That is also what lets SonarCloud's taint analysis see the
  // line as sanitized: it followed a direct copy straight through to the
  // sinks (cppsecurity:S5145, issue #1325).
  constexpr std::array<char, 256> makeLogByteTable() {
    std::array<char, 256> table{};
    for (std::size_t b = 0; b < table.size(); b++) {
      const bool ascii = b >= 0x20 && b < 0x7F;
      const bool utf8 = (b >= 0x80 && b <= 0xBF) || (b >= 0xC2 && b <= 0xF4);
      table[b] = (ascii || utf8) ? static_cast<char>(b) : '\0';
    }
    return table;
  }
  constexpr std::array<char, 256> kLogByte = makeLogByteTable();

  constexpr char kHex[] = "0123456789ABCDEF";

  // The two outputs of sanitizeInto(). `Room(n)` says whether n more bytes
  // fit; an escape or a UTF-8 sequence is written whole or not at all.
  struct stringOutput {
    std::string& text;
    bool Room(std::size_t) const {
      return true;
    }
    void Put(char c) {
      text.push_back(c);
    }
  };

  // A fixed buffer, for SanitizeLogTextInto() on the audio thread: no heap.
  struct bufferOutput {
    char* text;
    std::size_t capacity; // the terminator excluded
    std::size_t written;
    bool Room(std::size_t n) const {
      return capacity - written >= n;
    }
    void Put(char c) {
      text[written++] = c;
    }
  };

  template <class Output> void putNamedEscape(Output& out, char name) {
    out.Put('\\');
    out.Put(name);
  }

  template <class Output> void putByteEscape(Output& out, unsigned char byte) {
    out.Put('\\');
    out.Put('x');
    out.Put(kHex[byte >> 4]);
    out.Put(kHex[byte & 0x0F]);
  }

  // The one sanitizing loop behind both SanitizeLogText() and
  // SanitizeLogTextInto() (see logImplementation.h for the escapes). Stops at
  // the first escape or sequence that does not fit, and returns how many
  // input bytes it consumed. Backslashes are not doubled: the point is that
  // one message is one line, not a reversible encoding, and doubling them
  // would mangle every Windows path in the log.
  template <class Output>
  std::size_t sanitizeInto(const char* message, std::size_t size, Output& out) {
    std::size_t i = 0;
    while (i < size) {
      const char c = message[i];
      const auto byte = static_cast<unsigned char>(c);
      if (c == '\n') {
        if (!out.Room(2)) break;
        putNamedEscape(out, 'n');
        i++;
      } else if (c == '\r') {
        if (!out.Room(2)) break;
        putNamedEscape(out, 'r');
        i++;
      } else if (c == '\t') {
        if (!out.Room(2)) break;
        putNamedEscape(out, 't');
        i++;
      } else if (isLogControl(byte)) {
        if (!out.Room(4)) break;
        putByteEscape(out, byte);
        i++;
      } else if (byte < 0x80) {
        if (!out.Room(1)) break;
        out.Put(kLogByte[byte]);
        i++;
      } else {
        const std::size_t length = utf8SequenceLength(message, size, i);
        if (length == 0) {
          if (!out.Room(4)) break;
          putByteEscape(out, byte);
          i++;
          continue;
        }
        const char32_t cp = decodeUtf8(message, i, length);
        if (isLogHazard(cp)) {
          // Every hazard lies in the BMP, so four digits always suffice.
          if (!out.Room(8)) break;
          out.Put('\\');
          out.Put('u');
          out.Put('{');
          out.Put(kHex[(cp >> 12) & 0x0F]);
          out.Put(kHex[(cp >> 8) & 0x0F]);
          out.Put(kHex[(cp >> 4) & 0x0F]);
          out.Put(kHex[cp & 0x0F]);
          out.Put('}');
        } else {
          if (!out.Room(length)) break;
          for (std::size_t k = 0; k < length; k++) {
            out.Put(kLogByte[static_cast<unsigned char>(message[i + k])]);
          }
        }
        i += length;
      }
    }
    return i;
  }

} // namespace

std::string YSE::INTERNAL::SanitizeLogText(const std::string& message) {
  std::string out;
  out.reserve(message.size() + 8);
  stringOutput output{out};
  sanitizeInto(message.data(), message.size(), output);
  return out;
}

YSE::INTERNAL::sanitizedLogText YSE::INTERNAL::SanitizeLogTextInto(const char* text,
                                                                   std::size_t length, char* out,
                                                                   std::size_t capacity) noexcept {
  if (out == nullptr || capacity == 0) return {0, 0};
  bufferOutput output{out, capacity - 1, 0};
  const std::size_t consumed = text != nullptr ? sanitizeInto(text, length, output) : 0;
  out[output.written] = '\0';
  return {consumed, output.written};
}

YSE::INTERNAL::logImplementation& YSE::INTERNAL::LogImpl() {
  static logImplementation impl;
  return impl;
}

void YSE::INTERNAL::EmitNoThrow(YSE::ERROR_CODE value, const char* info) noexcept {
  if (logImplDestroyed.load(std::memory_order_acquire)) return;

  try {
    // The std::string temporary is built *inside* the try, which is the whole
    // point of the const char* parameter: at the call sites this replaces, the
    // conversion happened in the catch handler's own frame, where a throw would
    // escape the enclosing noexcept destructor and call std::terminate().
    LogImpl().emit(value, info != nullptr ? info : "");
  } catch (...) { // NOSONAR NOLINT(bugprone-empty-catch): swallowing *is* the handling
    // There is no second channel to report a failed failure report on, and the
    // caller is a destructor that must not throw. Dropping the message is the
    // only outcome left.
  }
}

YSE::INTERNAL::logImplementation::logImplementation() : handler(nullptr) {
#if defined YSE_DEBUG
  level = EL_DEBUG;
  toDebugger = true;
#else
  level = EL_ERROR;
  toDebugger = false;
#endif

  // The default file sink, relative to the working directory. Not opened
  // here: the first line bound for it does that (issue #1413), so touching the
  // logger, or logging through a handler, never creates the file.
  logFileName = "YSElog.txt";
}

YSE::INTERNAL::logImplementation::~logImplementation() {
  // Publish before touching any member: from here on EmitNoThrow() must drop
  // messages rather than reach into an object under teardown.
  logImplDestroyed.store(true, std::memory_order_release);
  // A destructor is implicitly noexcept, so a throw escaping here would call
  // std::terminate() (issue #1314). Locking the mutex can throw system_error;
  // the stream writes cannot with the default exception mask. If the lock
  // fails, the end marker is not written and the stream is closed by its own
  // destructor instead: writing without the lock would race a line in flight.
  try {
    // Taken like any other write to the sink, so a line still in flight on
    // another thread finishes before the stream is closed under it.
    const std::lock_guard<std::mutex> lock(sinkMutex);
    closeLogfileLocked();
  } catch (...) { // NOSONAR NOLINT(bugprone-empty-catch): swallowing *is* the handling
    // Deliberately silent, as in EmitNoThrow(): the logger is the only channel
    // there is to report on, and it is the object being destroyed.
  }
}

YSE::ERROR_LEVEL YSE::INTERNAL::logImplementation::getLevel() {
  return level.load(std::memory_order_relaxed);
}

void YSE::INTERNAL::logImplementation::setLevel(YSE::ERROR_LEVEL value) {
  level.store(value, std::memory_order_relaxed);
}

void YSE::INTERNAL::logImplementation::setHandler(logHandler* handler) {
  // The pointer logMessage() dispatches on: swap it under the same lock, so a
  // handler is never replaced (or cleared, which is how every scoped test sink
  // ends) while another thread is inside its AddMessage().
  std::lock_guard<std::mutex> lock(sinkMutex);
  this->handler = handler;
}

void YSE::INTERNAL::logImplementation::setLogfile(const char* path) {
  std::lock_guard<std::mutex> lock(sinkMutex);
  // The new file opens with the next line bound for it (issue #1413); an
  // empty path switches the file sink off.
  logFile.close();
  logFileOpenFailed = false;
  logFileName = path != nullptr ? path : "";
}

void YSE::INTERNAL::logImplementation::closeLogfile() {
  std::lock_guard<std::mutex> lock(sinkMutex);
  closeLogfileLocked();
}

void YSE::INTERNAL::logImplementation::closeLogfileLocked() {
  if (logFile.is_open()) {
    logFile << "=== end of YSE log ===" << std::endl;
    logFile.close();
  }
  logFileOpenFailed = false;
}

bool YSE::INTERNAL::logImplementation::ensureLogfileOpen() {
  if (logFile.is_open()) return true;
  if (logFileOpenFailed || logFileName.empty()) return false;
  logFile.clear();
  logFile.open(logFileName, std::ios::out | std::ios::app);
  if (!logFile.is_open()) {
    logFileOpenFailed = true;
    return false;
  }
  logFile << "=== start of YSE log ===" << std::endl;
  return true;
}

const std::string& YSE::INTERNAL::logImplementation::getLogfile() {
  return logFileName;
}

void YSE::INTERNAL::logImplementation::logMessage(const std::string& message) {
  if (level.load(std::memory_order_relaxed) == EL_NONE) return;

  // One message, one line of valid UTF-8 (issues #1316, #1325): the message
  // is sanitized here, in the sink, so every route in — emit(), sendMessage(),
  // EmitNoThrow(), the drained rtLogQueue — is covered at once. Every message
  // is rebuilt, not only those that need it, so the three writes below only
  // ever see the sanitizer's output. Done before the lock, which it does not
  // need. This allocates, which is fine for the same reason the rest of this
  // function may: the audio callback never gets here (see the class notes),
  // its lines arrive through rtLogQueue's drain on the control thread.
  const std::string line = SanitizeLogText(message);

  {
    // The whole delivery, and nothing else. Both branches are shared mutable
    // state reached from several engine threads at once — the file's streambuf
    // on one side (issue #820: TSan caught the slow-pool loader and the control
    // thread inside the same 8 KB filebuf), whatever the host keeps behind
    // AddMessage() on the other. The message was formatted by the caller, so
    // the section is one write long.
    std::lock_guard<std::mutex> lock(sinkMutex);
    if (handler != nullptr) {
      handler->AddMessage(line);
    } else if (ensureLogfileOpen()) {
      logFile << line << std::endl;
    }
  }
#ifdef YSE_ANDROID
  __android_log_print(ANDROID_LOG_INFO, "YSE", "%s", line.c_str());
#endif
}

void YSE::INTERNAL::logImplementation::emit(ERROR_CODE value, const std::string& info) {
  // One load, then decide on it: reading the atomic once per emit keeps the
  // filter from changing under the switch, and logMessage()'s own check below
  // is the cheap early-out for callers that reach it directly.
  switch (level.load(std::memory_order_relaxed)) {
  case EL_NONE:
    return;
  case EL_ERROR:
    if (value > E_WARNING_MESSAGES) return;
    break;
  case EL_WARNING:
    if (value > E_DEBUG_MESSAGES) return;
    break;
  case EL_DEBUG:
  case EL_COUNT_: // sentinel, not a level: unfiltered, as any out-of-range level was before
    break;
  }

  std::string result = errorToText(value);
  if (info.length() > 0) result += " " + info;
  logMessage(result);
}

const char* YSE::INTERNAL::logImplementation::errorToText(YSE::ERROR_CODE value) {
  switch (value) {
    // errors
  case E_ERROR_MESSAGES:
    return "(Error Indicator) ";
  case E_ERROR:
    return "(Error) ";
  case E_MUTEX_UNSTABLE:
    return "(Error) The audio thread locking has become unstable.";
  case E_AUDIODEVICE:
    return "(Error) Audio device: ";
  case E_FILE_BYTE_COUNT:
    return "(Error) SoundFile has wrong size.";
  case E_FILEREADER:
    return "(Error) File reader: ";
  case E_TRACK_NOT_STARTED:
    return "(Error) Unable to start a music track.";
  case E_TRACK_TIMER_STOP:
    return "(Error) Unable to stop track timer.";
  case E_MIDI_UNSPECIFIED:
    return "(Error) Unknown MIDI error";
  case E_MIDI_NO_DEVICES_FOUND:
    return "(Error) no MIDI devices found on system";
  case E_MIDI_INVALID_DEVICE:
    return "(Error) an invalid MIDI device ID was specified";
  case E_MIDI_MEMORY_ERROR:
    return "(Error) an error during memory allocation in the MIDI subroutines";
  case E_MIDI_INVALID_PARAMETER:
    return "(Error) an invalid parameter was specified to a MIDI function";
  case E_MIDI_INVALID_USE:
    return "(Error) the MIDI function was called incorrectly";
  case E_MIDI_DRIVER_ERROR:
    return "(Error) A MIDI system driver error occured";
  case E_MIDI_SYSTEM_ERROR:
    return "(Error) a MIDI system error occured";
  case E_MIDI_THREAD_ERROR:
    return "(Error) a MIDI thread error occured";

  case E_APP_MESSAGE:
    return "(App Message) ";

  // warnings
  case E_WARNING_MESSAGES:
    return "(Warning Indicator) ";
  case E_WARNING:
    return "(Warning) ";
  case E_FILE_NOT_FOUND:
    return "(Warning) Soundfile not found: ";
  case E_FILE_ERROR:
    return "(Warning) Error while loading file: ";
  case E_SOUND_OBJECT_IN_USE:
    return "(Warning) Sound object already in use when create was called.";
  case E_SOUND_OBJECT_NO_INIT:
    return "(Warning) Sound object used without creating it first.";
  case E_REVERB_NO_INIT:
    return "(Warning) Reverb object is used without creating it";
  case E_CHANNEL_OBJECT_IN_USE:
    return "(Warning) Channel object already in use when create was called.";
  case E_MIDI_WARNING:
    return "(Warning) Non-Critical MIDI error";
  // debug
  case E_DEBUG_MESSAGES:
    return "(Debug Indicator) ";
  case E_DEBUG:
    return "(Debug) ";
  case E_SOUND_ADDED:
    return "(Debug) Sound added to system.";
  case E_SOUND_WRONG:
    return "(Debug) Object error with sound: ";
  case E_SOUND_DELETED:
    return "(Debug) Sound deleted from system.";
  case E_MIDI_DEBUG_WARNING:
    return "(Debug) Non-Critical MIDI error.";
  };

  return "(Error) no YSE::ERROR_CODE is found for this error.";
}