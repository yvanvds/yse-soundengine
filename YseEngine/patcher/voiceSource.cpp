#include "voiceSource.h"

#include "../implementations/logImplementation.h"
#include "../internal/global.h"
#include "../internal/rtLogQueue.h"
#include "../internal/threadPool.h"
#include "io/fileScheduler.h"
#include "patcher.hpp"
#include "patcherImplementation.h"

#include <algorithm>
#include <exception>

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

  // Every source that has had a voice, or has results to take, for
  // System::update() and its job.
  struct sourceList {
    std::mutex mutex;
    std::vector<std::weak_ptr<voiceSource>> all;

    std::vector<std::shared_ptr<voiceSource>> Live() {
      std::vector<std::shared_ptr<voiceSource>> live;
      const std::scoped_lock lock(mutex);
      all.erase(std::remove_if(all.begin(), all.end(),
                               [&live](const std::weak_ptr<voiceSource>& entry) {
                                 auto source = entry.lock();
                                 if (source == nullptr) return true;
                                 live.push_back(std::move(source));
                                 return false;
                               }),
                all.end());
      return live;
    }
  };

  sourceList& Sources() {
    // Never destroyed, so a patcher freed during static destruction finds it.
    static sourceList* const instance =
        new sourceList(); // NOLINT(cppcoreguidelines-owning-memory): leaked on purpose
    return *instance;
  }

  // A copy that stays allocated while this thread uses it without a lock.
  struct heldCopy {
    explicit heldCopy(patcherImplementation* held) : pin(*held), copy(held) {}
    patcherImplementation::objectPin pin;
    patcherImplementation* copy;
  };

} // namespace

// What Update() asks of the background pool, for all sources together.
class voiceSource::poolJob final : public YSE::INTERNAL::threadPoolJob {
public:
  static poolJob& Only() {
    // Global() first, so that its pool outlives the job at exit.
    (void)YSE::INTERNAL::Global();
    static poolJob only;
    return only;
  }

  void Ask() {
    // A set flag without a job behind it is one that a pool shutdown dropped.
    if (asked_.exchange(true, std::memory_order_acq_rel) && isQueued()) return;
    YSE::INTERNAL::Global().addSlowJob(this);
  }

  void run() override {
    // First: what is asked from here on gets another run.
    asked_.store(false, std::memory_order_seq_cst);
    WorkAll();
  }

private:
  std::atomic<bool> asked_{false};
};

// ─── messages ─────────────────────────────────────────────────────────────────

voiceMessage voiceMessage::To(Target target, const std::string& name) {
  voiceMessage message;
  message.target = target;
  message.name = name;
  return message;
}

voiceMessage voiceMessage::To(std::uint64_t instance, int inlet) {
  voiceMessage message;
  message.target = Target::Inlet;
  message.instance = instance;
  message.inlet = inlet;
  return message;
}

voiceMessage voiceMessage::Arguments(std::uint64_t instance, const std::string& args) {
  voiceMessage message;
  message.target = Target::Arguments;
  message.instance = instance;
  message.text = args;
  return message;
}

voiceMessage voiceMessage::Rename(const std::string& name) {
  voiceMessage message;
  message.target = Target::PatcherName;
  message.text = name;
  return message;
}

voiceMessage voiceMessage::With(int v) const {
  voiceMessage message = *this;
  message.value = Value::Int;
  message.number = v;
  return message;
}

voiceMessage voiceMessage::With(float v) const {
  voiceMessage message = *this;
  message.value = Value::Float;
  message.real = v;
  return message;
}

voiceMessage voiceMessage::With(const std::string& v) const {
  voiceMessage message = *this;
  message.value = Value::List;
  message.text = v;
  return message;
}

bool voiceMessage::Take(const INTERNAL::BusValue& v) {
  if (std::holds_alternative<std::monostate>(v)) {
    value = Value::Bang; // no payload: that it came is the message
  } else if (const int* i = std::get_if<int>(&v)) {
    value = Value::Int;
    number = *i;
  } else if (const float* f = std::get_if<float>(&v)) {
    value = Value::Float;
    real = *f;
  } else if (const auto* list = std::get_if<std::string>(&v)) {
    value = Value::List;
    text = *list;
  } else {
    return false; // a vector<float>, which no .s sends
  }
  return true;
}

bool voiceMessage::SameTarget(const voiceMessage& other) const {
  return target == other.target && instance == other.instance && inlet == other.inlet &&
         name == other.name;
}

bool voiceMessage::SameValue(const voiceMessage& other) const {
  return value == other.value && number == other.number && real == other.real && text == other.text;
}

const voiceSource::sending*& voiceSource::Innermost() {
  thread_local const sending* innermost = nullptr;
  return innermost;
}

bool& voiceSource::Gathering() {
  thread_local bool gathers = false;
  return gathers;
}

messageCause& voiceSource::Cause() {
  thread_local messageCause cause;
  return cause;
}

std::uint64_t voiceSource::NextMessage() {
  static std::atomic<std::uint64_t> last{messageCause::LOADED};
  return last.fetch_add(1, std::memory_order_relaxed) + 1;
}

int voiceSource::Depth() const {
  if (const sending* around = Sending()) return around->depth + 1;
  const std::uint64_t from = INTERNAL::NamedBus::delivering();
  constexpr std::uint64_t depth = (std::uint64_t{1} << DEPTH_BITS) - 1;
  return (from & ECHO) != 0 ? static_cast<int>(from & depth) : 0;
}

voiceSource::sending::sending(const voiceSource& source, int depth, bool toCopy)
  : source(source), outer(Innermost()), depth(depth), ofCopy([&source, toCopy] {
      const sending* const around = source.Sending();
      return toCopy || (around != nullptr && around->ofCopy);
    }()) {
  Innermost() = this;
}

voiceSource::sending::~sending() {
  Innermost() = outer;
}

const voiceSource::sending* voiceSource::Sending() const {
  for (const sending* frame = Innermost(); frame != nullptr; frame = frame->outer) {
    if (&frame->source == this) return frame;
  }
  return nullptr;
}

void voiceSource::Keep(std::deque<std::shared_ptr<const voiceMessage>>& waiting,
                       std::shared_ptr<const voiceMessage> message) {
  if (waiting.size() >= WAITING_MAX) {
    // Better an older value for the same target than the last one for another.
    const auto same = std::find_if(waiting.begin(), waiting.end(),
                                   [&](const auto& m) { return m->SameTarget(*message); });
    waiting.erase(same != waiting.end() ? same : waiting.begin());
  }
  waiting.push_back(std::move(message));
}

void voiceSource::Post(voiceMessage message) {
  if (!Active()) return;
  message.depth = Depth();
  if (message.depth > DEPTH_MAX) return;
  // What the copies send may come back by way of another patcher, from every one
  // of them and mostly the same. Once is enough. The source sends a value twice
  // when it means it (issue #1583).
  const sending* const around = Sending();
  const bool once = message.depth > 0 && (around == nullptr || around->ofCopy);
  const auto shared = std::make_shared<const voiceMessage>(std::move(message));

  const std::scoped_lock lock(copiesMutex_);
  if (detached_) return;
  for (const followerRef& f : followers_) {
    f->full = false;
    if (once) {
      const auto last = std::find_if(f->waiting.rbegin(), f->waiting.rend(),
                                     [&](const auto& m) { return m->SameTarget(*shared); });
      if (last != f->waiting.rend() && (*last)->SameValue(*shared)) continue;
    }
    Keep(f->waiting, shared);
  }
}

void voiceSource::Deliver(patcherImplementation& copy,
                          std::deque<std::shared_ptr<const voiceMessage>>& messages) {
  while (!messages.empty()) {
    const voiceMessage& message = *messages.front();
    const sending frame(*this, message.depth, true);
    try {
      if (!copy.TakeFromSource(message)) return;
    } catch (...) {
      INTERNAL::EmitNoThrow(E_ERROR, "patcherVoice: a voice could not take a message");
    }
    messages.pop_front();
  }
}

void voiceSource::Flush() {
  if (!Active() || Gathering() || Sending() != nullptr) return;
  const sending frame(*this, 0);
  struct delivery {
    delivery(followerRef f) : copy(*f->copy), pin(copy), to(std::move(f)) {
      messages.swap(to->waiting);
    }
    patcherImplementation& copy;
    patcherImplementation::objectPin pin;
    followerRef to;
    std::deque<std::shared_ptr<const voiceMessage>> messages;
  };
  // In rounds: what the copies send back waits until each has had its turn, so
  // the same message from all of them is one message for the next round.
  std::deque<delivery> round;
  std::deque<delivery> done;
  for (int rounds = 0;; rounds++) {
    {
      const std::scoped_lock lock(copiesMutex_);
      for (delivery& d : round) {
        d.to->busy = false;
        if (d.messages.empty()) continue;
        // No room. They come before what was posted meanwhile.
        d.to->full = true;
        d.messages.swap(d.to->waiting);
        for (auto& message : d.messages)
          Keep(d.to->waiting, std::move(message));
      }
      done.swap(round);
      for (const followerRef& f : followers_) {
        // The rest is for the thread that keeps sending, or the next update.
        if (rounds == ROUNDS_MAX) break;
        if (!f->ready || f->busy || f->full || f->waiting.empty()) continue;
        f->busy = true;
        round.emplace_back(f);
      }
    }
    // Not under the lock: the last pin to go frees a copy that was discarded.
    done.clear();
    if (round.empty()) return;
    for (delivery& d : round)
      Deliver(d.copy, d.messages);
  }
}

// ─── the definition ───────────────────────────────────────────────────────────

voiceSource::voiceSource(patcherImplementation& live, std::uint64_t busOrigin)
  : live_(&live), busOrigin_(busOrigin) {
  for (auto& value : startControllers_)
    value.store(-1.f, std::memory_order_relaxed);
}

void voiceSource::TakeUnlocked() {
  auto next = std::make_shared<voiceDefinition>();
  live_->TakeDefinition(*next);
  const bool same = last_ != nullptr && last_->json == next->json && last_->name == next->name;
  next->revision = (last_ != nullptr ? last_->revision : 0) + (same ? 0 : 1);
  if (!same) refusedWrite_.store(false, std::memory_order_relaxed);
  last_ = std::move(next);
}

std::shared_ptr<const voiceDefinition> voiceSource::Definition() {
  const std::scoped_lock lock(definitionMutex_);
  if (live_ == nullptr) return last_;
  // Made here rather than by the audio thread that may need it first.
  (void)INTERNAL::RtLog();
  TakeUnlocked();
  return last_;
}

bool voiceSource::Detach() {
  const bool keep = voices_.load(std::memory_order_relaxed) > 0;
  bool hadResolver = false;
  {
    const std::scoped_lock lock(definitionMutex_);
    if (live_ == nullptr) return keep;
    {
      const std::scoped_lock copies(copiesMutex_);
      detached_ = true;
      hadResolver = resolver_ != nullptr;
    }
    // Whatever happens below, nobody may use the source after this.
    struct forget {
      patcherImplementation*& live;
      ~forget() {
        live = nullptr;
      }
    } const done{live_};
    if (keep) {
      TakeUnlocked();
      TakeStartControllersUnlocked();
      live_->CollectSharedContent(kept_);
    }
  }
  if (hadResolver) SetPathResolver(&Refuse(), 0);
  return keep;
}

void voiceSource::SetPathResolver(pathResolver* resolver, unsigned int timeoutMs) {
  std::deque<heldCopy> copies;
  {
    const std::scoped_lock lock(copiesMutex_);
    resolver_ = resolver;
    resolveTimeoutMs_ = timeoutMs;
    for (const followerRef& f : followers_) {
      if (f->copy != nullptr) copies.emplace_back(f->copy);
    }
  }
  // Without the lock: this waits for a resolver that is busy, which may be
  // sending the patcher a message.
  for (const heldCopy& held : copies)
    held.copy->SetPathResolver(resolver, timeoutMs);
}

void voiceSource::ReportIdle(const std::string& objects) {
  {
    const std::scoped_lock lock(definitionMutex_);
    if (reportedIdle_ == objects) return;
    reportedIdle_ = objects;
  }
  if (objects.empty()) return;
  INTERNAL::LogImpl().emit(E_WARNING,
                           "patcherVoice: these objects do nothing in a synth voice: " + objects);
}

void voiceSource::ReportRefusedWrite() {
  if (refusedWrite_.exchange(true, std::memory_order_relaxed)) return;
  static constexpr char line[] = "patcherVoice: a synth voice does not write files; ignored";
  INTERNAL::RtLog().post(line, sizeof(line) - 1);
}

// ─── the voices and their copies ──────────────────────────────────────────────

void voiceSource::Activate(const std::shared_ptr<voiceSource>& source) {
  if (!source->active_.exchange(true, std::memory_order_seq_cst)) List(source);
}

bool voiceSource::HasFollowers() {
  if (voices_.load(std::memory_order_relaxed) <= 0) return false;
  const std::scoped_lock lock(copiesMutex_);
  return !detached_;
}

void voiceSource::List(const std::shared_ptr<voiceSource>& source) {
  if (source->listed_.exchange(true, std::memory_order_relaxed)) return;
  sourceList& sources = Sources();
  const std::scoped_lock lock(sources.mutex);
  sources.all.push_back(source);
}

voiceSource::followerRef voiceSource::Enroll() {
  auto enrolled = std::make_shared<follower>();
  const std::scoped_lock lock(copiesMutex_);
  followers_.push_back(enrolled);
  return enrolled;
}

void voiceSource::Withdraw(const followerRef& enrolled) {
  const std::scoped_lock lock(copiesMutex_);
  followers_.erase(std::remove(followers_.begin(), followers_.end(), enrolled), followers_.end());
}

void voiceSource::Forget(const patcherImplementation& copy) {
  const std::scoped_lock lock(copiesMutex_);
  followers_.erase(std::remove_if(followers_.begin(), followers_.end(),
                                  [&copy](const followerRef& f) { return f->copy == &copy; }),
                   followers_.end());
}

void voiceSource::discard::operator()(patcherImplementation* copy) const {
  patcherImplementation::Discard(copy);
}

voiceSource::copyOwner voiceSource::Build(const std::shared_ptr<voiceSource>& self,
                                          const followerRef& enrolled,
                                          const voiceDefinition& definition) {
  copyOwner made(std::make_unique<patcherImplementation>(self, definition).release());
  {
    const std::scoped_lock lock(self->copiesMutex_);
    enrolled->copy = made.get();
    made->SetPathResolver(self->resolver_, self->resolveTimeoutMs_);
  }
  made->LoadDefinition(definition);
  // What was sent while it was made. From the moment that nothing is left it is
  // sent everything with the others.
  for (int rounds = 0;; rounds++) {
    std::deque<std::shared_ptr<const voiceMessage>> messages;
    {
      const std::scoped_lock lock(self->copiesMutex_);
      if (enrolled->waiting.empty() || rounds == ROUNDS_MAX) {
        enrolled->ready = true;
        break;
      }
      messages.swap(enrolled->waiting);
    }
    // Nothing renders it yet, so there is room for all.
    self->Deliver(*made, messages);
  }
  self->UpdateStartControllers();
  return made;
}

std::shared_ptr<voiceSlot> voiceSource::Join(const std::shared_ptr<voiceSource>& source,
                                             patcherImplementation*& first) {
  first = nullptr;
  const followerRef enrolled = source->Enroll();
  copyOwner made;
  std::uint64_t edits = 0;
  try {
    const auto definition = source->Definition();
    if (definition != nullptr) {
      made = Build(source, enrolled, *definition);
      edits = definition->edits;
    }
  } catch (...) {
    source->Withdraw(enrolled);
    throw;
  }
  if (made == nullptr) {
    source->Withdraw(enrolled);
    return nullptr;
  }
  source->Flush();

  auto slot = std::make_shared<voiceSlot>();
  slot->built = edits;
  {
    const std::scoped_lock lock(source->copiesMutex_);
    source->slots_.push_back(slot);
    // Edited while the copy was made, by somebody who saw no voice to mark.
    if (edits != source->Edits() && !source->firstEdit_)
      source->firstEdit_ = source->lastEdit_ = clock::now();
  }
  first = made.release();
  return slot;
}

void voiceSource::Leave(voiceSlot& slot) {
  {
    const std::scoped_lock lock(copiesMutex_);
    slot.gone = true;
    slots_.erase(std::remove_if(slots_.begin(), slots_.end(),
                                [&slot](const auto& s) { return s.get() == &slot; }),
                 slots_.end());
  }
  // A job that has the slot still puts nothing in it now.
  patcherImplementation::Discard(slot.pending.exchange(nullptr, std::memory_order_acq_rel));
  patcherImplementation::Discard(slot.retired.exchange(nullptr, std::memory_order_acq_rel));
}

void voiceSource::Place(voiceSlot& slot, int number, int voices) {
  const std::scoped_lock lock(copiesMutex_);
  slot.number = number;
  slot.voices = voices;
}

void voiceSource::UpdateStartControllers() {
  const std::scoped_lock lock(definitionMutex_);
  if (live_ != nullptr) TakeStartControllersUnlocked();
}

void voiceSource::TakeStartControllersUnlocked() {
  std::array<Flt, 128> values{};
  values.fill(-1.f);
  live_->StartControllers(values.data());
  bool changed = false;
  for (std::size_t i = 0; i < values.size(); i++) {
    if (startControllers_[i].load(std::memory_order_relaxed) == values[i]) continue;
    startControllers_[i].store(values[i], std::memory_order_relaxed);
    changed = true;
  }
  // Release: a reader of the new revision reads these values, or newer ones.
  if (changed) startRevision_.fetch_add(1, std::memory_order_release);
}

void voiceSource::StartControllers(Flt* values) const {
  for (std::size_t i = 0; i < startControllers_.size(); i++) {
    const Flt value = startControllers_[i].load(std::memory_order_relaxed);
    if (value >= 0.f) values[i] = value;
  }
}

// ─── new copies after an edit ─────────────────────────────────────────────────

void voiceSource::Edited() {
  if (!Active()) return;
  const std::scoped_lock lock(copiesMutex_);
  if (detached_) return;
  edits_.fetch_add(1, std::memory_order_acq_rel);
  if (slots_.empty()) return;
  lastEdit_ = clock::now();
  if (!firstEdit_) firstEdit_ = lastEdit_;
}

bool voiceSource::Due(clock::time_point now) const {
  if (!firstEdit_ || (now - lastEdit_ < EDIT_PAUSE && now - *firstEdit_ < EDIT_LIMIT)) return false;
  const std::uint64_t edits = Edits();
  return std::any_of(slots_.begin(), slots_.end(),
                     [edits](const auto& slot) { return slot->built != edits; });
}

void voiceSource::UpdateAll(clock::time_point now) {
  for (const std::shared_ptr<voiceSource>& source : Sources().Live())
    source->Update(now);
}

void voiceSource::UpdateOffline() {
  // System::update() may have come before a result or after it, and may have found
  // an edit due or not. Going on until nothing is asked for ends in the same state
  // whichever it was. A patch that keeps asking gets this many turns.
  constexpr int TURNS = 100;
  INTERNAL::global& global = INTERNAL::Global();
  std::uint64_t jobs = global.awaitSlowJobs();
  for (int turn = 0; turn < TURNS; turn++) {
    UpdateAll(clock::now() + EDIT_LIMIT);
    const std::uint64_t asked = global.awaitSlowJobs();
    if (asked == jobs) return;
    jobs = asked;
  }
}

void voiceSource::Update(clock::time_point now) {
  // What the background pool has finished for a patcher that nothing renders now:
  // a parsed document (issue #1576), and with voices a file. With voices also a
  // parameter that the bus or an edit wrote (issue #1577). The four places for
  // files are only given back when the results are delivered.
  std::deque<heldCopy> waiting;
  {
    // Somebody is taking a definition otherwise. The next update does it then.
    const std::unique_lock<std::mutex> lock(definitionMutex_, std::try_to_lock);
    if (lock.owns_lock() && live_ != nullptr && live_->MayHaveResults(Active()))
      waiting.emplace_back(live_);
  }
  bool ask = false;
  {
    const std::scoped_lock lock(copiesMutex_);
    for (const followerRef& f : followers_) {
      f->full = false;
      if (f->ready && f->copy->MayHaveResults(true)) waiting.emplace_back(f->copy);
    }
    if (Due(now)) buildAsked_ = true;
    ask = buildAsked_ || std::any_of(slots_.begin(), slots_.end(), [](const auto& slot) {
            return slot->retired.load(std::memory_order_acquire) != nullptr;
          });
  }
  // The source comes first. A voice may wait for what it installs.
  for (const heldCopy& held : waiting) {
    if (!held.copy->HasResults(Active())) continue;
    // What it sends on is for the Flush() below, not for inside of it.
    const sending frame(*this, 0);
    held.copy->Settle();
  }
  waiting.clear();
  Flush();
  if (ask) poolJob::Only().Ask();
}

void voiceSource::FinishJob() {
  poolJob::Only().join();
  WorkAll();
}

void voiceSource::WorkAll() {
  for (const std::shared_ptr<voiceSource>& source : Sources().Live()) {
    try {
      Work(source);
    } catch (...) {
      INTERNAL::EmitNoThrow(E_ERROR, "patcherVoice: could not bring the voices up to date");
    }
  }
}

void voiceSource::Work(const std::shared_ptr<voiceSource>& self) {
  std::vector<std::shared_ptr<voiceSlot>> slots;
  bool build = false;
  {
    const std::scoped_lock lock(self->copiesMutex_);
    slots = self->slots_;
    build = std::exchange(self->buildAsked_, false);
    // The definition below has these edits. The time of the next ones counts
    // from the first of them.
    if (build) self->firstEdit_.reset();
  }
  for (const auto& slot : slots)
    patcherImplementation::Discard(slot->retired.exchange(nullptr, std::memory_order_acq_rel));
  if (!build) return;

  struct order {
    std::shared_ptr<voiceSlot> slot;
    followerRef enrolled;
  };
  std::vector<order> orders;
  orders.reserve(slots.size());
  for (const auto& slot : slots)
    orders.push_back({slot, self->Enroll()});
  std::shared_ptr<const voiceDefinition> definition;
  try {
    definition = self->Definition();
  } catch (...) {
    for (const order& next : orders)
      self->Withdraw(next.enrolled);
    const std::scoped_lock lock(self->copiesMutex_);
    if (!self->firstEdit_) self->firstEdit_ = self->lastEdit_; // and again
    throw;
  }

  for (const order& next : orders) {
    copyOwner made;
    copyOwner unplayed; // freed after the lock, as `made` is when the voice went
    bool wanted = definition != nullptr;
    if (wanted) {
      const std::scoped_lock lock(self->copiesMutex_);
      wanted = !next.slot->gone && next.slot->built != definition->edits;
    }
    if (wanted) {
      // What the voice gave back goes first. So it has three copies at most: the
      // one that plays, the one being made, and one that waits or was given back.
      patcherImplementation::Discard(
          next.slot->retired.exchange(nullptr, std::memory_order_acq_rel));
      try {
        made = Build(self, next.enrolled, *definition);
      } catch (const std::exception& e) {
        INTERNAL::LogImpl().emit(E_ERROR,
                                 std::string("patcherVoice: cannot copy the patch; a voice keeps "
                                             "the one it had: ") +
                                     e.what());
      }
    }
    if (made == nullptr) self->Withdraw(next.enrolled);
    {
      const std::scoped_lock lock(self->copiesMutex_);
      if (wanted) next.slot->built = definition->edits;
      if (made != nullptr && !next.slot->gone) {
        made->Note()->number = next.slot->number;
        made->Note()->voices = next.slot->voices;
        unplayed.reset(next.slot->pending.exchange(made.release(), std::memory_order_acq_rel));
      }
    }
  }
  self->Flush();
  // The edits between the reset above and the definition are in it.
  const std::scoped_lock lock(self->copiesMutex_);
  if (definition != nullptr && definition->edits == self->Edits()) self->firstEdit_.reset();
}
