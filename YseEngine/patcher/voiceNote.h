#pragma once
#include "../headers/types.hpp"

#include <atomic>

namespace YSE {
  namespace PATCHER {

    /**
     *  @brief The note a patch plays as a synth voice (issue #1479): what the
     *         synth says about it, and what the patch answers with ``~thispoly``.
     *
     *  Filled in by ``SYNTH::patcherVoice`` before each block it renders.
     *  ``patcherImplementation::DeliverNote`` hands it to every ``.voice`` and
     *  ``.voicectl``. The render thread only, but for the answer: a
     *  ``~thispoly`` can also get a message on another thread.
     */
    struct voiceNote {
      /** @brief MIDI note number, with a fraction. */
      Flt pitch = 60.f;
      /** @brief 0 to 1. */
      Flt velocity = 0.f;
      /** @brief 0 to 1. */
      Flt pressure = 0.f;
      /** @brief The pitch wheel of its channel, -1 to 1. */
      Flt bend = 0.f;
      /** @brief 0 to 1. */
      Flt timbre = 0.5f;
      /** @brief How far to bend it, ``dspVoice::getPitchBend``. */
      Flt semitones = 0.f;
      bool gate = false;
      /** @brief 128 values from 0 to 1, or null: all 0. */
      const Flt* controllers = nullptr;

      /** @brief This is the first block of the note: everything is sent. */
      bool start = false;
      /** @brief The patch still has the gate of the note before it, so a gate of
       *         0 comes first. */
      bool reopen = false;
      /** @brief Set by the delivery: something in the patch listens to the gate. */
      bool gateConnected = false;

      /** @brief The voice in its group, from 1, and how many that has. */
      int number = 1;
      int voices = 1;

      Flt Controller(int index) const {
        return controllers != nullptr ? controllers[index] : 0.f;
      }

      /** @brief ``~thispoly``: the voice is busy, or no longer. */
      void SetBusy(bool on) {
        if (on) wasBusy_.store(true, std::memory_order_relaxed);
        busy_.store(on, std::memory_order_relaxed);
      }
      /** @brief ``~thispoly``: muted, which ends the note. */
      void SetMuted(bool on) {
        muted_.store(on, std::memory_order_relaxed);
      }

      /** @brief A new note: nothing said yet. */
      void ForgetAnswer() {
        busy_.store(false, std::memory_order_relaxed);
        wasBusy_.store(false, std::memory_order_relaxed);
        muted_.store(false, std::memory_order_relaxed);
      }
      /** @brief Whether the patch says by itself when this note is over. */
      bool Answers() const {
        return wasBusy_.load(std::memory_order_relaxed);
      }
      /** @brief The patch says the note is over. */
      bool Over() const {
        return muted_.load(std::memory_order_relaxed) ||
               (wasBusy_.load(std::memory_order_relaxed) && !busy_.load(std::memory_order_relaxed));
      }

    private:
      std::atomic<bool> busy_{false};
      std::atomic<bool> wasBusy_{false};
      std::atomic<bool> muted_{false};
    };

  } // namespace PATCHER
} // namespace YSE
