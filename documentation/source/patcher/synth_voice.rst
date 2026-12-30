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

In the C API this is ``yse_synth_add_voices_patcher`` (:doc:`c_api`).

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
- As long as the patcher is there, the voices follow it: see `Changing the
  patch while it plays`_.

Changing the patch while it plays
---------------------------------

You edit one patch, and never see the copies. What you do to the patcher
reaches all of them.

**Values** are in every voice by its next block, also while a note sounds:

- ``PassData``, ``PassBang`` and ``SetParameter``;
- a message to an object through its ``pHandle``;
- a ``SetParams`` that writes into the running object, such as a new cutoff for
  ``~lp``;
- a value from the bus for a ``.r`` or a parameter of the patch, and a
  ``.s <name> 1`` in one of the voices;
- a new name for the patcher.

A voice that is silent keeps them for its next note, however many you send. So
does a synth whose sound is paused or stopped. A new value is a step; use
``~param`` for one that has to be smooth.

**The structure** is for the next note: an object or a cord more or less,
``Clear``, ``ParseJSON``, and a ``SetParams`` for which the object is built
again (:ref:`which objects <patcher-setparams>`). To change such an object in a
note, send the number to its inlet. A note that sounds is played to its end as it
was, so it does not click and does not hang.

The engine makes the new copies in the background once you have stopped editing
for 30 ms, or after 250 ms when you do not stop. That needs
``System().update()``, as everything does. ``System().renderOffline()`` does not
wait for you to stop: the next note after the ``update()`` has the edits. Until all
voices have played a note, the patch takes about twice the memory.

A new copy starts like a patch that was just loaded, but with the present
values of its parameters. Another value that you sent earlier, to a ``.r`` for
example, is not in it. So use ``.param`` or ``~param`` for everything that can be
turned.

Once the patcher is destroyed, the voices play on as they are.

Each voice does what the message says, except for a **store with a name**
(``.array``, ``.coll``, ``.dict``, ``.value``), which is one for the patcher and
all voices (see `Names`_). The patcher changes it, and the voices leave it as it
is. So ``append 5`` for an ``.array`` adds one 5, however many voices there are.
What comes after the change in the patch goes on in every voice, with these
limits:

- What an object *took out* or *counted* is only sent in the patcher:
  ``.array.pop``, ``.array.shift`` and ``.array.remove`` send nothing in a voice,
  and neither do the order of ``.array.sort`` and ``.array.scramble`` and the
  number of ``.array.replace`` and ``.array.thin``. To give such a value to the
  voices, pass it on with ``.s <name> 1``.
- After a document for ``.array.deserialize`` or ``.dict.deserialize``, a voice
  sends the reference once the patcher has put the document in the store.
- When only the voice lets the message through to the store, for example a
  ``.gate`` that the note opens, nothing changes it.

The same goes for a parameter that you set, and for what ``.loadbang``,
``.loadmess`` and ``.param`` send when the patch is loaded. Each voice sends that
as well, and so does every new copy after an edit, but the store changes once. In
a patch that you build with ``CreateObject`` the patcher itself never sends it.
There the first voice makes the change, also for an object that you add later.

What they send to a ``.s`` or a ``.forward``, or with ``send`` from a ``.bag`` or a
``.table``, goes out on the bus once as well, and not again after an edit. So the
host hears it once, however many voices there are. A host that subscribes after
the patch was loaded does not hear it, as with a patch without voices. The ``.r``
in each voice gets it when that voice is loaded, also from a ``.s <name> 1``.

A message, or a parameter that you set, that reaches one of these objects goes out
on the bus once too. The patcher sends it, and the voices do not. After a
``.s <name> 1`` or a ``.forward <name> 1`` the ``.r`` in each voice gets what the
patcher sent. So:

- When only the voice lets the message through, for example a ``.gate`` that the
  note opens, nothing goes out on the bus.
- When the voice works out another value than the patcher, for example with the
  pitch of its note, the value of the patcher goes out.

What comes in through the ``.r`` is a message again, also when a voice sent it. So
a ``.s <name> 1`` that comes after that ``.r`` is for the patcher to send.

What a voice does later or by itself changes the store each time, and goes out on
the bus each time: at a note, or after a ``.delay``. A file that is read, is loaded
by each voice.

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
     - at the start of a note, and as the synth moves it
   * - ``.voice`` 1: velocity
     - 0-1
     - at the start of a note
   * - ``.voice`` 2: gate
     - 1 or 0
     - 1 at the start, 0 at the release; 0 and then 1 at a restart
   * - ``.voice`` 3: pressure
     - 0-1
     - at the start, and as it changes
   * - ``.voice`` 4: bend, the pitch wheel
     - -1 to 1
     - at the start, and as it changes
   * - ``.voice`` 5: timbre
     - 0-1
     - at the start, and as it changes
   * - ``.voice`` 6: semitones to bend
     - -192 to 192
     - at the start, and as it changes
   * - ``.voicectl``
     - 0-1
     - at the start, and as it changes

In a block, all values in the patch are sent before any gate, and all of it
before the signal objects run. So when the gate opens the envelope, the pitch
is there, and the first block of a note already sounds right. A pedal that
holds the note holds the gate.

Bend and timbre
---------------

For a patch that bends as far as the synth says, use outlet 6. Send it and the pitch
through a ``~sig`` each, add these with ``~+``, and go on to ``~mtof``. It follows :cpp:func:`YSE::synth::pitchBendRange`, and
on a channel without a range it is two semitones for a full turn of the wheel. With
outlet 4 the patch has a range of its own.

With :cpp:func:`YSE::synth::mpe` the notes of an MPE keyboard each have their own
bend, pressure and timbre, and the patch needs nothing for it. Outlets 3, 5 and 6 are
then those of the note, with what the keyboard sends for all notes added. The timbre is
controller 74: the place of the finger on the key. Outlet 4 is the wheel of the note
alone. The ``.voicectl`` objects give the controllers of the whole keyboard, but for 74.

The bend is sent once per block, about every 3 ms. For fast bends over a wide range,
use a ``~line`` of 3 ms in place of the ``~sig``.

Mono lines and glides
---------------------

:cpp:func:`YSE::synth::mono` and :cpp:func:`YSE::synth::glide` work for a patch as
for any other voice, and the patch needs nothing for it:

- In a **glide** the pitch is sent in every block, with a fraction. That is about
  every 3 ms, which is smooth enough for most sounds. For fast glides over a wide
  range, send the pitch through a ``~line`` of 3 ms before ``~mtof``.
- In a mono mode a **legato** note sends its pitch and nothing else. The envelope
  goes on.
- A **restart** sends all values of the new note, and a gate of 0 just before the
  1, while the voice goes on. ``~adsr`` then runs down in its retrigger time and
  starts again; with ``legato 1`` it goes up from the level it has. The new
  velocity arrives as a step, so smooth it with a ``~line`` when it goes straight
  to a level.

After an edit of the structure (`Changing the patch while it plays`_) the next
restart needs the new copy. The note before it then fades out in 5 ms.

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
  patch does. ``patcherVoice::releaseLimit``, the last argument of
  ``yse_synth_add_voices_patcher`` in C, changes that time, and 0 switches it off.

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
       hears it: once per voice for what a note causes, and once in all for a
       message or a load (see `Changing the patch while it plays`_).
       ``.s <name> 1`` reaches the ``.r`` of every voice, a moment later: at the
       next ``System().update()``.
   * - ``.coll``, ``.dict``, ``.array``, ``.value`` … with a name
     - One store, for the patcher and all voices. So a note can leave something
       for the next one in a ``.value``.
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

``~scope``, ``~spectroscope`` and ``~plot`` only draw, and the host sees the
patch itself and not the voices. They take no time or memory in a voice, and the
log does not name them.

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
