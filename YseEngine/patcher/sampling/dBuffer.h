#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include "../pObject.h"
#include "../io/fileScheduler.h"
#include "../../dsp/sampling/sampleBuffer.hpp"
#include "../../utils/mpmcQueue.hpp"
#include "bufferMessage.h"

namespace YSE {
  namespace PATCHER {

    /**
     *  @brief ``~buffer``: a named sample buffer, wrapping
     *         ``DSP::sampleBuffer`` (issue #1039).
     *
     *  Ported from Max's ``buffer~``. The buffer itself is a
     *  ``DSP::sampleBuffer`` in ``DSP::sampleBufferRegistry``, so the names
     *  are process-wide: every patcher, every ``~poly`` voice and the C++
     *  host see the same ``drums``. A ``~buffer`` with no name has a private
     *  buffer that nothing else can reach.
     *
     *  - Arguments: ``name [file] [duration-ms] [channels]``, as in Max. A
     *    number in the second place is the duration. The arguments are
     *    applied when the object is created, on the control thread: the
     *    size first, then, once the object joins a patcher, the file (read
     *    synchronously, so a loaded patch has its samples). While the host
     *    has a path resolver installed (issue #1255) the file is read like
     *    a ``read`` message instead, in the background, after the resolver
     *    has answered. A ``~buffer`` with only a name adopts whatever the
     *    buffer already holds.
     *  - Messages (left inlet): ``read``, ``replace``, ``readagain``,
     *    ``write``, ``writewave``, ``writeaiff``, ``writeflac``, ``clear``,
     *    ``fill``, ``apply``, ``normalize``, ``setsize``, ``sizeinsamps``,
     *    ``crop``, ``crop_samples``, ``duplicate``, ``sr``, and the queries
     *    ``getsamps``, ``getsize``, ``getsr``, ``getchans``.
     *  - Outlet 0: a bang when a ``read``, ``replace`` or ``readagain`` has
     *    finished.
     *  - Outlet 1: the answer to a query, as ``samps 44100``, ``size
     *    1000.``, ``sr 44100.``, ``chans 2``.
     *
     *  ### Every message is background work
     *
     *  A message handler runs on whichever thread dispatched it, often the
     *  audio thread, and every one of these messages allocates (a change
     *  builds new storage) or touches the disk. So a handler only packs the
     *  message into a fixed record and hands it to the patcher's
     *  ``fileScheduler`` as a ``TASK`` (wait-free, no allocation). The
     *  background pool runs the tasks one at a time in the order they were
     *  sent, so ``clear`` then ``fill 1`` then ``getsamps`` happen in that
     *  order and the query sees both. The result (a bang, a query's answer)
     *  comes back at the top of a later block, like any file result.
     *
     *  The task finds the buffer by its ``id`` in the registry, never through
     *  this object, which a live edit may delete while the task runs.
     *
     *  ### More messages than the scheduler has slots (issue #1374)
     *
     *  The scheduler has ``fileScheduler::CAPACITY`` slots per patcher, and a
     *  slot stays taken until a render has delivered its result, long after
     *  the job has run. One message box can send more than that. So a message
     *  that finds no slot is not lost: it waits in this object's own queue
     *  of ``BACKLOG_CAPACITY`` records, allocated at construction, and once a
     *  message waits, every later one queues behind it, so the order sent is
     *  the order run. The block poll (``WantsBlockPoll``) offers the oldest
     *  to the scheduler at the top of each block, after the file results
     *  have freed their slots, and moves as many as find room.
     *
     *  Only a message that finds that queue full too is lost. It is counted
     *  in ``Dropped()`` and in the scheduler's ``Dropped()`` (which the C API
     *  reports as ``yse_patcher_file_requests_dropped``), and it is logged
     *  through the real-time log queue, naming the object and the message,
     *  at most one line per log drain per object.
     *
     *  Other limits that come from the scheduler: results only while the
     *  patcher renders (a waiting message moves only then, too), and nothing
     *  at all for an object outside a patcher or with the engine stopped. A
     *  message still waiting here when the object is deleted is lost with
     *  it.
     *
     *  Not ported: ``set`` / ``name`` (renaming from a message would look a
     *  name up on the audio thread; change the argument instead), the
     *  display window (``open``, ``wclose``, ``bang``), ``import`` /
     *  ``importreplace`` (``read`` already reads every format the engine
     *  decodes), ``readraw``, ``samptype``, ``replacechannel``, ``trim``,
     *  ``clearlow``, ``enumerate``, ``printmodtime``, ``fill sinc``, and the
     *  file-format attributes (the format follows the message or the file's
     *  extension).
     */
    PATCHER_CLASS(dBuffer, YSE::OBJ::D_BUFFER)
    _DO_MESSAGES
    _DO_CALCULATE

    _PARM_CLEAR
    _PARM_PARSE

    void SetParent(pObject* newParent) override;
    void DeliverFileResult(const fileResult& result, YSE::THREAD thread) override;

    /** @brief The buffer this object names. Control thread, tests. */
    const std::shared_ptr<DSP::sampleBuffer>& Buffer() const {
      return buffer;
    }

    /** @brief Tasks that ran and failed (a missing file, a crop outside the
     *         buffer). Diagnostics and tests. */
    std::uint64_t FailedTasks() const {
      return failed.load(std::memory_order_relaxed);
    }

    /** @brief Most messages that wait for a scheduler slot (issue #1374). */
    static constexpr std::size_t BACKLOG_CAPACITY = 64;

    /** @brief Messages waiting for a scheduler slot. Any thread; tests. */
    std::size_t Waiting() const {
      return waiting.load(std::memory_order_acquire);
    }

    /** @brief Messages lost because the wait queue was full, or refused by
     *         the scheduler outright (issue #1374). Diagnostics and tests. */
    std::uint64_t Dropped() const {
      return dropped.load(std::memory_order_relaxed);
    }

    /** @brief Yes: the poll moves waiting messages into the slots the file
     *         results have freed (issue #1374). One atomic load while
     *         nothing waits. */
    bool WantsBlockPoll() const override {
      return true;
    }

  private:
    // Control thread: bind `bufferName`, then apply the size argument and
    // keep the file argument for LoadArgumentFile.
    void Bind();
    void ApplyArguments();
    // Control thread, once the object has joined a patcher: read the file
    // argument — synchronously, or through the scheduler while a path resolver
    // is installed (issue #1255).
    void LoadArgumentFile();

    // Send `task` to the scheduler, or queue it behind the messages already
    // waiting (issue #1374). `text` names the message in a drop's log line.
    // False when it is lost. Any thread, no allocation.
    bool Submit(bufferMessage& task, const char* text, std::size_t textLength);
    // One offer to the scheduler. Any thread, no allocation.
    FILE_REQUEST Offer(fileScheduler& io, bufferMessage& task);
    // The block poll: offer the waiting messages, oldest first, until one
    // finds no slot. The patcher's render thread only: the one consumer.
    void DrainBacklog();
    // Count a lost message, and log it at most once per log drain.
    void ReportDrop(const char* text, std::size_t textLength, bool queueFull);

    // The fileTaskFunction: background pool, never touches the object.
    static bool RunTask(char* args, std::size_t argBytes);
    // The filePathTaskFunction behind read and write (issue #1255): the same
    // task, opening @p path instead of the name it carries when the host's
    // resolver gave one.
    static bool RunPathTask(char* args, std::size_t argBytes, const char* path);

    std::string bufferName;
    std::vector<std::string> rest; // [file] [duration] [channels]
    // The file argument, until LoadArgumentFile reads it.
    std::string argFile;
    int argChannels = -1;

    std::shared_ptr<DSP::sampleBuffer> buffer;
    std::uint64_t bufferId = 0; // set on the control thread before publication

    // `readagain`: the last read or replace, as it was sent. Written by the
    // message handlers only.
    char lastPath[fileScheduler::PATH_CAPACITY] = {};
    float lastStart = 0.f;
    float lastDuration = -1.f;
    int lastChannels = -1;
    bool lastReplace = false;

    // A query's answer, built here so sending it allocates nothing: the
    // capacity is reserved at construction.
    std::string reply;

    std::atomic<std::uint64_t> failed{0};

    // Messages that found every scheduler slot taken (issue #1374), in the
    // order sent. Any thread pushes; only the block poll pops.
    YSE::mpmcQueue<bufferMessage> backlog{BACKLOG_CAPACITY};
    // Messages in `backlog` plus `head`. Raised before the push and lowered
    // after the slot is armed, so a sender that reads 0 knows nothing older
    // is still waiting and may go straight to the scheduler.
    std::atomic<std::size_t> waiting{0};
    // The oldest waiting message, popped but not yet armed: the queue cannot
    // put one back. The block poll's alone.
    bufferMessage head;
    bool hasHead = false;

    std::atomic<std::uint64_t> dropped{0};
    // The RtLog tick of the last drop line, so a flood logs one per drain.
    std::atomic<std::uint64_t> dropNoticeTick{0};
  };

} // namespace PATCHER
} // namespace YSE
