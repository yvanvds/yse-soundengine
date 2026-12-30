/*
  ==============================================================================

    channelManager.cpp
    Created: 1 Feb 2014 2:43:30pm
    Author:  yvan

  ==============================================================================
*/

#include <algorithm>
#include <iterator>
#include <memory>
#include <thread>
#include "../internalHeaders.h"
#include "../synth/sampleStream.h"

namespace {
  // Keeps the audio thread away from what a layout change exchanges. Waits for a
  // change that is under way.
  class layoutHold {
  public:
    explicit layoutHold(std::atomic<bool>& busy) : busy(busy) {
      while (busy.exchange(true))
        std::this_thread::yield();
    }
    ~layoutHold() {
      busy = false;
    }
    layoutHold(const layoutHold&) = delete;
    layoutHold& operator=(const layoutHold&) = delete;

  private:
    std::atomic<bool>& busy;
  };
} // namespace

YSE::CHANNEL::managerObject& YSE::CHANNEL::Manager() {
  static managerObject m;
  return m;
}

YSE::CHANNEL::managerObject::managerObject() : mgrSetup(this), mgrDelete(this) {}

YSE::CHANNEL::managerObject::~managerObject() noexcept {
  try {
    // wait for jobs to finish
    mgrSetup.join();
    mgrDelete.join();

    // drain any pointers still queued by the main thread; they reference impls
    // owned by `implementations` and will be freed when that list is cleared.
    implementationObject* drained;
    while (toLoadInbox.try_pop(drained)) {
      (void)drained;
    }

    // remove all objects that are still in memory
    toLoad.clear();
    inUse.clear();
    returns.clear();
    {
      std::scoped_lock lk(returnGraphMutex);
      returnNodes.clear();
      returnEdges.clear();
      returnGenPosted.clear();
    }
    {
      std::scoped_lock lk(hostParentsMutex);
      hostParents.clear();
    }
    implementations.clear();
    layout.store(&noLayout);
    {
      std::scoped_lock lk(layoutMutex);
      layouts.clear();
    }
  } catch (...) {
    INTERNAL::EmitNoThrow(E_ERROR, "CHANNEL::Manager destructor swallowed exception");
  }
}

void YSE::CHANNEL::managerObject::update() {
  // master channel is not in inUse list
  DEVICE::Manager().getMaster().sync();

  ///////////////////////////////////////////
  // drain the main→audio inbox of newly-set-up impls
  ///////////////////////////////////////////
  {
    implementationObject* p;
    while (toLoadInbox.try_pop(p))
      toLoad.push_front(p);
  }

  ///////////////////////////////////////////
  // check if there are implementations that need setup
  ///////////////////////////////////////////
  // An offline render waits for the setup, as in SOUND::managerObject::update()
  // (issue #1680).
  const bool offline = SYNTH::sampleStreamer::rendersOffline();
  if (!toLoad.empty() && (offline || !mgrSetup.isQueued())) {
    toLoad.remove_if(implementationObject::canBeRemovedFromLoading);
    INTERNAL::Global().addSlowJob(&mgrSetup);
    if (offline) mgrSetup.join();
  }

  // The job takes the request back when it runs, see managerJobs.hpp.
  if (runDelete && !mgrDelete.isQueued()) INTERNAL::Global().addSlowJob(&mgrDelete);

  ///////////////////////////////////////////
  // check if loaded implementations are ready
  //
  // When readyCheck succeeds we move the impl into inUse AND erase it from
  // toLoad in the same step. Deferring the toLoad-erasure to the next tick's
  // remove_if creates a use-after-free window: within this same update tick
  // the impl can subsequently transition through OBJECT_RELEASE→OBJECT_DELETE
  // in the inUse iteration below, runDelete is set, deleteJob is enqueued,
  // the slow-pool frees the impl, and the next remove_if call dereferences
  // the freed pointer (ASan-confirmed).
  ///////////////////////////////////////////
  {
    for (auto c = toLoad.front(); c.valid();) {
      implementationObject* ptr = c.get();
      if (ptr->readyCheck()) {
        // Unlink from toLoad before linking into inUse: both share the impl's
        // single `_mgrNext` link (issue #194).
        c.erase();
        inUse.push_front(ptr);
        ptr->doThisWhenReady();
      } else {
        c.next();
      }
    }
  }

  ///////////////////////////////////////////
  // sync implementations
  ///////////////////////////////////////////
  {
    bool moves = false; // whether a move waits for another one
    for (auto c = inUse.front(); c.valid();) {
      implementationObject* ptr = c.get();
      ptr->sync();
      if (ptr->isWaitingForParent()) moves = true;
      if (ptr->getStatus() == OBJECT_RELEASE) {
        c.erase();
        // Audio-thread-side disconnect: sync() has moved the sounds and
        // subchannels to the parent. Remove this channel from
        // parent->children BEFORE marking OBJECT_DELETE. The slow-pool's
        // deleteJob filters on OBJECT_DELETE so by the time it can free this
        // impl, the audio-thread-iterated lists no longer reference it.
        if (ptr->parent != nullptr &&
            ptr->connectedToParent.load(
                std::memory_order_acquire)) { // NOSONAR S8417: intentional acquire — pairs with
                                              // release in implementationObject ctor handshake
          ptr->parent->disconnect(ptr);
          ptr->connectedToParent.store(
              false, std::memory_order_release); // NOSONAR S8417: intentional release — publishes
                                                 // audio-thread disconnect before slow-pool delete
        }
        // sync() has also severed every send this impl participates in (both
        // directions) and unlinked a return from the `returns` list, so no live
        // send slot dereferences the freed impl (issue #165 §9).
        // Detach the global reverb if it sits on this channel, so a channel
        // created later at the same address does not inherit it (issue #1341).
        REVERB::Manager().channelReleased(ptr);
        ptr->setStatus(OBJECT_DELETE);
        runDelete = true;
        continue; // c already refers to the successor after erase()
      }
      c.next();
    }

    // Each round makes at least one move, or is the last. trySetHostParent() let no
    // loop pass, so what still waits then is for a message that came after the
    // sync() above (issue #1658), or for a new channel that is still prepared (issue
    // #1661). It is for a later update.
    while (moves) {
      moves = false;
      for (auto c = inUse.front(); c.valid(); c.next())
        if (c.get()->goToNextParent()) moves = true;
    }
  }

  ///////////////////////////////////////////
  // re-shape voice slices by measured cost (issue #861)
  //
  // Here, on a control tick between blocks, like every other membership
  // change: never inside a block, and never on a block without a tick, so a
  // render with no control work pending keeps its slice layout.
  ///////////////////////////////////////////
  if (getSlicePolicy() == slicePolicy::byCost) {
    const float target = sliceTargetCost();
    DEVICE::Manager().getMaster().rebalanceSlices(target);
    for (auto c = inUse.front(); c.valid(); c.next())
      c.get()->rebalanceSlices(target);
  }
}

YSE::CHANNEL::slicePolicy YSE::CHANNEL::managerObject::getSlicePolicy() const {
  const slicePolicy policy = slicing.load(std::memory_order_relaxed);
  if (policy != slicePolicy::automatic) return policy;
  return SYNTH::sampleStreamer::rendersOffline() ? slicePolicy::offline : slicePolicy::byCost;
}

YSE::CHANNEL::implementationObject*
YSE::CHANNEL::managerObject::addImplementation(YSE::channel* head) {
  std::scoped_lock lk(implementationsMutex);
  implementations.emplace_front(head);
  // Under the lock, like setChannelConf(): it sees this one, or this one sees
  // its count.
  implementations.front().insert.channels(getNumberOfOutputs());
  return &implementations.front();
}

bool YSE::CHANNEL::managerObject::trySetHostParent(implementationObject* impl,
                                                   implementationObject* parent) {
  std::scoped_lock lk(hostParentsMutex);
  for (implementationObject* p = parent; p != nullptr;) {
    if (p == impl) return false;
    const auto it = hostParents.find(p);
    p = it == hostParents.end() ? nullptr : it->second;
  }
  hostParents[impl] = parent;
  return true;
}

void YSE::CHANNEL::managerObject::releaseHostParent(implementationObject* impl) {
  std::scoped_lock lk(hostParentsMutex);
  const auto it = hostParents.find(impl);
  if (it == hostParents.end()) return;
  implementationObject* const parent = it->second;
  hostParents.erase(it);
  for (auto& [ch, above] : hostParents)
    if (above == impl) above = parent;
}

void YSE::CHANNEL::managerObject::setup(implementationObject* impl) {
  impl->setStatus(OBJECT_CREATED);
  // Hand off to the audio thread via the lock-free inbox.
  toLoadInbox.push(impl);
}

Bool YSE::CHANNEL::managerObject::empty() {
  // Audio-thread-only read set: `toLoad` and `inUse` are single-thread (audio)
  // by design, whereas `implementations` is mutated by the main thread
  // (addImplementation) and the slow-pool (deleteJob) under
  // implementationsMutex. Reading `implementations` here without that lock was
  // a latent #200-class race — no engine caller existed, but any future
  // audio-callback caller would have inherited it (issue #842). Mirrors
  // SOUND::managerObject::empty().
  return toLoad.empty() && inUse.empty();
}

void YSE::CHANNEL::managerObject::clearMeters() {
  // The master is not in inUse (see update()). Returns are, so they are
  // cleared with the rest.
  DEVICE::Manager().getMaster().clearMeters();
  for (auto c = inUse.front(); c.valid(); c.next())
    c.get()->clearMeters();
}

std::size_t YSE::CHANNEL::managerObject::implementationCount() {
  std::scoped_lock lk(implementationsMutex);
  return static_cast<std::size_t>(std::distance(implementations.begin(), implementations.end()));
}

void YSE::CHANNEL::managerObject::destroy() {
  // Runs from system::close() after both thread pools have been joined and the
  // audio device is closed, with Global().active already false, so nothing
  // else can touch these lists and the impl destructors take their inactive
  // path (no audio-thread parent disconnect). Mirrors
  // REVERB::Manager().destroy() (issue #132).

  // These are no-ops once the pools are down, but mirror the destructor's
  // contract that no setup/delete job is mid-flight before the lists are torn.
  mgrSetup.join();
  mgrDelete.join();

  // Drain the main->audio inbox; the pointers it holds reference impls owned
  // by `implementations` and would dangle once that list is cleared below.
  implementationObject* drained;
  while (toLoadInbox.try_pop(drained)) {
    (void)drained;
  }
  toLoad.clear();
  inUse.clear();
  returns.clear();
  {
    std::scoped_lock lk(returnGraphMutex);
    returnNodes.clear();
    returnEdges.clear();
    returnGenPosted.clear();
  }
  {
    std::scoped_lock lk(hostParentsMutex);
    hostParents.clear();
  }
  {
    std::scoped_lock lk(implementationsMutex);
    // Each impl destructor nulls its interface's pimpl, clearing the persistent
    // master/named channels so the next System::init() re-creates them cleanly.
    implementations.clear();
  }
  runDelete = false;
  // Every reader of the output layout is a pool job or the audio callback, and
  // both are down, so the layouts can go (issue #1222). initShared() sets one on
  // the next init.
  layout.store(&noLayout);
  layoutWaits.store(false);
  rendered = &noLayout;
  {
    std::scoped_lock lk(layoutMutex);
    layouts.clear();
  }
  // The render graph points into the impls just freed; forget it so the next
  // session rebuilds from its own master (issue #859).
  graphMaster = nullptr;
  DEVICE::Manager().setMaster(nullptr);
  INTERNAL::Global().renderer().markDirty();
}

YSE::channel& YSE::CHANNEL::managerObject::master() {
  return _master;
}

YSE::channel& YSE::CHANNEL::managerObject::FX() {
  return _fx;
}

YSE::channel& YSE::CHANNEL::managerObject::music() {
  return _music;
}

YSE::channel& YSE::CHANNEL::managerObject::ambient() {
  return _ambient;
}

YSE::channel& YSE::CHANNEL::managerObject::voice() {
  return _voice;
}

YSE::channel& YSE::CHANNEL::managerObject::gui() {
  return _gui;
}

UInt YSE::CHANNEL::managerObject::getNumberOfOutputs() {
  return static_cast<UInt>(getLayout().outputs.size());
}

// The index is checked against the layout that is read: setChannelConf() can
// publish a wider one since the caller asked for the number of outputs (issue
// #1222).
Flt YSE::CHANNEL::managerObject::getOutputAngle(UInt nr) {
  const auto& outputs = getLayout().outputs;
  return nr < outputs.size() ? outputs[nr].angle : 0.f;
}

Bool YSE::CHANNEL::managerObject::getOutputIsLFE(UInt nr) {
  const auto& outputs = getLayout().outputs;
  return nr < outputs.size() && outputs[nr].isLFE;
}

void YSE::CHANNEL::managerObject::setMaster(CHANNEL::implementationObject* impl) {
  impl->objectStatus = OBJECT_CREATED;
  impl->setup();
  DEVICE::Manager().setMaster(impl);
  INTERNAL::Global().renderer().markDirty(); // a new root for the render graph
}

void YSE::CHANNEL::managerObject::setChannelConf(CHANNEL_TYPE type, Int outputs) {
  const UInt count = outputs > 0 ? static_cast<UInt>(outputs) : 0u;
  const std::scoped_lock setting(layoutMutex);
  // The layout set before can still have to be taken, from what this changes.
  const layoutHold hold(layoutBusy);
  const outputLayout& l = layoutFor(type, count);

  REVERB::Manager().prepareOutputChannels(count);
  const std::scoped_lock lk(implementationsMutex);
  for (auto& impl : implementations) {
    // The insert chains get their channels here too (issue #1632).
    impl.insert.channels(count);
    impl.prepareLayout(l);
  }
  // There are no sounds while init() sets the first layout.
  if (INTERNAL::Global().isActive()) SOUND::Manager().prepareLayout(count);
  // A synth can be there: one from before init(), or from an earlier session.
  SYNTH::Manager().prepareLayout(l);
  layout.store(&l);
  layoutWaits.store(true);
}

const YSE::CHANNEL::outputLayout& YSE::CHANNEL::managerObject::layoutFor(CHANNEL_TYPE type,
                                                                         UInt count) {
  for (const auto& known : layouts)
    if (known->type == type && known->outputs.size() == count) return *known;
  auto fresh = std::make_unique<outputLayout>(type, count);
  applyPreset(*fresh, count);
  implementationObject::computeEffectiveSpeakerWeights(fresh->outputs);
  layouts.push_back(std::move(fresh));
  return *layouts.back();
}

Int YSE::CHANNEL::managerObject::outputsForLayout(CHANNEL_TYPE type, Int deviceOutputs) {
  // A device's output count is not always a set of speakers: ALSA's `default`
  // and `pipewire` PCMs on a PipeWire desktop advertise 128, a plugin ceiling.
  // Opening all of them rendered, metered and sent the mix into 126 outputs no
  // speaker uses (issue #1214).
  if (deviceOutputs <= 0) return 0;
  Int wanted = deviceOutputs;
  switch (type) {
  case CT_MONO:
    wanted = 1;
    break;
  case CT_STEREO:
    wanted = 2;
    break;
  case CT_QUAD:
    wanted = 4;
    break;
  case CT_51:
  case CT_51SIDE:
    wanted = 6;
    break;
  case CT_61:
    wanted = 7;
    break;
  case CT_71:
    wanted = 8;
    break;
  case CT_AUTO:
    // The counts setAuto() has a layout for keep every output; any other
    // count is placed as stereo, so only two outputs carry sound.
    switch (deviceOutputs) {
    case 1:
    case 2:
    case 4:
    case 6:
    case 7:
    case 8:
      break;
    default:
      wanted = 2;
      break;
    }
    break;
  case CT_CUSTOM:
  case CT_COUNT_:
    break;
  }
  return wanted < deviceOutputs ? wanted : deviceOutputs;
}

void YSE::CHANNEL::managerObject::changeChannelConf(implementationObject* master) {
  if (layoutBusy.exchange(true)) return;
  layoutWaits.store(false);
  rendered = layout.load();
  const UInt count = static_cast<UInt>(rendered->outputs.size());
  REVERB::Manager().setOutputChannels(static_cast<Int>(count));
  // The master is not in inUse (see update()). Returns are.
  if (master != nullptr) master->takeLayout(*rendered);
  for (auto i = inUse.begin(); i != inUse.end(); ++i)
    (*i)->takeLayout(*rendered);
  // Without a master there are no sounds: init().
  if (master != nullptr || INTERNAL::Global().isActive()) SOUND::Manager().takeLayout(count);
  SYNTH::Manager().takeLayout(*rendered);
  layoutBusy = false;
}

void YSE::CHANNEL::managerObject::applyPreset(outputLayout& l, UInt count) {
  // An output that the preset does not place, such as the LFE or one beyond the
  // layout, stays at 0° (issue #203).
  switch (l.type) {
  case CT_AUTO:
    setAuto(l, count);
    break;
  case CT_MONO:
    setMono(l, count);
    break;
  case CT_STEREO:
    setStereo(l, count);
    break;
  case CT_QUAD:
    setQuad(l, count);
    break;
  case CT_51:
    set51(l, count);
    break;
  case CT_51SIDE:
    set51Side(l, count);
    break;
  case CT_61:
    set61(l, count);
    break;
  case CT_71:
    set71(l, count);
    break;
  case CT_CUSTOM:
    break; // we've set number of outputs. CT_CUSTOM expects the positions will be
           // set later
  case CT_COUNT_:
    break; // sentinel, not a layout
  }
}

void YSE::CHANNEL::managerObject::setAuto(outputLayout& l, UInt count) {
  // `count` is the device's physical channel count. Map it onto the standard
  // layout with that many channels. The .1 layouts (6 = 5.1, 7 = 6.1, 8 = 7.1)
  // carry an LFE at the platform-standard index 3. Counts without a defined
  // channel order here (3, 5, >8) fall back to stereo rather than guessing a
  // speaker order (issue #203).
  switch (count) {
  case 1:
    setMono(l, count);
    break;
  case 2:
    setStereo(l, count);
    break;
  case 4:
    setQuad(l, count);
    break;
  case 6:
    set51(l, count);
    break;
  case 7:
    set61(l, count);
    break;
  case 8:
    set71(l, count);
    break;
  default:
    setStereo(l, count);
    break;
  }
}

void YSE::CHANNEL::managerObject::setAngle(outputLayout& l, UInt count, UInt idx, Flt degrees) {
  if (idx < count) {
    l.outputs[idx].angle = Pi / 180.0f * degrees;
  }
}

void YSE::CHANNEL::managerObject::setLFE(outputLayout& l, UInt count, UInt idx) {
  if (idx < count) {
    l.outputs[idx].isLFE = true;
  }
}

void YSE::CHANNEL::managerObject::setMono(outputLayout& l, UInt count) {
  setAngle(l, count, 0, 0.0f);
}

void YSE::CHANNEL::managerObject::setStereo(outputLayout& l, UInt count) {
  setAngle(l, count, 0, -90.0f);
  setAngle(l, count, 1, 90.0f);
}

void YSE::CHANNEL::managerObject::setQuad(outputLayout& l, UInt count) {
  setAngle(l, count, 0, -45.0f);
  setAngle(l, count, 1, 45.0f);
  setAngle(l, count, 2, -135.0f);
  setAngle(l, count, 3, 135.0f);
}

// 5.1 — platform channel order: FL FR FC LFE BL BR.
void YSE::CHANNEL::managerObject::set51(outputLayout& l, UInt count) {
  setAngle(l, count, 0, -45.0f); // front left
  setAngle(l, count, 1, 45.0f); // front right
  setAngle(l, count, 2, 0.0f); // front center
  setLFE(l, count, 3); // low-frequency effects
  setAngle(l, count, 4, -135.0f); // back left
  setAngle(l, count, 5, 135.0f); // back right
}

// 5.1 with side surrounds — FL FR FC LFE SL SR.
void YSE::CHANNEL::managerObject::set51Side(outputLayout& l, UInt count) {
  setAngle(l, count, 0, -45.0f); // front left
  setAngle(l, count, 1, 45.0f); // front right
  setAngle(l, count, 2, 0.0f); // front center
  setLFE(l, count, 3); // low-frequency effects
  setAngle(l, count, 4, -90.0f); // side left
  setAngle(l, count, 5, 90.0f); // side right
}

// 6.1 — platform channel order: FL FR FC LFE SL SR BC.
void YSE::CHANNEL::managerObject::set61(outputLayout& l, UInt count) {
  setAngle(l, count, 0, -45.0f); // front left
  setAngle(l, count, 1, 45.0f); // front right
  setAngle(l, count, 2, 0.0f); // front center
  setLFE(l, count, 3); // low-frequency effects
  setAngle(l, count, 4, -90.0f); // side left
  setAngle(l, count, 5, 90.0f); // side right
  setAngle(l, count, 6, 180.0f); // back center
}

// 7.1 — platform channel order: FL FR FC LFE BL BR SL SR.
void YSE::CHANNEL::managerObject::set71(outputLayout& l, UInt count) {
  setAngle(l, count, 0, -45.0f); // front left
  setAngle(l, count, 1, 45.0f); // front right
  setAngle(l, count, 2, 0.0f); // front center
  setLFE(l, count, 3); // low-frequency effects
  setAngle(l, count, 4, -135.0f); // back left
  setAngle(l, count, 5, 135.0f); // back right
  setAngle(l, count, 6, -90.0f); // side left
  setAngle(l, count, 7, 90.0f); // side right
}

/////////////////////////////////////////////////////
// Send / return buses (issue #165)
/////////////////////////////////////////////////////

void YSE::CHANNEL::managerObject::linkReturn(implementationObject* r) {
  returns.push_front(r);
  INTERNAL::Global().renderer().markDirty(); // the render graph lists returns
}

void YSE::CHANNEL::managerObject::unlinkReturn(implementationObject* r) {
  returns.remove(r);
  INTERNAL::Global().renderer().markDirty();
}

// ─── Render graph (issue #859) ───

void YSE::CHANNEL::managerObject::render(implementationObject& master) {
  INTERNAL::renderScheduler& scheduler = INTERNAL::Global().renderer();
  // Offline, what sounds share, such as a sample buffer, is the same in every
  // render (issue #1686). By the policy, so that a benchmark that pins that of a
  // device measures what a device does.
  scheduler.setTurns(getSlicePolicy() == slicePolicy::offline);
  // D1: the channel and return lists are audio-thread-owned and every
  // structural change to them marks the graph dirty, so the graph is rebuilt
  // here, in place, between blocks — never while a worker is inside one.
  if (scheduler.isDirty() || graphMaster != &master) buildRenderGraph(master, scheduler);
  scheduler.run(master.mix);
}

Int YSE::CHANNEL::managerObject::addChannelToGraph(implementationObject& ch,
                                                   INTERNAL::renderScheduler& scheduler) {
  // Pre-order: the channel's active voice slices (issue #860), then its
  // subtree. Consecutive slices land on consecutive workers' leaf lists. The
  // mix task waits for every slice and for every child's mix task.
  for (Int s = 0; s < ch.activeSlices; ++s) {
    scheduler.addLeaf(ch.slices[(std::size_t)s]);
  }
  Int deps = ch.activeSlices;
  for (auto i = ch.children.begin(); i != ch.children.end(); ++i) {
    scheduler.setDependencies((*i)->mix, addChannelToGraph(**i, scheduler));
    ++deps;
  }
  return deps;
}

void YSE::CHANNEL::managerObject::buildRenderGraph(implementationObject& master,
                                                   INTERNAL::renderScheduler& scheduler) {
  scheduler.beginBuild();
  const Int masterDeps = addChannelToGraph(master, scheduler);
  const Int masterChildren = masterDeps - master.activeSlices;

  // D4, coarse on purpose (returns are few): a return waits for every child of
  // the master — so, transitively, for every source channel, whose sends it
  // gathers — and for every lower-generation return, whose return->return
  // sends it gathers. The master waits for every return on top of its own leaf
  // and children. Generation by generation: the order in which they can run
  // (issue #1686).
  Int returnCount = 0;
  for (auto i = returns.begin(); i != returns.end(); ++i)
    ++returnCount;
  Int added = 0;
  for (Int generation = 0; added < returnCount; ++generation) {
    const Int lower = added;
    for (auto i = returns.begin(); i != returns.end(); ++i) {
      implementationObject* r = *i;
      if (r->generation != generation) continue;
      ++added;
      const Int deps = masterChildren + lower;
      // Nothing to wait for (a master without children, and generation 0): a
      // leaf, like any other dependency-free task.
      if (deps == 0)
        scheduler.addLeaf(r->mix);
      else
        scheduler.setDependencies(r->mix, deps);
    }
  }
  // Every one of the master's own voice slices arrives too — not just one: a
  // master with a second slice (#860; by cost much sooner since #861) would
  // otherwise run its mix before that slice had finished writing `out`.
  scheduler.setDependencies(master.mix, masterDeps + returnCount);

  scheduler.endBuild();
  graphMaster = &master;
}

void YSE::CHANNEL::managerObject::arriveFromMasterChild(INTERNAL::renderScheduler& scheduler) {
  // Returns whose last dependency this was run inline here, one after the
  // other (D2: continuations are never queued).
  for (auto i = returns.begin(); i != returns.end(); ++i) {
    scheduler.arrive((*i)->mix);
  }
}

void YSE::CHANNEL::managerObject::arriveFromReturn(implementationObject& r,
                                                   INTERNAL::renderScheduler& scheduler) {
  for (auto i = returns.begin(); i != returns.end(); ++i) {
    if ((*i)->generation > r.generation) scheduler.arrive((*i)->mix);
  }
  if (graphMaster != nullptr) scheduler.arrive(graphMaster->mix);
}

void YSE::CHANNEL::managerObject::sumReturnsInto(implementationObject& master) {
  // List order, fixed between wiring changes: the fold is bit-identical
  // whichever threads rendered the returns.
  for (auto i = returns.begin(); i != returns.end(); ++i) {
    const implementationObject* r = *i;
    const std::size_t n = std::min(master.out.size(), r->out.size());
    for (std::size_t c = 0; c < n; ++c) {
      master.out[c] += r->out[c];
    }
  }
}

// ─── Control-thread wiring graph ───

bool YSE::CHANNEL::managerObject::returnReachable(implementationObject* from,
                                                  implementationObject* to) {
  // Depth-first walk from `from` over return→return edges; true if `to` is
  // reachable. Bounded by the (small) number of returns. Control thread, under
  // returnGraphMutex.
  if (from == to) return true;
  std::vector<implementationObject*> stack;
  std::unordered_set<implementationObject*> seen;
  stack.push_back(from);
  seen.insert(from);
  while (!stack.empty()) {
    implementationObject* n = stack.back();
    stack.pop_back();
    auto it = returnEdges.find(n);
    if (it == returnEdges.end()) continue;
    for (auto& [edge, next] : it->second) {
      if (next == to) return true;
      if (seen.insert(next).second) stack.push_back(next);
    }
  }
  return false;
}

void YSE::CHANNEL::managerObject::recomputeAndPostGenerations() {
  // Longest-path layering over the return→return DAG (returns are few; a simple
  // relaxation to a fixpoint is ample). generation(n) = 0 for a return with no
  // incoming return→return edge, else 1 + max(generation(pred)).
  std::unordered_map<implementationObject*, Int> gen;
  gen.reserve(returnNodes.size());
  for (auto* n : returnNodes)
    gen[n] = 0;

  for (std::size_t pass = 0; pass < returnNodes.size(); ++pass) {
    bool changed = false;
    for (auto& [from, tos] : returnEdges) {
      if (returnNodes.find(from) == returnNodes.end()) continue;
      const Int gf = gen[from];
      for (auto& [edge, to] : tos) {
        if (returnNodes.find(to) == returnNodes.end()) continue;
        if (gen[to] < gf + 1) {
          gen[to] = gf + 1;
          changed = true;
        }
      }
    }
    if (!changed) break;
  }

  // Message only the returns whose generation actually changed — a single scalar
  // write applied in sync() on the audio thread.
  for (auto* n : returnNodes) {
    const Int g = gen[n];
    auto it = returnGenPosted.find(n);
    if (it == returnGenPosted.end() || it->second != g) {
      returnGenPosted[n] = g;
      messageObject m;
      m.ID = SET_GENERATION;
      m.uintValue = (UInt)g;
      n->sendMessage(m);
    }
  }
}

void YSE::CHANNEL::managerObject::registerReturnGraph(implementationObject* r) {
  std::scoped_lock lk(returnGraphMutex);
  returnNodes.insert(r);
  returnGenPosted[r] = 0; // matches the impl's default generation (0)
}

void YSE::CHANNEL::managerObject::unregisterReturnGraph(implementationObject* r) {
  std::scoped_lock lk(returnGraphMutex);
  returnNodes.erase(r);
  returnEdges.erase(r); // outgoing edges
  for (auto& [from, tos] : returnEdges) { // incoming edges
    for (auto it = tos.begin(); it != tos.end();)
      it = it->second == r ? tos.erase(it) : std::next(it);
  }
  returnGenPosted.erase(r);
  recomputeAndPostGenerations();
}

std::uint64_t YSE::CHANNEL::managerObject::tryAddReturnEdge(implementationObject* from,
                                                            implementationObject* to) {
  std::scoped_lock lk(returnGraphMutex);
  // Adding from→to closes a cycle iff `to` can already reach `from`.
  if (returnReachable(to, from)) return 0;
  const std::uint64_t edge = ++lastReturnEdge;
  returnEdges[from].emplace(edge, to);
  recomputeAndPostGenerations();
  return edge;
}

void YSE::CHANNEL::managerObject::removeReturnEdge(implementationObject* from, std::uint64_t edge) {
  std::scoped_lock lk(returnGraphMutex);
  auto it = returnEdges.find(from);
  if (it == returnEdges.end()) return;
  if (it->second.erase(edge) == 0) return;
  recomputeAndPostGenerations();
}

Int YSE::CHANNEL::managerObject::returnGenerationOf(implementationObject* r) {
  std::scoped_lock lk(returnGraphMutex);
  auto it = returnGenPosted.find(r);
  return it == returnGenPosted.end() ? -1 : it->second;
}
