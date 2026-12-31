#pragma once

#include "math/gExprEval.h"
#include "outlet.h"
#include "pAtomList.h"
#include "pSelector.h"
#include "sendTexts.h"
#include "textTurns.h"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>

namespace YSE {
  namespace PATCHER {

    class pObject;

    /** @brief The texts of the process that most objects send from (``ProcessTexts``): each
     *         has room for as much as an ``AtomList`` renders. */
    inline sendTexts& ShortTexts() {
      return ProcessTexts<AtomList::RENDER_CAPACITY>();
    }

    /** @brief The same, for a list of 256 numbers in their longest spelling. An object that
     *         uses these calls this in its constructor too, as the first call allocates them. */
    inline sendTexts& LongTexts() {
      return ProcessTexts<AtomList::MAX_ATOMS* static_cast<std::size_t>(kExprValueTextMax)>();
    }

    /** @brief The set with room for a text of @p length characters. */
    inline sendTexts& TextsFor(std::size_t length) {
      return length <= AtomList::RENDER_CAPACITY ? ShortTexts() : LongTexts();
    }

    /**
     *  @brief One message at a time in an object, and none lost when two threads meet in it
     *         (issue #1714).
     *
     *  An object that has one returns it from ``pObject::Turns``, and that is all there is to
     *  it. Its inlets hand every message to ``Take``, which calls the handler (and
     *  ``Calculate``, after a message on the hot inlet) right away or, when another thread is
     *  busy in the object, on that thread after its own message (``textTurns``). So a handler
     *  is alone in the object, and all that it sends for one message comes out together.
     *
     *  What comes back from an outlet on the same thread is carried out at once, inside the
     *  send. So what a handler still needs after a send, a text that is being sent included,
     *  can't be in a member of the object: a text is a ``turnText``.
     *
     *  Never waits, never allocates after construction.
     */
    class objectTurns {
    public:
      /** @brief What a message is, in ``textMessage::what``. ``WORDS`` is one for
       *         ``pObject::SetMessage``. */
      enum : int { BANG, INT, FLOAT, LIST, WORDS };

      /** @brief For an object with numbers on cold inlets that a message on the hot one uses. */
      enum class cold : std::uint8_t {
        LAST, //!< the last number of any thread
        OF_EVENT //!< ``Own`` tells what came in during the event of that message (``coldRow``)
      };

      /** @brief Control thread. */
      explicit objectTurns(cold keeps = cold::LAST) : keeps_(keeps) {
        ShortTexts();
      }

      /** @brief For ``inlet``, which knows the handlers. */
      void Take(pObject& object, const textMessage& message, YSE::THREAD thread);

      /** @brief The number that the event of this message brought to @p inlet, whatever other
       *         threads sent there. False when it brought none. Only in a handler, and only
       *         with ``cold::OF_EVENT``. */
      bool Own(int inlet, float& value) const;

      /** @brief For a list on the hot inlet that has a number for another one as well. */
      void SetOwn(int inlet, float value);

      /** @brief ``textTurns::Again``, for a handler of an object with ``_USES_STORE``. */
      bool Again(pObject& object, int step = 0) {
        return turns_.Again(object, step);
      }

      /** @brief ``textTurns::Step``. */
      int Step() const {
        return turns_.Step();
      }

      /** @brief ``textTurns::Resume``. */
      void Resume(pObject& object, YSE::THREAD thread);

      /** @brief How many messages found no place: to wait in (``waitingText``), or for their
       *         text (``turnText``). Any thread. */
      std::uint64_t Dropped() const {
        return dropped_.load(std::memory_order_relaxed);
      }

      void CountDrop() {
        dropped_.fetch_add(1, std::memory_order_relaxed);
      }

    private:
      textTurns turns_;
      std::atomic<std::uint32_t> dropped_{0};
      cold keeps_;
    };

    /** @brief A text to send from, for as long as this lives: one of those of the process. */
    class turnText {
    public:
      explicit turnText(objectTurns& turns, sendTexts& from = ShortTexts()) : lease_(from) {
        if (lease_.Get() == nullptr)
          turns.CountDrop();
        else
          lease_.Get()->clear();
      }

      /** @brief Empty at first. Null when every text is taken: that is counted on
       *         ``objectTurns::Dropped``, and the caller sends nothing. */
      std::string* Get() const {
        return lease_.Get();
      }

    private:
      sendTexts::lease lease_;
    };

    /** @brief ``SendAtom`` from a text of the send, which a number does not need. */
    inline void SendAtom(outlet& out, const char* text, std::size_t length, objectTurns& turns,
                         YSE::THREAD thread) {
      float number = 0.f;
      if (length == 0 || ReadNumericToken(text, length, number)) {
        std::string unused;
        SendAtom(out, text, length, unused, thread);
        return;
      }
      const turnText sent(turns);
      if (sent.Get() != nullptr) SendAtom(out, text, length, *sent.Get(), thread);
    }

    /** @brief ``SendAtoms`` from a text of the send. */
    inline void SendAtoms(outlet& out, const AtomList& list, objectTurns& turns,
                          YSE::THREAD thread) {
      if (list.Empty()) return;
      if (list.Size() == 1) {
        SendAtom(out, list.AtomText(0), list.AtomLength(0), turns, thread);
        return;
      }
      const turnText sent(turns);
      if (sent.Get() != nullptr) SendAtoms(out, list, *sent.Get(), thread);
    }

  } // namespace PATCHER
} // namespace YSE
