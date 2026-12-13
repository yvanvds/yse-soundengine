#pragma once
#include "headers/defines.hpp"
#if YSE_ENABLE_MIDI_DEVICE

#include "../dependencies/rtmidi/include/RtMidi.h"
#include "../midi/midiMessage.hpp"
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>

namespace YSE {
  namespace MIDI {

    /**
     *  @brief The process's one handle on RtMidi's view of the machine — how
     *         many ports there are, what they are called, and one open
     *         ``RtMidiOut`` per port something sends to.
     *
     *  ### Every entry point takes ``mutex_``, and none of them is RT-safe
     *
     *  This was reachable from more than one thread long before it was
     *  synchronised (issue #757): ``system.cpp``'s public queries run on the
     *  control thread, ``inHub::OpenPortIfNeeded`` asks for the input count
     *  while holding the hub's own lock, ``.midiout`` opens its port from a
     *  message handler, and ``.midiinfo``'s rescan enumerates on the background
     *  pool. Meanwhile ``isPrepared`` lazily constructs the ``RtMidiIn`` /
     *  ``RtMidiOut`` members and flips ``initialized``, and ``acquireMidiOutPort``
     *  mutates ``midiOutPorts`` — both plain data races under concurrent calls.
     *
     *  A mutex is the right answer rather than a compromise: **every** entry
     *  point here already allocates, returns a ``std::string``, or opens a
     *  device, so none of them was ever safe on the audio callback and locking
     *  costs a caller that may lock nothing at all. The rule this class asks of
     *  its callers is therefore unchanged and is the whole contract: *the audio
     *  thread must never call any of this*. ``.midiinfo`` keeps that rule by
     *  enumerating on the background pool (``midiPortScanner``); ``.midiout``
     *  does not yet, and its lazy open is tracked separately.
     *
     *  ### Lock ordering
     *
     *  ``inHub`` takes its own ``mtx`` and then calls in here, so the order is
     *  always ``inHub::mtx`` → ``deviceManager::mutex_``. Nothing in this class
     *  calls back into ``inHub``, so the reverse edge does not exist and the
     *  pair cannot deadlock. ``releaseMidiOutPort`` hands a port to
     *  ``MIDI::outSender`` only after dropping ``mutex_``, and the sender calls
     *  back into ``finishMidiOutPortClose`` holding its own close lock, so that
     *  pair is always ``outSender`` → ``deviceManager`` too.
     *
     *  ### Output ports are reference-counted (issue #1407)
     *
     *  Every holder of an output port — a ``YSE::midiOut`` (which is what a
     *  ``.midiout`` box holds) and each clip transport connected to one — owns
     *  one reference, taken by ``acquireMidiOutPort`` or ``retainMidiOutPort``
     *  and given back by ``releaseMidiOutPort``. Holders that ask for the same
     *  device index share one ``RtMidiOut``.
     *
     *  Releasing the last reference does not close the port on the spot. The
     *  pointer may still sit in ``MIDI::outSender``'s queues — a ``.midiout``
     *  message or a clip's note-off on its way out — and the sender would then
     *  dereference a freed port. So the release hands the port to the sender,
     *  which closes it (``finishMidiOutPortClose``) once it has sent everything
     *  queued before the release. A holder that acquires the same index in
     *  between simply takes the still-open port back, and the stale close
     *  request is recognised by its generation and ignored.
     *
     *  Before this every port stayed open until process exit, which kept an
     *  exclusive Windows driver from every other application and left an ALSA
     *  client in every other process's device list.
     */
    class deviceManager {
    public:
      deviceManager();
      ~deviceManager();

      deviceManager(const deviceManager&) = delete;
      deviceManager& operator=(const deviceManager&) = delete;
      deviceManager(deviceManager&&) = delete;
      deviceManager& operator=(deviceManager&&) = delete;

      unsigned int getNumMidiInDevices();
      unsigned int getNumMidiOutDevices();

      const std::string getMidiInDeviceName(unsigned int ID);
      const std::string getMidiOutDeviceName(unsigned int ID);

      /** Open the output port at @p ID, or share the one already open, and
          take one reference on it. nullptr (and no reference) when the port
          cannot be opened. Never the audio thread. */
      RtMidiOut* acquireMidiOutPort(unsigned int ID);

      /** Take one more reference on a port this manager already holds open —
          a clip transport connecting to a ``midiOut``'s port. A pointer this
          manager does not own is ignored. Never the audio thread. */
      void retainMidiOutPort(RtMidiOut* port);

      /** Give one reference back. The last one hands the port to
          ``MIDI::OutSender()`` to close once every message already queued for
          it is sent. A pointer this manager does not own is ignored. Never the
          audio thread. */
      void releaseMidiOutPort(RtMidiOut* port);

      /** Sender side of ``releaseMidiOutPort``: close and free @p port, unless
          it was acquired again since the release that asked for this close
          (``generation`` no longer matches). Called by ``MIDI::outSender``
          once nothing queued can still reach the port. */
      void finishMidiOutPortClose(RtMidiOut* port, std::uint64_t generation);

      /** Diagnostics / tests: output ports currently open, including ones
          released and waiting for the sender to close them. */
      std::size_t openMidiOutPortCount();

      /** Diagnostics / tests: references held on @p port; 0 for a port this
          manager does not own (or one waiting to be closed). */
      unsigned int midiOutPortReferences(RtMidiOut* port);

    private:
      // Caller holds `mutex_`: this constructs the RtMidi backends on first
      // use and flips `initialized`, which is exactly what the lock is for.
      bool isPrepared();

      // Serialises every public entry point. Recursive locking is impossible:
      // nothing below the lock re-enters this class from the outside.
      std::mutex mutex_;

      std::unique_ptr<RtMidiIn> midiIn;
      std::unique_ptr<RtMidiOut> midiOut;
      bool initialized = false;

      struct outPort {
        std::unique_ptr<RtMidiOut> port;
        // Holders. 0 means released and waiting for the sender to close it.
        unsigned int references = 0;
        // Which release asked for the pending close; see finishMidiOutPortClose.
        std::uint64_t closeGeneration = 0;
      };

      // Caller holds `mutex_`. midiOutPorts.end() for a pointer not owned here.
      std::map<unsigned int, outPort>::iterator findOutPort(RtMidiOut* port);

      std::map<unsigned int, outPort> midiOutPorts;

      // Process-wide so a stale close request can never match a port opened
      // later at a recycled address.
      std::uint64_t nextCloseGeneration = 0;
    };

    deviceManager& DeviceManager();

    void GenerateMidiError(const RtMidiError& error);
  } // namespace MIDI
} // namespace YSE

#endif