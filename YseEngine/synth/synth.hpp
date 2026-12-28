/*
  ==============================================================================

    synth.hpp
    Forward-declaration hub for the YSE::synth subsystem.

    Mirrors sound/sound.hpp: declares the four-part subsystem split (interface,
    implementation, message, manager) plus the voice base, and defines the
    MESSAGE op-set and the public `YSE::synth` typedef. Implements §2 ("Object
    model") of docs/design/synth_core.md.

  ==============================================================================
*/

#ifndef YSE_SYNTH_SYNTH_HPP
#define YSE_SYNTH_SYNTH_HPP

namespace YSE {
  /** Every subSystem consists out of several classes which are meant to work
      together: an interface, implementation, manager, message and a message
      enumeration. The synth subsystem mirrors the sound subsystem one-for-one.
  */
  namespace SYNTH {
    class interfaceObject;
    class implementationObject;
    class messageObject;
    class managerObject;
    class dspVoice;
    class positionHandler;
    class voiceParameters;

    /** The control events the interface can push onto an implementation's
        lock-free inbox. #153 wires up the note ops (NOTE_ON / NOTE_OFF /
        ALL_NOTES_OFF); the pedal / controller / wheel / aftertouch ops are
        declared here as the fixed contract but handled by #154 (keyboard
        state). There is deliberately no CALLBACK op — onNoteEvent is a direct
        atomic function pointer (#154), never a queued message. */
    enum MESSAGE {
      NOTE_ON,
      NOTE_OFF,
      ALL_NOTES_OFF,
      PITCH_WHEEL,
      CONTROLLER,
      AFTERTOUCH,
      SUSTAIN,
      SOSTENUTO,
      SOFTPEDAL,
      // Per-note positioning (#170). HANDLER_PARAM updates the synth's shared
      // handler-param block; NOTE_POSITION imperatively places sounding notes.
      HANDLER_PARAM,
      NOTE_POSITION,
      LEGATO, // the legato mode (issue #1474)
      MONO, // one note at a time (issue #1588)
      GLIDE, // the pitch slides from note to note (issue #1588)
      MPE, // the zones of MPE (issue #1591)
      BEND_RANGE, // how far the pitch wheel of a channel bends (issue #1591)
    };

    /** @brief How ``synth::mono`` plays the notes of a channel. */
    enum MONO_MODE {
      MONO_OFF, ///< Every note has a voice of its own. The default.
      MONO_RETRIGGER, ///< One note at a time. Each note restarts the envelopes.
      MONO_LEGATO, ///< One note at a time. While another key is down only the pitch moves.
      MONO_MODE_COUNT_, ///< Sentinel: number of modes, not a valid value. Keep last.
    };

    /** @brief Which of the keys that are down sounds in a mono mode. */
    enum NOTE_PRIORITY {
      PRIORITY_LAST, ///< The one that was struck last. The default.
      PRIORITY_HIGHEST, ///< The highest one.
      PRIORITY_LOWEST, ///< The lowest one.
      NOTE_PRIORITY_COUNT_, ///< Sentinel: number of priorities, not a valid value. Keep last.
    };

    /** @brief Which notes ``synth::glide`` slides to. */
    enum GLIDE_MODE {
      GLIDE_ALWAYS, ///< Every note but the first. The default.
      GLIDE_HELD, ///< Only a note that starts while another one is held.
      GLIDE_MODE_COUNT_, ///< Sentinel: number of modes, not a valid value. Keep last.
    };
  } // namespace SYNTH

  /** Users just write ``YSE::synth`` to get an interface object. */
  typedef SYNTH::interfaceObject synth;
} // namespace YSE

#endif // YSE_SYNTH_SYNTH_HPP
