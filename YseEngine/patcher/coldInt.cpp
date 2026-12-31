#include "coldInt.h"

#include "inlet.h"
#include <array>
#include <cstddef>
#include <cstdint>

using namespace YSE::PATCHER;

namespace {
  struct storedInt {
    const coldInt* where; // only compared, never followed
    std::uint64_t event;
    int value;
  };

  // The cold inlets that one event can reach between a velocity and its pitch. With more
  // than this the first ones have the last value of any thread.
  constexpr std::size_t STORED = 32;

  struct storedInts {
    std::array<storedInt, STORED> all;
    std::size_t next; // the oldest one
  };

  // What this thread stored last. Constant-initialised, on the RT-safety terms of the event
  // id in inlet.cpp.
  thread_local storedInts tStored = {};
} // namespace

void coldInt::Set(int value) {
  last_.store(value, std::memory_order_relaxed);
  const std::uint64_t event = CurrentMessageEvent();
  if (event == 0) return;
  storedInts& stored = tStored;
  stored.all[stored.next] = {this, event, value};
  stored.next = (stored.next + 1) % STORED;
}

int coldInt::Get() const {
  const std::uint64_t event = CurrentMessageEvent();
  if (event != 0) {
    const storedInts& stored = tStored;
    // The newest first. The event is compared too: this thread may be carrying out a
    // message of another event in the middle of its own (messageTurns).
    for (std::size_t back = 1; back <= STORED; back++) {
      const storedInt& one = stored.all[(stored.next + STORED - back) % STORED];
      if (one.event == event && one.where == this) return one.value;
    }
  }
  return last_.load(std::memory_order_relaxed);
}
