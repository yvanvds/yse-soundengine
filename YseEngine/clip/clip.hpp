/*
  ==============================================================================

    clip.hpp
    Created for issue #250 — clip transport.

  ==============================================================================
*/

#ifndef YSE_CLIP_CLIP_HPP
#define YSE_CLIP_CLIP_HPP

#include <string>
#include <vector>

#include "../headers/defines.hpp"
#include "../synth/synth.hpp" // YSE::synth (for connect/disconnect)

namespace YSE {

  /**
   *  @brief One timed note event in a clip, positioned in *beats*.
   *
   *  Times are beat offsets on the clip's bound domain clock, not absolute
   *  seconds — the transport evaluates them against the clock every audio
   *  block, so a tempo change on the clock bends the clip immediately with no
   *  rescheduling. ``startBeat`` is taken modulo the clip's loop length, so an
   *  event repeats every loop.
   */
  struct clipEvent {
    /** Beat within the loop at which the note starts (>= 0). Counts from the
        clock's beat 0 after ``play``, from the given beat after ``playAt``. */
    double startBeat = 0.0;
    /** Note length in beats. The note-off fires ``durationBeats`` after each
        note-on, independent of the event list — so a note still sounding when
        the list is swapped is released on time even if it vanished from the new
        list. */
    double durationBeats = 0.0;
    /** MIDI channel, 1..16. */
    int channel = 1;
    /** MIDI note number, 0..127. */
    int pitch = 60;
    /** Velocity, normalized to [0, 1]. */
    float velocity = 0.8f;
    /** Optional per-note pitch bend, normalized to [-1, 1] (0 = none). Emitted
        as a channel pitch-wheel just before the note-on — Phi voices fractional
        / microtonal pitch as nearest semitone + bend. */
    float pitchBend = 0.0f;
  };

  /// @cond INTERNAL
  namespace CLIP {
    class transport;
  }
  /// @endcond

#if YSE_ENABLE_MIDI_DEVICE
  class midiOut; // midi/device.hpp — external MIDI-out sink target (issue #350)
#endif

  /**
   *  @brief A looping clip transport: plays a timed note-event list against a
   *         domain clock, dispatched from the audio thread.
   *
   *  The clip binds to a named domain clock (see ``System().createClock``). It
   *  owns an immutable list of ``clipEvent`` and a loop length in beats. Every
   *  audio block it converts that block's boundaries into a beat window on the
   *  clock and fires exactly the events whose crossings fall inside it — so the
   *  UI thread never dispatches a note, and tempo changes on the clock bend the
   *  clip with no rescheduling.
   *
   *  The event list is replaceable while playing: ``setEvents`` publishes a new
   *  list that the transport swaps in at the next block boundary, lock-free with
   *  respect to the audio thread. Sounding-note bookkeeping survives the swap —
   *  a note that vanished from the new list still gets its note-off on time.
   *
   *  Output targets one or more ``YSE::synth`` instances (block-accurate, on
   *  the audio thread, via the RT-safe internal event queues) and — on builds
   *  with ``YSE_ENABLE_MIDI_DEVICE`` — one or more external MIDI output ports
   *  (issue #350): fired messages are stamped with an absolute send time and
   *  drained by a dedicated sender thread, so the RtMidi send never happens on
   *  the audio callback.
   *
   *  Multiple clips run concurrently, each on its own clock. Non-copyable /
   *  non-movable — wrap in a ``unique_ptr`` if you need transferable ownership.
   */
  class API clip {
  public:
    clip();

    /** @brief Stop playback and let go of every connected synth.
     *
     *  Waits for the audio thread to finish the block it is playing from this
     *  clip, if any. Once this returns, the clip no longer uses any synth, so
     *  they may be destroyed (issue #1439). Control thread only. */
    ~clip();

    clip(const clip&) = delete;
    clip& operator=(const clip&) = delete;
    clip(clip&&) = delete;
    clip& operator=(clip&&) = delete;

    /** @brief Bind the clip to a domain clock by name.
     *
     *  @param clockName Name of a live domain clock (``System().createClock``).
     *  @return ``true`` on success; ``false`` if no live clock owns the name.
     *
     *  Binding shares the clock's lifetime (issue #707), so the two can be
     *  destroyed in either order: ``destroyClock`` on a bound clock stops it
     *  advancing, and a clip on a stopped clock simply stops firing rather than
     *  reading a freed object. Control thread only. */
    bool create(const std::string& clockName);

    /** @brief Replace the event list. Takes effect at the next block boundary,
     *         lock-free with respect to the audio thread. Control thread only. */
    clip& setEvents(const std::vector<clipEvent>& events);

    /** @brief Set the loop length in beats. Values <= 0 disable looping (events
     *         fire once). Control thread only. */
    clip& loopLength(double beats);

    /** @brief Route this clip's playback into a synth. Every note / pitch-bend
     *         it fires is delivered to ``synth`` block-accurately on the audio
     *         thread. May be called for several synths.
     *
     *  @warning ``synth`` must outlive the connection: ``disconnect`` it (or
     *           destroy this clip) before destroying the synth. Control thread
     *           only. */
    clip& connect(YSE::synth& synth);

    /** @brief Stop routing this clip's playback into ``synth``.
     *
     *  Waits for the audio thread to finish the block it is playing from this
     *  clip, if any. Once this returns, the clip no longer uses ``synth``, so it
     *  may be destroyed (issue #1439). The notes the clip was sounding in it
     *  are released on the next block, as ``stop`` would (issue #1443).
     *  Control thread only. */
    clip& disconnect(YSE::synth& synth);

#if YSE_ENABLE_MIDI_DEVICE
    /** @brief Route this clip's playback to an external MIDI output port
     *         (issue #350). Present only when libyse was built with
     *         ``YSE_ENABLE_MIDI_DEVICE=ON``.
     *
     *  The transport keeps deciding event timing block-accurately on the audio
     *  thread; the fired messages are stamped with an absolute send time and
     *  handed to a dedicated sender thread through a bounded lock-free queue —
     *  the RtMidi send never happens on the audio callback.
     *
     *  ``out`` must have opened a port (``midiOut::create``) before connecting;
     *  connecting an unopened ``midiOut`` is ignored. The clip holds the
     *  device port open while connected, so the ``midiOut`` object itself may
     *  be destroyed after connecting; the port closes once neither holds it
     *  (issue #1407). May be called for several ports.
     *  Control thread only. */
    clip& connect(midiOut& out);

    /** @brief Stop routing this clip's playback to ``out``'s port.
     *
     *  The notes the clip was sounding on it get their note-offs on the next
     *  block (issue #1443); the clip holds the port open until they are
     *  queued. Control thread only. */
    clip& disconnect(midiOut& out);
#endif

    /** @brief Start (or restart) playback now, in step with the clock: event
     *         times count from the clock's beat 0, so a loop comes in wherever
     *         the clock is. Replaces a pending ``playAt``. */
    clip& play();

    /** @brief Start playback when the clock reaches ``beat``, with the clip's
     *         beat 0 at ``beat`` (issue #1428).
     *
     *  Event times and loop passes count from ``beat``: an event at
     *  ``startBeat`` 0 plays there, with or without a loop, whatever ``beat``
     *  is relative to the loop length. A ``beat`` the clock has already passed
     *  starts the clip at once, in phase with that origin; the events it missed
     *  are not played.
     *
     *  A clip that is already playing plays on until ``beat``, releases its
     *  notes there and starts over. ``isPlaying`` turns true when the start
     *  happens, not when it is scheduled. A new call replaces the pending
     *  beat; ``play``, ``stop`` and ``cancelPlayAt`` drop it. A ``beat`` that
     *  is not finite is ignored. Control thread only. */
    clip& playAt(double beat);

    /** @brief Drop a pending ``playAt``. No effect once the start happened. */
    clip& cancelPlayAt();

    /** @brief Stop playback at once; emits note-offs for everything currently
     *         sounding. Also drops a pending ``playAt`` or ``stopAt``. */
    clip& stop();

    /** @brief Stop playback when the clock reaches ``beat`` (issue #1428): no
     *         note starts at or after ``beat``, and notes still sounding are
     *         released there. A ``beat`` already passed stops at once.
     *
     *  A pending ``playAt`` on the same or a later beat stays and starts the
     *  clip again. On one clock, a clip with ``stopAt(b)`` hands over to one
     *  with ``playAt(b)``: the first clip's note-offs reach a shared synth or
     *  MIDI port before the second clip's note-ons. A new call replaces the
     *  pending beat; ``stop`` and ``cancelStopAt`` drop it, ``play`` does not.
     *  A ``beat`` that is not finite is ignored. Control thread only. */
    clip& stopAt(double beat);

    /** @brief Drop a pending ``stopAt``. No effect once the stop happened. */
    clip& cancelStopAt();

    /** @brief Whether the clip is currently playing. */
    bool isPlaying() const;

  private:
    CLIP::transport* pimpl;
  };

} // namespace YSE

#endif // YSE_CLIP_CLIP_HPP
