#pragma once

#include "math/gExprEval.h"
#include "outlet.h"
#include "textTurns.h"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace YSE {
  namespace PATCHER {

    /**
     *  @brief For an object that makes a text of what comes in and sends it, as
     *         ``.prepend`` does: one message at a time, none lost when two threads meet
     *         in it, and a text to send from (issue #1710).
     *
     *  A handler hands its message to ``Bang``, ``Int``, ``Float`` or ``List``. That calls
     *  ``Owner::Carry(message, thread)``, right away or, when another thread is busy in the
     *  object, on that thread after its own message (``textTurns``). ``Carry`` is where the
     *  object reads and changes what it holds, and where it sends.
     *
     *  A message that comes back from the outlet on the same thread is carried out too,
     *  inside the send that it came from. That send still has to hand its text to the
     *  objects that come after, so what ``Carry`` sends is written in a ``text``: the one
     *  of the object, or one of ``PLACES`` for the whole process when that is in use.
     *
     *  Never waits, never allocates after ``Reserve``.
     */
    class textSender {
    public:
      /** @brief What a message is, in ``textMessage::what``. */
      enum : int { BANG, INT, FLOAT, LIST };

      /** @brief How many sends can be inside another send of the same object, in all
       *         objects together. One thread makes at most 64 (outlet.cpp, issue #236). */
      static constexpr std::size_t PLACES = 128;

      /** @brief Room for a text of @p capacity characters. Control thread only: from the
       *         constructor, or where the arguments are read. */
      void Reserve(std::size_t capacity);

      template <typename Owner> void Bang(Owner& owner, int inlet, YSE::THREAD thread) {
        Take(owner, {nullptr, 0, inlet, BANG}, thread);
      }
      template <typename Owner> void Int(Owner& owner, int value, int inlet, YSE::THREAD thread) {
        Take(owner, {nullptr, 0, inlet, INT, value}, thread);
      }
      template <typename Owner>
      void Float(Owner& owner, float value, int inlet, YSE::THREAD thread) {
        Take(owner, {nullptr, 0, inlet, FLOAT, 0, value}, thread);
      }
      template <typename Owner>
      void List(Owner& owner, const std::string& value, int inlet, YSE::THREAD thread) {
        Take(owner, {value.data(), value.size(), inlet, LIST, 0, 0.f, &value}, thread);
      }

      /** @brief A text to send, for as long as this lives. Only in ``Carry``. */
      class text {
      public:
        explicit text(textSender& sender);
        ~text();
        text(const text&) = delete;
        text& operator=(const text&) = delete;
        text(text&&) = delete;
        text& operator=(text&&) = delete;

        /** @brief Empty at first. Null when every place is taken: the message is
         *         counted on ``Dropped`` then, and the caller sends nothing. */
        std::string* Get() const {
          return text_;
        }

      private:
        textSender& sender_;
        std::string* text_ = nullptr;
        std::size_t place_ = PLACES; // PLACES is the text of the object
      };

      /** @brief What a message says, in @p digits when it is a number. Nothing for a
       *         bang. */
      static std::string_view Spell(const textMessage& message, char (&digits)[kExprValueTextMax]);

      /** @brief Sends a message on as what it came in as. Only in ``Carry``. */
      void PassOn(outlet& out, const textMessage& message, YSE::THREAD thread);

      /** @brief What the object sent last, but for a send inside another one. */
      const std::string& Last() const {
        return own_;
      }

      /** @brief How many messages found no place: to wait in (``waitingText``), or for
       *         their text (``PLACES``). Any thread. */
      std::uint64_t Dropped() const {
        return dropped_.load(std::memory_order_relaxed);
      }

    private:
      template <typename Owner>
      void Take(Owner& owner, const textMessage& message, YSE::THREAD thread) {
        if (!turns_.SendNested(owner, message, thread)) CountDrop();
      }

      void CountDrop() {
        dropped_.fetch_add(1, std::memory_order_relaxed);
      }

      textTurns turns_;
      std::string own_;
      std::atomic<std::uint32_t> dropped_{0};
      bool sending_ = false; // whether own_ is in use. Of the thread that is in Carry.
    };

  } // namespace PATCHER
} // namespace YSE
