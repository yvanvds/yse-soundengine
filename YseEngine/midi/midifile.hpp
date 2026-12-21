/*
  ==============================================================================

    midifile.h
    Created: 12 Jul 2014 6:55:28pm
    Author:  yvan

  ==============================================================================
*/

#ifndef MIDIFILE_H_INCLUDED
#define MIDIFILE_H_INCLUDED

#include <string>
#include "../synth/synth.hpp" // YSE::synth (for connect/disconnect)
#include "../headers/defines.hpp"

namespace YSE {
  namespace MIDI {
    /// @cond INTERNAL
    class fileImpl;
    /// @endcond

    /**
     *  @brief Standard MIDI file playback.
     *
     *  Load a ``.mid`` file with ``create``, then control playback with
     *  ``play`` / ``pause`` / ``stop``.
     */
    class API file {
    public:
      file();

      /** @brief Stop playback and let go of every connected synth.
       *
       *  Waits for the audio thread to finish the block it is playing from this
       *  file, if any. Once this returns, the file no longer uses any synth, so
       *  they may be destroyed (issue #1440). The notes the file was sounding
       *  in them are released on the next block, as ``stop`` would (issue
       *  #1442). Control-thread call. */
      ~file();

      /** @brief Load a standard MIDI file.
       *  @return ``true`` on success.
       */
      bool create(const std::string& fileName);

      /** @brief Start or resume playback. */
      void play();

      /** @brief Pause playback. Resume with ``play``. */
      void pause();

      /** @brief Stop playback and rewind to the start. */
      void stop();

      /** @brief Route this file's playback into a synth.
       *
       *  While the file plays, every note / controller / pitch-bend event it
       *  contains is delivered to ``synth`` (block-accurately, on the audio
       *  thread). May be called for several synths to drive them together.
       *
       *  @warning ``synth`` must outlive the connection: ``disconnect`` it (or
       *           destroy this file) before destroying the synth. */
      void connect(YSE::synth& synth);

      /** @brief Stop routing this file's playback into ``synth``.
       *
       *  Waits for the audio thread to finish the block it is playing from this
       *  file, if any. Once this returns, the file no longer uses ``synth``, so
       *  it may be destroyed (issue #1436). The notes the file was sounding in
       *  it are released on the next block, as ``stop`` would (issue #1442).
       *  Control-thread call. */
      void disconnect(YSE::synth& synth);

    private:
      fileImpl* pimpl;
    };
  } // namespace MIDI
} // namespace YSE

#endif // MIDIFILE_H_INCLUDED
