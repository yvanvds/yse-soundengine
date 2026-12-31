#pragma once

#include <atomic>
#include <cstddef>
#include <string>
#include <vector>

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
     *
     *  A cycle in a patch nests its sends until they are too deep (outlet.cpp), and each can
     *  have a text or two. So one thread gets at most ``PER_THREAD``, and a set that all
     *  objects share has more than that: a note that another thread sends at that moment
     *  still finds one. And a send that gets no text counts as one that is too deep, or a
     *  cycle that branches would not end.
     */
    class sendTexts {
      struct Text {
        std::atomic<bool> taken{false};
        std::string text;
      };

    public:
      /** @brief How many texts one thread can have at once, of all sets together: as many
       *         as sends fit into one another (outlet.cpp, issue #236). */
      static constexpr std::size_t PER_THREAD = 64;

      /** @brief How many a set has that is shared by the process. */
      static constexpr std::size_t SHARED = PER_THREAD + 32;

      /** @param capacity The longest text, in characters.
       *  @param count How many there are. */
      explicit sendTexts(std::size_t capacity, std::size_t count = PER_THREAD) : texts_(count) {
        for (Text& text : texts_)
          text.text.reserve(capacity + 1); // c_str() needs one more
      }

      /** @brief One text, for as long as this lives. */
      class lease {
      public:
        explicit lease(sendTexts& owner) : text_(owner.Take()) {}
        ~lease() {
          if (text_ != nullptr) Give(*text_);
        }
        lease(const lease&) = delete;
        lease& operator=(const lease&) = delete;
        lease(lease&&) = delete;
        lease& operator=(lease&&) = delete;

        /** @brief Null when every text is taken, or this thread has ``PER_THREAD``. The
         *         caller then sends nothing. */
        std::string* Get() const {
          return text_ == nullptr ? nullptr : &text_->text;
        }

      private:
        Text* text_;
      };

    private:
      Text* Take();
      static void Give(Text& text);

      std::vector<Text> texts_; // never resized
    };

    /**
     *  @brief One set of texts of @p CAPACITY characters for the whole process, for an
     *         object of which every voice of a synth has its own copy (issue #1716).
     *
     *  The first call allocates it, so an object calls this in its constructor too. Never
     *  freed: a thread can still be sending when the process ends.
     */
    template <std::size_t CAPACITY> sendTexts& ProcessTexts() {
      static sendTexts* const texts = new sendTexts(CAPACITY, sendTexts::SHARED);
      return *texts;
    }

  } // namespace PATCHER
} // namespace YSE
