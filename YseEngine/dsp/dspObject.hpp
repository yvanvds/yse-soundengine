/*
  ==============================================================================

    source.h
    Created: 31 Jan 2014 2:53:05pm
    Author:  yvan

  ==============================================================================
*/

#ifndef SOURCE_H_INCLUDED
#define SOURCE_H_INCLUDED

#include <atomic>
#include <cstddef>
#include <vector>
#include <memory>
#include <mutex>
#include "buffer.hpp"
#include "../headers/enums.hpp"
#include "lfo.hpp"
#include "math.hpp"

namespace YSE {
  /// @cond INTERNAL
  namespace SOUND {
    class implementationObject;
  }
  namespace INTERNAL {
    class insertSlot;
  }
  /// @endcond

  namespace DSP {

    /**
     *  @brief Base class for chainable DSP effects.
     *
     *  Subclass and implement ``create`` and ``process`` to define a custom
     *  effect that can be linked into a sound's processing chain via
     *  ``YSE::sound::setDSP``. The base class provides bypass control, a
     *  wet/dry impact slider, and a built-in LFO that can modulate the
     *  effect's parameters.
     *
     *  Chain instances together with ``link``: ``a.link(b); b.link(c);``.
     *
     *  Detach a chain before you destroy an object of it, or destroy the sound
     *  or channel that has it. When ``setDSP`` returns, the audio thread is out
     *  of the chain that was there, and all of it may be destroyed (issue #1636).
     *  ``~dspObject`` also takes a chain out of its sound or channel, but only
     *  after the destructor of your own class: that is too late while blocks are
     *  rendered on another thread.
     */
    class API dspObject {
    public:
      dspObject();
      virtual ~dspObject();

      /** @brief One-time setup before processing starts.
       *
       *  Allocate buffers and any other heavyweight state here — never inside
       *  ``process``. ``prepare`` runs it, once, before the first ``process``
       *  call. What depends on the number of channels belongs in ``prepare``.
       */
      virtual void create() = 0;

      /** @brief Set up everything ``process`` needs for up to ``channels`` channels.
       *
       *  The engine calls this for each object of a chain, never on the audio
       *  thread, so that ``process`` allocates nothing, its first block
       *  included:
       *
       *  - in ``setDSP``, for the channels of the sound or channel;
       *  - when a sound that already has the chain is loaded, as its number of
       *    channels is not known before that;
       *  - when the output layout changes, before it is used, for a chain on a
       *    channel or on the sound of a synth.
       *
       *  The base class runs ``create``, the first time only. An object with
       *  state for each channel overrides it, calls ``dspObject::prepare``, and
       *  reserves that state: see ``DSP::perChannel``.
       *
       *  It can be called again, and then ``process`` can be running on the
       *  audio thread, as an object keeps playing until the audio thread has
       *  detached it. So a later call may add channels but not touch what
       *  ``process`` uses. Only when ``SAMPLERATE`` is no longer the rate the
       *  object was set up for may it start over: the rate changes between two
       *  sessions, and nothing plays then.
       *
       *  Call it yourself only for an object that you run without the engine.
       */
      virtual void prepare(UInt channels);

      /** @brief Process one audio block in place.
       *
       *  Runs on the audio thread. Must be allocation-free and reasonably
       *  bounded in time. Subclasses typically call ``createIfNeeded()`` at
       *  the start, do their work, then call ``calculateImpact()`` for each
       *  channel, with its number, to apply the wet/dry mix.
       *
       *  ### N-channel processing contract
       *
       *  ``buffer`` is a ``MULTICHANNELBUFFER`` (a ``std::vector`` of
       *  ``DSP::buffer``, one per audio channel). Implementations MUST:
       *
       *  - **Process every channel** ``buffer[0] .. buffer[buffer.size()-1]``,
       *    not just ``buffer[0]``. Each channel is an independent signal; state
       *    that remembers per-sample history (filter memory, delay lines,
       *    oscillator phase driven by the audio) must be kept *per channel* so
       *    it does not bleed between them. The ``DSP::perChannel<State>`` helper
       *    exists for this fan-out; ``reverbDSP`` (per-channel ``reverbChannel``
       *    structs) is the reference example.
       *  - **Tolerate a changing channel count between calls.** The device can
       *    restart with a different output-channel count, and an object can move
       *    from a mono sound to a stereo one, so ``buffer.size()`` may differ
       *    from the previous call. ``perChannel::ensure(buffer.size())`` follows
       *    it.
       *  - **Allocate only in** ``create()`` **and** ``prepare()``. The engine
       *    calls ``prepare`` for the most channels before they arrive here. The
       *    common per-block scratch (block-length ``result`` buffers, etc.) is
       *    (re)sized only when the block length changes, and the engine's blocks
       *    all have ``STANDARD_BUFFERSIZE`` samples, the length a ``DSP::buffer``
       *    is constructed with. Only an object that runs without the engine and
       *    without ``prepare`` sets itself up here.
       *
       *  A single-channel buffer is the degenerate case: modules upgraded to
       *  this contract are bit-identical to their former mono-only behaviour
       *  when ``buffer.size() == 1``.
       */
      virtual void process(MULTICHANNELBUFFER& buffer) = 0;

      /** @brief Insert ``next`` after this object in the processing chain.
       *
       *  If a downstream object is already linked, ``next`` is spliced between
       *  this object and the existing next. When the engine has prepared this
       *  object, ``next`` is prepared for the same number of channels.
       */
      void link(dspObject& next);

      /** @brief Next object in the processing chain, or ``nullptr`` if this is the tail. */
      dspObject* link();

      /** @brief Detach the forward edge of the chain at this object.
       *
       *  Clears this object's ``next`` pointer and the detached neighbour's
       *  ``previous`` back-pointer, so the neighbour becomes a standalone
       *  (potential) chain head. A no-op when nothing is linked. It does not
       *  detach the chain from its sound or channel.
       *
       *  RT-safety: the audio thread walks ``next`` pointers lock-free every
       *  block. To restructure a chain that is attached to a live sound or
       *  channel, detach the chain from its owner first (``setDSP(nullptr)``,
       *  which returns once the audio thread is out of it), ``unlink()`` and
       *  re-``link()`` the objects into the new order, then re-attach the new
       *  head. That keeps the audio thread from ever observing a half-rewired
       *  chain; effect DSP state survives because the objects themselves are
       *  untouched.
       */
      void unlink();

      /** @brief Bypass this effect when ``true``. Bypassed effects still run but pass input through
       * unchanged. */
      dspObject& bypass(Bool value) {
        _bypass = value;
        return *this;
      }

      /** @brief Whether this effect is bypassed. */
      Bool bypass() {
        return _bypass;
      }

      /** @brief Wet/dry mix in [0.0, 1.0]. 0 is fully dry, 1 is fully processed. */
      dspObject& impact(Flt value) {
        _impact = value;
        return *this;
      }

      /** @brief Current wet/dry mix value. */
      Flt impact() {
        return _impact;
      }

      /** @brief Set the modulation LFO shape. ``LFO_NONE`` disables modulation. */
      dspObject& lfoType(LFO_TYPE type) {
        _lfoType = type;
        return *this;
      }

      /** @brief Current LFO shape. */
      LFO_TYPE lfoType() {
        return _lfoType;
      }

      /** @brief Set the LFO frequency in Hz, the same for any number of channels. */
      dspObject& lfoFrequency(Flt value) {
        _lfoFrequency = value;
        return *this;
      }

      /** @brief Current LFO frequency. */
      Flt lfoFrequency() {
        return _lfoFrequency;
      }

    protected:
      /** @brief Subclass helper: run ``create`` unless it has run.
       *
       *  ``prepare`` calls it. ``process`` does as well, for an object that runs
       *  without ``prepare``. */
      void createIfNeeded();

      /** @brief Subclass helper: the LFO for this block, to modulate a parameter with.
       *
       *  Each call takes the next block of the LFO, and the ``calculateImpact()``
       *  after it mixes with that same block. So call it once for each block of
       *  audio, before the first ``calculateImpact()``, and use the result for all
       *  channels. An effect that works on a part of the block at a time calls it
       *  for each part (issue #1655).
       *
       *  @param length The number of samples, that of the buffers that are mixed.
       *  @return Values in [0.0, 1.0], all 1 without an LFO. It is valid until the
       *          next block. You may change it: the mix does not use it.
       */
      buffer& getLFO(UInt length = STANDARD_BUFFERSIZE);

      /** @brief Subclass helper: apply the wet/dry mix between ``in`` and ``filtered``.
       *
       *  Channel 0 takes the next block of the LFO, or the one that ``getLFO()`` took
       *  for it, and the other channels use that same one. So call it for channel 0
       *  first and once for each channel. An effect that works on a part of the block
       *  at a time does all channels of a part before the next part. Without a channel
       *  number each call takes a new block of the LFO, which is right only for an
       *  effect that mixes one channel (issue #1642).
       *
       *  @param in       The dry signal. The mix replaces it.
       *  @param filtered The wet signal, as long as ``in``. It is changed as well.
       *  @param channel  The number of the channel that ``in`` is.
       */
      void calculateImpact(buffer& in, buffer& filtered, std::size_t channel = 0);

    private:
      friend class INTERNAL::insertSlot;

      // Held by the threads that link, attach and prepare objects, never by the
      // audio thread. Recursive, as an object can have objects of its own.
      static std::recursive_mutex& setupMutex();
      // Prepare this object and those linked after it, under setupMutex().
      void prepareChain(UInt channels);

      dspObject* next;
      dspObject* previous;
      // Under setupMutex(): where the engine has this chain, for its head, and
      // the most channels the engine prepared this object for.
      INTERNAL::insertSlot* slot;
      UInt preparedFor;
      Bool _bypass;
      Bool _needsCreate;
      aFlt _impact;

      std::shared_ptr<lfo> lfoOsc;
      std::shared_ptr<inverter> invertedImpact;
      // The gains of the current block, for all its channels. Audio thread only.
      buffer wetImpact;
      buffer dryImpact;
      // getLFO() took a block of the LFO that is not mixed yet: wetImpact is that
      // block, without the impact. Audio thread only.
      Bool lfoTaken;
      LFO_TYPE _lfoType;
      aFlt _lfoFrequency;
    };

    /**
     *  @brief Base class for DSP-driven sound sources.
     *
     *  Where ``dspObject`` is an effect, ``dspSourceObject`` is a generator —
     *  it produces audio rather than transforming it. Subclass and implement
     *  ``process`` and ``frequency`` to drive a ``YSE::sound`` from procedural
     *  audio (see ``YSE::sound::create`` for the lifetime contract).
     */
    class API dspSourceObject {
    public:
      /** @brief Output buffers, one per audio channel. */
      std::vector<buffer> samples;

      /** @brief Construct with ``buffers`` audio channels (1 = mono, 2 = stereo, ...). */
      dspSourceObject(Int buffers = 1);

      /** @brief Virtual so a generator held by base pointer destroys correctly.
       *
       *  The engine itself never owns a ``dspSourceObject`` -- ``sound::create``
       *  takes a reference and stores a non-owning pointer -- but the class has
       *  pure virtuals and is meant to be derived from, so a user holding one
       *  through a ``dspSourceObject*`` and deleting it would otherwise be UB.
       *  The class already has a vtable, so this costs nothing at render time.
       *  (issue #573)
       */
      virtual ~dspSourceObject() = default;

      /** @brief Fill ``samples`` with the next audio block.
       *
       *  @param intent The current playback intent (start, stop, pause, etc.)
       *                — subclasses use this to drive amplitude envelopes and
       *                trigger transitions. Set it to ``SS_STOPPED`` or
       *                ``SS_PAUSED`` once a stop or a pause is complete. A
       *                virtual sound is silent: it passes on a stop or a pause
       *                for one block, and is stopped or paused after that.
       */
      virtual void process(SOUND_STATUS& intent) = 0;

      /** @brief Set the fundamental frequency of the generator. */
      virtual void frequency(Flt value) = 0;
    };

  } // namespace DSP
} // namespace YSE

#endif // SOURCE_H_INCLUDED
