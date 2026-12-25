/*
  ==============================================================================

    nameHolder.cpp
    Who holds the process-wide names of sample buffers, buffer sets and cue
    lists, and how a holder gives them up (issue #1459).

  ==============================================================================
*/

#include "nameHolder.hpp"
#include <atomic>

using namespace YSE::DSP;

namespace {
  // Never reused, so a claim that outlives its holder is never taken for
  // another's.
  std::uint64_t NextHolderId() {
    static std::atomic<std::uint64_t> next{1};
    return next.fetch_add(1, std::memory_order_relaxed);
  }
} // namespace

nameHolder::nameHolder() : holderId(NextHolderId()) {}

nameHolder& nameHolder::host() {
  // Never destroyed, so a share dropped during static destruction still finds
  // it.
  static nameHolder* const instance =
      new nameHolder(); // NOLINT(cppcoreguidelines-owning-memory): leaked on purpose
  return *instance;
}

void nameHolder::letGo() {
  // The buffers' names are kept first and given up last: a set that loses its
  // name in between lets go of its buffers, and this holder must still know
  // them by the names they had.
  CloseBuffers();
  LetGoSets();
  LetGoCues();
  DropBuffers();
}

void YSE::DSP::detail::ClaimGone(const std::shared_ptr<sampleBufferSet>& set) {
  nameHolder::setClaimGone(set);
}
