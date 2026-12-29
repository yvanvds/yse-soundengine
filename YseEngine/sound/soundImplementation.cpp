/*
  ==============================================================================

    soundImplementation.cpp
    Created: 28 Jan 2014 11:50:52am
    Author:  yvan

  ==============================================================================
*/

#include "../internalHeaders.h"
#include "../utils/fileFunctions.hpp"
#include "../patcher/patcherImplementation.h"
#include "../dsp/panner.hpp"

#include <algorithm> // std::reverse / std::fill in fadeOutReleasedSource() (#1337)
#include <thread> // std::this_thread::yield in releaseBorrowedSource() (#1337)
#include <cmath> // std::cos / std::pow float overloads in the panner hot path (#214)

namespace {
  // Time constant (ms) over which the doppler playback-rate ratio is slewed in
  // dsp(). Long enough to iron out the stepwise, jittery update-tick target
  // into an audible glide, short enough that the pitch still tracks a fast
  // mover without lag. See issue #208.
  constexpr Int DOPPLER_SLEW_MS = 30;

  // Separator create() joins a relative sound name onto the working directory
  // with. The guard here read `__WINDOWS_` until #693 — one underscore short of
  // the `__WINDOWS__` defines.hpp defines, so it never fired and every platform
  // joined with "/". Spelled `YSE_WINDOWS` now, matching the identical prologue
  // in patcher/io/fileScheduler.cpp so a patch and a sound resolve the same
  // relative name to the same string. A `char` in this anonymous namespace, not
  // the file-scope `std::string` it was until #703: that one had external
  // linkage under the collision-prone name `delim`, and cost a heap allocation
  // before main to boot.
#ifdef YSE_WINDOWS
  constexpr char kPathDelim = '\\';
#else
  constexpr char kPathDelim = '/';
#endif
} // namespace

YSE::SOUND::implementationObject::implementationObject(sound* head)
  : _head_streaming(false),
    _head_length(0),
    _head_time(0.f),
    _head_status(SS_STOPPED),
    file(nullptr),
    gainDirty(true),
    bufferVolume(0),
    filePtr(0.f),
    newFilePos(0),
    currentFilePos(0),
    setFilePos(false),
    filePosAfterStop(false),
    headIntent(SI_NONE),
    restartPending(false),
    pos(0.0f),
    newPos(0.f),
    lastPos(0.f),
    velocityVec(0.f),
    horizFraction(1.f),
    dopplerRatio(1.f),
    pitch(1.f),
    size(1.0f),
    isVirtual(false),
    virtualFadeOut(false),
    setVolume(false),
    volumeValue(0),
    volumeTime(0),
    setFadeAndStop(false),
    fadeAndStopTime(0),
    stopAfterFade(false),
    currentVolume_dsp(0),
    looping(false),
    relative(false),
    doppler(true),
    occlusionActive(false),
    occlusion_dsp(0.f),
    spread(0),
    patcher(nullptr),
    source_dsp(nullptr),
    _setPostDSP(false),
    _postDspPtr(nullptr),
    post_dsp(nullptr),
    parent(nullptr),
    startOffset(0),
    stopOffset(0),
    streaming(false),
    head(head),
    objectStatus(OBJECT_CONSTRUCTED),
    preSpatialized(false) {
  fader.set(0.5f);
  dopplerSlew.set(1.f, 0); // no shift, else the sound starts from a standstill (issue #1548)

#if defined YSE_DEBUG
  // INTERNAL::Global().getLog().emit(E_SOUND_ADDED);
#endif
}

YSE::SOUND::implementationObject::~implementationObject() {
  // The primary disconnect path is on the audio thread, in
  // SOUND::Manager::update at the OBJECT_RELEASE→OBJECT_DELETE transition.
  // This guard ensures the slow-pool's destructor only touches
  // parent->sounds when no audio-thread disconnect has happened yet (i.e.
  // setup-failure path: impls that died before doThisWhenReady ever ran).
  // In that case `connectedToParent` is false and parent->sounds doesn't
  // contain us — the slow-pool just skips the disconnect entirely.
  //
  // The isActive() gate handles engine teardown (issue #298): a sound impl
  // that never drained to OBJECT_DELETE before System::close() lingers in
  // SOUND::Manager's `implementations` list with connectedToParent still set.
  // close() sets Global().active=false and then CHANNEL::Manager().destroy()
  // frees the parent channel impls, so `parent` is already dangling by the
  // time this runs — whether at close() or, worse, during static destruction
  // of the Meyers-singleton managers (CHANNEL::Manager may be destroyed before
  // SOUND::Manager). Touching parent->sounds then is a use-after-free. When the
  // engine is inactive the whole graph is being torn down, so parent->sounds
  // membership no longer matters — skip the disconnect. Mirrors the identical
  // guard in ~CHANNEL::implementationObject.
  if (INTERNAL::Global().isActive() && parent != nullptr &&
      connectedToParent.load(
          std::memory_order_acquire)) { // NOSONAR S8417: intentional acquire — pairs with release
                                        // in doThisWhenReady() / Manager::update() handshake
    parent->disconnect(this);
  }
  if (file != nullptr) {
    if (streaming) {
      // Streaming impls own their soundFile outright — it is allocated with
      // `new` in create() and never registered with the shared-file manager,
      // so nothing else will ever free it. Delete it exactly once here (issue
      // #218). This destructor runs on the slow-pool deleteJob
      // (managerDeleteJob::run erasing from the implementations list), never
      // the audio thread — which is the only place blocking is allowed,
      // because ~soundFile join()s an in-flight back-buffer refill before
      // freeing its handle/buffers (constraint from #185).
      delete file;
      file = nullptr;
    } else {
      // Other files are shared and reference-counted by the manager; just drop
      // our client reference so the GC can reclaim it once idle.
      file->release(this);
    }
  }
  // Teardown-only fallback (issue #838): on the normal delete path the
  // update/audio thread already severed the DSP back-reference and nulled
  // post_dsp at the OBJECT_RELEASE→OBJECT_DELETE transition in
  // SOUND::Manager::syncAndReleaseInUse(), precisely so this destructor —
  // which runs on the slow pool — never touches dspObject::calledfrom
  // concurrently with an addDSP() on the audio thread. post_dsp can still be
  // non-null here only when the engine is shutting down (impls reclaimed by
  // System::close()/static destruction with the audio thread stopped), where
  // no concurrent addDSP() exists. The ownership guard mirrors the
  // audio-thread detach: only clear the back-reference while it still points
  // at our own slot. Once ~sound() released the plugin (issue #1340) it already
  // severed the back-reference, and the plugin may be gone: leave it alone.
  if (!sourceReleased()) severPostDspBackReference();
  // Only at engine teardown, on the host's thread, can the interface still be
  // attached: the delete job leaves such an impl alone (issue #1565).
  if (sound* h = head.load(
          std::memory_order_acquire)) { // NOSONAR S8417: intentional acquire — snapshot head,
                                        // paired with release stores from removeInterface()
    h->pimpl = nullptr;
  }

  // patcher is set only by a create() whose Mount() succeeded. One exchange
  // decides who deletes the graph (issue #1359): here when the host's patcher
  // is already gone, else the host when it destroys the patcher. While a send is
  // still inside the graph it is neither, but the last pin (issue #1513).
  if (patcher != nullptr && patcher->ReleaseFromSound()) delete patcher;
}

///
bool YSE::SOUND::implementationObject::create(const std::string& fileName, channel* ch, Bool loop,
                                              Flt volume, Bool streaming) {
  parent = ch->pimpl;
  looping = loop;
  fader.set(volume);
  playerType = PT_FILE;
  this->streaming = streaming;
  _head_streaming = streaming;

  std::string fullName;
  if (!IO().getActive()) {
    if (IsPathAbsolute(fileName)) {
      fullName = fileName;
    } else {
      fullName = GetCurrentWorkingDirectory() + kPathDelim + fileName;
    }

    if (!FileExists(fullName)) {
      INTERNAL::LogImpl().emit(E_FILE_ERROR, "file not found for " + fullName);
      goto release;
    }
  } else {
    fullName = fileName;
    if (!INTERNAL::customFileReader::FileExists(fileName.c_str())) {
      INTERNAL::LogImpl().emit(E_FILE_ERROR, "file not found for " + fileName);
      goto release;
    }
  }

  if (!streaming) {
    file = SOUND::Manager().addFile(fullName);
    status_dsp = SS_STOPPED;
    status_upd = SS_STOPPED;

    if (file == nullptr) {
      goto release;
    } else {
      file->attach(this);
      objectStatus = OBJECT_CREATED;
      return true;
    }
  } else {
    // streams have their own soundfile
    streaming = true;
    status_dsp = SS_STOPPED;
    status_upd = SS_STOPPED;

    file = new INTERNAL::soundFile(fullName);

    if (file->create(true)) {
      // Do NOT size the output off file->channels() here. create(true) only
      // *schedules* the open on the slow pool (Global().addSlowJob); it is
      // soundFile::loadStreaming() that assigns the channel count, and it
      // publishes it with the release store to `state`. Reading it on this
      // thread is a data race against that write (issue #819), and the value is
      // wrong anyway: the loader has all but certainly not run yet, so
      // channels() is still the constructor's 0 and filebuffer.resize(0) would
      // leave the sound with no output buffers at all — the failure mode #657
      // fixed for buffer-backed sources. setup() sizes the output once the file
      // reports READY.
      buffer = &filebuffer;
      return true;
    } else {
      delete file;
      file = nullptr;
      goto release;
    }
  }

release:
  head = nullptr;
  return false;
}

///
Bool YSE::SOUND::implementationObject::create(YSE::DSP::buffer& buffer, channel* ch, Bool loop,
                                              Flt volume) {
  parent = ch->pimpl;
  // The caller owns `buffer`: ~sound() must release it (issue #1337).
  borrowedSource = true;
  looping = loop;
  fader.set(volume);
  playerType = PT_FILE;

  status_dsp = SS_STOPPED;
  status_upd = SS_STOPPED;

  file = SOUND::Manager().addFile(&buffer);
  file->attach(this);
  if (file->create(false)) {
    filebuffer.resize(file->channels());
    this->buffer = &filebuffer;
    setup();
    return true;
  } else {
    delete file;
    file = nullptr;
    head = nullptr;
    return false;
  }
}

Bool YSE::SOUND::implementationObject::create(MULTICHANNELBUFFER& buffer, channel* ch, Bool loop,
                                              Flt volume) {
  parent = ch->pimpl;
  // The caller owns `buffer`: ~sound() must release it (issue #1337).
  borrowedSource = true;
  looping = loop;
  fader.set(volume);
  playerType = PT_FILE;

  status_dsp = SS_STOPPED;
  status_upd = SS_STOPPED;

  file = SOUND::Manager().addFile(&buffer);
  file->attach(this);
  if (file->create(false)) {
    filebuffer.resize(file->channels());
    this->buffer = &filebuffer;
    setup();
    return true;
  } else {
    delete file;
    file = nullptr;
    head = nullptr;
    return false;
  }
}

bool YSE::SOUND::implementationObject::create(DSP::dspSourceObject& ptr, channel* ch, Flt volume,
                                              bool preSpatialized) {
  parent = ch->pimpl;
  looping = false;
  fader.set(volume);
  playerType = PT_DSP;
  // Route 2: a synth's aggregate source already produced a device-width,
  // per-voice-panned bed — play it straight through instead of re-panning it
  // (issue #169). Read once per block in toChannels().
  this->preSpatialized = preSpatialized;

  status_dsp = SS_STOPPED;
  status_upd = SS_STOPPED;

  source_dsp.store(
      &ptr, std::memory_order_release); // NOSONAR S8417: intentional release — publishes dsp source
                                        // pointer to audio thread's acquire load in dsp()
  buffer = &ptr.samples;
  return true;
}

bool YSE::SOUND::implementationObject::create(PATCHER::patcherImplementation* ptr, channel* ch,
                                              float volume) {
  // Enforce one-patcher-per-sound (issue #287). A patcher already owned by a
  // sound must not back a second one: two sounds sharing a patcher would call
  // Calculate() concurrently on two render threads, corrupting the graph state
  // and breaking the #227 epoch-reclaim proof (use-after-free / heap
  // corruption). Refuse rather than let user API misuse become a crash. A null
  // impl (patcher never create()-d) is rejected here too, before the
  // Mount() that would otherwise dereference it. Mount() checks and claims the
  // patcher in one step (issue #1359), and nothing after it can fail, so a
  // refused create() never holds a claim.
  if (ptr == nullptr || !ptr->Mount()) {
    INTERNAL::LogImpl().emit(
        E_ERROR, "sound: patcher is already controlled by another sound (one patcher per sound)");
    return false;
  }

  parent = ch->pimpl;
  looping = false;
  fader.set(volume);
  playerType = PT_PATCHER;

  status_dsp = SS_STOPPED;
  status_upd = SS_STOPPED;

  patcher = ptr;
  buffer = &patcher->output;
  return true;
}
/*bool YSE::SOUND::implementationObject::create(SYNTH::implementationObject * ptr, channel * ch, Flt
volume) { parent = ch->pimpl; looping = false; fader.set(volume); status_dsp = SS_STOPPED;
  status_upd = SS_STOPPED;

  synth = ptr;
  buffer = &ptr->samples;
  return true;
}*/

void YSE::SOUND::implementationObject::setup() {
  if (objectStatus == OBJECT_DELETE || objectStatus == OBJECT_DELETE_PENDING) return;

  if (objectStatus >= OBJECT_CREATED) {
    // interface might be deleted
    if (head.load() == nullptr) {
      // OBJECT_DELETE_PENDING (not OBJECT_DELETE) so the audio thread can
      // remove this impl from toLoad before the slow-pool's deleteJob is
      // allowed to free it. The audio thread promotes PENDING -> DELETE
      // after erasing from toLoad in soundManager::update().
      objectStatus = OBJECT_DELETE_PENDING;
      return;
    }
    // if object is ready and head is not null, just return
    if (objectStatus == OBJECT_READY) return;

    if (source_dsp.load(std::memory_order_acquire) != nullptr ||
        patcher !=
            nullptr) { // || synth != nullptr) { // NOSONAR S8417: intentional acquire — pairs with
                       // release in create() to safely observe published dsp source
      // dsp source sounds are a special case because there's no file involved.
      // resize() reads the size of a DSP source's `samples`: claim it, so a
      // caller that destroys the sound and then the source at once is never
      // read here (issue #1340). The impl is not rendered yet, so the claim
      // fails only once ~sound() has released the source.
      //
      // A failed claim does not make the impl deletable (issue #1364): the
      // release is the first step of removeInterface(), which then still reads
      // post_dsp and stores `head`. Parking OBJECT_DELETE_PENDING here let the
      // next update() promote the impl and the delete job free it while
      // ~sound() was inside those steps. Hand it back to OBJECT_CREATED
      // instead: the next setup job claims it again, and the head check above,
      // the only setup-failure exit for a destroyed interface, retires it once
      // removeInterface() has returned.
      const bool dspSource = playerType == PT_DSP;
      if (dspSource && !beginSourceRead()) {
        objectStatus = OBJECT_CREATED;
        return;
      }
      resize();
      UInt width = static_cast<UInt>(buffer->size());
      if (dspSource) endSourceRead();
      // A synth takes the width of the output layout in its first block.
      if (preSpatialized) width = std::max(width, CHANNEL::Manager().getNumberOfOutputs());
      insert.channels(width);
    } else if (file->getState() == INTERNAL::FILESTATE::READY) {
      // file is ready!
      //
      // Streaming sources go through this same gate (issue #819). They used to
      // have a branch above that skipped it — "streaming sounds do not have to
      // wait until loaded" — but a streaming file describes itself only once
      // soundFile::loadStreaming() has run on the slow pool: that is where the
      // channel count and the frame length are assigned, and the release store
      // to `state` is what publishes them. Reading them from this setup job
      // before READY raced that write, and returned the constructor's zeros, so
      // the sound was published with no output buffers and length 0 — and setup()
      // never runs again once readyCheck() promotes it to OBJECT_READY. Waiting
      // for READY costs a slow-pool tick (setup() falls through, readyCheck()
      // sends the impl back to OBJECT_CREATED and it is re-claimed next update),
      // exactly like a non-streaming file that is still loading.
      filebuffer.resize(file->channels());
      buffer = &filebuffer;
      _head_length = file->length();
      resize();
      insert.channels(static_cast<UInt>(filebuffer.size()));
    } else if (file->getState() == INTERNAL::FILESTATE::INVALID) {
      // Same toLoad-lifetime reasoning as the head==null branch above. The
      // interface is still attached: the delete job waits until it has let go
      // (issue #1565).
      objectStatus = OBJECT_DELETE_PENDING;
      return;
    }
  }
  objectStatus = OBJECT_SETUP;
}

void YSE::SOUND::implementationObject::resize() {
  const UInt numOutputs = CHANNEL::Manager().getNumberOfOutputs();
  lastGain.resize(numOutputs);
  for (UInt i = 0; i < lastGain.size(); i++) {
    lastGain[i].resize(buffer->size(), 0.0f);
  }
  // Pre-size the gain cache and pan scratch off the audio thread (issue #212):
  // the callback path only reads/cheap-writes these, never resizes them. Same
  // [output][source] shape as lastGain.
  finalGainCache.resize(numOutputs);
  for (UInt i = 0; i < finalGainCache.size(); i++) {
    finalGainCache[i].resize(buffer->size(), 0.0f);
  }
  initGainScratch.resize(numOutputs, 0.0f);
  // The speaker layout / channel count just changed, so any cached gains are
  // stale — force a recompute on the next toChannels().
  gainDirty = true;
}

Bool YSE::SOUND::implementationObject::readyCheck() {
  if (objectStatus == OBJECT_READY) {
    // this means we have done this check before and returned true back then.
    // the object is added to the list of inUse, but is probably not deleted just
    // yet. It will be deleted the next time the remove_if function runs (in objectManager)
    return false;
  }
  if (objectStatus == OBJECT_SETUP) {
    if (lastGain.size() == CHANNEL::Manager().getNumberOfOutputs()) {
      objectStatus = OBJECT_READY;
      return true;
    }
  }
  // if we get here, something was wrong. Re-run setup.
  objectStatus = OBJECT_CREATED;
  return false;
}

void YSE::SOUND::implementationObject::doThisWhenReady() {
  parent->connect(this);
  // Audio thread now owns the link into parent->sounds. Mark it so that the
  // audio thread's release path (in SOUND::Manager::update) knows it must
  // disconnect us before allowing the slow-pool deleteJob to free us.
  connectedToParent.store(
      true,
      std::memory_order_release); // NOSONAR S8417: intentional release — publishes audio-thread
                                  // connect to the dtor / Manager::update() acquire loads
}

void YSE::SOUND::implementationObject::sendMessage(const messageObject& message) {
#ifndef NDEBUG
  // Single-producer contract (issue #193): `messages` is an SPSC queue, so
  // every push must originate on the same control thread. The engine keeps
  // this true by deferring off-thread bus publishes (the gMetro timer thread,
  // a script thread) to the control thread in NamedBus::drainPending(). A
  // firing assert means an interface setter was driven concurrently from a
  // second thread — fix that caller rather than widening the queue.
  const std::thread::id caller = std::this_thread::get_id();
  if (!_producerThreadKnown) {
    _producerThread = caller;
    _producerThreadKnown = true;
  } else {
    assert(caller == _producerThread &&
           "sound message queue pushed from more than one thread (issue #193)");
  }
#endif
  messages.push(message);
}

void YSE::SOUND::implementationObject::sync() {
  // Snapshot head once so we can detect that ~sound() has run: removeInterface()
  // nulls `head` (release store) when the user object is destroyed, and this
  // acquire load observes that. We use the snapshot ONLY to branch on
  // destruction — sync() must never write through it. ~sound() can complete
  // (and the user-owned interface storage be reclaimed) at any point after the
  // load, so a store back through `h` would be a use-after-free (issue #191).
  // All values the interface reads back are published through impl-side atomics
  // (`_head_time`, `_head_status`, ...) that outlive the interface, never pushed
  // into the interface object.
  sound* h =
      head.load(std::memory_order_acquire); // NOSONAR S8417: intentional acquire — snapshot head
                                            // once to avoid race with ~sound()/removeInterface()
  if (h == nullptr) {
    objectStatus = OBJECT_DONE;

    // sound head is destructed, so stop and remove
    if (playerType == PT_DSP || playerType == PT_PATCHER) {
      objectStatus = OBJECT_RELEASE;
      return;
    }

    // Only a sound that was heard in the last block needs a fade-out. A paused
    // one was not, and neither was a stream that still waits for the data of a
    // play or a jump: release those at once (issue #1535). The insert of a
    // waiting stream can still have a tail, so that one does fade out.
    const Bool silent = status_dsp == SS_STOPPED || status_dsp == SS_PAUSED ||
                        (bufferVolume == 0 && post_dsp == nullptr);
    if (silent) {
      objectStatus = OBJECT_RELEASE;
    } else {
      status_dsp = SS_WANTSTOSTOP;
    }
    return;
  }

  messageObject message;
  while (messages.try_pop(message)) {
    parseMessage(message);
  }

  // sync dsp values
  currentVolume_upd = currentVolume_dsp;
  _head_time = currentFilePos;
  // NB: the actual playing volume is intentionally NOT pushed back into the
  // user-owned interface object here. Doing so (`h->_volume = ...`) raced
  // ~sound() and wrote freed memory (issue #191). `sound::volume()` returns
  // the last-set (clamped) value from its own cache, consistent with every
  // sibling getter (speed/spread/size/pos), none of which sync() writes to.
  status_upd = status_dsp;
  _head_status = status_upd;
}

void YSE::SOUND::implementationObject::parseMessage(const messageObject& message) {
  // get new values from head
  switch (message.ID) {
  case MESSAGE::POSITION: {
    pos.x = message.vecValue[0];
    pos.y = message.vecValue[1];
    pos.z = message.vecValue[2];
    break;
  }
  case MESSAGE::SPREAD: {
    spread = message.floatValue;
    break;
  }
  case MESSAGE::VOLUME_VALUE: {
    setVolume = true;
    volumeTime = 0.f; // assume zero, will be set by SM_VOLUME_TIME if needed
    volumeValue = message.floatValue;
    setFadeAndStop = false; // the volume came later, so it replaces the fade (#1529)
    break;
  }
  case MESSAGE::VOLUME_TIME: {
    volumeTime = static_cast<Flt>(message.uintValue);
    break;
  }
  case MESSAGE::SPEED: {
    pitch = message.floatValue;
    break;
  }
  case MESSAGE::SIZE: {
    size = message.floatValue;
    break;
  }
  case MESSAGE::LOOP: {
    looping = message.boolValue;
    break;
  }
  case MESSAGE::INTENT: {
    headIntent = message.intentValue;
    if (headIntent == SI_STOP) filePosAfterStop = false;
    // A restart begins at the start: only a position set after it counts (#1538).
    if (headIntent == SI_RESTART) {
      setFilePos = false;
      restartPending = true;
    }
    break;
  }
  case MESSAGE::OCCLUSION: {
    occlusionActive = message.boolValue;
    break;
  }
  case MESSAGE::OCCLUSION_VALUE: {
    // Result of the user occlusion callback, computed on the control thread in
    // SOUND::updateOcclusion() and already clamped to [0, 1] there (issue #209).
    occlusion_dsp = message.floatValue;
    break;
  }
  case MESSAGE::DSP: {
    // A null payload is the detach request, not a bug — see addDSP (#578).
    addDSP((DSP::dspObject*)message.ptrValue);
    break;
  }
  case MESSAGE::TIME: {
    if (playerType != PT_FILE) break; // no file, so no position (issue #1533)
    newFilePos = message.floatValue;
    setFilePos = true;
    filePosAfterStop = headIntent == SI_STOP || status_dsp == SS_WANTSTOSTOP || setFadeAndStop;
    break;
  }
  case MESSAGE::RELATIVE: {
    relative = message.boolValue;
    break;
  }
  case MESSAGE::DOPPLER: {
    doppler = message.boolValue;
    break;
  }
  case MESSAGE::PAN2D: {
    relative = message.boolValue;
    doppler = !message.boolValue;
    break;
  }
  case MESSAGE::FADE_AND_STOP: {
    fadeAndStopTime = static_cast<Flt>(message.uintValue);
    setFadeAndStop = true;
    filePosAfterStop = false;
    break;
  }
  case MESSAGE::MOVE: {
    channel* ptr = (channel*)message.ptrValue;
    if (ptr != nullptr) {
      ptr->pimpl->connect(this);
    }
    break;
  }
  }
}

void YSE::SOUND::implementationObject::update() {
  ///////////////////////////////////////////
  // set position and distance
  ///////////////////////////////////////////
  newPos = pos * INTERNAL::Settings().distanceFactor;

  // distance to listener
  if (relative) {
    distance = Dist(Pos(0), newPos);
  } else {
    distance = Dist(newPos, INTERNAL::ListenerImpl().newPos);
  }
  virtualDist = computeVirtualDist(distance, size, currentVolume_upd);

  ///////////////////////////////////////////
  // calculate doppler effect
  ///////////////////////////////////////////
  // Doppler is a frequency *ratio* applied multiplicatively to the playback
  // rate (see computeDopplerRatio / issue #208). update() computes the stepwise
  // target here; dsp() slews it at block rate so an uneven update tick can't
  // warble the pitch. A ratio of 1.0 means "no shift".
  Flt ratio = 1.0f;
  // Where a stopped sound is put is not a movement: it must not shift the start
  // of the sound (issue #1548).
  if (status_upd == SS_STOPPED) lastPos = newPos;
  if (doppler) {
    // A tick that measured no time (two updates inside one clock period) would
    // make this divide inf and NaN out a stationary source's velocity; the
    // helper holds the previous velocity for such a tick instead (issue #660).
    velocityVec = computeVelocity(newPos, lastPos, INTERNAL::Time().delta(), velocityVec);

    Pos listenerVelocity = INTERNAL::ListenerImpl().vel.load();

    if (!(velocityVec == Pos(0) && listenerVelocity == Pos(0))) {
      Pos dist = relative ? newPos : newPos - INTERNAL::ListenerImpl().newPos;
      ratio = computeDopplerRatio(velocityVec, listenerVelocity, dist,
                                  INTERNAL::Settings().dopplerScale);
    }
  }
  lastPos = newPos;
  dopplerRatio = ratio; // back to atomic; slewed in dsp()

  ///////////////////////////////////////////
  // calculate angle
  ///////////////////////////////////////////
  Pos dir = relative ? newPos : newPos - INTERNAL::ListenerImpl().newPos;
  // Only touch the listener's atomic forward vector in the world branch; the
  // relative branch ignores it (dir is already in the listener's frame).
  Pos listenerForward = relative ? Pos(0) : INTERNAL::ListenerImpl().forward.load();
  angle = computeSourceAngle(relative, dir, listenerForward); // back to atomic
  // The panner is horizontal-only (computeSourceAngle projects elevation out),
  // so near the zenith the azimuth becomes ill-conditioned and a flyover source
  // would sweep the full circle at full gain. Scale the pan directionality by
  // how horizontal the source is, so an overhead source blends toward
  // equal-power omni instead of sweeping (issue #210).
  horizFraction = computeHorizontalFraction(dir);

  // The pan inputs (angle / distance / spread / size / occlusion / horizFraction)
  // are only written here, once per update() tick. Mark the cached per-speaker
  // gain vectors stale so toChannels() recomputes them once for this tick rather
  // than every 128-sample block (issue #212).
  gainDirty = true;

  ///////////////////////////////////////////
  // sound occlusion (optional)
  ///////////////////////////////////////////
  // The user occlusion callback is NOT invoked here: update() runs on the audio
  // callback thread (deviceManager::doOnCallback -> SOUND::Manager().update()),
  // and user raycast code must never run there (issue #209). The callback now
  // runs on the control thread in SOUND::updateOcclusion() (driven by
  // System().update()); its clamped result arrives via the OCCLUSION_VALUE
  // message and is stored in occlusion_dsp, which dsp() applies as a gain duck.

  ///////////////////////////////////////////
  // dsp processing (optional)
  ///////////////////////////////////////////
  if (_setPostDSP) {
    addDSP(_postDspPtr.load());
    _setPostDSP = false;
  }

  ///////////////////////////////////////////
  // add to virtual sound calculator
  ///////////////////////////////////////////
  if (objectStatus < OBJECT_READY || status_upd == YSE::SS_STOPPED ||
      status_upd == YSE::SS_PAUSED) {
    return;
  }
  VirtualSoundFinder().add(virtualDist);
}

Bool YSE::SOUND::implementationObject::dsp() {
  stoppedThisBlock = false;
  endsThisBlock = false;
  jumpsThisBlock = false;
  const Bool rendered = dspFunc_render();
  heardLastBlock = rendered && !virtualFadeOut;
  // restart() and then pause(): only now, as the pause fades out where the sound
  // was. A position set since then stays for the next play (issue #1547). Other
  // sources cannot be rewound here: they hear of the restart when they play.
  if (restartPending && playerType == PT_FILE && status_dsp == SS_PAUSED) {
    restartPending = false;
    filePtr = 0.f;
    currentFilePos = 0.f;
    if (streaming) file->seek(0, looping);
  }
  // Only a synth has a pre-spatialized bed. Other sources are not told.
  if (stoppedThisBlock && !rendered && preSpatialized) {
    SOUND_STATUS stop = SS_WANTSTOSTOP;
    processUnheard(stop);
  }
  // A patcher sound renders its patcher exactly when this block returns true.
  // Any other way out (stopped, paused, virtual, faded out, being deleted)
  // ends the patcher's render run (issue #1414), so a live SetParams or
  // PassData lands at once while the sound is silent instead of waiting for it
  // to play again.
  // A no-op from the second such block on.
  if (!rendered && playerType == PT_PATCHER && patcher != nullptr) patcher->EndRun();
  return rendered;
}

void YSE::SOUND::implementationObject::processUnheard(SOUND_STATUS& intent) {
  if (!beginSourceRead()) return; // ~sound() released it
  DSP::dspSourceObject* src = source_dsp.load(
      std::memory_order_acquire); // NOSONAR S8417: intentional acquire — pairs with the release
                                  // store in create(), as in dspFunc_render()
  if (src != nullptr) src->process(intent);
  endSourceRead();
}

Bool YSE::SOUND::implementationObject::dspFunc_render() {
  if (objectStatus == OBJECT_DELETE) return false;
  // A file fades in as it is read, and a DSP source by itself. What their insert
  // still has of its tail does not, so with an insert the sound fades their first
  // block in (issue #1558). A synth and a patcher go on where they were, so theirs
  // always fades in (issue #1553). Not for a synth after a stop: it has no voices
  // left, and the attack of a new note must stay as it is, also when the tail of an
  // insert then starts with a step.
  const Bool silent = status_dsp == SS_STOPPED || status_dsp == SS_PAUSED;
  const Bool fadesIn = preSpatialized ? status_dsp == SS_PAUSED
                                      : silent && (playerType == PT_PATCHER || post_dsp != nullptr);
  ///////////////////////////////////////////
  // handle play status
  ///////////////////////////////////////////
  dspFunc_parseIntent();

  if (playerType == PT_PATCHER && status_dsp != SS_PLAYING) {
    switch (status_dsp) {
    case SS_STOPPED:
    case SS_PAUSED:
    case SS_PLAYING:
    case SS_PLAYING_FULL_VOLUME:
      break;
    case SS_WANTSTOPLAY:
      status_dsp = SS_PLAYING;
      break;
    case SS_WANTSTORESTART:
      status_dsp = SS_PLAYING;
      break;
    case SS_WANTSTOPAUSE:
      // If it is heard, it has a last block first, which fades out (#1550).
      if (!dspFunc_audible()) status_dsp = SS_PAUSED;
      break;
    case SS_WANTSTOSTOP:
      if (!dspFunc_audible()) status_dsp = SS_STOPPED;
      break;
    }
  }

  if (status_dsp == SS_STOPPED || status_dsp == SS_PAUSED) return false;

  // Before the check for room: a stop or a pause of a sound that is silent
  // already must not be heard, also when there is room again (issue #1532).
  if (isVirtual && (status_dsp == SS_WANTSTOSTOP || status_dsp == SS_WANTSTOPAUSE)) {
    dspFunc_endVirtual();
    return false;
  }

  ///////////////////////////////////////////
  // virtualization (issue #206)
  ///////////////////////////////////////////
  // A sound crossing the virtualization threshold must not be hard-muted
  // between two blocks (that steps its contribution to zero in one buffer — an
  // audible click). Instead it gets exactly one farewell block whose channel
  // gains are forced to 0, so the 50-sample ramp in dspFunc_calculateGain()
  // slides it down to silence. inRange() applies a hysteresis band around the
  // cutoff so a sound sitting on the boundary doesn't flutter real/virtual.
  if (parent->allowVirtual) {
    bool real = VirtualSoundFinder().inRange(virtualDist, /*wasReal=*/!isVirtual);
    virtualAction act = computeVirtualAction(real, isVirtual);
    isVirtual = act.nowVirtual;
    virtualFadeOut = act.fadeOut;
    if (!act.render) {
      // Nothing is rendered, but the sound's fade goes on (issue #1530).
      if (dspFunc_volume()) fader.skip();
      return false;
    }
  } else {
    isVirtual = false;
    virtualFadeOut = false;
  }

  ///////////////////////////////////////////
  // set volume at sound level
  ///////////////////////////////////////////
  if (!dspFunc_volume()) return false;

  // A file fades out over the blocks after a stop or a pause, and so can a DSP
  // source. A synth and a patcher do not: this block is their last (#1550).
  Bool fadesOut = false;
  if (preSpatialized || playerType == PT_PATCHER) {
    // A synth frees its voices when it hears of the stop.
    if (endsThisBlock) status_dsp = SS_WANTSTOSTOP;
    fadesOut = status_dsp == SS_WANTSTOSTOP || status_dsp == SS_WANTSTOPAUSE;
  }

  ///////////////////////////////////////////
  // set position
  ///////////////////////////////////////////
  // Not in the last block, which fades out where the sound is.
  if (!endsThisBlock) dspFunc_position();

  ///////////////////////////////////////////
  // fill buffer
  ///////////////////////////////////////////
  // Slew the doppler ratio toward its latest (stepwise) target at block rate so
  // the playback rate glides instead of stepping. Playback rate is the ratio
  // times the user pitch — doppler is multiplicative, never additive (#208).
  dopplerSlew.setIfNew(dopplerRatio, DOPPLER_SLEW_MS);
  dopplerSlew.update();
  Flt playbackRate = pitch * dopplerSlew();

  // The caller's objects this block calls into: a buffer read in place, a DSP
  // source, or a post-DSP insert. Claim them first, so ~sound() cannot return
  // while this block uses them (issues #1337, #1340). post_dsp only changes on
  // this thread, so reading it here is not a race.
  const Bool borrows = borrowedSource || playerType == PT_DSP || post_dsp != nullptr;
  if (borrows && !beginSourceRead()) {
    // ~sound() released them. A file sound fades out from the block it
    // rendered last, which already carries any insert's effect. A DSP source's
    // audio lives in the source, so there is nothing left to play.
    if (playerType != PT_FILE) {
      status_dsp = SS_STOPPED;
      return false;
    }
    fadeOutReleasedSource();
    currentFilePos = dspFunc_playhead();
    fader.update();
    return true;
  }

  DSP::dspSourceObject* src = source_dsp.load(
      std::memory_order_acquire); // NOSONAR S8417: intentional acquire — pairs with release in
                                  // create()/Manager::update() to read user-supplied dsp source
  if (playerType == PT_DSP && src != nullptr) {
    src->process(status_dsp);
  } else if (playerType == PT_PATCHER && patcher != nullptr) {

    patcher->Calculate(YSE::T_DSP);
  }
  // else if (synth != nullptr) {
  //   synth->process(status_dsp);
  // }
  else if (playerType == PT_FILE) {
    // A non-looping sound at the end of the file reports false here and stops
    // by itself through status_dsp.
    const SOUND_STATUS before = status_dsp;
    file->read(filebuffer, filePtr, STANDARD_BUFFERSIZE, playbackRate, looping, status_dsp,
               bufferVolume);
    if (jumpsThisBlock) {
      // Before the insert, so that its tail goes on over the jump.
      for (DSP::buffer& b : filebuffer)
        DSP::FastFadeOut(b, b.getLength());
      status_dsp = before; // also if the source ended in this block
      dspFunc_jump();
    }
  }

  // update file position for query by frontend
  currentFilePos = dspFunc_playhead();

  // update fader
  fader.update();
  // In the fader and after any insert, as in dspFunc_fadeOut().
  if (fadesIn) DSP::FastFadeIn(fader(), fader().getLength());
  // A file and a DSP source fade out before the insert, which can have a tail. When
  // the source is done, this is also the last block of the insert (issue #1554).
  if (post_dsp != nullptr && (status_dsp == SS_STOPPED || status_dsp == SS_PAUSED)) fadesOut = true;
  if (endsThisBlock) {
    dspFunc_end();
  } else if (fadesOut) {
    dspFunc_fadeOut();
    // A synth did this itself.
    if (playerType == PT_PATCHER)
      status_dsp = status_dsp == SS_WANTSTOPAUSE ? SS_PAUSED : SS_STOPPED;
  }

  ///////////////////////////////////////////
  // apply post dsp if needed
  ///////////////////////////////////////////
  if (post_dsp != nullptr) {
    DSP::dspObject* ptr = post_dsp;
    while (ptr) {
      if (!ptr->bypass()) ptr->process(*buffer);
      ptr = ptr->link();
    }
  }

  if (borrows) {
    // A DSP source's output is still in its `samples`, which toChannels()
    // reads next: hold the claim until then. Anything else is done with the
    // caller's objects here.
    if (playerType == PT_DSP) {
      sourceHeldForMix = true;
    } else {
      endSourceRead();
    }
  }
  return true;
}

Bool YSE::SOUND::implementationObject::dspFunc_volume() {
  if (setVolume) {
    fader.set(volumeValue, (Int)volumeTime);
    setVolume = false;
    stopAfterFade = false; // else a later fade to 0 would stop the sound
  }
  if (setFadeAndStop) {
    setFadeAndStop = false;
    if (fadeAndStopTime == 0 && dspFunc_audible()) {
      // No time to fade, but a cut is a click: one last block (issue #1541).
      stopAfterFade = false;
      currentVolume_dsp = fader.getValue();
      endsThisBlock = true;
      return true;
    }
    fader.set(0.f, (Int)fadeAndStopTime);
    stopAfterFade = true;
  }
  currentVolume_dsp = fader.getValue();

  if (stopAfterFade && currentVolume_dsp == 0) {
    stopAfterFade = false;
    status_dsp = SS_STOPPED;
    stoppedThisBlock = true;
    dspFunc_rewind();
    return false;
  }
  // The sound plays on, so a new position is for now and not for the next play.
  if (status_dsp != SS_WANTSTOSTOP) filePosAfterStop = false;
  return true;
}

Bool YSE::SOUND::implementationObject::dspFunc_audible() {
  // A file sound that has to start is silent, unless its insert has a tail.
  if (playerType == PT_FILE && bufferVolume == 0 && post_dsp == nullptr) return false;
  return heardLastBlock && fader.getValue() != 0;
}

void YSE::SOUND::implementationObject::dspFunc_fadeOut() {
  // The mix multiplies with the block of the fader, so the fade goes in there.
  // It works for every kind of source, also for one that cannot fade itself. The
  // volume stays: the next update() of the fader writes its whole block again.
  DSP::FastFadeOut(fader(), fader().getLength());
}

void YSE::SOUND::implementationObject::dspFunc_end() {
  dspFunc_fadeOut();
  fader.set(0.f); // the volume from here on; leaves the block as it is
  status_dsp = SS_STOPPED;
  dspFunc_rewind();
}

void YSE::SOUND::implementationObject::dspFunc_rewind() {
  restartPending = false;
  filePtr = 0.f;
  currentFilePos = 0.f;
  if (!filePosAfterStop) setFilePos = false;
  // As at the end of a stream: the slow pool reads the start for the next play,
  // and what was read before is dropped.
  if (streaming) file->seek(0, looping);
}

void YSE::SOUND::implementationObject::dspFunc_position() {
  // A position set after a stop() waits for the next play: the stop still fades
  // out where it is, and then rewinds. So does a pause() after a restart().
  if (!setFilePos || filePosAfterStop || restartPending) return;
  // To cut off what is heard is a click: this block fades out first (#1549).
  if (dspFunc_sourceHeard())
    jumpsThisBlock = true;
  else
    dspFunc_jump();
}

Bool YSE::SOUND::implementationObject::dspFunc_sourceHeard() const {
  return heardLastBlock && bufferVolume > 0;
}

void YSE::SOUND::implementationObject::dspFunc_jump() {
  setFilePos = false;
  Clamp(newFilePos, 0.f, static_cast<Flt>(file->length()));
  if (streaming) {
    // For a streaming sound filePtr is buffer-local (issue #185), so an
    // absolute frame index can't just be assigned to it. Arm an async seek:
    // the disk seek + re-prime from `newFilePos` runs on the slow pool (never
    // the audio thread), and filePtr resets to the start of the freshly primed
    // front buffer. _frontBufferBase is set to the target inside seek(). (#217)
    file->seek(static_cast<Long>(newFilePos), looping);
    filePtr = 0.f;
  } else {
    // Non-streaming: the whole file is resident, so filePtr is a valid
    // absolute index into the buffer.
    filePtr = newFilePos;
  }
  currentFilePos = dspFunc_playhead();
  // Silent now: a pause is done, and a sound that plays fades in.
  bufferVolume = 0.f;
  if (status_dsp == SS_WANTSTOPAUSE)
    status_dsp = SS_PAUSED;
  else if (status_dsp == SS_PLAYING_FULL_VOLUME)
    status_dsp = SS_PLAYING;
}

Flt YSE::SOUND::implementationObject::dspFunc_playhead() const {
  return streaming ? static_cast<Flt>(file->streamFrame(filePtr)) : filePtr;
}

void YSE::SOUND::implementationObject::dspFunc_endVirtual() {
  // What the last block of a sound that renders does, without the audio.
  if (!dspFunc_volume()) return; // its fade ended in this block
  fader.skip();
  const Bool pausing = status_dsp == SS_WANTSTOPAUSE;
  if (playerType == PT_DSP) {
    // A source hears of the stop or the pause once. It may need more blocks to
    // fade out, but nobody hears that fade.
    processUnheard(status_dsp);
    stoppedThisBlock = false; // dsp() must not tell a synth again
    if (status_dsp != SS_STOPPED && status_dsp != SS_PAUSED)
      status_dsp = pausing ? SS_PAUSED : SS_STOPPED;
    return;
  }
  if (pausing) {
    dspFunc_position();
    currentFilePos = dspFunc_playhead();
    status_dsp = SS_PAUSED;
  } else {
    dspFunc_rewind();
    status_dsp = SS_STOPPED;
  }
}

void YSE::SOUND::implementationObject::dspFunc_play() {
  if (restartPending && playerType != PT_FILE) {
    restartPending = false;
    status_dsp = SS_WANTSTORESTART;
    return;
  }
  // A file sound that is still heard, also while it fades out, goes on from the
  // level it has reached (issue #1540). A DSP source has a fade of its own.
  if (playerType == PT_FILE && status_dsp != SS_STOPPED && status_dsp != SS_PAUSED &&
      status_dsp != SS_WANTSTOPLAY) {
    status_dsp = SS_PLAYING;
  } else {
    // From silence. Set here and not only by the reader, which does not get to it
    // while a stream waits for its data: a stop() and a play() in that time must
    // not find the level of an earlier play.
    bufferVolume = 0.f;
    status_dsp = SS_WANTSTOPLAY;
  }
  if (restartPending) {
    // A jump to the start, or to a position set after the restart(). A file
    // sound never gets SS_WANTSTORESTART, which its reader does not know: it
    // would spin forever on the render thread (issue #577).
    restartPending = false;
    if (!setFilePos) {
      setFilePos = true;
      newFilePos = 0.f;
    }
    // Here and not in dspFunc_position(), which a virtual sound does not reach.
    if (!dspFunc_sourceHeard()) dspFunc_jump();
  }
}

void YSE::SOUND::implementationObject::dspFunc_parseIntent() {
  switch (headIntent) {
  case SI_RESTART: {
    dspFunc_play(); // restartPending is set
    break;
  }

  case SI_PLAY: {
    if (restartPending || (status_dsp != SS_PLAYING && status_dsp != SS_PLAYING_FULL_VOLUME)) {
      dspFunc_play();
    }
    break;
  }

  case SI_PAUSE: {
    if (status_dsp != SS_STOPPED && status_dsp != SS_PAUSED) {
      status_dsp = SS_WANTSTOPAUSE;
    } else if (status_dsp == SS_STOPPED) {
      restartPending = false; // at the start already
    }
    break;
  }

  case SI_STOP: {
    restartPending = false; // a stop rewinds
    if (!filePosAfterStop) setFilePos = false; // and drops a position set before it
    if (status_dsp != SS_STOPPED && status_dsp != SS_PAUSED) {
      status_dsp = SS_WANTSTOSTOP;
      stoppedThisBlock = true;
    } else if (status_dsp == SS_PAUSED) {
      status_dsp = SS_STOPPED;
      stoppedThisBlock = true;
      dspFunc_rewind();
    }
    break;
  }

  case SI_TOGGLE: {
    if (status_dsp == SS_PLAYING || status_dsp == SS_WANTSTOPLAY ||
        status_dsp == SS_PLAYING_FULL_VOLUME)
      status_dsp = SS_WANTSTOPAUSE;
    else
      dspFunc_play();
    break;
  }

  case SI_NONE:
    break;
  }

  headIntent = SI_NONE;
}

void YSE::SOUND::implementationObject::gainAccumulate(const Flt* src, const Flt* fader, Flt* dest,
                                                      UInt length, Flt& lastGain, Flt finalGain) {
  // Forwards to the single shared copy in DSP::panner (issue #169). The math was
  // lifted verbatim, so the mix stays bit-identical (#213); keeping this thin
  // forwarder preserves the public helper surface the tests exercise.
  DSP::panner::gainAccumulate(src, fader, dest, length, lastGain, finalGain);
}

void YSE::SOUND::implementationObject::computeFinalGains() {
#ifdef _MSC_VER
#pragma warning(disable : 4258)
#endif
  // Count the LFE outputs so the pan normalisation below runs over the real
  // (positional) speakers only. The .1 output receives no azimuth-panned
  // content — sounds are never panned into the subwoofer (issue #203).
  UInt lfeCount = 0;
  for (UInt i = 0; i < parent->outConf.size(); i++) {
    if (parent->outConf[i].isLFE) lfeCount++;
  }
  const UInt realSpeakers = (parent->out.size() > lfeCount)
                                ? static_cast<UInt>(parent->out.size()) - lfeCount
                                : static_cast<UInt>(parent->out.size());

  // The rolloff attenuation depends only on distance/size/rolloffScale, none of
  // which vary across source channels, so it is hoisted out of the x loop. This
  // yields the same value the old per-x computation did, bit-for-bit.
  Flt dist = distance - size;
  if (dist < 0) dist = 0;
  // std::pow with an Flt (float) exponent selects the single-precision overload;
  // the bare pow(...) would promote the args to double (#214). dist and
  // rolloffScale are both Flt, so this is a genuine powf, computed once per
  // update tick (this whole function only runs when gainDirty).
  Flt correctPower = 1 / std::pow(dist, (2 * INTERNAL::Settings().rolloffScale));
  if (correctPower > 1) correctPower = 1;

  // With the default spread == 0 every source channel maps to the identical
  // angle (spreadAdjust == 0 for all x), so the whole pan / normalisation /
  // rolloff derivation below yields a bit-identical gain column for every
  // source channel. Compute that column once and replicate it, instead of
  // redoing the cos / pow / sqrt work C times per update tick (issue #215). A
  // multichannel buffer with a non-zero spread still runs the full per-channel
  // loop. This dedups only the cached gains — toChannels()'s per-source-channel
  // mix pass and its separate lastGain ramp states are untouched (the further
  // pre-sum step interacts with mix-loop fusion and is out of scope, #213/#215).
  const UInt sourceChannels = static_cast<UInt>(buffer->size());
  const bool spreadCollapsed = (spread == 0.f) || (sourceChannels <= 1);
  // Guard the empty-buffer transient: with no source channels there is nothing
  // to compute, and finalGainCache columns are zero-length — the original
  // `x < buffer->size()` loop ran zero passes there, so the collapsed path must
  // too (a bare `1` would write finalGainCache[j][0] out of bounds).
  const UInt channelsToCompute = (spreadCollapsed && sourceChannels > 0) ? 1u : sourceChannels;

  for (UInt x = 0; x < channelsToCompute; x++) {
    // calculate spread value for multichannel sounds
    Flt spreadAdjust = 0;
    if (buffer->size() > 1)
      spreadAdjust = (((2 * Pi / buffer->size()) * x) + (Pi / buffer->size()) - Pi) * spread;

    // initial panning
    for (UInt i = 0; i < parent->outConf.size(); i++) {
      if (parent->outConf[i].isLFE) continue; // LFE is not azimuth-panned
      // horizFraction scales the cardioid's directionality (issue #210): a
      // source on the horizon (== 1) keeps the full (1 + cos)/2 pan, while a
      // near-zenith source (-> 0) collapses the cosine term, leaving a flat 0.5
      // for every speaker — an equal-power omni spread instead of a wild sweep.
      Flt initPan =
          (1 + horizFraction * std::cos(parent->outConf[i].angle - (angle + spreadAdjust))) * 0.5f;
      // The speaker-density term effective[i] depends only on the speaker
      // geometry, so it is precomputed once on layout change in
      // CHANNEL::implementationObject::computeEffectiveSpeakerWeights() instead
      // of being recomputed here per source channel per block (issue #211).
      // initial gain — kept in per-sound scratch, not the shared outConf (#212).
      initGainScratch[i] = initPan / parent->outConf[i].effective;
    }
    // emitted power
    Flt power = 0;
    for (UInt i = 0; i < parent->outConf.size(); i++) {
      if (parent->outConf[i].isLFE) continue;
      // Trivial squaring: g * g instead of a double pow(g, 2) (#214).
      power += initGainScratch[i] * initGainScratch[i];
    }

    // final gain assignment
    for (UInt j = 0; j < parent->out.size(); ++j) {
      if (parent->outConf[j].isLFE) continue; // leave the LFE buffer silent
      Flt ratio = computePanRatio(initGainScratch[j], power, realSpeakers);
      Flt finalGain = sqrt(correctPower * ratio);

      // add volume control now
      if (occlusionActive) finalGain *= 1 - occlusion_dsp;
      finalGainCache[j][x] = finalGain;
    }
  }

  // spread == 0 (or a mono source): column 0 holds the gains every source
  // channel shares, so fan it out to the rest instead of recomputing identical
  // values. Skip the LFE outputs — their columns are never read by toChannels()
  // and never written by the loop above, so they stay untouched here too.
  if (spreadCollapsed) {
    for (UInt j = 0; j < parent->out.size(); ++j) {
      if (parent->outConf[j].isLFE) continue;
      for (UInt x = 1; x < sourceChannels; x++)
        finalGainCache[j][x] = finalGainCache[j][0];
    }
  }
}

void YSE::SOUND::implementationObject::toChannels(std::vector<DSP::buffer>& dest) {
  // `dest` is this sound's voice-slice accumulation target (issue #860): only
  // this slice's task writes it this block, so sounds in other slices of the
  // same channel render concurrently without sharing a buffer. It is sized
  // with the parent's `out`, so parent->outConf indexes it one to one.
  // Route 2 pre-spatialized bed (issue #169): the source already panned each
  // voice across the device output channels, so play it straight through 1:1
  // WITHOUT the cardioid pan — re-panning would pan an already-panned signal.
  // Only the aggregate-level gains stay: the fader, plus the per-aggregate
  // occlusion duck and the virtualization farewell fade, both of which remain a
  // sound-level concern under Route 2 (design §5). buffer[j] maps to output j.
  if (preSpatialized) {
    const Flt* faderPtr = fader().getPtr();
    Flt aggGain = 1.f;
    if (occlusionActive) aggGain *= 1 - occlusion_dsp;
    if (virtualFadeOut) aggGain = 0.f;
    const UInt srcN = static_cast<UInt>(buffer->size());
    for (UInt j = 0; j < dest.size(); ++j) {
      if (parent->outConf[j].isLFE) continue; // the bed carries no LFE content
      if (j >= srcN) continue; // source narrower than the device (transient on restart)
      const Flt* src = (*buffer)[j].getPtr();
      UInt length = (*buffer)[j].getLength();
      // lastGain[j][0] is the single smoothing scalar for this 1:1 tap; inner
      // index 0 is always valid (buffer has >= 1 channel).
      gainAccumulate(src, faderPtr, dest[j].getPtr(), length, lastGain[j][0], aggGain);
    }
    endMixRead();
    return;
  }

  // Recompute the per-speaker gain vectors only when an update() tick changed
  // one of their inputs (angle / distance / spread / size / occlusion /
  // horizFraction / speaker layout). Between ticks those inputs are constant,
  // so the old per-block derivation produced bit-identical gains every block —
  // here they are read straight from finalGainCache instead (issue #212).
  if (gainDirty) {
    computeFinalGains();
    gainDirty = false;
  }

  // The fader is a per-sample ramp block shared by every speaker and every
  // source channel this block, so its pointer is fetched once. Previously the
  // fader was applied as its own full-buffer pass per (source, speaker); it is
  // now folded into the single MAC pass below (issue #213).
  const Flt* faderPtr = fader().getPtr();

  for (UInt x = 0; x < buffer->size(); x++) {
    // Read the source channel in place — no per-speaker copy. The old loop
    // copied (*buffer)[x] into a scratch buffer for every speaker just so the
    // in-place gain multiply had somewhere to write; the fused MAC reads the
    // pristine source and accumulates straight into each output (issue #213).
    const Flt* src = (*buffer)[x].getPtr();
    UInt length = (*buffer)[x].getLength();
    for (UInt j = 0; j < dest.size(); ++j) {
      if (parent->outConf[j].isLFE) continue; // leave the LFE buffer silent
      Flt finalGain = finalGainCache[j][x];
      // Farewell block for a sound going virtual (#206): target gain 0 so the
      // smoothing ramp glides from lastGain down to silence instead of the sound
      // simply vanishing on the next (skipped) block. This is a per-block
      // override, so it is applied on the cached value here rather than folded
      // into computeFinalGains().
      if (virtualFadeOut) finalGain = 0.f;
      // Single fused pass: out[j][i] += (src[i] * gainRamp[i]) * fader[i].
      gainAccumulate(src, faderPtr, dest[j].getPtr(), length, lastGain[j][x], finalGain);
    }
  }
  endMixRead();
}

void YSE::SOUND::implementationObject::addDSP(DSP::dspObject* ptr) {
  // Detach any previously-attached DSP from this impl. Clear the OLD
  // dspObject's back-reference (calledfrom) — otherwise, when the OLD
  // dspObject is destructed later (e.g. a process-lifetime static at
  // exit), its destructor's `*calledfrom = nullptr` would write to this
  // impl's post_dsp field, which may have been freed by deleteJob.
  // ASan-caught UAF: see Tests/sound/test_sound_impl.cpp "replacing a
  // DSP plugin clears the old calledfrom".
  //
  // The pointer is taken by value, not by reference: a null `ptr` is the
  // documented detach request (`yse_sound_set_dsp(s, NULL)`), and the old
  // by-reference signature dereferenced it here on the audio thread
  // (issue #578). Pointer swap only — no allocation, no locking, so this
  // stays safe to run from sync() / update().
  //
  // The swap runs under the source claim (issue #1340): once ~sound() has
  // released the sound's caller-owned objects it may already have returned and
  // the caller freed the old or the new plugin, so neither is touched again.
  //
  // The old plugin's back-reference is cleared only while it still points at
  // this slot (issue #1344): if the caller has since attached the same plugin
  // to another sound, `calledfrom` belongs to that sound, and clearing it would
  // leave that sound's post_dsp dangling once the plugin is destroyed.
  if (!beginSourceRead()) return;
  severPostDspBackReference();

  post_dsp = ptr;
  if (post_dsp != nullptr) {
    post_dsp->calledfrom.store(
        &post_dsp, std::memory_order_release); // NOSONAR S8417: intentional release — pairs
                                               // with ~dspObject()'s acquire load and the
                                               // compare-exchange in ~sound() (#1342)
  }
  endSourceRead();
}

Flt YSE::SOUND::implementationObject::computeVirtualDist(Flt distance, Flt size, Flt volume) {
  // Forwards to the single shared copy in DSP::panner (issue #169). See #205.
  return DSP::panner::computeVirtualDist(distance, size, volume);
}

Flt YSE::SOUND::implementationObject::computeSpeakerOverlap(Flt angleA, Flt angleB) {
  // Forwards to the single shared copy in DSP::panner (issue #169). See #207.
  return DSP::panner::computeSpeakerOverlap(angleA, angleB);
}

Flt YSE::SOUND::implementationObject::computePanRatio(Flt initGain, Flt power, UInt speakerCount) {
  // Forwards to the single shared copy in DSP::panner (issue #169). See #202.
  return DSP::panner::computePanRatio(initGain, power, speakerCount);
}

Flt YSE::SOUND::implementationObject::computeSourceAngle(bool relative, const Pos& dir,
                                                         const Pos& listenerForward) {
  // Forwards to the single shared copy in DSP::panner (issue #169). See #204.
  return DSP::panner::computeSourceAngle(relative, dir, listenerForward);
}

Flt YSE::SOUND::implementationObject::computeHorizontalFraction(const Pos& dir) {
  // Forwards to the single shared copy in DSP::panner (issue #169). See #210.
  return DSP::panner::computeHorizontalFraction(dir);
}

YSE::Pos YSE::SOUND::implementationObject::computeVelocity(const Pos& newPos, const Pos& lastPos,
                                                           Flt delta, const Pos& previous) {
  // Forwards to the single shared copy in DSP::panner (issue #169). See #660.
  return DSP::panner::computeVelocity(newPos, lastPos, delta, previous);
}

Flt YSE::SOUND::implementationObject::computeDopplerRatio(const Pos& sourceVel,
                                                          const Pos& listenerVel, const Pos& dist,
                                                          Flt dopplerScale) {
  // Forwards to the single shared copy in DSP::panner (issue #169). See #208.
  return DSP::panner::computeDopplerRatio(sourceVel, listenerVel, dist, dopplerScale);
}

YSE::SOUND::implementationObject::virtualAction
YSE::SOUND::implementationObject::computeVirtualAction(bool real, bool wasVirtual) {
  // Real: render normally (re-entry from virtual ramps back up from the 0 that
  // the farewell block left in lastGain, so no stale-gain jump either).
  if (real) return {/*render=*/true, /*fadeOut=*/false, /*nowVirtual=*/false};
  // First block going virtual: still render, but with gains forced to 0 so the
  // block ramps down to silence (one farewell fade instead of a click).
  if (!wasVirtual) return {/*render=*/true, /*fadeOut=*/true, /*nowVirtual=*/true};
  // Already faded out on a previous block: stay silent (skip render entirely).
  return {/*render=*/false, /*fadeOut=*/false, /*nowVirtual=*/true};
}

bool YSE::SOUND::implementationObject::sortSoundObjects(implementationObject* lhs,
                                                        implementationObject* rhs) {
  if (!lhs->parent->allowVirtual) return true;
  if (!rhs->parent->allowVirtual) return false;
  return (lhs->virtualDist < rhs->virtualDist);
}

void YSE::SOUND::implementationObject::removeInterface() {
  // Release the caller-owned source and insert first, so that once ~sound()
  // returns the caller may free them (issues #1337, #1340).
  releaseBorrowedSource();
  insert.attach(nullptr);
  // Last: from here on the delete job may free this impl.
  head.store(nullptr);
}

void YSE::SOUND::implementationObject::releaseBorrowedSource() {
  // Control thread. The CAS succeeds at once unless the audio thread is inside
  // one block's use of this sound's source or insert, and then as soon as that
  // block ends: the audio thread never waits, so this cannot deadlock. The
  // acquire side pairs with endSourceRead()'s release store of SOURCE_IDLE, so
  // every use of them happens before this returns. A sound that borrows
  // nothing never claims, so for it this is one uncontended CAS.
  uint8_t expected = SOURCE_IDLE;
  while (!sourceAccess.compare_exchange_weak(
      expected, SOURCE_RELEASED, std::memory_order_acq_rel,
      std::memory_order_acquire)) { // NOSONAR S8417: intentional acq_rel — pairs with the
                                    // audio thread's release store after a block
    if (expected == SOURCE_RELEASED) return;
    expected = SOURCE_IDLE;
    std::this_thread::yield();
  }
  // No engine thread touches post_dsp or the plugin from here on, so this
  // thread owns them now. Sever the plugin's back-reference to our slot (issue
  // #1340), as the release transition used to do an update later (#838):
  // otherwise destroying the plugin would write through it into this impl, and
  // the release transition would read a plugin the caller already freed. The
  // plugin itself is still shared: the audio thread may be attaching it to
  // another sound right now, so the ownership test is a compare-exchange that
  // keeps the back-reference it has since taken to that owner (issue #1342).
  severPostDspBackReference();
}

void YSE::SOUND::implementationObject::severPostDspBackReference() {
  DSP::dspObject* fx = post_dsp;
  if (fx == nullptr) return;
  DSP::dspObject** expected = &post_dsp;
  fx->calledfrom.compare_exchange_strong(
      expected, nullptr, std::memory_order_acq_rel,
      std::memory_order_acquire); // NOSONAR S8417: intentional acq_rel — a plain load and
                                  // store here raced addDSP() of the same plugin on another
                                  // sound (issue #1342)
}

bool YSE::SOUND::implementationObject::beginSourceRead() {
  // One CAS; never waits. Fails only once releaseBorrowedSource() has run:
  // each sound renders on one thread at a time, and its claims there never
  // nest.
  uint8_t expected = SOURCE_IDLE;
  return sourceAccess.compare_exchange_strong(
      expected, SOURCE_READING, std::memory_order_acquire,
      std::memory_order_relaxed); // NOSONAR S8417: intentional acquire — claim the source and
                                  // insert for this use
}

void YSE::SOUND::implementationObject::endSourceRead() {
  sourceAccess.store(SOURCE_IDLE,
                     std::memory_order_release); // NOSONAR S8417: intentional release — orders
                                                 // this use before releaseBorrowedSource()'s
                                                 // acquire
}

void YSE::SOUND::implementationObject::endMixRead() {
  // toChannels() has read a DSP source's `samples`: end the claim dsp() took.
  if (sourceHeldForMix) {
    sourceHeldForMix = false;
    endSourceRead();
  }
}

void YSE::SOUND::implementationObject::fadeOutReleasedSource() {
  // Whether the block before this one carried the source's audio. In these
  // states it did: the sound was playing, or had a stop or a pause still to
  // fade out. In the others (stopped, paused, or a play or restart that never
  // rendered) there is nothing to fade from.
  const Bool audible = status_dsp == SS_PLAYING || status_dsp == SS_PLAYING_FULL_VOLUME ||
                       status_dsp == SS_WANTSTOSTOP || status_dsp == SS_WANTSTOPAUSE;
  for (DSP::buffer& b : filebuffer) {
    Flt* p = b.getPtr();
    const UInt n = b.getLength();
    if (!audible || n == 0) {
      std::fill(p, p + n, 0.f);
      continue;
    }
    std::reverse(p, p + n);
    const Flt step = 1.f / static_cast<Flt>(n);
    Flt gain = 1.f;
    for (UInt i = 0; i < n; i++) {
      p[i] *= gain;
      gain -= step;
    }
  }
  status_dsp = SS_STOPPED;
}

YSE::OBJECT_IMPLEMENTATION_STATE YSE::SOUND::implementationObject::getStatus() {
  return objectStatus.load();
}

void YSE::SOUND::implementationObject::setStatus(YSE::OBJECT_IMPLEMENTATION_STATE value) {
  objectStatus.store(value);
}
