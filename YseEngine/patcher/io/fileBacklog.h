#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include "fileScheduler.h"
#include "../../utils/mpmcQueue.hpp"

namespace YSE {
  namespace PATCHER {

    /**
     *  @brief How many requests one object keeps waiting for a
     *         ``fileScheduler`` slot (issues #1374, #1377).
     */
    constexpr std::size_t FILE_BACKLOG_CAPACITY = 64;

    /** @brief Why a file request was lost (issue #1377). */
    enum class FILE_LOSS : std::uint8_t {
      /** The scheduler refused it outright: a path empty or too long, data
       *  too large. */
      REFUSED,
      /** Every slot was taken, and the object does not keep requests. */
      SLOTS_BUSY,
      /** Every slot was taken, and the object's wait queue was full too. */
      QUEUE_FULL,
    };

    /**
     *  @brief The log line for an object's lost file requests (issue #1377),
     *         at most one per log drain, so a flood cannot fill the
     *         process-wide real-time log queue.
     *
     *  Built on the control thread, where the first use of the real-time log
     *  queue may allocate it. ``Report`` is then free of the heap and of
     *  locks on any thread, the audio callback included.
     */
    class fileLossNotice {
    public:
      fileLossNotice();

      /**
       *  @brief Post the line for one lost request, unless this notice
       *         posted one since the last log drain.
       *
       *  ``type`` is the object's (``~buffer``), ``name`` the name it was
       *  given, possibly empty. ``text`` is the message as it was sent; null
       *  for a request that waited, whose text is no longer known. Both are
       *  sanitized for the log, then cut at 64 bytes. Any thread, no
       *  allocation.
       */
      void Report(const char* type, const char* name, std::size_t nameLength, const char* text,
                  std::size_t textLength, FILE_LOSS why);

    private:
      // The RtLog tick of the last line.
      std::atomic<std::uint64_t> tick{0};
    };

    /**
     *  @brief Requests one object keeps while every ``fileScheduler`` slot
     *         is taken, in the order sent (issues #1374, #1377).
     *
     *  A slot stays taken until a render delivers its result, so a message
     *  box can send more requests than a patcher has slots. ``Submit`` offers
     *  a request to the scheduler, or, when every slot is taken or older
     *  requests already wait, copies it into a bounded queue allocated at
     *  construction. ``Drain``, from the object's block poll
     *  (``WantsBlockPoll``, after the file results have freed their slots),
     *  offers the waiting ones, oldest first, until one finds no slot.
     *
     *  ``Record`` is trivially copyable. The offer is a callable
     *  ``FILE_REQUEST(Record&, FILE_POLICY)`` that hands the record to the
     *  scheduler with ``OfferTask`` / ``OfferPathTask``, passing the policy
     *  on. That policy is the scheduler's ``Policy()`` when ``Submit`` was
     *  called, kept with a waiting record, so a resolver the host removes
     *  while the request waits still fails it (issue #1379). Neither half
     *  allocates or locks.
     */
    template <typename Record> class fileBacklog {
    public:
      /** @brief What became of a submitted request. */
      enum class SUBMIT : std::uint8_t {
        ARMED, ///< in a slot
        WAITING, ///< in the queue
        REFUSED, ///< refused outright, counted in the scheduler's Dropped()
        LOST, ///< the queue was full: counted in the scheduler's Dropped()
      };

      explicit fileBacklog(std::size_t capacity = FILE_BACKLOG_CAPACITY) : queue(capacity) {}

      /**
       *  @brief Send @p record, or queue it behind the requests already
       *         waiting. Any thread, any number of them.
       */
      template <class Offer> SUBMIT Submit(fileScheduler& io, Record& record, Offer&& offer) {
        // The request is made now, under the host's policy of now (issue
        // #1379), however long it waits for a slot.
        const FILE_POLICY policy = io.Policy();
        // Straight to the scheduler while nothing waits. Once one request
        // waits, every later one queues behind it, so none overtakes another.
        if (waiting.load(std::memory_order_acquire) == 0) {
          const FILE_REQUEST outcome = offer(record, policy);
          if (outcome == FILE_REQUEST::ARMED) return SUBMIT::ARMED;
          if (outcome == FILE_REQUEST::REFUSED) return SUBMIT::REFUSED;
        }
        waiting.fetch_add(1, std::memory_order_acq_rel);
        if (queue.try_push(entry{record, policy})) return SUBMIT::WAITING;
        waiting.fetch_sub(1, std::memory_order_acq_rel);
        io.CountDropped();
        return SUBMIT::LOST;
      }

      /**
       *  @brief Offer the waiting requests, oldest first, until one finds no
       *         slot. @p refused gets one the scheduler refused for good
       *         (already counted in its Dropped()). One thread only: the
       *         block poll. One atomic load while nothing waits.
       */
      template <class Offer, class Refused> void Drain(Offer&& offer, Refused&& refused) {
        while (waiting.load(std::memory_order_acquire) > 0) {
          // A sender may have raised the count and not pushed yet: its
          // request moves next block.
          if (!hasHead && !queue.try_pop(head)) return;
          hasHead = true;
          const FILE_REQUEST outcome = offer(head.record, head.policy);
          if (outcome == FILE_REQUEST::FULL) return; // the next block, then
          if (outcome == FILE_REQUEST::REFUSED) refused(head.record);
          // Lowered only now, after the arm, so a sender that reads 0 next
          // comes after this request.
          hasHead = false;
          waiting.fetch_sub(1, std::memory_order_acq_rel);
        }
      }

      /** @brief Requests waiting for a slot. Any thread. */
      std::size_t Waiting() const {
        return waiting.load(std::memory_order_acquire);
      }

    private:
      // A waiting request and the policy it was made under (issue #1379).
      struct entry {
        Record record;
        FILE_POLICY policy;
      };

      YSE::mpmcQueue<entry> queue;
      // Requests in `queue` plus `head`. Raised before the push and lowered
      // after the slot is armed, so a sender that reads 0 knows nothing older
      // is still waiting and may go straight to the scheduler.
      std::atomic<std::size_t> waiting{0};
      // The oldest waiting request, popped but not yet armed: the queue
      // cannot put one back. Drain's alone.
      entry head{};
      bool hasHead = false;
    };

    /**
     *  @brief The answer of an object that does not keep requests (issue
     *         #1377): a full table loses the request, so it is counted in the
     *         scheduler's ``Dropped()`` and logged like a refusal. True when
     *         the request is in a slot. Any thread, no allocation.
     */
    bool SettleFileRequest(fileScheduler& io, FILE_REQUEST outcome, fileLossNotice& notice,
                           const char* type, const char* text, std::size_t textLength);

  } // namespace PATCHER
} // namespace YSE
