/*
  ==============================================================================

    synthImplementation.cpp
    Audio-thread synth implementation — voice allocator, stealing policy, mix,
    and lifecycle. See synthImplementation.h and docs/design/synth_core.md
    (§2 / §4 / §8).

  ==============================================================================
*/

#include "synthImplementation.h"
#include "../internalHeaders.h"
#include "synthManager.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace YSE {
  namespace SYNTH {

    // Engine-owned steal declick length, in seconds (~5 ms). A stolen voice's
    // tail is force-faded over this window so stealing never clicks, regardless
    // of the user voice's own (possibly seconds-long) release. See §4.
    static const Flt kStealFadeSec = 0.005f;

    // Velocity scaling applied to notes that START while the soft pedal (CC 67)
    // is held (§5). Fixed; affects only new notes, never sounding voices.
    static const Flt kSoftPedalGain = 0.7f;

    implementationObject::implementationObject(interfaceObject* head)
      : head(head), objectStatus(OBJECT_CONSTRUCTED), messages(1024), output(*this, 1) {
      // Size the aggregate bed here, on the control thread, while this impl is
      // still unreachable from the render path — it is not yet in the manager's
      // list and no sound points at output.samples yet (issue #828). See
      // sizeOutputBed() for why the setup pool may never do this.
      sizeOutputBed(deviceWidth());
    }

    implementationObject::~implementationObject() {
      // If the interface somehow outlives us (e.g. engine teardown clears the
      // implementations list), null its back-pointer so it does not dereference
      // freed storage. In the normal path the interface is already gone (that
      // is what drove us to OBJECT_RELEASE via sync()). The unique_ptr voices
      // free here, on the setup pool's delete job — never on the audio thread.
      interfaceObject* h = head.load(std::memory_order_acquire);
      if (h != nullptr) {
        h->pimpl = nullptr;
      }
    }

    // ---- control thread ---------------------------------------------------

    void implementationObject::sendMessage(const messageObject& message) {
      // Non-allocating push: a flood of note events drops on overflow rather
      // than growing the queue, so no thread ever allocates for MIDI (§6).
      if (!lost.pending() && messages.try_push(message)) return;
      // A dropped note-off would leave a note that never ends (#1502).
      if (!lost.keep(message)) {
        INTERNAL::LogImpl().emit(E_DEBUG, "SYNTH: note inbox full, message dropped");
      }
    }

    void implementationObject::addVoiceGroup(dspVoice* prototype, int numVoices, int channel,
                                             int lowestNote, int highestNote) {
      if (prototype == nullptr || numVoices <= 0) return;
      std::scoped_lock lk(buildMutex);
      if (isSealed()) {
        // Voice groups are immutable once built: the audio thread reads them
        // lock-free. Growing the pool at runtime is an explicit non-goal (§1);
        // reject rather than race the reader. The attach is the cut-off, not
        // the setup pass, so the outcome never depends on when setup runs
        // (issue #1336).
        INTERNAL::LogImpl().emit(E_WARNING,
                                 "SYNTH: addVoices() after attaching to a sound is not supported");
        return;
      }
      pendingGroups.push_back({prototype, numVoices, channel, lowestNote, highestNote});
      parameterLists.push_back(prototype->parameterList());
    }

    int implementationObject::getNumGroups() const {
      return static_cast<int>(parameterLists.size());
    }

    std::shared_ptr<voiceParameters> implementationObject::getParameterList(int group) const {
      if (group < 0 || group >= getNumGroups()) return nullptr;
      return parameterLists[static_cast<size_t>(group)];
    }

    void implementationObject::setPositionHandler(positionHandler* prototype) {
      std::scoped_lock lk(buildMutex);
      if (isSealed()) {
        // Handlers, like voice groups, are immutable once built: the audio
        // thread reads them lock-free. Reject rather than race the reader (§8),
        // from the attach on, like addVoiceGroup() (issue #1336).
        INTERNAL::LogImpl().emit(
            E_WARNING, "SYNTH: positionHandler() after attaching to a sound is not supported");
        return;
      }
      handlerPrototype = prototype; // caller-owned; cloned per slot in setup()
    }

    void implementationObject::setNoteCallback(NoteCallback func) {
      // Release-store so the audio thread's acquire-load sees a fully-published
      // function pointer. nullptr simply disables the hook.
      noteCallback.store(func, std::memory_order_release);
    }

    int implementationObject::getNumVoices() const {
      // Acquire pairs with the release store at the end of setup(): a caller
      // that observes the final voice count also observes OBJECT_SETUP — the
      // synth accepts (and no longer defers) messages from that point on (#352).
      return numVoicesTotal.load(std::memory_order_acquire);
    }

    Flt implementationObject::getChannelPitchWheel(int channel) const {
      return channels[channelIndex(channel)].pitchWheel;
    }

    Flt implementationObject::getChannelController(int channel, int number) const {
      if (number < 0 || number > 127) return 0.f;
      return channels[channelIndex(channel)].controller[static_cast<size_t>(number)];
    }

    Flt implementationObject::getChannelAftertouch(int channel) const {
      return channels[channelIndex(channel)].aftertouch;
    }

    bool implementationObject::getSustain(int channel) const {
      return channels[channelIndex(channel)].sustain;
    }

    bool implementationObject::getSostenuto(int channel) const {
      return channels[channelIndex(channel)].sostenuto;
    }

    bool implementationObject::getSoftPedal(int channel) const {
      return channels[channelIndex(channel)].softPedal;
    }

    Pos implementationObject::getVoicePosition(int channel, int note) const {
      // Best-effort audio-thread snapshot (like the keyboard getters above): the
      // first voice sounding (channel, note) reports its current position.
      for (const auto& g : groups) {
        for (const auto& slot : g.slots) {
          if (slot.channel == channel && slot.note == note && slot.intent != SS_STOPPED) {
            return slot.position;
          }
        }
      }
      return Pos(0.f);
    }

    DSP::dspSourceObject& implementationObject::getOutputSource() {
      return output;
    }

    // ---- lifecycle --------------------------------------------------------

    void implementationObject::markAttached() {
      // Release pairs with the acquire in tryClaimForSetup(): a setup pass
      // that sees the attach also sees every addVoiceGroup() made before it
      // (those are additionally serialised on buildMutex).
      attached.store(true, std::memory_order_release);
    }

    bool implementationObject::isSealed() const {
      // The attach seals the groups (issue #1336). The status check is the
      // backstop: setup only ever claims an attached impl, so a built pool
      // implies the attach — but a late call must never reach a built pool.
      return attached.load(std::memory_order_acquire) ||
             objectStatus.load(std::memory_order_acquire) >= OBJECT_SETUP;
    }

    bool implementationObject::awaitsSetup() const {
      return objectStatus.load(std::memory_order_acquire) == OBJECT_CREATED &&
             attached.load(std::memory_order_acquire);
    }

    bool implementationObject::tryClaimForSetup() {
      // An unattached synth is still being built: its caller may be between
      // create() and the first addVoices(), or between two addVoices() calls.
      // Claiming it would seal the groups early and reject the rest (issue
      // #1177), so the setup pass leaves it OBJECT_CREATED until a sound
      // attaches it — the documented point by which its voices are complete.
      if (!attached.load(std::memory_order_acquire)) return false;
      OBJECT_IMPLEMENTATION_STATE expected = OBJECT_CREATED;
      return objectStatus.compare_exchange_strong(expected, OBJECT_SETTING_UP);
    }

    bool implementationObject::tryRetireUnattached() {
      if (attached.load(std::memory_order_acquire)) return false;
      if (head.load(std::memory_order_acquire) != nullptr) return false;
      // CAS so a concurrent claim and this retire cannot both win. (A claim
      // needs `attached`, which can no longer be set once the interface is
      // gone, so in practice the setup pool never competes here.)
      OBJECT_IMPLEMENTATION_STATE expected = OBJECT_CREATED;
      return objectStatus.compare_exchange_strong(expected, OBJECT_DELETE);
    }

    void implementationObject::setup() {
      // Runs on the single-threaded setup pool — the ONLY place voices are
      // allocated. clone() does the user's `new`.
      std::scoped_lock lk(buildMutex);
      for (auto& req : pendingGroups) {
        voiceGroup g;
        g.channel = req.channel;
        g.lowNote = req.lowNote;
        g.highNote = req.highNote;
        g.slots.resize(static_cast<size_t>(req.numVoices)); // default: free (note -1, STOPPED)
        g.voices.reserve(static_cast<size_t>(req.numVoices));
        for (int k = 0; k < req.numVoices; ++k) {
          g.voices.emplace_back(req.prototype->clone());
          g.voices.back()->place(k + 1, req.numVoices);
        }
        // Clone one position handler per voice slot (#170), parallel to voices.
        // With no handler attached the vector stays empty and every voice falls
        // back to the aggregate position (the epic is strictly additive).
        if (handlerPrototype != nullptr) {
          g.handlers.reserve(static_cast<size_t>(req.numVoices));
          for (int k = 0; k < req.numVoices; ++k) {
            g.handlers.emplace_back(handlerPrototype->clone());
          }
        }
        g.keyboard = keyboardFor(g);
        // The controllers start where the instrument wants them (set_ccN). No
        // message has been read yet: renderBlock() waits for OBJECT_SETUP.
        if (g.keyboard != nullptr) {
          g.keyboard->startsSeen = g.keyboard->state->startRevision();
          for (int c = 1; c <= kNumChannels; ++c) {
            if (g.channel == 0 || channelIndex(g.channel) == channelIndex(c))
              g.keyboard->state->startControllers(channelFor(c).controller.data());
          }
        }
        groups.push_back(std::move(g));
      }
      pendingGroups.clear();

      int total = 0;
      for (auto& g : groups)
        total += static_cast<int>(g.voices.size());

      stealFadeSamples = std::max(1, static_cast<int>(SAMPLERATE * kStealFadeSec));

      // Size every voice's panner (and the fader scratch) here on the setup pool
      // — the ONLY place (besides a device restart) this allocates (issue #169).
      // After this, note-on/off and every render block touch only pre-allocated
      // storage. The aggregate bed is deliberately NOT sized here: it is already
      // reachable from the render path, so it belongs to the constructor and the
      // render thread alone (issue #828 — see sizeOutputBed()).
      sizeVoiceState(deviceWidth());

      // Publish groups to the audio thread. Storing inside the lock closes the
      // window where an addVoiceGroup() could append a request this setup will
      // never build (it is serialised on buildMutex and now sees OBJECT_SETUP).
      objectStatus.store(OBJECT_SETUP, std::memory_order_release);

      // The voice count is published strictly after OBJECT_SETUP: observing
      // getNumVoices() == N must imply the synth is message-ready, because the
      // count is the public readiness signal hosts and tests poll before
      // sending notes (#352). Release pairs with the acquire in getNumVoices().
      numVoicesTotal.store(total, std::memory_order_release);
    }

    std::shared_ptr<implementationObject::groupKeyboard>
    implementationObject::keyboardFor(const voiceGroup& group) const {
      std::unique_ptr<keyboardState> state = group.voices.front()->createKeyboardState();
      if (state == nullptr) return nullptr;
      for (const auto& other : groups) {
        if (other.keyboard != nullptr && other.channel == group.channel &&
            other.keyboard->state->instrument() == state->instrument())
          return other.keyboard;
      }
      auto keyboard = std::make_shared<groupKeyboard>();
      keyboard->state = std::move(state);
      return keyboard;
    }

    bool implementationObject::readyCheck() {
      if (objectStatus.load(std::memory_order_acquire) == OBJECT_SETUP) {
        objectStatus.store(OBJECT_READY, std::memory_order_release);
        return true;
      }
      return false;
    }

    void implementationObject::sync() {
      // Audio-thread lifecycle tick. The note inbox is drained in
      // renderBlock(), not here; sync() only watches for interface teardown.
      if (head.load(std::memory_order_acquire) == nullptr) {
        objectStatus.store(OBJECT_RELEASE, std::memory_order_release);
      }
    }

    void implementationObject::endBlock() {
      if (!rendered) readSilently(false);
      rendered = false;
    }

    void implementationObject::removeInterface() {
      // Drop the prototype pointers a not-yet-run setup() would clone (issue
      // #1175). They are caller-owned and may be freed as soon as the interface
      // is gone, so a synth destroyed before the setup pool reached it must not
      // leave them behind. Taking buildMutex also waits out a setup() already
      // cloning. Control thread only; the audio thread never takes this lock.
      {
        std::scoped_lock lk(buildMutex);
        pendingGroups.clear();
        handlerPrototype = nullptr;
      }
      head.store(nullptr, std::memory_order_release);
    }

    OBJECT_IMPLEMENTATION_STATE implementationObject::getStatus() {
      return objectStatus.load(std::memory_order_acquire);
    }

    void implementationObject::setStatus(OBJECT_IMPLEMENTATION_STATE value) {
      objectStatus.store(value, std::memory_order_release);
    }

    // ---- audio-thread render path -----------------------------------------

    int implementationObject::deviceWidth() {
      // Fall back to a single (mono) channel when there is no device geometry
      // (headless unit tests / pre-init), matching the panner's own fallback so
      // the bed is never zero-width.
      int no = static_cast<int>(CHANNEL::Manager().getNumberOfOutputs());
      return no < 1 ? 1 : no;
    }

    void implementationObject::sizeOutputBed(int no) {
      // THREADING (issue #828). The aggregate bed is the one piece of
      // render-visible state that is NOT published by setup()'s OBJECT_SETUP
      // release store: renderBlock()'s pre-ready branch clears it, and the owning
      // sound's toChannels() reads it through the `buffer` pointer taken in
      // create(), both of which can run long before this impl is set up. So
      // output.samples may only ever be resized by a thread the render path
      // cannot be concurrent with — the constructor (this impl is not reachable
      // yet) or the render thread itself. NEVER the setup pool: a reallocating
      // resize() there hands the render thread a freed DSP::buffer array.
      if (output.samples.size() != static_cast<size_t>(no)) {
        output.samples.resize(static_cast<size_t>(no));
      }
      for (auto& b : output.samples) {
        if (b.getLength() != STANDARD_BUFFERSIZE) b.resize(STANDARD_BUFFERSIZE);
      }
    }

    void implementationObject::sizeVoiceState(int no) {
      // Voice panners and the fader scratch are read only from renderBlock()'s
      // ready branch — strictly after the OBJECT_SETUP release store setup()
      // ends with — so sizing them on the setup pool sits inside that
      // happens-before edge and is safe (unlike the bed above).
      for (auto& g : groups) {
        for (size_t i = 0; i < g.slots.size(); ++i) {
          UInt srcCh = static_cast<UInt>(g.voices[i]->samples.size());
          if (srcCh == 0) srcCh = 1;
          g.slots[i].panner.resize(srcCh);
        }
      }
      if (voiceFader.size() < STANDARD_BUFFERSIZE) {
        voiceFader.assign(STANDARD_BUFFERSIZE, 1.f);
      } else {
        std::fill(voiceFader.begin(), voiceFader.end(), 1.f);
      }
      builtForOutputs = no;
    }

    void implementationObject::ensureDeviceWidth() {
      const int no = deviceWidth();
      if (no == builtForOutputs && output.samples.size() == static_cast<size_t>(no)) {
        return; // steady state: nothing to size
      }
      // A device restart, or a width that changed between construction and
      // setup(). Allocation is permitted on exactly this path — the same
      // exception the engine already makes when the device output count changes
      // (deviceManager: master->resize(true)). It never runs at note rate, and
      // it only ever runs on the render thread, which is what keeps the bed
      // resize single-threaded (issue #828).
      sizeOutputBed(no);
      sizeVoiceState(no);
    }

    void implementationObject::renderBlock(SOUND_STATUS& masterIntent) {
      const OBJECT_IMPLEMENTATION_STATE st = objectStatus.load(std::memory_order_acquire);
      const bool ready = (st == OBJECT_SETUP || st == OBJECT_READY);

      if (!ready) {
        // Not set up yet: leave the inbox untouched so the render path never
        // destroys queued events — messages arriving while the voices are
        // still cloning stay in the SPSC inbox and take effect on the first
        // ready block (#352; the only drop is sendMessage()'s logged overflow).
        // Just clear the aggregate bed so the owning sound plays silence rather
        // than stale samples. The bed was sized in the constructor and is never
        // resized off this thread, so iterating it here is safe (issue #828).
        for (auto& b : output.samples)
          b = 0.f;
        return;
      }

      // 1. Drain the inbox so every note event for this block takes effect
      //    before any audio is produced. What was sent for a block that pauses
      //    or stops the sound counts as sent in silence, and is read in step 3;
      //    so does what was sent before the first block after a silence (#1502).
      rendered = true;
      switch (masterIntent) {
      case SS_WANTSTOPLAY:
      case SS_WANTSTORESTART:
      case SS_PLAYING:
      case SS_PLAYING_FULL_VOLUME: {
        // Neither this nor endBlock() ran while the engine was paused.
        const unsigned pauses = Manager().enginePauses();
        if (pauses != pausesSeen && inboxRead) silent = true;
        pausesSeen = pauses;
        readMessages();
        if (silent) startUnheard();
        break;
      }
      default:
        break;
      }

      // Size the device-width bed + voice panners to the current output width.
      // No-op in the steady state; only the first call and a device restart
      // allocate (the accepted device-restart exception). Must precede the clear
      // so freshly grown buffers start at zero before voices accumulate into them.
      ensureDeviceWidth();

      // Re-derive the steal-fade window from the live SAMPLERATE: setup() runs
      // once per synth, but the synth impl survives a system::close()/init()
      // cycle, and the next session can negotiate a different rate (issue
      // #637). One multiply per block, allocation-free — the same per-block
      // re-derive the compressor uses for rmsCoef.
      stealFadeSamples = std::max(1, static_cast<int>(SAMPLERATE * kStealFadeSec));

      // 2. Clear the aggregate bed.
      for (auto& b : output.samples)
        b = 0.f;

      // 3. Honour the sound-level master intent as a gate over the whole pool.
      switch (masterIntent) {
      case SS_WANTSTOPLAY:
      case SS_WANTSTORESTART:
        masterIntent = SS_PLAYING;
        break;
      case SS_PLAYING:
      case SS_PLAYING_FULL_VOLUME:
        break;
      case SS_WANTSTOSTOP:
      case SS_WANTSTOPAUSE: {
        // What was heard goes on for this last block, which the owning sound
        // fades out: to cut it off is a click (#1550). A stop then frees the
        // whole pool.
        const bool stop = masterIntent == SS_WANTSTOSTOP;
        if (inboxRead && !silent) renderVoices();
        readSilently(stop);
        masterIntent = stop ? SS_STOPPED : SS_PAUSED;
        return;
      }
      default: // SS_STOPPED / SS_PAUSED — stay silent, keep voice state.
        readSilently(false);
        return;
      }

      // 4. Render the voices.
      renderVoices();
    }

    void implementationObject::renderVoices() {
      // Render each active voice, then spread its mono output across the
      // device-width bed at its own position (issue #169, design §7).
      const int blockLen = static_cast<int>(output.samples[0].getLength());
      // Per-block wall time in seconds, fed to handler update(delta). Derived
      // from the block length so trajectories are deterministic and frame-rate
      // independent (design §8), not tied to the control-thread clock.
      const Flt delta =
          SAMPLERATE > 0 ? static_cast<Flt>(blockLen) / static_cast<Flt>(SAMPLERATE) : 0.f;
      for (auto& g : groups) {
        for (size_t i = 0; i < g.slots.size(); ++i) {
          voiceSlot& slot = g.slots[i];
          dspVoice* v = g.voices[i].get();

          positionHandler* handler = handlerFor(g, i);

          if (slot.stealing) {
            // Keep rendering the OLD note, force-faded to silence over the steal
            // window, then spread it at its current position so a stolen note
            // fades cleanly along whatever direction it currently occupies. The
            // OLD handler keeps steering it through the fade (design §11).
            if (handler != nullptr) {
              slot.position = handler->update(buildContext(g, i), delta);
            }
            v->process(slot.intent);
            fillStealFader(slot, blockLen);
            slot.panner.update(slot.position);
            slot.panner.spread(v->samples, voiceFader.data(), output.samples);
            slot.stealPos += blockLen;
            if (slot.stealPos >= stealFadeSamples) {
              // Fade complete: re-arm this slot with the new note. It begins on
              // the next block — the small (~5 ms) latency a stolen note pays.
              slot.stealing = false;
              slot.stealPos = 0;
              slot.note = slot.pendNote;
              slot.channel = slot.pendChannel;
              slot.age = slot.pendAge;
              slot.releaseNotified = false;
              v->takenAway();
              armVoice(*v, slot.pendChannel, slot.pendNote, slot.pendVelocity);
              v->_aftertouch.store(slot.pendAftertouch, std::memory_order_relaxed);
              v->keyDown(slot.keyDown); // it can have come up during the fade
              if (slot.slurAfterStart) v->slurAway(legato.crossfade);
              slot.slurAfterStart = false;
              // Re-seed the position: the handler fully re-inits for the new note
              // (§11), else it starts where notePosition() put it during the fade,
              // by default the aggregate origin. buildContext now reads the new
              // note's freq/velocity/pressure set just above.
              if (handler != nullptr) {
                slot.position = handler->noteOn(buildContext(g, i));
              } else {
                slot.position = slot.pendPosition;
              }
              // The panner's smoothing ramp starts from the faded-to-zero gain,
              // so the new note fades up from silence at its own direction — no
              // positional glide from the stolen note (design §11).
              slot.panner.reset();
              slot.intent = SS_WANTSTOPLAY;
            }
          } else if (slot.intent != SS_STOPPED) {
            // Signal the release edge exactly once so a handler can react to the
            // note dying (design §10). Position control continues through the
            // tail via update() below.
            if (handler != nullptr && slot.intent == SS_WANTSTOSTOP && !slot.releaseNotified) {
              handler->onRelease(buildContext(g, i));
              slot.releaseNotified = true;
            }
            v->process(slot.intent); // may settle the intent to SS_STOPPED
            fillUnitFader(blockLen);
            // Steer the voice's position for this block (design §7). Skip once the
            // voice has just stopped — the slot is about to free.
            if (handler != nullptr && slot.intent != SS_STOPPED) {
              slot.position = handler->update(buildContext(g, i), delta);
            }
            slot.panner.update(slot.position);
            slot.panner.spread(v->samples, voiceFader.data(), output.samples);
            if (slot.releaseAfterStart) {
              slot.releaseAfterStart = false;
              releaseIfUnheld(slot); // it has started now
            }
            if (slot.intent == SS_STOPPED) {
              slot.note = -1; // release tail finished — slot is free again
            }
          }
        }
      }
    }

    void implementationObject::fillUnitFader(int blockLen) {
      const int n = std::min(blockLen, static_cast<int>(voiceFader.size()));
      for (int s = 0; s < n; ++s)
        voiceFader[static_cast<size_t>(s)] = 1.f;
    }

    void implementationObject::fillStealFader(const voiceSlot& slot, int blockLen) {
      // Mirrors the old mixVoiceRamp gain: a linear fade to silence over the
      // steal window, now delivered through the panner's per-sample fader input.
      const Flt fade = static_cast<Flt>(stealFadeSamples);
      const int n = std::min(blockLen, static_cast<int>(voiceFader.size()));
      for (int s = 0; s < n; ++s) {
        Flt gVal = 1.f - static_cast<Flt>(slot.stealPos + s) / fade;
        if (gVal < 0.f) gVal = 0.f;
        voiceFader[static_cast<size_t>(s)] = gVal;
      }
    }

    void implementationObject::freeAllVoices() {
      for (auto& g : groups) {
        if (g.keyboard != nullptr) {
          g.keyboard->state->allNotesOff();
          for (heldNotes& held : g.keyboard->held)
            held.reset();
        }
        for (size_t i = 0; i < g.slots.size(); ++i) {
          voiceSlot& slot = g.slots[i];
          if (slot.intent != SS_STOPPED || slot.stealing) g.voices[i]->takenAway();
          slot.intent = SS_STOPPED;
          slot.note = -1;
          slot.stealing = false;
          slot.stealPos = 0;
          slot.keyDown = false;
          slot.heldBySustain = false;
          slot.heldBySostenuto = false;
          slot.releaseAfterStart = false;
          slot.slurAfterStart = false;
        }
      }
    }

    // ---- position handlers (#170) -----------------------------------------

    voiceContext implementationObject::buildContext(voiceGroup& group, size_t i) {
      // A fresh stack view of the voice's live note state for the handler hooks.
      // Reads the voice's own atomics (frequency/velocity/aftertouch/wheel) and
      // points at the channel's controller row + the shared handler-param block.
      const voiceSlot& s = group.slots[i];
      const dspVoice* v = group.voices[i].get();
      voiceContext ctx;
      ctx.frequency = v->getFrequency();
      ctx.velocity = v->getVelocity();
      ctx.aftertouch = v->getAftertouch();
      ctx.pitchWheel = v->getPitchWheel();
      ctx.channel = s.channel;
      ctx.note = s.note;
      ctx.controllers_ = channelFor(s.channel).controller.data();
      ctx.handlerParams_ = handlerParams.data();
      ctx.numHandlerParams_ = kMaxHandlerParams;
      return ctx;
    }

    // ---- the inbox --------------------------------------------------------

    void implementationObject::readMessages() {
      messageObject m;
      while (messages.try_pop(m))
        parseMessage(m);
      if (lost.pending()) {
        // Nothing enters the inbox from the first lost message on, so whatever
        // is in it now was sent before that.
        while (messages.try_pop(m))
          parseMessage(m);
        lost.take([this](const messageObject& release) { parseMessage(release); });
      }
      inboxRead = true;
    }

    void implementationObject::readSilently(bool stop) {
      // Notes sent before the voices were set up wait for the sound in their
      // voices, ended or not (#352).
      if (!inboxRead) readMessages();
      if (stop) freeAllVoices();
      if (!silent) {
        for (auto& g : groups)
          for (auto& v : g.voices)
            v->suspended();
      }
      silent = true;
      readMessages();
    }

    void implementationObject::startUnheard() {
      silent = false;
      if (unheard.empty()) return;
      unheardSince = ageCounter;
      for (auto& g : groups)
        if (g.keyboard != nullptr) g.keyboard->resumedFrom.fill(-1);
      unheard.take([this](const unheardNotes::key& k) {
        if (!k.held()) {
          // Over, so it is not heard. It can have been a key switch, though.
          ++eventCounter;
          for (auto& g : groups) {
            if (g.keyboard == nullptr || !groupMatches(g, k.channel, k.note) ||
                g.keyboard->heard == eventCounter)
              continue;
            g.keyboard->heard = eventCounter;
            g.keyboard->state->noteOn(k.note, k.velocity, channelFor(k.channel).controller.data(),
                                      noteLink{});
            g.keyboard->state->noteOff(k.note);
          }
          return;
        }
        startNote(k.channel, k.note, k.velocity);
        if (k.touched) handleAftertouch(k.channel, k.note, k.aftertouch);
        if (k.placed) handleNotePosition(k.channel, k.note, k.position);
        if (k.captured) {
          for (auto& g : groups) {
            if (g.keyboard != nullptr && groupMatches(g, k.channel, k.note))
              g.keyboard->held[static_cast<size_t>(channelIndex(k.channel))].capture(k.note);
            for (auto& slot : g.slots) {
              if (slot.keyNote() == k.note && slot.keyChannel() == k.channel && slot.keyDown)
                slot.heldBySostenuto = true;
            }
          }
        }
        if (!k.down) keyUp(k.channel, k.note, k.sustained);
      });
      unheardSince = UINT64_MAX;
    }

    void implementationObject::handleHandlerParam(int index, Flt value) {
      if (index >= 0 && index < kMaxHandlerParams) {
        handlerParams[static_cast<size_t>(index)] = value; // read by handlers next block
      }
    }

    void implementationObject::handleNotePosition(int channel, int note, const Pos& pos) {
      // Imperative override for app-driven trajectories: place every voice
      // sounding (channel, note) at pos. When a handler is attached its next
      // update() re-steers the voice, so this is primarily for the no-handler
      // case (the main thread owning the trajectory). §9.
      unheard.place(channel, note, pos);
      for (auto& g : groups) {
        for (auto& slot : g.slots) {
          if (slot.isWaiting(channel, note)) {
            slot.pendPosition = pos; // not the old note's, also when that is the same key
          } else if (slot.channel == channel && slot.note == note && slot.intent != SS_STOPPED) {
            slot.position = pos;
          }
        }
      }
    }

    void implementationObject::handleLegato(bool on, Flt offset, Flt crossfade, Flt glide) {
      legato = {on, offset, crossfade, glide}; // for the notes from here on
    }

    // ---- keyboard / allocator ---------------------------------------------

    void implementationObject::parseMessage(const messageObject& message) {
      switch (message.ID) {
      case NOTE_ON:
        handleNoteOn(message.noteOn.channel, message.noteOn.note, message.noteOn.velocity);
        break;
      case NOTE_OFF:
        handleNoteOff(message.noteOff.channel, message.noteOff.note);
        break;
      case ALL_NOTES_OFF:
        handleAllNotesOff(message.allOff.channel);
        break;
      case PITCH_WHEEL:
        handlePitchWheel(message.wheel.channel, message.wheel.value);
        break;
      case CONTROLLER:
        handleController(message.cc.channel, message.cc.number, message.cc.value);
        break;
      case AFTERTOUCH:
        handleAftertouch(message.touch.channel, message.touch.note, message.touch.value);
        break;
      // The typed pedals are their controllers, so voices and instruments see
      // both the same.
      case SUSTAIN:
        handleController(message.pedal.channel, 64, message.pedal.down ? 1.f : 0.f);
        break;
      case SOSTENUTO:
        handleController(message.pedal.channel, 66, message.pedal.down ? 1.f : 0.f);
        break;
      case SOFTPEDAL:
        handleController(message.pedal.channel, 67, message.pedal.down ? 1.f : 0.f);
        break;
      case HANDLER_PARAM:
        handleHandlerParam(message.handlerParam.index, message.handlerParam.value);
        break;
      case NOTE_POSITION:
        handleNotePosition(
            message.notePosition.channel, message.notePosition.note,
            Pos(message.notePosition.x, message.notePosition.y, message.notePosition.z));
        break;
      case LEGATO:
        handleLegato(message.legato.on, message.legato.offset, message.legato.crossfade,
                     message.legato.glide);
        break;
      }
    }

    void implementationObject::handleNoteOn(int channel, int note, Flt velocity) {
      // §5 step 1: let the onNoteEvent hook rewrite note/velocity in flight,
      // before any keyboard bookkeeping or allocation. The rewritten values are
      // what the held-note state and allocator use.
      float n = static_cast<float>(note);
      float v = velocity;
      NoteCallback cb = noteCallback.load(std::memory_order_acquire);
      if (cb != nullptr) cb(true, &n, &v);
      note = static_cast<int>(std::lround(n));
      velocity = v;

      // §5 step 2: soft pedal scales the velocity of notes started while it is
      // held (it never retroactively changes sounding voices).
      if (channelFor(channel).softPedal) velocity *= kSoftPedalGain;

      // Nothing sounds now: it starts when the sound renders again, if it is
      // still held by then (#1502).
      if (silent) {
        unheard.press(channel, note, velocity);
        return;
      }
      startNote(channel, note, velocity);
    }

    void implementationObject::startNote(int channel, int note, Flt velocity) {
      // §5 steps 3-4: allocate into every matching group; each allocation primes
      // the new voice with the channel's current pitch-wheel value. A key that
      // only switches the instrument takes no voice (issue #1471).
      ++eventCounter;
      for (auto& g : groups) {
        if (!groupMatches(g, channel, note)) continue;
        updateStartControllers(g);
        if (hearNoteOn(g, channel, note, velocity)) allocateInGroup(g, channel, note, velocity);
      }
    }

    void implementationObject::updateStartControllers(voiceGroup& group) {
      if (group.keyboard == nullptr) return;
      const uint64_t revision = group.keyboard->state->startRevision();
      if (revision == group.keyboard->startsSeen) return;
      group.keyboard->startsSeen = revision;
      for (int c = 1; c <= kNumChannels; ++c) {
        if (group.channel != 0 && channelIndex(group.channel) != channelIndex(c)) continue;
        channelState& cs = channelFor(c);
        std::array<Flt, 128> starts = cs.controller;
        group.keyboard->state->startControllers(starts.data());
        for (size_t i = 0; i < starts.size(); ++i)
          if (!cs.received[i]) cs.controller[i] = starts[i];
      }
    }

    bool implementationObject::hearNoteOn(voiceGroup& group, int channel, int note, Flt velocity) {
      if (group.keyboard == nullptr) return true;
      groupKeyboard& keyboard = *group.keyboard;
      if (keyboard.heard != eventCounter) {
        keyboard.heard = eventCounter;
        const noteLink link = linkFor(keyboard, channel, note);
        keyboard.sounds =
            keyboard.state->noteOn(note, velocity, channelFor(channel).controller.data(), link);
        // A key that sounds nothing, such as a key switch, is no note to hold.
        if (keyboard.sounds) {
          if (legato.on && keyboard.state->slurs() && unheardSince != UINT64_MAX)
            dropStarted(keyboard, channel);
          if (link.slurred) {
            keyboard.resumedFrom[static_cast<size_t>(channelIndex(channel))] = link.from;
            slurAway(keyboard, channel);
          }
          keyboard.held[static_cast<size_t>(channelIndex(channel))].press(note);
        }
      }
      return keyboard.sounds;
    }

    noteLink implementationObject::linkFor(const groupKeyboard& keyboard, int channel,
                                           int note) const {
      noteLink link;
      link.legato = keyboard.held[static_cast<size_t>(channelIndex(channel))].anyBut(note);
      if (!legato.on || !link.legato || !keyboard.state->slurs()) return link;
      // From the note that came last. One whose voice has ended has nothing to
      // cover for the attack, nor has one that starts together with this one after
      // a silence.
      uint64_t latest = 0;
      for (const auto& g : groups) {
        if (g.keyboard.get() != &keyboard) continue;
        for (const auto& slot : g.slots) {
          if (!slot.isHeld() || slot.keyChannel() != channel || slot.keyNote() == note ||
              slot.keyAge() < latest || slot.keyAge() > unheardSince)
            continue;
          latest = slot.keyAge();
          link.slurred = true;
          link.from = slot.keyNote();
        }
      }
      if (unheardSince != UINT64_MAX && !link.slurred) {
        // This note replaces one that took over from a note before the silence.
        link.from = keyboard.resumedFrom[static_cast<size_t>(channelIndex(channel))];
        link.slurred = link.from >= 0;
      }
      link.offset = legato.offset;
      link.crossfade = legato.crossfade;
      link.glide = legato.glide;
      return link;
    }

    void implementationObject::slurAway(const groupKeyboard& keyboard, int channel) {
      for (auto& g : groups) {
        if (g.keyboard.get() != &keyboard) continue;
        for (size_t i = 0; i < g.slots.size(); ++i) {
          voiceSlot& slot = g.slots[i];
          if (!slot.isHeld() || slot.keyChannel() != channel) continue;
          if (slot.stealing) {
            slot.slurAfterStart = true; // the voice still plays the note before it
          } else {
            g.voices[i]->slurAway(legato.crossfade);
            g.voices[i]->keyDown(false);
          }
          // Neither its key nor a pedal reaches it any more.
          slot.keyDown = false;
          slot.heldBySustain = false;
          slot.heldBySostenuto = false;
          releaseIfUnheld(slot);
        }
      }
    }

    void implementationObject::dropStarted(const groupKeyboard& keyboard, int channel) {
      for (auto& g : groups) {
        if (g.keyboard.get() != &keyboard) continue;
        for (auto& slot : g.slots) {
          if (slot.keyAge() <= unheardSince || slot.keyChannel() != channel || !slot.isHeld())
            continue;
          slot.keyDown = false;
          slot.heldBySustain = false;
          slot.heldBySostenuto = false;
          if (slot.stealing) {
            // The voice still has the note before it to fade out.
            slot.slurAfterStart = true;
            slot.releaseAfterStart = true;
          } else {
            slot.intent = SS_STOPPED;
            slot.note = -1;
          }
        }
      }
    }

    void implementationObject::hearController(int channel, int number, Flt value, Flt previous) {
      // A sound that a controller starts has no key to hold it until the sound
      // renders again.
      if (silent) return;
      // The groups of a split instrument share one keyboard: the first of them
      // plays what the controller starts, once.
      const Flt* controllers = channelFor(channel).controller.data();
      ++eventCounter;
      for (auto& g : groups) {
        if (g.keyboard == nullptr || (g.channel != 0 && g.channel != channel)) continue;
        if (g.keyboard->heard == eventCounter) continue;
        g.keyboard->heard = eventCounter;
        if (g.keyboard->state->controller(number, value, previous, controllers))
          allocateInGroup(g, channel, -1, 1.f);
      }
    }

    void implementationObject::handleNoteOff(int channel, int note) {
      // §5 step 1: the hook may rewrite the note to the same value a matching
      // NOTE_ON produced, so the release finds the right voice.
      float n = static_cast<float>(note);
      float v = 0.f;
      NoteCallback cb = noteCallback.load(std::memory_order_acquire);
      if (cb != nullptr) cb(false, &n, &v);
      note = static_cast<int>(std::lround(n));

      const bool sustain = channelFor(channel).sustain;
      unheard.release(channel, note, sustain);
      keyUp(channel, note, sustain);
    }

    void implementationObject::keyUp(int channel, int note, bool sustain) {
      // The key is up now. Whether the voice actually releases depends on the
      // pedals (§5): sustain defers all releases; sostenuto defers only notes it
      // captured. A deferred voice keeps sounding until the pedal lets go.
      for (auto& g : groups) {
        if (g.keyboard != nullptr && groupMatches(g, channel, note)) {
          g.keyboard->state->noteOff(note);
          g.keyboard->held[static_cast<size_t>(channelIndex(channel))].release(note, sustain);
        }
        for (size_t i = 0; i < g.slots.size(); ++i) {
          voiceSlot& slot = g.slots[i];
          if (slot.keyNote() != note || slot.keyChannel() != channel || !slot.keyDown) continue;
          slot.keyDown = false;
          // The voice of a stolen slot still plays the old note.
          if (!slot.stealing) g.voices[i]->keyDown(false);
          if (sustain) slot.heldBySustain = true;
          // heldBySostenuto is already set (or not) from when the pedal went
          // down; a note played after sostenuto engaged is not captured.
          releaseIfUnheld(slot);
        }
      }
    }

    void implementationObject::handleAllNotesOff(int channel) {
      // A bulk, unconditional release of every sounding voice on the channel(s)
      // (§4): voices enter their normal release tail rather than being cut. Any
      // pedal claim is dropped so nothing lingers. An omni group's keyboard state
      // does not know channels: all its keys go up.
      unheard.releaseAll(channel);
      for (auto& g : groups) {
        if (g.keyboard != nullptr && (channel == 0 || g.channel == 0 || g.channel == channel)) {
          g.keyboard->state->allNotesOff();
          for (int c = 1; c <= kNumChannels; ++c) {
            if (channel == 0 || channelIndex(channel) == channelIndex(c))
              g.keyboard->held[static_cast<size_t>(channelIndex(c))].reset();
          }
        }
        for (size_t i = 0; i < g.slots.size(); ++i) {
          voiceSlot& slot = g.slots[i];
          if (channel == 0 || slot.keyChannel() == channel) {
            slot.keyDown = false;
            if (!slot.stealing) g.voices[i]->keyDown(false);
            slot.heldBySustain = false;
            slot.heldBySostenuto = false;
            releaseIfUnheld(slot);
          }
        }
      }
    }

    void implementationObject::releaseIfUnheld(voiceSlot& slot) {
      // A voice releases only once its key is up and no pedal still claims it.
      if (slot.keyDown || slot.heldBySustain || slot.heldBySostenuto) return;
      if (slot.stealing || slot.intent == SS_WANTSTOPLAY) {
        slot.releaseAfterStart = true; // an idle voice would drop the note (#1488)
      } else if (slot.intent != SS_STOPPED) {
        slot.intent = SS_WANTSTOSTOP;
      }
    }

    // ---- keyboard: pitch wheel / controllers / aftertouch / pedals --------

    void implementationObject::primeVoice(dspVoice& voice, int channel) {
      const channelState& cs = channelFor(channel);
      voice._pitchWheel.store(cs.pitchWheel, std::memory_order_relaxed);
      voice._aftertouch.store(cs.aftertouch, std::memory_order_relaxed);
      voice.controllers(cs.controller.data());
    }

    void implementationObject::armVoice(dspVoice& voice, int channel, int note, Flt velocity) {
      voice.frequency(static_cast<Flt>(note < 0 ? 60 : note));
      voice.velocity(velocity);
      voice.keyDown(note >= 0);
      primeVoice(voice, channel); // start in tune (§5)
    }

    void implementationObject::handlePitchWheel(int channel, Flt value) {
      channelFor(channel).pitchWheel = value;
      // Forward to every voice currently sounding on this channel so a bend
      // moves the notes already down, not just future ones (§5).
      for (auto& g : groups) {
        for (size_t i = 0; i < g.slots.size(); ++i) {
          voiceSlot& s = g.slots[i];
          if (s.channel == channel && s.intent != SS_STOPPED) {
            g.voices[i]->_pitchWheel.store(value, std::memory_order_relaxed);
          }
        }
      }
    }

    void implementationObject::handleController(int channel, int number, Flt value) {
      // Every CC is stored as the channel's last value for that number, where the
      // voices on the channel read it. The core does not itself map CCs to
      // synthesis parameters (that is the instrument/modulation-matrix concern,
      // #148); it only records them.
      if (number < 0 || number > 127) return;
      Flt& stored = channelFor(channel).controller[static_cast<size_t>(number)];
      const Flt previous = stored;
      stored = value;
      channelFor(channel).received.set(static_cast<size_t>(number));

      // CC 64/66/67 ARE the pedals (§5/§6). A raw CC crosses the same threshold
      // the typed pedal setters use.
      switch (number) {
      case 64:
        handleSustain(channel, value >= kPedalThreshold);
        break;
      case 66:
        handleSostenuto(channel, value >= kPedalThreshold);
        break;
      case 67:
        handleSoftPedal(channel, value >= kPedalThreshold);
        break;
      default:
        break;
      }

      // After the pedal, so a voice it released is the first to be stolen.
      hearController(channel, number, value, previous);
    }

    void implementationObject::handleAftertouch(int channel, int note, Flt value) {
      // Only channel-wide pressure outlives the note it was sent to: the next
      // notes on the channel start with it (#1492).
      if (note == -1) channelFor(channel).aftertouch = value;
      unheard.touch(channel, note, value);
      // note == -1 broadcasts to every voice on the channel; otherwise it
      // reaches only the voice(s) sounding that note (§5).
      for (auto& g : groups) {
        for (size_t i = 0; i < g.slots.size(); ++i) {
          voiceSlot& s = g.slots[i];
          if (note != -1 && s.isWaiting(channel, note)) {
            s.pendAftertouch = value; // not the old note's, also when that is the same key
            continue;
          }
          if (note == -1 && s.stealing && s.pendChannel == channel) s.pendAftertouch = value;
          if (s.channel != channel || s.intent == SS_STOPPED) continue;
          if (note == -1 || s.note == note) {
            g.voices[i]->_aftertouch.store(value, std::memory_order_relaxed);
          }
        }
      }
    }

    void implementationObject::handleSustain(int channel, bool down) {
      channelState& cs = channelFor(channel);
      cs.sustain = down;
      if (down) return; // pedal down: future NOTE_OFFs defer — nothing to do now
      // Pedal up: drop the sustain claim on every voice on this channel; any
      // whose key is up (and not still held by sostenuto) releases now.
      unheard.sustainUp(channel);
      for (auto& g : groups) {
        if (g.keyboard != nullptr)
          g.keyboard->held[static_cast<size_t>(channelIndex(channel))].sustainUp();
        for (auto& slot : g.slots) {
          if (slot.keyChannel() == channel && slot.heldBySustain) {
            slot.heldBySustain = false;
            releaseIfUnheld(slot);
          }
        }
      }
    }

    void implementationObject::handleSostenuto(int channel, bool down) {
      channelState& cs = channelFor(channel);
      cs.sostenuto = down;
      if (down) {
        // Snapshot the currently-held keys: only these voices are captured.
        unheard.sostenutoDown(channel);
        for (auto& g : groups) {
          if (g.keyboard != nullptr)
            g.keyboard->held[static_cast<size_t>(channelIndex(channel))].sostenutoDown();
          for (auto& slot : g.slots) {
            if (slot.keyChannel() == channel && slot.keyDown) slot.heldBySostenuto = true;
          }
        }
        return;
      }
      // Pedal up: release any captured voice whose key is no longer held (unless
      // sustain still holds it); clear the capture.
      unheard.sostenutoUp(channel);
      for (auto& g : groups) {
        if (g.keyboard != nullptr)
          g.keyboard->held[static_cast<size_t>(channelIndex(channel))].sostenutoUp();
        for (auto& slot : g.slots) {
          if (slot.keyChannel() == channel && slot.heldBySostenuto) {
            slot.heldBySostenuto = false;
            releaseIfUnheld(slot);
          }
        }
      }
    }

    void implementationObject::handleSoftPedal(int channel, bool down) {
      // Only affects the velocity of FUTURE notes — no effect on sounding voices.
      channelFor(channel).softPedal = down;
    }

    void implementationObject::startInSlot(voiceGroup& group, size_t i, int channel, int note,
                                           Flt velocity) {
      voiceSlot& s = group.slots[i];
      s.note = note;
      s.channel = channel;
      s.age = ++ageCounter;
      s.keyDown = note >= 0;
      s.heldBySustain = false;
      s.heldBySostenuto = false;
      s.releaseAfterStart = false;
      s.releaseNotified = false;
      armVoice(*group.voices[i], channel, note, velocity);
      if (group.keyboard != nullptr) group.voices[i]->noteStarting(*group.keyboard->state);
      // Seed the note's position from its handler (#170) — a full re-init,
      // since this slot may have played before; else the aggregate origin.
      // Reset the panner so the new note pans clean from its own direction.
      if (positionHandler* h = handlerFor(group, i)) {
        s.position = h->noteOn(buildContext(group, i));
        s.panner.reset();
      } else {
        s.position = Pos(0.f);
      }
      s.intent = SS_WANTSTOPLAY;
    }

    int implementationObject::oldestSlot(const voiceGroup& group, bool stealing) {
      int found = -1;
      bool foundReleased = false;
      uint64_t foundAge = UINT64_MAX;
      for (size_t i = 0; i < group.slots.size(); ++i) {
        const voiceSlot& s = group.slots[i];
        if (s.stealing != stealing) continue;
        const bool released = s.releaseAfterStart || (!stealing && s.intent == SS_WANTSTOSTOP);
        if (released == foundReleased ? s.keyAge() < foundAge : released) {
          found = static_cast<int>(i);
          foundReleased = released;
          foundAge = s.keyAge();
        }
      }
      return found;
    }

    void implementationObject::allocateInGroup(voiceGroup& group, int channel, int note,
                                               Flt velocity) {
      // 1. Prefer a free (STOPPED) slot.
      for (size_t i = 0; i < group.slots.size(); ++i) {
        const voiceSlot& s = group.slots[i];
        if (!s.stealing && s.intent == SS_STOPPED) {
          startInSlot(group, i, channel, note, velocity);
          return;
        }
      }

      // 2. No free slot — steal. While every voice is in a steal fade, take the
      //    place of a note that waits for one: it has not sounded yet (#1527).
      int stealIdx = oldestSlot(group, false);
      if (stealIdx < 0) stealIdx = oldestSlot(group, true);
      if (stealIdx < 0) return; // a group without voices

      // The old note has not had its first block: nothing of it sounds, so there
      // is nothing to fade. Its voice could not fade it either, since
      // noteStarting() replaces what the note was to start with (#1501).
      voiceSlot& s = group.slots[static_cast<size_t>(stealIdx)];
      if (!s.stealing && s.intent == SS_WANTSTOPLAY) {
        startInSlot(group, static_cast<size_t>(stealIdx), channel, note, velocity);
        return;
      }

      // Begin the click-free steal: keep the old note rendering, fade it out,
      // and record the new note to arm when the fade completes. A fade that runs
      // already goes on; nothing of the note that waited for it stays.
      if (!s.stealing) {
        s.stealing = true;
        s.stealPos = 0;
      }
      s.pendNote = note;
      s.pendChannel = channel;
      s.pendVelocity = velocity;
      s.pendAge = ++ageCounter;
      s.pendPosition = Pos(0.f);
      s.pendAftertouch = channelFor(channel).aftertouch;
      // The key state is the new note's from here on, so that a note-off or a
      // pedal during the fade reaches it (#1488).
      s.keyDown = note >= 0;
      s.heldBySustain = false;
      s.heldBySostenuto = false;
      s.releaseAfterStart = false;
      s.slurAfterStart = false;
      // Now, not when the fade completes: a key switch may follow before that.
      if (group.keyboard != nullptr)
        group.voices[static_cast<size_t>(stealIdx)]->noteStarting(*group.keyboard->state);
    }

  } // namespace SYNTH
} // namespace YSE
