/*
  ==============================================================================

    synthInterface.hpp
    Public interface for the YSE::synth subsystem — a thin, chainable pimpl.

    Implements the #153 slice of §12 ("Public API surface") of
    docs/design/synth_core.md: object creation, voice-group construction, and
    note events. Keyboard state / pedals / controllers / onNoteEvent are the
    next issue (#154) and are intentionally absent here.

  ==============================================================================
*/

#ifndef YSE_SYNTH_SYNTHINTERFACE_HPP
#define YSE_SYNTH_SYNTHINTERFACE_HPP

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "../classes.hpp"
#include "../headers/defines.hpp"
#include "../utils/vector.hpp" // Pos (notePosition / getVoicePosition)
#include "synth.hpp"

namespace YSE {

  namespace CLIP {
    class transport; // befriended below (issue #975)
  }

  namespace MIDI {
    class fileImpl; // befriended below (issue #1449)
  }

  namespace SYNTH {
    class releaseQueue; // befriended below (issue #1442)

    /**
     *  @brief A polyphonic synthesiser voice pool rendered behind one ``YSE::sound``.
     *
     *  Write ``YSE::synth`` (a typedef for this class). Build the pool from a
     *  prototype voice with ``addVoices``, attach it behind a positioned
     *  ``YSE::sound`` with ``sound::create(synth&, ...)``, then drive it with
     *  ``noteOn`` / ``noteOff``. The engine owns polyphony, allocation, voice
     *  stealing and lifecycle; a ``SYNTH::dspVoice`` subclass owns only what a
     *  single voice sounds like.
     *
     *  Like ``YSE::sound`` the interface is **non-copyable**: the implementation
     *  holds this object's address, so the address must stay stable.
     *
     *  @see YSE::SYNTH::dspVoice   For user-subclassable voices.
     *  @see YSE::SYNTH::sineVoice  The reference sine + ADSR voice.
     */
    class API interfaceObject {
    public:
      interfaceObject();
      ~interfaceObject();

      /** @brief Synths are non-copyable (the implementation holds our address). */
      interfaceObject(const interfaceObject&) = delete;
      interfaceObject& operator=(const interfaceObject&) = delete;

      /** @brief Register this synth with the engine.
       *
       *  Must be called before ``addVoices`` / ``noteOn``. Idempotent-safe to
       *  omit: ``sound::create(synth&, ...)`` calls it for you if you have not.
       */
      interfaceObject& create();

      /**
       *  @brief Assign a bus-addressable name to this synth.
       *
       *  Names the synth on the global named bus (issue #388, following the
       *  sound/channel pattern of #123) so live coders can drive it by string
       *  address rather than by C++ handle. Once named ``foo``, the synth
       *  subscribes to (all payloads are ``list[float]`` unless noted; the
       *  full shape contract lives in docs/design/live_coding_dsl.md):
       *
       *  - ``synth.foo.note``       → ``[channel, note, velocity]``, calls ``noteOn()``
       *  - ``synth.foo.off``        → ``[channel, note(, velocity)]``, calls ``noteOff()``
       *  - ``synth.foo.cc``         → ``[channel, number, value]``, calls ``controller()``
       *  - ``synth.foo.bend``       → ``[channel, value]``, calls ``pitchWheel()``
       *  - ``synth.foo.aftertouch`` → ``[channel, note, value]``, calls ``aftertouch()``
       *  - ``synth.foo.alloff``     → ``int``/``float`` channel (bang = all),
       *                               calls ``allNotesOff()``
       *  - ``synth.foo.param.<parameter>`` → a number (``int``/``float``), sets
       *                               that parameter in every voice group whose
       *                               ``parameterList()`` has it
       *
       *  The subscribers run on the control thread and enqueue through the
       *  same RT-safe message inbox as the C++ setters — no new audio-thread
       *  surface. Anonymous synths (the default) are not addressable. Passing
       *  an empty string clears the name and removes the bus subscriptions.
       *  Renaming re-subscribes under the new name.
       *
       *  Two synths cannot share a name: the second ``name()`` is rejected and
       *  logged via the engine's error path; the first registration wins. The
       *  bus is only live between ``System::init()`` and ``System::close()`` —
       *  naming a synth while the engine is down is a no-op, and a name holds
       *  for one session: call ``name()`` again after the next ``init()``.
       *
       *  @param n The name, or ``""`` to make the synth anonymous again.
       *  @return ``*this`` for fluent chaining.
       */
      interfaceObject& name(const std::string& n);

      /**
       *  @brief Clone ``prototype`` ``numVoices`` times into a voice group.
       *
       *  The group responds to note numbers in ``[lowestNote, highestNote]`` on
       *  MIDI ``channel`` (0 = omni). May be called several times to build
       *  layered or split keyboards; a note may sound in more than one matching
       *  group. Cloning happens off the audio thread, on the engine's setup
       *  pool, once a sound attaches the synth (``sound::create(synth&)``), so
       *  the synth becomes playable a short moment after that (when it reaches
       *  ``OBJECT_READY``) — exactly like a file-backed sound is not playable
       *  until its buffer finishes loading. Attaching seals the groups: every
       *  ``addVoices`` made before it is cloned, one made after it is rejected,
       *  and a synth that is never attached is never set up (issue #1177).
       *
       *  @warning ``prototype`` must outlive the resulting setup, or this
       *           synth if it is destroyed first — the engine reads it to clone
       *           but neither copies nor owns it. Call ``addVoices`` before the
       *           synth is attached and played.
       */
      interfaceObject& addVoices(dspVoice& prototype, int numVoices, int channel = 0,
                                 int lowestNote = 0, int highestNote = 127);

      /** @brief How many voice groups there are. ``addVoices`` numbers them from 0;
       *         a call that is rejected adds none. */
      int getNumGroups() const;

      /**
       *  @brief The parameters of the voices of a group: their names, ranges and
       *         values, to set while notes sound (issue #1586).
       *
       *  There from the ``addVoices`` call on. It is null for a group whose voices
       *  list none, and for a group that does not exist. Of the built-in types
       *  ``vaVoice`` has a list. The settings of ``sineVoice`` and ``fmVoice`` do
       *  not change during a note, a ``samplerVoice`` has the controllers of its
       *  instrument, and the parameters of a ``patcherVoice`` are those of its
       *  patcher.
       *
       *  @code
       *  if (auto list = synth.parameterList(0)) list->set("filter_cutoff", 800.f);
       *  @endcode
       *
       *  Two groups made from one prototype share their values. The list stays
       *  valid when the prototype and the synth are gone. Call this on the thread
       *  that calls ``addVoices``; the list itself works on any thread.
       */
      std::shared_ptr<voiceParameters> parameterList(int group) const;

      /** @brief Start a note. ``velocity`` is normalised to [0, 1].
       *
       *  While the synth's sound does not render, because it is paused, stopped,
       *  virtual or not started yet, or the engine is paused, no note starts. When
       *  the sound renders again, the notes that are still held then start, by
       *  their key or by a pedal; those that were let go meanwhile are not heard.
       *  Pedals, controllers, the pitch wheel, aftertouch and the legato, mono,
       *  glide and MPE settings are as last sent. In a mono mode only the note with priority
       *  starts. Notes sent before the voices are set up are all heard.
       *
       *  Messages wait in an inbox of about 1000, which every block empties. A
       *  note that finds it full is dropped, and so is a controller. Note-offs,
       *  ``allNotesOff`` and pedals always arrive, and so do the controllers that end
       *  notes, 120 and 123 to 127. */
      interfaceObject& noteOn(int channel, int noteNumber, float velocity);

      /** @brief Release a note. */
      interfaceObject& noteOff(int channel, int noteNumber, float velocity = 0.f);

      /** @brief Start a note from a ``MUSIC::note`` (uses its pitch/volume/channel). */
      interfaceObject& noteOn(const MUSIC::note& note);

      /** @brief Release the note matching a ``MUSIC::note`` (pitch/channel). */
      interfaceObject& noteOff(const MUSIC::note& note);

      /** @brief Release every held note on ``channel`` (0 = all channels).
       *
       *  A bulk note-off: voices enter their normal release, they are not cut. It
       *  also releases the notes that a pedal holds; controller 123 does not. */
      interfaceObject& allNotesOff(int channel = 0);

      // ---- keyboard state, pedals and controllers (§5) ----------------------

      /** @brief Bend every voice on ``channel``. ``value`` is normalised to
       *  [-1, 1] (0 = centre). ``pitchBendRange`` sets how far that is. */
      interfaceObject& pitchWheel(int channel, float value);

      /** @brief Send a control-change. ``value`` is normalised to [0, 1].
       *
       *  Every CC number is stored as the channel's last value, which voices
       *  read with ``dspVoice::getController``. CC 64 / 66 / 67 also act as the
       *  sustain / sostenuto / soft pedals.
       *
       *  From 120 up they are the channel mode messages of MIDI, whatever their
       *  value (issue #1619):
       *
       *  - 120, all sound off: every note on the channel stops, with a fade of 5 ms
       *    and no release.
       *  - 121, reset all controllers: the pitch wheel, the pressure, the pedals and
       *    the mod wheel (1) go back to 0, and expression (11) to 1. Bank select (0),
       *    volume (7), pan (10), 70 to 79, 91 to 95 and the bend range stay. The others
       *    get the start value of the instrument, or 0.
       *  - 123, all notes off: every key on the channel goes up. A pedal that is down
       *    keeps its notes. 124 to 127 do the same, and change no mode.
       *
       *  122 does nothing. An instrument can use all of them as controllers too. */
      interfaceObject& controller(int channel, int number, float value);

      /** @brief Apply aftertouch pressure, normalised to [0, 1].
       *
       *  ``noteNumber == -1`` is channel-wide (every voice on the channel);
       *  otherwise only the voice(s) sounding that note receive it. A new note
       *  starts at the channel's last channel-wide value, 0 by default. */
      interfaceObject& aftertouch(int channel, int noteNumber, float value);

      /** @brief Sustain pedal (CC 64). Down defers NOTE_OFF releases on the
       *  channel; up releases every note that was waiting on it. */
      interfaceObject& sustain(int channel, bool down);

      /** @brief Sostenuto pedal (CC 66). Down captures the currently-held notes
       *  and sustains only those; up releases them. */
      interfaceObject& sostenuto(int channel, bool down);

      /** @brief Soft pedal (CC 67). While down, notes that START scale their
       *  velocity down; sounding voices are unaffected. */
      interfaceObject& softPedal(int channel, bool down);

      /** @brief Legato mode for sampled instruments: slur the notes that overlap.
       *         Off by default.
       *
       *  While it is on, a note that starts while another one is held, by its key
       *  or by a pedal, takes over from it. It skips the attack: the first
       *  @p offset seconds of its recording and the attack of its envelope. The
       *  held note fades out while the new one fades in, both over @p crossfade
       *  seconds, and starts no release samples. With a @p glide the new note
       *  also slides from the pitch of the old one to its own, in that many
       *  seconds; the two are then at almost one pitch for a moment, where they
       *  can strengthen or weaken each other a little.
       *
       *  So each channel plays one line: of a chord the last note stays, and a
       *  note that was slurred away does not come back when its key is still down
       *  at the end of the next one. A note that starts after the others were let
       *  go has its attack, and so has one that repeats the held key. Notes on
       *  another channel, or of another instrument, have their own line.
       *
       *  The crossfade needs a voice for both notes: with one voice the new note
       *  waits for the old one to be stolen, which is a gap. It counts for the
       *  notes that start after this call. Voices other than
       *  ``SYNTH::samplerVoice`` ignore it. An instrument with recorded
       *  transitions (``trigger=legato``) plays those from their start.
       *
       *  @param on Whether to slur.
       *  @param offset Seconds of the recording to skip, 0 to 10. A loop is
       *         entered at its start at the latest; a sample shorter than this
       *         keeps its attack.
       *  @param crossfade Seconds, 0.005 to 10.
       *  @param glide Seconds, 0 (none) to 10. */
      interfaceObject& legato(bool on, float offset = 0.1f, float crossfade = 0.05f,
                              float glide = 0.f);

      /** @brief Play one note at a time, as a bass or a lead does. Off by default.
       *
       *  Each voice group then plays one line per channel: a new note takes over
       *  the voice of the one before, and so its position. The envelopes go on
       *  from the level they have, so there is no click.
       *
       *  - ``MONO_RETRIGGER``: each note restarts the envelopes.
       *  - ``MONO_LEGATO``: while another key is down the envelopes and the
       *    velocity go on, and only the pitch moves.
       *
       *  With several keys down, @p priority says which one sounds. When that key
       *  goes up, the line goes back to the one of the others with priority, which
       *  restarts the envelopes in ``MONO_RETRIGGER``. A pedal keeps the note that
       *  sounds; the line does not go back to a key that only a pedal holds.
       *
       *  It counts for the notes that start after this call. Works with every
       *  voice type. A sampled note cannot take over the voice of another key: in
       *  a mono mode the old note is released, or slurred when ``legato()`` is on,
       *  and the new one takes another voice, so give the group at least two.
       *
       *  @see glide */
      interfaceObject& mono(MONO_MODE mode, NOTE_PRIORITY priority = PRIORITY_LAST);

      /** @brief Slide to the pitch of each note from that of the one before it on
       *         its channel. Off by default.
       *
       *  The slide is a straight line in semitones that takes the same time for
       *  every interval. It starts from the pitch of that moment, also halfway
       *  through another slide. The first note does not slide. Each voice group
       *  and channel has its own. Outside a mono mode a note slides from the one
       *  that started last.
       *
       *  It counts for the notes that start after this call, for every voice type
       *  but ``SYNTH::samplerVoice``: ``legato()`` has a glide for that.
       *
       *  @param seconds How long a slide takes, 0 (off) to 10.
       *  @param mode Whether every note slides, or only one that starts while
       *         another is held, by its key or by a pedal. */
      interfaceObject& glide(float seconds, GLIDE_MODE mode = GLIDE_ALWAYS);

      /** @brief How far the pitch wheel bends on ``channel`` (1 to 16).
       *
       *  MIDI sets the same with registered parameter 0 (controllers 101, 100, 6 and
       *  38). A channel that got no range bends as each voice type does by itself: 3
       *  semitones for ``SYNTH::fmVoice``, the ``bend_up`` and ``bend_down`` of its
       *  instrument for ``SYNTH::samplerVoice``, and 2 semitones for the others.
       *
       *  In an MPE zone, the range of one member channel is that of all of them.
       *  ``mpe()`` sets the ranges of its zones, so call this after it.
       *
       *  @param channel 1 to 16. Others are ignored.
       *  @param semitones The bend of a full turn of the wheel, 0 to 96. */
      interfaceObject& pitchBendRange(int channel, float semitones);

      /** @brief Play from an MPE keyboard (MIDI Polyphonic Expression), where each
       *         note bends and sounds on its own. Off by default.
       *
       *  Such a keyboard sends each note on a channel of its own, a member channel. A
       *  zone is a row of these with a master channel, which is for all its notes. The
       *  lower zone has master 1 and members from 2 up, the upper zone master 16 and
       *  members from 15 down. For a keyboard that uses all channels, call
       *  ``mpe(15)``.
       *
       *  In a zone:
       *
       *  - The pitch wheel of a member channel bends its note by 48 semitones, and that
       *    of the master bends all notes by 2 more. ``pitchBendRange()`` changes this.
       *  - Pressure is the highest of that of the note and that of the master.
       *  - Controller 74 is the timbre of the note, ``dspVoice::getTimbre``. A note
       *    whose channel got none has that of the master.
       *  - The other controllers, the pedals and ``allNotesOff()`` on the master count
       *    for the whole zone. On a member channel, the controllers and the pedals are
       *    ignored. That goes for controllers 120 to 127 too.
       *  - What a member channel sends reaches a note until its key goes up. The
       *    master also reaches the notes that still sound after that.
       *
       *  A voice group on channel 0 plays all zones, and one on a master channel plays
       *  that zone. Each member channel has its own line in ``mono()``, ``glide()``
       *  and ``legato()``, so these do not work from one note of a zone to the next.
       *
       *  Once it is on, a keyboard or a MIDI file can change the zones with the MPE
       *  configuration message (registered parameter 6 on channel 1 or 16). While it is
       *  off, the synth ignores that message.
       *
       *  Notes on channels that enter or leave a zone are released, and the
       *  controllers of these channels start afresh.
       *
       *  @param lowerMembers Member channels of the lower zone, 0 to 15. 0 is no zone.
       *  @param upperMembers The same for the upper zone. With both zones on there are
       *         14 member channels: the lower zone goes first. */
      interfaceObject& mpe(int lowerMembers, int upperMembers = 0);

      // ---- per-note 3D positioning (§14, issue #170) -----------------------

      /** @brief Clone ``prototype`` once per voice slot as this synth's position
       *  handler, giving every note its own 3D position and movement.
       *
       *  With no handler attached, every voice uses the synth's aggregate
       *  position — so this call is purely additive. Ship-in handlers are
       *  ``SYNTH::staticHandler`` / ``SYNTH::randomSpreadHandler`` /
       *  ``SYNTH::orbitHandler``, or derive your own from
       *  ``SYNTH::positionHandler``.
       *
       *  @warning ``prototype`` must outlive setup, or this synth if it is
       *           destroyed first — the engine reads it to clone but neither
       *           copies nor owns it. Call before the synth is
       *           attached and played (rejected once attached, like
       *           ``addVoices``). */
      interfaceObject& positionHandler(YSE::SYNTH::positionHandler& prototype);

      /** @brief Set a shared handler parameter by index (e.g. the swarm centre
       *  at indices 0..2). All of the synth's live handlers read it next block.
       *  A bounded, allocation-free message — safe to call every control tick. */
      interfaceObject& handlerParam(int index, float value);

      /** @brief Imperatively place the voice(s) sounding ``noteNumber`` on
       *  ``channel`` at ``pos`` (app-driven trajectories). A bounded,
       *  allocation-free message. When a handler is attached it re-steers the
       *  voice next block, so this is primarily for the no-handler case. Right
       *  after ``noteOn()`` it sets where the note starts. */
      interfaceObject& notePosition(int channel, int noteNumber, const Pos& pos);

      /** @brief Current position of a voice sounding (``channel``, ``noteNumber``),
       *  or the origin if none is. Best-effort audio-thread snapshot for
       *  tests / metering. */
      Pos getVoicePosition(int channel, int noteNumber) const;

      /** @brief Install an audio-thread note-rewrite hook, or clear it with
       *  ``nullptr``.
       *
       *  ``func`` runs on the audio thread for every NOTE_ON / NOTE_OFF, before
       *  keyboard bookkeeping and allocation, and may rewrite ``*noteNumber``
       *  and ``*velocity`` in place — the classic use is transposition,
       *  retuning, velocity curves or note filtering. Only a free function or
       *  captureless lambda is accepted (it carries no heap closure). It must
       *  obey the same real-time rules as a voice ``process()``: no allocation,
       *  no locks, no blocking. See docs/design/synth_core.md §7. */
      interfaceObject& onNoteEvent(void (*func)(bool noteOn, float* noteNumber, float* velocity));

      /** @brief Total number of allocated voices across all groups. Zero until
       *  the synth is attached to a sound and its setup has run. */
      int getNumVoices() const;

      /** @brief Whether this interface has a live implementation. */
      bool isValid() const;

    private:
      // Bus addressing (issue #388). Subscribe/unsubscribe the named-bus
      // addresses for this synth. No-ops while the engine bus is down.
      void registerOnBus();
      void unregisterFromBus();
      // Whether this synth has its name on the bus of this session.
      bool isOnBus() const;
      // The addresses of the voice parameters (issue #1586): one for each name in
      // the groups so far that has none yet.
      void registerParameters();
      void setParameter(const std::string& parameter, float value);

      implementationObject* pimpl = nullptr;

      // Bus addressing state. Empty name = anonymous = not on the bus.
      // Handles index 0 = note, 1 = off, 2 = cc, 3 = bend, 4 = aftertouch,
      // 5 = alloff. _busClaim is what the bus gave this synth for the name, 0
      // when it has none. It can be one of an earlier session: ask isOnBus().
      std::string _name;
      std::uint64_t _busHandles[6]{0, 0, 0, 0, 0, 0};
      std::vector<std::pair<std::string, std::uint64_t>> _parameterHandles; // name, handle
      std::uint64_t _busClaim{0};

      friend class YSE::sound; // sound::create(synth&, ...)
      friend class SYNTH::implementationObject; // impl holds our address
      // A clip snapshots pimpl when it is destroyed, to release its notes after
      // this interface may be gone (issue #975).
      friend class CLIP::transport;
      // A player binds to pimpl at create() and holds a reference on it, so its
      // retirement note-offs never need this interface (issue #1181).
      friend class YSE::player;
      // A MIDI file or clip queues pimpl when it lets go of this synth, to
      // release its notes after this interface may be gone (issue #1442).
      friend class releaseQueue;
      // A MIDI file matches a queued pimpl against the synths its block plays
      // into, so it keeps the entry while one still hears it (issue #1449).
      friend class MIDI::fileImpl;
    };

  } // namespace SYNTH
} // namespace YSE

#endif // YSE_SYNTH_SYNTHINTERFACE_HPP
