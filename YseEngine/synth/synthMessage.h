/*
  ==============================================================================

    synthMessage.h
    Tagged control message from the synth interface to its implementation.

    Implements §6 ("Message op-set") of docs/design/synth_core.md. Unlike the
    old loosely-typed synth message (which aliased a single Flt[3] across every
    op and carried a latent field-aliasing bug), each op reads and writes its
    own named struct, so no field is ever read under the wrong name.

  ==============================================================================
*/

#ifndef YSE_SYNTH_SYNTHMESSAGE_H
#define YSE_SYNTH_SYNTHMESSAGE_H

#include <type_traits>

#include "synth.hpp"
#include "../headers/types.hpp"

namespace YSE {
  namespace SYNTH {

    /*
       Message objects carry a control event from a synth interfaceObject to its
       implementationObject across the per-impl lock-free SPSC inbox. They are a
       way to ensure threadsafe and lockfree communication between the two.
    */
    // A controller value at or above this counts as a pedal "down" when a pedal
    // arrives as a raw CC (64/66/67) rather than via the typed pedal setters.
    inline constexpr Flt kPedalThreshold = 0.5f;

    // Named per-op payloads. Each op touches exactly the fields it means — no
    // positional aliasing.
    struct NoteOnData {
      Int channel;
      Int note;
      Flt velocity;
    };
    struct NoteOffData {
      Int channel;
      Int note;
      Flt velocity;
    };
    struct AllOffData {
      Int channel; // 0 = all channels
    };
    struct WheelData {
      Int channel;
      Flt value; // [-1, 1]  (handled by #154)
    };
    struct ControllerData {
      Int channel;
      Int number;
      Flt value; // [0, 1]   (handled by #154)
    };
    struct AftertouchData {
      Int channel;
      Int note; // -1 = channel-wide  (handled by #154)
      Flt value;
    };
    struct PedalData {
      Int channel;
      Bool down; // SUSTAIN / SOSTENUTO / SOFTPEDAL  (handled by #154)
    };
    // Per-note positioning ops (#170). Pos is stored as three loose Flt (not a
    // Pos member) so the message stays trivial — no positional aliasing.
    struct HandlerParamData {
      Int index;
      Flt value;
    };
    struct NotePositionData {
      Int channel;
      Int note;
      Flt x, y, z; // the target position, unpacked
    };

    // The legato mode, all of it (issue #1474). Times in seconds.
    struct LegatoData {
      Bool on;
      Flt offset;
      Flt crossfade;
      Flt glide;
    };

    // The mono mode and the glide (issue #1588). The glide in seconds, 0 = off.
    struct MonoData {
      MONO_MODE mode;
      NOTE_PRIORITY priority;
    };
    struct GlideData {
      Flt seconds;
      GLIDE_MODE mode;
    };

    // The number of member channels of each MPE zone, and the bend range of a channel
    // in semitones (issue #1591).
    struct MpeData {
      Int lower;
      Int upper;
    };
    struct BendRangeData {
      Int channel;
      Flt semitones;
    };

    // The payloads are no union on purpose (issue #1616). SonarCloud takes a copy
    // of a whole union member for a write to it, and then reports every other
    // member as type punning. The unused ones cost 124 bytes in each message.
    class messageObject {
    public:
      /** Selects which payload below is set; the others have no value. */
      MESSAGE ID;

      NoteOnData noteOn; // NOTE_ON
      NoteOffData noteOff; // NOTE_OFF
      AllOffData allOff; // ALL_NOTES_OFF
      WheelData wheel; // PITCH_WHEEL
      ControllerData cc; // CONTROLLER
      AftertouchData touch; // AFTERTOUCH
      PedalData pedal; // SUSTAIN / SOSTENUTO / SOFTPEDAL
      HandlerParamData handlerParam; // HANDLER_PARAM
      NotePositionData notePosition; // NOTE_POSITION
      LegatoData legato; // LEGATO
      MonoData mono; // MONO
      GlideData glide; // GLIDE
      MpeData mpe; // MPE
      BendRangeData bendRange; // BEND_RANGE
    };

    // The inbox copies messages on the audio thread.
    static_assert(std::is_trivially_copyable_v<messageObject>);

  } // namespace SYNTH
} // namespace YSE

#endif // YSE_SYNTH_SYNTHMESSAGE_H
