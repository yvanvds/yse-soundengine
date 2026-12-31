#pragma once

#include "coldInt.h"
#include "math/gExprEval.h"
#include <array>
#include <cstddef>
#include <string_view>

namespace YSE {
  namespace PATCHER {

    /**
     *  @brief ``coldRow`` for an object that keeps a text for each inlet and makes one message
     *         of them, as `.join` and `.sprintf` do (issue #1720): what the inlets have for the
     *         event that sends.
     *
     *  Only a number is kept for its event. After a word, or a list of more than one item, the
     *  inlet has what came in last, from any thread.
     *
     *  ``Set`` is for a handler, before its message can have to wait. Make a ``coldTexts``
     *  where the object sends. Never waits, locks or allocates.
     */
    class coldTexts {
    public:
      /** @brief @p text is what @p inlet of @p row gets. For a number that is no text yet there
       *         is ``coldRow::Set``. */
      static void Set(const void* row, std::size_t inlet, std::string_view text);

      /** @brief For the @p count inlets of @p row. */
      coldTexts(const void* row, std::size_t count);

      /** @brief The number that this event stored in @p inlet, or null. */
      const coldRow::value* Find(std::size_t inlet) const;

      /** @brief The text of @p inlet for this event: @p last, which is what the object has,
       *         unless this event stored another number. Until the next call. */
      std::string_view Get(std::size_t inlet, std::string_view last);

    private:
      std::array<coldRow::value, storedInts::COUNT> own_;
      std::size_t count_;
      char digits_[kExprValueTextMax];
    };

  } // namespace PATCHER
} // namespace YSE
