/*
  ==============================================================================

    soundImplementation.h
    Created: 28 Jan 2014 11:50:52am
    Author:  yvan

  ==============================================================================
*/

#ifndef SOUNDIMPLEMENTATION_H_INCLUDED
#define SOUNDIMPLEMENTATION_H_INCLUDED

#include <atomic>
#include <cstdint>
#include <forward_list>
#ifndef NDEBUG
#include <thread>
#endif
#include "../classes.hpp"
#include "sound.hpp"
#include "../dsp/buffer.hpp"
#include "../dsp/ramp.hpp"
#include "../internal/insertSlot.h"
#include "../utils/lfQueue.hpp"

// Test seam (issue #1364), defined in Tests/sound/test_sound_dsp_release.cpp.
struct SoundRemoveInterfaceTester;

namespace YSE {
  namespace CHANNEL {
    class voiceSlice;
  }

  namespace SOUND {

    /**
        This is the internal counterpart of a sound. Maintenance of these objects is done
       internally. The user will never have to create or delete these objects, as the are all held
        by the soundManager object, in the soundObjects forward_list.
    */

    class implementationObject {
    public:
      /** Constructor
      @param head       Pass a pointer to the actual sound object (created by the user)
                        to this implementation. Implementations will be moved to a
                        eraser queue when the sound object goes out of scope.
      */
      implementationObject(sound* head);
      virtual ~implementationObject();

      /** Set up a new sound object. This is called by the sound class. When creating a
          sound (which must be loaded from disk), the initial state will be 'loading'. The object
          waits for the soundFile to be loaded (in another thread) before doing any updates
          or dsp processing.

          @param fileName   The name of the file to open. This can be an absolute path or
                            a path relative to the the working directory.
          @param stream     Indicates if the sound will be streamed from disk. Streaming sounds
                            do not share their buffer with other soundImplementations as it will
                            be loaded while playing. In contrast, non streaming sounds will load the
         whole sound in memory so that is can be used by multiple sound implementations.

          @return           False if the sound can't be found or opened. True otherwise.
      */
      Bool create(const std::string& fileName, channel* ch, Bool loop, Flt volume, Bool streaming);

      Bool create(YSE::DSP::buffer& buffer, channel* ch, Bool loop, Flt volume);
      Bool create(MULTICHANNELBUFFER& buffer, channel* ch, Bool loop, Flt volume);

      /** Attach a DSP source. When @p preSpatialized is true the source already
          produces a device-width, per-voice-panned bed (a Route 2 synth, issue
          #169): toChannels() then plays it straight through 1:1 to the matching
          output channels WITHOUT applying its own cardioid pan, so the signal is
          not panned twice. Read once on the audio thread; not a lifecycle
          change. See docs/design/per_note_positioning.md §7. */
      Bool create(DSP::dspSourceObject& ptr, channel* ch, Flt volume, bool preSpatialized = false);

      bool create(PATCHER::patcherImplementation* patcher, channel* ch, float volume);

      // Bool create(SYNTH::implementationObject * ptr, channel * ch, Flt volume);

      /** Initialize some settings for the sound after creation.
          @param head       Passes a pointer to the actual sound object (created by the user)
                            to this implementation. Implementations will be deleted when this
                            object goes out of scope.
      */
      void initialize(sound* head);

      void sendMessage(const messageObject& message);

      /** Syncronises parameters between the 'head' and this implementation. All implementations
          are syncronized in one loop at the beginning of update, which is inside a crit section.
          This approach has two advantages:

          1. We can limit the amount of atomics to a minumum, while still having only one
             lock.
          2. The rest of the update function can run together with the dsp functions. It doesn't
             have to be locked.

          This function is overwritten from the base class because in cause of a sound, we need
          a short fade-out before we actually release a sound.
      */
      virtual void sync();

      void parseMessage(const messageObject& message);

      /** This function runs in the global System().update() and updates position, velocity
          and other stuff that should be calculated frequently but it not directly related
          to the actual dsp buffer.
      */
      void update();

      /** Calculates the next output buffer for this sound. This is called from the
          channelImplementation this object is linked to.
      */
      Bool dsp();

      /** Pan this sound's block into @p dest, its voice slice's buffers (issue
          #860): the parent channel's `out` for slice 0, the slice's private
          buffers otherwise. Called from the slice's render task right after
          dsp(). @p dest has the parent's output count.
      */
      void toChannels(std::vector<DSP::buffer>& dest);

      /** This function is called from soundManager::setup and checks if the soundfile
          connected to this sound is ready. If so, it will setup the buffers needed for this
          sound.
      */
      void setup();

      /** This function resizes internal containers to the number of channels used by
          the current device
      */
      void resize();

      /** This function is called by soundManager::update (from dsp callback) and verifies
          if the sound is ready to be played. It will then be moved from soundsToLoad
          to soundsInUse.
      */
      Bool readyCheck();

      virtual void doThisWhenReady();

      /** This is a helper function for the standard forward_list sorting. It compares
          soundImplementations on the basis of their virtualDistance. That value indicates
          how important the sound is compared to other sounds. It is used to find out
          which sounds should be virtual.
      */
      static bool sortSoundObjects(implementationObject*, implementationObject*);

      /** Compute the virtualization priority metric for a sound. Lower values
          are more important (kept real); the VirtualSoundFinder virtualizes the
          sounds with the *highest* values first. Importance rises with volume
          and falls with distance, so quiet distant sounds are virtualized
          before loud near ones. A muted sound (volume ~ 0) yields a very large
          value and is virtualized outright rather than promoted. See issue #205.
      */
      static Flt computeVirtualDist(Flt distance, Flt size, Flt volume);

      /** The per-block virtualization decision, kept as a pure static helper so
          the transition logic stays unit-testable in isolation (see issue #206).
          @param real       The VirtualSoundFinder's hysteresis-aware verdict for
                            this block (true = the sound should be audible).
          @param wasVirtual This sound's virtual state after the previous block.
       */
      struct virtualAction {
        bool render; // run dsp() + toChannels() for this block?
        bool fadeOut; // force channel gains to 0 so the block ramps to silence
        bool nowVirtual; // this sound's virtual state after this block
      };
      static virtualAction computeVirtualAction(bool real, bool wasVirtual);

      /** Cardioid overlap weight between two speakers, in [0..1]. Used by the
          density compensation in toChannels() to count how many speakers
          effectively overlap a given one (coincident speakers -> 1, opposite
          speakers -> 0). Kept as a pure static helper so the weighting stays
          unit-testable and mirrors the pan term's parenthesization. See #207.
      */
      static Flt computeSpeakerOverlap(Flt angleA, Flt angleB);

      /** Source velocity over one update tick, in units per second.

          ``delta`` is the tick length ``INTERNAL::Time().delta()``, which is 0
          for a tick that measured no time — the clock's seeding tick, or two
          update ticks inside one clock period (routine on the millisecond-
          quantised ``std::clock()`` this used to be derived from, rare but not
          impossible on the monotonic clock of #667). Dividing by that gives
          ``+inf``, and a *stationary* source (``newPos == lastPos``) computes ``0 * inf``
          = NaN, which no downstream comparison rejects: the playback rate goes
          NaN and the playhead freezes there for the rest of playback. A tick
          that measured no time carries no velocity information, so ``previous``
          — the last velocity actually measured — is held instead. Kept as a
          pure static helper so the guard stays unit-testable in isolation.
          See issue #660.
      */
      static Pos computeVelocity(const Pos& newPos, const Pos& lastPos, Flt delta,
                                 const Pos& previous);

      /** Doppler playback-rate multiplier for a moving source/listener pair.

          The observed frequency is the emitted frequency times a *ratio*
          ``(c + rList) / (c + rSource)`` where ``c`` is the speed of sound and
          ``rSource`` / ``rList`` are the radial (along the source→listener axis)
          components of the source and listener velocities. Doppler is a
          frequency ratio, so it must be applied multiplicatively to the
          playback speed (``pitch * ratio``), not added to it — the old additive
          linearisation was only accurate at pitch = 1 and low speeds. Returns
          exactly 1.0 (no shift) when neither party moves or the pair is
          co-located. ``dopplerScale`` scales the deviation from unity, and the
          result is clamped to a sane band so a super-sonic closing speed can't
          drive the playback rate negative or unbounded on the audio thread.
          Kept as a pure static helper so the ratio math stays unit-testable in
          isolation. See issue #208.
      */
      static Flt computeDopplerRatio(const Pos& sourceVel, const Pos& listenerVel, const Pos& dist,
                                     Flt dopplerScale);

      /** Per-speaker share of the source's power, in [0..1]. Normally this is
          ``pow(initGain,2) / power`` — the speaker's fraction of the total
          emitted power. When every speaker is antipodal to the source angle
          (e.g. a mono layout with the source directly behind the listener) the
          total ``power`` collapses to ~0 and that division becomes 0/0 = NaN,
          which multiplies into the block, propagates through the whole mix and
          latches into ``lastGain`` — poisoning every subsequent block. In that
          degenerate case (or any non-finite ``power``) the source falls back to
          an equal ``1/speakerCount`` split so the gains stay finite for every
          source angle on every layout. Kept as a pure static helper so the
          normalisation stays unit-testable in isolation. See issue #202.
      */
      static Flt computePanRatio(Flt initGain, Flt power, UInt speakerCount);

      /** Pan angle of a source relative to the listener, in radians and wrapped
          to (-π, π]. The engine's convention (see CHANNEL::setStereo()) puts the
          right speaker at +90° and the left at -90°, so a source at +x must map
          to +90° on both frames.

          - World frame (``relative == false``): the source direction is measured
            against the listener's own facing, so ``dir`` is the listener→source
            vector and ``listenerForward`` the listener's forward vector.
          - Relative frame (``relative == true``): ``dir`` already lives in the
            listener's frame, so the angle is taken directly and
            ``listenerForward`` is ignored. This branch must NOT negate the angle
            — doing so mirrored relative / pan2D sounds left↔right (issue #204).

          Kept as a pure static helper so the mapping stays unit-testable in
          isolation.
      */
      static Flt computeSourceAngle(bool relative, const Pos& dir, const Pos& listenerForward);

      /** How horizontal the source direction is, in [0..1], used to tame the
          zenith flyover artifact (issue #210).

          The panner is horizontal-only: ``computeSourceAngle()`` projects the
          elevation (``y``) out with ``atan2(x, z)``. Near the zenith (a source
          almost straight overhead or underfoot) the horizontal components
          ``x`` / ``z`` shrink to noise, so a tiny positional change swings the
          azimuth wildly — a source flying over the listener would sweep the
          full circle at full gain, an audible artifact.

          This returns ``sqrt(x² + z²) / sqrt(x² + y² + z²)`` — the fraction of
          the source's distance that lies in the horizontal plane. It is 1 for
          a source on the horizon (full directionality) and falls to 0 at the
          zenith. ``toChannels()`` multiplies the cardioid pan term's cosine by
          this factor, so an overhead source blends smoothly toward an
          equal-power omni spread (no well-defined azimuth) instead of sweeping.
          A degenerate zero-length direction (source co-located with the
          listener) returns 1 to leave the existing near-field behaviour
          unchanged. Kept as a pure static helper so it stays unit-testable in
          isolation.
      */
      static Flt computeHorizontalFraction(const Pos& dir);

      /** Fused scaled multiply-accumulate with the 50-sample smoothing ramp.
          Replaces the old per-speaker sequence copy -> calculateGain -> *fader
          -> += (four full-buffer passes) with a single MAC pass (issue #213):

              dest[i] += (src[i] * g[i]) * fader[i]

          where g[i] slews linearly from `lastGain` toward `finalGain` over the
          first min(50,length) samples and then holds `finalGain`, and `lastGain`
          is advanced to `finalGain`. When `lastGain` already equals `finalGain`
          a flat gain is applied (no ramp), matching the old fast path. The
          multiply/accumulate order reproduces the old code sample-for-sample, so
          the mix is bit-identical. RT-safe: no allocation, no lock. Static + pure
          (state passed by reference) so it stays unit-testable in isolation. */
      static void gainAccumulate(const Flt* src, const Flt* fader, Flt* dest, UInt length,
                                 Flt& lastGain, Flt finalGain);

      // Detach the user interface. This also releases what the caller owns and
      // the audio thread reads: a buffer or DSP source the sound plays, and a
      // post-DSP insert (releaseBorrowedSource()). By the time this returns the
      // engine has stopped calling into them. Control thread only. The engine may
      // delete this impl as soon as the last step has run, so neither this nor its
      // caller may touch the impl after that.
      void removeInterface();

      // Whether setup() refused the source of a sound that still has its
      // interface: nothing else puts one of those in these states. Only the
      // interface asks (issue #1565).
      bool isRefused() const {
        const OBJECT_IMPLEMENTATION_STATE s = objectStatus.load();
        return s == OBJECT_DELETE_PENDING || s == OBJECT_DELETE;
      }

      // Whether removeInterface() has released the caller-owned source and
      // insert. Once true, no engine thread may dereference them again.
      bool sourceReleased() const {
        return sourceAccess.load(
                   std::memory_order_acquire) == // NOSONAR S8417: intentional acquire — pairs
                                                 // with releaseBorrowedSource()'s CAS
               SOURCE_RELEASED;
      }

      OBJECT_IMPLEMENTATION_STATE getStatus();
      void setStatus(OBJECT_IMPLEMENTATION_STATE value);

      /**
      This function is used by the forward_list remove_if function of the delete
      job. An impl whose interface is still attached stays: the host may be
      inside a call that uses it, and sound::live() lets go of it (issue #1565).
      */
      static bool canBeDeleted(const implementationObject& impl) {
        return impl.objectStatus == OBJECT_DELETE && impl.head == nullptr;
      }

      /**
      This function is used by the forward_list remove_if function on the
      audio-thread-owned `toLoad` list. OBJECT_SETTING_UP is treated as
      "keep" so an impl currently being prepared by the slow-pool stays in
      `toLoad` until setup completes (status transitions to OBJECT_SETUP).
      */
      static bool canBeRemovedFromLoading(const implementationObject* impl) {
        if (impl->objectStatus == OBJECT_READY || impl->objectStatus == OBJECT_RELEASE ||
            impl->objectStatus == OBJECT_DELETE) {
          return true;
        }

        return false;
      }

      /** Attempt to atomically transition this impl from OBJECT_CREATED to
      OBJECT_SETTING_UP. Returns true if this caller now owns the right to run
      setup() on it. Used by the slow-pool's setupJob to claim impls without
      racing other slow-pool ticks. */
      bool tryClaimForSetup() {
        OBJECT_IMPLEMENTATION_STATE expected = OBJECT_CREATED;
        return objectStatus.compare_exchange_strong(expected, OBJECT_SETTING_UP);
      }

      // these are frequently updated by the implementation and to be read by head
      // originally they were in the interface, but atomics must be shielded from this
      // when creating a managed dll
      aBool _head_streaming;
      aUInt _head_length;
      aFlt _head_time;
      std::atomic<SOUND_STATUS> _head_status; // what it is currently doing

      // The insert chain as sound::setDSP() set it, prepared there, or by
      // setup() when the number of channels is not known before that, and so
      // before the audio thread has it as post_dsp (issue #1632). Never for the
      // audio thread.
      INTERNAL::insertSlot insert;

    private:
      // Intrusive forward-list links (issue #194). `_mgrNext` threads this impl
      // through the SOUND manager's audio-thread toLoad/inUse lists (membership
      // in those two is mutually exclusive, so one link suffices).
      // `_channelNext` threads it through its parent channel's `sounds` list.
      // Both are touched only on the audio thread, exactly like the
      // std::forward_list<T*> nodes they replace — but without heap churn.
      implementationObject* _mgrNext = nullptr;
      implementationObject* _channelNext = nullptr;
      // The voice slice of `parent` whose `sounds` list `_channelNext` threads
      // this impl through (issue #860), or nullptr while it is in none.
      // Audio-thread-owned, like the link itself.
      CHANNEL::voiceSlice* slice = nullptr;

      void dspFunc_parseIntent();
      // Play a sound that is not playing, or that has a stop or a pause under way.
      void dspFunc_play();
      // The body of dsp(): true when the sound rendered this block, which for
      // a patcher sound means its patcher's Calculate ran (issue #1414).
      Bool dspFunc_render();
      // Hand a new volume or fadeAndStop() to the fader. False when the fade of a
      // fadeAndStop() has ended: the sound is stopped and rewound now.
      Bool dspFunc_volume();
      // Whether the sound would be cut off if this block did not render it.
      Bool dspFunc_audible();
      // Fade out the block that was just rendered, over its whole length.
      void dspFunc_fadeOut();
      // Fade out the block that was just rendered, and stop and rewind (issue
      // #1541). For a fadeAndStop() without a time.
      void dspFunc_end();
      // Back to the start of the source, for a stop that no rendered block
      // completes (issue #1534): file->read() does it for one that does. Only
      // for a sound that is silent after this block. Drops a position set before
      // the stop.
      void dspFunc_rewind();
      // Move the playhead to a new position from the interface: at once when the
      // sound is silent, else after this block, which fades out (issue #1549).
      void dspFunc_position();
      // Whether the last block had the source of a file sound in it.
      Bool dspFunc_sourceHeard() const;
      // Move the playhead of a file sound that is silent now.
      void dspFunc_jump();
      // The playhead as a frame of the source, for time(). filePtr is that for
      // all but a stream, where it counts from the buffer that plays (#1539).
      Flt dspFunc_playhead() const;
      // Stop or pause a sound that was virtual in the last block. It is silent,
      // so that needs no fade and completes at once (issue #1532).
      void dspFunc_endVirtual();
      // Give the DSP source a block that is not mixed, to pass on a stop or a
      // pause (issues #1528, #1532). A synth frees its voices in the block that
      // stops its sound, and a sound that was paused or virtual, or has just
      // faded out, does not render that block. Audio thread, from dsp().
      void processUnheard(SOUND_STATUS& intent);
      // Audio thread only: the sound was stopped in the block dsp() is in.
      Bool stoppedThisBlock = false;
      // Audio thread only: the block dsp() is in fades out and stops the sound.
      Bool endsThisBlock = false;
      // Audio thread only: the block dsp() is in fades out, and then the sound
      // jumps to a new position.
      Bool jumpsThisBlock = false;
      // Audio thread only: the block before this one was mixed, not faded out.
      Bool heardLastBlock = false;

      // ── Caller-owned source and insert (issues #1337, #1340) ─────────────
      //
      // A sound can read objects the caller owns on the audio thread: a
      // DSP::buffer or MULTICHANNELBUFFER it plays in place (the soundFile keeps
      // a pointer to it, not a copy), a DSP::dspSourceObject whose process()
      // fills `samples` (which `buffer` then points into), and a post-DSP
      // insert chain set with sound::setDSP(). The impl outlives ~sound() by at
      // least one update (sync() only sees the null head then, and a playing
      // file sound fades out over the render after it), so without a handshake
      // the audio thread kept calling into them after ~sound() returned. A
      // caller that freed one next got a use-after-free on the audio thread.
      //
      // `sourceAccess` is the handshake. The audio thread CASes IDLE ->
      // READING around each block's use of them (beginSourceRead()) and
      // stores IDLE (release) after it (endSourceRead()); it never waits. A
      // DSP source's block lasts from process() through toChannels(), which
      // reads its `samples`. addDSP() swaps the insert under the same claim.
      // removeInterface() CASes IDLE -> RELEASED on the control thread,
      // retrying only while a block is in flight (one block of one sound), and
      // its acquire pairs with that release store: every use happens before
      // ~sound() returns. Once RELEASED the audio thread's CAS fails and it
      // never touches the source or the insert again.
      enum SOURCE_ACCESS : uint8_t { SOURCE_IDLE, SOURCE_READING, SOURCE_RELEASED };
      std::atomic<uint8_t> sourceAccess{SOURCE_IDLE};
      // Set by the buffer create() overloads on the control thread, before
      // setup() publishes the impl to the audio thread.
      Bool borrowedSource = false;
      // Audio thread only: dsp() claimed a DSP source's block and toChannels()
      // must end the claim once it has read `samples` (issue #1340).
      Bool sourceHeldForMix = false;

      // Control thread: stop the audio thread using the caller's source and
      // insert, and sever the insert's back-reference to this impl. Returns
      // once no block is in flight and none can start.
      void releaseBorrowedSource();

      // Any engine thread: claim the caller's source and insert for one use.
      // False once they are released. Never waits.
      bool beginSourceRead();
      // End a claim beginSourceRead() granted.
      void endSourceRead();
      // toChannels(): end the claim dsp() held over a DSP source's block.
      void endMixRead();

      // Audio thread, once a file sound's source or insert is released. The
      // fade a destroyed sound used to get by reading on from the source (and
      // running the insert) has to come from audio the engine owns: the block
      // rendered last, still in `filebuffer` with any insert applied. Played
      // back in reverse it starts on the sample the previous block ended on,
      // so ramping it down to silence over one block ends the sound without
      // a click. A sound that was not audible in the previous block (stopped,
      // paused, or only now starting) gets silence. Either way it is stopped
      // after this block. No allocation, no lock.
      void fadeOutReleasedSource();

      /** Recompute the cached per-speaker gain vectors (finalGainCache) from the
          current pan inputs (angle / distance / spread / horizFraction / size /
          occlusion + speaker geometry). The full cardioid-pan + normalisation +
          rolloff derivation (cos/pow/sqrt per speaker) only depends on values
          that change once per update() tick, so it is run behind the gainDirty
          flag instead of every 128-sample block — for a stationary source that
          removes ~5 of every 6 recomputations while staying bit-identical
          (issue #212). virtualFadeOut (#206) is a per-block override and is NOT
          folded in here; toChannels() applies it on the cached value. */
      void computeFinalGains();

      // for streaming sounds
      INTERNAL::soundFile* file;

      // buffers
      std::vector<DSP::buffer> filebuffer;
      std::vector<DSP::buffer>* buffer;
      std::vector<std::vector<Flt>> lastGain; // needed for each channel to smooth gain changes
      // Cached per-speaker gain vectors, indexed [output channel][source channel]
      // — same shape as lastGain. Filled by computeFinalGains() and read by
      // toChannels(), which only does the smoothing ramp + mix on top. Recomputed
      // (behind gainDirty) only when an update() tick changes a pan input, not
      // every block (issue #212). Sized off the audio thread in resize().
      std::vector<std::vector<Flt>> finalGainCache;
      // Per-output transient scratch for the initial pan gains, presized in
      // resize(). Replaces the old use of the shared, per-channel
      // parent->outConf scratch fields (initPan/initGain/ratio) as per-sound
      // scratch space — that sharing is what previously forbade caching (#212).
      std::vector<Flt> initGainScratch;
      // Set by update()/resize() when a pan input may have changed; consumed
      // (and cleared) by toChannels() to trigger a finalGainCache recompute.
      Bool gainDirty;
      Flt bufferVolume; // keep track of actual volume in buffer (may vary all the time, not used
                        // elsewhere)

      // for sound positioning and changing that
      // only use these inside sync and dsp functions
      Flt filePtr; // this is the real file position pointer
      Flt newFilePos; // this is a new value, set from the front end
      Flt currentFilePos; // this gets updated after dsp, so we can query the file position
      Bool setFilePos; // this signals the dsp function to get his position from newFilePos
      // newFilePos was set after the stop() or fadeAndStop() that is under way, so
      // the rewind of that stop keeps it for the next play (issue #1534).
      Bool filePosAfterStop;

      SOUND_STATUS status_dsp; // use in dsp only
      SOUND_STATUS status_upd; // use outside dsp, is synced
      // this contains an action from the sound interface
      SOUND_INTENT headIntent;
      // A restart() still has to rewind. Apart from headIntent, as a play() or a
      // pause() in the same update replaces that (issue #1547).
      Bool restartPending;

      // sound properties
      Pos pos; // desired position
      Pos newPos, lastPos, velocityVec;
      Flt distance;
      Flt angle;
      // How horizontal the source is, in [0..1] (issue #210). Scales the pan
      // directionality so a near-zenith source blends toward equal-power omni
      // instead of sweeping the azimuth. Written in update(), read in
      // toChannels(); 1 = full directionality (default).
      Flt horizFraction;
      // for pitch shift and doppler
      // dopplerRatio is a playback-rate *multiplier* (1.0 = no shift), written
      // by update() on the control thread and read by dsp() on the audio thread.
      // dopplerSlew slews that stepwise target at block rate so an uneven
      // update tick rate can't inject a pitch warble (issue #208).
      Flt dopplerRatio;
      DSP::lint dopplerSlew;
      Flt pitch;
      // the distance before distance attenuation begins.
      Flt size;
      // soundImplementation & size(Flt value);
      // Flt size();

      // virtual sound calculation

      Flt virtualDist; // gain sum of all channels
      Bool isVirtual; // this sound's virtual state after the previous dsp block (#206)
      Bool virtualFadeOut; // set in dsp(), read in toChannels(): force gains to 0 for
                           // one farewell block so going virtual fades instead of clicks (#206)

      // volume
      // TODO: check if ramp getValue is threadsafe
      DSP::ramp fader; // only use in dsp and sync
      Bool setVolume; // only use in dsp and sync
      Flt volumeValue; // only use in dsp and sync
      Flt volumeTime; // only use in dsp and sync
      Bool setFadeAndStop; // only use in dsp and sync
      Flt fadeAndStopTime; // only use in dsp and sync
      Bool stopAfterFade; // only use in dsp and sync

      Flt currentVolume_dsp; // the actual volume as seen in dsp func
      Flt currentVolume_upd; // the actual volume as seen in update func

      Bool looping;
      Bool relative; // relative position and angle to player. Can be used for 2D sounds.
      Bool doppler; // add doppler to this sound
      Bool occlusionActive;
      Flt occlusion_dsp;

      // for multichannel sounds
      Flt spread;

      // patcher
      PATCHER::patcherImplementation* patcher;

      // dsp slots
      // Atomic: written once on the main thread in create(DSP::dspSourceObject&...),
      // read by the audio thread in dsp() every callback, and nullified by the
      // audio thread at the OBJECT_RELEASE→OBJECT_DELETE transition (defensive,
      // protects against a user-supplied source object whose lifetime ends
      // slightly before the impl's deleteJob runs). See sound.hpp for the
      // lifetime contract callers must satisfy.
      std::atomic<DSP::dspSourceObject*> source_dsp;

      Bool _setPostDSP;
      std::atomic<DSP::dspObject*> _postDspPtr;
      // Attached post-DSP plugin. Written only on the update/audio thread, by
      // addDSP() (parseMessage / update) under a beginSourceRead() claim, and
      // nulled at the OBJECT_RELEASE→OBJECT_DELETE transition in SOUND::Manager.
      // The plugin is the caller's: removeInterface() severs its `calledfrom`
      // back-reference on the control thread once the claim is released (issue
      // #1340), so from then on no engine thread dereferences it and the caller
      // may destroy it. The slow-pool destructor never dereferences it on the
      // normal delete path (issue #838; teardown fallback in
      // ~implementationObject).
      DSP::dspObject* post_dsp;
      // Attach `ptr` to this sound's post-DSP slot, replacing whatever was
      // there. A null `ptr` detaches instead of crashing (issue #578) — the
      // same contract as CHANNEL::implementationObject::addDSP. A no-op once
      // removeInterface() has released the sound's caller-owned objects
      // (issue #1340): the sound is going away, and the plugins are no longer
      // the engine's to touch. The old plugin's back-reference is cleared
      // through severPostDspBackReference(), so a plugin since attached to
      // another owner keeps that owner's (issue #1344).
      void addDSP(DSP::dspObject* ptr);
      // Clear the attached plugin's `calledfrom` only while it still points at
      // this impl's slot. It is a compare-exchange (issue #1342): the thread
      // that destroys the sound runs it while the audio thread may be attaching
      // the same plugin to another sound, whose fresh back-reference it must
      // keep. Lock-free, never waits.
      void severPostDspBackReference();

      CHANNEL::implementationObject* parent;
      // True once the audio thread has called parent->connect(this) and the
      // impl appears in parent->sounds. Cleared by the audio thread before it
      // transitions the impl to OBJECT_DELETE in SOUND::Manager::update(), so
      // the slow-pool's destructor-driven disconnect becomes a no-op. Read by
      // both the audio thread (write side) and the slow-pool thread
      // (destructor read side); atomic guarantees correct visibility.
      std::atomic<bool> connectedToParent{false};

      UInt startOffset;
      UInt stopOffset;

      // synth
      // SYNTH::implementationObject * synth;

      // info
      Bool streaming;

      std::atomic<sound*> head; // < The interface connected to this object
      std::atomic<OBJECT_IMPLEMENTATION_STATE> objectStatus; // < the status of this object
      lfQueue<messageObject> messages;

#ifndef NDEBUG
      // Debug-only guard for the single-producer contract of `messages`
      // (issue #193). The queue is SPSC, so every sendMessage() must run on
      // the same control thread. sendMessage() records the first producer here
      // and asserts subsequent pushes match. Debug-build only, so it never
      // changes the release ABI/layout.
      std::thread::id _producerThread;
      bool _producerThreadKnown = false;
#endif

      enum PLAYER_TYPE {
        PT_FILE,
        PT_DSP,
        PT_PATCHER,
      };

      PLAYER_TYPE playerType;

      // Route 2 pre-spatialized attachment (issue #169). Set once in create()
      // for a synth whose aggregate source already produced a device-width,
      // per-voice-panned bed; read once per block on the audio thread in
      // toChannels() to select the 1:1 passthrough instead of the cardioid pan.
      // Never true for files, patchers, or raw dsp sources.
      Bool preSpatialized;

      friend class YSE::SOUND::managerObject;
      friend class YSE::CHANNEL::implementationObject;
      friend class YSE::CHANNEL::voiceSlice;
      // Test-only: Tests/sound/test_sound_dsp_release.cpp stops removeInterface()
      // between its two steps to pin setup()'s answer there (issue #1364).
      friend struct ::SoundRemoveInterfaceTester;
    };
  } // namespace SOUND

} // namespace YSE

#endif // SOUNDIMPLEMENTATION_H_INCLUDED
