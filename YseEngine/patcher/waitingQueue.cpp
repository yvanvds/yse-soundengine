#include "waitingQueue.h"

using namespace YSE::PATCHER;

namespace {

  // Zero from the start: no constructor to run, and a place takes no memory until it is used.
  template <std::size_t BYTES> waitingPlace<BYTES> places[waitingPlace<BYTES>::COUNT];

  // Whether each of them is taken. Apart from the places, so that a search stays in a few
  // cache lines.
  template <std::size_t BYTES> std::atomic<bool> taken[waitingPlace<BYTES>::COUNT];

} // namespace

template <std::size_t BYTES> waitingPlace<BYTES>* waitingPlace<BYTES>::Take() {
  for (std::size_t i = 0; i < COUNT; i++) {
    if (taken<BYTES>[i].load(std::memory_order_relaxed)) continue;
    if (!taken<BYTES>[i].exchange(true, std::memory_order_acquire)) return &places<BYTES>[i];
  }
  return nullptr;
}

template <std::size_t BYTES> void waitingPlace<BYTES>::Release() {
  taken<BYTES>[this - places<BYTES>].store(false, std::memory_order_release);
}

// Every size that there is.
template struct YSE::PATCHER::waitingPlace<sizeof(smallPlace::bytes)>;
template struct YSE::PATCHER::waitingPlace<sizeof(largePlace::bytes)>;
