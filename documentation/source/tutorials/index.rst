Tutorials
=========

A guided tour of libYSE, organised in five progressive phases that mirror
the bundled demos in
`Demo.Windows.Native <https://github.com/yvanvds/yse-soundengine/tree/master/Demo.Windows.Native>`_.
Each tutorial corresponds to a real, compilable demo — the snippets shown
here are pulled directly from those files, so they stay in sync as the
demos evolve.

Work through them in order if you are new to libYSE; jump straight to the
one you need if you are looking up a specific capability.

Phase 1 — Fundamentals
----------------------

The minimum you need to put a sound on the speakers.

.. toctree::
   :maxdepth: 1

   01_play_a_sound
   02_sound_properties

Other demos in this phase:

- ``Demo12_AudioTest`` — toggle the engine's built-in sine-wave test tone via
  ``YSE::System().AudioTest(true)``. Useful for diagnosing output routing
  problems.

Phase 2 — Spatial audio and mixing
----------------------------------

3D positioning, virtualisation, channels, and audio devices.

.. toctree::
   :maxdepth: 1

   01_3d_positioning
   03_channels

Other demos in this phase:

- ``Demo03_Virtual`` — load 100 sounds and let the engine virtualise the
  ones too far from the listener. Set the audible cap with
  ``YSE::System().maxSounds(...)``.
- ``Demo06_Devices`` — enumerate audio output devices and switch between
  them at runtime via ``YSE::System().getDevice(...)`` and ``openDevice``.

Phase 3 — Effects and streaming
-------------------------------

Reverb zones, large-file streaming, seeking.

.. toctree::
   :maxdepth: 1

   04_reverb

Other demos in this phase:

- ``Demo09_Streaming`` — stream a large audio file from disk by passing
  ``streaming = true`` to ``YSE::sound::create``.
- ``Demo10_FilePosition`` — seek to arbitrary playback positions with
  ``YSE::sound::time(samples)``.

Phase 4 — Advanced DSP and integration
--------------------------------------

Custom audio sources, occlusion, virtual file I/O.

- ``Demo07_DspSource`` — feed audio from a custom subclass of
  ``YSE::DSP::dspSourceObject`` (a Shepard-tone generator built from 11 sine
  oscillators).
- ``Demo08_Occlusion`` — register an occlusion callback with
  ``YSE::System().occlusionCallback(...)`` so the engine attenuates sounds
  by world geometry.
- ``Demo11_VirtualIO`` — load audio data from in-memory byte buffers via
  ``YSE::BufferIO`` instead of the file system. Useful for game-engine
  asset packs and Android.

Phase 5 — Synthesis and control
-------------------------------

Modular synthesis, presets, device resilience, MIDI.

.. toctree::
   :maxdepth: 1

   05_patcher
   11_patcher_step_sequencer
   12_patcher_subpatched_voice
   13_patcher_midi_synth
   14_patcher_presets

The four patcher tutorials after ``05_patcher`` have no demo program. Their
code lives in ``Tests/patcher/test_patcher_tutorials.cpp``, where the test
suite builds each patch, plays it and checks what it hears.

Other demos in this phase:

- ``Demo15_RestartAudio`` — pause / resume / handle device disconnection
  with ``YSE::System().pause()`` and ``autoReconnect(...)``.
- ``Demo16_Midi`` — enumerate MIDI output ports with
  ``YSE::System().getNumMidiOutDevices()`` and send note-on/off via
  ``YSE::midiOut``.
- ``Demo17_MidiPatcher`` — pipe MIDI messages into a patcher graph through
  ``.noteon`` / ``.noteoff`` / ``.controlchange`` objects.

Phase 6 — Synths, instruments, and effects
------------------------------------------

Polyphonic synthesis, custom and sampled/FM instruments, channel-strip
mixing, and per-note 3D. The first five correspond to ``Demo18``–``Demo21``.
The last one plays a patch as a synth and has no demo program: the test suite
runs its code, in ``Tests/synth/test_patcher_voice_synth.cpp``.

.. toctree::
   :maxdepth: 1

   06_first_synth
   07_custom_dspvoice
   08_instruments
   09_mixing_inserts_sends
   10_per_note_3d
   16_patch_as_instrument

Phase 7 — Musical time
----------------------

Named beat clocks and clips that loop notes against them. This tutorial has
no demo program.

.. toctree::
   :maxdepth: 1

   15_clocks_and_clips

How to follow along
-------------------

The demos compile alongside the engine — see
:doc:`/intro/install`. Once built, run them from ``build/bin/`` so the
hard-coded ``../../TestResources/...`` paths resolve correctly:

.. code-block:: sh

   cd build/bin
   ./Demo00       # play a sound
   ./Demo02       # 3D positioning
