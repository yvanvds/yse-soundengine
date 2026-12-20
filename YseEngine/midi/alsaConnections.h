#pragma once
#include "headers/defines.hpp"
#if YSE_ENABLE_MIDI_DEVICE && YSE_LINUX

#include <memory>
#include <set>
#include <string>

// alsa/asoundlib.h stays out of this header: it would reach every TU that
// includes midiDeviceManager.h.
struct _snd_seq;

namespace YSE {
  namespace MIDI {

    /** An ALSA sequencer address. Negative fields: no address. */
    struct alsaAddress {
      int client = -1;
      int port = -1;
    };

    /** The address RtMidi puts at the end of an ALSA port's listed name
        (``"<client>:<port> 129:0"``), or no address when there is none. */
    alsaAddress ParseAlsaAddress(const std::string& listedName);

    /** The one client in @p after that is not in @p before, or -1 when there is
        none or more than one. RtMidi does not say which ALSA client it is, so
        this is how opening a port finds out. */
    int AddedClient(const std::set<int>& before, const std::set<int>& after);

    /**
     *  @brief Asks the ALSA sequencer which clients are connected to a port.
     *
     *  RtMidi cannot tell whether a port it opened is still connected:
     *  ``isPortOpen`` is only its own flag, and a port that went away and came
     *  back can be listed under the very same name (issue #1429). The kernel
     *  does know, as it drops a port's connections with the port.
     *
     *  Opens a sequencer client of its own on first use and keeps it, as RtMidi
     *  does for enumerating. Not thread-safe (``deviceManager`` calls it under
     *  its lock) and never for the audio thread.
     */
    class alsaConnections {
    public:
      /** The sequencer clients sending to @p destination. Empty when there is
          no such port, or no sequencer to ask. */
      std::set<int> sendersTo(const alsaAddress& destination);

      /** The other direction: the sequencer clients receiving from @p source
          (issue #1430). */
      std::set<int> receiversOf(const alsaAddress& source);

    private:
      // `type` is a snd_seq_query_subs_type_t.
      std::set<int> connectedTo(const alsaAddress& address, int type);

      struct closer {
        void operator()(_snd_seq* handle) const;
      };
      std::unique_ptr<_snd_seq, closer> sequencer;
    };

  } // namespace MIDI
} // namespace YSE

#endif
