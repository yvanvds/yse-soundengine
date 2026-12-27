#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include "../pObject.h"
#include "../io/fileBacklog.h"
#include "../io/fileScheduler.h"
#include "../../dsp/sampling/fileStreamPlayer.hpp"

namespace YSE {
  namespace PATCHER {

    /**
     *  @brief ``~sflist``: cues of sound files, kept under a name for
     *         ``~sfplay`` objects to play, holding a ``DSP::fileStreamCues``
     *         (issue #1155).
     *
     *  Ported from Max's ``sflist~``. Every ``~sfplay`` created with this
     *  name (or sent ``set <name>``) plays these cues, each through streams
     *  of its own, and opens them again when they change. A control object:
     *  no signal processing, and no outlets, as in Max.
     *
     *  - Arguments: ``name buffersize``. ``buffersize`` is read and has no
     *    effect: the engine's stream buffers are a fixed size.
     *  - Inlet 0: ``open <file>`` (the file a ``preload`` without one
     *    uses), ``fclose [file]`` (its cues removed; none: the open file),
     *    ``preload <cue> [file] [start ms] [end ms] [direction] [speed]``,
     *    ``preloadn`` (start and end from 0 to 1), ``clear [cues]`` and
     *    ``embed <0/1>``.
     *
     *  Each message is a ``fileScheduler`` task (files through the host's
     *  path resolver, issue #1255), since checking a file blocks; the task
     *  finds the table by name. Without a name there is nothing for an
     *  ``~sfplay`` to find, and the messages do nothing.
     *
     *  A message that finds every scheduler slot taken (a message box of
     *  ``preload`` lines) waits in the object, as ``~buffer``'s do (issues
     *  #1374, #1377): up to ``FILE_BACKLOG_CAPACITY``, in order, moved on by
     *  the block poll. Only one past those is lost, counted in
     *  ``FailedTasks()`` and the scheduler's ``Dropped()``, and logged.
     *
     *  **Saving.** The arguments are saved; with ``embed 1`` the cues and
     *  the open file too, and loading defines them again in a table that
     *  has none yet.
     */
    PATCHER_CLASS(dSflist, YSE::OBJ::D_SFLIST)
    _DO_MESSAGES
    _DO_CALCULATE

    _PARM_CLEAR
    _PARM_PARSE

    ~dSflist() override;
    dSflist(const dSflist&) = delete;
    dSflist& operator=(const dSflist&) = delete;
    dSflist(dSflist&&) = delete;
    dSflist& operator=(dSflist&&) = delete;

    void SetParent(pObject* newParent) override;

    // The copies a synth plays use these cues (issue #1479).
    std::shared_ptr<const void> SharedContent() const override {
      return tableName.empty() ? nullptr : table;
    }
    void DeliverFileResult(const fileResult& result, YSE::THREAD thread) override;
    bool DumpState(nlohmann::json::value_type& json) override;
    void RestoreState(const nlohmann::json::value_type& json) override;

    /** @brief The table. Tests. */
    const std::shared_ptr<DSP::fileStreamCues>& Cues() const {
      return table;
    }

    /** @brief Requests refused or lost, or whose file could not be opened.
     *         Diagnostics and tests. */
    std::uint64_t FailedTasks() const {
      return failed.load(std::memory_order_relaxed);
    }

    /** @brief Messages waiting for a scheduler slot (issue #1377). Any
     *         thread; tests. */
    std::size_t Waiting() const;

    /** @brief Yes: the poll moves waiting messages into the slots the file
     *         results have freed (issue #1377). */
    bool WantsBlockPoll() const override {
      return true;
    }

  private:
    struct listTask;
    static bool RunTask(char* args, std::size_t argBytes);
    static bool RunPathTask(char* args, std::size_t argBytes, const char* path);
    // Send `task` to the scheduler, or queue it behind the messages already
    // waiting (issue #1377). `text` names it in a loss's log line. Any
    // thread, no allocation.
    bool Submit(listTask& task, const std::string& text);
    FILE_REQUEST Offer(fileScheduler& io, listTask& task,
                       FILE_POLICY policy = FILE_POLICY::CURRENT);

    std::string tableName; // argument
    int bufferSize = 0; // argument, without effect
    // Made by PARM_PARSE, before any other thread sees the object.
    std::shared_ptr<DSP::fileStreamCues> table;
    aInt embed;
    std::atomic<std::uint64_t> failed{0};
    // Messages that found every slot taken (issue #1377).
    std::unique_ptr<fileBacklog<listTask>> backlog;
    fileLossNotice notice;
  };

} // namespace PATCHER
} // namespace YSE
