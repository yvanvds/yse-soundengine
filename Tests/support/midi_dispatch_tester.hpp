#pragma once
// Test-only access to YSE::midiIn's private dispatch() path.
//
// RtMidi's openVirtualPort() is unavailable on Windows, so tests cannot feed a
// real device. midiIn friend-declares this struct (device.hpp) so tests can
// drive dispatch() directly with synthetic MIDI bytes, deterministically on
// every platform. Shared by test_midi_in.cpp (parser fan-out) and the
// device -> synth routing tests so the friend struct has a single definition.

#include "headers/defines.hpp"
#if YSE_ENABLE_MIDI_DEVICE

#include <cstddef>
#include "RtMidi.h"
#include "midi/device.hpp"

struct MidiInDispatchTester {
  static void dispatch(YSE::midiIn& m, double ts, const unsigned char* bytes, std::size_t len) {
    m.dispatch(ts, bytes, len);
  }

  // Hands `m` an RtMidiIn as its open port, wired as create() and
  // createVirtual() wire theirs (#1434). `m` takes ownership.
  static void adopt(YSE::midiIn& m, RtMidiIn* in, bool virtualPort) {
    in->setCallback(&YSE::midiIn::rtMidiTrampoline, &m);
    m.device = in;
    m.virtualPort = virtualPort;
  }
};

#endif // YSE_ENABLE_MIDI_DEVICE
