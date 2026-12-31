#include "storeLock.h"

using namespace YSE::PATCHER;

storeLock::~storeLock() {
  waitingTexts::Item item;
  while (changes_.try_pop(item))
    item.message->Release();
}

bool storeLock::TryRead() {
  std::uint32_t state = state_.load(std::memory_order_relaxed);
  for (;;) {
    if ((state & WRITER) != 0) return false;
    if ((state & LEFT) == 0) {
      if (state_.compare_exchange_weak(state, state + 1, std::memory_order_acquire,
                                       std::memory_order_relaxed)) {
        return true;
      }
      continue;
    }
    if (state != LEFT) return false; // the last reader makes the change
    // Nobody has the store, so this thread does.
    if (!state_.compare_exchange_weak(state, WRITER, std::memory_order_acq_rel,
                                      std::memory_order_relaxed)) {
      continue;
    }
    MakeLeft(LEFT_MAX);
    // From the only writer to the first reader. What is left just now stays that.
    state = WRITER;
    while (!state_.compare_exchange_weak(state, (state & LEFT) + 1, std::memory_order_acq_rel,
                                         std::memory_order_relaxed)) {}
    return true;
  }
}

void storeLock::DoneReading() {
  std::uint32_t state = state_.load(std::memory_order_relaxed);
  for (;;) {
    if (state != (LEFT | 1U)) {
      if (state_.compare_exchange_weak(state, state - 1, std::memory_order_acq_rel,
                                       std::memory_order_relaxed)) {
        return;
      }
      continue;
    }
    // The last one, and a change waits.
    if (state_.compare_exchange_weak(state, WRITER | LEFT, std::memory_order_acq_rel,
                                     std::memory_order_relaxed)) {
      DoneWriting();
      return;
    }
  }
}

bool storeLock::TryWrite() {
  std::uint32_t state = state_.load(std::memory_order_relaxed);
  do {
    if ((state & ~LEFT) != 0) return false;
  } while (!state_.compare_exchange_weak(state, WRITER, std::memory_order_acq_rel,
                                         std::memory_order_relaxed));
  // What was left before this comes first. It can be of this same thread.
  if (state == LEFT) MakeLeft(LEFT_MAX);
  return true;
}

void storeLock::DoneWriting() {
  // No more than were left at one moment, so that a thread that has other things to do gets
  // away. The rest is for whoever comes next.
  std::size_t most = LEFT_MAX;
  std::uint32_t state = state_.load(std::memory_order_relaxed);
  for (;;) {
    if ((state & LEFT) != 0 && most > 0) {
      state_.fetch_and(~LEFT, std::memory_order_acq_rel);
      most -= MakeLeft(most);
      state = state_.load(std::memory_order_relaxed);
      continue;
    }
    const bool more = (state & LEFT) != 0 || (most == 0 && !changes_.empty());
    if (state_.compare_exchange_weak(state, more ? LEFT : 0U, std::memory_order_acq_rel,
                                     std::memory_order_relaxed)) {
      return;
    }
  }
}

bool storeLock::Leave(const textMessage& change) {
  waitingText* place = nullptr;
  if (left_.fetch_add(1, std::memory_order_relaxed) < LEFT_MAX) place = waitingText::Keep(change);
  if (place == nullptr) {
    left_.fetch_sub(1, std::memory_order_relaxed);
    return false;
  }
  changes_.try_push({place, 0, nullptr, {}});
  // Whoever has the store has to look again before it lets go. Also when LEFT is there already:
  // only a store after the push puts the push in front of that look.
  std::uint32_t state = state_.load(std::memory_order_relaxed);
  for (;;) {
    const bool free = (state & ~LEFT) == 0;
    if (!state_.compare_exchange_weak(state, free ? WRITER | LEFT : state | LEFT,
                                      std::memory_order_acq_rel, std::memory_order_relaxed)) {
      continue;
    }
    if (free) DoneWriting();
    return true;
  }
}

std::size_t storeLock::MakeLeft(std::size_t most) {
  std::size_t made = 0;
  waitingTexts::Item item;
  while (made < most && changes_.try_pop(item)) {
    refused_.fetch_add(make_(store_, item.message->Message()), std::memory_order_relaxed);
    item.message->Release();
    left_.fetch_sub(1, std::memory_order_relaxed);
    made++;
  }
  return made;
}
