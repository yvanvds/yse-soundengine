/*
  ==============================================================================

    dspVoice.hpp
    Voice base class for the YSE::synth subsystem.

    Implements §3 ("The voice model") of docs/design/synth_core.md. A dspVoice
    is a DSP::dspSourceObject the user derives from: the engine owns polyphony,
    allocation and lifecycle; the subclass owns only what one voice sounds like.

  ==============================================================================
*/

#ifndef YSE_SYNTH_DSPVOICE_HPP
#define YSE_SYNTH_DSPVOICE_HPP

#include <cstdint>
#include <memory>

#include "../dsp/dspObject.hpp"
#include "../dsp/math.hpp"
#include "../headers/types.hpp"

namespace YSE {
  namespace SYNTH {

    /// @cond INTERNAL
    // Forward declaration only — the audio-thread implementation object that
    // owns and drives voices arrives with the synth subsystem (#153). It is
    // named here purely so voices can grant it friendship (it writes
    // _aftertouch and drives the per-voice intent). Declaring a friend that is
    // never defined in this translation unit is well-formed C++.
    class implementationObject;
    class voiceParameters;
    /// @endcond

    /**
     *  @brief How a new note follows the notes that are held, as its player tells
     *         the instrument (issue #1474).
     */
    struct noteLink {
      /** Another note of the instrument is held on the channel: its key is down
       *  or a pedal holds it. */
      bool legato = false;
      /** The legato mode of the player (``synth::legato``) slurs the note to the
       *  one before, which fades out. The fields below are for that. */
      bool slurred = false;
      int from = -1; ///< The MIDI note it comes from.
      Flt offset = 0.f; ///< Seconds of the recording to skip.
      Flt crossfade = 0.f; ///< Seconds in which the note fades in.
      Flt glide = 0.f; ///< Seconds in which its pitch moves from that of ``from``; 0 = none.
      /** The MIDI channel of the note, 1 to 16, for an instrument that keeps its
       *  channels apart. 0 when the player has no channels (``DSP::sfzSampler``). */
      int channel = 0;
    };

    /**
     *  @brief What an instrument remembers of the keys between notes, for one
     *         player.
     *
     *  Some instruments choose a sound by keys other than the note itself: the
     *  SFZ sampler's key switches (issue #1471). Such a key may start no voice
     *  at all, and two synths that share an instrument must not hear each
     *  other's keys, so this belongs neither to a voice nor to the instrument.
     *  A voice type that needs it returns one from
     *  ``dspVoice::createKeyboardState``; the synth then reports every key of
     *  the voice group's channel and note range to it.
     *
     *  It also hears the controllers of the channel, which can start a sound
     *  without a key (the sampler's ``on_loccN``, issue #1472). A
     *  ``controllers`` argument below points at the channel's 128 values, each
     *  in [0, 1]; it is valid during the call only.
     *
     *  Created on the setup thread; every other call comes from the audio
     *  thread and must not allocate, lock or block.
     */
    class API keyboardState {
    public:
      virtual ~keyboardState() = default;

      /** @brief A key went down, before any voice starts for it. @p link says
       *         how it follows the notes that are held. Return false for a key
       *         that sounds nothing, so that it takes no voice. */
      virtual bool noteOn(int note, Flt velocity, const Flt* controllers, const noteLink& link) = 0;

      /** @brief A key went up, whatever the pedals do. */
      virtual void noteOff(int note) = 0;

      /** @brief Every key went up. */
      virtual void allNotesOff() = 0;

      /** @brief All notes off on @p channel, 1 to 16, or on all of them when it is
       *         0. The default calls ``allNotesOff()``, for an instrument that does not
       *         keep its channels apart. */
      virtual void channelNotesOff(int channel) {
        (void)channel;
        allNotesOff();
      }

      /** @brief Controller @p number (0..127) went from @p previous to
       *         @p value, which @p controllers holds already. Return true to
       *         start a voice for it: the voice gets ``noteStarting``, velocity 1,
       *         the frequency of middle C and a key that is up. The default
       *         starts none. */
      virtual bool controller(int number, Flt value, Flt previous, const Flt* controllers) {
        (void)number;
        (void)value;
        (void)previous;
        (void)controllers;
        return false;
      }

      /** @brief Write the values the instrument wants its controllers to have
       *         before the first message into @p controllers (128 values), and
       *         leave the others. The default leaves all. */
      virtual void startControllers(Flt* controllers) const {
        (void)controllers;
      }

      /** @brief Goes up when ``startControllers()`` would write other values than
       *         before. The synth looks at the start of each note, and gives the new
       *         ones to the controllers that it has not received yet. The default
       *         never changes. */
      virtual std::uint64_t startRevision() const {
        return 0;
      }

      /** @brief Whether a note can be slurred to the one before it
       *         (``synth::legato``). When not, the legato mode does nothing for
       *         these voices. */
      virtual bool slurs() const {
        return true;
      }

      /** @brief The instrument this state is for. Voice groups of one synth
       *         with the same instrument and channel share one state. */
      virtual const void* instrument() const = 0;
    };

    /**
     *  @brief Base class for user-subclassable synthesiser voices.
     *
     *  Derive from ``dspVoice`` to define what a single note sounds like. The
     *  base is a ``DSP::dspSourceObject`` — it already provides the
     *  ``samples`` output buffers and the ``process(SOUND_STATUS&)`` entry
     *  point the sound renderer needs — extended with the pieces the voice
     *  allocator relies on: a ``clone()`` prototype hook, atomic
     *  frequency / velocity / aftertouch inputs, and a default atomic
     *  ``frequency()`` that stores the note as Hz.
     *
     *  The reference implementation is ``SYNTH::sineVoice`` (a sine shaped by an
     *  ADSR envelope). See docs/design/synth_core.md §3 for the full contract.
     */
    class API dspVoice : public DSP::dspSourceObject {
    public:
      /** @brief Construct a voice with ``outputChannels`` output buffers.
       *
       *  Two are the left and right of a stereo voice: the synth places them to
       *  either side of the position of the note, and the same signal in both
       *  sounds like a voice with one. Any other number all sound at the
       *  position itself. */
      dspVoice(int outputChannels = 1) : dspSourceObject(outputChannels) {}
      ~dspVoice() override {}

      /**
       *  @brief Fill ``samples`` for one block. **You must implement this.**
       *
       *  ``intent`` is this voice's own ``SOUND_STATUS``: ``SS_WANTSTOPLAY`` on
       *  note start, ``SS_WANTSTOSTOP`` on note release, etc. Honour it to
       *  drive your amplitude envelope, and settle it to ``SS_STOPPED`` once
       *  your release tail has finished so the allocator can free the slot.
       *
       *  A note can also end without a release: when it is stolen, or when the
       *  sound stops, the synth takes the voice away where it is
       *  (``takenAway``). So start every ``SS_WANTSTOPLAY`` from rest, whatever
       *  state the note before it left.
       *
       *  ``SS_WANTSTORESTART`` only comes to a voice whose ``restarts()`` returns
       *  true.
       *
       *  Runs on the audio thread. Must be allocation-free, lock-free and
       *  non-blocking.
       */
      void process(SOUND_STATUS& intent) override = 0;

      /**
       *  @brief Return a new, fully-allocated heap instance of your derived
       *         type. **You must implement this.**
       *
       *  The typical body is ``return new MyVoice(*this);`` — a copy-construct.
       *  Every buffer, table and filter state the returned voice will touch in
       *  ``process()`` must already exist, so ``process()`` is thereafter
       *  allocation-free. Called only on the setup thread (never the audio
       *  thread); allocation here is fine.
       */
      virtual dspVoice* clone() = 0;

      /**
       *  @brief The parameters of this voice type that can change while it plays,
       *         or null (the default) when it lists none.
       *
       *  The voices of a group share their settings, so every clone returns the
       *  list of its prototype. The list must stay valid when all voices are
       *  gone: ``synth::parameterList`` hands it to the host. Setup thread.
       */
      virtual std::shared_ptr<voiceParameters> parameterList() const {
        return nullptr;
      }

      /**
       *  @brief A new ``keyboardState`` for this voice's instrument, or null
       *         (the default) when it needs none. Setup thread.
       */
      virtual std::unique_ptr<keyboardState> createKeyboardState() const {
        return nullptr;
      }

      /**
       *  @brief A note is about to start on this voice; @p keyboard has just
       *         been told of its key, or of the controller that starts it.
       *
       *  Called on the audio thread at that event, only for a voice whose type
       *  returns a ``keyboardState``. Copy what the note needs and use it at the
       *  next ``SS_WANTSTOPLAY``: later keys of the same block may change
       *  @p keyboard before that, and a stolen voice first fades its old note.
       */
      virtual void noteStarting(const keyboardState& keyboard) {
        (void)keyboard;
      }

      /**
       *  @brief The next note is slurred to this one (``synth::legato``): fade
       *         out over @p crossfade seconds, from the next block on.
       *
       *  Called on the audio thread, only for a voice whose type returns a
       *  ``keyboardState``. An ordinary release follows it, after the first block
       *  of a note that has not started yet. The default does nothing, so that
       *  the note just releases.
       */
      virtual void slurAway(Flt crossfade) {
        (void)crossfade;
      }

      /**
       *  @brief The synth takes this voice away from the note it plays: the fade
       *         of a stolen note is over, or the sound stopped. ``process()`` is
       *         not called for that note any more.
       *
       *  Called on the audio thread, before the next note is set. For a voice
       *  that has to let go of something, or whose next note starts differently
       *  after this. The default does nothing.
       */
      virtual void takenAway() {}

      /**
       *  @brief The sound of the synth stopped rendering: it is paused or stopped,
       *         or out of earshot. ``process()`` is not called until it renders
       *         again, and a note that plays goes on then.
       *
       *  Called on the audio thread, once each time. For a voice that others may
       *  have to do something for meanwhile. The default does nothing.
       */
      virtual void suspended() {}

      /**
       *  @brief Whether this voice follows ``getFrequency()`` while its note
       *         sounds. The default is that it does.
       *
       *  ``synth::glide`` and ``synth::mono`` move the pitch of a note that sounds.
       *  A voice whose sound belongs to its key, as a sample does, returns false.
       *  Then it does not glide, and in a mono mode a new note takes another voice
       *  while this one is released. Always the same answer. Setup thread.
       */
      virtual bool followsPitch() const {
        return true;
      }

      /**
       *  @brief Whether this voice can start its next note right now with
       *         ``SS_WANTSTORESTART``: the envelopes start again from the level they
       *         have, and the oscillators go on, so that nothing jumps.
       *
       *  A mono mode (``synth::mono``) asks it when a note takes over this voice
       *  while it sounds. When it says no, the default, the synth fades the voice
       *  out in 5 ms and starts the note with ``SS_WANTSTOPLAY``. Audio thread.
       */
      virtual bool restarts() const {
        return false;
      }

      /**
       *  @brief Which voice this is: @p number of the @p voices in its group,
       *         from 1. Called once on the setup thread, after ``clone()``. The
       *         default does nothing.
       */
      virtual void place(int number, int voices) {
        (void)number;
        (void)voices;
      }

      // ---- delivered by the allocator (audio thread) ---------------------

      /**
       *  @brief Set the note frequency from a MIDI note number.
       *
       *  Stored internally as Hz. Called by the allocator on NOTE_ON, and before
       *  each block of a glide (``synth::glide``), with a fraction; a voice reads the
       *  result with ``getFrequency()`` in ``process()``.
       */
      void frequency(Flt midiNote) override {
        const Flt hz = DSP::MidiToFreq(midiNote);
        _frequency.store(hz, std::memory_order_relaxed);
        _nextFrequency.store(hz, std::memory_order_relaxed);
        _noteFrequency.store(hz, std::memory_order_relaxed);
      }

      /** @brief Current note frequency in Hz. In a glide it is the one at the start
       *         of this block. */
      Flt getFrequency() const {
        return _frequency.load(std::memory_order_relaxed);
      }

      /** @brief The frequency at the end of this block, in Hz. It differs from
       *         ``getFrequency()`` in a glide only: go from the one to the other within
       *         the block for a pitch without steps. */
      Flt getNextFrequency() const {
        return _nextFrequency.load(std::memory_order_relaxed);
      }

      /** @brief The frequency of the note itself, in Hz: where a glide ends. For what
       *         depends on the key and not on the pitch of the moment. */
      Flt getNoteFrequency() const {
        return _noteFrequency.load(std::memory_order_relaxed);
      }

      /** @brief Set the note velocity, normalised to [0, 1]. */
      void velocity(Flt v) {
        _velocity.store(v, std::memory_order_relaxed);
      }

      /** @brief Current note velocity in [0, 1]. */
      Flt getVelocity() const {
        return _velocity.load(std::memory_order_relaxed);
      }

      /** @brief Current aftertouch pressure in [0, 1]. In an MPE zone (``synth::mpe``)
       *         it is the highest of that of the note and that of the zone. */
      Flt getAftertouch() const {
        return _aftertouch.load(std::memory_order_relaxed);
      }

      /**
       *  @brief Set the pitch-wheel position, in [-1, 1].
       *
       *  The synth's keyboard state sets it for every voice on a channel; a
       *  class that drives voices without a ``YSE::synth`` (``DSP::sfzSampler``,
       *  issue #1159) sets it here. Values outside [-1, 1] are clamped.
       */
      void pitchWheel(Flt position) {
        position = position < -1.f ? -1.f : (position > 1.f ? 1.f : position);
        _pitchWheel.store(position, std::memory_order_relaxed);
      }

      /**
       *  @brief Current pitch-wheel position in [-1, 1] for this voice's channel.
       *
       *  The keyboard state machine forwards the channel's pitch-wheel value to
       *  every voice sounding on that channel (and primes a new voice with the
       *  current value on note start). ``getPitchBend()`` is how far the note
       *  bends. See docs/design/synth_core.md §5.
       */
      Flt getPitchWheel() const {
        return _pitchWheel.load(std::memory_order_relaxed);
      }

      /**
       *  @brief How far to bend the note now, in semitones.
       *
       *  The pitch wheel times the bend range of the channel, which
       *  ``synth::pitchBendRange`` and MIDI (RPN 0) set. In an MPE zone
       *  (``synth::mpe``) it is the bend of the note itself plus that of the zone.
       *
       *  @param range What a full turn of the wheel is on a channel that got no
       *         range: the choice of the voice.
       */
      Flt getPitchBend(Flt range = 2.f) const {
        return hasPitchBendRange() ? _pitchBend.load(std::memory_order_relaxed)
                                   : getPitchWheel() * range;
      }

      /** @brief Whether the channel has a bend range, as in an MPE zone. If not,
       *         ``getPitchBend()`` uses the one it is given. */
      bool hasPitchBendRange() const {
        return _hasBendRange.load(std::memory_order_relaxed);
      }

      /**
       *  @brief The timbre of the note, in [0, 1]: controller 74, where MPE keyboards
       *         send the place of the finger on the key.
       *
       *  0.5 until that is received. In an MPE zone (``synth::mpe``) each note has its
       *  own; a note without one has that of the zone.
       */
      Flt getTimbre() const {
        return _timbre.load(std::memory_order_relaxed);
      }

      /**
       *  @brief Current value of controller @p number (0..127) on this voice's
       *         channel, in [0, 1].
       *
       *  The mod wheel (1), breath (2), expression (11), the pedals (64, 66, 67)
       *  and so on, right from the first block of the note and always as last
       *  received. 0 for a controller that was never received, unless the
       *  instrument of the voice group gives it a start value; 0 for other
       *  numbers. In an MPE zone (``synth::mpe``) it is the value of the zone, but for
       *  74, which is that of the note. Audio thread: read it in ``process()``.
       */
      Flt getController(int number) const {
        if (_controllers == nullptr || number < 0 || number > 127) return 0.f;
        return _controllers[number];
      }

      /**
       *  @brief Give the voice the controllers of its channel: 128 values in
       *         [0, 1], read where they are for as long as the voice plays.
       *
       *  The synth points every voice at its channel. A class that drives voices
       *  without a ``YSE::synth`` (``DSP::sfzSampler``) does it here, on the
       *  thread that renders the voice. A clone starts without.
       */
      void controllers(const Flt* values) {
        _controllers = values;
      }

      /**
       *  @brief Tell the voice whether its key is down.
       *
       *  Set by the allocator: true on NOTE_ON, false on NOTE_OFF, whatever
       *  the pedals do. A class that drives voices without a ``YSE::synth``
       *  (``DSP::sfzSampler``) sets it here.
       */
      void keyDown(bool down) {
        _keyDown.store(down, std::memory_order_relaxed);
      }

      /**
       *  @brief Whether this voice's key is still down.
       *
       *  False while a pedal holds the note after its key went up: ``intent``
       *  only becomes ``SS_WANTSTOSTOP`` when the pedal lets go. For voices
       *  that sound the key itself coming up (the SFZ sampler's
       *  ``trigger=release_key``, issue #1469).
       */
      bool isKeyDown() const {
        return _keyDown.load(std::memory_order_relaxed);
      }

    protected:
      /** @brief The controllers of the channel, null while the voice has none. */
      const Flt* controllers() const {
        return _controllers;
      }

      /**
       *  @brief Copy the note atomics (and base output buffers) into a fresh,
       *         independently-owned voice.
       *
       *  Provided so a derived ``clone()`` can be a plain copy-construct
       *  (``new MyVoice(*this)``): ``std::atomic`` members are not implicitly
       *  copyable, so the base supplies this. Each instance keeps its own
       *  atomics, so a clone shares no mutable note state with its prototype.
       */
      dspVoice(const dspVoice& o) : dspSourceObject(o) {
        _frequency.store(o._frequency.load(std::memory_order_relaxed), std::memory_order_relaxed);
        _nextFrequency.store(o._nextFrequency.load(std::memory_order_relaxed),
                             std::memory_order_relaxed);
        _noteFrequency.store(o._noteFrequency.load(std::memory_order_relaxed),
                             std::memory_order_relaxed);
        _velocity.store(o._velocity.load(std::memory_order_relaxed), std::memory_order_relaxed);
        _aftertouch.store(o._aftertouch.load(std::memory_order_relaxed), std::memory_order_relaxed);
        _pitchWheel.store(o._pitchWheel.load(std::memory_order_relaxed), std::memory_order_relaxed);
        _pitchBend.store(o._pitchBend.load(std::memory_order_relaxed), std::memory_order_relaxed);
        _hasBendRange.store(o._hasBendRange.load(std::memory_order_relaxed),
                            std::memory_order_relaxed);
        _timbre.store(o._timbre.load(std::memory_order_relaxed), std::memory_order_relaxed);
        _keyDown.store(o._keyDown.load(std::memory_order_relaxed), std::memory_order_relaxed);
      }

    private:
      aFlt _frequency{440.f};
      aFlt _nextFrequency{440.f};
      aFlt _noteFrequency{440.f};
      aFlt _velocity{0.f};
      aFlt _aftertouch{0.f};
      aFlt _pitchWheel{0.f};
      aFlt _pitchBend{0.f}; // semitones, only while _hasBendRange
      aBool _hasBendRange{false};
      aFlt _timbre{0.5f};
      aBool _keyDown{true};
      const Flt* _controllers = nullptr; // audio thread only, the owner's storage
      friend class implementationObject; // sets these but for frequency / velocity, drives intent
    };

  } // namespace SYNTH
} // namespace YSE

#endif // YSE_SYNTH_DSPVOICE_HPP
