
#include "patcherImplementation.h"
#include "namedStore.h"
#include "midi/mVoice.h"
#include "pRegistry.h"
#include "pObjectList.hpp"
#include "../headers/enums.hpp"
#include "genericObjects/pDac.h"
#include "genericObjects/pAdc.h"
#include "genericObjects/gReceive.h"
#include "genericObjects/gSend.h"
#include "genericObjects/gParam.h"
#include "genericObjects/dInlet.h"
#include "genericObjects/dOutlet.h"
#include "genericObjects/gInlet.h"
#include "genericObjects/gOutlet.h"
#include "genericObjects/gSubpatcher.h"
#include "routing/dSend.h"
#include "routing/dReceive.h"
#include "spectral/dPfft.h"
#include "genericObjects/dPoly.h"
#include "pHandle.hpp"
#include "pListArgs.h"
#include "../utils/json.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>
#include "../implementations/logImplementation.h"
#include "../internal/global.h"
#include "../internal/namedBus.h"
#include "../synth/sampleStream.h"

using namespace YSE::PATCHER;

// The patchers with an insert built on them (issue #1415). Constant-initialised,
// so the audio thread can walk the list from the first callback on.
std::atomic<bool> patcherImplementation::insertListBusy_{false};
patcherImplementation* patcherImplementation::insertListHead_ = nullptr;
// Patchers whose last pin has gone and nobody owns (issue #1513).
std::atomic<patcherImplementation*> patcherImplementation::unpinnedHead_{nullptr};

namespace {
  // Process-wide counter feeding the auto-generated "patcher_<N>" default
  // name (issue #122). Object storage IDs became per-patcher in #730, but a
  // patcher's *own* default name has to be distinct from every other patcher's
  // in the process, because it is the bus prefix inner gSend/gReceive route on.
  std::atomic<unsigned int> g_nextPatcherIndex{0};
  // patcherImplementation::LiveCount() (issue #1359).
  std::atomic<std::size_t> g_livePatchers{0};

  // Process-wide source of patcher bus origins (issue #943) — distinct from
  // every other patcher's for the same reason, and 64-bit so it never wraps
  // back onto a value a queued publish may still carry. Starts at 1: 0 is the
  // bus's "no origin".
  std::atomic<std::uint64_t> g_nextBusOrigin{1};

  // Every patcher but the copies for synth voices, for JoinSession (issue #1645).
  // By bus origin, so in the order they were made.
  struct patcherList {
    std::mutex mutex;
    std::map<std::uint64_t, patcherImplementation*> all;
  };

  patcherList& Patchers() {
    // Never destroyed, so a patcher freed during static destruction finds it.
    static patcherList* const instance =
        new patcherList(); // NOLINT(cppcoreguidelines-owning-memory): leaked on purpose
    return *instance;
  }

  // Tells the copies for synth voices apart (issue #1479): SignalAddress.
  std::atomic<std::uint64_t> g_nextCopy{1};

  // Shared empty list argument for DispatchToReceiver on the non-list value
  // kinds (Bang/Int/Float), so those paths pass a std::string& without building
  // a temporary. Never read for those kinds.
  const std::string kEmptyList;

  // An object leaving the patch (deleted, replaced by a structural SetParams,
  // cleared) leaves its bus at once. It is retired, not freed, so without this
  // it would stay there until the reclaimer frees it. On a named signal bus
  // (issue #1136) a ~receive in this patcher would go on hearing a ~send's last
  // block. On the named bus (issue #1491) a .r would go on taking values, and
  // the reclaimer could free it under one: it has to be off the bus before it is
  // retired, so that a delivery is either pinned by then or never starts. Caller
  // holds mtx, as every bind of these objects does.
  void LeaveBuses(pObject* object) {
    if (strcmp(object->Type(), YSE::OBJ::D_SEND) == 0) {
      static_cast<dSend*>(object)->Leave();
    } else if (strcmp(object->Type(), YSE::OBJ::D_RECEIVE) == 0) {
      static_cast<dReceive*>(object)->Leave();
    } else if (strcmp(object->Type(), YSE::OBJ::G_RECEIVE) == 0) {
      static_cast<gReceive*>(object)->Leave();
    }
  }

  // The other end, for the named bus alone (issue #1512): a new .r takes its
  // place there once the snapshot that holds it is published. Caller holds mtx.
  void JoinBus(pObject* object) {
    if (strcmp(object->Type(), YSE::OBJ::G_RECEIVE) == 0) static_cast<gReceive*>(object)->Join();
  }

  // While this lives, a DumpState names other objects by storage ID and not by
  // rank (StateIdsByRankUnlocked); with `rank`, it does nothing. Under mtx.
  struct stateByID {
    bool& flag;
    explicit stateByID(bool& f, bool rank = false) : flag(f) {
      flag = rank;
    }
    ~stateByID() {
      flag = true;
    }
    stateByID(const stateByID&) = delete;
    stateByID& operator=(const stateByID&) = delete;
    stateByID(stateByID&&) = delete;
    stateByID& operator=(stateByID&&) = delete;
  };

  // `object` as a .param or ~param (issue #1495), or null.
  parameterObject* AsParameter(pObject* object) {
    const char* type = object->Type();
    if (strcmp(type, YSE::OBJ::G_PARAM) != 0 && strcmp(type, YSE::OBJ::D_PARAM) != 0)
      return nullptr;
    return static_cast<parameterObject*>(object);
  }

  // The patcher whose Calculate() this thread is currently inside, or null
  // (issue #690). This is the thread-identity half of what THREAD used to be
  // asked for: see patcherImplementation::CallingThread in the header for why
  // the tag cannot answer it.
  //
  // Per *patcher* rather than a bare "in a render frame" flag, because a stale
  // answer is worse than none: only the patcher currently rendering has a
  // GraphState pinned in currentBlockGraph_, and dispatching against another
  // patcher's unpinned (possibly retired) snapshot is exactly the use-after-free
  // #226 exists to prevent. Saved and restored rather than set and cleared, so
  // a patcher rendered from inside another one's frame restores its caller.
  //
  // RT-safety, on the same terms as outlet.cpp's send-depth guard and
  // inlet.cpp's event-depth counter: constant-initialised thread_local, so
  // touching it is a plain TLS load/store — no allocation, no lock, no syscall
  // — and each render thread (the audio callback plus every fast-pool worker
  // that renders a child channel) tracks its own frame independently.
  thread_local const YSE::PATCHER::patcherImplementation* tRenderingPatcher = nullptr;

  // The control-side send frame (issue #963): the patcher whose published
  // snapshot this thread has pinned for the send in progress, and that
  // snapshot. Set by the outermost graphReadScope and restored when it closes,
  // so the whole fan-out below it reads one snapshot under one pin. Same
  // RT-safety terms as tRenderingPatcher.
  thread_local const YSE::PATCHER::patcherImplementation* tControlPatcher = nullptr;
  thread_local const YSE::PATCHER::GraphState* tControlGraph = nullptr;

  // The patcher whose queued values this control thread is delivering (issue
  // #1480, LandOnControlThread), or null. What they send to a name in the same
  // patcher goes there at once, as it does in a block, and not into the queue
  // that is being emptied: the depth limit of outlet.cpp then ends a feedback
  // loop. tControlGraph is its snapshot meanwhile.
  thread_local const YSE::PATCHER::patcherImplementation* tLandingPatcher = nullptr;

  // They form a chain on the stack, innermost first: what one patcher sends over
  // the bus can have this thread deliver for another one inside of it.
  struct landingGuard;
  thread_local const landingGuard* tLandings = nullptr;

  struct landingGuard {
    const YSE::PATCHER::patcherImplementation* const patcher;
    const YSE::PATCHER::GraphState* const graph;
    const landingGuard* const outer = tLandings;
    const YSE::PATCHER::patcherImplementation* const landing = tLandingPatcher;
    const YSE::PATCHER::patcherImplementation* const control = tControlPatcher;
    const YSE::PATCHER::GraphState* const controlGraph = tControlGraph;
    landingGuard(const YSE::PATCHER::patcherImplementation* p, const YSE::PATCHER::GraphState* g)
      : patcher(p), graph(g) {
      tLandings = this;
      tLandingPatcher = p;
      tControlPatcher = p;
      tControlGraph = g;
    }
    ~landingGuard() {
      tLandings = outer;
      tLandingPatcher = landing;
      tControlPatcher = control;
      tControlGraph = controlGraph;
    }
    // The one of `p` this thread is in, or null.
    static const landingGuard* Of(const YSE::PATCHER::patcherImplementation* p) {
      const landingGuard* l = tLandings;
      while (l != nullptr && l->patcher != p)
        l = l->outer;
      return l;
    }
    landingGuard(const landingGuard&) = delete;
    landingGuard& operator=(const landingGuard&) = delete;
    landingGuard(landingGuard&&) = delete;
    landingGuard& operator=(landingGuard&&) = delete;
  };

  // RAII frame marker for Calculate. In an offline render, what the patch asks of
  // the background pool inside it is done when it has asked (issue #1684). On a
  // device that never waits.
  struct renderFrameGuard {
    const YSE::PATCHER::patcherImplementation* previous;
    const YSE::INTERNAL::global::slowJobsAtOnce atOnce{
        YSE::SYNTH::sampleStreamer::rendersOffline()};
    explicit renderFrameGuard(const YSE::PATCHER::patcherImplementation* p)
      : previous(tRenderingPatcher) {
      tRenderingPatcher = p;
    }
    ~renderFrameGuard() {
      tRenderingPatcher = previous;
    }
    renderFrameGuard(const renderFrameGuard&) = delete;
    renderFrameGuard& operator=(const renderFrameGuard&) = delete;
  };

  // One call into a patcher's outgoing-message handler in progress on this
  // thread (issue #907). The frames form a stack-allocated chain, innermost
  // first, so SetHandler can tell how many of the patcher's in-flight calls are
  // its own caller's — a handler that re-installs its patcher's handler from
  // inside itself must not wait on its own dispatch. Never on the audio thread:
  // the handler is only reached off it.
  struct oscDispatchFrame {
    const YSE::PATCHER::patcherImplementation* owner;
    const oscDispatchFrame* previous;
  };
  thread_local const oscDispatchFrame* tOscFrames = nullptr;

  // Brackets one handler dispatch: counted in `inFlight` and pushed on this
  // thread's frame chain for its whole duration, including the handler call.
  class oscDispatchScope {
  public:
    oscDispatchScope(const YSE::PATCHER::patcherImplementation* owner,
                     std::atomic<unsigned int>& inFlight)
      : frame_{owner, tOscFrames}, inFlight_(inFlight) {
      inFlight_.fetch_add(1, std::memory_order_seq_cst);
      tOscFrames = &frame_;
    }
    ~oscDispatchScope() {
      tOscFrames = frame_.previous;
      inFlight_.fetch_sub(1, std::memory_order_release);
    }
    oscDispatchScope(const oscDispatchScope&) = delete;
    oscDispatchScope& operator=(const oscDispatchScope&) = delete;
    oscDispatchScope(oscDispatchScope&&) = delete;
    oscDispatchScope& operator=(oscDispatchScope&&) = delete;

  private:
    oscDispatchFrame frame_;
    std::atomic<unsigned int>& inFlight_;
  };

  // The outlet index a serialised "output N" key names, or -1 if the key is not
  // one (issue #734). pObject::DumpJson writes the outlets under these keys and
  // ParseJSON used to walk them with a loop counter, which only agrees with the
  // key while the keys happen to come back in numeric order — and they do not:
  // a nlohmann json object is a std::map<std::string, json>, so it replays them
  // in *string* order, "output 10" ahead of "output 2". Objects with more than
  // ten outlets are ordinary (.route, .sel and .trigger all grow one per
  // creation argument), and for those every edge from outlet 2 upward came back
  // on an outlet the file never named.
  constexpr const char kOutletKeyPrefix[] = "output ";
  // Longest run of digits still comfortably inside an int. No object has
  // anywhere near a billion outlets, so a longer run is a malformed key, not a
  // big one — reject it instead of overflowing.
  constexpr std::size_t kMaxOutletDigits = 9;

  int OutletIndexFromKey(const std::string& key) {
    constexpr std::size_t prefixLength = sizeof(kOutletKeyPrefix) - 1;
    if (key.compare(0, prefixLength, kOutletKeyPrefix) != 0) return -1;
    const std::size_t digits = key.size() - prefixLength;
    if (digits == 0 || digits > kMaxOutletDigits) return -1;
    int index = 0;
    for (std::size_t i = prefixLength; i < key.size(); i++) {
      const char c = key[i];
      if (c < '0' || c > '9') return -1;
      index = (index * 10) + (c - '0');
    }
    return index;
  }
} // namespace

YSE::THREAD patcherImplementation::CallingThread(YSE::THREAD tag) const {
  if (tag == YSE::T_DSP) return YSE::T_DSP;
  return tRenderingPatcher == this ? YSE::T_DSP : YSE::T_GUI;
}

// See graphReadScope in graphState.h for the contract. ``Parent()`` is the
// owning patcherImplementation by construction (set via SetParent when the
// object is added); null for a standalone object or the patcher itself, which
// have no snapshot to consult.
graphReadScope::graphReadScope(const pObject* object) {
  if (object == nullptr) return;
  auto* p = static_cast<patcherImplementation*>(object->Parent());
  if (p == nullptr) return;

  // The renderer (issue #962): only the thread inside this patcher's Calculate
  // gets the block's pin, because the reclaimer's two-block grace counts that
  // thread's blocks and nobody else's. The frame marker is set after the pin
  // and cleared after the unpin, so inside the frame this load sees this
  // block's snapshot. This is the whole of the audio path: one TLS load, one
  // atomic load.
  if (tRenderingPatcher == p) {
    graph_ = p->currentBlockGraph_.load(std::memory_order_acquire);
    return;
  }

  // Already inside a send on this thread for this patcher: same pin, same
  // snapshot for the whole fan-out.
  control_ = p;
  if (tControlPatcher == p) {
    graph_ = tControlGraph;
    return;
  }

  // Outermost control-side read (issue #963): pin, then load the published
  // snapshot. All seq_cst, against the seq_cst publish in RebuildAndPublish
  // and the seq_cst pin load in ReclaimElapsed. A retired graph G is freed
  // only by a pass whose pin load L read 0. The publish that retired G
  // happens-before L (it precedes the retire-list push, which precedes the
  // pass, both under reclaimMtx_). If L read 0 it precedes this increment in
  // the single seq_cst order, so it precedes the load below, which therefore
  // sees the publish that retired G or a later one — never G. A graph loaded
  // here is retired later still, by a pass that sees the pin until Release.
  p->objectPins_.fetch_add(1, std::memory_order_seq_cst);
  graph_ = p->active_.load(std::memory_order_seq_cst);
  savedPatcher_ = tControlPatcher;
  savedGraph_ = tControlGraph;
  tControlPatcher = p;
  tControlGraph = graph_;
  pinned_ = p;
}

// A load under a pin this thread already holds: the ordering argument in the
// constructor applies unchanged, the increment having come before this load.
const YSE::PATCHER::GraphState* graphReadScope::Latest() const {
  if (control_ == nullptr) return nullptr;
  return control_->active_.load(std::memory_order_seq_cst);
}

void graphReadScope::Release() {
  tControlPatcher = savedPatcher_;
  tControlGraph = savedGraph_;
  pinned_->ReleasePin();
}

void patcherImplementation::ReleasePin() {
  // One step from "pinned" to "leaving", so the destructor never sees neither
  // while this thread still has the patcher to touch.
  const std::uint64_t before = objectPins_.fetch_add(kPinLeaving - 1, std::memory_order_seq_cst);
  if ((before & kPinMask) == 1) WakeReclaim();
  // Then out. Nothing here may touch the patcher after that, unless this was the
  // last pin of one nobody owns: taking the mark off in the same step makes this
  // thread, and no other, the one that has it deleted (issue #1513). Acquire:
  // the delete comes after every use made under the other pins.
  std::uint64_t pins = objectPins_.load(std::memory_order_relaxed);
  bool last = false;
  do {
    last = pins == (kPinLastDeletes | kPinLeaving);
  } while (!objectPins_.compare_exchange_weak(
      pins, last ? 0 : pins - kPinLeaving, std::memory_order_acq_rel, std::memory_order_relaxed));
  if (last) QueueDelete();
}

void patcherImplementation::QueueDelete() {
  patcherImplementation* head = unpinnedHead_.load(std::memory_order_relaxed);
  do {
    nextUnpinned_ = head;
  } while (!unpinnedHead_.compare_exchange_weak(head, this, std::memory_order_release,
                                                std::memory_order_relaxed));
  // From here on a job queued for another patcher may have deleted this one. Not
  // a job of the patcher's own: it would have to outlive its run() to be
  // released, and run() deletes the patcher.
  struct deleteJob : INTERNAL::threadPoolJob {
    void run() override {
      DeleteUnpinned();
    }
  };
  // Global() first, so that its pool outlives the job at exit.
  INTERNAL::global& global = INTERNAL::Global();
  static deleteJob job;
  global.addSlowJob(&job);
}

void patcherImplementation::DeleteUnpinned() {
  patcherImplementation* patcher = unpinnedHead_.exchange(nullptr, std::memory_order_acquire);
  while (patcher != nullptr) {
    patcherImplementation* next = patcher->nextUnpinned_;
    delete patcher;
    patcher = next;
  }
}

patcherImplementation::patcherImplementation(int mainOutputs, YSE::patcher* head)
  : pObject(false),
    head(head),
    autoName_("patcher_" +
              std::to_string(g_nextPatcherIndex.fetch_add(1, std::memory_order_relaxed))),
    patcherName(autoName_),
    busOrigin_(g_nextBusOrigin.fetch_add(1, std::memory_order_relaxed)),
    voices_(std::make_shared<voiceSource>(*this, busOrigin_)) {
  output.resize(mainOutputs);
  // Pre-size the audio-thread list-delivery scratch so SetList never allocates
  // on the callback path (issue #225).
  listScratch_.reserve(kValueListCap);
  reclaimJob_.owner = this;
  signalBusJob_.owner = this;
  busHold_.owner = this;
  outgoingJob_.owner = this;
  {
    patcherList& patchers = Patchers();
    const std::scoped_lock lock(patchers.mutex);
    patchers.all.emplace(busOrigin_, this);
  }
  g_livePatchers.fetch_add(1, std::memory_order_relaxed);
}

patcherImplementation::patcherImplementation(std::shared_ptr<voiceSource> source,
                                             const voiceDefinition& from)
  : pObject(false),
    head(nullptr),
    autoName_(from.name),
    patcherName(autoName_),
    busOrigin_(source->BusOrigin()),
    voices_(std::move(source)),
    note_(std::make_unique<voiceNote>()),
    copyNumber_(g_nextCopy.fetch_add(1, std::memory_order_relaxed)) {
  output.resize(static_cast<std::size_t>(std::max(from.channels, 1)));
  listScratch_.reserve(kValueListCap);
  reclaimJob_.owner = this;
  signalBusJob_.owner = this;
  busHold_.owner = this;
  outgoingJob_.owner = this;
  g_livePatchers.fetch_add(1, std::memory_order_relaxed);
}

bool patcherImplementation::Mount() {
  // Under mtx (issue #1409): LeaveStaleRun writes queued plans straight into a
  // patcher it finds without a renderer, under mtx. A mount between that check
  // and those stores would let the sound's first block read the fields
  // mid-write; taking the lock puts the stores before the mount, and so before
  // anything the sound renders.
  std::scoped_lock lk(mtx);
  // A sound starts outside a render run (issue #1414).
  if (!HasRendererUnlocked()) LeaveStaleRunUnlocked();
  Owner expected = Owner::HOST;
  if (!owner_.compare_exchange_strong(expected, Owner::SHARED, std::memory_order_acq_rel))
    return false;
  voices_->StoreUser().players.fetch_add(1, std::memory_order_relaxed);
  return true;
}

void patcherImplementation::AttachInserts(unsigned int count) {
  std::scoped_lock lk(mtx);
  // As in Mount (issue #1414): an insert starts outside a run.
  if (!HasRendererUnlocked()) LeaveStaleRunUnlocked();
  // The first insert puts the patcher on the list whose runs the engine ends
  // between blocks (issue #1415).
  if (inserts_ == 0 && count != 0) JoinInsertList();
  inserts_ += count;
  voices_->StoreUser().players.fetch_add(static_cast<int>(count), std::memory_order_relaxed);
}

void patcherImplementation::LeaveStaleRunUnlocked() {
  // Nothing renders the patcher (the caller checked, under mtx), so the claim
  // can only be a run a renderer left behind when it went away mid-run: a
  // sound deleted while playing, an insert. Nothing is reading the fields, as
  // in SetObjectParams's no-renderer path, so land what that run left queued
  // and free the claim: free means nothing waits in the queue. A control thread
  // that holds the claim without mtx (Settle, issue #1480) lands it itself.
  if ((claim_.load(std::memory_order_acquire) & kClaimRun) == 0) return;
  ApplyPendingParams(active_.load(std::memory_order_acquire));
  claim_.store(kClaimFree, std::memory_order_release);
}

void patcherImplementation::LeaveStaleRun() {
  // A copy always has its voice, which ends every run.
  if (IsVoiceCopy() || (claim_.load(std::memory_order_acquire) & kClaimRun) == 0) return;
  const std::scoped_lock lk(mtx);
  if (!HasRendererUnlocked()) LeaveStaleRunUnlocked();
}

void patcherImplementation::DetachInsert() {
  std::scoped_lock lk(mtx);
  if (inserts_ == 0) return;
  voices_->StoreUser().players.fetch_sub(1, std::memory_order_relaxed);
  // The last insert takes the patcher off the engine's list (issue #1415)
  // before the patcher can be destroyed. A run it leaves behind is a stale
  // one, which the next Mount or AttachInserts clears.
  if (--inserts_ == 0) LeaveInsertList();
}

void patcherImplementation::JoinInsertList() {
  // Control thread, under mtx. insertListBusy_ is held only for a few stores
  // here or for one walk on the audio thread, so the spin is short.
  while (insertListBusy_.exchange(true, std::memory_order_acquire))
    std::this_thread::yield();
  insertPrev_ = nullptr;
  insertNext_ = insertListHead_;
  if (insertListHead_ != nullptr) insertListHead_->insertPrev_ = this;
  insertListHead_ = this;
  // Release: the links above come before the walk that acquires the flag.
  insertListBusy_.store(false, std::memory_order_release);
}

void patcherImplementation::LeaveInsertList() {
  // Control thread, under mtx, or BeginTeardown. Once the flag is ours no
  // walk is inside the list, and none can reach this patcher after the
  // unlink: it may be freed as soon as this returns.
  while (insertListBusy_.exchange(true, std::memory_order_acquire))
    std::this_thread::yield();
  if (insertPrev_ != nullptr) {
    insertPrev_->insertNext_ = insertNext_;
  } else {
    insertListHead_ = insertNext_;
  }
  if (insertNext_ != nullptr) insertNext_->insertPrev_ = insertPrev_;
  insertPrev_ = nullptr;
  insertNext_ = nullptr;
  insertListBusy_.store(false, std::memory_order_release);
}

void patcherImplementation::EndIdleInsertRuns() {
  // Audio thread, between blocks (issue #1415): the device manager calls this
  // after each block it renders, and on a callback that renders none, once
  // the render workers have left the block. Never waits: a control thread
  // joining or leaving the list holds the flag for a few stores, and then
  // this block ends no run. The next call does, for every patcher no insert
  // processed in between, so a run ends at most one block late.
  if (insertListBusy_.exchange(true, std::memory_order_acquire)) return;
  for (patcherImplementation* p = insertListHead_; p != nullptr; p = p->insertNext_) {
    // Not processed since the last walk: its host stopped processing it, or
    // it was bypassed or detached. EndRun lands what the run left queued and
    // frees the claim; outside a run it does nothing.
    if (!p->insertProcessed_.exchange(false, std::memory_order_relaxed)) p->EndRun();
  }
  insertListBusy_.store(false, std::memory_order_release);
}

bool patcherImplementation::HasRendererUnlocked() const {
  // A synth voice renders its copy (issue #1479).
  if (IsVoiceCopy()) return true;
  // HOST is the only state without a sound: SHARED has one mounted, and SOUND
  // means the host's patcher is gone and the sound alone holds the graph.
  return owner_.load(std::memory_order_acquire) != Owner::HOST || inserts_ != 0;
}

bool patcherImplementation::EnterRun() {
  // Audio thread (issue #1414). Only the renderer sets kClaimRun and only it
  // takes it away, so once in a run this is one relaxed load per block. For an
  // insert that is EndIdleInsertRuns (issue #1415), between blocks on the
  // thread that drives them: the render scheduler orders it before this.
  std::uint8_t claim = claim_.load(std::memory_order_relaxed);
  if ((claim & kClaimRun) != 0) {
    // A plan was queued during the run. Clear the mark before this block's
    // drain, acquiring the control thread's release of it, so the drain sees
    // every plan whose mark it clears. A plan marked after this is EndRun's.
    if ((claim & kClaimPending) != 0) {
      claim_.fetch_and(static_cast<std::uint8_t>(~kClaimPending), std::memory_order_acquire);
    }
    return true;
  }
  // The run starts here, unless a control thread holds the claim. Acquire:
  // the stores of a plan written outside the run come before this block.
  std::uint8_t expected = kClaimFree;
  return claim_.compare_exchange_strong(expected, kClaimRun, std::memory_order_acquire,
                                        std::memory_order_relaxed);
}

void patcherImplementation::EndRun() {
  // Audio thread, the renderer's (issue #1414), or for an insert the engine's
  // between blocks (EndIdleInsertRuns, issue #1415). Outside a run there is
  // nothing to end, and a control thread's kClaimControl is not ours to free.
  std::uint8_t claim = claim_.load(std::memory_order_relaxed);
  if ((claim & kClaimRun) == 0) return;
  for (;;) {
    if ((claim & kClaimPending) != 0) {
      // A plan queued since the last block's drain: land it now, at this
      // block boundary, rather than leave it for a run that may not come.
      // Outside any block, so it marks its own read of the published graph
      // (issue #1426).
      claim_.fetch_and(static_cast<std::uint8_t>(~kClaimPending), std::memory_order_acquire);
      LandOnAudioThread();
    }
    // Release: every read of the run's blocks, and the stores of the drain
    // above, come before a control thread's next write. A control thread
    // that marks a new plan pending first makes this fail, and the loop
    // drains it too: each pass needs a SetParams to land in between.
    claim = kClaimRun;
    if (claim_.compare_exchange_strong(claim, kClaimFree, std::memory_order_release,
                                       std::memory_order_relaxed)) {
      return;
    }
  }
}

void patcherImplementation::LandOnAudioThread() {
  const renderScope reading(*this);
  const GraphState* g = active_.load(std::memory_order_seq_cst);
  // Values too (issue #1480), with the marks of a block, so that everything they
  // reach knows that this is the audio thread.
  currentBlockGraph_.store(g, std::memory_order_release);
  {
    const renderFrameGuard frame(this);
    DeliverQueued(g);
    if (fileScheduler* io = fileIO_.load(std::memory_order_acquire))
      io->DeliverComplete(g, YSE::T_GUI);
  }
  currentBlockGraph_.store(nullptr, std::memory_order_release);
}

void patcherImplementation::LandOnControlThread() {
  // The pin before the load, as in graphReadScope.
  const objectPin pin(*this);
  const GraphState* g = active_.load(std::memory_order_seq_cst);
  const landingGuard landing(this, g);
  // First: a document that was parsed before a message came goes in before it.
  TakeResults(g);
  DeliverQueued(g);
  if (fileScheduler* io = fileIO_.load(std::memory_order_acquire))
    io->DeliverComplete(g, YSE::T_GUI);
}

void patcherImplementation::Settle() {
  // What it delivers may have the host destroy the patcher.
  const objectPin pin(*this);
  std::uint8_t claim = claim_.load(std::memory_order_acquire);
  for (;;) {
    if ((claim & kClaimRun) != 0) {
      // The run of a renderer that is gone would leave this queued for good.
      LeaveStaleRun();
      claim = claim_.load(std::memory_order_acquire);
    }
    if (claim != kClaimFree) {
      // Somebody holds the claim: a run, or another control thread. Mark it, and
      // they look again before they let go. Also when it is marked already: the
      // release puts what was queued before this in front of their next look.
      if (claim_.compare_exchange_weak(claim, static_cast<std::uint8_t>(claim | kClaimPending),
                                       std::memory_order_acq_rel, std::memory_order_acquire)) {
        return;
      }
      continue;
    }
    if (claim_.compare_exchange_weak(claim, kClaimControl, std::memory_order_acquire,
                                     std::memory_order_acquire)) {
      break;
    }
  }
  LandAndRelease();
}

void patcherImplementation::LandAndRelease() {
  // A block that starts now finds the claim taken and is silent.
  for (;;) {
    try {
      LandOnControlThread();
    } catch (...) {
      // A host callback threw. With the claim kept, nothing could play this any
      // more.
      claim_.store(kClaimFree, std::memory_order_release);
      throw;
    }
    std::uint8_t claim = kClaimControl;
    if (claim_.compare_exchange_strong(claim, kClaimFree, std::memory_order_release,
                                       std::memory_order_relaxed)) {
      return;
    }
    claim_.fetch_and(static_cast<std::uint8_t>(~kClaimPending), std::memory_order_acquire);
  }
}

patcherImplementation::settlesLater::settlesLater(patcherImplementation& patcher)
  : patcher_(patcher), holds_([&patcher] {
      patcher.LeaveStaleRun();
      std::uint8_t free = kClaimFree;
      return patcher.claim_.compare_exchange_strong(free, kClaimControl, std::memory_order_acquire,
                                                    std::memory_order_relaxed);
    }()) {}

patcherImplementation::settlesLater::~settlesLater() {
  if (!holds_) return;
  try {
    patcher_.LandAndRelease();
  } catch (...) {
    INTERNAL::EmitNoThrow(E_ERROR, "patcher: could not deliver what was sent during a load");
  }
}

std::shared_ptr<voiceSource> patcherImplementation::Forward() const {
  return IsVoiceCopy() || !voices_->Active() ? nullptr : voices_;
}

bool patcherImplementation::HasIdleFiles() const {
  const fileScheduler* io = fileIO_.load(std::memory_order_acquire);
  return io != nullptr && (claim_.load(std::memory_order_relaxed) & kClaimRun) == 0 &&
         io->PendingCount() != 0;
}

bool patcherImplementation::ServesIdle() const {
  return !IsVoiceCopy() && voices_->Active() &&
         (claim_.load(std::memory_order_relaxed) & kClaimRun) == 0;
}

bool patcherImplementation::HasNewParameters() const {
  const GraphState* g = active_.load(std::memory_order_seq_cst);
  return g != nullptr && std::any_of(g->parameters.begin(), g->parameters.end(),
                                     [](parameterObject* object) { return object->HasNew(); });
}

bool patcherImplementation::MayHaveResults(bool files) const {
  return takesResults_.load(std::memory_order_relaxed) ||
         resumes_.load(std::memory_order_relaxed) || (files && HasIdleFiles()) || ServesIdle();
}

bool patcherImplementation::HasResults(bool files) const {
  if (resumes_.load(std::memory_order_relaxed)) return true;
  if (files && HasIdleFiles()) return true;
  if (ServesIdle() && HasNewParameters()) return true;
  if (!takesResults_.load(std::memory_order_relaxed)) return false;
  const GraphState* g = active_.load(std::memory_order_seq_cst);
  return g != nullptr && std::any_of(g->resultPollers.begin(), g->resultPollers.end(),
                                     [](pObject* object) { return object->HasResult(); });
}

void patcherImplementation::TakeResults(const GraphState* g) {
  if (g == nullptr) return;
  for (pObject* object : g->resultPollers) {
    if (object->HasResult()) object->Calculate(YSE::T_GUI);
  }
}

bool patcherImplementation::DetachVoices() {
  // The voices leave a document for a store with a name to this patch (issue
  // #1576), and so what a parameter does to one (issue #1577). So what was sent to
  // it goes in before it is gone.
  if (voices_->HasFollowers()) {
    const objectPin pin(*this);
    if (const GraphState* g = active_.load(std::memory_order_seq_cst)) {
      for (pObject* object : g->resultPollers)
        object->FinishResult();
    }
    // Again when a voice had the store just then, but not for ever: a sound that
    // still renders this takes it in its next block.
    for (int i = 0; i < 100 && HasResults(false); i++) {
      Settle();
      std::this_thread::yield();
    }
  }
  return voices_->Detach();
}

bool patcherImplementation::IsMounted() const {
  return owner_.load(std::memory_order_acquire) == Owner::SHARED;
}

bool patcherImplementation::ReleaseFromHost() {
  // HOST: no sound has the graph, so the host deletes it. SHARED: the sound
  // still does, and SOUND tells it to delete when it lets go.
  return owner_.exchange(Owner::SOUND, std::memory_order_acq_rel) == Owner::HOST;
}

bool patcherImplementation::ReleaseFromSound() {
  // Before the exchange: after it the host may delete this at any moment.
  voices_->StoreUser().players.fetch_sub(1, std::memory_order_relaxed);
  // SOUND: the host's patcher is gone, so the sound side deletes. SHARED: the
  // host still owns it, and HOST leaves the delete to it.
  if (owner_.exchange(Owner::HOST, std::memory_order_acq_rel) != Owner::SOUND) return false;
  // Nobody else has the graph now, but a send may still be inside it: a value
  // for a .r that the bus is delivering (issue #1513), or a timer's tick (issue
  // #1525). The destructor would wait for it. Tear the patch down first: that
  // takes every .r off the bus and stops every timer, and a delivery or a tick
  // that began before that has its pin by then (BusDeliveryHold, timerBridge).
  // So no pin after it means that nothing can still reach an object. If the
  // teardown threw, the destructor has to try again, and to wait.
  return !BeginTeardown() || !LeaveToLastPin();
}

bool patcherImplementation::LeaveToLastPin() {
  std::uint64_t pins = objectPins_.load(std::memory_order_acquire);
  while (pins != 0) {
    if (objectPins_.compare_exchange_weak(pins, pins | kPinLastDeletes, std::memory_order_acq_rel,
                                          std::memory_order_acquire)) {
      return true;
    }
  }
  return false;
}

std::size_t patcherImplementation::LiveCount() {
  return g_livePatchers.load(std::memory_order_relaxed);
}

// The whole scoped address — not just its slot — has to fit the bus's fixed
// name slot, or a T_DSP publish is truncated there while the in-patcher path is
// not (issue #921).
static_assert(patcherImplementation::MAX_SCOPED_ADDRESS_LENGTH <=
                  YSE::INTERNAL::NamedBus::kNameCapacity,
              "patcher.<name>.<slot> must fit NamedBus::kNameCapacity");

std::string patcherImplementation::ScopedAddressPrefix() const {
  // Reserved "patcher." prefix (issue #894), matching sound./channel./synth.:
  // a patcher named "synth1" no longer shares the freeform "synth1.*" space.
  return "patcher." + patcherName + ".";
}

std::string patcherImplementation::ScopedAddress(const std::string& name) const {
  return ScopedAddressPrefix() + name;
}

void patcherImplementation::SetName(const std::string& requested) {
  // "" means "no chosen name" (issue #896): the patcher goes back to the name it
  // was born with, the same answer an unnamed patcher gives at create().
  const std::string& n = requested.empty() ? autoName_ : requested;
  if (n == patcherName) return;
  // Refused rather than truncated (issue #921): the name is the variable part
  // of every scoped address, and the address budget only holds for a bounded
  // one. Keeping the old name leaves every object's cached address valid.
  if (n.size() > MAX_PATCHER_NAME_LENGTH) {
    INTERNAL::LogImpl().emit(E_ERROR, "patcher: name \"" + n + "\" is longer than " +
                                          std::to_string(MAX_PATCHER_NAME_LENGTH) +
                                          " characters; ignored");
    return;
  }
  mtx.lock();
  patcherName = n;
  // Re-anchor every name-scoped object (gSend/gReceive/gForward, the shared
  // stores, gBag/gTable's send prefix) on the new name. Each one knows its own
  // addresses, so the hook is virtual rather than a per-type chain here — a new
  // name-scoped object cannot be forgotten (issue #893). The hooks touch only
  // the object's own subscription / binding, so iterating is safe.
  for (auto& x : objects)
    x.second->OnPatcherRenamed();
  // A ~poly's voices address the same scope (issue #1040).
  std::vector<pObject*> voices;
  CollectVoiceObjects(voices);
  for (pObject* object : voices)
    object->OnPatcherRenamed();
  // The patcher itself holds the bus addresses of the parameters (issue #1495).
  for (auto& [slot, entry] : parameters_) {
    if (entry.bus == 0) continue; // the next publish reads the new name
    UnsubscribeParameter(entry);
    SubscribeParameter(slot, entry);
  }
  // Its voices have the name too (issue #1480). In line under the lock, so that
  // of two names the last one stays there as it does here.
  const std::shared_ptr<voiceSource> copies = Forward();
  if (copies != nullptr) copies->Post(voiceMessage::Rename(n));
  mtx.unlock();
  if (copies != nullptr) copies->Flush();
}

void patcherImplementation::JoinSession() {
  struct held {
    explicit held(patcherImplementation& p) : pin(p), patcher(p) {}
    objectPin pin;
    patcherImplementation& patcher;
  };
  // Pinned, and not under the lock of the list: a thread that has a patcher's
  // mtx may be making or deleting another patcher.
  std::deque<held> patchers;
  {
    patcherList& list = Patchers();
    const std::scoped_lock lock(list.mutex);
    for (const auto& entry : list.all)
      patchers.emplace_back(*entry.second);
  }
  for (held& each : patchers)
    each.patcher.RejoinBus();
}

void patcherImplementation::RejoinBus() {
  const std::scoped_lock lk(mtx);
  std::vector<pObject*> all;
  all.reserve(objects.size());
  for (const auto& any : objects)
    all.push_back(any.second);
  CollectVoiceObjects(all);
  for (pObject* object : all) {
    if (strcmp(object->Type(), YSE::OBJ::G_RECEIVE) == 0)
      static_cast<gReceive*>(object)->Resubscribe();
  }
  for (auto& [slot, entry] : parameters_) {
    if (!entry.used) continue;
    UnsubscribeParameter(entry);
    SubscribeParameter(slot, entry);
  }
}

bool patcherImplementation::BeginTeardown() {
  if (tornDown_) return true;
  // First: JoinSession pins what is on the list, and nothing may take a new pin
  // once the patcher is torn down.
  if (!IsVoiceCopy()) {
    patcherList& patchers = Patchers();
    const std::scoped_lock lock(patchers.mutex);
    patchers.all.erase(busOrigin_);
  }
  // While the patch is whole: synth voices made from it need its definition
  // from here on (issue #1479). A copy tells the source that it goes.
  try {
    if (IsVoiceCopy()) {
      voices_->Forget(*this);
    } else {
      DetachVoices();
    }
  } catch (...) {
    INTERNAL::EmitNoThrow(E_ERROR, "patcher: could not keep the patch for its synth voices");
  }
  // Off the engine's insert list before anything else (issue #1415), in case
  // the patcher goes before an insert built on it: the audio thread's walk
  // must not reach freed memory.
  if (inserts_ != 0) LeaveInsertList();
  voices_->StoreUser().players.fetch_sub(static_cast<int>(inserts_), std::memory_order_relaxed);
  inserts_ = 0;
  // Stop scheduling reclaim passes first, so the destructor's joins terminate.
  shuttingDown_.store(true, std::memory_order_release);
  // A destructor is implicitly noexcept, so anything escaping the teardown
  // would call std::terminate() and take the host process down instead of
  // shutting the engine down (issue #414). Clear() locks and allocates, so it is
  // the one step that can realistically throw — guard it on its own, because the
  // destructor's joins and FreeAllRetired() must run even when it fails: a
  // reclaim pass still on the background pool holds `this` and the retire lists
  // it is draining.
  try {
    // memory cleanup
    Clear();
    // Every object is retired now, and a timer may still run in one: Clear stops
    // no .clocker, and a send that began before it can start a .metro again. Stop
    // them all for good, or one ticks into the graph as it is freed (issues #1526,
    // #1531). This does not wait: a tick that is running has its pin.
    {
      std::scoped_lock lk(reclaimMtx_);
      for (const RetiredObject& r : retiredObjects_)
        r.object->StopTimer();
    }
    tornDown_ = true;
  } catch (...) {
    INTERNAL::EmitNoThrow(E_ERROR, "PATCHER::patcherImplementation Clear swallowed exception");
  }
  return tornDown_;
}

patcherImplementation::~patcherImplementation() {
  BeginTeardown();
  try {
    // A reclaim pass already handed to the background pool may still be draining
    // the retire lists; wait for it to finish before we free those lists from
    // under it. shuttingDown_ guarantees no new one is asked for.
    // These joins are a spin-wait on an atomic flag (INTERNAL::threadPoolJob), not
    // std::thread::join, so they carry no system_error of their own. This
    // destructor is not always on a control thread: a patcher a sound owns is
    // freed by the sound manager's delete job on the background pool's one
    // worker, and there the joins run a still-queued pass themselves rather
    // than wait for that worker to reach it (issue #1257).
    reclaimJob_.join();
    // A signal-bus sync (issue #1136) takes mtx and walks the objects; it saw
    // shuttingDown_ or ran before Clear(), and nothing queues another now.
    signalBusJob_.join();
    // A render-path send drain (issue #1353) saw shuttingDown_ or finished.
    outgoingJob_.join();
    // FreeAllRetired ignores pins, so let a control thread still inside a
    // pinned use (issue #961) — one that looked an object up before Clear()
    // removed it — finish first. A send or a tick that is running holds a pin
    // too, and after BeginTeardown none can start. This waits only in a host's
    // delete: on the pool ReleaseFromSound has left a pinned patcher to its last
    // pin (issue #1513).
    while (objectPins_.load(std::memory_order_acquire) != 0)
      std::this_thread::yield();
    // One of them may have asked for a pass as it left, having read
    // shuttingDown_ before it was set.
    reclaimJob_.join();
    // The audio thread is stopped at destruction, so reclaim unconditionally:
    // the remaining retire lists (and the final published snapshot) are freed
    // here rather than waiting on the block counter.
    FreeAllRetired();
  } catch (...) {
    INTERNAL::EmitNoThrow(E_ERROR, "PATCHER::patcherImplementation destructor swallowed exception");
  }
  // Last, and outside the guard above rather than inside it: ~fileScheduler
  // joins the background jobs still holding its slots and the reclaim job
  // shares that one worker thread, so the reclaim joins have to come first — but
  // the file table must be freed even when the step before it failed, exactly as
  // those joins must run even when Clear() failed (issue #683). Nothing here can
  // throw: the join is a spin on an atomic flag, and no object can still ask for
  // a file because Clear() ran above.
  delete fileIO_.exchange(nullptr, std::memory_order_acq_rel);
  // Joined above, unless a step before that failed.
  outgoingJob_.join();
  delete outgoingQueue_.exchange(nullptr, std::memory_order_acq_rel);
  g_livePatchers.fetch_sub(1, std::memory_order_relaxed);
}

void patcherImplementation::EnsureFileIO(bool large) {
  // Control thread, under mtx (see the header). Idempotent: the first
  // file-capable object to join builds the table and every later one finds it.
  if (fileScheduler* there = fileIO_.load(std::memory_order_acquire)) {
    if (large) there->AddLargePlaces();
    return;
  }
  auto* io = new fileScheduler();
  if (large) io->AddLargePlaces();
  // A resolver the host installed before any file-capable object joined
  // (issue #1255). The scheduler is not published yet, so nothing can be
  // inside a resolver on its behalf and the grace wait is immediate.
  io->SetResolver(pathResolver_, resolveTimeoutMs_);
  if (IsVoiceCopy()) io->RefuseWrites(*voices_);
  fileIO_.store(io, std::memory_order_release);
}

void patcherImplementation::SetPathResolver(pathResolver* resolver, unsigned int timeoutMs) {
  fileScheduler* io = nullptr;
  {
    const std::lock_guard<std::mutex> lock(mtx);
    pathResolver_ = resolver;
    resolveTimeoutMs_ = timeoutMs;
    io = fileIO_.load(std::memory_order_acquire);
  }
  // Its synth voices ask it too (issue #1479). A copy passes nothing on.
  if (!IsVoiceCopy()) voices_->SetPathResolver(resolver, timeoutMs);
  // Outside mtx: the grace wait below waits for a Resolve call in progress on
  // the background pool, and a resolver that calls back into this patcher
  // would take mtx. Once built, the scheduler lives as long as the patcher.
  if (io != nullptr) io->SetResolver(resolver, timeoutMs);
}

const char* patcherImplementation::Type() const {
  return YSE::OBJ::PATCHER;
}

void patcherImplementation::Calculate(YSE::THREAD thread) {
  // works a bit different in case of patchers!
  // only called by the main patcher to generate output.
  //
  // The render claim first (issue #1414), before anything below reads an
  // object. A control thread writing a SetParams plan into a patcher outside
  // a run holds it for a few stores; the block does not wait for them. It
  // renders silence, touches nothing else (no counter, no pin), and the next
  // block tries again. Only the first block of a run can meet this.
  if (!EnterRun()) {
    for (unsigned int i = 0; i < output.size(); i++) {
      output[i] = 0;
    }
    return;
  }

  // No mutex here (issue #226): the topology is read through one atomic load
  // of the published GraphState, pinned for the whole block so every send and
  // readiness query the traversal makes resolves against a coherent snapshot.
  // The scope comes before the load and goes after everything that reads the
  // snapshot: while it is open the reclaimer counts blocks (issue #1426).
  const renderScope rendering(*this);
  const GraphState* g = active_.load(std::memory_order_seq_cst);
  // The render load (issue #1172), timed only while a ~dspstress asks for it:
  // two steady_clock reads per block, the clock the render scheduler and the
  // device callbacks already read on this thread. No syscall that can block.
  const bool timed = g != nullptr && g->measureLoad;
  std::chrono::steady_clock::time_point blockStart;
  if (timed) blockStart = std::chrono::steady_clock::now();
  audioBlock_.fetch_add(1, std::memory_order_acq_rel);
  currentBlockGraph_.store(g, std::memory_order_release);
  // The DSP switch (issue #1043), read once after the drains below so a
  // `start` or `stop` they deliver applies to this block, and a `stop` sent
  // during the render cannot silence half of it.
  bool dspOn = false;

  // Mark the frame, after the pin so "inside this patcher's Calculate" always
  // implies "this patcher has a snapshot pinned". This is what lets a handler
  // dispatched with T_GUI from one of the drains below discover that it is on
  // the audio callback and take the lock-free route (issue #690) — see
  // CallingThread in the header.
  renderFrameGuard frame(this);

  // Apply queued scalar param plans first (issue #234), then deliver queued
  // value messages (PassBang/PassData), both before rendering and against the
  // pinned snapshot. Param stores land before any handler or render read of
  // this block, so a SetParams that precedes a PassData on the control thread
  // is also observed in that order here.
  DeliverQueued(g);
  // Give any domain-clock binding still waiting on its clock another chance to
  // find it (issue #688), before the deferred drain below reads beat positions
  // through those bindings. Rate-limited inside Poll to one bounded walk every
  // clockBridge::RESOLVE_INTERVAL_BLOCKS blocks; it never allocates or locks.
  clocks_.Poll(audioBlock_.load(std::memory_order_relaxed));
  // Then everything the deferred-message scheduler has due (issue #628) — after
  // the value drain so a value delivered this block can arm a deferral that is
  // honestly "later", and before the render with the same T_GUI semantics as
  // the value drain: the delivery sets state / forwards values, and the block's
  // own traversal renders whatever it caused.
  scheduler_.DeliverDue(g, YSE::T_GUI);

  // Then whatever the background pool has finished reading or writing (issue
  // #683), in the same kind of dispatch frame and against the same pinned
  // snapshot. After the deferred drain rather than before it, so a file
  // completion is the last thing that can arm work for a later block.
  if (fileScheduler* io = fileIO_.load(std::memory_order_acquire)) {
    io->DeliverComplete(g, YSE::T_GUI);
  }

  if (g != nullptr) {
    // Then the objects fed from outside the patch (issue #529): the MIDI-input
    // family, whose events came in on RtMidi's thread and are waiting in a
    // lock-free queue. Last of the drains and before the render, so a message
    // that arrived between two blocks reaches the patch in the block that
    // follows it and everything it triggers is rendered by that same block.
    //
    // T_GUI, like every other drain above, and for the same reason: the tag is
    // dispatch semantics rather than thread identity, and an object that needs
    // to know it is really on the audio callback asks CallingThread (#690).
    for (unsigned int i = 0; i < g->pollers.size(); i++) {
      g->pollers[i]->Calculate(YSE::T_GUI);
    }
    // And, in the copy a synth voice plays, the note (issue #1479).
    if (note_ != nullptr) DeliverNote(*g);
    dspOn = DspOn();
    // ~dsptime counts from the first block after the switch comes back on
    // (issue #1172).
    if (dspOn && !dspWasOn_) dspTimeMs_.store(0.0, std::memory_order_release);
    dspWasOn_ = dspOn;

    // While the patcher's DSP is off (issue #1043), the drains above still
    // run, so a `start` can arrive, but no signal object computes and the
    // output below stays silent.
    if (dspOn) {
      // invalidate all dsp buffers
      for (unsigned int i = 0; i < g->objects.size(); i++) {
        g->objects[i]->ResetDSP();
      }

      // Render the signal graph in the order compiled at publish time (issue
      // #1185): each start point, then everything it completes, depth-first, as
      // the recursive push used to visit them. A buffer arriving during the walk
      // is stored without computing its object; the walk reaches that object
      // itself. CalculateIfReady still checks every input, so an object whose
      // source sent nothing this block is skipped, as it was. A DSP object is
      // never computed from a T_GUI delivery (inlet::SetBuffer), and the walk
      // keeps that.
      {
        renderOrderScope order;
        for (const GraphState::renderStep& step : g->renderOrder) {
          // In a muted subpatcher (issue #1137): no computing, and silence
          // on its signal outlets so what it feeds still runs.
          if (g->Muted(step.muteBegin, step.muteEnd)) {
            step.object->SendSilence(thread);
          } else if (step.startPoint) {
            step.object->Calculate(thread);
          } else if (thread != YSE::T_GUI || !step.object->IsDSPObject()) {
            step.object->CalculateIfReady(thread);
          }
        }
      }
      // This block's length at the live sample rate (issue #1172). Single
      // writer, so a load and a store do.
      const double blockMs = static_cast<double>(YSE::STANDARD_BUFFERSIZE) * 1000.0 /
                             static_cast<double>(YSE::SAMPLERATE);
      dspTimeMs_.store(dspTimeMs_.load(std::memory_order_relaxed) + blockMs,
                       std::memory_order_release);
    } // dspOn

    // Then the control messages the signal objects armed while rendering
    // (issue #1037), now that no signal object is waiting on an input. T_GUI,
    // like the drains above: a signal object downstream stores the value for
    // the next block instead of computing this one again.
    for (unsigned int i = 0; i < g->emitters.size(); i++) {
      g->emitters[i]->FlushArmedOutlets(YSE::T_GUI);
    }
  }

  // clear output
  for (unsigned int i = 0; i < output.size(); i++) {
    output[i] = 0;
  }

  // Sum every ~dac into the output, channel by channel, as Max and Pd do with
  // several dac~ objects (issue #932). This used to assign (`=`) and then
  // divide by the ~dac count, so only the last ~dac was heard, attenuated, and
  // an unconnected channel on a later ~dac left an earlier one's audio in
  // place. Accumulating into the cleared, pre-sized output buffers neither
  // allocates nor depends on ~dac creation order. There is no normalisation:
  // levels add, and keeping them in range is the patch's job.
  //
  // Each inlet goes to the channel its route names (issue #1043): inlet n on
  // channel n unless arguments or `set` said otherwise. Two inlets on one
  // channel add too; a route the patcher has no channel for is silent. The
  // route is one relaxed atomic load.
  if (g != nullptr && dspOn) {
    const unsigned int outs = static_cast<unsigned int>(output.size());
    for (unsigned int d = 0; d < g->dacs.size(); d++) {
      // A ~dac in a muted subpatcher adds nothing (issue #1137), even one
      // fed straight from outside it.
      if (g->Muted(g->dacMutes[d].begin, g->dacMutes[d].end)) continue;
      pDac* dac = static_cast<pDac*>(g->dacs[d]);
      const unsigned int inlets = dac->NumRoutes();
      for (unsigned int i = 0; i < inlets; i++) {
        YSE::DSP::buffer* ptr = dac->GetBuffer(i);
        if (ptr == nullptr) continue;
        const int channel = dac->Route(i);
        if (channel >= 0 && static_cast<unsigned int>(channel) < outs) {
          output[static_cast<unsigned int>(channel)] += *ptr;
        }
      }
    }
  }

  if (timed) {
    const double elapsedNs =
        static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now() - blockStart)
                                .count());
    const double blockNs = static_cast<double>(YSE::STANDARD_BUFFERSIZE) * 1.0e9 /
                           static_cast<double>(YSE::SAMPLERATE);
    renderLoad_.store(static_cast<float>(elapsedNs / blockNs), std::memory_order_relaxed);
  }

  // Unpin: nothing on this thread may read this block's snapshot once the
  // frame closes; later sends from here are control-side and pin the published
  // one instead (issue #963).
  currentBlockGraph_.store(nullptr, std::memory_order_release);
}

void patcherImplementation::DeliverQueued(const GraphState* g) {
  ApplyPendingParams(g);
  // They came before all that follows.
  if (g != nullptr && resumes_.load(std::memory_order_relaxed)) ResumeWaiting(*g);
  // Parameters set since the last block (issue #1495) go out before the queued
  // values too, for the same reason.
  if (g != nullptr) {
    for (parameterObject* object : g->parameters)
      object->SendIfNew(YSE::T_GUI);
  }
  DeliverPendingValues(g);
}

void patcherImplementation::ResumeWaiting(const GraphState& g) {
  // First: one that finds its store busy again sets it again. Acquire: that message is there.
  if (!resumes_.exchange(false, std::memory_order_acq_rel)) return;
  for (pObject* object : g.storeObjects)
    object->ResumeMessages(YSE::T_GUI);
  // It can be in an object that only a newer snapshot has.
  if (active_.load(std::memory_order_relaxed) != &g) ResumeSoon();
}

void patcherImplementation::DeliverNote(const GraphState& g) {
  // Everything a gate needs has to be there when it arrives, and the objects
  // come in no order of their own, hence the passes.
  voiceNote& note = *note_;
  note.gateConnected = g.gateConnected;
  if (note.start) {
    for (parameterObject* object : g.parameters)
      object->NoteStarts();
  }
  for (mVoiceCtl* controller : g.noteControllers)
    controller->SendValue(note, YSE::T_GUI);
  for (mVoice* voice : g.notes)
    voice->SendValues(note, YSE::T_GUI);
  if (note.start && note.reopen) {
    for (mVoice* voice : g.notes)
      voice->SendGate(false, true, YSE::T_GUI);
  }
  for (mVoice* voice : g.notes)
    voice->SendGate(note.gate, note.start, YSE::T_GUI);
  note.start = false;
  note.reopen = false;
}

bool patcherImplementation::RenderNote() {
  if (!EnterRun()) return false;
  Calculate(YSE::T_DSP);
  return true;
}

void patcherImplementation::ResetDSP() {
  for (const auto& any : objects) {
    any.second->ResetDSP();
  }
  for (const polyInstance& inst : polyInstances_) {
    for (const std::vector<pObject*>& voice : inst.copies) {
      for (pObject* object : voice)
        object->ResetDSP();
    }
  }
}

void patcherImplementation::ProcessAsInsert(MULTICHANNELBUFFER& io) {
  // Audio thread. Run the patcher as an in-place insert effect over `io`
  // (issue #167): feed the host's incoming audio to the graph's ~adc objects,
  // render, then copy the summed ~dac output back over `io`.
  //
  // Channel-count contract between the host buffer and the graph I/O:
  //   - Input:  ADC outlet `n` is fed io[ch], ch being the channel its route
  //             names (n unless arguments or `set` said otherwise, issue
  //             #1043), when ch < io.size(); else it is left silent (null) —
  //             the graph simply gets no input on that outlet.
  //   - Output: only the channels the graph produces are written back
  //             (min(io.size(), output.size())). Host channels beyond the
  //             graph's output count pass through unchanged (dry).
  //
  // The render claim before the ~adc objects are touched (issue #1414): a
  // block that meets a control thread's SetParams leaves `io` dry and starts
  // its run next block. Calculate below finds the run already held. Processed
  // either way, so the engine's walk after this block keeps the run (issue
  // #1415).
  insertProcessed_.store(true, std::memory_order_relaxed);
  if (!EnterRun()) return;
  const renderScope rendering(*this);
  const GraphState* g = active_.load(std::memory_order_seq_cst);
  if (g != nullptr) {
    const unsigned int hostChannels = static_cast<unsigned int>(io.size());
    for (pObject* obj : g->adcs) {
      pAdc* adc = static_cast<pAdc*>(obj);
      const unsigned int n = adc->NumChannels();
      for (unsigned int out = 0; out < n; out++) {
        // The ADC pointers survive Calculate()'s ResetDSP pass (the ADC has no
        // signal inlets to clear), so setting them here — just before the
        // render — is exactly the ordering the graph traversal expects.
        const int ch = adc->Route(out);
        adc->SetChannelBuffer(out, ch >= 0 && static_cast<unsigned int>(ch) < hostChannels
                                       ? &io[static_cast<unsigned int>(ch)]
                                       : nullptr);
      }
    }
  }

  // Existing render path: invalidates DSP state, fans out from the start points
  // (the ~adc objects among them), and sums the ~dac buffers into `output`.
  Calculate(YSE::T_DSP);

  const unsigned int n =
      std::min(static_cast<unsigned int>(io.size()), static_cast<unsigned int>(output.size()));
  for (unsigned int ch = 0; ch < n; ch++) {
    io[ch] = output[ch];
  }
}

bool patcherImplementation::IsSubpatcher(pObject* obj) {
  return obj != nullptr && strcmp(obj->Type(), YSE::OBJ::PATCHER) == 0;
}

bool patcherImplementation::IsSpectralHost(const pObject* obj) {
  return obj != nullptr && strcmp(obj->Type(), YSE::OBJ::D_PFFT) == 0;
}

bool patcherImplementation::IsPolyHost(const pObject* obj) {
  return obj != nullptr && strcmp(obj->Type(), YSE::OBJ::D_POLY) == 0;
}

bool patcherImplementation::IsVoiceRoot(const pObject* obj) {
  return obj != nullptr && strcmp(obj->Type(), polyVoice::TYPE) == 0;
}

bool patcherImplementation::IsContainer(pObject* obj) {
  return IsSubpatcher(obj) || IsSpectralHost(obj) || IsPolyHost(obj);
}

pObject* patcherImplementation::PolyTemplateOf(const pObject* obj) {
  // A voice copy's containment ends at its voice root, which has no
  // container; only the objects the user placed reach a ~poly (issue #1040).
  for (pObject* c = obj->Container(); c != nullptr; c = c->Container()) {
    if (IsPolyHost(c)) return c;
  }
  return nullptr;
}

pObject* patcherImplementation::DomainOf(const pObject* obj) {
  for (pObject* c = obj->Container(); c != nullptr; c = c->Container()) {
    if (IsSpectralHost(c) || IsPolyHost(c) || IsVoiceRoot(c)) return c;
  }
  return nullptr;
}

bool patcherImplementation::PolyNestingRefused(pObject* obj, pObject* container) const {
  // Caller holds mtx. Refused when the move would put a ~poly (obj, or one
  // inside it) inside a ~poly or a ~pfft (issue #1040).
  bool enclosed = false;
  for (pObject* c = container; c != nullptr; c = c->Container()) {
    if (IsPolyHost(c) || IsSpectralHost(c)) {
      enclosed = true;
      break;
    }
  }
  if (!enclosed) return false;
  if (IsPolyHost(obj)) return true;
  for (const auto& any : objects) {
    if (!IsPolyHost(any.second)) continue;
    for (pObject* c = any.second->Container(); c != nullptr; c = c->Container()) {
      if (c == obj) return true;
    }
  }
  return false;
}

pObject* patcherImplementation::SpectralDomainOf(const pObject* obj) {
  // The nearest ~pfft around the object (issue #1041). A `patcher` between
  // the two is only grouping: its contents still run in the ~pfft's frames.
  for (pObject* c = obj->Container(); c != nullptr; c = c->Container()) {
    if (IsSpectralHost(c)) return c;
  }
  return nullptr;
}

bool patcherImplementation::ContainmentWouldCycle(pObject* obj, pObject* container) {
  // Walk up from the proposed container: reaching `obj` means the move would
  // close a loop. Terminates because the containment graph is acyclic before
  // every call — which is exactly the invariant this maintains.
  for (pObject* walk = container; walk != nullptr; walk = walk->Container()) {
    if (walk == obj) return true;
  }
  return false;
}

int patcherImplementation::BoundaryIndexOf(pObject* obj, BoundarySide side) {
  // The one place the four boundary object types are mapped onto the side they
  // belong to and the `Index()` they claim (issues #545, #764). Both rates sit
  // on one side because a subpatcher has one set of pins per side — see
  // BoundarySide in the header.
  const char* type = obj->Type();
  if (side == BoundarySide::INLETS) {
    if (strcmp(type, YSE::OBJ::G_INLET) == 0) return static_cast<gInlet*>(obj)->Index();
    if (strcmp(type, YSE::OBJ::D_INLET) == 0) return static_cast<dInlet*>(obj)->Index();
    return -1;
  }
  if (strcmp(type, YSE::OBJ::G_OUTLET) == 0) return static_cast<gOutlet*>(obj)->Index();
  if (strcmp(type, YSE::OBJ::D_OUTLET) == 0) return static_cast<dOutlet*>(obj)->Index();
  return -1;
}

pObject* patcherImplementation::BoundaryChild(pObject* container, BoundarySide side,
                                              int index) const {
  // Caller holds mtx. Direct contents only — a `.inlet` inside a nested
  // subpatcher belongs to *that* subpatcher's boundary, not to this one's, and
  // Container() being one level deep is exactly what says so.
  //
  // A negative index can never match: BoundaryIndexOf answers -1 for an object
  // that is not on this side, and an `index` argument of -1 must not be allowed
  // to collide with that answer.
  if (index < 0) return nullptr;
  for (const auto& any : objects) {
    pObject* obj = any.second;
    if (obj->Container() != container) continue;
    if (BoundaryIndexOf(obj, side) == index) return obj;
  }
  return nullptr;
}

int patcherImplementation::BoundaryPinCount(pObject* container, BoundarySide side) const {
  // Caller holds mtx. One past the highest claimed index rather than a count of
  // boundary objects: the number a parent can pass to Connect is an index, so
  // the shape it can address is what a caller is asking about. A subpatcher
  // whose only `.inlet` is index 2 has three inlets, two of which reach
  // nothing, and Connect will say the same.
  //
  // Both rates count towards one total, for the same reason they share the
  // index space: a subpatcher with a `.inlet 0` and a `~inlet 1` presents two
  // inlets, not one of each.
  int highest = -1;
  for (const auto& any : objects) {
    pObject* obj = any.second;
    if (obj->Container() != container) continue;
    const int claimed = BoundaryIndexOf(obj, side);
    if (claimed > highest) highest = claimed;
  }
  return highest + 1;
}

bool patcherImplementation::ResolveInletPin(pObject*& obj, int& pin) const {
  if (!IsSubpatcher(obj)) return true;
  pObject* boundary = BoundaryChild(obj, BoundarySide::INLETS, pin);
  if (boundary == nullptr) return false;
  obj = boundary;
  pin = 0;
  return true;
}

bool patcherImplementation::ResolveOutletPin(pObject*& obj, int& pin) const {
  if (!IsSubpatcher(obj)) return true;
  pObject* boundary = BoundaryChild(obj, BoundarySide::OUTLETS, pin);
  if (boundary == nullptr) return false;
  obj = boundary;
  pin = 0;
  return true;
}

void patcherImplementation::CollectSubtree(YSE::pHandle* root,
                                           std::vector<YSE::pHandle*>& out) const {
  // Caller holds mtx. Breadth-first over the containment annotation, so `out`
  // is the whole subtree with the root first. Terminates because
  // SetObjectContainer refuses to make the containment graph cyclic; the
  // `frontier` index walk (rather than recursion) keeps a deeply nested patch
  // off the stack.
  out.push_back(root);
  for (std::size_t frontier = 0; frontier < out.size(); frontier++) {
    pObject* parentObj = out[frontier]->object;
    if (!IsContainer(parentObj)) continue;
    for (const auto& any : objects) {
      if (any.second->Container() == parentObj) out.push_back(any.first);
    }
  }
}

void patcherImplementation::SetObjectContainer(YSE::pHandle* obj, YSE::pHandle* container) {
  if (obj == nullptr) return;
  std::scoped_lock lk(mtx);

  if (objects.find(obj) == objects.end()) {
    INTERNAL::LogImpl().emit(E_ERROR, "Patcher: SetContainer on an object this patcher does not "
                                      "own");
    return;
  }
  if (container == nullptr) {
    obj->ObjectUnderLock()->SetContainer(nullptr);
    // The snapshot holds each object's enclosing mute words (issue #1137).
    RebuildAndPublish();
    return;
  }
  if (objects.find(container) == objects.end()) {
    INTERNAL::LogImpl().emit(E_ERROR, "Patcher: SetContainer target is not in this patcher");
    return;
  }
  // A `patcher` groups; a `~pfft` runs its contents once per spectral frame
  // (issue #1041). Nothing else holds objects.
  if (!IsContainer(container->ObjectUnderLock())) {
    INTERNAL::LogImpl().emit(
        E_ERROR, "Patcher: SetContainer target is not a 'patcher', '~pfft' or '~poly' object");
    return;
  }
  // A ~poly copies its voices whole; a ~poly inside one (or inside a ~pfft)
  // would need copies of copies (issue #1040).
  if (PolyNestingRefused(obj->ObjectUnderLock(), container->ObjectUnderLock())) {
    INTERNAL::LogImpl().emit(E_ERROR,
                             "Patcher: SetContainer refused: a ~poly cannot be put inside a ~poly "
                             "or a ~pfft");
    return;
  }
  // A subpatcher may not end up inside itself or inside one of its own
  // descendants. Without this check the containment graph could hold a cycle,
  // and DeleteObject's subtree walk over it would never terminate.
  if (ContainmentWouldCycle(obj->ObjectUnderLock(), container->ObjectUnderLock())) {
    INTERNAL::LogImpl().emit(E_ERROR, "Patcher: SetContainer would put a subpatcher inside itself");
    return;
  }
  obj->ObjectUnderLock()->SetContainer(container->ObjectUnderLock());
  // Containment used to be control-side only. The render now reads which
  // subpatchers enclose each object from the snapshot, for muting (issue
  // #1137), so a move publishes like any other structural edit.
  RebuildAndPublish();
}

YSE::pHandle* patcherImplementation::GetObjectContainer(YSE::pHandle* obj) {
  if (obj == nullptr) return nullptr;
  std::scoped_lock lk(mtx);
  pObject* owner = obj->ObjectUnderLock()->Container();
  if (owner == nullptr) return nullptr;
  for (const auto& any : objects) {
    if (any.second == owner) return any.first;
  }
  return nullptr;
}

int patcherImplementation::SubpatcherInlets(YSE::pHandle* container) {
  if (container == nullptr) return 0;
  std::scoped_lock lk(mtx);
  if (!IsSubpatcher(container->ObjectUnderLock())) return 0;
  return BoundaryPinCount(container->ObjectUnderLock(), BoundarySide::INLETS);
}

int patcherImplementation::SubpatcherOutlets(YSE::pHandle* container) {
  if (container == nullptr) return 0;
  std::scoped_lock lk(mtx);
  if (!IsSubpatcher(container->ObjectUnderLock())) return 0;
  return BoundaryPinCount(container->ObjectUnderLock(), BoundarySide::OUTLETS);
}

YSE::PATCHER::inlet* patcherImplementation::ResolveInlet(pObject* obj, int pin) {
  if (obj == nullptr) return nullptr;
  if (!IsSubpatcher(obj)) return obj->GetInlet(pin);
  // Only the lookup takes the lock — see the header for why the delivery must
  // not.
  std::scoped_lock lk(mtx);
  pObject* boundary = BoundaryChild(obj, BoundarySide::INLETS, pin);
  return boundary == nullptr ? nullptr : boundary->GetInlet(0);
}

YSE::OUT_TYPE patcherImplementation::ResolveOutputType(pObject* obj, int pin) {
  if (obj == nullptr) return YSE::OUT_TYPE::INVALID;
  if (!IsSubpatcher(obj)) return obj->GetOutputType(static_cast<unsigned int>(pin));
  std::scoped_lock lk(mtx);
  pObject* boundary = BoundaryChild(obj, BoundarySide::OUTLETS, pin);
  return boundary == nullptr ? YSE::OUT_TYPE::INVALID : boundary->GetOutputType(0);
}

// Under mtx, like every write to the wiring they read (issue #966). The
// handle's object is read under it too: a structural SetParams swaps it for a
// replacement (ReplaceObjectUnlocked) and hands the old one to the reclaimer.
unsigned int patcherImplementation::OutletConnections(YSE::pHandle* handle, unsigned int outlet) {
  std::scoped_lock lk(mtx);
  return handle->ObjectUnderLock()->GetConnections(outlet);
}

unsigned int patcherImplementation::OutletTarget(YSE::pHandle* handle, unsigned int outlet,
                                                 unsigned int connection) {
  std::scoped_lock lk(mtx);
  return handle->ObjectUnderLock()->GetConnectionTarget(outlet, connection);
}

unsigned int patcherImplementation::OutletTargetInlet(YSE::pHandle* handle, unsigned int outlet,
                                                      unsigned int connection) {
  std::scoped_lock lk(mtx);
  return handle->ObjectUnderLock()->GetConnectionTargetInlet(outlet, connection);
}

// Under mtx, like every write to what they read (issue #968): a host
// SetGuiProperty, a scalar SetParams rewriting the parameter string, and the
// GUI-property copy a structural SetParams makes onto the replacement.
std::string patcherImplementation::ObjectGuiProperty(YSE::pHandle* handle, const std::string& key) {
  std::scoped_lock lk(mtx);
  return handle->ObjectUnderLock()->GetGuiProperty(key);
}

void patcherImplementation::SetObjectGuiProperty(YSE::pHandle* handle, const std::string& key,
                                                 const std::string& value) {
  std::scoped_lock lk(mtx);
  handle->ObjectUnderLock()->SetGuiProperty(key, value);
}

std::string patcherImplementation::ObjectParams(YSE::pHandle* handle) {
  std::scoped_lock lk(mtx);
  return handle->ObjectUnderLock()->GetParams();
}

bool patcherImplementation::ObjectState(YSE::pHandle* handle, std::string& state) {
  state.clear();
  // DumpJSON's #940 loop for one object: a DumpState that could not take its
  // store within saveGuard's budget is tried again with mtx released in
  // between, because the holder may be a control-side thread waiting on mtx (a
  // `.preset` recall looking an object up). Only this thread waits.
  constexpr int kStatePasses = 50;
  for (int pass = 0; pass < kStatePasses; pass++) {
    if (pass > 0) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    nlohmann::json j;
    bool complete = false;
    {
      std::scoped_lock lk(mtx);
      pObject* object = handle->ObjectUnderLock();
      if (object == nullptr) return true;
      // A rank means something only against a whole-patch load; for one
      // object the host is handed storage IDs (issue #1350). Restored on every
      // way out, so a DumpState that throws leaves later dumps ranking.
      const stateByID ids(stateIdsByRank_);
      complete = object->DumpState(j);
    }
    if (complete) {
      // The record's own spelling: DumpJSON escapes non-ASCII too.
      if (!j.is_null()) state = j.dump(-1, ' ', true);
      return true;
    }
  }
  return false;
}

bool patcherImplementation::SetObjectState(YSE::pHandle* handle, const std::string& state) {
  // Parsed before the lock, so malformed JSON throws with nothing touched.
  const nlohmann::json j = state.empty() ? nlohmann::json() : nlohmann::json::parse(state);
  // What ObjectState hands back for an object with nothing saved: nothing to
  // restore, so nothing is rebuilt.
  if (j.is_null()) return true;

  std::scoped_lock lk(mtx);
  pObject* object = handle->ObjectUnderLock();
  if (object == nullptr) return false;
  // Never RestoreState into the live object — it may be rendering, and most
  // RestoreStates write what the audio thread reads without a guard. A
  // rebuild with the current parameters puts the state into an object no
  // other thread can see yet and swaps it in like a structural SetParams.
  return ReplaceObjectUnlocked(handle, object->GetParams(), &j);
}

YSE::CONNECT_RESULT patcherImplementation::ConnectUnlocked(YSE::pHandle* from, int outlet,
                                                           YSE::pHandle* to, int inlet) {
  // Resolve subpatcher façades to the boundary objects that carry the pins
  // before any wiring happens (issue #545), so what gets recorded is an
  // ordinary edge between ordinary objects. A non-subpatcher passes through
  // untouched, which is why this is also correct on the ParseJSON path: a dump
  // records edges against the resolved boundary objects, so a reload resolves
  // nothing and rebuilds exactly the edge that was saved.
  pObject* source = from->ObjectUnderLock();
  pObject* target = to->ObjectUnderLock();
  int sourcePin = outlet;
  int targetPin = inlet;
  if (!ResolveOutletPin(source, sourcePin) || !ResolveInletPin(target, targetPin)) {
    INTERNAL::LogImpl().emit(E_ERROR,
                             "Patcher: subpatcher has no boundary object for that pin number");
    return CR_INVALID_PIN;
  }

  PATCHER::outlet* out = source->GetOutlet(sourcePin);
  PATCHER::inlet* in = target->GetInlet(targetPin);
  if (out != nullptr && in != nullptr) {
    // No cord crosses a ~poly's boundary (issue #1040): what is inside is the
    // definition its voices are copied from and does not run itself, so a
    // cord to it would carry nothing. The ~poly's own pins and .in / .out /
    // ~in / ~out inside are what cross over.
    if (PolyTemplateOf(source) != PolyTemplateOf(target)) {
      INTERNAL::LogImpl().emit(E_ERROR, "Patcher: connection refused: a cord cannot cross a ~poly "
                                        "boundary; connect to the ~poly's inlets and outlets, and "
                                        "use .in / .out / ~in / ~out inside it");
      return CR_POLY_BOUNDARY;
    }
    // A signal cord into or out of a ~pfft subpatch is refused (issue
    // #1041): the subpatch runs on frames of bins, the patch around it on
    // blocks of samples, and its inlets and outlets are what cross over
    // (~fftin, ~fftout).
    if (out->Type() == OUT_TYPE::BUFFER && !out->IsLink() && in->AcceptsDSP() &&
        SpectralDomainOf(source) != SpectralDomainOf(target)) {
      INTERNAL::LogImpl().emit(E_ERROR, "Patcher: connection refused: a signal cord cannot cross "
                                        "a ~pfft boundary; connect to the ~pfft's inlets and "
                                        "outlets, and use ~fftin / ~fftout inside it");
      return CR_PFFT_BOUNDARY;
    }
    // A signal loop is refused here, where the user makes it (issue #1038).
    // Each object in it would wait for the others to deliver a block first,
    // so none would ever run, and neither would anything downstream. A loop
    // is legal only through a link (~tapin -> ~tapout), which reads the past
    // and holds nothing back. Checking every new cord keeps the signal graph
    // loop-free, so the traversal needs no check of its own; a saved patch
    // with a loop loses the cord that closed it, with this message, on load.
    std::vector<pObject*> loop;
    if (out->Type() == OUT_TYPE::BUFFER && !out->IsLink() && in->AcceptsDSP() &&
        SignalPathUnlocked(target, source, loop)) {
      std::string names;
      for (pObject* o : loop) {
        names += std::string(o->Type()) + " #" + std::to_string(o->GetID()) + " -> ";
      }
      names += std::string(target->Type()) + " #" + std::to_string(target->GetID());
      INTERNAL::LogImpl().emit(E_ERROR, "Patcher: connection refused: it would close a signal "
                                        "loop (" +
                                            names +
                                            "). A signal loop needs a delay line: "
                                            "~tapin -> ~tapout.");
      return CR_SIGNAL_LOOP;
    }
    // Ask the inlet first: it refuses a duplicate edge and a second link.
    // Only record the edge on the outlet when the inlet accepted it —
    // a one-sided outlet->inlet edge survives Disconnect/UnwireFromPeers (both
    // clean up from the inlet's records) and gets compiled into every later
    // GraphState, so once the target object is deleted and reclaimed the audio
    // thread reads a freed inlet through the *live* snapshot (issue #237).
    if (target->ConnectInlet(out, targetPin)) {
      source->ConnectOutlet(in, sourcePin);
      return CR_OK;
    }
    if (out->IsLink() && !in->AcceptsLink()) {
      INTERNAL::LogImpl().emit(E_ERROR, "Patcher: connection refused: a delay-line link only "
                                        "connects to an inlet that reads the line (the left "
                                        "inlet of ~tapout)");
      return CR_LINK_TARGET;
    }
    // A link inlet reads one line: a second link is refused, and the same
    // link again is a duplicate like any other cord.
    if (out->IsLink() && in->LinkSource() != out) {
      INTERNAL::LogImpl().emit(E_ERROR, "Patcher: connection refused: the inlet already has a "
                                        "delay-line link");
      return CR_LINK_OCCUPIED;
    }
    INTERNAL::LogImpl().emit(E_ERROR, "Patcher: connection refused: the cord already exists");
    return CR_DUPLICATE;
  }
  INTERNAL::LogImpl().emit(E_ERROR, "Patcher: Invalid Connection");
  return CR_INVALID_PIN;
}

bool patcherImplementation::SignalPathUnlocked(pObject* from, pObject* to,
                                               std::vector<pObject*>& path) {
  // Breadth-first over the live signal cords, keeping each object's
  // predecessor so the loop can be named in the log. Control thread, under
  // mtx: it may allocate. The predecessor map is only looked up, never
  // iterated, so address order cannot leak into the result.
  std::unordered_map<pObject*, pObject*> previous;
  std::vector<pObject*> frontier{from};
  previous[from] = nullptr;
  for (std::size_t next = 0; next < frontier.size(); next++) {
    pObject* object = frontier[next];
    if (object == to) {
      for (pObject* o = to; o != nullptr; o = previous[o])
        path.push_back(o);
      std::reverse(path.begin(), path.end());
      return true;
    }
    for (int i = 0; i < object->NumOutputs(); i++) {
      PATCHER::outlet* out = object->GetOutlet(i);
      if (out == nullptr || out->Type() != OUT_TYPE::BUFFER || out->IsLink()) continue;
      for (PATCHER::inlet* in : out->Targets()) {
        if (!in->AcceptsDSP()) continue;
        pObject* successor = in->Owner();
        if (previous.find(successor) != previous.end()) continue;
        previous[successor] = object;
        frontier.push_back(successor);
      }
    }
  }
  return false;
}

YSE::CONNECT_RESULT patcherImplementation::AcceptsHandlesUnlocked(YSE::pHandle* from,
                                                                  YSE::pHandle* to,
                                                                  const char* what) const {
  // A null handle is what CreateObject returns for an unknown type, and would
  // be dereferenced below. A handle whose object another patcher owns would
  // record an edge into an object whose lifetime and render schedule this
  // patcher does not control: its GraphState would then dispatch into the
  // other patcher's object, which that patcher may free on its own epoch
  // (issue #934). Every object a patcher creates has that patcher as its
  // parent (CreateObjectUnlocked, SetObjectParams), so the parent is the
  // ownership test. A parentless object is no patcher's: nothing a host can
  // reach through the public API makes one, and the unit-test rigs use it to
  // hang a test-owned sink off an outlet.
  const auto foreign = [this](const YSE::pHandle* h) {
    const pObject* owner = h->ObjectUnderLock()->Parent();
    return owner != nullptr && owner != this;
  };
  if (from == nullptr || to == nullptr) {
    INTERNAL::LogImpl().emit(E_ERROR, std::string("Patcher: ") + what + " refused: null handle");
    return CR_INVALID_HANDLE;
  }
  if (foreign(from) || foreign(to)) {
    INTERNAL::LogImpl().emit(E_ERROR, std::string("Patcher: ") + what +
                                          " refused: the object belongs to another patcher");
    return CR_FOREIGN_HANDLE;
  }
  return CR_OK;
}

YSE::CONNECT_RESULT patcherImplementation::Connect(YSE::pHandle* from, int outlet, YSE::pHandle* to,
                                                   int inlet) {
  std::scoped_lock lk(mtx);
  const CONNECT_RESULT accepted = AcceptsHandlesUnlocked(from, to, "Connect");
  if (accepted != CR_OK) return accepted;
  const CONNECT_RESULT result = ConnectUnlocked(from, outlet, to, inlet);
  RebuildAndPublish();
  return result;
}

void patcherImplementation::Disconnect(YSE::pHandle* from, int outlet, YSE::pHandle* to,
                                       int inlet) {
  std::scoped_lock lk(mtx);
  if (AcceptsHandlesUnlocked(from, to, "Disconnect") != CR_OK) return;
  // Mirror ConnectUnlocked's guard: GetOutlet/GetInlet return null for an
  // out-of-range pin. Passing a null outlet into inlet::Disconnect segfaults
  // (before #1036 a disconnected inlet had dspConnection == nullptr, so
  // `dspConnection == out` was true and it derefed the null outlet), and an out-of-range inlet
  // indexes inputs[] out of bounds (issue #235).
  // Same façade resolution Connect does (issue #545), and it has to be here
  // too: the edge that exists is the resolved one, so a Disconnect written
  // against the subpatcher's pin numbers has to be translated the same way to
  // find it.
  pObject* source = from->ObjectUnderLock();
  pObject* target = to->ObjectUnderLock();
  int sourcePin = outlet;
  int targetPin = inlet;
  if (!ResolveOutletPin(source, sourcePin) || !ResolveInletPin(target, targetPin)) {
    INTERNAL::LogImpl().emit(E_ERROR,
                             "Patcher: subpatcher has no boundary object for that pin number");
    return;
  }

  PATCHER::outlet* out = source->GetOutlet(sourcePin);
  PATCHER::inlet* in = target->GetInlet(targetPin);
  if (out != nullptr && in != nullptr) {
    target->DisconnectInlet(out, targetPin);
  } else {
    INTERNAL::LogImpl().emit(E_ERROR, "Patcher: Invalid Disconnection");
  }
  RebuildAndPublish();
}

pObject* patcherImplementation::NewObjectUnlocked(const std::string& type) {
  // The audio I/O objects are built with the patcher's real channel count
  // rather than the registry's default-channel Create() (issues #167, #1043):
  // without arguments they have one pin per channel. The registry entries
  // exist so the types are valid and documented.
  const int channels = static_cast<int>(output.size());
  pObject* object = nullptr;
  if (type == OBJ::D_DAC) {
    object = new pDac(channels);
  } else if (type == OBJ::D_ADC) {
    object = new pAdc(channels);
  } else if (type == OBJ::D_EZDAC) {
    object = new pEzdac(channels);
  } else if (type == OBJ::D_EZADC) {
    object = new pEzadc(channels);
  } else {
    object = Register().Get(type);
  }
  if (object == nullptr) return nullptr;
  // Before its parameters, which may name a buffer (issue #1459) that a copy
  // for a synth voice does not fill (issue #1479).
  object->SetSharedNames(voices_->Names());
  if (IsVoiceCopy()) object->EnterVoiceCopy();
  return object;
}

YSE::pHandle* patcherImplementation::CreateObjectUnlocked(const std::string& type,
                                                          const std::string& args, int storageID) {
  pObject* object = nullptr;
  INTERNAL::LogImpl().emit(E_DEBUG, "Patcher: Trying to create " + type);

  {
    // SetParams is the step that can throw (std::stoi/std::stof on a malformed
    // token), so the new object stays owned until it has succeeded: a throw
    // frees it (issue #919). Nothing shared has been touched yet — no storage
    // ID, no parent, no handle, no graph ids — so the delete is a complete
    // undo and a failed create leaves the patcher exactly as it was.
    std::unique_ptr<pObject> staged(NewObjectUnlocked(type));
    if (staged != nullptr) staged->SetParams(args);
    object = staged.release();
  }

  if (object == nullptr) {
    INTERNAL::LogImpl().emit(E_ERROR, "Patcher" + type + " is not a valid patcher object.");
    return nullptr;
  }

  // The storage ID (issue #730) has to be on the object *before* SetParent,
  // not merely before the object is published: `.textfile` (#687) and `.seq`
  // (#692) issue a file request from their SetParent override, and DumpJSON of
  // a patch saved mid-load must not find an unnumbered object. Caller holds
  // mtx, which is what makes reading the live object set here safe.
  //
  // Note that the schedulers no longer care when this happens — they stamp a
  // request with the object's instance tag, which the constructor has already
  // assigned (issue #733). Before that split, arming from SetParent with a
  // not-yet-assigned storage ID made every such request undeliverable, which is
  // why the assignment moved here in the first place.
  object->SetStorageID(storageID >= 0 ? storageID : ClaimStorageID());
  // Every object gets its patcher parent, the DAC and ADC included, so their
  // inlets resolve DSP-readiness from the pinned snapshot on the audio thread
  // rather than from the live wiring (issue #226). Hoisted out of the three
  // branches above, which each used to do this for themselves.
  object->SetParent(this);

  YSE::pHandle* handle = new YSE::pHandle(object);
  objects.insert(std::pair<YSE::pHandle*, pObject*>(handle, object));
  AssignGraphIds(object);
  INTERNAL::LogImpl().emit(E_DEBUG, "Patcher: " + type + " created");
  return handle;
}

YSE::pHandle* patcherImplementation::CreateObject(const std::string& type,
                                                  const std::string& args) {
  std::scoped_lock lk(mtx);
  YSE::pHandle* handle = CreateObjectUnlocked(type, args);
  if (handle != nullptr) RebuildAndPublish();
  return handle;
}

void patcherImplementation::DeleteObject(YSE::pHandle* handle) {
  // Teardown first, before the lock and before anything is unwired (issue
  // #758). This is Clear()'s pass one for a single object, and it is here for
  // the same reason: a `.midiflush` or `.makenote` deleted on its own still
  // owes the device the releases it is holding, and the cord to `.midiout` is
  // still there to send them down — one line later it would not be. Outside
  // mtx for TeardownObjects' reason as well, which see.
  //
  // This is also where the `.metro` special case used to live, as a type check
  // that poked a 0 into inlet 0. It is now gMetro::Teardown, which does the same
  // stop; a second object needing "you are about to go away" is what turned the
  // check into a virtual, and the check itself was the argument for it — it
  // compared `const char*` **pointers** against a `static constexpr char const*`
  // declared in a header, where every other type test in the engine uses
  // strcmp, so it never fired at all. A virtual cannot be wrong that way.
  // Deleting a subpatcher deletes what is inside it, transitively (issue #545).
  // A `patcher` object *is* the containment of its contents — the objects have
  // no other owner and no way of being addressed once it is gone — so removing
  // it and leaving them behind would turn encapsulated objects into
  // unreachable ones still being rendered. The subtree is collected under mtx
  // and everything below this operates on the whole of it; for the ordinary
  // case of a non-container object it is a one-element list and the code below
  // is exactly what it was.
  std::vector<YSE::pHandle*> doomedHandles;
  std::vector<pObject*> stopping;
  // Taken before the lookup: the teardown pass walks `stopping` outside mtx,
  // and what it sends may delete an object further down the list.
  const objectPin pin(*this);
  {
    std::scoped_lock lk(mtx);
    if (objects.find(handle) == objects.end()) return;
    CollectSubtree(handle, doomedHandles);
    // The objects are read here, under the lock a structural SetParams swaps
    // them under, not from the handles in the pass below (issue #968) — the
    // snapshot TeardownObjects takes, with the same trade-off.
    stopping.reserve(doomedHandles.size());
    for (YSE::pHandle* h : doomedHandles)
      stopping.push_back(h->ObjectUnderLock());
    // A ~poly deleted with the subtree takes its voices with it (issue
    // #1040): they get the same last chance.
    for (YSE::pHandle* h : doomedHandles) {
      for (const polyInstance& inst : polyInstances_) {
        if (inst.host != h->ObjectUnderLock()) continue;
        for (const std::vector<pObject*>& voice : inst.copies)
          stopping.insert(stopping.end(), voice.begin(), voice.end());
      }
    }
  }

  // Teardown pass, before the lock and before anything is unwired (issue #758),
  // over the whole subtree rather than the one handle — same pass, same
  // undefined order within it, and for the same reason: every cord in the patch
  // is still there for all of it, so an object releasing what it left sounding
  // reaches the device whichever order the pass happens to visit in.
  for (pObject* obj : stopping) {
    obj->Teardown(YSE::T_GUI);
  }

  std::scoped_lock lk(mtx);

  std::vector<pObject*> doomed;
  std::vector<YSE::pHandle*> erased;
  doomed.reserve(doomedHandles.size());
  erased.reserve(doomedHandles.size());
  for (YSE::pHandle* h : doomedHandles) {
    // Re-check membership: the teardown pass above ran outside mtx, so another
    // control thread could in principle have removed one of these already. Same
    // window the single-object path always had, now merely visible — and only
    // what this call actually removed from the object set is freed below, so a
    // handle another thread already deleted is not deleted twice here.
    auto it = objects.find(h);
    if (it == objects.end()) continue;
    pObject* object = it->second;
    objects.erase(it);
    erased.push_back(h);
    // Detach from peers so the next snapshot holds no reference to it, but do
    // not free it yet — an in-flight audio block may still walk the retired
    // snapshot that references it. The free is deferred to the reclaimer.
    object->UnwireFromPeers();
    LeaveBuses(object);
    doomed.push_back(object);
  }
  // Capture the id generation these objects' ids belong to *before* a possible
  // recompaction below bumps it, so the reclaimer can tell whether they are
  // still recyclable when it frees them (issue #364).
  std::uint64_t objGen;
  {
    std::scoped_lock rlk(reclaimMtx_);
    objGen = idGeneration_;
  }
  // If that was the patcher's last object, recompact the id space before the
  // next graph is built: an empty object set binds no live id (issue #355).
  CompactGraphIdsIfEmpty();
  RebuildAndPublish();
  // Tag the objects only after RebuildAndPublish has retired the graph that last
  // referenced them, so their epoch is >= that graph's — the graphs-first drain
  // then guarantees no retired graph outlives an object it points into.
  {
    std::scoped_lock rlk(reclaimMtx_);
    const std::uint64_t at = audioBlock_.load(std::memory_order_acquire);
    for (pObject* object : doomed)
      retiredObjects_.push_back({object, at, objGen});
  }
  ScheduleReclaim();
  // The handles are never referenced by a GraphState, so they can go
  // immediately.
  for (YSE::pHandle* h : erased) {
    delete h;
  }
}

void patcherImplementation::SetObjectParams(YSE::pHandle* handle, const std::string& args) {
  const objectPin pin(*this); // Settle may have the host destroy the patcher
  std::shared_ptr<voiceSource> voices;
  ParamsDone done = ParamsDone::Full;
  bool controller = false;
  // Twice at most: what fills the queue of a patcher that nothing renders goes
  // when Settle delivers it.
  for (int attempt = 0; attempt < 2 && done == ParamsDone::Full; attempt++) {
    {
      const std::scoped_lock lk(mtx);
      const pObject* object = handle->ObjectUnderLock();
      if (object == nullptr) return;
      const std::uint64_t instance = object->InstanceTag();
      controller = strcmp(object->Type(), OBJ::M_VOICECTL) == 0;
      done = SetParamsUnlocked(handle, args);
      // For its voices too (issue #1480). In line under the lock, so that the last
      // arguments stay the last ones, and so that a copy made meanwhile has them
      // in its definition or gets them. A rebuilt object is a new one for them,
      // and comes with their next copy.
      voices = Forward();
      if (attempt == 0 && done != ParamsDone::Rebuilt && voices != nullptr)
        voices->Post(voiceMessage::Arguments(instance, args));
    }
    if (done == ParamsDone::Queued || done == ParamsDone::Full) Settle();
  }
  if (done == ParamsDone::Full) {
    INTERNAL::LogImpl().emit(E_ERROR, "Patcher: param queue full; dropped SetParams for " +
                                          std::string(handle->Type()));
  }
  if (voices == nullptr) return;
  if (controller) voices->UpdateStartControllers();
  voices->Flush();
}

patcherImplementation::ParamsDone
patcherImplementation::SetParamsUnlocked(YSE::pHandle* handle, const std::string& args) {
  pObject* object = handle->ObjectUnderLock();

  std::unique_ptr<pObject> staged;
  // An object inside a ~poly does not run: what a new parameter changes is
  // its voices, which the rebuild's publish copies again (issue #1040).
  if (!object->ParamsNeedRebuild() && PolyTemplateOf(object) == nullptr) {
    staged.reset(Register().Get(object->Type()));
    if (staged != nullptr) {
      staged->SetSharedNames(voices_->Names());
      if (IsVoiceCopy()) staged->EnterVoiceCopy();
    }
  }
  if (staged != nullptr) {
    // Scalar-only params: parse `args` into a fresh object of the same type,
    // exactly as a rebuild or a reload would (parse errors throw here, never
    // on the audio thread, and leave the live object alone), then plan every
    // parameter from it — the ones `args` left out included, which take their
    // defaults as they would on a rebuild (issue #935). The POD plan is
    // applied allocation-free by the audio thread at the top of the next
    // block while a renderer is in a run, and at once when nothing renders
    // the patcher (issue #1409) or its renderer is not in a run (issue
    // #1414). The stored param string is updated eagerly, so GetParams/DumpJSON
    // reflect the new args immediately and reload to the same live state.
    staged->SetParams(args);
    ParamMsg msg{};
    msg.target = object;
    msg.targetTag = object->InstanceTag();
    const int count = object->BuildParamPlan(*staged, msg.ops, (int)kParamOpsCap);
    if (count == 0) return ParamsDone::Applied; // only the stored string changes
    if (count > 0) {
      if (object->ParamsAreControlSide()) {
        // No reader of these parameters needs the block boundary, so there is
        // nothing to wait for: apply now, under mtx (issue #941). The stores
        // are atomic, and they land during a run as well (#1218).
        ApplyParamOps(msg.ops, count);
        return ParamsDone::Applied;
      }
      // Always by the queue (issue #1480): Settle delivers on a thread that does
      // not have mtx, so mtx keeps nobody away from the fields.
      msg.count = count;
      return paramQueue_.try_push(msg) ? ParamsDone::Queued : ParamsDone::Full;
    }
    // count < 0: the plan overflowed the inline cap. Fall through to the
    // structural rebuild, which is correct for any object.
  }
  ReplaceObjectUnlocked(handle, args);
  return ParamsDone::Rebuilt;
}

void patcherImplementation::ApplyPendingParams(const GraphState* g) {
  // Audio thread (a block, or EndRun), or a control thread that holds the render
  // claim outside a run (Settle), or mtx when nothing renders the patcher
  // (LeaveStaleRunUnlocked). Drain the whole queue every block so it can't grow
  // unbounded. A plan is applied only when its target is still in the pinned
  // snapshot: a replaced/deleted object is simply absent and the plan is
  // dropped. The plan's pointer is compared, never dereferenced, and the
  // instance tag tells the target from a newer object at the address it was
  // freed from (issue #1426).
  ParamMsg msg;
  while (paramQueue_.try_pop(msg)) {
    if (g == nullptr) continue;
    bool present = false;
    for (pObject* obj : g->objects) {
      if (obj == msg.target && obj->InstanceTag() == msg.targetTag) {
        present = true;
        break;
      }
    }
    if (!present) continue;
    ApplyParamOps(msg.ops, msg.count);
  }
}

void patcherImplementation::ApplyParamOps(const ParamOp* ops, int count) {
  for (int i = 0; i < count; i++) {
    const ParamOp& op = ops[i];
    switch (op.type) {
    case PARM_TYPE::FLOAT:
      *((float*)op.dest) = op.f;
      break;
    case PARM_TYPE::ATOMIC_FLOAT:
      ((std::atomic<float>*)op.dest)->store(op.f, std::memory_order_relaxed);
      break;
    case PARM_TYPE::INT:
      *((int*)op.dest) = op.i;
      break;
    case PARM_TYPE::ATOMIC_INT:
      ((std::atomic<int>*)op.dest)->store(op.i, std::memory_order_relaxed);
      break;
    default:
      break; // STRING/LIST never ride the scalar plan
    }
  }
}

bool patcherImplementation::ReplaceObjectUnlocked(YSE::pHandle* handle, const std::string& args,
                                                  const nlohmann::json* state) {
  pObject* old = handle->ObjectUnderLock();
  std::unique_ptr<pObject> staged(NewObjectUnlocked(old->Type()));
  if (staged == nullptr) {
    // Every live type is either registered or one of the audio I/O objects,
    // so a re-parse can never legitimately land here. Leave the object
    // untouched.
    INTERNAL::LogImpl().emit(E_ERROR, "Patcher: cannot rebuild " + std::string(old->Type()) +
                                          " for a live edit; object unchanged");
    return false;
  }

  // Params first, then parent — the same order as CreateObjectUnlocked, so a
  // gSend anchors its bus address, and a gReceive the subscription it takes
  // after the publish, under the *new* dataName. The object is not yet
  // published: pin callbacks may freely grow/shrink its inlets/outlets here.
  //
  // The re-parse is the step that can throw (std::stoi/std::stof on a
  // malformed token), so the replacement stays owned until it has succeeded:
  // a throw frees it and leaves the old object in place (issue #915). Until
  // then it has touched nothing shared — no parent, no ids, no edges — so a
  // plain delete is a complete undo. Ownership is handed over right after,
  // before SetParent can anchor anything the destructor would not unwind.
  staged->SetParams(args);
  pObject* fresh = staged.release();
  fresh->CopyStorageIdentity(*old);
  fresh->SetParent(this);
  if (strcmp(fresh->Type(), OBJ::G_PARAM) == 0)
    static_cast<gParam*>(fresh)->Succeed(*static_cast<const gParam*>(old));
  AssignGraphIds(fresh);

  // A per-object SetState (issue #1350): the saved state goes into the
  // replacement here, where ParseJSON restores it — after the parent and the
  // ids, before any cord or publish — so RestoreState keeps its contract of
  // running on an object no other thread can see. A throw (a state the object
  // cannot read) retires the replacement the way DiscardLoadedUnlocked retires
  // an unpublished load: it has a parent and graph ids but no edge, no handle
  // and no place in `objects` or in any snapshot, so the old object is exactly
  // as it was. The reclaimer frees it, because SetParent may have registered
  // it beyond the graph.
  if (state != nullptr) {
    try {
      fresh->RestoreState(*state);
    } catch (...) {
      LeaveBuses(fresh);
      {
        std::scoped_lock rlk(reclaimMtx_);
        retiredObjects_.push_back(
            {fresh, audioBlock_.load(std::memory_order_acquire), idGeneration_});
      }
      ScheduleReclaim();
      throw;
    }
  }

  // Rewire the peers' edges onto the replacement for every pin index that
  // survives the re-parse; edges on removed pins are dropped, like the old
  // in-place pop_back did. Inlet-first (issue #237): record the edge on the
  // source outlet only when the destination inlet accepted it.
  const int ins = std::min(old->NumInputs(), fresh->NumInputs());
  for (int i = 0; i < ins; i++) {
    PATCHER::inlet* oldIn = old->GetInlet(i);
    PATCHER::inlet* freshIn = fresh->GetInlet(i);
    if (oldIn == nullptr || freshIn == nullptr) continue;
    for (PATCHER::outlet* src : oldIn->Sources()) {
      if (freshIn->Connect(src)) src->Connect(freshIn);
    }
    for (PATCHER::outlet* dsp : oldIn->DspSources()) {
      if (freshIn->Connect(dsp)) dsp->Connect(freshIn);
    }
    if (PATCHER::outlet* link = oldIn->LinkSource()) {
      if (freshIn->Connect(link)) link->Connect(freshIn);
    }
  }
  const int outs = std::min(old->NumOutputs(), fresh->NumOutputs());
  for (int o = 0; o < outs; o++) {
    PATCHER::outlet* oldOut = old->GetOutlet(o);
    PATCHER::outlet* freshOut = fresh->GetOutlet(o);
    if (oldOut == nullptr || freshOut == nullptr) continue;
    if (oldOut->IsLink()) {
      // An inlet holds one link (issue #1038), and the old outlet still holds
      // it, so hand it over rather than add a second. A copy, because the
      // Disconnect erases from the list being walked.
      const std::vector<PATCHER::inlet*> dests = oldOut->Targets();
      for (PATCHER::inlet* dest : dests) {
        dest->Disconnect(oldOut);
        if (dest->Connect(freshOut)) freshOut->Connect(dest);
      }
      continue;
    }
    for (PATCHER::inlet* dest : oldOut->Targets()) {
      if (dest->Connect(freshOut)) freshOut->Connect(dest);
    }
  }

  // Detach the old object so the next snapshot holds no reference to it,
  // publish, and only then swap the handle over. The old object is freed by
  // the reclaimer once the audio thread has provably advanced past every
  // snapshot that could still reference it — exactly like DeleteObject.
  old->UnwireFromPeers();
  // A .r stays on the named bus until its replacement has joined it, which the
  // publish does (issue #1512), so a value sent during the edit still arrives:
  // through the old one's cords in the snapshot that is live until then.
  const bool receiver = strcmp(old->Type(), OBJ::G_RECEIVE) == 0;
  if (!receiver) LeaveBuses(old);
  objects[handle] = fresh;
  // Anything that named the old object as its container now names the
  // replacement (issue #545). `CopyStorageIdentity` already moved the object's
  // own containment across; this is the other direction, and it is what stops a
  // re-parse of a container from orphaning everything inside it: a `patcher`
  // object's `name` is a string parameter (issue #1260), so renaming a
  // subpatcher live comes through here.
  for (auto& any : objects) {
    if (any.second->Container() == old) any.second->SetContainer(fresh);
  }
  RebuildAndPublish();
  // Before the retirement below, which is what the reclaimer needs (#1491). A
  // delivery to it since the publish found no cords.
  if (receiver) LeaveBuses(old);
  // The handle moves to the replacement only after the snapshot that holds it
  // is published (issue #1350's TSan run). A host send through the handle
  // (pHandle::SetIntData and the rest) takes no lock: it loads the object,
  // runs it, and resolves each outlet's fan-out through the published
  // snapshot, falling back to the live `connections` for an outlet the
  // snapshot does not own (outlet::resolveTargets). Swapped before the
  // publish, a send could load the replacement while the published snapshot
  // still predates it and walk the replacement's live wiring — which the next
  // structural edit of this object unwires and frees under mtx while the send
  // is still in it. Both stores are seq_cst, so a send that loads the
  // replacement also loads this snapshot or a later one: one that owns the
  // replacement's outlets, or one published after it was unwired again.
  //
  // seq_cst, and still before the retirement below: a pHandle getter pins and
  // then loads without mtx, and this ordering is what makes the pin cover the
  // old object whenever the getter can still load it (issue #968, pHandle.cpp).
  // A send that loaded the old object before this store reads its outlets from
  // a snapshot that owns them, or — from the snapshot above, published after
  // the unwire — its empty live wiring.
  handle->object.store(fresh, std::memory_order_seq_cst);
  {
    // No recompaction happens here (the patcher is never empty during a
    // replace), so the current generation is the one the old object's ids belong
    // to; the reclaimer recycles them when it frees the old object (issue #364).
    std::scoped_lock rlk(reclaimMtx_);
    retiredObjects_.push_back({old, audioBlock_.load(std::memory_order_acquire), idGeneration_});
  }
  ScheduleReclaim();
  return true;
}

void patcherImplementation::LoadbangObjects(const std::vector<pObject*>& loaded) {
  // The last pass of a load (issue #547), and `TeardownObjects`'s mirror image.
  // The same three orderings decide it, and here too each of them is a way of
  // getting it wrong:
  //
  // **After the publish, not during the build.** This is the whole of the
  // issue. ParseJSON creates every object, then wires every cord, then compiles
  // the result into a GraphState and installs it with one atomic swap (issue
  // #228). A bang fired from a constructor would leave down a cord that does
  // not exist yet; one fired at the end of the create loop would leave down
  // cords that exist but reach objects whose own creation arguments have been
  // applied and whose *downstream* wiring has not. Only after
  // RebuildAndPublish has returned is the patch the patch the file describes —
  // so that is where the caller puts this, and it is the reason a load has
  // three passes rather than two. Within the pass the order is not defined and
  // deliberately so: Max's reference says nothing about the order of two
  // `loadbang`s either, and a patch that needs one initialisation to precede
  // another says so with a `.trigger`, exactly as it would for any other
  // ordering requirement.
  //
  // **Outside mtx.** A Loadbang is an ordinary synchronous send: it runs the
  // whole subgraph behind the object's outlets, and that subgraph may hold a
  // `.forward`, `.qlist`, `.bag` or `.mtr` — every one of which calls
  // PassBang/PassData, which take mtx on the control thread. mtx is a plain
  // std::mutex, so dispatching under it would turn "load a patch that
  // initialises itself" into a hang. This is why ParseJSON's lock is scoped
  // rather than held to the end of the function.
  //
  // **T_GUI, not T_DSP.** The tag is dispatch semantics, and this really is the
  // control thread: T_DSP would make `inlet::Set*` run CalculateIfReady on an
  // active inlet, rendering a DSP object on the control thread outside any
  // block — the unsynchronised graph read issue #226 exists to prevent. T_GUI
  // says "set the state and let the block's own traversal render what you
  // caused", which is exactly what an initialisation message is for.
  //
  // **Subpatchers change nothing here, and that is the decision** (issue
  // #545). A subpatcher's contents are ordinary objects in the same flat
  // object set, so they are in `loaded` alongside the top level and fire in
  // this one pass, in no defined order relative to it. There is deliberately no
  // "inner patchers initialise first" rule. The reason is the reason above: the
  // whole tree — every level of nesting at once — is compiled and installed by
  // the single atomic swap this pass follows, so there is exactly one instant
  // at which "the patch has finished loading" becomes true, and it is equally
  // true for every subpatcher in it. An ordering by depth would be claiming a
  // distinction the publish does not make. A patch that needs one
  // initialisation to precede another says so with a `.trigger`, which crosses
  // a subpatcher boundary like any other cord.
  //
  // The object list is the caller's, taken while it still held mtx, and holds
  // only the objects *this* parse created. A ParseJSON into a patcher that
  // already had objects therefore does not re-fire the ones that were already
  // there — they were loaded once and this is not that load.
  //
  // Dispatching outside the lock costs what it costs TeardownObjects: a
  // structural edit from another control thread is not serialised against the
  // pass, so an object deleted between the unlock and the send below would be
  // reached after it was retired. That is by far the narrower hazard — it needs
  // two threads editing one patcher at the same instant, one of them mid-load,
  // where the deadlock needs only one patch cord.
  //
  // **`CreateObject` has no counterpart, on purpose.** An object built live
  // never receives this, and a `.loadbang` added to a running patch stays
  // silent until the patch is saved and loaded again. Two reasons, and they
  // agree. The first is that at CreateObject time the object has no cords: a
  // patch is built by creating an object and *then* connecting it, so a bang
  // fired at creation would have nowhere to go and the feature would be a
  // no-op dressed up as a behaviour. The second is that firing later — at the
  // first Connect, say — would mean a patch could not be edited without
  // re-running its initialisation, which is the opposite of what
  // initialisation is for: `.loadmess 0.5` re-sending its message every time
  // the patch is touched would keep overwriting the value the performer just
  // changed. Max's reference is silent on the live case; the objects it *does*
  // document for it are manual triggers (a double-click, a `loadbang` message
  // to `thispatcher`), which says the same thing — a load fires it and nothing
  // else does. Here the manual trigger is the inlet: a bang into a `.loadbang`
  // or a `.loadmess` makes it output, which is Max's documented behaviour and
  // is the whole of what a host needs to initialise a live-edited patch.
  //
  // The caller holds an objectPin from before it gave up mtx, so an object
  // that another thread, or one of these bangs, deletes meanwhile is still
  // allocated when the pass reaches it (issue #1426).
  for (pObject* obj : loaded) {
    // The patch and its synth voices all do this, but a store with a name changes
    // once (issue #1577).
    const voiceSource::causing by(
        {IsVoiceCopy() ? 0 : voiceSource::Causing(), messageCause::LOADED, obj->StartsAs()});
    obj->Loadbang(YSE::T_GUI);
  }
}

void patcherImplementation::DiscardLoadedUnlocked(const std::vector<YSE::pHandle*>& created) {
  // A load is all-or-nothing (issue #938). The build pass threw, so every
  // object it made goes again, and nothing else is touched: ParseJSON only ever
  // wires a loaded object to another loaded object (the cord pass resolves
  // targets through the file's own IDs) and only nests a loaded object inside
  // another loaded one, so unwiring these objects from their peers cannot reach
  // an object that was in the patcher before the load. Their storage IDs need
  // no explicit return: ClaimStorageID derives the next free ID from the live
  // object set, so leaving the set gives the numbers back.
  //
  // No Teardown pass: these objects were never published and never received a
  // Loadbang, so nothing downstream of them has heard from them and there is
  // nothing for them to release. No publish either: the active snapshot was
  // built before the load and has never referenced any of them.
  //
  // The free still goes through the reclaimer rather than a plain delete. The
  // objects were never in a GraphState, but some register themselves beyond the
  // graph while being built — a `~send` on its signal bus, a `.seq` with a file
  // request in flight — and the reclaimer's deferred free is the path every
  // other removal takes for exactly that reason. Their graph ids go back to the
  // free-list with it.
  std::vector<pObject*> doomed;
  doomed.reserve(created.size());
  for (YSE::pHandle* h : created) {
    auto it = objects.find(h);
    if (it == objects.end()) continue;
    pObject* object = it->second;
    objects.erase(it);
    object->UnwireFromPeers();
    LeaveBuses(object);
    doomed.push_back(object);
    delete h; // handle: never referenced by a GraphState
  }
  if (doomed.empty()) return;
  {
    std::scoped_lock rlk(reclaimMtx_);
    const std::uint64_t at = audioBlock_.load(std::memory_order_acquire);
    for (pObject* object : doomed)
      retiredObjects_.push_back({object, at, idGeneration_});
  }
  ScheduleReclaim();
}

void patcherImplementation::TeardownObjects() {
  // Pass one of teardown (issue #758). Three orderings make it correct, and
  // each of them was a way of getting it wrong:
  //
  // **Before any unwiring.** The loop below this one unwires as it walks, so an
  // object reached *after* the `.midiout` downstream of it would send its
  // note-offs into a cord that no longer exists. Releasing what a patch left
  // sounding is only possible while the whole patch is still wired, which is
  // what makes teardown two passes rather than one. Within the pass the order
  // does not matter and is not defined: every cord is intact for all of it, so
  // a `.makenote` released before or after the `.midiflush` downstream of it
  // reaches the device either way — through the flush's pass-through in one
  // order, as an already-tracked release in the other.
  //
  // **Outside mtx.** A Teardown is an ordinary synchronous send: it runs the
  // whole subgraph behind the object's outlets, and that subgraph may hold a
  // `.forward`, `.qlist`, `.bag` or `.mtr` — every one of which calls
  // PassBang/PassData, which take mtx on the control thread. mtx is a plain
  // std::mutex, so dispatching under it would turn an ordinary patch into a
  // hang. Only the object snapshot is taken under the lock. What that costs is
  // that a concurrent structural edit from another control thread is not
  // serialised against the pass; that is by far the narrower hazard — it needs
  // two threads editing one patcher at the same instant, where the deadlock
  // needs only one patch cord.
  //
  // **T_GUI, not T_DSP.** T_DSP would sidestep mtx for free (CallingThread
  // short-circuits on it, so PassData never reaches EnqueueValue), and that is
  // not a good enough reason: the tag is dispatch semantics, and `inlet::Set*`
  // runs CalculateIfReady on an active inlet for every tag but T_GUI. A
  // note-off sent into a DSP object on T_DSP would render it on the control
  // thread outside any block — the unsynchronised graph read issue #226 exists
  // to prevent. This pass really is on the control thread and says so.
  //
  // **Subpatchers change nothing here either** (issue #545), and it is
  // `LoadbangObjects`'s decision read backwards. `objects` is flat, so a
  // subpatcher's contents are in this pass alongside the top level, in the same
  // undefined order, and every cord in the whole tree is intact for all of it.
  // Deleting one subpatcher rather than the whole patch runs the same pass over
  // that subpatcher's containment subtree — see DeleteObject.
  //
  // Opening hardware here is no longer the question the issue raised: since
  // #759 `.midiout` never opens its port inline. A port already open is written
  // to, exactly as it is for any other message; a port that was never opened
  // stays shut and the message is dropped, which is the honest answer — nothing
  // was ever sent through it, so it is holding nothing.
  std::vector<pObject*> stopping;
  // Taken before the lookup: the sends below run outside mtx, and one of them
  // may delete an object further down the list (issue #1426).
  const objectPin pin(*this);
  {
    std::scoped_lock lk(mtx);
    stopping.reserve(objects.size());
    for (const auto& any : objects)
      stopping.push_back(any.second);
    // A ~poly's voices go with it, and release what they hold the same way
    // (issue #1040).
    CollectVoiceObjects(stopping);
  }
  for (pObject* obj : stopping) {
    obj->Teardown(YSE::T_GUI);
  }
}

void patcherImplementation::Clear() {
  // Pass one, before the lock: every object releases what it is holding while
  // the patch is still whole (issue #758). ~patcherImplementation calls Clear(),
  // so this covers a destroyed patcher as well as a cleared one.
  const settlesLater after(*this);
  TeardownObjects();

  std::scoped_lock lk(mtx);

  std::vector<pObject*> doomed;
  doomed.reserve(objects.size());
  for (auto it = objects.begin(); it != objects.end(); ++it) {
    it->second->UnwireFromPeers();
    LeaveBuses(it->second);
    doomed.push_back(it->second);
    delete it->first; // handle: not referenced by a GraphState
  }
  objects.clear();
  byInstance_.clear();
  // Capture the id generation the doomed objects' ids belong to before the
  // recompaction below bumps it (issue #364): a Clear always empties the
  // patcher, so their ids are a stale numbering the reclaimer must not recycle.
  std::uint64_t objGen;
  {
    std::scoped_lock rlk(reclaimMtx_);
    objGen = idGeneration_;
  }
  // No live object remains, so the id space carries no stability constraint:
  // recompact it before the empty graph is built so later rebuilds restart from
  // a small id range instead of extending it every Clear (issue #355).
  CompactGraphIdsIfEmpty();
  // An empty patcher plays: a `stop` from the patch that was here does not
  // silence the next one loaded into it (issue #1043).
  SetDspOn(true);
  RebuildAndPublish();
  // Tag the removed objects only after their covering graph has been retired by
  // RebuildAndPublish, so each object's epoch is >= that graph's (see the
  // graphs-first invariant in ReclaimElapsed).
  {
    std::scoped_lock rlk(reclaimMtx_);
    const std::uint64_t at = audioBlock_.load(std::memory_order_acquire);
    for (pObject* obj : doomed)
      retiredObjects_.push_back({obj, at, objGen});
  }
  ScheduleReclaim();
}

using json = nlohmann::json;
std::string patcherImplementation::DumpJSON(voiceDefinition* forVoices) {
  json j;

  // A stateful object's DumpState waits a short, bounded time for a message
  // that holds its store (pObject.h's saveGuard) and reports false if the
  // message is still there — a DumpState that gave up at the first miss is how
  // a save used to leave an object's contents out of the file without a word
  // (issue #940). The whole dump is then taken again with mtx released in
  // between: the holder may be a control-side thread waiting on mtx (a
  // `.preset` recall looking an object up), and it can only finish once this
  // lets go. Nothing here makes the audio thread wait; only this thread does.
  // Out of passes, the file is still written but the loss is logged as an
  // error, naming the object, rather than being silent.
  constexpr int kDumpPasses = 50;
  std::vector<std::string> incomplete;
  for (int pass = 0; pass < kDumpPasses; pass++) {
    if (pass > 0) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    j = json();
    incomplete.clear();

    // Read a consistent object set under mtx. mtx is control-thread only (issue
    // #226), so serialising here never blocks the audio callback.
    std::scoped_lock lk(mtx);
    const stateByID ids(stateIdsByRank_, forVoices == nullptr);
    // `objects` is keyed by pHandle*, so walking it hands the serialiser its
    // objects in heap-address order — which is a property of the allocator, not
    // of the patch, and would leave two identically-built patchers writing the
    // same objects under different "object N" keys even now that their IDs
    // agree. Order by storage ID instead: the ID is a property of the patch,
    // reproduced exactly by the same sequence of edits on any run, which the
    // address is not (issue #730). It is not necessarily *creation* order — a
    // deleted object's number goes to the next object created (issue #733) —
    // and it does not need to be. What a dump needs is one order that two
    // identically-built patchers agree on.
    std::vector<pObject*> ordered;
    ordered.reserve(objects.size());
    for (const auto& any : objects)
      ordered.push_back(any.second);
    // The check fires on "std::sort over a container of pointers" and is exactly
    // inverted here: the comparator never looks at the pointers, only at the
    // storage IDs behind them, and replacing the pointer-ordered map walk with a
    // deterministic order is the entire point of the call.
    // NOLINTNEXTLINE(bugprone-nondeterministic-pointer-iteration-order)
    std::sort(ordered.begin(), ordered.end(),
              [](pObject* a, pObject* b) { return a->GetID() < b->GetID(); });

    int counter = 0;
    for (pObject* object : ordered) {
      json& record = j["object " + std::to_string(counter)];
      const bool complete = object->DumpJson(record);
      if (forVoices != nullptr) record.erase("gui");
      if (!complete) {
        incomplete.push_back(std::string(object->Type()) + " (ID " +
                             std::to_string(object->GetID()) + ")");
      }
      counter++;
    }

    // The patcher's name travels with the patch (issue #897): it is part of
    // every scoped address a `.s` / `.r` / shared store uses, so a patch that
    // talks across patchers only works under the name it was built with. The
    // birth auto-name is not written — it is a process-wide counter, not a
    // property of the patch, and restoring "patcher_3" into another process
    // could land it in some unrelated patcher's scope. Leaving it out also keeps
    // an unnamed patch's dump exactly what it was before this key existed.
    if (patcherName != autoName_ && forVoices == nullptr) j["name"] = patcherName;

    if (forVoices != nullptr) {
      forVoices->name = patcherName;
      forVoices->channels = static_cast<int>(output.size());
      forVoices->edits = voices_->Edits();
      forVoices->objects.clear();
      for (pObject* object : ordered)
        forVoices->objects.push_back(
            {object->GetID(), object->InstanceTag(), object->StartsAs(), object->LoadSends()});
      forVoices->parameters.clear();
      for (const patcherParameter& p : parameterList_) {
        const auto it = parameters_.find(p.name);
        if (it != parameters_.end())
          forVoices->parameters.emplace_back(p.name, it->second.cell->Load().value);
      }
    }

    if (incomplete.empty()) break;
  }

  for (const std::string& object : incomplete) {
    INTERNAL::LogImpl().emit(E_ERROR, "Patcher: DumpJSON could not read the state of " + object +
                                          "; a message held it for the whole save, so its "
                                          "contents are missing from the saved patch");
  }

  return j.dump(forVoices != nullptr ? -1 : 2, ' ', true);
}

// ─── synth voices (issue #1479) ───────────────────────────────────────────────

void patcherImplementation::TakeDefinition(voiceDefinition& to) {
  to.json = DumpJSON(&to);
}

void patcherImplementation::CollectSharedContent(std::vector<std::shared_ptr<const void>>& to) {
  const std::scoped_lock lk(mtx);
  std::vector<pObject*> all;
  all.reserve(objects.size());
  for (const auto& any : objects)
    all.push_back(any.second);
  CollectVoiceObjects(all);
  for (const pObject* object : all) {
    if (std::shared_ptr<const void> content = object->SharedContent())
      to.push_back(std::move(content));
  }
}

void patcherImplementation::LoadDefinition(const voiceDefinition& from) {
  auto j = json::parse(from.json);
  std::vector<pObject*> loaded;
  unsigned int droppedCords = 0;
  const objectPin pin(*this);
  BuildParsedGraph(j, loaded, droppedCords, &from);

  std::string idle;
  {
    const std::scoped_lock lk(mtx);
    std::set<std::string> types;
    for (const auto& any : objects) {
      if (any.second->IdleInVoiceCopy()) types.insert(any.second->Type());
    }
    std::unordered_map<unsigned int, std::uint64_t> originals;
    for (const voiceDefinition::object& original : from.objects)
      originals.emplace(original.id, original.instance);
    for (const auto& any : objects) {
      const auto original = originals.find(any.second->GetID());
      if (original != originals.end()) byInstance_[original->second] = any.first;
    }
    for (const std::string& type : types)
      idle += (idle.empty() ? "" : ", ") + type;
  }
  voices_->ReportIdle(idle);

  {
    // Before the loadbangs, which send them. They are values of the source, so a
    // later voice of a ~poly that starts with one leaves a store with a name alone
    // (issue #1577).
    const voiceSource::causing by({1, messageCause::LOADED});
    for (const auto& [name, value] : from.parameters)
      SetParameter(name, value);
  }
  const settlesLater after(*this);
  LoadbangObjects(loaded);
}

void patcherImplementation::StartControllers(float* values) {
  const std::scoped_lock lk(mtx);
  const GraphState* g = active_.load(std::memory_order_acquire);
  if (g == nullptr) return;
  std::vector<mVoiceCtl*> all(g->noteControllers.begin(), g->noteControllers.end());
  // Of two for one controller, the first in the patch counts.
  std::sort(all.begin(), all.end(),
            [](mVoiceCtl* a, mVoiceCtl* b) { return a->GetID() > b->GetID(); });
  for (const mVoiceCtl* controller : all) {
    if (controller->Number() >= 0 && controller->StartValue() >= 0.f)
      values[controller->Number()] = controller->StartValue();
  }
}

void patcherImplementation::ServeVoices() {
  voiceSource::Activate(voices_);
  // The voices leave a parameter that is set already to this patcher too, where it
  // changes a store with a name (issue #1577).
  const objectPin pin(*this);
  if (HasResults(false)) Settle();
}

bool patcherImplementation::TakeFromSource(const voiceMessage& message) {
  using Target = voiceMessage::Target;
  using Value = voiceMessage::Value;
  const voiceSource::causing cause({message.depth + 1, message.id});
  switch (message.target) {
  case Target::PatcherName:
    SetName(message.text);
    return true;

  case Target::Parameter: {
    const std::scoped_lock lk(mtx);
    const auto it = parameters_.find(message.name);
    if (it != parameters_.end()) ApplyToParameter(*it->second.cell, message);
    return true;
  }

  case Target::Arguments: {
    ParamsDone done = ParamsDone::Full;
    for (int attempt = 0; attempt < 2 && done == ParamsDone::Full; attempt++) {
      {
        const std::scoped_lock lk(mtx);
        const auto it = byInstance_.find(message.instance);
        if (it == byInstance_.end()) return true;
        done = SetParamsUnlocked(it->second, message.text);
      }
      Settle();
    }
    return done != ParamsDone::Full;
  }

  case Target::Inlet: {
    pObject* object = nullptr;
    {
      const std::scoped_lock lk(mtx);
      const auto it = byInstance_.find(message.instance);
      if (it == byInstance_.end()) return true;
      object = it->second->ObjectUnderLock();
    }
    // As a pHandle does it: straight into the object, whoever renders it.
    PATCHER::inlet* in = ResolveInlet(object, message.inlet);
    if (in == nullptr) return true;
    switch (message.value) {
    case Value::Bang:
      in->SetBang(YSE::T_GUI);
      break;
    case Value::Int:
      in->SetInt(message.number, YSE::T_GUI);
      break;
    case Value::Float:
      in->SetFloat(message.real, YSE::T_GUI);
      break;
    case Value::List:
      in->SetList(message.text, YSE::T_GUI);
      break;
    }
    return true;
  }

  case Target::Receiver: {
    // Too long for the queue: the source refused it, and said so.
    if (message.name.size() >= kValueNameCap || message.text.size() >= kValueListCap) return true;
    ValueMsg msg{};
    msg.intVal = message.number;
    msg.floatVal = message.real;
    switch (message.value) {
    case Value::Bang:
      msg.kind = ValueKind::Bang;
      break;
    case Value::Int:
      msg.kind = ValueKind::Int;
      break;
    case Value::Float:
      msg.kind = ValueKind::Float;
      break;
    case Value::List:
      msg.kind = ValueKind::List;
      std::memcpy(msg.listVal, message.text.c_str(), message.text.size() + 1);
      break;
    }
    return QueueValue(msg, message.name) != Queued::Full;
  }
  }
  return true;
}

void patcherImplementation::Discard(patcherImplementation* copy) {
  // As ReleaseFromSound: this may be the background pool, where nobody may wait
  // for a thread that is still inside the graph.
  if (copy != nullptr && (!copy->BeginTeardown() || !copy->LeaveToLastPin())) delete copy;
}

std::string patcherImplementation::SignalAddress(const std::string& name) const {
  const std::string address = ScopedAddress(name);
  return IsVoiceCopy() ? address + "#voice" + std::to_string(copyNumber_) : address;
}

unsigned int patcherImplementation::ParseJSON(const std::string& content) {
  auto j = json::parse(content);

  // Restore the saved name (issue #897) — but only onto a patcher that still has
  // its auto-name, so a name the host chose before loading wins over the file.
  // Done first, before any object is created and before the loadbang pass: the
  // objects this parse creates are born under the final name instead of being
  // re-anchored a moment later, and SetName still re-anchors any object that
  // was already in the patcher. SetName takes mtx itself, so this must stay
  // outside the locked build below. An over-long name is refused there, logged,
  // and the auto-name kept, exactly as for a host call.
  //
  // A load that throws gives the name back along with the objects (issue #938),
  // so remember the one the patcher had.
  const std::string previousName = patcherName;
  const auto savedName = j.find("name");
  if (savedName != j.end()) {
    if (!savedName->is_string()) {
      INTERNAL::LogImpl().emit(E_ERROR, "Patcher: stored name is not a string; ignored");
    } else if (patcherName == autoName_) {
      SetName(savedName->get<std::string>());
    }
  }

  // Everything this parse creates, in creation order, for the loadbang pass
  // below. Declared out here because the lock is not: the pass runs after mtx
  // is released (issue #547).
  std::vector<pObject*> loaded;

  // A load is all-or-nothing (issue #938). Several steps below throw on a
  // malformed file — a record with no ID/type/parms, a non-string gui value, a
  // creation argument the object cannot parse, a cord with no Object/Inlet —
  // and the ones in the build pass used to leave every object created so far
  // in the patcher: unwired, unpublished, and picked up by the next unrelated
  // edit, while the caller was told the load had failed. The inner handler
  // removes those objects while still holding mtx, so no other edit can
  // publish them in between; the outer one restores the name, which has to
  // wait until mtx is released because SetName takes it.
  unsigned int droppedCords = 0;
  // For the loadbang pass, which walks `loaded` outside mtx.
  const objectPin pin(*this);
  try {
    BuildParsedGraph(j, loaded, droppedCords);
  } catch (...) {
    if (patcherName != previousName) SetName(previousName);
    throw;
  }

  // The graph is built, wired and published: the patch is now the patch the
  // file describes, which is the only moment at which "loading finished" is
  // true (issue #547). Everything this parse created hears about it, once, on
  // this thread and outside the lock.
  const settlesLater after(*this);
  LoadbangObjects(loaded);
  return droppedCords;
}

void patcherImplementation::BuildParsedGraph(json& j, std::vector<pObject*>& loaded,
                                             unsigned int& droppedCords,
                                             const voiceDefinition* from) {
  std::map<int, pHandle*> OldIDs;

  // Create in stored-ID order, not in the order the records come out of the
  // json object (issue #730). A dump's records are keyed "object 0", "object
  // 1", ... and nlohmann hands them back in *string* order, so "object 10"
  // arrives before "object 2": past ten objects, a parse rebuilds the patch in
  // an order the patch never had, and the fresh storage IDs it hands out land
  // on different objects than the ones the file names. Sorting on the stored ID
  // makes load a fixed point of save — dump, parse, dump again and the bytes
  // match. A patch saved before this change carries the old wide process-wide
  // IDs; those are arbitrary, but they are still totally ordered, so such a
  // patch loads in its own defined order and is renumbered from 0 the next time
  // it is saved.
  std::vector<std::pair<int, json*>> records;
  records.reserve(j.size());
  for (auto obj = j.begin(); obj != j.end(); ++obj) {
    // The one top-level key that is not an object record (issue #897).
    if (obj.key() == "name") continue;
    records.emplace_back(obj.value()["ID"].get<int>(), &obj.value());
  }
  std::stable_sort(records.begin(), records.end(),
                   [](const std::pair<int, json*>& a, const std::pair<int, json*>& b) {
                     return a.first < b.first;
                   });

  loaded.reserve(records.size());
  // The same objects by handle, for the rollback below (issue #938).
  std::vector<pHandle*> created;
  created.reserve(records.size());

  // Build the whole parsed graph under one lock and publish it with a single
  // atomic swap at the end (issue #228): the audio thread never sees a
  // partial graph — it keeps rendering the previously-published snapshot until
  // RebuildAndPublish below installs the finished one. The *Unlocked cores do
  // the create/connect work without re-taking mtx or publishing per edit, which
  // is what let the old fileHandlerActive re-entrancy flag be retired.
  //
  // Released when this returns, so the loadbang pass ParseJSON runs next
  // dispatches outside it — see LoadbangObjects for why sending under mtx would
  // hang an ordinary patch.
  std::scoped_lock lk(mtx);
  try {
    // restore objects first
    for (const auto& record : records) {
      json& obj = *record.second;
      std::string type = obj["type"].get<std::string>();
      std::string args = obj["parms"].get<std::string>();
      // The copy of a synth voice keeps the numbers (issue #1479).
      pHandle* handle = CreateObjectUnlocked(type, args, IsVoiceCopy() ? record.first : -1);

      // handle can be null if called without gui context
      if (handle != nullptr) {
        created.push_back(handle);
        loaded.push_back(handle->ObjectUnderLock());
        auto gui = obj["gui"];
        for (auto prop = gui.begin(); prop != gui.end(); ++prop) {
          handle->ObjectUnderLock()->SetGuiProperty(prop.key(), prop.value().get<std::string>());
        }

        // State the object holds beyond its creation parameters — a `.coll`'s
        // contents (issue #494). Absent for every object that has none, which is
        // why it is looked up rather than indexed: operator[] on a const-less
        // json would insert a null here for all of them.
        const auto state = obj.find("state");
        if (state != obj.end()) {
          handle->ObjectUnderLock()->RestoreState(*state);
        }
      }

      OldIDs.insert(std::pair<int, YSE::pHandle*>(record.first, handle));
    }

    // restore subpatcher membership (issue #545), after every object exists and
    // before the cords go back. Its own pass rather than a line in the create
    // loop above, because a container may be written after its contents — the
    // dump is ordered by storage ID, which says nothing about nesting — and a
    // pass over the finished object set does not care.
    //
    // Membership is restored directly rather than through
    // SetObjectContainer, which would deadlock on the mtx held here — but with
    // the same three refusals, because a file is not more trustworthy than a
    // caller. A dump this engine wrote can name nothing but a `patcher` object
    // and can describe no cycle; a hand-edited or corrupted one can do both,
    // and a containment cycle would make CollectSubtree's walk never terminate.
    // Anything refused is left at the top level, which is a patch that loads
    // and can be inspected rather than one that hangs.
    for (const auto& record : records) {
      const auto stored = record.second->find("container");
      if (stored == record.second->end()) continue;
      auto self = OldIDs.find(record.first);
      auto owner = OldIDs.find(stored->get<int>());
      if (self == OldIDs.end() || owner == OldIDs.end()) continue;
      if (self->second == nullptr || owner->second == nullptr) continue;
      if (!IsContainer(owner->second->ObjectUnderLock())) {
        INTERNAL::LogImpl().emit(
            E_ERROR, "Patcher: stored container is not a 'patcher', '~pfft' or '~poly' object");
        continue;
      }
      if (PolyNestingRefused(self->second->ObjectUnderLock(), owner->second->ObjectUnderLock())) {
        INTERNAL::LogImpl().emit(E_ERROR, "Patcher: stored containment puts a ~poly inside a ~poly "
                                          "or a ~pfft; object loaded at the top level");
        continue;
      }
      if (ContainmentWouldCycle(self->second->ObjectUnderLock(),
                                owner->second->ObjectUnderLock())) {
        INTERNAL::LogImpl().emit(E_ERROR, "Patcher: stored containment is cyclic; object loaded at "
                                          "the top level");
        continue;
      }
      self->second->ObjectUnderLock()->SetContainer(owner->second->ObjectUnderLock());
    }

    // restore connections
    for (const auto& record : records) {
      int source = record.first;
      auto outs = (*record.second)["outputs"];
      for (auto out = outs.begin(); out != outs.end(); ++out) {
        // Take the outlet index from the key the file wrote, not from a count of
        // how many keys have gone by — same treatment the records one level up
        // got in #730, and for the same reason: the map replays "output 10"
        // before "output 2" (issue #734). A key that names no outlet is skipped
        // rather than guessed at.
        const int outlet = OutletIndexFromKey(out.key());
        if (outlet < 0) {
          continue;
        }

        if (out.value().count("Count") == 0) {
          continue;
        }
        int count = out.value()["Count"].get<int>();

        for (int i = 0; i < count; i++) {
          auto connection = out.value()[std::to_string(i)];
          int target = connection["Object"].get<int>();
          int inlet = connection["Inlet"].get<int>();

          pHandle* sourceHandle = nullptr;
          pHandle* targetHandle = nullptr;

          auto a = OldIDs.find(source);
          if (a != OldIDs.end()) {
            sourceHandle = a->second;
          }

          auto b = OldIDs.find(target);
          if (b != OldIDs.end()) {
            targetHandle = b->second;
          }

          // A saved cord that does not come back is counted for the host
          // (issue #1410): ConnectUnlocked refused it, and logged why, or an
          // end of it is an object the load could not create.
          if (targetHandle == nullptr || sourceHandle == nullptr ||
              ConnectUnlocked(sourceHandle, outlet, targetHandle, inlet) != CR_OK) {
            droppedCords++;
          }
        }
      }
    }
  } catch (...) {
    // Still under mtx and nothing published: take the loaded objects out again
    // so the patcher is exactly what it was before the load (issue #938).
    DiscardLoadedUnlocked(created);
    loaded.clear();
    throw;
  }
  if (from != nullptr) {
    // Before the publish, which makes the voices of a ~poly from its contents.
    std::unordered_map<unsigned int, const voiceDefinition::object*> originals;
    for (const voiceDefinition::object& original : from->objects)
      originals.emplace(original.id, &original);
    for (pObject* object : loaded) {
      const auto original = originals.find(object->GetID());
      if (original == originals.end()) continue;
      object->StartAs(original->second->startsAs);
      object->ShareLoadSends(original->second->loadSends);
    }
  }
  // Every create/connect above mutated only the freshly-built objects (never
  // referenced by the still-active snapshot); publish the whole parsed graph in
  // a single atomic swap now. Outside the rollback on purpose: once the swap
  // has happened the audio thread can be rendering these objects, so a throw
  // after it must not free them.
  RebuildAndPublish();
  // A ~poly's contents do not run; its voices, made by that publish, are
  // what loaded (issue #1040), so they take the loadbang instead.
  loaded.erase(
      std::remove_if(loaded.begin(), loaded.end(),
                     [](const pObject* object) { return PolyTemplateOf(object) != nullptr; }),
      loaded.end());
  loaded.insert(loaded.end(), createdVoiceObjects_.begin(), createdVoiceObjects_.end());
}

// The three enumeration calls take mtx like every edit does (issue #937): an
// edit on another control thread inserts into and erases from `objects`, and
// walking the map meanwhile can step onto a freed tree node. mtx is
// control-thread only (issue #226) and none of these is reached from the audio
// thread (`.preset`, the one engine caller, refuses to run there). Code that
// already holds mtx — an object's DumpState under DumpJSON — uses the
// *Unlocked forms instead, since mtx is not recursive.
unsigned int patcherImplementation::Objects() {
  std::scoped_lock lk(mtx);
  return ObjectsUnlocked();
}

unsigned int patcherImplementation::ObjectsUnlocked() const {
  return static_cast<unsigned int>(objects.size());
}

std::size_t patcherImplementation::PendingRetired() {
  std::scoped_lock lk(reclaimMtx_);
  return retiredGraphs_.size() + retiredObjects_.size() + retiredStores_.size();
}

std::size_t patcherImplementation::OutletIdSpace() {
  std::scoped_lock lk(mtx);
  return static_cast<std::size_t>(nextOutletId_);
}

std::size_t patcherImplementation::InletIdSpace() {
  std::scoped_lock lk(mtx);
  return static_cast<std::size_t>(nextInletId_);
}

std::size_t patcherImplementation::FreeIdCount() {
  std::scoped_lock lk(reclaimMtx_);
  return freeInletIds_.size() + freeOutletIds_.size();
}

YSE::pHandle* patcherImplementation::GetHandleFromList(unsigned int obj) {
  std::scoped_lock lk(mtx);
  return GetHandleFromListUnlocked(obj);
}

YSE::pHandle* patcherImplementation::GetHandleFromListUnlocked(unsigned int obj) const {
  // TODO: not really brilliant, this code
  unsigned int pos = 0;
  for (const auto& x : objects) {
    if (pos == obj) return x.first;
    pos++;
  }
  return nullptr;
}

YSE::pHandle* patcherImplementation::GetHandleFromID(unsigned int objID) {
  std::scoped_lock lk(mtx);
  return GetHandleFromIDUnlocked(objID);
}

YSE::pHandle* patcherImplementation::GetHandleFromIDUnlocked(unsigned int objID) const {
  for (const auto& x : objects) {
    if (x.second->GetID() == objID) return x.first;
  }
  return nullptr;
}

YSE::PATCHER::pObject* patcherImplementation::GetObjectFromID(unsigned int objID) {
  std::scoped_lock lk(mtx);
  for (const auto& x : objects) {
    if (x.second->GetID() == objID) return x.second;
  }
  return nullptr;
}

void patcherImplementation::CollectObjects(std::vector<pObject*>& out) {
  out.clear();
  std::scoped_lock lk(mtx);
  out.reserve(objects.size());
  for (const auto& x : objects)
    out.push_back(x.second);
}

// Hands an unmatched message to the outgoing-message handler, if one is
// installed (issue #907). The in-flight count brackets the load *and* the call,
// so once SetHandler has swapped the pointer and seen the count fall to its own
// frames, no other thread can still be inside the handler it replaced. Every
// access is seq_cst on both sides: either SetHandler's count read sees this
// increment, or this load comes after SetHandler's store and sees the new
// handler.
template <typename F> bool patcherImplementation::SendToHandler(F&& send) {
  const oscDispatchScope scope(this, oscInFlight_);
  oscHandler* handler = oscHandle.load(std::memory_order_seq_cst);
  if (handler == nullptr) return false;
  std::forward<F>(send)(*handler);
  return true;
}

bool patcherImplementation::PassBang(const std::string& to, YSE::THREAD thread) {
  if (CallingThread(thread) == YSE::T_DSP) {
    // Already on the audio thread — a gSend fanning out during traversal
    // (T_DSP), or one reached from a T_GUI-tagged drain at the top of this
    // patcher's own Calculate (issue #690). Deliver synchronously against the
    // pinned snapshot, same block, no lock, no allocation. The *tag* is passed
    // on untouched, so a deferred delivery keeps its T_GUI semantics downstream
    // (set state; the block's own traversal renders it) while using the
    // audio-thread mechanism. Nothing below this branch — mtx, the log string,
    // the OSC socket — may run on the audio callback. A name no .r answers is
    // queued for the send handler instead, which runs off this thread (issue
    // #1353).
    if (DispatchToReceiver(currentBlockGraph_.load(std::memory_order_acquire), ValueKind::Bang,
                           to.c_str(), 0, 0.f, kEmptyList, thread)) {
      return true;
    }
    return QueueOutgoing(ValueKind::Bang, to.c_str(), to.size(), 0, 0.f, kEmptyList);
  }
  ValueMsg msg{};
  msg.kind = ValueKind::Bang;
  if (EnqueueValue(msg, to)) return true;
  if (SendToHandler([&](oscHandler& handler) { handler.Send(to); })) return true;
  LogNoTarget(to);
  return false;
}

bool patcherImplementation::PassData(int value, const std::string& to, YSE::THREAD thread) {
  // See PassBang for why the branch asks CallingThread rather than the tag.
  if (CallingThread(thread) == YSE::T_DSP) {
    if (DispatchToReceiver(currentBlockGraph_.load(std::memory_order_acquire), ValueKind::Int,
                           to.c_str(), value, 0.f, kEmptyList, thread)) {
      return true;
    }
    return QueueOutgoing(ValueKind::Int, to.c_str(), to.size(), value, 0.f, kEmptyList);
  }
  ValueMsg msg{};
  msg.kind = ValueKind::Int;
  msg.intVal = value;
  if (EnqueueValue(msg, to)) return true;
  if (SendToHandler([&](oscHandler& handler) { handler.Send(to, value); })) return true;
  LogNoTarget(to);
  return false;
}

bool patcherImplementation::PassData(float value, const std::string& to, YSE::THREAD thread) {
  // See PassBang for why the branch asks CallingThread rather than the tag.
  if (CallingThread(thread) == YSE::T_DSP) {
    if (DispatchToReceiver(currentBlockGraph_.load(std::memory_order_acquire), ValueKind::Float,
                           to.c_str(), 0, value, kEmptyList, thread)) {
      return true;
    }
    return QueueOutgoing(ValueKind::Float, to.c_str(), to.size(), 0, value, kEmptyList);
  }
  ValueMsg msg{};
  msg.kind = ValueKind::Float;
  msg.floatVal = value;
  if (EnqueueValue(msg, to)) return true;
  if (SendToHandler([&](oscHandler& handler) { handler.Send(to, value); })) return true;
  LogNoTarget(to);
  return false;
}

bool patcherImplementation::PassData(const std::string& value, const std::string& to,
                                     YSE::THREAD thread) {
  // See PassBang for why the branch asks CallingThread rather than the tag.
  if (CallingThread(thread) == YSE::T_DSP) {
    // Synchronous audio-thread delivery takes the value by reference — no inline
    // buffer, so no length limit to a .r here. The host's queue has one.
    if (DispatchToReceiver(currentBlockGraph_.load(std::memory_order_acquire), ValueKind::List,
                           to.c_str(), 0, 0.f, value, thread)) {
      return true;
    }
    return QueueOutgoing(ValueKind::List, to.c_str(), to.size(), 0, 0.f, value);
  }
  // The deferred payload rides the queue inline; over-long values can't take the
  // RT-safe path. Log and drop rather than truncate or allocate — but still let
  // OSC (control-thread, no length limit) handle it if wired.
  if (value.size() >= kValueListCap) {
    INTERNAL::LogImpl().emit(
        E_FILE_ERROR, "Patcher: list value too long for value queue, dropped (to " + to + ")");
    if (SendToHandler([&](oscHandler& handler) { handler.Send(to, value); })) return true;
    return false;
  }

  ValueMsg msg{};
  msg.kind = ValueKind::List;
  std::memcpy(msg.listVal, value.c_str(), value.size() + 1);
  if (EnqueueValue(msg, to)) return true;
  if (SendToHandler([&](oscHandler& handler) { handler.Send(to, value); })) return true;
  LogNoTarget(to);
  return false;
}

bool patcherImplementation::DispatchToReceiver(const GraphState* g, ValueKind kind, const char* to,
                                               int intVal, float floatVal,
                                               const std::string& listVal, YSE::THREAD thread,
                                               bool receiversOnly) {
  if (g == nullptr) return false;
  // Every matching .r gets the value, not only the first one in the snapshot
  // (issue #1239): `.s p` with four `.r p` beside it fires all four, as in Max
  // and Pd. The walk is over the pinned snapshot, so it neither allocates nor
  // locks, and a receiver whose cascade sends again only nests another walk.
  // A parameter is a receiver of its name too (issue #1495).
  bool matched =
      !receiversOnly && DispatchToParameter(g, kind, to, intVal, floatVal, listVal, thread);
  for (pObject* obj : g->objects) {
    if (strcmp(obj->Type(), OBJ::G_RECEIVE) != 0) continue;
    if (obj->DataName() != to) continue;
    matched = true;
    PATCHER::inlet* in = obj->GetInlet(0);
    if (in == nullptr) continue; // matched, but nothing to deliver into
    switch (kind) {
    case ValueKind::Bang:
      in->SetBang(thread);
      break;
    case ValueKind::Int:
      in->SetInt(intVal, thread);
      break;
    case ValueKind::Float:
      in->SetFloat(floatVal, thread);
      break;
    case ValueKind::List:
      in->SetList(listVal, thread);
      break;
    }
  }
  return matched;
}

bool patcherImplementation::SendsLoad() const {
  const messageCause& cause = voiceSource::Cause();
  // In the patch itself a `.param` has a start whatever it sends, and what is not
  // of a load has a number of its own when there are voices.
  return cause.message == messageCause::LOADED || (IsVoiceCopy() && cause.start != 0);
}

std::uint64_t patcherImplementation::GlobalOrigin() const {
  return SendsLoad() ? voices_->LoadOrigin() : voiceSource::EchoOrigin();
}

bool patcherImplementation::SendsOnBus(startWrites& sends) const {
  const messageCause& cause = voiceSource::Cause();
  // The patch had a message that it passed on, and sends this itself (issue #1583).
  if (IsVoiceCopy() && cause.depth > 0) return false;
  return cause.start == 0 || sends.Claim(cause.start, StartsBy());
}

bool patcherImplementation::SendsOnBus(startWrites& sends, const INTERNAL::BusValue& value,
                                       const std::string& to, YSE::THREAD physical) {
  const messageCause cause = voiceSource::Cause();
  if (!IsVoiceCopy() || !SendsLoad()) return SendsOnBus(sends);

  // As a message that the patch passed on, so a store with a name is left to the
  // patch, which has this from the bus. A parameter is too: what the bus sets it
  // to reaches every copy, and a new one has the present value.
  if (cause.depth < voiceSource::DEPTH_MAX && to.size() < kValueNameCap) {
    ValueMsg msg{};
    msg.receiversOnly = true;
    const std::string* list = &kEmptyList;
    bool fits = true;
    if (const int* i = std::get_if<int>(&value)) {
      msg.kind = ValueKind::Int;
      msg.intVal = *i;
    } else if (const float* f = std::get_if<float>(&value)) {
      msg.kind = ValueKind::Float;
      msg.floatVal = *f;
    } else if (const auto* text = std::get_if<std::string>(&value)) {
      msg.kind = ValueKind::List;
      list = text;
      fits = text->size() < kValueListCap;
    } else {
      msg.kind = ValueKind::Bang;
    }
    const voiceSource::causing by({cause.depth + 1, messageCause::LOADED, cause.start});
    if (physical == YSE::T_DSP) {
      DispatchToReceiver(currentBlockGraph_.load(std::memory_order_acquire), msg.kind, to.c_str(),
                         msg.intVal, msg.floatVal, *list, YSE::T_GUI, true);
    } else if (fits) {
      std::memcpy(msg.listVal, list->c_str(), list->size() + 1);
      QueueValue(msg, to);
    }
  }
  return SendsOnBus(sends);
}

bool patcherImplementation::EnqueueValue(ValueMsg& msg, const std::string& to) {
  const Queued queued = QueueValue(msg, to);
  if (queued == Queued::Full) {
    // Backpressure: the audio thread hasn't drained yet. Never block or allocate
    // on the control thread — drop and log. The target existed, so return true
    // regardless (don't spuriously fall back to OSC for a real in-patcher one).
    INTERNAL::LogImpl().emit(E_ERROR, "Patcher: value queue full; dropped message to " + to);
  }
  return queued != Queued::NoTarget;
}

patcherImplementation::Queued patcherImplementation::QueueValue(ValueMsg& msg,
                                                                const std::string& to) {
  // The target receiver is carried by name and re-resolved as it is delivered.
  // Over-long names can't ride the inline buffer; treat as "no in-patcher
  // target" so the caller can still try OSC, and log rather than truncate.
  if (to.size() >= kValueNameCap) {
    INTERNAL::LogImpl().emit(E_FILE_ERROR,
                             "Patcher: receiver name too long for value queue: " + to);
    return Queued::NoTarget;
  }
  std::memcpy(msg.target, to.c_str(), to.size() + 1);

  if (const landingGuard* const within = landingGuard::Of(this)) {
    // Sent by something this thread is delivering (issue #1480): at once. Also
    // when it went through another patcher (issue #1573): the queue would be
    // emptied again as soon as this delivery is done, and two patchers that send
    // to each other would keep it full for good.
    const landingGuard again(this, within->graph);
    return DispatchToReceiver(within->graph, msg.kind, msg.target, msg.intVal, msg.floatVal,
                              msg.kind == ValueKind::List ? std::string(msg.listVal) : kEmptyList,
                              YSE::T_GUI, msg.receiversOnly)
               ? Queued::Taken
               : Queued::NoTarget;
  }

  // Does a matching gReceive exist in this patcher? Scan under mtx so `objects`
  // is never read concurrently with a structural edit. mtx is control-thread
  // only (issue #226) and never blocks the audio thread — which held again only
  // once the callers stopped reaching here from a T_GUI-tagged drain running on
  // the audio callback (issue #690).
  bool found = false;
  bool parameter = false;
  mtx.lock();
  for (auto& x : objects) {
    if (strcmp(x.second->Type(), OBJ::G_RECEIVE) == 0 && to == x.second->DataName()) {
      found = true;
      break;
    }
  }
  if (const auto it = parameters_.find(to);
      !msg.receiversOnly && it != parameters_.end() && it->second.cell->Declared()) {
    parameter = true;
    ApplyToParameter(*it->second.cell, msg.kind, msg.intVal, msg.floatVal, msg.listVal,
                     std::strlen(msg.listVal));
  }
  mtx.unlock();
  if (!found) {
    // The voices leave a store with a name to this patcher (issue #1577).
    if (parameter && Forward() != nullptr) Settle();
    return parameter ? Queued::Taken : Queued::NoTarget;
  }

  msg.cause = voiceSource::Cause();
  // Settle may have the host destroy the patcher.
  const objectPin pin(*this);
  bool taken = valueQueue_.try_push(msg);
  // Nothing may render this for a long time (issue #1573): deliver it now, and
  // what filled the queue, unless a renderer is in a run.
  Settle();
  if (!taken) {
    taken = valueQueue_.try_push(msg);
    Settle();
  }
  return taken ? Queued::Taken : Queued::Full;
}

void patcherImplementation::DeliverPendingValues(const GraphState* g) {
  // Audio thread, or a control thread for Settle. Drain the whole queue every
  // block so it can't grow unbounded, even when the patcher is empty (no
  // snapshot to deliver into -> dropped). Re-resolving each target by name
  // against the pinned snapshot is what makes this safe across a concurrent
  // delete: a removed receiver is simply absent. Dispatch with T_GUI semantics
  // (these messages originated on the control thread): set the parameter /
  // forward the value; this block's own traversal renders it.
  ValueMsg msg;
  while (valueQueue_.try_pop(msg)) {
    if (g == nullptr) continue;
    const voiceSource::causing cause(msg.cause);
    if (msg.kind == ValueKind::List) {
      // assign() into the reserved scratch reuses its buffer (no allocation on
      // the audio thread) while giving SetList the std::string& it expects.
      listScratch_.assign(msg.listVal);
      DispatchToReceiver(g, msg.kind, msg.target, 0, 0.f, listScratch_, YSE::T_GUI,
                         msg.receiversOnly);
    } else {
      DispatchToReceiver(g, msg.kind, msg.target, msg.intVal, msg.floatVal, kEmptyList, YSE::T_GUI,
                         msg.receiversOnly);
    }
  }
}

bool patcherImplementation::QueueOutgoing(ValueKind kind, const char* to, std::size_t toLength,
                                          int intVal, float floatVal, const std::string& listVal) {
  // Audio thread (issue #1353). One atomic load says whether anyone listens;
  // the handler itself is never called here. Nothing below allocates, locks
  // or logs: a message that cannot ride the queue is counted, and the drain
  // reports the count from the background pool.
  if (oscHandle.load(std::memory_order_acquire) == nullptr) return false;
  if (shuttingDown_.load(std::memory_order_acquire)) return false;
  if (toLength >= kValueNameCap || (kind == ValueKind::List && listVal.size() >= kValueListCap)) {
    outgoingDropped_.fetch_add(1, std::memory_order_relaxed);
    return false;
  }
  ValueMsg msg{};
  msg.kind = kind;
  msg.intVal = intVal;
  msg.floatVal = floatVal;
  std::memcpy(msg.target, to, toLength + 1);
  if (kind == ValueKind::List) std::memcpy(msg.listVal, listVal.c_str(), listVal.size() + 1);
  // There since before the handler was.
  mpmcQueue<ValueMsg>* const queue = outgoingQueue_.load(std::memory_order_acquire);
  if (queue == nullptr || !queue->try_push(msg)) {
    outgoingDropped_.fetch_add(1, std::memory_order_relaxed);
    return false;
  }
  // Coalesced, as RequestSignalBusSync: one pending drain takes everything
  // queued before it starts, and the drain clears the flag before it pops, so
  // a message pushed while it runs asks for another one.
  if (!outgoingRequested_.exchange(true, std::memory_order_acq_rel)) {
    INTERNAL::Global().addSlowJob(&outgoingJob_);
    // An inactive pool drops the job (after System::close()): let the next
    // send ask again rather than wait on a flag nothing clears.
    if (!outgoingJob_.isQueued()) outgoingRequested_.store(false, std::memory_order_release);
  }
  return true;
}

void patcherImplementation::RunOutgoingDrain() {
  // Background pool: the one worker, so drains never overlap and the handler
  // sees the messages in the order the audio thread queued them.
  outgoingRequested_.store(false, std::memory_order_seq_cst);
  if (shuttingDown_.load(std::memory_order_acquire)) return;
  // Null while no message can have been queued.
  mpmcQueue<ValueMsg>* const queue = outgoingQueue_.load(std::memory_order_acquire);
  ValueMsg msg;
  while (queue != nullptr && queue->try_pop(msg)) {
    // A C++ handler may throw, and nothing may escape a background job: the
    // message is lost, the ones after it are still delivered.
    try {
      // Copies here, off the audio thread, because the handler takes strings.
      const std::string to(msg.target);
      switch (msg.kind) {
      case ValueKind::Bang:
        SendToHandler([&](oscHandler& handler) { handler.Send(to); });
        break;
      case ValueKind::Int:
        SendToHandler([&](oscHandler& handler) { handler.Send(to, msg.intVal); });
        break;
      case ValueKind::Float:
        SendToHandler([&](oscHandler& handler) { handler.Send(to, msg.floatVal); });
        break;
      case ValueKind::List: {
        const std::string list(msg.listVal);
        SendToHandler([&](oscHandler& handler) { handler.Send(to, list); });
        break;
      }
      }
    } catch (...) {
      INTERNAL::EmitNoThrow(E_ERROR, "Patcher: the send handler threw on a render-path message");
    }
  }
  const std::uint64_t dropped = outgoingDropped_.load(std::memory_order_relaxed);
  if (dropped != outgoingReported_) {
    const std::uint64_t count = dropped - outgoingReported_;
    outgoingReported_ = dropped;
    try {
      INTERNAL::LogImpl().emit(E_ERROR, "Patcher: " + std::to_string(count) +
                                            " message(s) sent to the host while rendering were "
                                            "dropped (queue full, or name or list too long)");
    } catch (...) {
      INTERNAL::EmitNoThrow(E_ERROR, "Patcher: render-path messages to the host were dropped");
    }
  }
}

void patcherImplementation::LogNoTarget(const std::string& to) {
  // A synth voice has no send handler (issue #1479), so what it sends to the
  // host always ends here; the source says it once.
  if (IsVoiceCopy()) return;
  INTERNAL::LogImpl().emit(E_FILE_ERROR, "Cannot find target " + to + ". Valid targets are" +
                                             GetRecieveObjectsAsString());
}

std::string patcherImplementation::GetRecieveObjectsAsString() {
  // Reached from the PassBang/PassData not-found log path on the control thread
  // (the target receiver was concurrently removed). Scan `objects` under mtx so
  // it is never read while another control thread mutates the graph — mtx is
  // control-thread only and never blocks the audio callback (issues #226,
  // #690: a caller physically on the audio thread never gets this far). The
  // callers release mtx in EnqueueValue before falling through here, so there is
  // no re-entrancy.
  std::scoped_lock lk(mtx);
  std::string result;
  for (auto& x : objects) {

    if (strcmp(x.second->Type(), OBJ::G_RECEIVE) == 0) {
      result += " " + x.second->DataName();
    }
  }
  for (const patcherParameter& p : parameterList_)
    result += " " + p.name;
  return result;
}

void patcherImplementation::SetHandler(YSE::oscHandler* handler) {
  if (handler != nullptr && outgoingQueue_.load(std::memory_order_acquire) == nullptr) {
    // Before the handler, so the audio thread finds it. Two threads that install
    // one at the same moment make two queues, and one of them stays.
    auto* made = new mpmcQueue<ValueMsg>(kOutgoingQueueCapacity);
    mpmcQueue<ValueMsg>* none = nullptr;
    if (!outgoingQueue_.compare_exchange_strong(none, made, std::memory_order_acq_rel)) delete made;
  }
  oscHandle.store(handler, std::memory_order_seq_cst);
  // Grace period (issue #907): wait until no other thread is still inside the
  // handler this replaced, so the caller may destroy it on return. This
  // thread's own in-progress dispatches for this patcher — a handler that
  // re-installs from inside itself — are excluded, or it would wait on itself.
  unsigned int own = 0;
  for (const oscDispatchFrame* f = tOscFrames; f != nullptr; f = f->previous) {
    if (f->owner == this) ++own;
  }
  while (oscInFlight_.load(std::memory_order_seq_cst) > own)
    std::this_thread::yield();
}

void patcherImplementation::AssignGraphIds(pObject* object) {
  // Caller holds mtx. Recycled ids are produced by the background reclaimer
  // under reclaimMtx_ (issue #364); pull from the free-list before extending the
  // high-water mark so a continuously edited patcher reuses the id range of its
  // deleted objects instead of growing it with the lifetime create count. A
  // recycled id is always < the current counter, so it stays in bounds of every
  // GraphState's id-indexed tables. mtx -> reclaimMtx_ is the established order;
  // this never runs on the audio thread.
  std::scoped_lock rlk(reclaimMtx_);
  for (int i = 0; i < object->NumInputs(); i++) {
    PATCHER::inlet* in = object->GetInlet(i);
    if (in == nullptr || in->GraphId() >= 0) continue;
    if (!freeInletIds_.empty()) {
      in->SetGraphId(freeInletIds_.back());
      freeInletIds_.pop_back();
    } else {
      in->SetGraphId(nextInletId_++);
    }
  }
  for (int i = 0; i < object->NumOutputs(); i++) {
    PATCHER::outlet* out = object->GetOutlet(i);
    if (out == nullptr || out->GraphId() >= 0) continue;
    if (!freeOutletIds_.empty()) {
      out->SetGraphId(freeOutletIds_.back());
      freeOutletIds_.pop_back();
    } else {
      out->SetGraphId(nextOutletId_++);
    }
  }
}

void patcherImplementation::RecycleObjectIds(pObject* object, std::uint64_t idGen) {
  // Caller holds reclaimMtx_ (the background reclaimer, freeing this object now
  // that no live or retired snapshot can still index its ids). Only return the
  // ids to the free-list if they still belong to the current numbering: a
  // CompactGraphIdsIfEmpty since retirement reset the counters, so these ids
  // would collide with the fresh dense range if reused (issue #364).
  if (idGen != idGeneration_) return;
  for (int i = 0; i < object->NumInputs(); i++) {
    PATCHER::inlet* in = object->GetInlet(i);
    if (in != nullptr && in->GraphId() >= 0) freeInletIds_.push_back(in->GraphId());
  }
  for (int i = 0; i < object->NumOutputs(); i++) {
    PATCHER::outlet* out = object->GetOutlet(i);
    if (out != nullptr && out->GraphId() >= 0) freeOutletIds_.push_back(out->GraphId());
  }
}

int patcherImplementation::ClaimStorageID() const {
  // Caller holds mtx. The smallest non-negative number no live object holds.
  //
  // `objects.size() + 1` slots is always enough: at most `objects.size()` of
  // them can be marked, so the scan below always finds a gap. A live ID at or
  // past that bound is outside the candidate range and is simply not marked —
  // which happens whenever a patcher shrinks (build five objects, delete four,
  // and the survivor may hold ID 4 with one object live). Ignoring it is
  // correct, not a shortcut: the number this returns is below the bound and so
  // below that ID, and it was already checked against every live ID that could
  // collide with it.
  std::vector<bool> used(objects.size() + 1, false);
  for (const auto& any : objects) {
    // Unsigned throughout: kNoStorageID reads back as UINT_MAX, which fails the
    // bound like any other out-of-range ID rather than needing its own case.
    const unsigned int id = any.second->GetID();
    if (id < used.size()) used[id] = true;
  }
  for (std::size_t i = 0; i < used.size(); i++) {
    if (!used[i]) return static_cast<int>(i);
  }
  return static_cast<int>(used.size()); // unreachable, see above
}

void patcherImplementation::CompactGraphIdsIfEmpty() {
  // Only safe with no live object: a graph id must stay fixed for a live
  // object's lifetime (the audio thread indexes the pinned snapshot by it with
  // no synchronisation), so the counters may restart only when there is nothing
  // live to re-stamp. Retired snapshots and objects keep their old ids and their
  // own already-sized tables — they are never re-indexed — so this is safe even
  // while their reclamation is still pending. Restarting at 0 bounds every later
  // GraphState's id-indexed tables by the peak simultaneous object count instead
  // of the lifetime creation count (issue #355).
  if (objects.empty()) {
    nextInletId_ = 0;
    nextOutletId_ = 0;
    // The whole id space is reclaimed at once, so any recycled ids parked on the
    // free-list belong to the pre-reset numbering and must be dropped; bumping
    // the generation likewise marks the ids of still-pending retired objects as
    // stale, so their deferred free won't push them into the reset space (#364).
    std::scoped_lock rlk(reclaimMtx_);
    freeInletIds_.clear();
    freeOutletIds_.clear();
    idGeneration_++;
  }
}

YSE::PATCHER::GraphState* patcherImplementation::BuildGraph() {
  GraphState* g = new GraphState();
  g->outletTargets.resize(nextOutletId_);
  g->inletDspSources.assign(nextInletId_, 0);
  g->inletLinkSources.assign(nextInletId_, nullptr);
  g->outletOwner.assign(nextOutletId_, nullptr);
  g->inletOwner.assign(nextInletId_, nullptr);
  g->inletSubpatcher.assign(nextInletId_, nullptr);

  // Which ~pfft subpatch each object runs in, null for the top level (issue
  // #1041). A signal cord only counts within one domain: one between two is
  // left out of the compiled graph below.
  //
  // The objects inside a ~poly are the definition of its voices and do not
  // run (issue #1040): they are left out of everything below but the owner
  // tables, which say their pins belong to this snapshot and have no cords
  // in it, so a send from one (a host pushing a value in) reaches nothing.
  // The voices' copies take their place, each voice a domain of its own.
  std::vector<pObject*> live;
  live.reserve(objects.size());
  for (const auto& any : objects) {
    pObject* object = any.second;
    if (PolyTemplateOf(object) == nullptr) {
      live.push_back(object);
      continue;
    }
    for (int i = 0; i < object->NumOutputs(); i++) {
      PATCHER::outlet* out = object->GetOutlet(i);
      const int id = out != nullptr ? out->GraphId() : -1;
      if (id >= 0 && id < nextOutletId_) g->outletOwner[id] = out;
    }
    for (int i = 0; i < object->NumInputs(); i++) {
      PATCHER::inlet* in = object->GetInlet(i);
      const int id = in != nullptr ? in->GraphId() : -1;
      if (id >= 0 && id < nextInletId_) g->inletOwner[id] = in;
    }
  }
  CollectVoiceObjects(live);

  std::unordered_map<const pObject*, pObject*> domains;
  domains.reserve(live.size());
  for (pObject* object : live) {
    domains.emplace(object, DomainOf(object));
  }
  const auto domainOf = [&domains](const pObject* object) -> pObject* {
    auto it = domains.find(object);
    return it == domains.end() ? nullptr : it->second;
  };

  for (pObject* object : live) {
    pObject* domain = domainOf(object);
    g->objects.push_back(object);
    // Objects driven from outside the patch rather than by an inlet or a DSP
    // edge (issue #529). Collected here so Calculate() never scans for them.
    if (object->WantsBlockPoll()) g->pollers.push_back(object);
    if (object->WantsIdlePoll()) g->resultPollers.push_back(object);
    if (object->UsesStore()) g->storeObjects.push_back(object);
    if (object->IsDSPObject()) {
      for (int i = 0; i < object->NumOutputs(); i++) {
        if (object->GetOutputType(i) != YSE::OUT_TYPE::BUFFER) {
          g->emitters.push_back(object);
          break;
        }
      }
    }
    // ~ezdac / ~ezadc are a pDac / pAdc with a GUI value (issue #1043).
    const char* type = object->Type();
    // Only at the top level: a ~pfft subpatch renders bins, not the
    // patcher's blocks (issue #1041).
    if (domain == nullptr) {
      if (strcmp(type, YSE::OBJ::D_DAC) == 0 || strcmp(type, YSE::OBJ::D_EZDAC) == 0)
        g->dacs.push_back(object);
      if (strcmp(type, YSE::OBJ::D_ADC) == 0 || strcmp(type, YSE::OBJ::D_EZADC) == 0)
        g->adcs.push_back(object);
    }
    if (strcmp(type, YSE::OBJ::D_DSPSTRESS) == 0) g->measureLoad = true;
    if (parameterObject* parameter = AsParameter(object)) g->parameters.push_back(parameter);
    if (strcmp(type, YSE::OBJ::M_VOICE) == 0) {
      g->notes.push_back(static_cast<mVoice*>(object));
      g->gateConnected = g->gateConnected || g->notes.back()->GateConnected();
    } else if (strcmp(type, YSE::OBJ::M_VOICECTL) == 0) {
      g->noteControllers.push_back(static_cast<mVoiceCtl*>(object));
    }

    for (int i = 0; i < object->NumOutputs(); i++) {
      PATCHER::outlet* out = object->GetOutlet(i);
      if (out == nullptr) continue;
      int id = out->GraphId();
      if (id >= 0 && id < nextOutletId_) {
        // A link is never pushed (issue #1038): the reader finds its source
        // through inletLinkSources instead.
        if (!out->IsLink()) {
          g->outletTargets[id] = out->Targets();
          // A cord into a ~poly's contents (made before a SetContainer
          // moved its end inside) carries nothing: they do not run (#1040).
          auto& all = g->outletTargets[id];
          all.erase(std::remove_if(all.begin(), all.end(),
                                   [](const PATCHER::inlet* in) {
                                     return PolyTemplateOf(in->Owner()) != nullptr;
                                   }),
                    all.end());
          // A signal cord into another domain is not compiled (#1041).
          if (out->Type() == YSE::OUT_TYPE::BUFFER) {
            auto& targets = g->outletTargets[id];
            targets.erase(std::remove_if(targets.begin(), targets.end(),
                                         [&](const PATCHER::inlet* in) {
                                           return domainOf(in->Owner()) != domain;
                                         }),
                          targets.end());
          }
        }
        g->outletOwner[id] = out;
      }
    }
    // A DSP object with no signal source in its own domain is where that
    // domain's render starts (IsDSPStartPoint, minus the cords that cross a
    // ~pfft boundary, issue #1041).
    bool fed = false;
    for (int i = 0; i < object->NumInputs(); i++) {
      PATCHER::inlet* in = object->GetInlet(i);
      if (in == nullptr) continue;
      unsigned int sources = 0;
      for (const PATCHER::outlet* source : in->DspSources()) {
        if (domainOf(source->Owner()) == domain) sources++;
      }
      if (sources > 0) fed = true;
      int id = in->GraphId();
      if (id >= 0 && id < nextInletId_) {
        g->inletDspSources[id] = sources;
        if (in->LinkSource() != nullptr) g->inletLinkSources[id] = in->LinkSource()->Owner();
        g->inletOwner[id] = in;
      }
    }
    if (object->IsDSPObject() && !fed) g->startPoints.push_back(object);
    // A boundary inlet stands for its subpatcher's pin: what a ~mute cord
    // ending on it mutes (issue #1137).
    if (BoundaryIndexOf(object, BoundarySide::INLETS) >= 0 && IsSubpatcher(object->Container())) {
      for (int i = 0; i < object->NumInputs(); i++) {
        PATCHER::inlet* in = object->GetInlet(i);
        const int id = in != nullptr ? in->GraphId() : -1;
        if (id >= 0 && id < nextInletId_) {
          g->inletSubpatcher[id] = static_cast<gSubpatcher*>(object->Container());
        }
      }
    }
  }
  // The voices of every ~poly, in storage-ID order of the ~poly objects
  // (issue #1040); BuildRenderOrder fills in each voice's render.
  for (const polyInstance& inst : polyInstances_) {
    GraphState::polyDomain d;
    d.host = inst.host;
    for (std::size_t v = 0; v < inst.roots.size(); v++) {
      GraphState::polyVoiceDomain voice;
      voice.root = inst.roots[v];
      for (pObject* object : inst.copies[v]) {
        const char* type = object->Type();
        if (strcmp(type, YSE::OBJ::D_VOICE_IN) == 0) voice.signalInputs.push_back(object);
        if (strcmp(type, YSE::OBJ::D_VOICE_OUT) == 0) voice.signalOutputs.push_back(object);
        if (strcmp(type, YSE::OBJ::G_VOICE_IN) == 0) voice.messageInputs.push_back(object);
        if (object->VoiceEventSink()) voice.sinks.push_back(object);
      }
      d.voices.push_back(std::move(voice));
    }
    g->poly.push_back(std::move(d));
  }
  BuildRenderOrder(*g, domains);
  BuildMuteChains(*g);
  // Flush order (issue #1037): storage IDs are fixed for a given patch, the
  // handle addresses `objects` is keyed by are not. The check below fires on
  // any sort of pointers; this one compares IDs, never addresses.
  // NOLINTNEXTLINE(bugprone-nondeterministic-pointer-iteration-order)
  // Stable: a ~poly's copies carry their template's storage ID and come in
  // voice order (issue #1040).
  std::stable_sort(g->emitters.begin(), g->emitters.end(),
                   [](pObject* a, pObject* b) { return a->GetID() < b->GetID(); });
  // Likewise the order parameters go out in (issue #1495).
  std::stable_sort(g->parameters.begin(), g->parameters.end(),
                   [](parameterObject* a, parameterObject* b) { return a->GetID() < b->GetID(); });
  return g;
}

namespace {
  // A sample-carrying cord: what SetBuffer counts and a loop check follows.
  bool SignalCord(const YSE::PATCHER::outlet* out) {
    return out != nullptr && out->Type() == YSE::OUT_TYPE::BUFFER && !out->IsLink();
  }

  // The name a ~send or ~receive uses now, or null for any other object or
  // an empty name. Control thread, under mtx (the names are control-side).
  const std::string* SignalBusName(pObject* object, bool& sends) {
    const std::string* name = nullptr;
    if (strcmp(object->Type(), YSE::OBJ::D_SEND) == 0) {
      sends = true;
      name = &static_cast<dSend*>(object)->BusName();
    } else if (strcmp(object->Type(), YSE::OBJ::D_RECEIVE) == 0) {
      sends = false;
      name = &static_cast<dReceive*>(object)->BusName();
    }
    return name != nullptr && !name->empty() ? name : nullptr;
  }

  using softEdges = std::unordered_map<const pObject*, std::vector<pObject*>>;

  // Whether `to` can be reached from `from` along signal cords and the soft
  // edges accepted so far. Breadth-first; the visited set is only looked up,
  // so address order cannot leak into the answer.
  bool Reaches(pObject* from, const pObject* to, const softEdges& soft) {
    std::unordered_map<const pObject*, bool> seen;
    std::vector<pObject*> frontier{from};
    seen[from] = true;
    for (std::size_t next = 0; next < frontier.size(); next++) {
      pObject* object = frontier[next];
      if (object == to) return true;
      const auto visit = [&](pObject* successor) {
        if (seen.emplace(successor, true).second) frontier.push_back(successor);
      };
      for (int i = 0; i < object->NumOutputs(); i++) {
        const YSE::PATCHER::outlet* out = object->GetOutlet(i);
        if (!SignalCord(out)) continue;
        for (YSE::PATCHER::inlet* in : out->Targets()) {
          if (in->AcceptsDSP()) visit(in->Owner());
        }
      }
      auto it = soft.find(object);
      if (it != soft.end()) {
        for (pObject* successor : it->second)
          visit(successor);
      }
    }
    return false;
  }
} // namespace

void patcherImplementation::BuildRenderOrder(
    GraphState& g, const std::unordered_map<const pObject*, pObject*>& domains) {
  // Compile the signal traversal (issue #1185). Control thread, under mtx, like
  // the rest of BuildGraph: the allocations here never reach the audio thread.
  //
  // This replays the recursive push the render used to make, without the
  // recursion: a start point runs, sends each buffer outlet in order to each of
  // its cords in order, and an object runs the moment the last cord it waits
  // for has delivered — before the sender's next cord. So an object is emitted
  // when its last incoming signal cord is visited, and its own cords are
  // visited next, depth-first, through an explicit stack. Only the cords
  // SetBuffer counts are counted: a buffer outlet's, not a link's (#1038), to
  // an inlet that takes a signal. An object a start point never completes is
  // never emitted, as the push never reached it either.
  //
  // Named pairs (issue #1136) add *soft* edges on top: a ~send before every
  // ~receive of its name, so the receive hears this block. A soft edge holds
  // the receive back like a cord, but carries nothing: the receive is still a
  // start point, emitted once its senders are. Pairs are taken in storage-ID
  // order, and one that would close a loop with the cords and the soft edges
  // already taken is cut: that receive runs first and hears the previous
  // block (the rule decided in #1038). Storage IDs and reachability do not
  // depend on handle addresses, so the cut is the same every time the patch
  // is loaded.
  //
  // Each ~pfft subpatch (issue #1041) is a domain of its own: compiled the
  // same way from its own start points into GraphState::spectral, never into
  // renderOrder. Only cords within one domain are followed, as BuildGraph
  // only compiles those.
  const auto domainOf = [&domains](const pObject* object) -> pObject* {
    auto it = domains.find(object);
    return it == domains.end() ? nullptr : it->second;
  };
  // A cord the walk follows: one that carries samples, into a signal inlet,
  // within one domain.
  const auto follows = [&domainOf](const pObject* from, const PATCHER::inlet* in) {
    return in->AcceptsDSP() && domainOf(in->Owner()) == domainOf(from);
  };
  std::unordered_map<const pObject*, unsigned int> cords;
  cords.reserve(g.objects.size());
  for (pObject* object : g.objects) {
    cords.emplace(object, 0U);
  }
  for (pObject* object : g.objects) {
    for (int i = 0; i < object->NumOutputs(); i++) {
      const PATCHER::outlet* out = object->GetOutlet(i);
      if (!SignalCord(out)) continue;
      for (const PATCHER::inlet* in : out->Targets()) {
        if (!follows(object, in)) continue;
        auto it = cords.find(in->Owner());
        if (it != cords.end()) it->second++;
      }
    }
  }

  struct frame {
    pObject* object;
    int outlet;
    std::size_t cord;
    std::size_t soft;
  };
  const auto walk = [&cords, &follows](const std::vector<pObject*>& starts, const softEdges& soft,
                                       std::vector<GraphState::renderStep>& order) {
    std::unordered_map<const pObject*, unsigned int> waiting = cords;
    for (const auto& edges : soft) {
      for (pObject* receiver : edges.second)
        waiting[receiver]++;
    }
    std::vector<frame> stack;
    order.reserve(cords.size());
    const auto emit = [&](pObject* next) {
      order.push_back({next, cords[next] == 0});
      stack.push_back({next, 0, 0, 0});
    };
    for (pObject* start : starts) {
      // A start point held back by a soft edge comes when its senders have.
      if (waiting[start] != 0) continue;
      emit(start);
      while (!stack.empty()) {
        frame& top = stack.back();
        pObject* next = nullptr;
        if (top.outlet < top.object->NumOutputs()) {
          const PATCHER::outlet* out = top.object->GetOutlet(top.outlet);
          if (!SignalCord(out) || top.cord >= out->Targets().size()) {
            top.outlet++;
            top.cord = 0;
            continue;
          }
          const PATCHER::inlet* in = out->Targets()[top.cord++];
          if (!follows(top.object, in)) continue;
          next = in->Owner();
        } else {
          auto edges = soft.find(top.object);
          if (edges == soft.end() || top.soft >= edges->second.size()) {
            stack.pop_back();
            continue;
          }
          next = edges->second[top.soft++];
        }
        auto it = waiting.find(next);
        if (it == waiting.end() || it->second == 0) continue;
        if (--it->second == 0) emit(next); // invalidates `top`; not read again
      }
    }
  };

  // Each ~pfft's subpatch, from its own start points (issue #1041), in
  // storage-ID order of the ~pfft objects. Named signal pairs are not ordered
  // inside one: a ~send there runs once per pass, not once per block.
  std::vector<pObject*> top;
  std::vector<pObject*> hosts;
  for (pObject* start : g.startPoints) {
    if (domainOf(start) == nullptr) top.push_back(start);
  }
  for (pObject* object : g.objects) {
    if (IsSpectralHost(object)) hosts.push_back(object);
  }
  std::sort(hosts.begin(), hosts.end(),
            [](pObject* a, pObject* b) { return a->GetID() < b->GetID(); });
  for (pObject* host : hosts) {
    GraphState::spectralDomain d;
    d.host = host;
    std::vector<pObject*> starts;
    for (pObject* start : g.startPoints) {
      if (domainOf(start) == host) starts.push_back(start);
    }
    walk(starts, softEdges{}, d.renderOrder);
    for (pObject* object : g.objects) {
      if (domainOf(object) != host) continue;
      d.objects.push_back(object);
      if (strcmp(object->Type(), YSE::OBJ::D_FFTIN) == 0) d.inputs.push_back(object);
      if (strcmp(object->Type(), YSE::OBJ::D_FFTOUT) == 0) d.outputs.push_back(object);
    }
    const auto byId = [](pObject* a, pObject* b) { return a->GetID() < b->GetID(); };
    std::sort(d.inputs.begin(), d.inputs.end(), byId);
    std::sort(d.outputs.begin(), d.outputs.end(), byId);
    BuildSpectralStages(g, d, follows);
    g.spectral.push_back(std::move(d));
  }

  // Each voice of each ~poly (issue #1040), from its own start points, like
  // a ~pfft subpatch. Named signal pairs are not ordered inside one either.
  for (GraphState::polyDomain& d : g.poly) {
    for (GraphState::polyVoiceDomain& voice : d.voices) {
      std::vector<pObject*> starts;
      for (pObject* start : g.startPoints) {
        if (domainOf(start) == voice.root) starts.push_back(start);
      }
      walk(starts, softEdges{}, voice.renderOrder);
    }
  }

  // The order without soft edges, which also says which objects run at all.
  walk(top, softEdges{}, g.renderOrder);

  // The named pairs among the objects that run. A ~send that never runs has
  // nothing to order a receive after.
  struct pair {
    pObject* sender;
    pObject* receiver;
  };
  std::vector<pObject*> senders;
  std::vector<pObject*> receivers;
  for (const GraphState::renderStep& step : g.renderOrder) {
    bool sends = false;
    if (SignalBusName(step.object, sends) != nullptr) {
      (sends ? senders : receivers).push_back(step.object);
    }
  }
  std::vector<pair> pairs;
  for (pObject* sender : senders) {
    bool sends = true;
    const std::string* name = SignalBusName(sender, sends);
    for (pObject* receiver : receivers) {
      if (*SignalBusName(receiver, sends) == *name) pairs.push_back({sender, receiver});
    }
  }
  if (pairs.empty()) return;
  std::sort(pairs.begin(), pairs.end(), [](const pair& a, const pair& b) {
    if (a.sender->GetID() != b.sender->GetID()) return a.sender->GetID() < b.sender->GetID();
    return a.receiver->GetID() < b.receiver->GetID();
  });
  softEdges soft;
  for (const pair& p : pairs) {
    if (!Reaches(p.receiver, p.sender, soft)) soft[p.sender].push_back(p.receiver);
  }
  if (soft.empty()) return;
  g.renderOrder.clear();
  walk(top, soft, g.renderOrder);
}

void patcherImplementation::BuildSpectralStages(
    GraphState& g, GraphState::spectralDomain& d,
    const std::function<bool(const pObject*, const PATCHER::inlet*)>& follows) {
  // Cut a ~pfft subpatch's render into stages (issue #1280); see
  // GraphState::spectralDomain. Control thread, under mtx.
  //
  // The walk's order is topological: every object comes after all its
  // sources. So one pass over it settles each object's stage (a start point
  // 0, else the largest stage its sources put out in), and the steps of each
  // stage keep the walk's order: first the emit steps of the frame-wide
  // objects of the stage before, which are start points, then the stage's
  // own objects. A cord whose source puts out in an earlier stage than its
  // target runs in is carried (spectralCarry).
  const auto wide = [](const pObject* object) { return object->SpectralFrameWide(); };
  std::unordered_map<const pObject*, std::uint32_t> stage;
  stage.reserve(d.renderOrder.size());
  for (const GraphState::renderStep& step : d.renderOrder) {
    stage.emplace(step.object, 0U);
  }
  // The stage an object's cords deliver in.
  const auto putsOut = [&](const pObject* object) {
    return stage[object] + (wide(object) ? 1U : 0U);
  };
  std::uint32_t last = 0;
  for (const GraphState::renderStep& step : d.renderOrder) {
    pObject* object = step.object;
    last = std::max(last, putsOut(object));
    for (int i = 0; i < object->NumOutputs(); i++) {
      const PATCHER::outlet* out = object->GetOutlet(i);
      if (!SignalCord(out)) continue;
      for (const PATCHER::inlet* in : out->Targets()) {
        if (!follows(object, in)) continue;
        auto it = stage.find(in->Owner());
        if (it != stage.end()) it->second = std::max(it->second, putsOut(object));
      }
    }
  }
  if (last == 0) {
    // No frame-wide object: one stage, the walk as it is.
    d.stageEnds.assign(1, static_cast<std::uint32_t>(d.renderOrder.size()));
    d.outputStages.assign(d.outputs.size(), 0U);
    return;
  }

  std::vector<GraphState::renderStep> staged;
  staged.reserve(d.renderOrder.size() * 2);
  for (std::uint32_t s = 0; s <= last; s++) {
    for (const GraphState::renderStep& step : d.renderOrder) {
      if (s > 0 && wide(step.object) && stage[step.object] == s - 1) {
        GraphState::renderStep emit = step;
        emit.startPoint = true;
        emit.emit = true;
        staged.push_back(emit);
      }
    }
    for (const GraphState::renderStep& step : d.renderOrder) {
      if (stage[step.object] == s) staged.push_back(step);
    }
    d.stageEnds.push_back(static_cast<std::uint32_t>(staged.size()));
  }
  d.renderOrder = std::move(staged);

  d.outputStages.reserve(d.outputs.size());
  for (pObject* object : d.outputs) {
    auto it = stage.find(object);
    d.outputStages.push_back(it == stage.end() ? 0U : it->second);
  }

  // The cords into a later stage than their source delivers in, in walk
  // order of the source, outlet by outlet, cord by cord.
  const UInt bins = static_cast<dPfft*>(d.host)->Bins();
  for (std::size_t k = 0; k < d.renderOrder.size(); k++) {
    const GraphState::renderStep& step = d.renderOrder[k];
    // One look per object: at its own step (the consume step of a
    // frame-wide one), not its emit step.
    if (step.emit) continue;
    pObject* object = step.object;
    const std::uint32_t from = putsOut(object);
    for (int i = 0; i < object->NumOutputs(); i++) {
      const PATCHER::outlet* out = object->GetOutlet(i);
      if (!SignalCord(out)) continue;
      const int id = out->GraphId();
      if (id < 0 || id >= static_cast<int>(g.outletTargets.size())) continue;
      for (PATCHER::inlet* in : out->Targets()) {
        if (!follows(object, in)) continue;
        auto it = stage.find(in->Owner());
        if (it == stage.end() || it->second <= from) continue;
        auto carry = std::make_shared<spectralCarry>(d.host, in, bins, it->second);
        auto& targets = g.outletTargets[id];
        auto at = std::find(targets.begin(), targets.end(), in);
        if (at == targets.end()) continue;
        *at = &carry->tap;
        d.carries.push_back(std::move(carry));
      }
    }
  }
  std::stable_sort(d.carries.begin(), d.carries.end(),
                   [](const std::shared_ptr<spectralCarry>& a,
                      const std::shared_ptr<spectralCarry>& b) { return a->stage < b->stage; });
}

void patcherImplementation::BuildMuteChains(GraphState& g) {
  // Each render step and ~dac gets the mute words of the subpatchers around
  // it, innermost first (issue #1137), so the render tests a few atomics
  // instead of walking the control-side containment. Control thread, under
  // mtx; a top-level object gets an empty slice and costs the render nothing.
  const auto chain = [&g](const pObject* object, std::uint32_t& begin, std::uint32_t& end) {
    begin = static_cast<std::uint32_t>(g.muteChain.size());
    for (pObject* c = object->Container(); c != nullptr; c = c->Container()) {
      if (IsSubpatcher(c)) g.muteChain.push_back(static_cast<gSubpatcher*>(c)->MuteWord());
      // A ~poly voice's root has the same two bits (issue #1040).
      if (IsVoiceRoot(c)) g.muteChain.push_back(static_cast<polyVoice*>(c)->MuteWord());
    }
    end = static_cast<std::uint32_t>(g.muteChain.size());
  };
  for (GraphState::renderStep& step : g.renderOrder) {
    chain(step.object, step.muteBegin, step.muteEnd);
  }
  // A ~pfft subpatch's steps likewise (issue #1041): a `patcher` inside the
  // subpatch mutes its contents in every pass.
  for (GraphState::spectralDomain& d : g.spectral) {
    for (GraphState::renderStep& step : d.renderOrder) {
      chain(step.object, step.muteBegin, step.muteEnd);
    }
  }
  // And each ~poly voice's (issue #1040).
  for (GraphState::polyDomain& d : g.poly) {
    for (GraphState::polyVoiceDomain& voice : d.voices) {
      for (GraphState::renderStep& step : voice.renderOrder) {
        chain(step.object, step.muteBegin, step.muteEnd);
      }
    }
  }
  g.dacMutes.resize(g.dacs.size());
  for (std::size_t d = 0; d < g.dacs.size(); d++) {
    chain(g.dacs[d], g.dacMutes[d].begin, g.dacMutes[d].end);
  }
}

void patcherImplementation::CollectTemplate(pObject* host, std::vector<pObject*>& out) const {
  // Caller holds mtx. Breadth-first from the ~poly, each container's direct
  // contents in storage-ID order, so the same contents always give the same
  // list (and the same copies, in the same order).
  out.clear();
  std::vector<pObject*> containers{host};
  std::vector<pObject*> inside;
  for (std::size_t next = 0; next < containers.size(); next++) {
    inside.clear();
    for (const auto& any : objects) {
      if (any.second->Container() == containers[next]) inside.push_back(any.second);
    }
    std::sort(inside.begin(), inside.end(),
              [](pObject* a, pObject* b) { return a->GetID() < b->GetID(); });
    for (pObject* object : inside) {
      out.push_back(object);
      if (IsContainer(object)) containers.push_back(object);
    }
  }
}

void patcherImplementation::CollectVoiceObjects(std::vector<pObject*>& out) const {
  for (const polyInstance& inst : polyInstances_) {
    for (const std::vector<pObject*>& voice : inst.copies) {
      out.insert(out.end(), voice.begin(), voice.end());
    }
  }
}

namespace {
  // What a ~poly's voices are copied from (issue #1040): for each object of
  // the template, its type, parameters, container and cords within the
  // template, by position in the list. Equal strings mean the copies made
  // last time are still copies of it. The voice count is not in it: a new
  // count adds or removes voices and keeps the rest (issue #1294).
  std::string PolyFingerprint(const pObject* host, const std::vector<pObject*>& tmpl) {
    std::unordered_map<const pObject*, std::size_t> position;
    position.reserve(tmpl.size());
    for (std::size_t i = 0; i < tmpl.size(); i++) {
      position.emplace(tmpl[i], i);
    }
    std::string text;
    for (pObject* object : tmpl) {
      text += object->Type();
      text += '\x1f';
      text += object->GetParams();
      text += '\x1f';
      auto container = position.find(object->Container());
      text += object->Container() == host || container == position.end()
                  ? std::string("-")
                  : std::to_string(container->second);
      for (int o = 0; o < object->NumOutputs(); o++) {
        const YSE::PATCHER::outlet* out = object->GetOutlet(o);
        if (out == nullptr) continue;
        for (YSE::PATCHER::inlet* in : out->Targets()) {
          auto target = position.find(in->Owner());
          if (target == position.end()) continue;
          text += '\x1f';
          text += std::to_string(o) + ">" + std::to_string(target->second) + "." +
                  std::to_string(in->GetPosition());
        }
      }
      text += '\n';
    }
    return text;
  }
} // namespace

void patcherImplementation::RetirePolyInstance(polyInstance& inst,
                                               std::vector<RetiredObject>& retiring) {
  // Unwired now, so the next snapshot names none of them; freed by the
  // reclaimer once no snapshot that did can still be read. No Teardown: a
  // rebuilt voice is replaced like an object a structural SetParams rebuilds.
  for (std::vector<pObject*>& voice : inst.copies) {
    for (pObject* object : voice) {
      object->UnwireFromPeers();
      LeaveBuses(object);
      retiring.push_back({object, 0, inst.idGen});
    }
  }
  for (pObject* root : inst.roots) {
    retiring.push_back({root, 0, inst.idGen});
  }
  inst.copies.clear();
  inst.roots.clear();
}

void patcherImplementation::TrimPolyInstance(polyInstance& inst, std::size_t voices,
                                             std::vector<RetiredObject>& retiring) {
  // The voices from `voices` on go as RetirePolyInstance's do (issue #1294).
  for (std::size_t v = voices; v < inst.copies.size(); v++) {
    for (pObject* object : inst.copies[v]) {
      object->UnwireFromPeers();
      LeaveBuses(object);
      retiring.push_back({object, 0, inst.idGen});
    }
  }
  for (std::size_t v = voices; v < inst.roots.size(); v++) {
    retiring.push_back({inst.roots[v], 0, inst.idGen});
  }
  if (inst.copies.size() > voices) inst.copies.resize(voices);
  if (inst.roots.size() > voices) inst.roots.resize(voices);
}

void patcherImplementation::BuildPolyInstanceUnlocked(polyInstance& inst,
                                                      const std::vector<pObject*>& tmpl,
                                                      int voices) {
  // Caller holds mtx. Each copy is made the way a load makes an object —
  // created from the registry, given the template's parameters and saved
  // state, parented, numbered — then wired to the other copies of its voice
  // the way the template is wired. Nothing is published yet. Voices the
  // instance already has are kept: only the ones after them are made.
  auto* host = static_cast<dPoly*>(inst.host);
  std::unordered_map<const pObject*, pObject*> copyOf;
  copyOf.reserve(tmpl.size());
  for (int v = static_cast<int>(inst.roots.size()); v < voices; v++) {
    auto* root = new polyVoice(host, v + 1);
    root->SetParent(this);
    inst.roots.push_back(root);
    inst.copies.emplace_back();
    std::vector<pObject*>& copies = inst.copies.back();
    copies.reserve(tmpl.size());
    copyOf.clear();
    for (pObject* object : tmpl) {
      std::unique_ptr<pObject> staged(NewObjectUnlocked(object->Type()));
      if (staged == nullptr) continue;
      try {
        staged->SetParams(object->GetParams());
      } catch (...) {
        continue;
      }
      pObject* copy = staged.release();
      // The template's number, so the copies sort where it would (the
      // emitters' flush order); copies are never saved or looked up by it.
      copy->SetStorageID(static_cast<int>(object->GetID()));
      copy->StartAs(object->StartsAs());
      copy->ShareLoadSends(object->LoadSends());
      copy->SetParent(this);
      nlohmann::json state;
      if (object->DumpState(state) && !state.is_null()) copy->RestoreState(state);
      auto container = copyOf.find(object->Container());
      copy->SetContainer(container != copyOf.end() ? container->second : root);
      AssignGraphIds(copy);
      copyOf.emplace(object, copy);
      copies.push_back(copy);
    }
    for (pObject* object : tmpl) {
      auto from = copyOf.find(object);
      if (from == copyOf.end()) continue;
      for (int o = 0; o < object->NumOutputs(); o++) {
        const PATCHER::outlet* out = object->GetOutlet(o);
        PATCHER::outlet* copyOut = from->second->GetOutlet(o);
        if (out == nullptr || copyOut == nullptr) continue;
        for (PATCHER::inlet* in : out->Targets()) {
          auto to = copyOf.find(in->Owner());
          if (to == copyOf.end()) continue;
          const int pin = in->GetPosition();
          PATCHER::inlet* copyIn = to->second->GetInlet(pin);
          if (copyIn == nullptr) continue;
          if (to->second->ConnectInlet(copyOut, pin)) from->second->ConnectOutlet(copyIn, o);
        }
      }
    }
    for (pObject* copy : copies) {
      copy->JoinVoice(root);
    }
    createdVoiceObjects_.insert(createdVoiceObjects_.end(), copies.begin(), copies.end());
  }
}

void patcherImplementation::SyncPolyVoicesUnlocked(std::vector<RetiredObject>& retiring) {
  // Caller holds mtx (issue #1040). Linear in the objects inside the ~poly
  // objects, on the control thread beside a graph rebuild that is linear
  // anyway; the copies are rebuilt only when their ~poly or what it holds
  // changed.
  createdVoiceObjects_.clear();
  std::vector<pObject*> hosts;
  for (const auto& any : objects) {
    if (IsPolyHost(any.second)) hosts.push_back(any.second);
  }
  if (hosts.empty() && polyInstances_.empty()) return;
  std::sort(hosts.begin(), hosts.end(),
            [](pObject* a, pObject* b) { return a->GetID() < b->GetID(); });

  std::uint64_t generation = 0;
  {
    std::scoped_lock rlk(reclaimMtx_);
    generation = idGeneration_;
  }
  std::vector<polyInstance> kept;
  std::vector<pObject*> tmpl;
  for (pObject* host : hosts) {
    CollectTemplate(host, tmpl);
    auto* poly = static_cast<dPoly*>(host);
    const int voices = poly->WantedVoices();
    std::string fingerprint = PolyFingerprint(host, tmpl);
    auto it = std::find_if(polyInstances_.begin(), polyInstances_.end(),
                           [host](const polyInstance& inst) { return inst.host == host; });
    if (it != polyInstances_.end() && it->fingerprint == fingerprint && it->idGen == generation) {
      // The same contents. A new voice count (the `voices` message, issue
      // #1294) removes voices from the end or adds new ones after the
      // others; the voices that stay are untouched, running state and all.
      const int had = static_cast<int>(it->roots.size());
      if (voices < had) {
        TrimPolyInstance(*it, static_cast<std::size_t>(voices), retiring);
      } else if (voices > had) {
        poly->ClearVoices(had, voices);
        BuildPolyInstanceUnlocked(*it, tmpl, voices);
      }
      kept.push_back(std::move(*it));
      polyInstances_.erase(it);
      continue;
    }
    // A rebuilt voice keeps its mute, which is the ~poly's state, not the
    // copies'.
    std::vector<bool> muted(static_cast<std::size_t>(voices), false);
    if (it != polyInstances_.end()) {
      for (std::size_t v = 0; v < it->roots.size() && v < muted.size(); v++) {
        muted[v] = static_cast<polyVoice*>(it->roots[v])->Muted();
      }
      poly->ClearVoices(static_cast<int>(it->roots.size()), voices);
      RetirePolyInstance(*it, retiring);
      polyInstances_.erase(it);
    }
    polyInstance inst;
    inst.host = host;
    inst.fingerprint = std::move(fingerprint);
    inst.idGen = generation;
    BuildPolyInstanceUnlocked(inst, tmpl, voices);
    for (std::size_t v = 0; v < inst.roots.size(); v++) {
      static_cast<polyVoice*>(inst.roots[v])->SetMute(muted[v]);
    }
    kept.push_back(std::move(inst));
  }
  // Whatever is left belongs to a ~poly that is gone.
  for (polyInstance& gone : polyInstances_) {
    RetirePolyInstance(gone, retiring);
  }
  polyInstances_ = std::move(kept);
}

void patcherImplementation::RequestSignalBusSync() {
  // Any thread, the audio callback included: two atomic operations and a
  // wait-free push onto the background ring.
  if (shuttingDown_.load(std::memory_order_acquire)) return;
  if (signalBusSyncRequested_.exchange(true, std::memory_order_acq_rel)) return;
  INTERNAL::Global().addSlowJob(&signalBusJob_);
  // An inactive pool drops the job (after System::close()): let the next
  // request try again rather than wait forever on a flag nothing clears.
  if (!signalBusJob_.isQueued()) signalBusSyncRequested_.store(false, std::memory_order_release);
}

void patcherImplementation::SettleSignalBus() {
  signalBusJob_.join();
}

void patcherImplementation::RunSignalBusSync() {
  // Background pool. Cleared first: a request from here on queues the job
  // again, so a `set` stored after the walk below is never lost.
  signalBusSyncRequested_.store(false, std::memory_order_release);
  if (shuttingDown_.load(std::memory_order_acquire)) return;
  const std::scoped_lock lk(mtx);
  bool changed = false;
  std::vector<pObject*> all;
  all.reserve(objects.size());
  for (const auto& any : objects)
    all.push_back(any.second);
  CollectVoiceObjects(all);
  for (pObject* object : all) {
    if (strcmp(object->Type(), YSE::OBJ::D_SEND) == 0) {
      changed = static_cast<dSend*>(object)->ApplySet() || changed;
    } else if (strcmp(object->Type(), YSE::OBJ::D_RECEIVE) == 0) {
      changed = static_cast<dReceive*>(object)->ApplySet() || changed;
    }
  }
  // A ~poly's `voices` message (issue #1294) asks for this sync too: a count
  // that differs from the voices it has is a rebuild.
  for (const polyInstance& inst : polyInstances_) {
    if (static_cast<dPoly*>(inst.host)->WantedVoices() != static_cast<int>(inst.roots.size())) {
      changed = true;
    }
  }
  // A new name pairs other objects: order them (BuildRenderOrder).
  if (changed) RebuildAndPublish(false);
}

void patcherImplementation::RebuildAndPublish(bool edit) {
  // Every ~poly's voices copy its current contents (issue #1040) before the
  // graph that renders them is built.
  std::vector<RetiredObject> voicesRetiring;
  SyncPolyVoicesUnlocked(voicesRetiring);
  SyncParameters();
  GraphState* next = BuildGraph();
  // Only the control thread writes active_ (under mtx), so a relaxed load of
  // the prior pointer is fine; the audio thread reads it with acquire. The
  // store is seq_cst for the control-side pin (issue #963): see
  // graphReadScope's constructor for the ordering argument it completes.
  const GraphState* old = active_.load(std::memory_order_relaxed);
  active_.store(next, std::memory_order_seq_cst);
  // Each ~poly learns how many voices the graph now has (issue #1294), after
  // the publish: an allocator that grew before it could put a note in a
  // voice no snapshot renders yet.
  for (const polyInstance& inst : polyInstances_) {
    static_cast<dPoly*>(inst.host)->PublishVoices(static_cast<int>(inst.roots.size()));
  }
  // Every .r this publish is the first to hold, in the patch and in the voices
  // made above, now takes values from the named bus (issue #1512). Not before:
  // a delivery on the update thread would have run it half-wired, reading cords
  // this thread was still changing.
  // The copy of a synth voice hears the bus through its source (issue #1479),
  // which passes a value on by name. So of the .r objects with one name only the
  // first does that (issue #1480).
  if (!IsVoiceCopy()) {
    std::map<std::string, unsigned int> first;
    const auto receives = [](pObject* object) {
      return strcmp(object->Type(), OBJ::G_RECEIVE) == 0;
    };
    for (const auto& any : objects) {
      if (!receives(any.second)) continue;
      const unsigned int id = any.second->GetID();
      const auto [holder, isFirst] = first.emplace(any.second->DataName(), id);
      if (!isFirst) holder->second = std::min(holder->second, id);
    }
    for (const auto& any : objects) {
      if (receives(any.second)) {
        static_cast<gReceive*>(any.second)
            ->PassOn(first[any.second->DataName()] == any.second->GetID());
      }
      JoinBus(any.second);
    }
    for (pObject* copy : createdVoiceObjects_)
      JoinBus(copy);
  }
  SyncParameterBus();
  takesResults_.store(!next->resultPollers.empty(), std::memory_order_relaxed);
  // System::update() asks these for results and for messages that wait. It gets to a voice
  // through its source.
  if (!(next->resultPollers.empty() && next->storeObjects.empty()) && !IsVoiceCopy())
    voiceSource::List(voices_);
  if (old != nullptr) {
    std::scoped_lock lk(reclaimMtx_);
    retiredGraphs_.emplace_back(old, audioBlock_.load(std::memory_order_acquire));
  }
  if (!voicesRetiring.empty()) {
    // Tagged after the publish that dropped them, as DeleteObject tags its
    // objects, so no retired graph outlives a copy it points into.
    std::scoped_lock lk(reclaimMtx_);
    const std::uint64_t at = audioBlock_.load(std::memory_order_acquire);
    for (RetiredObject& r : voicesRetiring) {
      r.epoch = at;
      retiredObjects_.push_back(r);
    }
  }
  ScheduleReclaim();
  if (!edit) return;
  if (const std::shared_ptr<voiceSource> voices = Forward()) voices->Edited();
}

// ─── parameters (issue #1495) ─────────────────────────────────────────────────

std::shared_ptr<parameterCell> patcherImplementation::ParameterCell(const std::string& name) {
  parameterEntry& entry = parameters_[name];
  if (entry.cell == nullptr) entry.cell = std::make_shared<parameterCell>();
  return entry.cell;
}

void patcherImplementation::SyncParameters() {
  std::vector<parameterObject*> all;
  for (const auto& any : objects) {
    parameterObject* object = AsParameter(any.second);
    if (object != nullptr && !object->DataName().empty()) all.push_back(object);
  }
  parameterList_.clear();
  if (all.empty() && parameters_.empty()) return;
  std::sort(all.begin(), all.end(),
            [](parameterObject* a, parameterObject* b) { return a->GetID() < b->GetID(); });

  std::map<std::string, const parameterDeclaration*> declared;
  for (auto& [name, entry] : parameters_)
    entry.used = false;
  for (parameterObject* object : all) {
    const std::string& name = object->DataName();
    parameters_[name].used = true;
    const parameterDeclaration& d = object->Declaration();
    if (!d.valid) continue;
    const auto [first, isFirst] = declared.emplace(name, &d);
    if (!isFirst) {
      object->DeclaredBy(*first->second);
      continue;
    }
    object->Cell().Declare(d);
    parameterList_.push_back({name, d.defaultValue, d.minimum, d.maximum, d.unit});
  }
  for (auto& [name, entry] : parameters_) {
    if (declared.find(name) == declared.end()) entry.cell->Undeclare();
  }
}

void patcherImplementation::SyncParameterBus() {
  for (auto it = parameters_.begin(); it != parameters_.end();) {
    if (it->second.used) {
      if (it->second.bus == 0) SubscribeParameter(it->first, it->second);
      ++it;
      continue;
    }
    // The objects that had it hold their share of the cell until they are freed.
    UnsubscribeParameter(it->second);
    it = parameters_.erase(it);
  }
}

void patcherImplementation::SubscribeParameter(const std::string& name, parameterEntry& entry) {
  // No bus outside an engine session: see gReceive::subscribeFromParent. Nor in
  // the copy of a synth voice (issue #1479).
  if (!INTERNAL::Global().isActive() || IsVoiceCopy()) return;
  // Not its own .s and .forward, whose value came through PassData already
  // (issue #943). Any bus thread: it writes the cell, and the next block sends.
  // The voices made from this patcher have cells of their own (issue #1480).
  // Weak: a delivery that outlasts the patcher keeps nothing of theirs.
  entry.bus = INTERNAL::Bus().subscribe(
      ScopedAddress(name),
      [cell = entry.cell, name,
       voices = std::weak_ptr<voiceSource>(voices_)](const INTERNAL::BusValue& v) {
        voiceMessage message = voiceMessage::To(voiceMessage::Target::Parameter, name);
        if (!message.Take(v)) return;
        const auto source = voices.lock();
        {
          const voiceSource::causing by(source != nullptr ? source->Number(message).cause
                                                          : voiceSource::Cause());
          ApplyToParameter(*cell, message);
        }
        if (source != nullptr) {
          // After the cell was written: a copy that is being made reads it, or is
          // in line for this already.
          source->Post(std::move(message));
          source->Flush();
        }
      },
      busOrigin_);
}

void patcherImplementation::UnsubscribeParameter(parameterEntry& entry) {
  if (entry.bus == 0) return;
  if (INTERNAL::Global().isActive()) INTERNAL::Bus().unsubscribe(entry.bus);
  entry.bus = 0;
}

void patcherImplementation::ApplyToParameter(parameterCell& cell, const voiceMessage& message) {
  switch (message.value) {
  case voiceMessage::Value::Bang:
    ApplyToParameter(cell, ValueKind::Bang, 0, 0.f, nullptr, 0);
    break;
  case voiceMessage::Value::Int:
    ApplyToParameter(cell, ValueKind::Int, message.number, 0.f, nullptr, 0);
    break;
  case voiceMessage::Value::Float:
    ApplyToParameter(cell, ValueKind::Float, 0, message.real, nullptr, 0);
    break;
  case voiceMessage::Value::List:
    ApplyToParameter(cell, ValueKind::List, 0, 0.f, message.text.c_str(), message.text.size());
    break;
  }
}

void patcherImplementation::ApplyToParameter(parameterCell& cell, ValueKind kind, int intVal,
                                             float floatVal, const char* listVal,
                                             std::size_t listLength) {
  switch (kind) {
  case ValueKind::Bang:
    cell.Touch();
    break;
  case ValueKind::Int:
    cell.Set(static_cast<float>(intVal));
    break;
  case ValueKind::Float:
    cell.Set(floatVal);
    break;
  case ValueKind::List: {
    float number = 0.f;
    if (ReadNumericToken(listVal, listLength, number)) cell.Set(number);
    break;
  }
  }
}

bool patcherImplementation::DispatchToParameter(const GraphState* g, ValueKind kind, const char* to,
                                                int intVal, float floatVal,
                                                const std::string& listVal, YSE::THREAD thread) {
  for (parameterObject* object : g->parameters) {
    if (object->DataName() != to) continue;
    parameterCell& cell = object->Cell();
    if (!cell.Declared()) return false;
    ApplyToParameter(cell, kind, intVal, floatVal, listVal.c_str(), listVal.size());
    SendParameter(cell, thread);
    return true;
  }
  return false;
}

bool patcherImplementation::SendParameter(const parameterCell& cell, YSE::THREAD thread) {
  // Or the control thread that delivers for it (issue #1480).
  if (tRenderingPatcher != this && tLandingPatcher != this) return false;
  const GraphState* g = tRenderingPatcher == this
                            ? currentBlockGraph_.load(std::memory_order_acquire)
                            : tControlGraph;
  if (g == nullptr) return false;
  for (parameterObject* object : g->parameters) {
    if (&object->Cell() == &cell) object->SendIfNew(thread);
  }
  return true;
}

unsigned int patcherImplementation::Parameters() {
  const std::scoped_lock lk(mtx);
  return static_cast<unsigned int>(parameterList_.size());
}

bool patcherImplementation::GetParameterInfo(unsigned int index, patcherParameter& info) {
  const std::scoped_lock lk(mtx);
  if (index >= parameterList_.size()) return false;
  info = parameterList_[index];
  return true;
}

bool patcherImplementation::SetParameter(const std::string& name, float value) {
  std::shared_ptr<voiceSource> voices;
  voiceMessage message = voiceMessage::To(voiceMessage::Target::Parameter, name).With(value);
  voiceSource::numbered from{0, voiceSource::Cause()};
  {
    const std::scoped_lock lk(mtx);
    const auto it = parameters_.find(name);
    if (it == parameters_.end()) return false;
    voices = Forward();
    if (voices != nullptr) from = voices->Number(message);
    const voiceSource::causing by(from.cause);
    if (!it->second.cell->Set(value)) return false;
    // The last value set is the last one for the voices too (issue #1480).
    if (voices != nullptr) voices->Post(std::move(message));
  }
  // They leave a store with a name to this patcher (issue #1577), so it does not
  // wait for a block that may never come.
  if (voices != nullptr) voices->Apply(from, [this] { Settle(); });
  return true;
}

bool patcherImplementation::GetParameter(const std::string& name, float& value) {
  const std::scoped_lock lk(mtx);
  const auto it = parameters_.find(name);
  if (it == parameters_.end() || !it->second.cell->Declared()) return false;
  value = it->second.cell->Load().value;
  return true;
}

void patcherImplementation::ScheduleReclaim() {
  if (shuttingDown_.load(std::memory_order_acquire)) return;
  // One queued pass is enough: it clears the flag before it looks, so it sees
  // everything retired before this request. A set flag with no job behind it is
  // one a pool shutdown dropped.
  if (reclaimRequested_.exchange(true, std::memory_order_acq_rel) && reclaimJob_.isQueued()) return;
  // A background job: never runs inline on the caller and never blocks the audio
  // thread. If the pool is inactive the job is simply not queued; the retire
  // lists then wait for the next edit or for the destructor's FreeAllRetired.
  INTERNAL::Global().addSlowJob(&reclaimJob_);
}

void patcherImplementation::WakeReclaim() {
  // The caller has just given up its renderScope or pin, seq_cst; a pass sets
  // the flag, seq_cst, before it looks for either. So one of the two sees the
  // other, and nothing is left behind unasked for. One load when nothing waits.
  if (!reclaimWaiting_.load(std::memory_order_seq_cst)) return;
  if (reclaimWaiting_.exchange(false, std::memory_order_acq_rel)) ScheduleReclaim();
}

bool patcherImplementation::ReclaimElapsed() {
  // A snapshot retired at block C is safe to free once the audio thread has
  // started at least two later blocks: the last block that could still hold it
  // finished its render before block C+2's counter bump, which this pass's
  // acquire load of audioBlock_ synchronizes-with. Free graphs before the
  // objects they point into.
  //
  // With no renderScope open it is safe at once (issue #1426), by
  // graphReadScope's argument: the publish that retired it happens-before the
  // load of rendering_ here. A scope opened after that load therefore reads
  // active_ after the publish in the single seq_cst order, and so never gets
  // the retired snapshot; one opened before it has closed, and its decrement
  // puts everything it read before this load.
  //
  // A control-side pin (issue #961's objectPin, #963's graphReadScope) holds
  // everything back. An objectPin holder may be using an object it found live
  // under mtx and that has been retired since: the pin was taken before that
  // lookup, the lookup came before the retirement (both under mtx), and the
  // retirement before this pass (reclaimMtx_). A control-thread send may be
  // walking a snapshot retired since it was loaded, and the objects it names:
  // see graphReadScope's constructor for why this load sees that pin. Either
  // way the load sees the pin — or a later count, which is 0 only once every
  // such pin has been released.
  //
  // So with a pin held there is nothing to look for, and the lists are left alone
  // (issue #1663). A pin can stay held through many passes, as every block that
  // ends asks for one: a send may be waiting for the patcher's mtx. The lists
  // only grow then, and walking them each time, with the lock an edit or a rename
  // needs to retire more, kept a control thread waiting for minutes.
  const auto pinned = [this] {
    return (objectPins_.load(std::memory_order_seq_cst) & kPinMask) != 0;
  };
  const auto pending = [this] {
    return !retiredGraphs_.empty() || !retiredObjects_.empty() || !retiredStores_.empty();
  };
  if (pinned()) return pending();
  const bool idle = rendering_.load(std::memory_order_seq_cst) == 0;
  const std::uint64_t now = audioBlock_.load(std::memory_order_acquire);
  // An object that goes below can still have a timer running: a .clocker has no
  // Teardown, and neither a rebuilt .preset nor a ~poly voice gets one. Its
  // destructor would wait for a tick, and a .preset's can be in a host callback
  // that waits for this pool (issue #1525). So stop the timers first, without
  // waiting. Nothing starts one again: no block and, with no pin held, no send
  // can reach these objects any more. Then look again: a tick that was running
  // holds a pin, and the last pin to go asks for the next pass.
  for (const RetiredObject& r : retiredObjects_) {
    if (idle || now >= r.epoch + 2) r.object->StopTimer();
  }
  if (pinned()) return pending();
  for (std::size_t i = 0; i < retiredGraphs_.size();) {
    if (idle || now >= retiredGraphs_[i].second + 2) {
      delete retiredGraphs_[i].first;
      retiredGraphs_.erase(retiredGraphs_.begin() + i);
    } else {
      ++i;
    }
  }
  for (std::size_t i = 0; i < retiredObjects_.size();) {
    if (idle || now >= retiredObjects_[i].epoch + 2) {
      // No live or retired snapshot can still index this object's ids now, so
      // hand them back to the free-list for reuse before freeing it (issue #364).
      RecycleObjectIds(retiredObjects_[i].object, retiredObjects_[i].idGen);
      delete retiredObjects_[i].object;
      retiredObjects_.erase(retiredObjects_.begin() + i);
    } else {
      ++i;
    }
  }
  // Shared stores a rename let go of (issue #1427). Both arguments above hold
  // with the object's storeBinding in the place of active_: its swap comes
  // before the push here, and every message loads it seq_cst, inside a block or
  // under a pin. They are in the order of their block, so look no further than the
  // first that has to stay: one rename lets go of a store per object, and while a
  // block or a pin holds them there can be thousands.
  const auto keep =
      std::find_if(retiredStores_.begin(), retiredStores_.end(),
                   [idle, now](const auto& retired) { return !idle && now < retired.second + 2; });
  retiredStores_.erase(retiredStores_.begin(), keep);
  return pending();
}

void patcherImplementation::RetireStoreMemory(std::shared_ptr<const void> memory) {
  {
    std::scoped_lock lk(reclaimMtx_);
    retiredStores_.emplace_back(std::move(memory), audioBlock_.load(std::memory_order_acquire));
  }
  ScheduleReclaim();
}

void YSE::PATCHER::RetireStore(pObject* parent, std::shared_ptr<const void> memory) {
  if (parent == nullptr) return;
  static_cast<patcherImplementation*>(parent)->RetireStoreMemory(std::move(memory));
}

const storeUser* YSE::PATCHER::UserOf(pObject* parent) {
  if (parent == nullptr) return nullptr;
  return &static_cast<patcherImplementation*>(parent)->Voices()->StoreUser();
}

void YSE::PATCHER::AwaitStoreTurn() {
  INTERNAL::renderScheduler::awaitTurn();
}

void patcherImplementation::RunReclaimPass() {
  // Before anything else: a request from here on queues another pass.
  reclaimRequested_.exchange(false, std::memory_order_acq_rel);
  std::scoped_lock lk(reclaimMtx_);
  // Before the pass looks for a block or a pin (see WakeReclaim).
  reclaimWaiting_.store(true, std::memory_order_seq_cst);
  if (!ReclaimElapsed()) reclaimWaiting_.store(false, std::memory_order_relaxed);
}

void patcherImplementation::FreeAllRetired() {
  // Graphs first — they hold inlet* pointers into the objects.
  for (std::size_t i = 0; i < retiredGraphs_.size(); i++) {
    delete retiredGraphs_[i].first;
  }
  retiredGraphs_.clear();
  const GraphState* g = active_.exchange(nullptr, std::memory_order_acq_rel);
  delete g;
  for (std::size_t i = 0; i < retiredObjects_.size(); i++) {
    delete retiredObjects_[i].object;
  }
  retiredObjects_.clear();
  retiredStores_.clear();
}
