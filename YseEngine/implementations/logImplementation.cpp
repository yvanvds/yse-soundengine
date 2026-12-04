/*
  ==============================================================================

    logImplementation.cpp
    Created: 28 Jan 2014 4:13:48pm
    Author:  yvan

  ==============================================================================
*/

#include "logImplementation.h"
#include "../internalHeaders.h"
#include <algorithm>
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
  bool isLogControl(char c) {
    const auto byte = static_cast<unsigned char>(c);
    return byte < 0x20 || byte == 0x7F;
  }

  // The message with every control character replaced by a visible escape:
  // \n, \r and \t by name, the rest as \xHH. A file name or patch string that
  // carries a line break would otherwise forge extra lines in the log file or
  // in a host's log view (cppsecurity:S5145). Bytes >= 0x80 pass untouched, so
  // UTF-8 text survives. Backslashes are not doubled: the point is that one
  // message is one line, not a reversible encoding, and doubling them would
  // mangle every Windows path in the log.
  std::string neutralizeControls(const std::string& message) {
    static const char hex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(message.size() + 8);
    for (const char c : message) {
      if (!isLogControl(c)) {
        out += c;
        continue;
      }
      switch (c) {
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default: {
        const auto byte = static_cast<unsigned char>(c);
        out += "\\x";
        out += hex[byte >> 4];
        out += hex[byte & 0x0F];
        break;
      }
      }
    }
    return out;
  }
} // namespace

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

  // internal logger used if no funcPtr has been set
  logFileName = "YSElog.txt";
  logFile.open("YSElog.txt", std::ios::out | std::ios::app);
  logFile << "=== start of YSE log ===" << std::endl;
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
    logFile << "=== end of YSE log ===" << std::endl;
    logFile.close();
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
  logFile.close();
  logFileName = path;
  logFile.open(path, std::ios::out | std::ios::app);
  logFile << "=== start of YSE log ===" << std::endl;
}

const std::string& YSE::INTERNAL::logImplementation::getLogfile() {
  return logFileName;
}

void YSE::INTERNAL::logImplementation::logMessage(const std::string& message) {
  if (level.load(std::memory_order_relaxed) == EL_NONE) return;

  // One message, one line (issue #1316): control characters are escaped here,
  // in the sink, so every route in — emit(), sendMessage(), the drained
  // rtLogQueue — is covered at once. Done before the lock, which it does not
  // need, and only for a message that has something to escape; the common
  // line is delivered as it came. This allocates, which is fine for the same
  // reason the rest of this function may: the audio callback never gets here
  // (see the class notes), its lines arrive through rtLogQueue's drain on the
  // control thread.
  std::string escaped;
  const bool hasControl = std::any_of(message.begin(), message.end(), isLogControl);
  if (hasControl) escaped = neutralizeControls(message);
  const std::string& line = hasControl ? escaped : message;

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
    } else {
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