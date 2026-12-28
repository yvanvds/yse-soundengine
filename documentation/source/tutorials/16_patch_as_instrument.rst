A patch as an instrument
========================

Goal: build a sound as a patch, and play it like any other synth: chords, a mod
wheel, a pitch bend, a clip.

This tutorial assumes :doc:`05_patcher` and :doc:`06_first_synth`. It has no
demo program. Its code is compiled and run by the test suite
(`Tests/synth/test_patcher_voice_synth.cpp
<https://github.com/yvanvds/yse-soundengine/blob/dev/Tests/synth/test_patcher_voice_synth.cpp>`_),
which plays the chord and measures its pitches. The patch is also there as a
file: ``TestResources/patcher_voice.yap``.

The patch
---------

.. code-block:: text

                 .voice
     pitch  velocity  gate  (pressure)  bend
       |       |        |                 |
     ~sig      |        |               .* 2
       |       |        |                 |
      ~+  <-----------------------------  +
       |       |        |
     ~mtof     |        |          .voicectl 1 0.3
       |       |        |                 |
     ~saw      |        |              .* 5000
       |       |        |                 |
      ~lp  <----------------------------  +
       |       |        |
       |       |  ~adsr 5 200 0.6 300 --- ~thispoly
       |       |        |
      ~*  <-------------+
       |       |
      ~*  <----+
       |
     ~dac

.. literalinclude:: ../../../Tests/synth/test_patcher_voice_synth.cpp
   :language: cpp
   :start-after: tutorial:patch-voice:begin
   :end-before: tutorial:patch-voice:end
   :dedent: 2

Three objects make it an instrument:

- ``.voice`` sends the note: pitch, velocity, gate, pressure, bend and timbre. The
  gate is 1 when the note starts and 0 when it is released, and it comes after all
  the other values. So it can start the envelope: the pitch is already there. Here
  the patch bends by two semitones; outlet 6 is a bend in semitones that follows
  ``synth::pitchBendRange`` and MPE.
- ``.voicectl 1 0.3`` sends controller 1, the mod wheel, from 0 to 1. Until the
  wheel moves it is 0.3.
- ``~thispoly`` tells the synth that the voice is busy, for as long as the
  envelope is above 0. When the release is over, the voice is free for another
  note.

The rest is an ordinary patch for *one* note. There is nothing in it about
chords.

The synth
---------

.. literalinclude:: ../../../Tests/synth/test_patcher_voice_synth.cpp
   :language: cpp
   :start-after: tutorial:patch-voice-synth:begin
   :end-before: tutorial:patch-voice-synth:end
   :dedent: 4

``patcherVoice`` takes the place of the ``sineVoice`` of
:doc:`06_first_synth`. The synth makes eight copies of the patch in the
background, one per voice. It is the synth that you attach to a sound, not the
patcher.

To load the patch from a file instead, replace ``BuildInstrument(patch)`` by
``patch.ParseJSON(text)`` with the contents of ``patcher_voice.yap``.

In C, ``yse_synth_add_voices_patcher`` does the same (:doc:`/patcher/c_api`).

Playing it
----------

.. literalinclude:: ../../../Tests/synth/test_patcher_voice_synth.cpp
   :language: cpp
   :start-after: tutorial:patch-voice-play:begin
   :end-before: tutorial:patch-voice-play:end
   :dedent: 4

Three notes, three voices, each with an envelope of its own. The controllers of
the channel reach all of them:

.. literalinclude:: ../../../Tests/synth/test_patcher_voice_synth.cpp
   :language: cpp
   :start-after: tutorial:patch-voice-wheel:begin
   :end-before: tutorial:patch-voice-wheel:end
   :dedent: 4

From here it is a synth like the others. A clip plays it with
``clip.connect(synth)`` (:doc:`15_clocks_and_clips`), and a position handler
gives each note its own place (:doc:`10_per_note_3d`).

Changing the sound
------------------

The voices follow the patch while it plays. ``patch.PassData``,
``patch.SetParameter`` and the messages to a handle reach all eight at once. A new
object or cord is there from the next note on: a note that sounds is played to
its end as it was.

Next
----

- :doc:`/patcher/synth_voice`: how a voice ends, what the voices share, and what
  does nothing in a voice.
- :doc:`/patcher/objects/midi`: the reference for ``.voice`` and ``.voicectl``.
