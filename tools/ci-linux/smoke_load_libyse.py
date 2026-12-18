#!/usr/bin/env python3
"""Load a release libyse.so and call into it (#1412).

release.yml runs this in stock ubuntu:24.04 and ubuntu:26.04 containers, with
only the packages docs/release-notes/linux-runtime-deps.md names installed,
before it publishes a release. v3.2.1 needed librtmidi.so.6 and failed to load
on 26.04, which ships only librtmidi.so.7.

ctypes opens the library with RTLD_NOW, so every NEEDED library and versioned
symbol has to resolve. The MIDI device counts then run the statically linked
RtMidi in the process. A container has no ALSA sequencer, so RtMidi fails to
open one and libyse has to report 0 devices rather than let it escape.

Usage: smoke_load_libyse.py <path/to/libyse.so>
"""

import ctypes
import sys


def main(argv):
    if len(argv) != 2:
        print(f"usage: {argv[0]} <path/to/libyse.so>", file=sys.stderr)
        return 2
    path = argv[1]
    try:
        lib = ctypes.CDLL(path)
    except OSError as e:
        print(f"error: {path} does not load: {e}", file=sys.stderr)
        return 1

    lib.yse_version.restype = ctypes.c_char_p
    lib.yse_system_get.restype = ctypes.c_void_p
    for name in ("yse_system_num_midi_in_devices", "yse_system_num_midi_out_devices"):
        fn = getattr(lib, name)
        fn.argtypes = [ctypes.c_void_p]
        fn.restype = ctypes.c_uint

    print(f"loaded {path}")
    print(f"  yse_version: {lib.yse_version().decode()}")
    system = lib.yse_system_get()
    print(f"  MIDI in devices:  {lib.yse_system_num_midi_in_devices(system)}")
    print(f"  MIDI out devices: {lib.yse_system_num_midi_out_devices(system)}")
    print("OK")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
