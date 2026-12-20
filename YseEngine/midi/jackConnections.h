#pragma once
#include "headers/defines.hpp"
#if YSE_ENABLE_MIDI_DEVICE && YSE_LINUX

#include <memory>
#include <set>
#include <string>

// jack/jack.h stays out of this header, as in alsaConnections.h.
struct _jack_client;

namespace YSE {
  namespace MIDI {

    /**
     *  @brief Asks the JACK server which ports are connected to a port (issue
     *         #1433): ``alsaConnections`` for RtMidi's JACK backend.
     *
     *  Opens a JACK client of its own on first use and keeps it. The client has
     *  no ports, is never activated, and never starts a server. Not thread-safe
     *  (``deviceManager`` calls it under its lock) and never for the audio
     *  thread.
     *
     *  Built without the JACK headers it is never ready and knows no
     *  connections, so nothing on JACK is shared.
     */
    class jackConnections {
    public:
      /** Whether there is a server to ask. */
      bool isReady();

      /** The full names of the ports connected to the port listed as @p port,
          whichever its direction. Empty when there is no such port, or no
          server to ask. */
      std::set<std::string> connectedTo(const std::string& port);

    private:
      struct closer {
        void operator()(_jack_client* handle) const;
      };
      std::unique_ptr<_jack_client, closer> client;
    };

  } // namespace MIDI
} // namespace YSE

#endif
