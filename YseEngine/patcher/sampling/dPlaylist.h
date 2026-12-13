#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include "../pObject.h"
#include "../io/fileBacklog.h"
#include "../io/fileScheduler.h"
#include "../../dsp/sampling/filePlaylist.hpp"

namespace YSE {
  namespace PATCHER {

    /**
     *  @brief ``~playlist``: a list of sound files with selections, played
     *         from disk one clip at a time, wrapping ``DSP::filePlaylist``
     *         (issue #1158).
     *
     *  Ported from Max's ``playlist~``. The engine holds the list and the
     *  playback; the host draws them, from the GUI value below, and turns
     *  the mouse into the messages here. The wrapper only maps pins,
     *  messages and parameters onto the DSP class.
     *
     *  - Parameters: ``channelcount`` (1 to 64, default 2), then Max's
     *    attributes ``loop``, ``speed``, ``timestretch``, ``pitchshift``,
     *    ``pitchshiftcent``, ``quality`` (0 to 3), ``loopreport`` and
     *    ``reportprogress``; a message of the same name changes one until
     *    the patch is loaded again.
     *  - Inlet 0: ``0`` stops, a number above 0 plays that clip (from 1).
     *    The words ``append <file> [place]``, ``remove <clip>``, ``clear``,
     *    ``move <clip> <place>``, ``selection [clip] <start> <end>`` (0 to
     *    1; without a clip, every clip; a clip alone clears its
     *    selection), ``selectionms`` (the same in ms), ``setclip <clip>
     *    <attribute> [value]``, ``next``, ``pause``, ``resume``,
     *    ``getcontent`` and the parameters by name arrive here too.
     *  - Outlets: one signal per channel; the playhead signal (clip number
     *    plus how far into its file); notifications ``start <clip>
     *    <name>``, ``done <clip> <name>``, ``loopnotify <clip> <name>``
     *    (with ``loopreport``) and ``progress <clip> <0-1>`` (with
     *    ``reportprogress``); last, ``getcontent``'s answer: ``clips
     *    <count>``, then per clip ``clip <n> <name> <file> <length ms>
     *    <start ms> <end ms>`` followed by its own settings as ``<name>
     *    <value>`` pairs.
     *
     *  ### Files are opened in the background
     *
     *  ``append``, ``remove``, ``clear``, ``move``, ``selection``,
     *  ``selectionms`` and ``setclip`` copy their words into a fixed record
     *  and hand it to the patcher's ``fileScheduler`` (wait-free, no
     *  allocation); an appended file's name goes through the host's path
     *  resolver (issue #1255). The task finds the playlist by id, so it
     *  survives the object's deletion. A transport message (a clip number,
     *  ``next``, ``pause``, ``resume``) and ``getcontent`` wait until those
     *  tasks have finished, so ``append song.wav, 1`` plays the song. What
     *  the audio thread let go is freed by a further task.
     *
     *  Limits, the scheduler's: at most ``fileScheduler::CAPACITY`` requests
     *  in flight per patcher, results only while the patcher renders,
     *  nothing outside a patcher. A message that finds them all taken (a
     *  message box of ``append`` lines) waits in the object, as
     *  ``~buffer``'s do (issues #1374, #1377): up to
     *  ``FILE_BACKLOG_CAPACITY``, in order, moved on by the block poll, and
     *  a transport message waits for it too. Only one past those is lost,
     *  counted in the scheduler's ``Dropped()`` and logged. A refused, lost
     *  or failed request counts in ``FailedTasks``.
     *
     *  **GUI value**, read only: ``<serial> <clips> <playing> <paused>
     *  <where>`` and then per clip ``<name> <length ms> <start ms> <end
     *  ms>``. ``serial`` counts the changes to the list; ``playing`` is the
     *  clip that plays (0: none), ``where`` how far into its file (0 to
     *  1). Host reads take only the list's own lock, never one the audio
     *  thread takes. The whole read copies the list once, so its clips are
     *  one state of it; ``serial`` is read before them, never newer. A cell
     *  read copies only the clip the cell is in (issue #1391), so a host
     *  can read every cell each frame; as the GUI value protocol allows,
     *  cells read one call at a time can mix two states of the list, and a
     *  cell past the clips the list holds now is empty.
     *
     *  **Saving.** The parameters, and the clips with their files,
     *  selections and settings; loading opens them again. A clip's file is
     *  saved as the name ``append`` gave it, not the path the host's
     *  resolver answered, and loading asks the resolver about each saved
     *  name again, one clip at a time, so a project that moved finds its
     *  files (issue #1392). Until the last has landed a transport message
     *  waits, and a save keeps the clips not yet restored as they were
     *  saved: each clip once, whatever messages edit the list meanwhile, as
     *  a restored clip is placed under a lock the save copies the list
     *  under (issue #1405), so a save made then waits for that one file to
     *  load. Without a resolver, loading opens the files at once, as an
     *  absolute path always was. A name is one word, as ``append`` makes
     *  it: a loaded name's whitespace becomes ``_``, so the GUI value and
     *  the notifications keep one word per name.
     *
     *  Not mapped: the colours, ``candycane``, ``clipheight``,
     *  ``expansion``, ``showname``, ``waveformdisplay``, the shadow and
     *  ``style`` are drawing; ``allowreorder``, ``drag`` and ``mouse`` are
     *  how the host's mouse reaches the messages above (a drag is ``move``
     *  or ``append``); see the class for the rest.
     */
    PATCHER_CLASS(dPlaylist, YSE::OBJ::D_PLAYLIST)
    _DO_MESSAGES
    _DO_CALCULATE

    _PARM_PARSE

    _INT_IN(SetClip)
    _FLOAT_IN(SetClipFloat)
    _LIST_IN(SetList)

    ~dPlaylist() override;
    dPlaylist(const dPlaylist&) = delete;
    dPlaylist& operator=(const dPlaylist&) = delete;
    dPlaylist(dPlaylist&&) = delete;
    dPlaylist& operator=(dPlaylist&&) = delete;

    // Read only: no _HAS_GUI_CELLS, which promises the write half.
    std::string GetGuiValue() override;
    unsigned int GetGuiValueCount() const override;
    std::string GetGuiValueAt(unsigned int index) override;

    void SetParent(pObject* newParent) override;
    void DeliverFileResult(const fileResult& result, YSE::THREAD thread) override;
    void FlushArmedMessages(YSE::THREAD thread) override;
    bool DumpState(nlohmann::json::value_type& json) override;
    void RestoreState(const nlohmann::json::value_type& json) override;

    /** @brief The cells before the clips in the GUI value. */
    static constexpr unsigned int HEAD_CELLS = 5;
    /** @brief The cells of each clip. */
    static constexpr unsigned int CLIP_CELLS = 4;

    /** @brief The DSP class. Its audio-thread state only while no block
     *         runs (tests). */
    DSP::filePlaylist& Playlist() {
      return *list;
    }

    /** @brief The number of signal outlets for the file's channels. */
    int Channels() const {
      return channelCount;
    }

    /** @brief Requests refused by the scheduler or lost, or that failed.
     *         Diagnostics and tests. */
    std::uint64_t FailedTasks() const {
      return failed.load(std::memory_order_relaxed);
    }

    /** @brief Messages waiting for a scheduler slot (issue #1377). Any
     *         thread; tests. */
    std::size_t Waiting() const;

    /** @brief Yes: the poll moves waiting messages into the slots the file
     *         results have freed (issue #1377). The poll's ``Calculate`` is
     *         told ``T_GUI`` and renders nothing. */
    bool WantsBlockPoll() const override {
      return true;
    }

    // What the object and its tasks share, found by id (issue #1405).
    struct state;

  private:
    struct plTask;
    struct restoreEntry;
    static bool RunTask(char* args, std::size_t argBytes);
    static bool RunPathTask(char* args, std::size_t argBytes, const char* path);

    void ShapePorts();
    // Hand `task` to the scheduler, its file through the resolver, or queue
    // it behind the messages already waiting (issue #1377); `text` names it
    // in a loss's log line. Any thread, no allocation. False when refused or
    // lost.
    bool Submit(plTask& task, const std::string& text);
    bool Submit(plTask& task, const char* text, std::size_t textLength);
    // Send the next saved clip a load restores through the host's resolver
    // (issue #1392). RestoreState, then the audio thread. No allocation.
    bool ContinueRestore();
    // RELEASE, which a later block asks for again while its flag is down:
    // it never waits, and a full table loses nothing. Audio thread.
    bool SubmitRelease(plTask& task);
    FILE_REQUEST Offer(fileScheduler& io, plTask& task, FILE_POLICY policy = FILE_POLICY::CURRENT);
    void Post(int what, int clip = 0);

    // Made at construction, never replaced; `list` is its playlist.
    std::shared_ptr<state> shared;
    DSP::filePlaylist* list = nullptr;
    std::uint64_t id = 0; // how a task finds the playlist

    // Parameters. channelCount is written by PARM_PARSE only, before any
    // audio thread sees the object (a change of argument rebuilds it); the
    // others are read by the next block.
    int channelCount = 2;
    aInt loop;
    aFlt speed;
    aInt timeStretch;
    aFlt pitchShift;
    aFlt pitchShiftCents;
    aInt quality;
    aInt loopReport;
    aInt reportProgress;

    // A transport request for the next block that has no task in flight;
    // the clip is stored before the request. The last one wins.
    std::atomic<int> request{0};
    std::atomic<int> requestClip{0};
    std::atomic<bool> contentWanted{false};

    // Tasks requested and not yet delivered, the ones a transport request
    // waits for.
    std::atomic<int> inFlight{0};
    std::atomic<bool> releaseQueued{false};
    std::atomic<std::uint64_t> failed{0};

    // Messages that found every slot taken (issue #1377), counted in
    // `inFlight` while they wait.
    std::unique_ptr<fileBacklog<plTask>> backlog;
    fileLossNotice notice;

    // The saved clips a load restores through the host's resolver (issue
    // #1392): filled by RestoreState before the object is published, then
    // read only. `restoreNext` is the next to send, `restorePlaced` counts
    // those restored, so the next goes after them; advanced by the audio
    // thread. Which ones a save still writes as saved is the shared state's
    // (issue #1405).
    std::vector<restoreEntry> restoring;
    std::size_t restoreNext = 0;
    int restorePlaced = 0;

    // What the last block has for FlushArmedMessages to send. Audio thread.
    Int startedClip = 0;
    Int doneClip = 0;
    Int loopedClip = 0;
    Int progressClip = 0;
    Flt progressValue = 0.f;
    bool contentPending = false;
    std::string line; // reserved at construction
  };

} // namespace PATCHER
} // namespace YSE
