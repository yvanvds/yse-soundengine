#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <string>

namespace YSE {
  namespace PATCHER {

    /**
     *  @brief Text to send from, one for every send that is under way (issue #1701).
     *
     *  An object copies what it sends with its guard held, and sends it after the
     *  release. With one member for that copy, a second send overwrites the text that
     *  the first one is still handing out: a send on another thread, or one that comes
     *  back from downstream.
     *
     *  Made with the object, so that a send allocates nothing. Never waits.
     */
    class sendTexts {
      struct Text {
        std::atomic<bool> taken{false};
        std::string text;
      };

    public:
      /** @param capacity The longest text, in characters. */
      explicit sendTexts(std::size_t capacity) {
        for (Text& text : texts_)
          text.text.reserve(capacity + 1); // c_str() needs one more
      }

      /** @brief One text, for as long as this lives. */
      class lease {
      public:
        explicit lease(sendTexts& owner) : text_(owner.Take()) {}
        ~lease() {
          if (text_ != nullptr) text_->taken.store(false, std::memory_order_release);
        }
        lease(const lease&) = delete;
        lease& operator=(const lease&) = delete;
        lease(lease&&) = delete;
        lease& operator=(lease&&) = delete;

        /** @brief Null when every text is taken. The caller then sends nothing. */
        std::string* Get() const {
          return text_ == nullptr ? nullptr : &text_->text;
        }

      private:
        Text* text_;
      };

    private:
      // As many as sends fit into one another on a thread (outlet.cpp, issue #236).
      static constexpr std::size_t COUNT = 64;

      Text* Take() {
        for (Text& text : texts_) {
          if (!text.taken.exchange(true, std::memory_order_acquire)) return &text;
        }
        return nullptr;
      }

      std::array<Text, COUNT> texts_;
    };

    /**
     *  @brief One set of texts of @p CAPACITY characters for the whole process, for an
     *         object of which every voice of a synth has its own copy (issue #1716).
     *
     *  The first call allocates it, so an object calls this in its constructor too. Never
     *  freed: a thread can still be sending when the process ends.
     */
    template <std::size_t CAPACITY> sendTexts& ProcessTexts() {
      static sendTexts* const texts = new sendTexts(CAPACITY);
      return *texts;
    }

  } // namespace PATCHER
} // namespace YSE
