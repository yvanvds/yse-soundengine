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
#include "../midi/midiSynthRouting.hpp"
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

    // The widest bend range in semitones, that of RPN 0 in MPE (RP-053 2.4).
    static const Flt kMaxBendRange = 96.f;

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
        g.follows = g.voices.empty() || g.voices.front()->followsPitch();
        const bool severalLines = g.channel == 0 || g.channel == mpeZones::kLowerMaster ||
                                  g.channel == mpeZones::kUpperMaster;
        g.lines = std::vector<noteLine>(severalLines ? kNumChannels + 1 : 1);
        g.tables = std::vector<controllerTable>(static_cast<size_t>(req.numVoices));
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
            moveGlide(*v, slot.glide, blockLen);
            if (handler != nullptr) {
              slot.position = handler->update(buildContext(g, i), delta);
            }
            v->process(slot.intent);
            fillStealFader(slot, blockLen);
            slot.panner.update(slot.position);
            slot.panner.spread(v->samples, voiceFader.data(), output.samples);
            slot.stealPos += blockLen;
            if (slot.stealPos >= stealFadeSamples) {
              if (slot.cut) {
                freeSlot(g, i);
                continue;
              }
              // Fade complete: re-arm this slot with the new note. It begins on
              // the next block — the small (~5 ms) latency a stolen note pays.
              slot.stealing = false;
              slot.stealPos = 0;
              slot.note = slot.pendNote;
              slot.channel = slot.pendChannel;
              slot.age = slot.pendAge;
              slot.glide = slot.pendGlide;
              slot.releaseNotified = false;
              slot.expression = slot.pendExpression;
              v->takenAway();
              armVoice(g, i, slot.pendVelocity);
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
            moveGlide(*v, slot.glide, blockLen);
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
        for (noteLine& line : g.lines)
          line.reset();
        for (size_t i = 0; i < g.slots.size(); ++i) {
          voiceSlot& slot = g.slots[i];
          if (slot.intent != SS_STOPPED || slot.stealing) g.voices[i]->takenAway();
          slot.intent = SS_STOPPED;
          slot.note = -1;
          slot.stealing = false;
          slot.cut = false;
          slot.stealPos = 0;
          slot.keyDown = false;
          slot.heldBySustain = false;
          slot.heldBySostenuto = false;
          slot.releaseAfterStart = false;
          slot.slurAfterStart = false;
          slot.line = nullptr;
        }
      }
    }

    // ---- position handlers (#170) -----------------------------------------

    voiceContext implementationObject::buildContext(voiceGroup& group, size_t i) {
      // A fresh stack view of the voice's live note state for the handler hooks.
      // Reads the voice's own atomics (frequency/velocity/aftertouch/wheel) and
      // points at the controllers it reads + the shared handler-param block.
      const voiceSlot& s = group.slots[i];
      const dspVoice* v = group.voices[i].get();
      voiceContext ctx;
      ctx.frequency = v->getFrequency();
      ctx.velocity = v->getVelocity();
      ctx.aftertouch = v->getAftertouch();
      ctx.pitchWheel = v->getPitchWheel();
      ctx.pitchBend = v->getPitchBend();
      ctx.timbre = v->getTimbre();
      ctx.channel = s.channel;
      ctx.note = s.note;
      ctx.controllers_ = v->_controllers;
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
      settleLines();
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
            if (groupMatches(g, k.channel, k.note)) {
              noteLine& line = lineFor(g, k.channel);
              line.capture(k.note);
              line.held.capture(k.note);
              if (g.keyboard != nullptr)
                g.keyboard->held[static_cast<size_t>(channelIndex(k.channel))].capture(k.note);
            }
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

    // ---- mono modes and glides (#1588) ------------------------------------

    int implementationObject::lineSlot(const voiceGroup& group, const noteLine& line) {
      if (line.slot < 0) return -1;
      const voiceSlot& s = group.slots[static_cast<size_t>(line.slot)];
      return s.line == &line && (s.stealing || s.intent != SS_STOPPED) ? line.slot : -1;
    }

    void implementationObject::moveLine(voiceGroup& group, noteLine& line, int channel, int note,
                                        Flt velocity, bool restart, bool held) {
      const pitchGlide to = glideTo(group, line, note, held);
      int at = lineSlot(group, line);
      if (at >= 0 && !group.follows) {
        // Its place is free when it has not been heard, unless the instrument slurs
        // from it: then it starts first (slurAway()).
        const bool slurred = group.keyboard != nullptr && group.keyboard->slurred;
        if (slurred || !group.slots[static_cast<size_t>(at)].isUnheard()) {
          leaveSlot(group, static_cast<size_t>(at));
          at = -1;
        }
      }
      if (at < 0) {
        at = allocateInGroup(group, channel, note, velocity, to);
        if (at < 0) return;
      } else {
        voiceSlot& s = group.slots[static_cast<size_t>(at)];
        if (restart || s.isUnheard() || s.isReleased()) {
          replaceNote(group, static_cast<size_t>(at), channel, note, velocity, to);
        } else {
          dspVoice& voice = *group.voices[static_cast<size_t>(at)];
          s.note = note;
          s.channel = channel;
          s.age = ++ageCounter;
          s.glide = to;
          s.keyDown = true;
          s.heldBySustain = false;
          voice.keyDown(true);
          voice.frequency(to.now());
          if (zones.isMember(channel)) { // its key can have been up
            s.expression = expressionOf(channel);
            primeVoice(group, static_cast<size_t>(at));
          }
        }
      }
      voiceSlot& s = group.slots[static_cast<size_t>(at)];
      s.heldBySostenuto = line.isCaught(note);
      s.line = &line;
      line.slot = at;
      line.note = note;
      noteStarted(group, line, at);
    }

    void implementationObject::goBack(voiceGroup& group, noteLine& line, int channel) {
      if (silent) return; // settleLines() does it
      const int note = line.pick(line.priority);
      if (note < 0) return;
      const bool restart = line.mode == MONO_RETRIGGER;
      const Flt velocity = line.velocity(note);
      // When only the pitch moves, no note starts for the instrument.
      if ((restart || !group.follows) && !hearNoteOn(group, channel, note, velocity)) return;
      moveLine(group, line, channel, note, velocity, restart, true);
    }

    void implementationObject::leaveSlot(voiceGroup& group, size_t i) {
      voiceSlot& s = group.slots[i];
      s.line = nullptr;
      s.keyDown = false;
      s.heldBySustain = false;
      s.heldBySostenuto = false;
      if (!s.stealing) group.voices[i]->keyDown(false);
      releaseIfUnheld(s);
    }

    void implementationObject::replaceNote(voiceGroup& group, size_t i, int channel, int note,
                                           Flt velocity, const pitchGlide& glide) {
      voiceSlot& s = group.slots[i];
      const Pos position = s.stealing ? s.pendPosition : s.position;
      if (!s.stealing && s.intent == SS_WANTSTOPLAY) {
        startInSlot(group, i, channel, note, velocity, glide);
      } else if (!s.stealing && group.voices[i]->restarts()) {
        startInSlot(group, i, channel, note, velocity, glide, SS_WANTSTORESTART);
      } else {
        waitInSlot(group, i, channel, note, velocity, glide);
        s.pendPosition = position;
      }
      if (!s.stealing && handlerFor(group, i) == nullptr) s.position = position;
    }

    void implementationObject::settleLines() {
      for (auto& g : groups) {
        for (noteLine& line : g.lines) {
          const int at = lineSlot(g, line);
          if (at < 0) continue;
          voiceSlot& s = g.slots[static_cast<size_t>(at)];
          if (s.isHeld() || s.isReleased()) continue;
          ++eventCounter;
          goBack(g, line, s.keyChannel());
          releaseIfUnheld(s);
        }
      }
    }

    pitchGlide implementationObject::glideTo(const voiceGroup& group, noteLine& line, int note,
                                             bool held) const {
      pitchGlide to;
      to.from = to.to = static_cast<Flt>(note);
      if (!group.follows || glide.seconds <= 0.f) return to;

      // The pitch of the note that started last, now.
      Flt from = -1.f;
      if (line.lastNote >= 0) {
        const voiceSlot& last = group.slots[static_cast<size_t>(line.lastSlot)];
        if (last.age == line.lastAge) {
          from = last.glide.now();
        } else if (last.stealing && last.pendAge == line.lastAge) {
          from = last.pendGlide.now();
        } else {
          from = static_cast<Flt>(line.lastNote); // another note has its voice
        }
      }
      // Notes that start together after a silence all come from the one before it.
      if (unheardSince != UINT64_MAX) {
        if (line.lastNote < 0 || line.lastAge <= unheardSince) {
          line.resumeFrom = from;
        } else {
          from = line.resumeFrom;
        }
      }
      if (from < 0.f || (glide.mode == GLIDE_HELD && !held)) return to;
      to.from = from;
      to.length = std::max(1, static_cast<int>(glide.seconds * static_cast<Flt>(SAMPLERATE)));
      return to;
    }

    void implementationObject::noteStarted(const voiceGroup& group, noteLine& line, int i) {
      const voiceSlot& s = group.slots[static_cast<size_t>(i)];
      line.lastSlot = i;
      line.lastNote = s.keyNote();
      line.lastAge = s.keyAge();
    }

    void implementationObject::moveGlide(dspVoice& voice, pitchGlide& glide, int blockLen) {
      if (glide.length == 0) return;
      voice.frequency(glide.now());
      if (glide.pos >= glide.length) {
        glide.pos = glide.length = 0; // it is there
        return;
      }
      glide.pos += blockLen;
      voice._nextFrequency.store(DSP::MidiToFreq(glide.now()), std::memory_order_relaxed);
      voice._noteFrequency.store(DSP::MidiToFreq(glide.to), std::memory_order_relaxed);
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
      case MONO:
        mono = message.mono;
        break;
      case GLIDE:
        glide = message.glide;
        break;
      case MPE:
        handleMpe(message.mpe.lower, message.mpe.upper);
        break;
      case BEND_RANGE:
        handleBendRange(message.bendRange.channel, message.bendRange.semitones);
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
      const bool oneLine = mono.mode != MONO_OFF && note >= 0 && note < noteLine::kKeys;
      for (auto& g : groups) {
        if (!groupMatches(g, channel, note)) continue;
        updateStartControllers(g);
        noteLine& line = lineFor(g, channel);
        const bool takesLine = !oneLine || line.takes(note, mono.priority);
        if (!hearNoteOn(g, channel, note, velocity, takesLine)) continue;
        const bool held = line.held.anyBut(note);
        line.held.press(note);
        if (oneLine) {
          const bool restart = mono.mode == MONO_RETRIGGER || !line.anyDownBut(note);
          line.press(note, velocity);
          line.mode = mono.mode;
          line.priority = mono.priority;
          if (takesLine) moveLine(g, line, channel, note, velocity, restart, held);
        } else {
          line.release(note); // struck again, it is a note of its own
          const int i = allocateInGroup(g, channel, note, velocity, glideTo(g, line, note, held));
          if (i >= 0) noteStarted(g, line, i);
        }
      }
    }

    void implementationObject::updateStartControllers(voiceGroup& group) {
      if (group.keyboard == nullptr) return;
      const uint64_t revision = group.keyboard->state->startRevision();
      if (revision == group.keyboard->startsSeen) return;
      group.keyboard->startsSeen = revision;
      for (int c = 1; c <= kNumChannels; ++c) {
        if (group.channel != 0 && channelIndex(group.channel) != channelIndex(c) &&
            zones.masterOf(c) != group.channel)
          continue;
        channelState& cs = channelFor(c);
        std::array<Flt, 128> starts = cs.controller;
        group.keyboard->state->startControllers(starts.data());
        for (size_t i = 0; i < starts.size(); ++i)
          if (!cs.received[i]) cs.controller[i] = starts[i];
      }
    }

    bool implementationObject::hearNoteOn(voiceGroup& group, int channel, int note, Flt velocity,
                                          bool takesLine) {
      if (group.keyboard == nullptr) return true;
      groupKeyboard& keyboard = *group.keyboard;
      if (keyboard.heard != eventCounter || keyboard.heardNote != note) {
        keyboard.heard = eventCounter;
        keyboard.heardNote = note;
        noteLink link = linkFor(keyboard, channel, note);
        if (!takesLine) link = noteLink{link.legato}; // it leaves the others alone
        keyboard.sounds =
            keyboard.state->noteOn(note, velocity, channelFor(channel).controller.data(), link);
        keyboard.slurred = link.slurred;
        // A key that sounds nothing, such as a key switch, is no note to hold.
        if (keyboard.sounds) {
          if (takesLine && legato.on && keyboard.state->slurs() && unheardSince != UINT64_MAX)
            dropStarted(keyboard, channel);
          if (link.slurred) {
            keyboard.resumedFrom[static_cast<size_t>(channelIndex(channel))] = link.from;
            slurAway(keyboard, channel, note);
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

    void implementationObject::slurAway(const groupKeyboard& keyboard, int channel, int note) {
      for (auto& g : groups) {
        if (g.keyboard.get() != &keyboard) continue;
        // A mono line in another part of a split does not go back either.
        if (groupHears(g, channel) && !groupMatches(g, channel, note))
          lineFor(g, channel).releaseAll();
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
        // The master of a zone also counts for a group on one of its members.
        const bool forMember = zones.reaches(channel, g.channel);
        if (g.keyboard == nullptr || (!forMember && !groupHears(g, channel))) continue;
        if (g.keyboard->heard == eventCounter) continue;
        g.keyboard->heard = eventCounter;
        if (g.keyboard->state->controller(number, value, previous, controllers))
          allocateInGroup(g, forMember ? g.channel : channel, -1, 1.f, pitchGlide{60.f, 60.f});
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
      ++eventCounter;
      for (auto& g : groups) {
        if (groupMatches(g, channel, note)) {
          // A mono line goes back first, so that its next note still follows this one.
          noteLine& line = lineFor(g, channel);
          bool ends = line.note == note && !sustain && !line.isCaught(note);
          // Its voice can have ended by itself. Without a restart, so has the line.
          if (lineSlot(g, line) < 0) ends = ends && (line.mode == MONO_RETRIGGER || !g.follows);
          if (line.release(note) && ends) goBack(g, line, channel);
          if (line.note == note) line.note = -1;
          line.held.release(note, sustain);
          if (g.keyboard != nullptr) {
            g.keyboard->state->noteOff(note);
            g.keyboard->held[static_cast<size_t>(channelIndex(channel))].release(note, sustain);
          }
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
      eachChannel(channel, [this](int c) { releaseChannel(c); });
    }

    void implementationObject::releaseChannel(int channel) {
      // A bulk, unconditional release of every sounding voice on the channel(s)
      // (§4): voices enter their normal release tail rather than being cut. Any
      // pedal claim is dropped so nothing lingers. An omni group's keyboard state
      // does not know channels: all its keys go up.
      unheard.releaseAll(channel);
      for (auto& g : groups) {
        if (g.keyboard != nullptr && (channel == 0 || groupHears(g, channel))) {
          g.keyboard->state->allNotesOff();
          for (int c = 1; c <= kNumChannels; ++c) {
            if (channel == 0 || channelIndex(channel) == channelIndex(c))
              g.keyboard->held[static_cast<size_t>(channelIndex(c))].reset();
          }
        }
        if (channel == 0) {
          for (noteLine& line : g.lines)
            line.releaseAll();
        } else if (groupHears(g, channel)) {
          lineFor(g, channel).releaseAll();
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

    void implementationObject::releaseIfUnheld(voiceSlot& slot) const {
      // A voice releases only once its key is up and no pedal still claims it.
      if (slot.keyDown || slot.heldBySustain || slot.heldBySostenuto) return;
      if (silent && slot.line != nullptr) return; // it may go to another note
      if (slot.isUnheard()) {
        slot.releaseAfterStart = true; // an idle voice would drop the note (#1488)
      } else if (slot.intent != SS_STOPPED) {
        slot.intent = SS_WANTSTOSTOP;
      }
    }

    // ---- the channel mode messages (#1619) --------------------------------

    // The section names are those of the MIDI 1.0 Detailed Specification 4.2.1.

    void implementationObject::liftKeys(int channel) {
      // "The relationship between the hold pedal and all notes off": a pedal that is
      // down goes first. No mono line goes back, since all its keys are up.
      const bool sustain = channelFor(channel).sustain;
      const auto index = static_cast<size_t>(channelIndex(channel));
      unheard.keysUp(channel, sustain);
      for (auto& g : groups) {
        if (groupHears(g, channel)) {
          lineFor(g, channel).keysUp(sustain);
          if (g.keyboard != nullptr) {
            g.keyboard->state->allNotesOff();
            g.keyboard->held[index].releaseAll(sustain);
          }
        }
        for (size_t i = 0; i < g.slots.size(); ++i) {
          voiceSlot& slot = g.slots[i];
          if (slot.keyChannel() != channel) continue;
          if (slot.keyDown) {
            slot.keyDown = false;
            if (!slot.stealing) g.voices[i]->keyDown(false);
            slot.heldBySustain = sustain;
          }
          releaseIfUnheld(slot); // also one that a controller started
        }
      }
    }

    void implementationObject::silenceChannel(int channel) {
      for (auto& g : groups) {
        for (size_t i = 0; i < g.slots.size(); ++i) {
          const voiceSlot& s = g.slots[i];
          if (s.keyChannel() == channel && (s.stealing || s.intent != SS_STOPPED)) cutSlot(g, i);
        }
      }
      releaseChannel(channel); // the keys, and what the pedals hold
    }

    void implementationObject::cutSlot(voiceGroup& group, size_t i) {
      voiceSlot& s = group.slots[i];
      s.keyDown = false;
      s.heldBySustain = false;
      s.heldBySostenuto = false;
      s.releaseAfterStart = false;
      s.slurAfterStart = false;
      s.line = nullptr;
      if (silent || (!s.stealing && s.intent == SS_WANTSTOPLAY)) { // nothing is heard here
        freeSlot(group, i);
        return;
      }
      if (!s.stealing) {
        s.stealing = true;
        s.stealPos = 0;
      }
      s.cut = true;
      s.pendNote = -1;
      s.pendChannel = voiceSlot::kNoChannel;
    }

    void implementationObject::freeSlot(voiceGroup& group, size_t i) {
      voiceSlot& s = group.slots[i];
      group.voices[i]->takenAway();
      s.intent = SS_STOPPED;
      s.note = -1;
      s.stealing = false;
      s.cut = false;
      s.stealPos = 0;
    }

    implementationObject::controllerTable implementationObject::startValues(int channel) const {
      controllerTable values{};
      for (const auto& g : groups)
        if (g.keyboard != nullptr && groupHears(g, channel))
          g.keyboard->state->startControllers(values.data());
      return values;
    }

    // Whether "reset all controllers" leaves controller `number` alone (RP-015): bank
    // select, volume, pan, the sound and the effect controllers, and the mode messages.
    // The fine halves of volume and pan go with them.
    static bool survivesReset(int number) {
      return number == 0 || number == 32 || number == 7 || number == 39 || number == 10 ||
             number == 42 || (number >= 70 && number <= 79) || (number >= 91 && number <= 95) ||
             number >= MIDI::CC_ALL_SOUND_OFF;
    }

    void implementationObject::resetControllers(int channel) {
      eachChannel(channel, [this](int c) {
        channelState& cs = channelFor(c);
        // RP-015 leaves the others to us: they are as if they never came.
        const controllerTable starts = startValues(c);
        for (int n = 0; n < 128; ++n) {
          if (survivesReset(n)) continue;
          cs.controller[static_cast<size_t>(n)] = starts[static_cast<size_t>(n)];
          cs.received.reset(static_cast<size_t>(n));
        }
        const auto set = [&cs](size_t number, Flt value) {
          cs.controller[number] = value;
          cs.received.set(number);
        };
        set(1, 0.f);
        set(11, 1.f);
        for (size_t n = 64; n <= 67; ++n)
          set(n, 0.f);
        for (size_t n = 98; n <= 101; ++n)
          set(n, 1.f);
        cs.parameterCoarse = cs.parameterFine = 127;
        cs.pitchWheel = 0.f;
        cs.aftertouch = 0.f;
        unheard.touch(c, -1, 0.f);
      });
      eachNote(channel, -1, [this](int of, noteExpression& expression, controllerTable* table) {
        expression.wheel = 0.f;
        expression.pressure = 0.f;
        if (table == nullptr) return;
        const Flt timbre = (*table)[kTimbreController]; // the note's own
        *table = channelFor(of).controller;
        (*table)[kTimbreController] = timbre;
      });
      // Last: a mono line that goes back starts its note with all this.
      eachChannel(channel, [this](int c) {
        handleSustain(c, false);
        handleSostenuto(c, false);
        handleSoftPedal(c, false);
      });
    }

    // ---- keyboard: pitch wheel / controllers / aftertouch / pedals --------

    implementationObject::noteExpression implementationObject::expressionOf(int channel) {
      const channelState& cs = channelFor(channel);
      const Flt timbre =
          cs.received.test(kTimbreController) ? cs.controller[kTimbreController] : kNoTimbre;
      return {cs.pitchWheel, cs.bendRange, cs.aftertouch, timbre, cs.ownTimbre};
    }

    void implementationObject::writeExpression(voiceGroup& group, size_t i) {
      const voiceSlot& s = group.slots[i];
      const noteExpression& own = s.expression;
      dspVoice& voice = *group.voices[i];
      Flt bend = own.wheel * own.range;
      Flt pressure = own.pressure;
      if (const int master = zones.masterOf(s.channel); master != 0) {
        const channelState& zone = channelFor(master);
        if (master != s.channel) bend += zone.pitchWheel * zone.bendRange;
        pressure = std::max(pressure, zone.aftertouch);
      }
      voice._pitchWheel.store(own.wheel, std::memory_order_relaxed);
      voice._pitchBend.store(bend, std::memory_order_relaxed);
      voice._hasBendRange.store(own.range >= 0.f, std::memory_order_relaxed);
      voice._aftertouch.store(pressure, std::memory_order_relaxed);
      voice._timbre.store(own.timbre, std::memory_order_relaxed);
    }

    template <typename Fn> void implementationObject::eachNote(int from, int note, Fn&& change) {
      const bool member = zones.isMember(from);
      const auto isFor = [&](int channel, int key) {
        return note == -1 ? zones.reaches(from, channel) : channel == from && key == note;
      };
      for (auto& g : groups) {
        for (size_t i = 0; i < g.slots.size(); ++i) {
          voiceSlot& s = g.slots[i];
          if (s.stealing && isFor(s.pendChannel, s.pendNote)) {
            if (!member || s.keyDown) change(s.pendChannel, s.pendExpression, nullptr);
            if (note != -1) continue; // not the old note's, also when that is the same key
          }
          if (s.intent == SS_STOPPED || s.detached || !isFor(s.channel, s.note)) continue;
          if (member && (s.stealing || !s.keyDown)) continue;
          change(s.channel, s.expression, zones.isMember(s.channel) ? &g.tables[i] : nullptr);
          writeExpression(g, i);
        }
      }
    }

    void implementationObject::primeVoice(voiceGroup& group, size_t i) {
      const voiceSlot& s = group.slots[i];
      const controllerTable& table = channelFor(s.channel).controller;
      if (zones.isMember(s.channel)) {
        group.tables[i] = table;
        group.voices[i]->controllers(group.tables[i].data());
      } else {
        group.voices[i]->controllers(table.data());
      }
      writeExpression(group, i);
    }

    void implementationObject::armVoice(voiceGroup& group, size_t i, Flt velocity) {
      voiceSlot& s = group.slots[i];
      dspVoice& voice = *group.voices[i];
      s.detached = false;
      voice.frequency(s.glide.now());
      voice.velocity(velocity);
      voice.keyDown(s.note >= 0);
      primeVoice(group, i); // start in tune (§5)
    }

    void implementationObject::handlePitchWheel(int channel, Flt value) {
      channelFor(channel).pitchWheel = value;
      // Forward to every voice currently sounding on this channel so a bend
      // moves the notes already down, not just future ones (§5).
      eachNote(channel, -1, [&](int of, noteExpression& expression, controllerTable*) {
        if (of == channel) expression.wheel = value;
      });
    }

    void implementationObject::handleController(int channel, int number, Flt value) {
      // Every CC is stored as the channel's last value for that number, where the
      // voices on the channel read it. The core does not itself map CCs to
      // synthesis parameters (that is the instrument/modulation-matrix concern,
      // #148); it only records them.
      if (number < 0 || number > 127) return;
      handleParameter(channel, number, value);
      const auto n = static_cast<size_t>(number);
      const bool timbre = number == kTimbreController;
      const bool member = zones.isMember(channel);
      // Of the controllers only the timbre is per note. The others are for a whole
      // zone, and one on a member channel must be ignored (RP-053 2.3.1).
      if (member && !timbre) return;
      const Flt previous = channelFor(channel).controller[n];
      eachChannel(channel, [&](int c) {
        channelState& cs = channelFor(c);
        if (timbre && c != channel && cs.ownTimbre) return;
        cs.controller[n] = value;
        cs.received.set(n);
        if (timbre) cs.ownTimbre = member;
      });
      if (timbre || zones.isMaster(channel)) {
        eachNote(channel, -1, [&](int of, noteExpression& expression, controllerTable* table) {
          if (timbre) {
            if (of != channel && expression.ownTimbre) return;
            expression.timbre = value;
            expression.ownTimbre = member;
          }
          if (table != nullptr) (*table)[n] = value;
        });
      }

      // CC 64/66/67 ARE the pedals (§5/§6). A raw CC crosses the same threshold
      // the typed pedal setters use.
      const bool down = value >= kPedalThreshold;
      switch (number) {
      case 64:
        eachChannel(channel, [&](int c) { handleSustain(c, down); });
        break;
      case 66:
        eachChannel(channel, [&](int c) { handleSostenuto(c, down); });
        break;
      case 67:
        eachChannel(channel, [&](int c) { handleSoftPedal(c, down); });
        break;
      // The channel mode messages (#1619), whatever their value.
      case MIDI::CC_ALL_SOUND_OFF:
        eachChannel(channel, [this](int c) { silenceChannel(c); });
        break;
      case MIDI::CC_RESET_ALL_CONTROLLERS:
        resetControllers(channel);
        break;
      case MIDI::CC_ALL_NOTES_OFF:
      case MIDI::CC_OMNI_MODE_OFF: // these four change no mode here, but they too are
      case MIDI::CC_OMNI_MODE_ON: // all notes off
      case MIDI::CC_MONO_MODE_ON:
      case MIDI::CC_POLY_MODE_ON:
        eachChannel(channel, [this](int c) { liftKeys(c); });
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
      eachNote(channel, note, [&](int of, noteExpression& expression, controllerTable*) {
        if (of == channel) expression.pressure = value;
      });
    }

    // ---- MPE zones and bend ranges (#1591) --------------------------------

    // The section numbers are those of the MPE specification, RP-053 version 1.0.

    void implementationObject::handleMpe(int lowerMembers, int upperMembers) {
      mpeZones next;
      next.configure(mpeZones::kUpperMaster, upperMembers);
      next.configure(mpeZones::kLowerMaster, lowerMembers); // last, so it goes first
      mpe =
          next.masterOf(mpeZones::kLowerMaster) != 0 || next.masterOf(mpeZones::kUpperMaster) != 0;
      changeZones(next);
      resetZoneRanges(mpeZones::kLowerMaster);
      resetZoneRanges(mpeZones::kUpperMaster);
    }

    void implementationObject::changeZones(const mpeZones& next) {
      std::bitset<kNumChannels + 1> moved;
      for (int c = 1; c <= kNumChannels; ++c)
        moved.set(static_cast<size_t>(c), next.masterOf(c) != zones.masterOf(c));
      if (moved.none()) return;
      const auto isMoved = [&moved](int channel) {
        return channel >= 1 && channel <= kNumChannels && moved.test(static_cast<size_t>(channel));
      };

      // §2.1.4: their notes stop, and their controls go back to where they start. What
      // still sounds of the notes keeps what it has.
      for (int c = 1; c <= kNumChannels; ++c)
        if (isMoved(c)) releaseChannel(c);
      for (auto& g : groups) {
        for (size_t i = 0; i < g.slots.size(); ++i) {
          voiceSlot& s = g.slots[i];
          if (s.intent == SS_STOPPED || s.detached || !isMoved(s.channel)) continue;
          if (!zones.isMember(s.channel)) {
            g.tables[i] = channelFor(s.channel).controller;
            g.voices[i]->controllers(g.tables[i].data());
          }
          s.detached = true;
        }
      }

      zones = next;
      for (int c = 1; c <= kNumChannels; ++c) {
        if (!isMoved(c)) continue;
        channelState fresh;
        fresh.parameterCoarse = channelFor(c).parameterCoarse;
        fresh.parameterFine = channelFor(c).parameterFine;
        fresh.controller = startValues(c);
        channelFor(c) = fresh;
      }
      // A member has the controllers and the pedals of its master.
      for (int c = 1; c <= kNumChannels; ++c) {
        if (!isMoved(c) || !zones.isMember(c)) continue;
        const channelState& master = channelFor(zones.masterOf(c));
        channelState& cs = channelFor(c);
        cs.sustain = master.sustain;
        cs.sostenuto = master.sostenuto;
        cs.softPedal = master.softPedal;
        cs.received = master.received;
        for (size_t i = 0; i < cs.controller.size(); ++i)
          if (cs.received[i]) cs.controller[i] = master.controller[i];
      }
      for (auto& g : groups)
        for (auto& s : g.slots)
          if (s.stealing && isMoved(s.pendChannel)) s.pendExpression = expressionOf(s.pendChannel);
    }

    void implementationObject::resetZoneRanges(int master) {
      if (!zones.isMaster(master)) return;
      const int member = master == mpeZones::kLowerMaster ? master + 1 : master - 1;
      handleBendRange(member, mpeZones::kMemberRange);
      handleBendRange(master, mpeZones::kMasterRange);
    }

    void implementationObject::handleBendRange(int channel, Flt semitones) {
      semitones = semitones > 0.f ? std::min(semitones, kMaxBendRange) : 0.f; // also for NaN
      const auto set = [&](int c) {
        channelFor(c).bendRange = semitones;
        eachNote(c, -1, [&](int of, noteExpression& expression, controllerTable*) {
          if (of == c) expression.range = semitones;
        });
      };
      if (!zones.isMember(channel)) {
        set(channel);
        return;
      }
      // §2.4: all members of a zone have the range that was set last on any of them.
      const int master = zones.masterOf(channel);
      eachChannel(master, [&](int c) {
        if (c != master) set(c);
      });
    }

    void implementationObject::handleParameter(int channel, int number, Flt value) {
      channelState& cs = channelFor(channel);
      const int data = static_cast<int>(std::lround(std::clamp(value, 0.f, 1.f) * 127.f));
      switch (number) {
      case 101:
        cs.parameterCoarse = data;
        return;
      case 100:
        cs.parameterFine = data;
        return;
      case 98:
      case 99: // a parameter that is not registered: what follows is for that
        cs.parameterCoarse = cs.parameterFine = 127;
        return;
      case 6:
      case 38:
        break;
      default:
        return;
      }
      if (cs.parameterCoarse != 0) return;
      const bool coarse = number == 6;
      if (cs.parameterFine == 0) { // the bend range: semitones, and then cents
        if (coarse) {
          handleBendRange(channel, static_cast<Flt>(data));
        } else if (cs.bendRange >= 0.f) {
          handleBendRange(channel, std::floor(cs.bendRange) + static_cast<Flt>(data) / 100.f);
        }
      } else if (cs.parameterFine == 6 && coarse && mpe &&
                 (channel == mpeZones::kLowerMaster || channel == mpeZones::kUpperMaster)) {
        // §2.1.1: the zone of this master channel, as its number of members.
        mpeZones next = zones;
        next.configure(channel, data);
        changeZones(next);
        resetZoneRanges(channel);
      }
    }

    void implementationObject::handleSustain(int channel, bool down) {
      channelState& cs = channelFor(channel);
      cs.sustain = down;
      if (down) return; // pedal down: future NOTE_OFFs defer — nothing to do now
      // Pedal up: drop the sustain claim on every voice on this channel; any
      // whose key is up (and not still held by sostenuto) releases now.
      unheard.sustainUp(channel);
      ++eventCounter;
      for (auto& g : groups) {
        if (groupHears(g, channel)) {
          noteLine& line = lineFor(g, channel);
          const int at = lineSlot(g, line);
          if (at >= 0) {
            const voiceSlot& s = g.slots[static_cast<size_t>(at)];
            if (s.heldBySustain && !s.keyDown && !s.heldBySostenuto) goBack(g, line, channel);
          }
          line.held.sustainUp();
        }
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
          if (groupHears(g, channel)) {
            lineFor(g, channel).sostenutoDown();
            lineFor(g, channel).held.sostenutoDown();
          }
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
      ++eventCounter;
      for (auto& g : groups) {
        if (groupHears(g, channel)) {
          noteLine& line = lineFor(g, channel);
          line.sostenutoUp();
          const int at = lineSlot(g, line);
          if (at >= 0) {
            const voiceSlot& s = g.slots[static_cast<size_t>(at)];
            if (s.heldBySostenuto && !s.keyDown && !s.heldBySustain) goBack(g, line, channel);
          }
          line.held.sostenutoUp();
        }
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
                                           Flt velocity, const pitchGlide& glide,
                                           SOUND_STATUS intent) {
      voiceSlot& s = group.slots[i];
      s.note = note;
      s.channel = channel;
      s.age = ++ageCounter;
      s.keyDown = note >= 0;
      s.heldBySustain = false;
      s.heldBySostenuto = false;
      s.releaseAfterStart = false;
      s.releaseNotified = false;
      s.glide = glide;
      s.line = nullptr;
      s.expression = expressionOf(channel);
      armVoice(group, i, velocity);
      if (group.keyboard != nullptr) group.voices[i]->noteStarting(*group.keyboard->state);
      // Seed the note's position from its handler (#170) — a full re-init,
      // since this slot may have played before; else the aggregate origin.
      // Reset the panner so the new note pans clean from its own direction.
      if (positionHandler* h = handlerFor(group, i)) {
        s.position = h->noteOn(buildContext(group, i));
        if (intent == SS_WANTSTOPLAY) s.panner.reset();
      } else {
        s.position = Pos(0.f);
      }
      s.intent = intent;
    }

    int implementationObject::oldestSlot(const voiceGroup& group, bool stealing) {
      int found = -1;
      bool foundReleased = false;
      uint64_t foundAge = UINT64_MAX;
      for (size_t i = 0; i < group.slots.size(); ++i) {
        const voiceSlot& s = group.slots[i];
        if (s.stealing != stealing) continue;
        const bool released = s.isReleased();
        if (released == foundReleased ? s.keyAge() < foundAge : released) {
          found = static_cast<int>(i);
          foundReleased = released;
          foundAge = s.keyAge();
        }
      }
      return found;
    }

    int implementationObject::allocateInGroup(voiceGroup& group, int channel, int note,
                                              Flt velocity, const pitchGlide& glide) {
      // 1. Prefer a free (STOPPED) slot.
      for (size_t i = 0; i < group.slots.size(); ++i) {
        const voiceSlot& s = group.slots[i];
        if (!s.stealing && s.intent == SS_STOPPED) {
          startInSlot(group, i, channel, note, velocity, glide);
          return static_cast<int>(i);
        }
      }

      // 2. A voice that all sound off silences: it is free after its fade.
      for (size_t i = 0; i < group.slots.size(); ++i) {
        if (!group.slots[i].cut) continue;
        waitInSlot(group, i, channel, note, velocity, glide);
        return static_cast<int>(i);
      }

      // 3. No free slot — steal. While every voice is in a steal fade, take the
      //    place of a note that waits for one: it has not sounded yet (#1527).
      int stealIdx = oldestSlot(group, false);
      if (stealIdx < 0) stealIdx = oldestSlot(group, true);
      if (stealIdx < 0) return -1; // a group without voices

      // The old note has not had its first block: nothing of it sounds, so there
      // is nothing to fade. Its voice could not fade it either, since
      // noteStarting() replaces what the note was to start with (#1501).
      const voiceSlot& stolen = group.slots[static_cast<size_t>(stealIdx)];
      if (!stolen.stealing && stolen.intent == SS_WANTSTOPLAY) {
        startInSlot(group, static_cast<size_t>(stealIdx), channel, note, velocity, glide);
      } else {
        waitInSlot(group, static_cast<size_t>(stealIdx), channel, note, velocity, glide);
      }
      return stealIdx;
    }

    void implementationObject::waitInSlot(voiceGroup& group, size_t i, int channel, int note,
                                          Flt velocity, const pitchGlide& glide) {
      voiceSlot& s = group.slots[i];
      // Begin the click-free steal: keep the old note rendering, fade it out,
      // and record the new note to arm when the fade completes. A fade that runs
      // already goes on; nothing of the note that waited for it stays.
      if (!s.stealing) {
        s.stealing = true;
        s.stealPos = 0;
      }
      s.cut = false;
      s.pendNote = note;
      s.pendChannel = channel;
      s.pendVelocity = velocity;
      s.pendAge = ++ageCounter;
      s.pendPosition = Pos(0.f);
      s.pendExpression = expressionOf(channel);
      s.pendGlide = glide;
      s.line = nullptr;
      // The key state is the new note's from here on, so that a note-off or a
      // pedal during the fade reaches it (#1488).
      s.keyDown = note >= 0;
      s.heldBySustain = false;
      s.heldBySostenuto = false;
      s.releaseAfterStart = false;
      s.slurAfterStart = false;
      // Now, not when the fade completes: a key switch may follow before that.
      if (group.keyboard != nullptr) group.voices[i]->noteStarting(*group.keyboard->state);
    }

  } // namespace SYNTH
} // namespace YSE
