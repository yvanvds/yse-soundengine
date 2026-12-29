/*
  ==============================================================================

    perChannel.hpp
    Per-channel state fan-out helper for multichannel dspObject modules.

  ==============================================================================
*/

#ifndef PERCHANNEL_HPP_INCLUDED
#define PERCHANNEL_HPP_INCLUDED

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <memory>
#include <mutex>
#include <new>
#include <type_traits>
#include <utility>
#include <vector>

namespace YSE {
  namespace DSP {

    /**
     *  @brief Per-channel state fan-out for multichannel ``dspObject`` modules.
     *
     *  A ``dspObject::process(MULTICHANNELBUFFER&)`` must process every channel
     *  independently (see the contract on ``dspObject::process``). Any state
     *  that remembers per-sample history — filter memory, delay lines,
     *  oscillator phase — must exist *once per channel*, otherwise state bleeds
     *  from one channel into the next and the channels are no longer
     *  independent.
     *
     *  This utility lets a module be written as "one channel's worth of state"
     *  (a small ``State`` struct) and then be fanned out to N channels without
     *  hand-rolling a container and its resize bookkeeping in every module.
     *
     *  @tparam State  A per-channel state bundle. Must be default-constructible.
     *                 Give it a ``void clear()`` that brings it back to silence
     *                 without allocating, see ``ensure``.
     *
     *  ### Two threads
     *
     *  - ``reserve`` makes the states. Call it in ``dspObject::prepare``. It
     *    allocates, so it is not for the audio thread, but it can run while the
     *    audio thread is inside ``process``: a state that exists is never moved.
     *  - ``ensure``, ``size`` and ``empty`` belong to ``process``. Call
     *    ``ensure(buffer.size())`` at the top of it. It allocates nothing for a
     *    number of channels that was reserved.
     *
     *  @code
     *  void myFilter::prepare(UInt channels) {
     *    dspObject::prepare(channels);
     *    filters.reserve(channels);
     *  }
     *
     *  void myFilter::process(MULTICHANNELBUFFER& buffer) {
     *    createIfNeeded();
     *    filters.ensure(buffer.size());
     *    for (std::size_t ch = 0; ch < buffer.size(); ++ch)
     *      buffer[ch] = filters[ch](buffer[ch]);
     *  }
     *  @endcode
     */
    template <typename State> class perChannel {
    public:
      perChannel() = default;
      perChannel(const perChannel&) = delete;
      perChannel& operator=(const perChannel&) = delete;
      ~perChannel() = default;

      /** @brief Number of channel states in use: that of the last ``ensure``. */
      std::size_t size() const {
        return active;
      }

      /** @brief Whether no channel states are in use yet. */
      bool empty() const {
        return active == 0;
      }

      /** @brief Number of channel states there are, in use or not. */
      std::size_t prepared() const {
        const row* const now = current.load();
        return now == nullptr ? 0 : now->size();
      }

      /** @brief Access the state for channel ``i``, below ``prepared()`` (no bounds check). */
      State& operator[](std::size_t i) {
        return *(*current.load())[i];
      }

      /** @brief Const access to the state for channel ``i`` (no bounds check). */
      const State& operator[](std::size_t i) const {
        return *(*current.load())[i];
      }

      /** @brief Make states for ``count`` channels, so that ``ensure`` can use
       *         them without allocating.
       *
       *  Never makes fewer: memory for the most channels there were stays.
       *  Returns whether it made any. Safe beside ``process``; see the class
       *  description.
       */
      bool reserve(std::size_t count) {
        return reserve(count, [](State&) {});
      }

      /** @brief Like ``reserve(count)``, and hands every new state to
       *         ``initEach(State&)`` after construction.
       *
       *  Use it for what a default constructor cannot reach: the length of a
       *  line, a filter's resonance, etc.
       */
      template <typename InitFn> bool reserve(std::size_t count, InitFn&& initEach) {
        const std::scoped_lock lock(growing);
        if (count <= prepared()) return false;
        while (states.size() < count) {
          auto fresh = std::make_unique<State>();
          initEach(*fresh);
          states.push_back(std::move(fresh));
        }
        auto next = std::make_unique<row>();
        next->reserve(count);
        for (const auto& state : states)
          next->push_back(state.get());
        rows.push_back(std::move(next));
        current.store(rows.back().get());
        return true;
      }

      /** @brief Use ``count`` channel states from here on.
       *
       *  Returns ``true`` if the number changed, and ``false``, having done
       *  nothing, when it is ``size()`` already. The states that stay in use
       *  keep their history. One that comes into use starts from silence: a
       *  state that was used before is brought back with its ``clear()``. A
       *  ``State`` without one is destroyed and constructed again, which can
       *  allocate.
       *
       *  Allocates when ``count`` is more than was reserved. That is only for a
       *  module whose ``process`` is called without ``prepare``.
       */
      bool ensure(std::size_t count) {
        return ensure(count, [](State&) {});
      }

      /** @brief Like ``ensure(count)``, but every state that is constructed is
       *         handed to ``initEach(State&)``. Give it what ``reserve`` got. */
      template <typename InitFn> bool ensure(std::size_t count, InitFn&& initEach) {
        if (count == active) return false;
        if (count > prepared()) reserve(count, initEach);
        for (std::size_t i = active; i < std::min(count, used); ++i)
          renew((*this)[i], initEach);
        active = count;
        used = std::max(used, count);
        return true;
      }

    private:
      using row = std::vector<State*>;

      template <typename T, typename = void> struct canClear : std::false_type {};
      template <typename T>
      struct canClear<T, std::void_t<decltype(std::declval<T&>().clear())>> : std::true_type {};

      template <typename InitFn> static void renew(State& state, InitFn&& initEach) {
        if constexpr (canClear<State>::value) {
          state.clear();
        } else {
          state.~State();
          ::new (static_cast<void*>(&state)) State();
          initEach(state);
        }
      }

      // What reserve() works on, under `growing`. An old row stays: process()
      // can be reading it.
      std::mutex growing;
      std::vector<std::unique_ptr<State>> states;
      std::vector<std::unique_ptr<const row>> rows;

      // The last row, complete before it is stored here.
      std::atomic<const row*> current{nullptr};

      // Of process(): how many states are in use, and the most there ever were.
      std::size_t active = 0;
      std::size_t used = 0;
    };

  } // namespace DSP
} // namespace YSE

#endif // PERCHANNEL_HPP_INCLUDED
