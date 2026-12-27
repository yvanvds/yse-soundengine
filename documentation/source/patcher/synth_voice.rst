A patch as a synth voice
========================

A :cpp:class:`YSE::synth` plays notes with *voices*. With
:cpp:class:`YSE::SYNTH::patcherVoice` a patch is the voice. Everything that can
play a synth then plays the patch: ``noteOn``, a MIDI file, a
:cpp:class:`YSE::clip`. The synth does the polyphony, the stealing, the pedals
and the position of each note.

.. code-block:: cpp

   YSE::patcher patch;
   patch.create(1);
   patch.ParseJSON(text);

   YSE::SYNTH::patcherVoice voice(patch);
   YSE::synth instrument;
   instrument.create().addVoices(voice, 8);

:doc:`/tutorials/16_patch_as_instrument` builds one step by step. This page is
the reference for what is different inside a voice.

One copy per voice
------------------

Each voice plays a copy of the whole patch, made on the setup thread. The
notes of a chord share nothing but names (see `Names`_).

- The patcher itself makes no sound, and may be destroyed as soon as the
  ``patcherVoice`` exists. The ``patcherVoice`` has to live until the synth is
  set up, like every prototype.
- The copies start with the parameter values the patcher has at that moment
  (``.param``, ``~param``).
- An edit, or a message from the host, after the copies are made does not
  reach them. Controllers do: use ``.voicectl``.

The note
--------

``.voice`` sends what the synth knows about the note, and ``.voicectl <number>
[start]`` one MIDI controller. Neither has an inlet, and there may be as many as
you like, also in a subpatcher or a ``~poly``.

.. list-table::
   :header-rows: 1
   :widths: 34 20 46

   * - Outlet
     - Range
     - Sent
   * - ``.voice`` 0: pitch
     - 0-127
     - at the start of a note
   * - ``.voice`` 1: velocity
     - 0-1
     - at the start of a note
   * - ``.voice`` 2: gate
     - 1 or 0
     - 1 at the start, 0 at the release
   * - ``.voice`` 3: pressure
     - 0-1
     - at the start, and as it changes
   * - ``.voice`` 4: bend
     - -1 to 1
     - at the start, and as it changes
   * - ``.voicectl``
     - 0-1
     - at the start, and as it changes

In a block, all values in the patch are sent before any gate, and all of it
before the signal objects run. So when the gate opens the envelope, the pitch
is there, and the first block of a note already sounds right. A pedal that
holds the note holds the gate.

The output
----------

What reaches a ``~dac`` is the voice. A voice is mono, because the synth gives
it one position: the channels are added up. Give the patcher one channel, or
scale a stereo patch, because the same signal on two channels is twice as loud.

How a note ends
---------------

A voice is taken for the next note once it has ended:

- **With** ``~thispoly``: in the first block in which it is not busy, after it
  has been busy in this note. Connect the envelope to it. This may be before the
  key comes up, as for a drum. ``mute 1`` ends the voice too.
- **Without it**: when the key is up and the output has stayed below -90 dBFS
  for 100 ms. If the patch has echoes further apart than that, use a
  ``~thispoly``.
- If **nothing is connected to a gate outlet**, the voice fades out in 5 ms at
  the release.
- At the latest **30 seconds** after the release it fades out, whatever the
  patch does. ``patcherVoice::releaseLimit`` changes that time, and 0 switches it
  off.

When a note is stolen, or the sound stops, the patch does not get to finish.
The next note on that voice then starts with a gate of 0 just before the 1, and
fades in over 5 ms.

A bang to ``~thispoly`` gives the number of the voice and the number of voices,
to detune or pan them differently for example. Inside a ``~poly``, a
``~thispoly`` belongs to the ``~poly``.

.. _patcher-voice-names:

Names
-----

What a voice does inside itself is private. What has a name and a content is
shared.

.. list-table::
   :header-rows: 1
   :widths: 40 60

   * - Objects
     - In the voices
   * - ``.s`` / ``.r``, ``.forward``, ``~send`` / ``~receive``
     - Stay within the voice. A ``.s`` also goes out on the bus, so the host
       hears it.
   * - ``.coll``, ``.dict``, ``.array``, ``.value`` … with a name
     - One store, for the patcher and all voices. A ``.value`` is how a note can
       leave its pitch for the next one to glide from.
   * - The same without a name
     - One per voice.
   * - ``~buffer``, ``~polybuffer``, ``~sflist``
     - One set of samples, loaded by the patcher. A message that changes the
       buffer does nothing in a voice. ``~record`` and ``~poke`` do write, all
       into the same buffer.

``patcher::ReleaseSharedNames`` gives up the names for the voices too.

Objects that do nothing
-----------------------

These are accepted in a voice and do nothing there. The log names them once, as
a warning:

- ``~adc`` and ``~ezadc``: there is no input;
- the objects with a MIDI port, in and out;
- ``~sfrecord``, and every message that writes a file: all voices would write
  the same one.

Time
----

``.metro`` in milliseconds and ``.clocker`` run on the audio the voice has
rendered, like ``.delay``, and not on the system timer. They stand still while
the voice is silent, and tick at the start of a block. The tempo does not
drift.

See also
--------

- :doc:`objects/midi`: the reference for ``.voice`` and ``.voicectl``.
- :doc:`subpatchers`: ``~poly``, for voices inside one patch.
- :doc:`/api/synth`: the synth, and the other voices.
