/*
  ==============================================================================

    logImplementation.h
    Created: 28 Jan 2014 4:13:48pm
    Author:  yvan

  ==============================================================================
*/

#ifndef LOGIMPLEMENTATION_H_INCLUDED
#define LOGIMPLEMENTATION_H_INCLUDED

#include "../headers/enums.hpp"
#include "../headers/types.hpp"
#include "../log.hpp"
#include <atomic>
#include <cstddef>
#include <fstream>
#include <mutex>
#include <string>

namespace YSE {
  namespace INTERNAL {
    /**
     *  @brief The engine's one log sink: a log file, or a host-installed
     *         `logHandler` that replaces it.
     *
     *  ### Threading (issue #820)
     *
     *  Every engine thread that can report something reaches this object — the
     *  control thread, the slow-pool file loader, the MIDI hub, the render
     *  workers on their startup path. `logMessage()` used to write the shared
     *  `std::ofstream` (or call the handler) with nothing holding them apart,
     *  so two threads could interleave inside the same `filebuf` — TSan caught
     *  the loader and the control thread in one, and a host handler with any
     *  state of its own (a test's recording vector, say) was corrupted the same
     *  way. `sinkMutex` serialises the whole delivery, including the call into
     *  the handler, so one line is one line whoever emits it.
     *
     *  Two consequences worth stating:
     *
     *  - A `logHandler` is called with the mutex held, and therefore **must not
     *    log back** from `AddMessage()` — a handler that re-enters the log
     *    deadlocks. It is already the case that such a handler recurses
     *    forever, so this narrows nothing in practice.
     *  - The lock is not on the audio callback path, and taking it does not put
     *    it there. Nothing on the callback reaches this class: an RT producer
     *    goes through `rtLogQueue`, whose `drain()` runs on the control thread
     *    (issue #546), precisely because formatting and writing a line
     *    allocates and does I/O. That invariant is what makes a mutex the right
     *    answer here rather than a second lock-free hop.
     */
    class logImplementation {
    public:
      ERROR_LEVEL getLevel();
      void setLevel(ERROR_LEVEL value);
      void setHandler(logHandler* handler);
      const std::string& getLogfile();
      void setLogfile(const char* path);

      // Closes the log file, if it is open, with the end marker (issue
      // #1413). System().close() calls it, so a session's file handle does
      // not outlive the session; the next line bound for the file opens it
      // again, in append mode.
      void closeLogfile();

      void emit(ERROR_CODE value, const std::string& info = "");
      void logMessage(const std::string& message);

      logImplementation();
      ~logImplementation();

    private:
      const char* errorToText(ERROR_CODE value);

      // Held for the whole of one line's delivery — the handler call included.
      // See the class notes: this is the sink's lock, not a general lock on the
      // object.
      std::mutex sinkMutex;

      // Opens logFile on the first line bound for it (issue #1413): never at
      // construction, never while a handler is installed, never with an empty
      // logFileName (the file sink switched off). A failed open is not retried
      // until the path changes or the file is closed, so an unwritable path
      // costs one attempt, not one per line. Caller holds sinkMutex.
      bool ensureLogfileOpen();
      // Writes the end marker and closes logFile if it is open. Caller holds
      // sinkMutex.
      void closeLogfileLocked();

      logHandler* handler; // guarded by sinkMutex
      std::ofstream logFile; // guarded by sinkMutex
      bool logFileOpenFailed = false; // guarded by sinkMutex

      // Read on every emit from every engine thread and written by any of them
      // through setLevel(), but it gates the message rather than delivering it:
      // an atomic keeps the filter itself race-free without dragging the level
      // check inside the sink's lock.
      std::atomic<ERROR_LEVEL> level;

      // Configuration, not sink state: written by setLogfile() under the lock
      // (and read under it by ensureLogfileOpen()); empty means no file sink
      // (it swaps the stream) and read back by getLogfile(). getLogfile()
      // returns a reference that outlives any lock this class could take, so
      // synchronising the read here would buy the caller nothing — setting the
      // log file is a control-thread, between-runs operation.
      std::string logFileName;

      Bool toDebugger;
    };

    logImplementation& LogImpl();

    /**
     *  The text as one line of plain, valid, visually honest UTF-8, built into
     *  a new string by a single pass over the raw one (issues #1316, #1325).
     *  A file name or patch string carrying a line break would otherwise forge
     *  extra lines in the log file or in a host's log view (cppsecurity:S5145).
     *
     *  - C0 controls and DEL: `\n`, `\r` and `\t` by name, the rest as `\xHH`.
     *  - Bytes that are not part of well-formed UTF-8: `\xHH`, one byte at a
     *    time, so a raw 0x9B (8-bit CSI) or a truncated sequence cannot
     *    desynchronise the decoder of whoever reads the line.
     *  - C1 controls (NEL among them), U+2028, U+2029 and the bidi controls:
     *    `\u{XXXX}`.
     *  - Everything else, printable ASCII and valid UTF-8 text such as an
     *    accented file name, comes out unchanged.
     *
     *  `logMessage()` applies it to every line, so every sink is covered. A
     *  call site that formats untrusted text (a file name, a patch's path) into
     *  a message may apply it too, at the point of formatting: the output is
     *  a fixed point, so sanitizing twice changes nothing.
     *
     *  Allocates, so it may throw `std::bad_alloc`. Never on the audio thread:
     *  `SanitizeLogTextInto()` is the form for that.
     */
    std::string SanitizeLogText(const std::string& text);

    /** What `SanitizeLogTextInto()` took and wrote. */
    struct sanitizedLogText {
      std::size_t consumed; ///< input bytes taken; less than the length when cut
      std::size_t written; ///< bytes written to the buffer, the terminator excluded
    };

    /**
     *  `SanitizeLogText()` into a fixed buffer, for text formatted into a log
     *  line where the heap is off limits: the audio thread, or a path that
     *  must not throw (issue #1388). Same escapes, same loop.
     *
     *  Writes at most `capacity - 1` bytes and a terminator to `out`. An
     *  escape or a UTF-8 sequence is written whole or not at all, so a cut
     *  never leaves half of one, and the output is still a fixed point of
     *  `SanitizeLogText()`. `consumed < length` means the text was cut there.
     *  A null `text` writes the empty string; a null `out` or a zero
     *  `capacity` writes nothing.
     *
     *  No allocation, no lock, no I/O: safe on any thread.
     */
    sanitizedLogText SanitizeLogTextInto(const char* text, std::size_t length, char* out,
                                         std::size_t capacity) noexcept;

    /**
     *  Exception-safe log entry point for destructors and other noexcept
     *  contexts (issue #433). This is the only form of logging a destructor
     *  may use.
     *
     *  A destructor is implicitly noexcept, so the house guard
     *  `catch (...) { LogImpl().emit(...); }` was not itself safe: `emit()`
     *  builds a std::string and hands it to a possibly user-supplied sink, and
     *  either can throw straight back out of the catch block and call
     *  std::terminate() — the exact failure the guard was added to prevent.
     *
     *  Two properties make this one safe where `emit()` is not:
     *
     *  - It takes a `const char*`, not a `const std::string&`. Nothing is
     *    allocated in the caller's frame, so no part of the call expression
     *    can throw from outside the internal try block. `info` may be nullptr.
     *  - It is inert after the logger's own static teardown. Both this and the
     *    callers that need it are reached through function-local statics whose
     *    relative destruction order is unspecified, so a call arriving after
     *    ~logImplementation() is dropped rather than touching a destroyed
     *    object — the use-after-free class issue #298 fixed and the ASan
     *    lifecycle gate guards. That is what lets ~MIDI::outSender() report a
     *    failure at all, where PR #432 had to stay silent.
     *
     *  It allocates, and since #820 it also takes the sink's mutex for the
     *  moment the line is written, exactly as `emit()` does — this is the same
     *  path, entered safely, not a cheaper one. Neither matters here: this path
     *  is teardown-only and never the audio callback, which reaches the log
     *  through `rtLogQueue` instead.
     */
    void EmitNoThrow(ERROR_CODE value, const char* info) noexcept;
  } // namespace INTERNAL
} // namespace YSE

#endif // LOGIMPLEMENTATION_H_INCLUDED
