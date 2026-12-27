#pragma once
#include "headers/defines.hpp"
#if YSE_ENABLE_MIDI_DEVICE

#include "RtMidi.h" // include path from yse::rtmidi (root CMakeLists.txt)
#include "../midi/midiMessage.hpp"
#include "../headers/enums.hpp"
#include "alsaConnections.h"
#include "jackConnections.h"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>

namespace YSE {
  class midiIn;

  namespace MIDI {

    /** What an input port index named when a device was opened on it, so that a
        later look at the index can tell whether it still names that port
        (issue #1430). */
    struct inSource {
      // "" when the index named no port.
      std::string name;
      // The backend that listed it (issue #1445). The list moves to another
      // backend only while it is empty, and then the index names another port.
      RtMidi::Api api = RtMidi::UNSPECIFIED;
#if YSE_LINUX
      // The device's own end of the connection, as the port it listens to sees
      // it (see deviceManager::connectionsOf); "" when that could not be told.
      std::string connection;
#endif
    };

    /**
     *  @brief The process's one handle on RtMidi's view of the machine — how
     *         many ports there are, what they are called, and one open
     *         ``RtMidiOut`` per port something sends to.
     *
     *  ### Every entry point takes ``mutex_``, and none of them is RT-safe
     *
     *  This was reachable from more than one thread long before it was
     *  synchronised (issue #757): ``system.cpp``'s public queries run on the
     *  control thread, ``inHub::ConnectionFor`` opens an input port while
     *  holding the hub's own lock, ``.midiout`` opens its port from a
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
     *  device index share one ``RtMidiOut``, as long as that index still names
     *  the port it was opened on: indices shift when a port disappears, so a
     *  changed name opens a new port (issue #1425). On ALSA and JACK the
     *  connection must also still exist, since a port recreated under the same
     *  name can take over both name and index (issues #1429, #1433). A virtual
     *  output port (``acquireVirtualMidiOutPort``, issue #1411) is the
     *  process's own port, never shared, but held and closed the same way.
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
     *  At exit every port still open is closed, held or not, after the sender has
     *  sent what is queued (``shutdown``, issue #1580). The manager itself is never
     *  destroyed, so a holder in a static that goes later can still release.
     *
     *  Before this every port stayed open until process exit, which kept an
     *  exclusive Windows driver from every other application and left an ALSA
     *  client in every other process's device list.
     *
     *  ### One backend for the list and every port opened (issue #1445)
     *
     *  A Linux build can have both ALSA and JACK. Left to itself, every
     *  ``RtMidiIn`` / ``RtMidiOut`` built without an API takes the first backend
     *  that lists a port *at that moment*, so the list and a port opened later
     *  by one of its indices could land on different backends. Here the backend
     *  is chosen once, by the same rule over both directions, and every port is
     *  built with it explicitly: by index, virtual, in or out. The choice is
     *  looked at again while the chosen backend lists no port at all, so a
     *  device plugged in after a first look at an empty list still shows up.
     */
    class deviceManager {
    public:
      deviceManager();
      ~deviceManager();

      deviceManager(const deviceManager&) = delete;
      deviceManager& operator=(const deviceManager&) = delete;
      deviceManager(deviceManager&&) = delete;
      deviceManager& operator=(deviceManager&&) = delete;

      /** Close every port and list, for good: from here on no port is listed or
          opened, and releasing one that was held does nothing. The exit of the
          process does this for the one ``DeviceManager()`` returns. Never the
          audio thread. */
      void shutdown();

      /** Whether ``shutdown`` ran, so that every port this manager gave out is
          gone. Any thread. */
      bool isShutDown() const {
        return down.load(std::memory_order_acquire);
      }

      unsigned int getNumMidiInDevices();
      unsigned int getNumMidiOutDevices();

      const std::string getMidiInDeviceName(unsigned int ID);
      const std::string getMidiOutDeviceName(unsigned int ID);

      /** Open @p device on the input port at @p ID and say which port that is.
          When no such port is listed @p device stays closed and the name is
          empty. Never the audio thread. */
      inSource openMidiInPort(YSE::midiIn& device, unsigned int ID);

      /** Whether @p ID still names the port @p source was opened on, and on
          ALSA and JACK whether that connection still exists: a port recreated
          under the same name is another one. A source without a name matches
          an index that names no port. Never the audio thread. */
      bool isMidiInPort(unsigned int ID, const inSource& source);

      /** The backend the device lists come from and every port is opened on
          (issue #1445); ``RtMidi::UNSPECIFIED`` when no backend comes up. Never
          the audio thread. */
      RtMidi::Api backend();
      /** Open the output port at @p ID, or share the one already open if the
          index still names that port and it is still connected, and take one
          reference on it. nullptr (and no reference) when the port cannot be
          opened. Never the audio thread. */
      RtMidiOut* acquireMidiOutPort(unsigned int ID);

      /** Open a virtual output port of this process's own, called @p name, and
          take one reference on it (issue #1411). Every call opens a new port:
          virtual ports are never shared by name. It is released, retained and
          closed like a device port. nullptr (and no reference) when it cannot
          open, with @p result saying whether the backend has no virtual ports
          at all (``VP_UNSUPPORTED``) or refused this one (``VP_FAILED``).
          Never the audio thread. */
      RtMidiOut* acquireVirtualMidiOutPort(const std::string& name, M_VIRTUAL_PORT& result);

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
      // use and flips `initialized`, which is exactly what the lock is for. It
      // chooses the backend again while the chosen one lists no port (#1445).
      bool isPrepared();
      // Caller holds `mutex_`. Builds `midiIn` / `midiOut` on the first
      // compiled backend that lists a port, in RtMidi's order. With none, the
      // last one on a first choice (as RtMidi does), and the current one after.
      bool chooseBackend();

      // Caller holds `mutex_`. The name of input port `ID`, "" when not listed.
      std::string listedMidiIn(unsigned int ID);

      // Serialises every public entry point. Recursive locking is impossible:
      // nothing below the lock re-enters this class from the outside.
      std::mutex mutex_;

      std::unique_ptr<RtMidiIn> midiIn;
      std::unique_ptr<RtMidiOut> midiOut;
      bool initialized = false;
      std::atomic<bool> down{false};

      struct outPort {
        std::unique_ptr<RtMidiOut> port;
        // Holders. 0 means released and waiting for the sender to close it.
        unsigned int references = 0;
        // Which release asked for the pending close; see finishMidiOutPortClose.
        std::uint64_t closeGeneration = 0;
        // What a device port's index was called when it was opened (#1425).
        std::string name;
#if YSE_LINUX
        // The port's own end of the connection, as its destination sees it (see
        // connectionsOf); "" when that could not be told (#1429).
        std::string connection;
#endif
      };

      // Device ports are keyed by their index (0 and up); virtual ports by a
      // negative key of their own, so an index can never find one (#1411). A
      // multimap, since a port still held keeps its key after the device list
      // shifts and another port takes over the index (#1425).
      using outPortMap = std::multimap<std::int64_t, outPort>;

      // Caller holds `mutex_`. midiOutPorts.end() for a pointer not owned here.
      outPortMap::iterator findOutPort(RtMidiOut* port);

      // Caller holds `mutex_`. Whether @p entry, opened under the name its
      // index still carries, still reaches that port. Only ALSA and JACK can
      // be asked; elsewhere the name is all there is.
      bool isConnected(const outPort& entry);

      outPortMap midiOutPorts;

#if YSE_LINUX
      alsaConnections alsa;
      jackConnections jack;

      // Which way MIDI flows through a listed port, seen from this process.
      enum class direction { IN, OUT };

      // Caller holds `mutex_`. What is connected to the port @p api lists as
      // @p name: ALSA client numbers, or JACK port names. Empty when that
      // cannot be told, and then nothing on the port is shared.
      std::set<std::string> connectionsOf(RtMidi::Api api, const std::string& name, direction way);

      // Caller holds `mutex_`. The one connection the port gained since
      // @p before, or "" when there is none or more than one. RtMidi does not
      // say which client it is, so this is how opening a port finds out.
      std::string addedConnection(RtMidi::Api api, const std::string& name, direction way,
                                  const std::set<std::string>& before);
#endif

      // The key of the next virtual port: -1, -2, ...
      std::int64_t nextVirtualKey = -1;

      // Process-wide so a stale close request can never match a port opened
      // later at a recycled address.
      std::uint64_t nextCloseGeneration = 0;
    };

    deviceManager& DeviceManager();

    void GenerateMidiError(const RtMidiError& error);

    /** Whether RtMidi's @p api can open virtual ports: ALSA, JACK and CoreMIDI
        can; Windows MM (and the dummy backend) cannot (issue #1411). */
    bool ApiHasVirtualPorts(RtMidi::Api api);
  } // namespace MIDI
} // namespace YSE

#endif