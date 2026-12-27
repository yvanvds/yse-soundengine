#include "voiceSource.h"

#include "../implementations/logImplementation.h"
#include "../internal/rtLogQueue.h"
#include "io/fileScheduler.h"
#include "patcher.hpp"
#include "patcherImplementation.h"

#include <algorithm>

using namespace YSE::PATCHER;

namespace {
  // Refuses every file. For the copies of a patcher that had a path resolver and
  // is gone: the host may have destroyed the resolver with it, and without one
  // the names would be opened under the engine's own rules.
  class refusingResolver final : public YSE::pathResolver {
  public:
    void Resolve(const YSE::pathRequest& request) override {
      fileScheduler::Reply(request.id, nullptr);
    }
  };

  refusingResolver& Refuse() {
    static refusingResolver* const instance =
        new refusingResolver(); // NOLINT(cppcoreguidelines-owning-memory): leaked on purpose
    return *instance;
  }
} // namespace

voiceSource::voiceSource(patcherImplementation& live, std::uint64_t busOrigin)
  : live_(&live), busOrigin_(busOrigin) {}

std::shared_ptr<const voiceDefinition> voiceSource::Definition() {
  const std::scoped_lock lock(definitionMutex_);
  if (live_ == nullptr) return last_;
  // Made here rather than by the audio thread that may need it first.
  (void)INTERNAL::RtLog();
  auto next = std::make_shared<voiceDefinition>();
  live_->TakeDefinition(*next);
  if (last_ == nullptr) {
    next->revision = 1;
  } else {
    const bool same = last_->json == next->json && last_->name == next->name;
    next->revision = last_->revision + (same ? 0 : 1);
  }
  if (last_ == nullptr || last_->revision != next->revision) {
    refusedWrite_.store(false, std::memory_order_relaxed);
  }
  last_ = std::move(next);
  return last_;
}

void voiceSource::Detach(bool keep) {
  {
    const std::scoped_lock lock(definitionMutex_);
    if (live_ == nullptr) return;
    patcherImplementation* const source = live_;
    // Whatever happens below, nobody may use the source after this.
    struct forget {
      patcherImplementation*& live;
      ~forget() {
        live = nullptr;
      }
    } const done{live_};
    if (keep) {
      auto next = std::make_shared<voiceDefinition>();
      source->TakeDefinition(*next);
      const bool same = last_ != nullptr && last_->json == next->json && last_->name == next->name;
      next->revision = (last_ != nullptr ? last_->revision : 0) + (same ? 0 : 1);
      last_ = std::move(next);
      source->CollectSharedContent(kept_);
    }
  }
  bool hadResolver = false;
  {
    const std::scoped_lock lock(copiesMutex_);
    hadResolver = resolver_ != nullptr;
  }
  if (hadResolver) SetPathResolver(&Refuse(), 0);
}

void voiceSource::Join(patcherImplementation& copy) {
  const std::scoped_lock lock(copiesMutex_);
  copies_.push_back(&copy);
  copy.SetPathResolver(resolver_, resolveTimeoutMs_);
}

void voiceSource::Leave(patcherImplementation& copy) {
  const std::scoped_lock lock(copiesMutex_);
  copies_.erase(std::remove(copies_.begin(), copies_.end(), &copy), copies_.end());
}

void voiceSource::SetPathResolver(pathResolver* resolver, unsigned int timeoutMs) {
  const std::scoped_lock lock(copiesMutex_);
  resolver_ = resolver;
  resolveTimeoutMs_ = timeoutMs;
  for (patcherImplementation* copy : copies_)
    copy->SetPathResolver(resolver, timeoutMs);
}

void voiceSource::ReportIdle(std::uint64_t revision, const std::string& objects) {
  if (objects.empty()) return;
  {
    const std::scoped_lock lock(definitionMutex_);
    if (reportedIdle_ == revision) return;
    reportedIdle_ = revision;
  }
  INTERNAL::LogImpl().emit(E_WARNING,
                           "patcherVoice: these objects do nothing in a synth voice: " + objects);
}

void voiceSource::ReportRefusedWrite() {
  if (refusedWrite_.exchange(true, std::memory_order_relaxed)) return;
  static constexpr char line[] = "patcherVoice: a synth voice does not write files; ignored";
  INTERNAL::RtLog().post(line, sizeof(line) - 1);
}
