#pragma once
// Opening a MIDI port by its index in a list that other processes change.
//
// ALSA's sequencer ports are shared by the whole machine. When another process,
// a second test run for one, opens or closes a port between a case's lookup of
// its own port and its use of the index, the index names another port (issue
// #1638). So such a case looks its port up again after each use of the index,
// and starts over when the index no longer names it.

#include <doctest/doctest.h>

#include <string>

#include "headers/defines.hpp"

#if YSE_ENABLE_MIDI_DEVICE

#include "midi/midiDeviceManager.h"
#include "support/timer_pacing.hpp"

namespace TestHelpers {

  // The index of the listed MIDI output or input whose name contains `name`;
  // -1 when there is none. It can miss a port when the list changes under it.
  inline int findMidiPort(const std::string& name, bool outputs) {
    auto& devices = YSE::MIDI::DeviceManager();
    const unsigned int count =
        outputs ? devices.getNumMidiOutDevices() : devices.getNumMidiInDevices();
    for (unsigned int i = 0; i < count; i++) {
      const std::string listed =
          outputs ? devices.getMidiOutDeviceName(i) : devices.getMidiInDeviceName(i);
      if (listed.find(name) != std::string::npos) return static_cast<int>(i);
    }
    return -1;
  }

  // The same, once the port is listed. ALSA lists a new port at once, PipeWire's
  // JACK a moment later.
  inline int awaitMidiPort(const std::string& name, bool outputs) {
    int index = -1;
    pacedUntil(5000, [&] { return (index = findMidiPort(name, outputs)) >= 0; });
    return index;
  }

  // Runs `attempt` until it returns true. It returns false when an index it used
  // no longer names its port, before it checks anything that depends on that
  // index.
  template <typename F> void onSteadyMidiPorts(F attempt) {
    constexpr int kAttempts = 50;
    for (int i = 0; i < kAttempts; i++) {
      if (attempt()) return;
    }
    MESSAGE("the MIDI port list kept changing: not tested");
  }

} // namespace TestHelpers

#endif // YSE_ENABLE_MIDI_DEVICE
