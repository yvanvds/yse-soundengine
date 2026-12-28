/*
  ==============================================================================

    patcherVoice.hpp
    A patch as the sound of a YSE::synth voice (issue #1479).

    Contract: docs/design/patcher_voice.md.

  ==============================================================================
*/

#ifndef YSE_SYNTH_PATCHERVOICE_HPP
#define YSE_SYNTH_PATCHERVOICE_HPP

#include <memory>

#include "dspVoice.hpp"
#include "../headers/types.hpp"

namespace YSE {
  class patcher;

  /// @cond INTERNAL
  namespace PATCHER {
    class patcherImplementation;
    class voiceSource;
    struct voiceSlot;
  } // namespace PATCHER
  /// @endcond

  namespace SYNTH {

    /**
     *  @brief A voice whose sound is a patch: what a ``YSE::patcher`` plays
     *         becomes an instrument for a ``YSE::synth``.
     *
     *  @code
     *  YSE::patcher patch;
     *  patch.create(1);
     *  patch.ParseJSON(text); // with a .voice for the note and a ~dac
     *
     *  YSE::SYNTH::patcherVoice voice(patch);
     *  YSE::synth instrument;
     *  instrument.create().addVoices(voice, 8);
     *  @endcode
     *
     *  Every voice plays a copy of its own, made on the setup thread, so the
     *  notes of a chord have their own envelopes and, with a position handler,
     *  their own place. The patcher itself makes no sound and may be destroyed
     *  as soon as this object exists. While it is there, the voices follow it.
     *
     *  **Edits.** Everything that sets a value reaches every voice by its next
     *  block: ``PassData``, ``SetParameter``, a message to a handle, a
     *  ``SetParams`` that does not build the object again, a value for a ``.r``
     *  from the bus, a new name for the patcher. A voice that is silent has them
     *  for its next note. An object or a cord more or less is for the next note:
     *  a voice that sounds plays its note out as it was. The new copies are made
     *  in the background, shortly after the last edit, and need the host to call
     *  ``System().update()``. They start with the value every parameter of the
     *  patch has (``.param``, ``~param``); other values sent before are not in
     *  them, as after loading a patch.
     *
     *  **In the patch**, ``.voice`` gives the pitch, velocity, gate, pressure, bend
     *  and timbre of the note, and ``.voicectl`` one MIDI controller. All values
     *  arrive before the gate, and both before the first block of the note is
     *  rendered. What goes to a ``~dac`` is the voice: it is mono, and the
     *  channels are added up. In a glide (``synth::glide``) and in a mono mode
     *  (``synth::mono``) the pitch also moves while the note sounds. Where a mono
     *  mode restarts the envelopes, the patch gets a gate of 0 and then 1 while it
     *  goes on.
     *
     *  **A note ends** when a ``~thispoly`` in the patch says that it is no
     *  longer busy, which may be before the key comes up. Without one it ends
     *  when the key is up and the output has been below -90 dBFS for 100 ms. A
     *  patch that does not use the gate fades out in 5 ms at the release. In
     *  every case the voice ends at the latest ``releaseLimit()`` after the
     *  release.
     *
     *  **Names.** ``.s`` / ``.r`` and ``~send`` / ``~receive`` stay within a
     *  voice, though the host still hears a ``.s`` on the bus. Stores such as
     *  ``.coll`` with a name, and sample buffers, are shared by the patcher and
     *  all voices. In a voice, MIDI ports, ``~sfrecord`` and messages that write
     *  files do nothing, and ``.metro`` and ``.clocker`` run on the time the voice has
     *  rendered.
     */
    class API patcherVoice : public dspVoice {
    public:
      /** @brief A voice that plays @p source. Call ``source.create()`` first:
       *         without it the voice is silent, which the log says. */
      explicit patcherVoice(patcher& source);
      ~patcherVoice() override;

      patcherVoice& operator=(const patcherVoice&) = delete;
      patcherVoice(patcherVoice&&) = delete;
      patcherVoice& operator=(patcherVoice&&) = delete;

      /** @brief Seconds after its release at which a voice fades out and ends,
       *         whatever the patch does, so a patch that never gets silent does
       *         not keep its voices. 30 by default, 0 for no limit. Set it before
       *         the synth is attached to a sound. */
      patcherVoice& releaseLimit(Flt seconds);
      /** @brief The limit set, in seconds. */
      Flt releaseLimit() const {
        return releaseLimit_;
      }

      void process(SOUND_STATUS& intent) override;
      dspVoice* clone() override;
      std::unique_ptr<keyboardState> createKeyboardState() const override;
      void takenAway() override;
      void suspended() override;
      void place(int number, int voices) override;
      void frequency(Flt midiNote) override;
      /** @brief A note can take over this voice, unless an edit of the patch waits
       *         for its next note: that has to come in between. */
      bool restarts() const override;

    private:
      patcherVoice(const patcherVoice& prototype);

      // The start of a note: false, and nothing changed, when the graph cannot
      // be rendered in this block. `goesOn`: it takes over from the one that sounds.
      bool Start(bool goesOn);
      void End(SOUND_STATUS& intent);
      // Before a note: change over to the newest copy, if there is one.
      void TakeNewest();
      // Fade `out` along: in after a cut, out when `fadeOut_` is running.
      void Fade(DSP::buffer& out);

      std::shared_ptr<PATCHER::voiceSource> source_;
      // Where newer copies come from. Null in the prototype and in a voice whose
      // patch could not be built.
      std::shared_ptr<PATCHER::voiceSlot> slot_;
      // The copy this voice plays; null where slot_ is.
      PATCHER::patcherImplementation* graph_ = nullptr;
      Flt releaseLimit_ = 30.f;
      aFlt midiNote_{69.f};

      // Audio thread only from here on.
      bool playing_ = false;
      bool released_ = false;
      // The last gate the patch got was 1.
      bool gateOpen_ = false;
      // The note before this one was cut off while it sounded.
      bool cut_ = false;
      // In samples.
      int fadeLength_ = 1;
      int fadeIn_ = 0; // still to go
      int fadeOut_ = 0; // still to go; 0: none
      Dbl silent_ = 0.;
      Dbl sinceRelease_ = 0.;
    };

  } // namespace SYNTH
} // namespace YSE

#endif // YSE_SYNTH_PATCHERVOICE_HPP
