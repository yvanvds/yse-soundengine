/*
  ==============================================================================

    log.h
    Created: 28 Jan 2014 4:13:37pm
    Author:  yvan

  ==============================================================================
*/

#ifndef LOG_H_INCLUDED
#define LOG_H_INCLUDED

#include <string>
#include "headers/defines.hpp"
#include "headers/enums.hpp"

namespace YSE {

  /**
   *  @brief Base class for custom log sinks.
   *
   *  Subclass and override ``AddMessage`` to route log output somewhere other
   *  than the default log file — for example an in-game console or a
   *  third-party telemetry system. Register the instance with
   *  ``log::setHandler``.
   *
   *  Several engine threads log, but the engine delivers one line at a time:
   *  ``AddMessage`` is never entered from two threads at once, so a handler may
   *  keep ordinary unsynchronised state (issue #820). The message may arrive on
   *  any of those threads, and the engine holds its sink lock for the duration
   *  of the call — so a handler must not log back into ``YSE::Log()``, and
   *  should hand anything slow to a thread of its own rather than block here.
   *
   *  A message is plain text, a single line, and valid UTF-8 (issues #1316,
   *  #1325), so text from outside the engine, such as a file name or a patch
   *  string, cannot forge extra log lines or display as something it is not:
   *
   *  - C0 control characters and DEL arrive as visible backslash escapes:
   *    ``\n``, ``\r`` and ``\t`` by name, the rest as ``\xHH``.
   *  - Bytes that are not well-formed UTF-8 arrive as ``\xHH``, one per byte.
   *  - C1 controls (U+0080 to U+009F, including NEL), the line and paragraph
   *    separators U+2028 and U+2029, and the bidirectional controls (U+061C,
   *    U+200E, U+200F, U+202A to U+202E, U+2066 to U+2069) arrive as
   *    ``\u{XXXX}``.
   *  - All other text, including non-ASCII such as an accented file name,
   *    arrives unchanged. Backslashes are not doubled, so the escapes are a
   *    display safeguard, not a reversible encoding.
   *
   *  The message is not escaped for any markup language. A host that renders
   *  it as HTML, rich text or another markup must escape it itself.
   */
  class API logHandler {
  public:
    /** @brief Called by the engine for every log message. Default implementation discards it.
     *
     *  Called with the engine's log sink serialised: never concurrently with
     *  itself, and never re-entrantly from inside this call. */
    virtual void AddMessage(const std::string&) {}
    virtual ~logHandler() {}
  };

  /**
   *  @brief Singleton logging facility.
   *
   *  By default the engine writes messages to a text file, ``YSElog.txt``,
   *  in the process working directory. Use ``setLogfile`` to redirect that
   *  file or switch it off, or ``setHandler`` to bypass the file entirely and
   *  feed log lines into your own sink.
   *
   *  The file is opened on the first message written to it, never while a
   *  handler is installed, and ``System().close()`` closes it. A message
   *  bound for the file after that opens it again, appending.
   *
   *  @note Logging is only active between ``System().init()`` and
   *        ``System().close()``.
   *  @see YSE::Log
   */
  class API log {
  public:
    /** @brief Send an application-level message to the YSE log.
     *
     *  The message is tagged ``app message`` and emitted at error log level
     *  so it survives filters set above ``EL_DEBUG``.
     */
    log& sendMessage(const char* msg);

    /** @brief Set the active log level.
     *
     *  Defaults to ``EL_DEBUG`` in debug builds and ``EL_ERROR`` in release
     *  builds. Messages above the chosen level are dropped.
     */
    log& setLevel(ERROR_LEVEL value);

    /** @brief Current log level. */
    ERROR_LEVEL getLevel();

    /** @brief Install a custom log handler.
     *
     *  Replaces the default file-based sink. Pass ``nullptr`` to restore the
     *  default behaviour.
     */
    log& setHandler(logHandler* handler);

    /** @brief Change the path of the default log file.
     *
     *  Defaults to ``YSElog.txt``, a path relative to the process working
     *  directory. Closes the current file if it is open; the new one is
     *  opened, in append mode, by the first message written to it. An empty
     *  path switches the file sink off: messages then reach only a handler
     *  installed with ``setHandler``. While a handler is installed the file is
     *  not written, and not opened.
     */
    log& setLogfile(const char* path);

    /** @brief Current log file path. */
    const char* getLogfile();
  };

  /** @brief Access the singleton logging object. */
  API log& Log();
} // namespace YSE

#endif // LOG_H_INCLUDED
