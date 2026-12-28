/*
  ==============================================================================

    synthImplementation.h
    Audio-thread implementation object for the YSE::synth subsystem.

    Owns the voice groups, the per-impl lock-free note inbox, the aggregate
    output source, the voice allocator (with the #151 stealing policy) and the
    OBJECT_* lifecycle. Implements §2 / §4 / §8 / §9 of
    docs/design/synth_core.md.

    Threading:
      * control thread  — sendMessage() (push inbox), addVoiceGroup() (record
                          a pending group request under buildMutex).
      * setup pool      — setup() clones voices under buildMutex. The ONLY place
                          voices are allocated.
      * audio thread    — renderBlock() (via outputSource::process): drains the
                          inbox, runs the keyboard/allocator, drives every voice
                          and mixes, all allocation-free and lock-free.
                          endBlock() (via the manager, after every block): drains
                          the inbox when the sound was not rendered (#1502).

    Invariant (issue #828): the aggregate bed `output.samples` is resized ONLY
    by the constructor (before this impl is reachable from the render path) or
    by the render thread itself. Everything else the render path reads —
    voices, handlers, panners, the fader scratch — is published by setup()'s
    OBJECT_SETUP release store and so may be built on the setup pool; the bed
    cannot be, because renderBlock()'s pre-ready branch and the owning sound's
    toChannels() both touch it before that store is ever observed.

  ==============================================================================
*/

#ifndef YSE_SYNTH_SYNTHIMPLEMENTATION_H
#define YSE_SYNTH_SYNTHIMPLEMENTATION_H

#include <array>
#include <atomic>
#include <bitset>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

#include "../classes.hpp"
#include "../dsp/dspObject.hpp"
#include "../dsp/panner.hpp"
#include "../headers/enums.hpp"
#include "../headers/types.hpp"
#include "../utils/lfQueue.hpp"
#include "../utils/vector.hpp"
#include "dspVoice.hpp"
#include "heldNotes.hpp"
#include "lostReleases.hpp"
#include "mpeZones.hpp"
#include "noteLine.hpp"
#include "positionHandler.hpp"
#include "synth.hpp"
#include "synthMessage.h"
#include "unheardNotes.hpp"

namespace YSE {
  namespace INTERNAL {
    // The manager job templates befriended below (defined in managerJobs.hpp).
    template <typename Manager> class managerSetupJob;
    template <typename Manager> class managerDeleteJob;
  } // namespace INTERNAL

  namespace SYNTH {

    /** Audio-thread note-rewrite hook (§7). A free function / captureless
        lambda that may rewrite note number and velocity in place before the
        keyboard state and allocator see the event. Deliberately a plain
        function pointer so it carries no heap closure the audio thread would
        have to reason about. */
    using NoteCallback = void (*)(bool noteOn, float* noteNumber, float* velocity);

    /**
        Internal counterpart of a ``YSE::synth``. Created and destroyed by the
        SYNTH::managerObject; the user never touches one directly.
    */
    class implementationObject {
    public:
      explicit implementationObject(interfaceObject* head);
      ~implementationObject();

      // ---- control thread -------------------------------------------------

      /** Push a note/control message onto the SPSC inbox (control thread). When
          it is full the message is dropped, but one that lets a note go still
          arrives (issue #1502). */
      void sendMessage(const messageObject& message);

      /** Install (or clear, with nullptr) the audio-thread onNoteEvent hook.
          Set directly via an atomic pointer — it never crosses the inbox (§7).
          Called on the control thread; acquire-loaded on the audio thread. */
      void setNoteCallback(NoteCallback func);

      /** Record a pending voice-group request. The clones themselves are built
          later, on the setup pool, in setup(). Rejected (with a warning) once
          the synth is attached to a sound (issue #1336). Called on the control
          thread; guarded by buildMutex against the setup pool. */
      void addVoiceGroup(dspVoice* prototype, int numVoices, int channel, int lowestNote,
                         int highestNote);

      /** The number of groups addVoiceGroup() has recorded, whether setup() has
          built them or not. Control thread, like the call that adds them. */
      int getNumGroups() const;

      /** The parameters of the voices of group `group`, or null when it has none
          or there is no such group (issue #1586). Control thread. */
      std::shared_ptr<voiceParameters> getParameterList(int group) const;

      /** Record the position-handler prototype to clone once per voice slot in
          setup() (#170). nullptr clears it. Rejected (with a warning) after
          attach, like addVoiceGroup — the audio thread reads the handlers
          lock-free once built. Control thread; guarded by buildMutex. */
      void setPositionHandler(positionHandler* prototype);

      /** Total allocated voices across every group. Thread-safe. */
      int getNumVoices() const;

      // ---- keyboard-state introspection -----------------------------------
      // Read the last-seen per-channel keyboard values. Intended for tests and
      // future C-API/metering readback; all audio-thread state, read here
      // without synchronisation is a best-effort snapshot. channel is 1..16.
      Flt getChannelPitchWheel(int channel) const;
      Flt getChannelController(int channel, int number) const;
      Flt getChannelAftertouch(int channel) const;
      bool getSustain(int channel) const;
      bool getSostenuto(int channel) const;
      bool getSoftPedal(int channel) const;
      // Current position of a voice sounding (channel, note), or the origin if
      // none is. Best-effort audio-thread snapshot (like the getters above);
      // intended for tests and future C-API/metering readback (#170/#171).
      Pos getVoicePosition(int channel, int note) const;

      // ---- attachment -----------------------------------------------------

      /** The aggregate source the owning ``YSE::sound`` renders. */
      DSP::dspSourceObject& getOutputSource();

      // ---- lifecycle (manager + job templates) ----------------------------

      /** Mark this synth as attached to a sound (control thread, from
          sound::create(synth&)). Attaching is what seals the voice groups: the
          setup pool never claims an unattached synth, so every addVoices()
          made before the attach is cloned (issue #1177), and every one made
          after it is rejected (issue #1336). */
      void markAttached();

      /** Whether voice groups and the position handler are sealed: the synth
          is attached to a sound (or, as a backstop, already set up). From the
          attach on, addVoiceGroup() and setPositionHandler() are rejected —
          the cut-off does not depend on when the setup pass runs (issue
          #1336). Thread-safe. */
      bool isSealed() const;

      /** Whether the setup pool may claim this impl now: OBJECT_CREATED and
          attached to a sound (issue #1177). Audio thread, to decide whether a
          setup job is worth queueing. */
      bool awaitsSetup() const;

      /** Atomically claim OBJECT_CREATED -> OBJECT_SETTING_UP for the setup
          pool (used by INTERNAL::managerSetupJob). Fails for an impl that is
          not attached to a sound yet (issue #1177). */
      bool tryClaimForSetup();

      /** Audio thread: move a never-attached impl whose interface is gone
          straight from OBJECT_CREATED to OBJECT_DELETE. It was never set up
          and no sound ever held its output, so nothing references it. False
          if it is attached, still owned, or was claimed meanwhile (#1177). */
      bool tryRetireUnattached();

      /** Setup-pool entry point: clone the pending voice groups. Publishes
          OBJECT_SETUP on completion. */
      void setup();

      /** Promote OBJECT_SETUP -> OBJECT_READY (audio thread). */
      bool readyCheck();

      /** Audio-thread lifecycle tick: detects interface teardown and flags
          the impl for release. */
      void sync();

      /** Audio thread, after each block that the engine renders. When the sound
          did not render this synth in it (paused, stopped, virtual, gone), read
          the inbox: the keys, pedals and controllers go on, but no note starts
          (issue #1502). */
      void endBlock();

      void removeInterface();
      OBJECT_IMPLEMENTATION_STATE getStatus();
      void setStatus(OBJECT_IMPLEMENTATION_STATE value);

      /** Control thread: a player bound to this synth takes a reference
          (issue #1181). The impl is not freed while any player holds one, so
          a player can still flush its note-offs here after the synth
          interface is gone. A releaseQueue entry takes the same reference
          (issue #1442). */
      void retainPlayer() {
        playerRefs.fetch_add(1, std::memory_order_relaxed);
      }

      /** Audio thread: a retiring player drops its reference, after its last
          push into the inbox. The release order publishes that push to the
          delete job's acquire load in canBeDeleted() (issue #1181). */
      void releasePlayer() {
        playerRefs.fetch_sub(1, std::memory_order_release);
      }

      /** Predicate for the delete job's remove_if. An impl a player still
          references stays until that player has retired (issue #1181). */
      static bool canBeDeleted(const implementationObject& impl) {
        return impl.objectStatus.load(std::memory_order_acquire) == OBJECT_DELETE &&
               impl.playerRefs.load(std::memory_order_acquire) == 0;
      }

      /** Predicate for the audio-thread toLoad scrub: an impl that is already
          ready/released/deleted no longer belongs in the loading list. */
      static bool canBeRemovedFromLoading(const implementationObject* impl) {
        OBJECT_IMPLEMENTATION_STATE s = impl->objectStatus.load(std::memory_order_acquire);
        return s == OBJECT_READY || s == OBJECT_RELEASE || s == OBJECT_DELETE;
      }

    private:
      // ---- aggregate output source ---------------------------------------
      // The single dspSourceObject the owning sound renders. Its process() is
      // the synth's per-block heartbeat; it simply forwards to renderBlock().
      class outputSource : public DSP::dspSourceObject {
      public:
        outputSource(implementationObject& owner, Int channels)
          : dspSourceObject(channels), owner(owner) {}
        void process(SOUND_STATUS& masterIntent) override {
          owner.renderBlock(masterIntent);
        }
        void frequency(Flt) override {} // no-op: notes carry pitch
      private:
        implementationObject& owner;
      };

      // ---- voice bookkeeping ---------------------------------------------
      // The controllers a voice reads, by number.
      using controllerTable = std::array<Flt, 128>;
      static constexpr int kTimbreController = 74;
      static constexpr Flt kNoTimbre = 0.5f; // until one is received

      // What a note has from its own channel (issue #1591). In a zone the voice gets
      // that combined with the values of the master: writeExpression().
      struct noteExpression {
        Flt wheel = 0.f; // [-1, 1]
        Flt range = -1.f; // semitones of a full turn of the wheel; below 0 = the voice's
        Flt pressure = 0.f; // [0, 1]
        Flt timbre = kNoTimbre; // [0, 1]
        bool ownTimbre = false; // received on the member channel, not from the master
      };

      // Per-voice slot state owned and mutated only on the audio thread.
      struct voiceSlot {
        SOUND_STATUS intent = SS_STOPPED; // this voice's gate (passed to process)
        int note = -1; // MIDI note sounding here (-1 = free)
        int channel = 0; // channel that triggered it
        uint64_t age = 0; // allocation stamp; smaller = older
        // ---- keyboard / pedal bookkeeping (§5) ----
        // A sounding voice is released (intent -> SS_WANTSTOSTOP) only once its
        // key is up AND no pedal still claims it. keyDown tracks the physical
        // key; heldBySustain / heldBySostenuto track a pedal deferring release.
        // While the slot is `stealing`, these and releaseAfterStart belong to the
        // NEW note: the keyboard no longer acts on the old one.
        bool keyDown = false; // physical key is down (NOTE_ON..NOTE_OFF)
        bool heldBySustain = false; // sustain pedal is deferring this release
        bool heldBySostenuto = false; // captured + deferred by the sostenuto pedal
        // Let go before its first block: the note starts, then releases (#1488).
        bool releaseAfterStart = false;
        // The next note is slurred to the one that waits for the steal fade: its
        // voice is told once it has that note (#1474).
        bool slurAfterStart = false;
        // Position handler edge tracking (#170): set once onRelease() has fired
        // for this note's release, cleared when the slot is (re-)armed. Keeps
        // onRelease a single edge call however many times the slot is scanned.
        bool releaseNotified = false;
        // engine-owned declick for click-free stealing
        bool stealing = false; // fading the OLD note out before re-arming
        // All sound off (issue #1619): that fade runs, but no note waits for it, and
        // the voice is free after it. pendChannel is then kNoChannel.
        bool cut = false;
        static constexpr int kNoChannel = -1;
        int stealPos = 0; // samples elapsed into the steal fade
        int pendNote = 0; // the NEW note to arm once the fade completes
        int pendChannel = 0;
        Flt pendVelocity = 0.f;
        uint64_t pendAge = 0;
        // Where it starts and with what expression: messages can address it before
        // the fade completes (#1500).
        Pos pendPosition{0.f};
        noteExpression pendExpression;
        // The pitch of the note, and of the one that waits (issue #1588).
        pitchGlide glide;
        pitchGlide pendGlide;
        // The mono line whose note this is, or null (issue #1588).
        noteLine* line = nullptr;
        noteExpression expression;
        // The channel went to another zone, or left one: nothing on it is for the note
        // that sounds here any more (issue #1591).
        bool detached = false;
        // Whether that note waits here.
        bool isWaiting(int onChannel, int onNote) const {
          return stealing && pendChannel == onChannel && pendNote == onNote;
        }
        // The note the keyboard and the pedals act on: the one that waits for a
        // steal fade, else the one sounding here.
        int keyNote() const {
          return stealing ? pendNote : note;
        }
        int keyChannel() const {
          return stealing ? pendChannel : channel;
        }
        uint64_t keyAge() const {
          return stealing ? pendAge : age;
        }
        // Whether its key or a pedal holds that note, and it sounds.
        bool isHeld() const {
          return (keyDown || heldBySustain || heldBySostenuto) &&
                 (stealing || intent != SS_STOPPED);
        }
        // Whether that note is let go, also when it has to start first.
        bool isReleased() const {
          return releaseAfterStart || (!stealing && intent == SS_WANTSTOSTOP);
        }
        // Whether that note has not been heard yet.
        bool isUnheard() const {
          return stealing || intent == SS_WANTSTOPLAY || intent == SS_WANTSTORESTART;
        }
        // ---- per-note 3D positioning (issue #169, Route 2) ----
        // The voice's current position, consumed by its panner. With no position
        // handler attached (this epic is infrastructure only — handlers land in
        // #170) it stays at the origin, so every voice spreads at the listener-
        // relative centre. panner spreads this voice's mono output across the
        // device-width aggregate bed; both are built on the setup pool.
        Pos position{0.f};
        DSP::panner panner;
      };

      // The keys an instrument remembers (key switches, issue #1471), for voice
      // types that ask for it. Built in setup(), then audio thread only.
      struct groupKeyboard {
        std::unique_ptr<keyboardState> state;
        uint64_t heard = 0; // the last event reported to `state`
        int heardNote = -1; // and its note
        uint64_t startsSeen = 0; // the start values the channels have (#1480)
        bool sounds = false; // what `state` answered to it
        bool slurred = false; // whether that note was slurred to the one before
        std::array<heldNotes, 16> held; // per MIDI channel (issue #1474)
        // While startUnheard() runs, per channel: the note from before the silence
        // that a note started by it is slurred to, or -1 (issue #1502).
        std::array<int, 16> resumedFrom{};
      };

      // A group is one addVoices() call: n identical voices with a channel
      // filter and note range. Allocation is always within a matching group.
      struct voiceGroup {
        std::vector<std::unique_ptr<dspVoice>> voices;
        std::vector<voiceSlot> slots; // parallel to voices
        // Per-slot position handler (#170). Either empty (no handler attached —
        // every voice uses the aggregate position) or exactly one clone per
        // voice slot, parallel to voices/slots. Built on the setup pool.
        std::vector<std::unique_ptr<positionHandler>> handlers;
        // Parallel to voices: the controllers of a note on a member channel of an MPE
        // zone. Those of the master, and its own timbre, which stays as it is once the
        // key is up (issue #1591).
        std::vector<controllerTable> tables;
        // Null for voices that need none. Shared by the groups that play the
        // same instrument on the same channel, so a split instrument has one.
        std::shared_ptr<groupKeyboard> keyboard;
        // One for each channel it hears (issue #1588), or can hear as an MPE zone:
        // lineFor(). Built in setup(), and never resized: the slots point at them.
        std::vector<noteLine> lines;
        bool follows = true; // dspVoice::followsPitch()
        int channel = 0; // 0 = omni
        int lowNote = 0;
        int highNote = 127;
      };

      // A not-yet-built group, recorded by addVoiceGroup() and consumed by
      // setup(). Holds a raw prototype pointer the caller must keep alive.
      struct groupRequest {
        dspVoice* prototype;
        int numVoices;
        int channel;
        int lowNote;
        int highNote;
      };

      // ---- per-channel keyboard state (§5) -------------------------------
      // One entry per MIDI channel (1..16). Owned and mutated only on the audio
      // thread (written in parseMessage, read while allocating / delivering).
      // Fixed-size — no allocation on any control path.
      struct channelState {
        bool sustain = false; // CC 64 held
        bool sostenuto = false; // CC 66 held
        bool softPedal = false; // CC 67 held
        Flt pitchWheel = 0.f; // last wheel value, [-1, 1]
        Flt aftertouch = 0.f; // last channel-wide pressure, [0, 1]
        // Last value of each CC, [0, 1], the pedals' too. The voices on the
        // channel read it in place (dspVoice::getController), but for those on a
        // member channel of an MPE zone (voiceGroup::tables).
        controllerTable controller{};
        // Those that a message set: they have no start value any more (#1480).
        std::bitset<128> received;
        // Semitones of a full turn of the pitch wheel; below 0 = none was set, so
        // each voice has its own (issue #1591).
        Flt bendRange = -1.f;
        // A member channel got a timbre itself: that of the master does not count.
        bool ownTimbre = false;
        // The registered parameter that controllers 6 and 38 set. 127, 127 is none.
        int parameterCoarse = 127;
        int parameterFine = 127;
      };
      static constexpr int kNumChannels = 16;
      // Map a MIDI channel (1..16) to a channels[] index, clamped so a stray
      // channel value can never index out of bounds on the audio thread.
      static int channelIndex(int channel) {
        if (channel < 1) return 0;
        if (channel > kNumChannels) return kNumChannels - 1;
        return channel - 1;
      }
      channelState& channelFor(int channel) {
        return channels[channelIndex(channel)];
      }
      // Call `apply` with `channel`, and when it is the master channel of an MPE zone
      // with each of its members too.
      template <typename Fn> void eachChannel(int channel, Fn&& apply) const {
        apply(channel);
        if (!zones.isMaster(channel)) return;
        for (int c = 1; c <= kNumChannels; ++c)
          if (c != channel && zones.masterOf(c) == channel) apply(c);
      }

      // ---- audio-thread render path --------------------------------------
      // Current device output width, floored at 1 so the bed is never
      // zero-width in a headless / pre-init build.
      static int deviceWidth();
      // Size the aggregate bed (`output.samples`) to `no` device channels.
      // THREADING (issue #828): callable ONLY from the constructor — before
      // this impl is reachable from the render path — or from the render
      // thread itself. The setup pool must never call it: renderBlock()'s
      // pre-ready branch and the owning sound's toChannels() both read the bed
      // before OBJECT_SETUP is published, so a resize from a third thread is a
      // use-after-free on the audio thread.
      void sizeOutputBed(int no);
      // Size every voice's panner and the fader scratch to `no` channels and
      // record `builtForOutputs`. Safe on the setup pool: this state is read
      // only from renderBlock()'s ready branch, i.e. strictly after the
      // OBJECT_SETUP release store.
      void sizeVoiceState(int no);
      // Render-thread-only re-sync of bed + voice state to the current device
      // width. A no-op in the steady state (one int compare); on a device
      // restart it re-sizes, which allocates — the same accepted
      // device-restart exception the engine makes in deviceManager
      // (master->resize(true)). Never allocates at note rate.
      void ensureDeviceWidth();
      void renderBlock(SOUND_STATUS& masterIntent);
      // Add a block of every active voice to the bed.
      void renderVoices();
      // Apply every message that was sent, and what lostReleases keeps.
      void readMessages();
      // The sound is silent, or is after this block: read the messages, but start
      // no note. `stop` also frees the voices (issue #1502).
      void readSilently(bool stop);
      // The sound renders again: start the notes that are still held.
      void startUnheard();
      void parseMessage(const messageObject& message);
      void handleNoteOn(int channel, int note, Flt velocity);
      // Allocate a voice in every group that plays the note.
      void startNote(int channel, int note, Flt velocity);
      void handleNoteOff(int channel, int note);
      // Its key went up, with the sustain pedal down or not.
      void keyUp(int channel, int note, bool sustain);
      void handleAllNotesOff(int channel);
      // The same for one channel, whatever its zone. 0 = all.
      void releaseChannel(int channel);
      // ---- the channel mode messages (issue #1619), each for one channel ----
      // All notes off as MIDI has it: every key goes up, and the pedals keep what they
      // hold.
      void liftKeys(int channel);
      // All sound off: every voice fades out as when it is stolen.
      void silenceChannel(int channel);
      // The note of slot i, or the one that waits there, goes. What is heard fades out.
      void cutSlot(voiceGroup& group, size_t i);
      // The voice of slot i stops where it is.
      static void freeSlot(voiceGroup& group, size_t i);
      // Reset all controllers, for the whole zone when `channel` is its master.
      void resetControllers(int channel);
      // What the controllers of a channel are before the first message.
      controllerTable startValues(int channel) const;
      // keyboard / controller ops (§5 / §6)
      void handlePitchWheel(int channel, Flt value);
      void handleController(int channel, int number, Flt value);
      void handleAftertouch(int channel, int note, Flt value);
      // per-note positioning ops (#170)
      void handleHandlerParam(int index, Flt value);
      void handleNotePosition(int channel, int note, const Pos& pos);
      // the legato mode (issue #1474), times in seconds
      void handleLegato(bool on, Flt offset, Flt crossfade, Flt glide);

      // ---- MPE zones and bend ranges (issue #1591) -----------------------
      void handleMpe(int lowerMembers, int upperMembers);
      void handleBendRange(int channel, Flt semitones);
      // Controllers 6, 38 and 98 to 101 choose a parameter and set it.
      void handleParameter(int channel, int number, Flt value);
      // The channels that enter or leave a zone start afresh.
      void changeZones(const mpeZones& next);
      // The bend ranges that a zone starts with.
      void resetZoneRanges(int master);
      // The expression of a note that starts on the channel now.
      noteExpression expressionOf(int channel);
      // Give the voice of slot i its expression, with that of its zone.
      void writeExpression(voiceGroup& group, size_t i);
      // Call `change` with each note that a message on `from` is for, and pass the
      // result on to its voice: the notes on that channel, and for a master channel
      // those of its zone. A note on a member channel hears that channel until its key
      // comes up, and the master until it ends (RP-053 3.3.3). `note` is one key of the
      // channel, or -1. `change` gets the channel of the note, its expression, and its
      // own controllers or null.
      template <typename Fn> void eachNote(int from, int note, Fn&& change);

      // ---- mono modes and glides (issue #1588) ---------------------------
      // The line of a group on a channel it hears. Channels other than 1..16
      // share one.
      static noteLine& lineFor(voiceGroup& group, int channel) {
        const bool own = group.lines.size() > 1 && channel >= 1 && channel <= kNumChannels;
        return group.lines[own ? static_cast<size_t>(channel) : 0];
      }
      // The slot that plays the line, or -1 when nothing of it sounds.
      static int lineSlot(const voiceGroup& group, const noteLine& line);
      // The line goes to a note: on the voice it has when that can follow, else on
      // another one. `restart` restarts the envelopes; `held` is whether another
      // note was held.
      void moveLine(voiceGroup& group, noteLine& line, int channel, int note, Flt velocity,
                    bool restart, bool held);
      // The note of the line was let go: go to the key with priority of those that
      // are still down, if there is any.
      void goBack(voiceGroup& group, noteLine& line, int channel);
      // The line leaves its note in slot i, which is released.
      void leaveSlot(voiceGroup& group, size_t i);
      // Another note in the place of the one in slot i, which keeps its position.
      void replaceNote(voiceGroup& group, size_t i, int channel, int note, Flt velocity,
                       const pitchGlide& glide);
      // After a silence: what was let go in it ends or goes back now.
      void settleLines();
      // The pitch of a note that starts on the line now. `held`: see moveLine().
      pitchGlide glideTo(const voiceGroup& group, noteLine& line, int note, bool held) const;
      // Slot i got the note that the next one on the line glides from.
      static void noteStarted(const voiceGroup& group, noteLine& line, int i);
      // Set the pitch of the next block and move the glide on past it.
      static void moveGlide(dspVoice& voice, pitchGlide& glide, int blockLen);
      // Fill a voiceContext for the handler paired with slot i of `group`.
      // Reads the voice's live note atomics and the channel/handler-param state.
      voiceContext buildContext(voiceGroup& group, size_t i);
      // The handler paired with slot i, or nullptr when no handler is attached.
      static positionHandler* handlerFor(voiceGroup& group, size_t i) {
        return group.handlers.empty() ? nullptr : group.handlers[i].get();
      }
      void handleSustain(int channel, bool down);
      void handleSostenuto(int channel, bool down);
      void handleSoftPedal(int channel, bool down);
      // Release a slot only if its key is up and no pedal still claims it. A note
      // that has not started yet releases after its first block. In a silence the
      // note of a mono line waits for settleLines().
      void releaseIfUnheld(voiceSlot& slot) const;
      // Give the voice of slot i the expression of its slot, and the controllers of
      // its channel.
      void primeVoice(voiceGroup& group, size_t i);
      // Hand the voice of slot i its note: pitch, velocity, key and channel. A note of
      // -1 is a voice that a controller started.
      void armVoice(voiceGroup& group, size_t i, Flt velocity);
      // Tell the instruments on the channel that a controller moved; one may
      // start a voice for it (issue #1472).
      void hearController(int channel, int number, Flt value, Flt previous);
      // Start a note in slot i at the next block. Nothing may sound there, unless
      // `intent` is SS_WANTSTORESTART: then it goes on from what does.
      void startInSlot(voiceGroup& group, size_t i, int channel, int note, Flt velocity,
                       const pitchGlide& glide, SOUND_STATUS intent = SS_WANTSTOPLAY);
      // Fade out what sounds in slot i and start a note there after that, in the
      // place of one that waited for it already.
      void waitInSlot(voiceGroup& group, size_t i, int channel, int note, Flt velocity,
                      const pitchGlide& glide);
      // The slot whose note gives way first: the oldest that is released, else the
      // oldest. Of the slots in a steal fade, that is the note that waits, or of
      // the others. -1 when there is none.
      static int oldestSlot(const voiceGroup& group, bool stealing);
      // note == -1: started by a controller, so no key holds it. Returns the slot,
      // or -1 when the group has no voices.
      int allocateInGroup(voiceGroup& group, int channel, int note, Flt velocity,
                          const pitchGlide& glide);
      void freeAllVoices();
      // Setup pool: the keyboard state of a group under construction.
      std::shared_ptr<groupKeyboard> keyboardFor(const voiceGroup& group) const;
      // The instrument of the group may want other start values for its
      // controllers since the last note (#1480).
      void updateStartControllers(voiceGroup& group);
      // Report the current NOTE_ON to the group's keyboard state, once however
      // many groups share it. False when the key sounds nothing. `takesLine` is
      // false for a key without priority in a mono mode, which is not to be heard.
      bool hearNoteOn(voiceGroup& group, int channel, int note, Flt velocity,
                      bool takesLine = true);
      // How `note` follows the held notes of the instrument (issue #1474).
      noteLink linkFor(const groupKeyboard& keyboard, int channel, int note) const;
      // The next note is slurred to the held notes of the instrument on the
      // channel: their voices fade out.
      void slurAway(const groupKeyboard& keyboard, int channel, int note);
      // The same for the notes that startUnheard() started just before it. They
      // have not sounded, so they just go.
      void dropStarted(const groupKeyboard& keyboard, int channel);
      // Fill the per-voice fader scratch: all-ones for a normal voice, or the
      // declining steal ramp for a voice being stolen (issue #169). Consumed by
      // panner.spread() as its per-sample gain envelope.
      void fillUnitFader(int blockLen);
      void fillStealFader(const voiceSlot& slot, int blockLen);

      // A group on the master channel of an MPE zone plays all of the zone.
      bool groupHears(const voiceGroup& group, int channel) const {
        return group.channel == 0 || zones.reaches(group.channel, channel);
      }
      bool groupMatches(const voiceGroup& group, int channel, int note) const {
        return groupHears(group, channel) && note >= group.lowNote && note <= group.highNote;
      }

      // Intrusive manager-list link (issue #194): threads this impl through the
      // manager's audio-thread toLoad/inUse lists (mutually exclusive).
      implementationObject* _mgrNext = nullptr;

      std::atomic<interfaceObject*> head; // owning interface (null once gone)
      std::atomic<OBJECT_IMPLEMENTATION_STATE> objectStatus;
      // Set once, on the control thread, when a sound attaches this synth; the
      // setup pool only claims attached impls (issue #1177). Never cleared.
      std::atomic<bool> attached{false};
      // Players that feed this impl and have not retired yet (issue #1181).
      // Taken on the control thread, dropped on the audio thread; read by the
      // delete job.
      std::atomic<int> playerRefs{0};
      lfQueue<messageObject> messages; // SPSC note inbox
      lostReleases lost; // what the inbox had no room for

      // Aggregate source. Its `samples` bed is sized in the constructor and
      // thereafter only from the render thread (issue #828) — the owning sound
      // caches `&output.samples` in create() and reads it every block, so it
      // has no readiness gate to hide behind.
      outputSource output;

      // Built on the setup pool, read on the audio thread. Published via
      // objectStatus (release in setup(), acquire in renderBlock()): the audio
      // thread only touches `groups` once status >= OBJECT_SETUP, after which
      // the container is immutable for the impl's lifetime.
      std::vector<voiceGroup> groups;
      std::vector<groupRequest> pendingGroups; // control -> setup pool
      // Per group, in the order of the addVoiceGroup() calls; null for voices
      // without a list. Control thread only, so not under buildMutex: a value can
      // be set while the setup pool clones.
      std::vector<std::shared_ptr<voiceParameters>> parameterLists;
      // Position-handler prototype recorded by setPositionHandler(), cloned once
      // per voice slot in setup() (#170). Raw, caller-owned (like a voice
      // prototype); nullptr = no handler attached.
      positionHandler* handlerPrototype = nullptr;
      std::mutex buildMutex; // guards pendingGroups / groups / handlerPrototype

      // Shared handler-param block (#170, §9). Written by HANDLER_PARAM on the
      // audio thread, read by every live handler through voiceContext the same
      // block. Audio thread only — no atomics needed (same-thread access).
      static constexpr int kMaxHandlerParams = 16;
      std::array<Flt, kMaxHandlerParams> handlerParams{};

      std::atomic<int> numVoicesTotal{0};
      LegatoData legato{}; // the legato mode, off by default; audio thread only
      MonoData mono{MONO_OFF, PRIORITY_LAST}; // audio thread only
      GlideData glide{0.f, GLIDE_ALWAYS}; // audio thread only
      uint64_t ageCounter = 0; // audio thread only
      uint64_t eventCounter = 0; // events reported to keyboards; audio thread only

      // Notes while the sound does not render (issue #1502). Audio thread only.
      unheardNotes unheard;
      bool silent = false; // a note-on now goes to `unheard`
      bool rendered = false; // in the block that endBlock() ends
      bool inboxRead = false; // the first read starts all notes, silent or not (#352)
      unsigned pausesSeen = 0; // managerObject::enginePauses()
      // While startUnheard() runs, the ageCounter it began at.
      uint64_t unheardSince = UINT64_MAX;

      int stealFadeSamples = 1; // computed in setup()
      // Device output width the voice panners are currently sized for (issue
      // #169). -1 until first sized; compared (together with the bed's own
      // size) in ensureDeviceWidth() to detect a device restart. Written by
      // the setup pool before the OBJECT_SETUP release store, then by the
      // render thread only.
      int builtForOutputs = -1;
      // Per-voice gain envelope scratch for spread(): filled with 1.0 for a
      // normal voice or the declining steal ramp for a voice being stolen.
      // Sized once (device-restart path); never reallocated at note rate.
      std::vector<Flt> voiceFader;

      // Per-channel keyboard state (§5). Audio thread only.
      std::array<channelState, kNumChannels> channels;

      // The MPE zones (issue #1591). Audio thread only.
      mpeZones zones;
      bool mpe = false; // the host switched it on, so a MIDI message may change them

      // onNoteEvent hook (§7): release-store from the control thread,
      // acquire-load on the audio thread; never crosses the message inbox.
      std::atomic<NoteCallback> noteCallback{nullptr};

      friend class SYNTH::managerObject;
      friend class INTERNAL::managerSetupJob<managerObject>;
      friend class INTERNAL::managerDeleteJob<managerObject>;
    };

  } // namespace SYNTH
} // namespace YSE

#endif // YSE_SYNTH_SYNTHIMPLEMENTATION_H
