#pragma once
#include "../pObject.h"

#include <cstdint>

/*
  The note of a patch that plays as a synth voice (issue #1479,
  docs/design/patcher_voice.md, "How a note gets in"): `.voice` sends the pitch,
  velocity, gate, pressure, bend and timbre, `.voicectl` one controller.

  Neither has an inlet, and nothing in a patch drives them. The patcher calls
  them at the top of a block, in three passes over all of them
  (patcherImplementation::DeliverNote): every controller, then every value, then
  the gates. So when a gate arrives, everything it needs is there. In a patch
  that is not a synth voice nobody calls them, and they send nothing.
*/

namespace YSE {
  namespace PATCHER {

    struct voiceNote;

    PATCHER_CLASS(mVoice, YSE::OBJ::M_VOICE)
    _NO_MESSAGES
    _NO_CALCULATE

    /** @brief The bend in semitones, timbre, bend, pressure, velocity and pitch: all
     *         at the start of a note, after that what differs from what was sent last. */
    void SendValues(const voiceNote& note, YSE::THREAD thread);

    /** @brief The gate: always when @p force, else when it differs. */
    void SendGate(bool on, bool force, YSE::THREAD thread);

    /** @brief Whether something in the patch listens to the gate. Control thread,
     *         under the patcher's mtx. */
    bool GateConnected() const;

  private:
    static constexpr std::size_t VALUES = 6;
    // By outlet, the gate's left out. Render thread only.
    float sent_[VALUES] = {};
    bool gate_ = false;
    // Nothing sent yet: this object was made while the note already played.
    bool fresh_ = true;
    bool freshGate_ = true;
  };

  PATCHER_CLASS(mVoiceCtl, YSE::OBJ::M_VOICECTL)
  _NO_MESSAGES
  _NO_CALCULATE

  /** @brief The controller, at the start of a note or when it moved. */
  void SendValue(const voiceNote& note, YSE::THREAD thread);

  /** @brief The controller number, or -1 when the argument is none. */
  int Number() const;

  /** @brief The value until the controller is received, or -1 for none. */
  float StartValue() const;

private:
  aInt number_;
  aFlt start_;
  // Render thread only.
  float sent_ = -1.f;
};

} // namespace PATCHER
} // namespace YSE
