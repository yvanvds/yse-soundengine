.. Notes for the Sampling category. Format: _data/patcher_notes/README.md.

.. patcher-object:: ~buffer

Holds audio samples under a name. The sampling objects that name the same
buffer play it, record into it or read it. The name is shared by every
patch and by the host program: a host can load ``drums`` and a patch can
play it, or the other way round. Without a name the buffer is private.

The arguments are ``name [file] [duration] [channels]``. The file is loaded,
and the size (in milliseconds) and channel count are set, when the object is
created. A number in the file's place is the duration. A ``~buffer`` that
gives only a name keeps whatever the buffer already holds.

**Messages**

- ``read <file> [start] [duration] [channels]``: load an audio file. Times
  are in milliseconds. Without a duration the whole file is read and the
  buffer takes its length. With one, the buffer keeps its length, is cleared,
  and that much is read into its start. The buffer keeps its own channel
  count unless ``channels`` is given (``0`` takes the file's); extra file
  channels are mixed into the buffer's channels in turn.
- ``replace <file>``: load the whole file and take its length and channel
  count.
- ``readagain``: repeat the last ``read`` or ``replace``.
- ``write <file>``: save every channel. The extension picks the format:
  ``.aif`` / ``.aiff``, ``.flac``, anything else WAV.
  ``writewave``, ``writeaiff`` and ``writeflac`` choose it explicitly.
- ``clear``; ``fill <value>``; ``fill sin [cycles] [divisor]`` and
  ``fill cos ...`` (``fill cos 1 4`` is a quarter cycle).
- ``apply <window> [half]``: multiply by a ``triangle``, ``hamming``,
  ``hanning``, ``blackman``, ``welch`` or ``kaiser [beta]`` window.
  ``half`` uses the falling half only, as a fade out. Also
  ``apply gain <factor>``, ``apply offset <value>`` and ``apply getdeltas``
  (each sample minus the one before).
- ``normalize [peak]``: scale so the loudest sample is ``peak``
  (default 1).
- ``setsize <ms> [channels]`` and ``sizeinsamps <samples> [channels]``:
  resize, keeping what fits.
- ``crop <start> <end>`` (ms) and ``crop_samples <start> <end>``: keep only
  that range.
- ``duplicate <name>``: copy another buffer.
- ``sr <rate>``: set the sample rate the samples are at, without changing
  them.
- ``getsamps``, ``getsize``, ``getsr``, ``getchans``: send ``samps <n>``,
  ``size <ms>``, ``sr <Hz>`` or ``chans <n>`` out of the right outlet.

Every message is carried out in the background, in the order it was sent,
so the audio never waits for a file. A query answers after the messages sent
before it. The left outlet bangs when a ``read``, ``replace`` or
``readagain`` has finished; a file that cannot be read sends nothing.

The background work of one patcher goes through four places, shared by every
object that loads or saves files, and a place stays taken until the next
audio block has collected its result. A message that finds them all taken
waits in the ``~buffer`` and moves on at a later block, still in order. Up to
64 messages can wait in one ``~buffer``. A message sent while 64 are waiting
is dropped, and a line in the log names the ``~buffer`` and the message.
Waiting messages move only while the patch renders.

.. code-block:: text

   [~buffer drums kit.wav]       loads kit.wav when the patch opens
   [~buffer scratch 2000 2]      two seconds of silence, in stereo

.. patcher-object:: ~polybuffer

Holds a numbered collection of buffers: the ``~polybuffer kit`` holds
``kit.1``, ``kit.2``, ``kit.3`` and so on, in the order they were added.
Each one is an ordinary named buffer, so ``~play kit.2`` or ``~groove kit.1``
plays it. A player may name a buffer before the collection fills it. Every
``~polybuffer`` with the same name, in any patch, shares one collection,
and so does the host program. Without a name the collection gets one of its
own, ``polybuffer-<n>``; ``getbufferlist`` tells it.

The arguments are ``name [embed] [quiet]``.

**Messages**

- ``append <file>``: load a sound file into a new buffer at the end.
- ``appendempty [ms] [channels]``: add a silent buffer that long, at the
  engine's sample rate.
- ``readfolder <folder>``: load every sound file in a folder, in the natural
  order of their names (``hit2`` before ``hit10``). Hidden files, subfolders
  and files that are not sound files are skipped.
- ``writetofolder <folder>``: save every buffer as a WAV file in the folder,
  under the name of the file it was loaded from, or its buffer name
  (``kit.3.wav``) when it has none or that name is already taken. Empty
  buffers are skipped.
- ``clear``: empty every buffer and remove it from the collection. A player
  still naming ``kit.1`` falls silent. The next buffer added is ``kit.1``
  again.
- ``send <index> <message>``: pass a ``~buffer`` message to the buffer at
  that index, or to all of them with index 0: ``send 0 normalize``,
  ``send 2 fill 0``. The queries are not passed on.
- ``dump``: send ``index name file ms channels rate`` for each buffer
  (``none`` when it was not loaded from a file).
- ``getbufferlist``: send ``bufferlist`` and the buffer names, then ``done``.
- ``getshortname``: send each buffer's name and the name of its file without
  the extension (``kit.1 kick``), then ``done``.
- ``getcount``: send ``count <n>``. ``getsize``: send ``size <bytes>``, the
  memory the samples take.

The answers come out of the left outlet. The right outlet bangs when a change
has finished. As with ``~buffer``, every message is carried out in the
background, in the order it was sent; a file that cannot be read sends no
bang. An answer is limited to 16 KB; lines past that are left out. A message
that finds the patch's four places for background work taken waits in the
``~polybuffer`` and moves on at a later block, still in order, as it does in
a ``~buffer``: up to 64 of them, and a message sent while 64 are waiting is
dropped, with a line in the log.

With ``embed`` 1 the patch saves the collection: the file each buffer was
loaded from, or the length and channel count of an empty one, never the
samples. Opening the patch loads them again, in the same order. If the
collection is already loaded when a patch opens it, the patch keeps it as it
is and a warning is logged; ``quiet`` 1 leaves the warning out.

Windows and the mouse belong to the host program. ``append``, ``readfolder``
and ``writetofolder`` without a name, ``open``, ``wclose`` and dropping files
on the object do nothing. The host sends the messages instead.

.. code-block:: text

   [readfolder samples/drums(
   |
   [~polybuffer kit]             kit.1, kit.2, ... one per file

   [start(
   |
   [~play kit.2]                 plays the second file

.. patcher-object:: ~info

Reports what the buffer of its name holds. The argument names the buffer;
``set <name>`` names another one, and ``set`` alone names none. A bang sends
the report, from the right outlet to the left, so the sample rate arrives
last:

- outlet 9: the path of the file last loaded into the buffer, as it was given
  to ``read`` or ``replace``;
- outlet 8: how many channels that file has. Without a file, the buffer's own
  channel count;
- outlet 7: the file's name, without its folders;
- outlet 6: the buffer's length in milliseconds;
- outlets 5 and 4: the end and start of the file's release loop, in
  milliseconds;
- outlets 3 and 2: the end and start of its sustain loop;
- outlet 1: the file's instrument data as one list: base note, detune in
  cents, lowest and highest note, lowest and highest velocity, and gain;
- outlet 0: the rate the samples are at, in Hz.

What the buffer does not have is not sent: no file name, path, loops or
instrument data before a file is loaded, and no loop the file does not
define. The loops and instrument data come from an AIFF file's instrument
chunk (sustain and release loop) or a WAV file's sampler chunk (its first
two loops; a WAV file states no key or velocity range and no gain, so those
come out as 0 127 0 127 1). Loop points are where the file puts them: they do
not move when the buffer is cropped or resized afterwards. The file details
stay until another file is loaded.

The report is gathered in the background and arrives at the start of a later
audio block, after any message sent to a ``~buffer`` in the same patch before
the bang. So ``read`` followed by a bang reports the new file. The usual
patch wires the left outlet of ``~buffer`` (a bang when a file has loaded)
into ``~info``:

.. code-block:: text

   [~buffer drums]
    |
   [~info drums]      reports every file loaded into drums

.. patcher-object:: ~peek

Reads and writes one sample of the buffer of its name at a time, by message.
The arguments are ``name [channel] [clip]``. Channels count from 1, sample
indexes from 0.

- An index (an int, or a float, which is truncated) in the left inlet sends
  the sample there out of the outlet.
- A value sent to the middle inlet first is written at the next index
  instead, and nothing is sent. The value is used once.
- A list ``index value [channel]`` in the left inlet writes at once. A
  channel given there stays the channel afterwards.
- The right inlet sets the channel.
- ``clip 1`` (the default, also the third argument) limits written values to
  -1 to 1; ``clip 0`` writes them as they are.

An index or channel outside the buffer reads and writes nothing. Everything
happens as the message arrives, so ``~peek`` works with the audio stopped,
and a value it writes is heard by every object playing the buffer from the
next sample they read. Messages that reach one ``~peek`` from two threads
at the same moment are not queued: the second one is ignored.

``set <name>`` switches to another buffer; ``set`` alone leaves ``~peek``
without one. The buffer is looked up in the background and the next index
or list uses it, with the audio stopped too. The switch is not saved with
the patch: a reloaded ``~peek`` uses the buffer of its argument.

.. code-block:: text

   [~peek table]     5 in the left inlet sends sample 5
                     0.5 in the middle, then 5 on the left, writes 0.5 there

.. patcher-object:: ~poke

Writes a signal into the buffer of its name, each sample at the position a
second signal gives. The arguments are ``name [channel]``; channels count
from 1.

- Left inlet: the values. A number is used while no signal is connected. A
  list ``value index [channel]`` writes one value at once; a channel given
  there stays the channel afterwards.
- Middle inlet: where each value goes, in samples from 0, truncated to a
  whole sample. A number is used while no signal is connected; it starts at
  -1. An index below 0, or past the end of the buffer, writes nothing, so
  -1 pauses writing.
- Right inlet: the channel.

Values are written as they are, without clipping, and every reader of the
buffer hears them at once. A signal counter into the middle inlet records:

.. code-block:: text

   [~adc]          -> [~poke loop] left inlet: the samples to record
   [~count 0 0 1]  -> [~poke loop] middle inlet: 0, 1, 2 ... one per sample

Changing the buffer from a ``~buffer`` message while ``~poke`` writes is
safe; whatever ``~poke`` writes while the change is being made is lost, and
it carries on in the changed buffer.

``set <name>`` in the left inlet switches to another buffer, looked up in
the background and written from a later block on; ``set`` alone stops
writing. The switch is not saved with the patch: a reloaded ``~poke``
writes the buffer of its argument.

.. patcher-object:: ~index

Reads the buffer of its name at the positions a signal gives, one sample
each, without interpolation. The arguments are ``name [channel]``; channels
count from 1.

- Left inlet: where to read, in samples from 0. A fractional position reads
  the whole sample below it. A number is used while no signal is connected;
  it starts at 0. Below 0 reads the first sample and past the end the last.
- Right inlet: the channel. A channel the buffer does not have reads
  silence, as does a name no buffer holds samples for yet.

A signal counter into the left inlet plays the buffer back at its own pace,
one sample per sample, which suits a buffer used as a table of values (a
window shape, a step sequence) rather than a sound to play at another pitch:

.. code-block:: text

   [~count 0 512 1]   0, 1, 2 ... 511, and again
    |
   [~index window]    the samples of window, in order

Reading follows the same rule for a fractional position as ``~poke``
writing, so one index signal into both reads back what was written there.
Changes to the buffer, from a ``~buffer`` message or a ``~poke``, are heard
from the next block.

``set <name>`` in the left inlet switches to another buffer, looked up in
the background and read from a later block on; ``set`` alone reads silence.
The switch is not saved with the patch: a reloaded ``~index`` reads the
buffer of its argument.

.. patcher-object:: ~table

Reads the first channel of the buffer of its name as a table of values:
entry 0 is its first sample. The arguments, all after the name optional,
are ``name interp extend inmap_lo inmap_hi outscale_lo outscale_hi
inputmode triggermode range signed``; a message of the same name changes
each while the patch runs.

- ``interp``: 0 reads the entry at or below the index, 1 a straight line
  between the two around it (1.5 between 5 and 10 reads 7.5), 2 the
  nearest entry.
- ``extend``: an index outside the table reads 0 (0), the first or last
  entry (1), the entry it reaches with the table repeated (2: 130 in a
  table of 128 reads entry 2), or leaves the output as it was (3).
- ``inmap lo hi``: the input from ``lo`` to ``hi`` covers the table,
  whatever its length. ``inmap 0 1`` turns a 0-1 phase into an index, so a
  ``~phasor`` with ``extend 2`` and ``interp 1`` plays the table as a wave.
  ``inmap none``, or two equal numbers, turns it off.
- ``outscale lo hi``: the value range comes out as ``lo`` to ``hi``. The
  value range is 0 to ``range - 1``, or ``-range`` to ``range`` with
  ``signed 1``; ``range`` starts at 128. ``outscale none`` turns it off.
- ``inputmode``: 0 reads at the index the input gives. 1 steps to the next
  entry on every trigger in the input, 2 jumps to a random entry, each
  entry as likely as its value is large (entries at 0 or below are never
  chosen). ``triggermode`` 0 counts a change from 0 to anything else as a
  trigger, 1 any change.

.. code-block:: text

   [~phasor 2]
    |
   [~table curve 1 2 0 1]   the buffer curve, twice a second, smoothly

A number in the inlet is used while no signal is connected: the index, or
a trigger in inputmodes 1 and 2. ``next`` and ``prev`` step one entry up or
down, wrapping round the ends, and keep a fractional part. ``goto <index>``
sets where the next ``next`` or ``prev`` goes without changing the output;
a new ``~table`` reads entry 0 on its first ``next``. ``bang`` jumps to a
random entry by weight, whatever the mode.

The table is as long as the buffer. Fill it with a ``~buffer`` message, a
``~poke``, or from the host; changes are heard from the next block.
``name <name>`` or ``set <name>`` switches to another buffer, looked up in
the background and read from a later block on; ``set`` alone reads
silence. Messages are not saved with the patch: a reloaded ``~table`` reads
the buffer and uses the settings of its arguments.

.. patcher-object:: ~lookup

Uses part of the buffer of its name as a transfer function: a signal from
-1 to 1 reads the table from its first entry to its last, and the value
found there comes out. Draw a curve into the buffer and every signal sent
through is bent by it, which is waveshaping distortion. A straight line from
-1 to 1 lets the signal through unchanged; a curve that flattens towards the
ends softens the peaks; a squaring curve doubles a sine's pitch.

.. code-block:: text

   [~cycle 220]
    |
   [~lookup curve]   the sine, bent by the curve drawn into curve

The arguments are ``name [offset] [size] [chan]``. The table starts at
frame ``offset`` (default 0), which -1 reads, and ends before frame
``size`` (default 512), counted from the start of the buffer, so it holds
``size - offset`` entries: a larger offset makes the table shorter. A size
past the end of the buffer stops at its last frame, so a buffer shorter
than 512 samples is used whole. ``chan`` is the buffer channel, from 1.

- Left inlet: the signal looked up, or a number used while no signal is
  connected. 0 reads the middle of the table, and a position between two
  entries reads the straight line between them. Beyond -1 or 1 the output
  is 0, so keep the input in range (a ``~clip -1 1`` before it, for
  instance).
- Middle inlet: the offset. Right inlet: the size. Both take a number, or a
  signal read at the first sample of each block.

``chan <n>``, ``offset <n>`` and ``size <n>`` in the left inlet change the
channel and the table while the patch runs. ``set <name>`` switches to
another buffer, looked up in the background and read from a later block on;
``set`` alone reads silence, as does a table without entries. Changes to the
buffer, from a ``~buffer`` message, a ``~poke`` or the host, are heard from
the next block. Messages and numbers are not saved with the patch: a
reloaded ``~lookup`` uses its arguments.

.. patcher-object:: ~record

Records signals into the buffer of its name. The arguments, all after the
name optional, are ``name channels append loop loopstart loopend``.
``channels`` (1 to 64) sets how many signal inlets there are: the first
signal goes into buffer channel 1, the second into channel 2, and so on. A
buffer with fewer channels drops the signals it has no channel for, and
its channels past the last signal are left as they are.

- The signal inlets record what reaches them. An unconnected one records
  silence.
- A number other than 0 in the left inlet starts recording, 0 stops it.
  Changes take effect at the next block.
- The two inlets on the right set the start point and the end point, in
  milliseconds into the buffer. An end point of 0, the default, is the end
  of the buffer; ``reset`` puts both back to 0, so recording covers the
  whole buffer again. ``loopstart <ms>`` and ``loopend <ms>`` in the left
  inlet do the same as the two inlets.
- A start begins at the start point, also while recording already runs.
  With ``append 1`` it carries on where the last recording stopped instead,
  as long as that is between the points.
- Recording stops when it reaches the end point. With ``loop 1`` it
  carries on from the start point, over and over, until it is stopped.
- The outlet sends a sync signal: while recording, where each sample goes,
  rising from 0 at the start point to 1 at the end point; 0 while not
  recording.

The points are milliseconds at the buffer's own sample rate and follow its
length, so they stay right after the buffer is resized or a file is read
into it. Samples are written as they arrive, not resampled. Every object
playing the buffer hears what was recorded from the next block, so a
recording can be played while it is being made:

.. code-block:: text

   [~adc]
    |
   [~record loop 1 0 1]   1 starts it; the buffer loop, over and over
    |
   [~snapshot 100]        where the recording is, 10 times a second

Editing the buffer from a ``~buffer`` message while ``~record`` writes is
safe; whatever it records while the change is being made is lost, and it
carries on in the changed buffer. With no buffer, or an empty one,
nothing is recorded and the sync signal is 0, but a started recording
waits and begins once the buffer has room.

``set <name>`` in the left inlet switches to another buffer, looked up in
the background and written from a later block on; a recording carries on
there from where it had got to. ``set`` alone stops writing. Messages are
not saved with the patch: a reloaded ``~record`` uses the buffer and the
settings of its arguments.

.. patcher-object:: ~play

Plays the buffer of its name. The arguments, all after the name optional,
are ``name channels loop loopinterp interptime``. ``channels`` (1 to 64)
sets how many signal outlets there are: the first plays buffer channel 1,
the second channel 2, and so on. Outlets the buffer has no channel for are
silent, and buffer channels past the last outlet are mixed in, channel
``n + channels`` into the outlet of channel ``n``. The rightmost outlet
bangs when playback reaches its end point.

``~play`` plays in one of two ways, decided by what is connected to its
left inlet.

- **With a signal connected**, the signal is the position to play, in
  milliseconds into the buffer: a rising signal plays forward, a falling
  one backward, a still one repeats one sample. Positions before the start
  or past the end of the buffer hold its first or last sample. A ``~line``
  ramping from one point to another over a time plays that part of the
  buffer at the speed the time gives.
- **With nothing connected**, ``~play`` plays on its own. A number other
  than 0 plays the whole buffer at normal speed, 0 stops.
  ``start <start> <end> <duration>`` plays from the start point to the
  end point, in milliseconds, over the duration; every number is optional.
  Without a duration it plays at normal speed, without an end point to the
  end of the buffer, and without numbers the whole buffer. An end point
  before the start point plays backward. ``stop`` stops, ``pause`` holds
  the position and ``resume`` goes on from it. Changes take effect at the
  next block, and of several sent before a block the last one counts.

When playback reaches the end point it stops and the right outlet bangs,
after the block in which it ended. With ``loop 1`` it carries on from the
start point instead, until it is stopped, and does not bang. With
``loopinterp 1`` as well, the last ``interptime`` milliseconds before each
jump back (50 by default, at most the loop's length) are crossfaded with
the sound leading up to the start point, so the loop does not click. A
loop at the very start of the buffer crossfades toward its first sample.
A ``stop`` is not an end and does not bang, and a position signal never
ends.

Samples are read between the frames with a 4-point interpolation. The
points are milliseconds at the buffer's own sample rate, and normal speed
follows both that rate and the engine's, so a buffer recorded at another
rate plays at its own pitch. Points past the buffer are held at its end
and follow it when it is resized or a file is read into it:

.. code-block:: text

   [start 0 1000 500(
    |
   [~play drums]          the first second, twice as fast
    |          \
   [~dac]      [.counter] how many times it finished

With no buffer, or an empty one, ``~play`` plays silence, but a started
playback waits and begins once the buffer has samples. ``set <name>`` in
the left inlet switches to another buffer, looked up in the background
and played from a later block on, from the position playback had reached;
``set`` alone plays silence. Messages are not saved with the patch: a
reloaded ``~play`` uses the buffer and the settings of its arguments, and
starts stopped.

.. patcher-object:: ~groove

Plays the buffer of its name at the speed of the signal in its left inlet:
the sampler voice. The arguments, all after the name optional, are
``name channels loop loopinterp interptime loopstart loopend``.
``channels`` (1 to 64) sets how many sample outlets there are, as for
``~play``: the first plays buffer channel 1, and so on, with missing
channels silent and extra ones mixed in. The rightmost outlet is the sync
signal.

- **Speed.** 1 plays at normal speed, 2 twice as fast and an octave up,
  0.5 at half speed, -1 backward. The speed can change at every sample, for
  vibrato or scratching. At 0 the position stands still and the outlets
  hold the sample there. With nothing connected the speed is 0.
- **Position.** A number in the left inlet jumps to that position, in
  milliseconds into the buffer, and plays from there. ``startloop`` jumps
  to the loop start and ``endloop`` to the loop end. ``stop`` silences
  ``~groove`` until the next number, ``startloop`` or ``endloop``. A new
  ``~groove`` plays from 0 as soon as its speed is not 0. Changes take
  effect at the next block, and of several sent before a block the last
  one counts.
- **Loop points.** The middle inlet sets the loop start and the right
  inlet the loop end, in milliseconds; an end of 0 is the end of the
  buffer, so the loop is the whole buffer until it is set.
  ``setloop <start> <end>``, ``loopstart <ms>`` and ``loopend <ms>`` set
  them too, and ``reset`` goes back to the whole buffer. A signal
  connected to one of those inlets sets its point once per block, from the
  block's first sample.
- **Looping.** With ``loop 0`` (the default) the loop points are played
  through, and playback stops when it runs off either end of the buffer.
  With ``loop 1``, playing forward past the loop end goes on from the loop
  start, and playing backward past the loop start goes on from the loop
  end; a position before the loop plays into it. With ``loop 2`` playback
  turns round at each loop point and swings back and forth between them.
- **Crossfade.** With ``loop 1`` and ``loopinterp 1``, the last
  ``interptime`` milliseconds before each jump (50 by default, at most the
  loop's length) are crossfaded with the sound on the far side of the point
  it jumps to, so the loop does not click.
- **Sync.** The right outlet ramps from 0 at the loop start to 1 at the
  loop end as playback goes through the loop, whichever way it goes, and
  is 0 outside the loop and while stopped: a phase to drive envelopes or
  other players in time with the loop.

.. code-block:: text

   [~sig 1]   [setloop 250 750(   [loop 1(
    |          |                  |
   [~groove drums]                half a second, round and round
    |          \
   [~dac]      [~snapshot]        where in the loop it is

Samples are read between the frames with a 4-point interpolation. Normal
speed follows both the buffer's sample rate and the engine's, so a buffer
recorded at another rate plays at its own pitch. Points past the buffer are
held at its end and follow it when it is resized or a file is read into it.

With no buffer, or an empty one, ``~groove`` plays silence and keeps its
position. ``set <name>`` in the left inlet switches to another buffer,
looked up in the background and played from a later block on, from the
position playback had reached; ``set`` alone plays silence. Messages are
not saved with the patch: a reloaded ``~groove`` uses the buffer and the
settings of its arguments.

.. patcher-object:: ~phasegroove

Plays the buffer of its name where a ramp in its left inlet says: 0 is the
loop start and 1 the loop end, so a ``~phasor`` plays the loop once per cycle
whatever its length. That locks a loop to a tempo, and a slice to a step. The
arguments, all after the name optional, are
``name channels loopinterp interptime loopstart loopend``. ``channels`` (1
to 64) sets how many sample outlets there are, as for ``~groove``: the first
plays buffer channel 1, and so on, with missing channels silent and extra
ones mixed in. The rightmost outlet is the sync signal. There is no ``~groove``
to connect: ``~phasegroove`` is the player.

- **Phase.** A ramp that rises plays forward, one that falls plays backward,
  and one that stands still holds the sample there; the ramp's speed is the
  loop's. A phase outside 0 to 1 wraps round the loop, so 1.25 reads where
  0.25 does and a ramp with an offset added plays the loop from further on. 1
  itself is the loop end, where a one-shot ramp comes to rest. With nothing
  connected the phase is the last number sent to the inlet, else 0.
- **Loop points.** The middle inlet sets the loop start and the right inlet
  the loop end, in milliseconds; an end of 0 is the end of the buffer, so the
  loop is the whole buffer until it is set. ``setloop <start> <end>``,
  ``loopstart <ms>`` and ``loopend <ms>`` set them too, and ``reset`` goes back
  to the whole buffer. A signal connected to one of those inlets sets its point
  once per block, from the block's first sample. A loop whose end is not after
  its start plays silence.
- **Crossfade.** With ``loopinterp 1``, the last ``interptime`` milliseconds
  before the ramp wraps (50 by default, at most the loop's length) are
  crossfaded with the sound on the far side of the point it wraps to, so the
  loop does not click. It follows the way the ramp is moving.
- **Sync.** The right outlet is the phase each sample was read at, kept in 0
  to 1: the ramp, wrapped.

.. code-block:: text

   [~phasor 2]   [setloop 250 750(
    |             |
   [~phasegroove drums]              half a second of it, twice a second
    |
   [~dac]

Samples are read between the frames with a 4-point interpolation. The ramp
sets the tempo, so the engine's sample rate plays no part; the loop points are
milliseconds of the buffer, held at its end and following it when it is resized
or a file is read into it.

With no buffer, or an empty one, ``~phasegroove`` plays silence.
``set <name>`` in the left inlet switches to another buffer, looked up in the
background and played from a later block on; ``set`` alone plays silence.
Messages and numbers are not saved with the patch: a reloaded ``~phasegroove``
uses the buffer and the settings of its arguments.

.. patcher-object:: ~grains

Plays the buffer of its name as a cloud of grains: short pieces of the sound that
overlap. So one moment of a recording can go on for ever, and the speed at which you
go through it no longer changes its pitch. The arguments are
``name position size density``.

- **Position.** A number from 0 (the start of the buffer) to 1 (its end) in the left
  inlet says where grains begin. ``speed <factor>`` lets the position move by itself
  from there: 1 is the normal speed, 0.1 ten times slower, -1 backward, and 0, the
  default, stands still. At an end of the buffer it goes on from the other end.
- **Pitch.** The middle inlet transposes in semitones.
- **Density.** The right inlet is the number of grains per second. 0 stops the cloud
  when its last grains are over.

A connected signal sets its inlet once per block, from the block's first sample. The
rest are messages to the left inlet:

- ``size <ms>``: the length of a grain, 5 to 1000.
- ``spray <ms>``: how far before or after the position a grain may begin.
- ``random_pitch <semitones>``: how far a grain may be off the pitch.
- ``reverse <share>``: the part of the grains that plays backward, 0 to 1.
- ``jitter <amount>``: how random the moments are at which grains start. The number of
  grains stays the same.
- ``window <shape>``: from almost square (0) to a bell (1).
- ``spread <amount>``: how far a grain may be to one side.
- ``clear``: drop all grains at once.
- ``set <name>``: play another buffer.

.. code-block:: text

   [~sig 0.35]   [speed 0.05, size 150, spray 30, spread 0.8(
    |             |
   [~grains voice 0.35 150 40]
    |          |
   [~dac]                         a voice that hardly moves

With ``jitter`` 1, the default, the cloud has the pitch of the recording. With 0 a cloud
that stands still repeats itself exactly, as many times per second as the density, so
at 50 or more that is the pitch you hear.

A new value is heard in the grains that start after it, so nothing clicks. The level
follows the overlap (size times density): a denser cloud is about as loud. At most 64
grains sound at once, and when they do a new one is left out. Grains far above their own
pitch, an octave or more, can sound harsh in a bright recording.

The first outlet plays channel 1 of the buffer and the second channel 2; a mono buffer
goes to both. With no buffer, or an empty one, ``~grains`` is silent and its position
waits. Only the arguments are saved with the patch.

.. patcher-object:: ~wave

Reads a region of the buffer of its name as one cycle of a waveform: a phase
from 0 to 1 in the left inlet scans the region from its start to its end. Fed
by a ``~phasor``, it repeats the region at the phasor's frequency, which makes
any sample a wavetable oscillator. A falling ramp plays the region backward.

.. code-block:: text

   [~phasor 110]
    |
   [~wave voice 200 210]   10 ms of the voice, 110 times a second

The arguments, all after the name optional, are
``name start end channels interp interp_bias interp_tension``.

- **Region.** ``start`` and ``end`` are milliseconds into the buffer; an end
  of 0 (the default) is the end of the buffer, so the region is the whole
  buffer until it is set. The middle inlet sets the start and the right inlet
  the end; a signal connected there sets its point once per block, from the
  block's first sample. A list of two numbers in the left inlet sets both,
  and a list of one sets the start. A region whose end is not after its start
  reads silence. Points past the buffer are held at its end and follow it when
  it is resized or a file is read into it.
- **Phase.** The region is a cycle, so the phase wraps: 1 reads where 0
  does, 1.25 where 0.25 does, -0.25 where 0.75 does. With nothing connected
  the phase is the last number sent to the left inlet, else 0.
- **Channels.** ``channels`` (1 to 64, default 1) sets how many outlets
  there are: the first reads buffer channel 1, and so on. Outlets the buffer
  has no channel for are silent, and buffer channels past the last outlet are
  not read.
- **Interpolation.** ``interp`` sets how a position between two samples is
  read: 0 the sample before it, 1 (the default) and 2 a straight line, 3 a
  half cosine, 4 a cubic curve through four samples, 5 a Catmull-Rom spline,
  6 a Hermite curve. ``interp_tension`` (0 normal, 1 straight, -1 rounder) and
  ``interp_bias`` (0 even, above 0 leaning to the sample before, below 0 to
  the sample after) shape the Hermite curve; at 0 and 0 it is the spline. The
  samples next to the region's ends wrap round it, so the last sample leads
  back into the first and the cycle loops without a seam. ``interp <n>``,
  ``interp_tension <n>`` and ``interp_bias <n>`` in the left inlet change
  them while the patch runs.

The region is milliseconds of the buffer at the buffer's own sample rate; the
engine's rate plays no part. ``set <name> [start] [end]`` in the left inlet
switches to another buffer, looked up in the background and read from a later
block on, with the region after the name, or the whole buffer without one;
``set`` alone reads silence, as does an empty buffer. Changes to the buffer,
from a ``~buffer`` message, a ``~poke`` or the host, are heard from the next
block. Messages, lists and numbers are not saved with the patch: a reloaded
``~wave`` uses its arguments.

.. patcher-object:: ~2d.wave

A two-dimensional wavetable. Like ``~wave``, it reads a region of the buffer
of its name at a phase from 0 to 1, but the region is cut into ``rows`` rows
of equal length, each one cycle. The left inlet's phase scans a row, and the
second inlet's row phase picks the row: 0 the first, 1 the last. Between two
rows their outputs are crossfaded, so a slow ramp in the second inlet morphs
the sound from the first cycle to the last while a fast one in the first sets
the pitch.

.. code-block:: text

   [~phasor 220]  [~phasor 0.25]
    |              |
   [~2d.wave cycles 0 0 1 16]   16 single cycles, morphed once every 4 s

The arguments, all after the name optional, are
``name start end channels rows``. ``start``, ``end`` and ``channels`` work as
on ``~wave``, through the third and fourth inlets and a list in the left
inlet. ``rows`` is the number of rows, 1 by default; 0 and 1 are one row, and
``rows <n>`` in the left inlet changes it. The frames left over when the
region does not divide evenly are at its end and are not read, and more rows
than the region has frames reads silence.

- **Phase.** Wraps as on ``~wave``, round each row: a row's last sample leads
  back into its first. Between two samples it reads a straight line.
- **Row phase.** A signal, sample by sample, or the last number sent to the
  second inlet while nothing is connected, else 0. Below 0 reads the first
  row and above 1 the last.

``set <name> [start] [end]``, an empty buffer and saving work as on ``~wave``:
messages, lists and numbers are not saved, and a reloaded ``~2d.wave`` uses
its arguments.

.. patcher-object:: ~buffir

A FIR filter whose coefficients, its taps, are samples of the buffer of its
name: every output sample is the last few input samples, each multiplied by
one tap and added up. Put an impulse response or a filter kernel into the
buffer, and a signal through ``~buffir`` is filtered by it: a custom low or
high pass, an equaliser curve, the short response of a speaker cabinet or an
instrument body. A single click through it plays the taps back in order.

.. code-block:: text

   [~adc 1]
    |
   [~buffir cab 0 512]   the input through 512 taps of cab

The arguments are ``name [offset] [size] [chan]``. The taps start at frame
``offset`` (default 0) and there are ``size`` of them, at most 4096. The
default size is 0, which is silence, so give a size as an argument, a number
or a message. Taps past the end of the buffer are left out. ``chan`` is the
buffer channel, from 1.

- Left inlet: the signal filtered, or a number used while no signal is
  connected.
- Middle inlet: the offset. Right inlet: the size. Both take a number, or a
  signal read at the first sample of each block.

The filter remembers the last 4096 input samples, so a longer kernel takes
in the past at once. ``clear`` forgets them, from the next block on: a sound
that stops then stops at once instead of ringing through the taps.
``chan <n>``, ``offset <n>`` and ``size <n>`` in the left inlet change the
channel and the taps while the patch runs. ``set <name> [offset] [size]``
switches to another buffer, looked up in the background and read from a
later block on; the numbers after the name set the offset and the size, and
one left out keeps its value. ``set`` alone reads silence. The taps are read
again at every block, so changes to the buffer, from a ``~buffer`` message, a
``~poke`` or the host, are heard from the next block. Each output sample
takes one multiplication per tap: keep long kernels for the places that need
them. Messages and numbers are not saved with the patch: a reloaded
``~buffir`` uses its arguments.

.. patcher-object:: ~stutter

Records its input all the time and, on a trigger, copies the most recent
samples into a fragment that plays on until the next trigger: the stuck,
repeating sound of a skipping record, a buffer glitch or a beat repeat.
Each output reads the fragment at its own phase, 0 to 1 across it, so a
``~phasor`` in the phase inlet loops it, at its own pitch when the
``~phasor`` runs once per fragment, and higher or lower when it runs faster
or slower.

.. code-block:: text

   [~adc 1]   [~click]   [~phasor 20]
    |          |          |
   [~stutter 88200 2205]               the last 2205 samples, looped 20 times a second

The arguments are ``[record] [size] [polarity] [rate] [outputs]``, all in
samples but the last two. ``record`` (default 88200) is how much input is
kept, and the most ``size`` can be. ``size`` (default 4410) is how many of
the most recent samples a trigger copies. ``polarity`` (default 1) picks
the triggers: above 0, the trigger signal going from 0 or below to above 0;
0 or below, the signal going from 0 or above to below 0. ``rate`` (default
0) spreads a long copy over blocks, that many samples per block, to even
out the processing load; 0 copies at once. ``outputs`` (1 to 30, default 1)
gives that many phase inlets and outlets.

- Left inlet: the signal recorded. A bang copies at the next block; a number
  sets the size for the next copy.
- Second inlet: the trigger signal, or a number used while no signal is
  connected (going from 0 to 1 is a trigger).
- The inlets after it: one phase per output, a signal or a number.

A trigger copies the samples that end with the one it arrives at, and the
outputs read the new fragment from that sample on. Before the first trigger
the outputs are silent.

**Messages**

- ``clear``: forget the recording and the fragment.
- ``maxsize <n>``: hold the size to ``n``, within the record length.
- ``polarity <0|1>``: negative or positive triggers.
- ``ampvar <0-1>``: draw each trigger's gain at random, as low as one minus
  this.
- ``dropout <percent>``: the chance that a trigger silences the outputs
  until the next one.
- ``repeat <percent>``: the chance that a trigger keeps the fragment it has.
- ``setbuf <name> [offset] [chan]``: write the fragment into the buffer of
  that name, from frame ``offset`` (default 0) of channel ``chan`` (from 1),
  so another object can use it. The buffer is looked up in the background
  and written at a later block.

With a ``rate``, keep ``record`` larger than ``size`` by the samples that
come in while the copy runs, or the copy reads input recorded after the
trigger. Messages and numbers are not saved with the patch: a reloaded
``~stutter`` uses its arguments.

.. patcher-object:: ~sfinfo

Reports what a sound file holds, without loading it: only the file's header is
read. ``open <file>`` names a file and reports on it; a bang reports on the
last file named, by ``open`` or by the argument. The file is read again at
every bang, so a file that has changed on disk is reported as it is now. The
report goes out from the right outlet to the left, so the channel count
arrives last:

- outlet 5: the file's name, without its folders;
- outlet 4: the sample type: ``int8``, ``uint8``, ``int16``, ``int24``,
  ``int32``, ``float32``, ``float64``, ``mulaw`` or ``alaw``. A compressed
  encoding without a fixed sample format, such as Ogg Vorbis or ADPCM, is
  ``other``;
- outlet 3: the length in milliseconds;
- outlet 2: the sample rate in Hz;
- outlet 1: the size of one sample in bits, 0 for ``other``;
- outlet 0: the number of channels.

The file is opened in the background and the report arrives at the start of a
later audio block. A file that does not exist, or is not a sound file the
engine can read, sends nothing. Names are found the way the other file objects
find them (see :doc:`/patcher/files`), the host's path resolver included. The
argument is not read when the patch loads: nothing is reported until the first
bang.

.. code-block:: text

   [open drums/kick.wav(
    |
   [~sfinfo]          channels, sample size, rate, length, type and name

.. patcher-object:: ~sfplay

Plays sound files from disk without loading them into memory, so a file of
any length plays as soon as its first second is read. The file is read in
the background, a second at a time, the way the engine streams a long sound.

The arguments are ``list channels buffersize position``:

- ``list``: the ``~sflist`` whose cues the numbers 2 and up play. Leave it out
  for cues of the object's own. A first argument that is a number is the
  channel count, so ``~sfplay 2`` plays stereo.
- ``channels``: the number of signal outlets, 1 to 64. Outlet ``k`` plays
  channel ``k`` of the file. Channels the file has past the last outlet are
  not played.
- ``buffersize``: accepted and ignored. The streaming buffers have a fixed
  size.
- ``position``: 1 adds a signal outlet, after the channels, with where the
  cue that plays is, in milliseconds into its file.

The rightmost outlet bangs after the block in which playback stopped: the cue
reached its end, the last cue of a list did, or ``0`` stopped it. Not when
another cue takes over, and not on ``pause``.

**Cues**

``open <file>`` opens a file and makes it cue 1, played whole. ``preload``
defines more cues, each a span of a file:

- ``preload <cue> [file] [start] [end] [direction] [speed]``: cue 2 or higher
  plays the file (the open one when it is left out) from ``start`` to ``end``
  milliseconds (0 or none: the end of the file), at ``speed`` times the
  object's speed. ``direction`` 1 reads the cue's end first, ready for
  playing backward (see ``speed``); 0 or none reads its start.
- ``preloadn``: the same, with ``start`` and ``end`` as fractions of the file
  from 0 to 1.

Each cue has a stream of its own whose first second is read when the cue is
defined, so a cue starts in the block after its number arrives. A number
plays: ``0`` stops, ``1`` plays the open file, ``2`` and up play that cue. A
cue that is not defined is ignored. A list of numbers plays its cues one
after the other, skipping the ones not defined. Switching to another cue
fades the old one out over 200 samples while the new one fades in; every
start and stop fades the same way, so nothing clicks. Sending the number of
the cue that plays starts it again once its start has been read back, a block
or two later.

**Messages**

- ``seek <start> [end]``: play the open file from ``start`` to ``end``
  milliseconds. It is silent until that part has been read, a block or two.
- ``pause`` and ``resume``: hold where playback is, and go on from there.
- ``loop 0/1``: every cue starts again from its start when it reaches its
  end, without a gap. ``loopone <cue>``: only that cue loops (0: none).
- ``speed <x>``, or a number in the right inlet: the playback speed, 1
  normal. Below 0 plays backward: a cue starts from its end, ends at its
  start, and loops from its end again. A cue that plays turns around where
  it is when the sign changes. A cue started backward that was not
  preloaded with ``direction`` 1 (the open file, too) is silent until its
  end has been read, a block or two; a ``direction`` 1 cue played forward
  waits for its start the same way. 0 holds the sample it is on.
- ``modout 0/1``: outlets past the file's channels repeat them (a mono file
  plays out of every outlet) instead of staying silent.
- ``pitchshift <ratio>`` and ``pitchshiftcent <cents>``: shift the pitch,
  keeping the duration, through the shifter ``~pitchshift`` uses.
  ``timestretch 1`` keeps the pitch when the speed changes, so the speed only
  changes the tempo, up to two octaves either way. ``quality basic|good|
  better|best`` chooses how (see ``~pitchshift``). While none of these is set
  nothing is shifted; turning one on starts the shifter, silent for its
  latency.
- ``clear [cues]``: forget those cues, or every cue. The open file stays.
- ``fclose [file]``: close that file (the open one when it is left out) and
  forget its cues.
- ``set [list]``: play the cues of another ``~sflist``, or of the object's
  own again.
- ``audiofile <file>``: the same as ``open``.
- ``embed 0/1``: with 1 the patch saves the open file and the object's own
  cues, and opens them again when it loads. The cues of an ``~sflist`` are
  saved by the ``~sflist``.

Files are opened in the background; names are found the way the other file
objects find them (see :doc:`/patcher/files`), the host's path resolver
included. A number, a list, ``seek``, ``pause`` or ``resume`` waits until the
files sent before it are open, so ``[open song.wav, 1(`` plays the song. A file
that cannot be opened changes nothing. A message box of more ``preload``
lines than the patch's four places for background work holds loses none: the
rest wait in the ``~sfplay``, up to 64, and move on at later blocks in
order. A message sent while 64 are waiting is dropped, with a line in the
log. To correct its pitch, send it into
``~retune``.

.. code-block:: text

   [open speech.wav, preload 2 1500 3000(
   |
   [2(    [0(
   |      |
   [~sfplay 2]
   |     |    \
   [~dac 1 2]  [done(

.. patcher-object:: ~sflist

Keeps cues of sound files under a name. Every ``~sfplay`` created with that
name, or sent ``set <name>``, plays them, each through streams of its own, and
opens them again when they change. The arguments are ``name buffersize``;
``buffersize`` is accepted and ignored.

- ``open <file>``: the file a ``preload`` without one uses.
- ``preload <cue> [file] [start] [end] [direction] [speed]`` and ``preloadn``:
  define a cue, as on ``~sfplay``.
- ``clear [cues]``: forget those cues, or every cue.
- ``fclose [file]``: forget the cues of that file (the open one when it is
  left out).
- ``embed 0/1``: with 1 the patch saves the cues and opens them again when it
  loads, unless the name already has cues by then.

A file is checked in the background before its cue is defined; one that
cannot be opened defines nothing. Without a name there is nothing for an
``~sfplay`` to find. Messages past the patch's four places for background
work wait in the ``~sflist``, up to 64, and move on at later blocks in
order; one sent while 64 are waiting is dropped, with a line in the log.

.. code-block:: text

   [preload 2 drums.wav 0 500, preload 3 drums.wav 500 1000(
   |
   [~sflist beats]

   [2 3 2(
   |
   [~sfplay beats]

.. patcher-object:: ~playlist

A list of sound files, each a clip that plays a selection of its file, played
from disk one clip at a time. The object keeps the list and the playback; the
editor draws the clips, their selections and the playhead from them, and
turns clicks and drags into the messages below.

The argument is ``channelcount``, the number of signal outlets (1 to 64,
default 2): outlet ``k`` plays channel ``k`` of the clip's file, and a file
with fewer channels leaves the rest silent. The arguments after it set
``loop``, ``speed``, ``timestretch``, ``pitchshift``, ``pitchshiftcent``,
``quality``, ``loopreport`` and ``reportprogress``, in that order; a message
of the same name changes one while the patch runs.

After the channels come three outlets:

- the playhead, a signal: the number of the clip that plays plus how far
  into its file it is, so 2.5 is halfway through clip 2's file. 0 while
  nothing plays.
- notifications: ``start <clip> <name>`` when a clip starts, ``done <clip>
  <name>`` when it reaches the end of its selection or ``0`` stops it (not
  when another clip takes over, not on ``pause``), ``loopnotify <clip>
  <name>`` each time it loops (with ``loopreport 1``) and ``progress <clip>
  <fraction>``, how far through its selection, every 50 ms of play (with
  ``reportprogress 1``). The name is the last part of the file's name.
- the answer to ``getcontent``: ``clips <count>``, then for each clip ``clip
  <number> <name> <file> <length> <start> <end>`` (milliseconds) followed by
  the settings it has of its own, as name and value pairs.

**Clips**

- ``append <file> [place]``: add a clip, at the end or at ``place`` (from
  1), the clips from there on moving up one.
- ``remove <clip>``, ``clear``: take one clip, or all, out.
- ``move <clip> <place>``: put a clip at another place. An editor sends it
  when a clip is dragged.
- ``selection <clip> <start> <end>``: the part of the file the clip plays,
  as fractions from 0 to 1; an end of 0 is the end of the file. Without a
  clip number every clip gets it; a clip number alone clears that clip's
  selection, so it plays its whole file again.
- ``selectionms``: the same in milliseconds.
- ``setclip <clip> <attribute> [value]``: give one clip a ``loop``,
  ``speed``, ``pitchshift``, ``pitchshiftcent``, ``timestretch`` or
  ``quality`` of its own, used for that clip instead of the object's.
  Without a value the clip follows the object's again.

Files are opened in the background; names are found the way the other file
objects find them (see :doc:`/patcher/files`), the host's path resolver
included. A file that cannot be opened adds nothing. A clip number,
``next``, ``pause``, ``resume`` or ``getcontent`` waits until the files sent
before it are open, so ``[append song.wav, 1(`` plays the song. Messages past
the patch's four places for background work wait in the ``~playlist``, up to
64, and move on at later blocks in order; one sent while 64 are waiting is
dropped, with a line in the log.

**Playing**

- A number plays that clip from the start of its selection; ``0`` stops.
- ``next``: play the clip after the one that plays or played last, or the
  first after the last.
- ``pause`` and ``resume``: hold where playback is, and go on from there.
- ``loop 0/1``: clips start again from the start of their selection when
  they reach its end, without a gap.
- ``speed <x>``: 1 normal, 2 twice as fast, below 0 backward.
- ``pitchshift <ratio>``, ``pitchshiftcent <cents>``, ``timestretch 0/1``
  and ``quality basic|good|better|best``: shift the pitch, or keep it when
  the speed changes, as on ``~sfplay``.

A clip plays to the end of its selection and stops; it does not go on to the
next clip by itself. Connect the notifications through a ``.route done`` to a
``[next(`` to play the list through. Starting, stopping, pausing and switching
clips fade over 200 samples, so nothing clicks. The list may change while a
clip plays: a clip that is moved plays on under its new number, the clip that
plays stops at once when it is removed, and plays again from the new start
when its selection changes.

The patch saves the clips with their files, selections and settings, and
opens them again when it loads.

.. code-block:: text

   [append intro.wav, append theme.wav(
   |
   |  [1(  [next(  [0(
   |  |    |       |
   [~playlist 2       ]
   |     |
   [~dac 1 2]

.. patcher-object:: ~sfizz

Plays a sampled instrument described by an SFZ file: the regions it lists
choose a sample by key and velocity, and play it pitched to the key, looped,
in round robin or at random (``lorand`` / ``hirand``), with crossfades, choke
groups and an amplitude envelope, as the file says. Many notes sound at once,
out of a left and a right outlet. A stereo sample plays its left channel out of
the left one and its right channel out of the right one, a mono sample plays out
of both; the ``pan`` of a region is the balance between them.

Regions with ``trigger=release`` play when the note is released, or when the
sustain pedal comes up if it held the note; ``trigger=release_key`` regions
play when the key goes up, whatever the pedal does. ``rt_decay`` makes them
softer the longer the note lasted. Such a note keeps its voice until the
release sample has ended. ``trigger=first`` regions play only when no other note
is held, ``trigger=legato`` regions only when one is, by its key or by the
sustain pedal.

Key switches (``sw_last``, ``sw_default``, ``sw_down``, ``sw_up``,
``sw_previous``) choose between articulations: play the switch key like any
other key, and the notes after it use its regions. Notes that already sound do
not change. The choice belongs to this object, and another ``read`` starts
again from the file's default.

Controllers move, choose and start regions as the file says: crossfades between
dynamics (``xfin_loccN``), levels, pan and tuning (``volume_onccN``,
``amplitude_onccN``, ``pan_onccN``, ``tune_onccN``), regions for the next notes
(``loccN``) and sounds such as pedal noise (``on_loccN``). Send them with
``midievent 176 <controller> <value>``. They start at the file's ``set_ccN``
values. A pedal noise takes a voice of its own until its sample has ended.

A region can have a filter (``cutoff``, ``resonance`` and ``fil_type``: low, high
or band pass or band reject, one or two poles) that follows the key, the
velocity and controllers (``fil_keytrack``, ``fil_veltrack``, ``cutoff_onccN``).
Envelopes move its cutoff and the pitch (``fileg_*``, ``pitcheg_*``), and LFOs
the level, the cutoff and the pitch (``amplfo_*``, ``fillfo_*``,
``pitchlfo_*``), with a depth and a speed that controllers can move
(``pitchlfo_depthccN``, ``pitchlfo_freqccN``). ``ampeg_vel2attack`` and its family let the velocity change the
amplitude envelope.

The arguments are ``filename voices volume base ref mid``, all optional. A
first argument that is a number is the voice count, so ``[~sfizz 16]`` has
no file yet.

**Playing**

- An int in the left inlet plays that key (0-127) at the velocity the right
  inlet holds. A velocity of 0 releases the key, so a ``.makenote`` or a
  ``.stripnote`` pair drives it directly. The velocity starts at 0: send one
  before the first key. A float is truncated.
- A list ``key velocity`` does both at once.
- ``midievent <status> <data1> [data2]`` takes a raw MIDI message, on any
  channel: note on and off, the controllers and the pitch wheel. Controller 64
  is the sustain pedal, 120 all sound off, 121 reset (the pedal up, the pitch
  wheel centred, the controllers at their start values) and 123 all notes off.
  The wheel bends two semitones either way, unless the file sets ``bend_up`` and
  ``bend_down``. A note's
  velocity written with a decimal point is 0 to 1 instead of 0 to 127.
- ``voices <n>`` sets how many notes sound at once (1 to 1024, default 64).
  A note past them takes over the oldest released note, or else the oldest.
- ``volume <dB>``: the output volume, 0 by default, -70 near silence. It
  moves smoothly to a new value.

**Files**

- ``read <file.sfz>`` loads an instrument, ``readagain`` loads the last one
  again (after the file was edited, say). The samples are loaded into memory
  in the background; keys sent after a ``read`` wait for it, so ``[read
  piano.sfz, 60(`` plays the piano. Notes sounding from the old instrument
  stop when the new one is ready. A file that cannot be read keeps the
  instrument that plays.
- Sample names in the file are relative to the file. The .sfz file itself is
  found the way the other file objects find files (see
  :doc:`/patcher/files`), the host's path resolver included.

**Tuning**

- ``base <Hz>`` and ``ref <key>``: key ``ref`` (69) sounds at ``base`` Hz
  (440); the rest of the keyboard follows.
- ``scale <count> <pitch> ...``: a scale in Scala's form, its degrees above
  key ``mid``. A pitch with a decimal point is in cents (``386.3``), one
  without is a ratio (``5/4``, ``2``). The last pitch is the period, usually
  ``1200.`` or ``2/1``, after which the scale repeats. ``scale`` alone goes
  back to equal temperament.
- ``scalename <file.scl>``: the same, read from a Scala file.
- ``mid <key>``: the key the scale starts on (60).

The key still chooses the regions; the tuning only changes the pitch they
play at.

The patch saves the arguments, and the file a ``read`` loaded in place of
the argument's.

.. code-block:: text

   [read piano.sfz(   [.makenote 100 500]
   |                  |          |
   [~sfizz                       ]
   |       |
   [~dac 1 2]

.. patcher-object:: ~sfrecord

Records signals to a sound file on disk as they play, for as long as you
like. The samples are handed to the background, which writes them to the
file, so recording never holds up the sound.

The arguments are ``channels buffersize beginramp endramp bitdepth dither
quantization nchans sortloop``:

- ``channels``: the number of signal inlets, 1 to 64, each recorded into the
  file channel of its number. An inlet with nothing connected records
  silence.
- ``buffersize``: how many samples per channel can wait for the disk before
  any are lost. 0 is 65536, and less than 4096 is 4096.
- ``beginramp`` and ``endramp``: fades in milliseconds at the start and the
  end of each recording. A stop with an end fade records on while it fades.
- ``bitdepth``: 8, 16 (the default), 24 or 32-bit integer samples.
- ``dither``: 0 none, 1 triangular dither, 2 triangular dither with noise
  shaping, added before integer samples are rounded.
- ``quantization``: 0 rounds integer samples to the nearest step, 1 rounds
  them down.
- ``nchans``: the channels of the file; 0 for one per inlet. Inlets past them
  are not recorded, and channels past the inlets are silent.
- ``sortloop``: 1 puts a ``loop`` recording in order when it stops.

The left outlet is a signal of how long the recording has run, in
milliseconds, held at its length after it stops. The right outlet sends the
number of samples per channel the recording lost because the disk fell
behind, each time it changes; enlarge ``buffersize`` when it is not 0.

**Recording**

``open <file>`` makes the file, replacing one of that name. Its type comes
from the extension: ``.wav``, ``.flac``, ``.ogg``, ``.au``, ``.caf``,
``.w64``, ``.raw``, and AIFF for anything else. A type word before or after
the name (``aiff``, ``wave``, ``flac``, ``ogg``, ``au``, ``caf``, ``w64``,
``raw``) chooses it instead. A number other than 0 starts recording into the
open file; ``0`` or ``stop`` stops and closes it, so recording again takes
another ``open``.

- ``record <ms>``: record for that long, then stop.
- ``loop <ms>``: record until stopped, keeping only the last ``ms``. The file
  is that long and is written over in a circle; with ``sortloop`` 1 it starts
  with the oldest sample. Not for FLAC or OGG, which cannot be written over.
- ``start [file] [channels]``: open the file, with that many channels, and
  start recording into it.
- ``samptype <type> [swap]``: the samples of the next file: ``int8``,
  ``int16``, ``int24``, ``int32``, ``float32``, ``float64``, ``mulaw`` or
  ``alaw``. ``swap`` 1 swaps the byte order of a raw file. FLAC takes 8, 16
  or 24 bits and uses 24 for another type; OGG has its own.
- ``bitdepth <bits>`` (or ``format``), ``beginramp``, ``endramp``,
  ``dither``, ``quantization``, ``nchans`` and ``sortloop`` set what their
  arguments set.

The file is made in the background, its name found the way the other file
objects find theirs (see :doc:`/patcher/files`), the host's path resolver
included. A start waits until the files opened before it are made, so
``[open take.wav, 1(`` records into take.wav. The file takes the engine's
sample rate. A file that cannot be made, in a folder that does not exist
for instance, leaves nothing to record into.

.. code-block:: text

   [open take.wav, 1(   [0(
   |                    |
   [~sfrecord 2         ]
   |                    \
   [time]               [dropped]

.. patcher-object:: ~stretch

Changes the length and the pitch of what the buffer of its name holds, each
on its own: a loop made twice as long at the same pitch, a phrase moved up a
fifth at the same length, or both at once. The result replaces the buffer's
contents, so every object playing the buffer plays the result.

.. code-block:: text

   [bang(
    |
   [~stretch loop stretch 2]       twice as long, same pitch
    |              \
   [1(              [.f]           progress, 0 to 1
    |
   [~play loop]

The argument is the buffer's name, then any of the attributes below with
their values. A bang (or ``apply``) starts the work. It runs in the
background, so the audio goes on while it runs; a long buffer can take a
while. While it runs, the right outlet sends how far it has got, from 0 to
1, and the buffer still holds its old samples. When the result is in the
buffer, the right outlet sends 1 and the left outlet bangs. Players switch
from the old samples to the new ones at the start of a block.

**Messages**

- ``bang``, ``apply``: process the buffer with the current settings.
- ``cancel``: stop the work that is running, and any that is waiting. The
  buffer is left as it was and nothing bangs. Bangs after a ``cancel`` run.
- ``set <name>``: work on another buffer from the next bang on; ``set``
  alone names none.

**Attributes** (messages, and words in the argument)

- ``stretch <factor>``: the new length, as a factor of the old: 2 doubles
  it, 0.5 halves it (1/16 to 16, default 1).
- ``pitchshift <factor>``: the new pitch, as a factor: 2 is an octave up,
  0.5 an octave down (1/4 to 4, default 1). ``pitchshiftcent <cents>`` sets
  the same in cents (100 a semitone; -1200 an octave down). The last one
  sent counts.
- ``quality basic|good|better|best`` (or 0 to 3, default ``better``):
  higher qualities separate close notes better and take longer.
- ``mode <name>`` (or 0 to 7) suits the processing to the material:
  ``basic`` (the default, for anything), ``monophonic`` (one voice or
  instrument), ``rhythmic`` (drums: hits stay sharp and keep their place in
  the rhythm), ``general`` (mixed material, hits kept), ``polyphonic``
  (piano, guitar: chords kept clear, hits kept), ``pads`` (sustained
  sounds), ``extremestretch`` (stretches far beyond 2, as an effect) and
  ``efficient`` (the least work).
- ``readagain <0|1>`` (default 1): with 1, every bang processes the buffer
  as the first bang found it, so trying another ``stretch`` does not stretch
  the stretched result. When the buffer changes in between (a new file is
  read into it, it is filled), the next bang starts from the new contents.
  With 0, every bang processes what the buffer holds, so the changes add up.
- ``pitchcorrection <0|1>`` (default 0): pull the result onto the nearest
  semitone, as ``~retune`` does: for a single voice or instrument.
  ``basictuning <Hz>`` is the A the semitones are tuned to (400 to 500,
  default 440). ``slurtime <ms>`` (default 0) is how long the correction
  takes to reach full strength: with 0 it acts at once; a longer time sounds
  more natural, keeps more of a vibrato and lets the start of a note glide
  onto the semitone, but follows a change of note more slowly. After
  ``slurtime`` milliseconds about two thirds of the correction is made, after
  three times that nearly all of it.
- ``followglobaltempo <0|1>`` (default 0), ``transport <clock>``,
  ``originaltempo <bpm>`` (default 120), ``originallength <beats>``: with
  ``followglobaltempo 1``, the length follows the tempo of the clock named
  by ``transport`` when the bang runs: a loop recorded at the original tempo
  is made to fit the clock's. ``originallength`` gives the loop's length in
  beats instead (a number, a note value such as ``1n``, or ``1920 ticks``),
  and the original tempo is worked out from the buffer's length. Of the two,
  the last one sent counts. Without a clock of that name, ``stretch`` is
  used.
- ``dictionary <name>``: follow the markers in the dictionary ``<name>``
  (a ``.dict`` in the same patcher) instead of one ``stretch``, from the
  next bang on; ``dictionary`` alone goes back to ``stretch``. See
  *Markers* below.
- ``progress_enable <0|1>`` (default 1): with 0, the right outlet sends
  nothing.

**Markers**

A dictionary of markers warps the buffer instead of stretching it evenly:
each marker puts a moment of the buffer on a moment of the result, and the
audio between two markers is stretched evenly to fit between them. That is
how a loose take is pulled onto a grid, or a phrase lined up with a beat.

.. code-block:: text

   [.dict warp]                    marker01::sourcetime 500
                                   marker01::desttime 1000
                                   marker02::sourcetime 1500
                                   marker02::desttime 2000
                                   marker02::pitchshiftcent -100

   [~stretch loop dictionary warp]

Here the first half second is made a second long, so what was at 500 ms is
heard at 1000 ms; the next second keeps its length, and from 2000 ms on the
result is a semitone lower. Each key at the top of the dictionary is one
marker (its name is only a name; the markers are taken in the order of
their source times). A marker holds:

- a source time: ``sourcetime`` in milliseconds or ``sourcetimesample`` in
  samples; ``end`` means the buffer's end;
- a destination time: ``desttime`` in milliseconds or ``desttimesample``
  in samples; ``*<factor>`` means that many times the source time
  (``*2``: twice as far in);
- optionally ``pitchshift <factor>`` or ``pitchshiftcent <cents>``: the
  pitch from this marker to the next. Before the first marker, and for a
  marker without one, the ``pitchshift`` attribute counts.

Times are counted at the buffer's own sample rate. The result starts where
the buffer starts; after the last marker, the rest of the buffer is
stretched by ``stretch``, so a last marker on ``end`` sets the whole length.
Between two markers the stretch must stay within 1/16 to 16. Hits are kept
sharp within each stretch between markers in the modes that keep them.

The dictionary is read when the work starts, in the background, so it can
be edited while the buffer plays. A dictionary that cannot be used leaves
the buffer as it was, nothing bangs, and one error is logged naming the
marker and what is wrong with it: no dictionary of that name, no markers,
a key that is not a marker's, a marker without a source or a destination
time or with two, a value that is not a number, markers whose destination
times do not rise with their source times, or a stretch out of range.
``sourcetimebbu`` and ``desttimebbu`` (bars, beats and units) are refused
the same way: a clock in YSE has a tempo but no meter to count bars by.

``formant`` and ``formantcorrection`` are accepted and do nothing: the pitch
is shifted with the formants, so a voice moved up sounds smaller. Messages
are not saved with the patch: a reloaded ``~stretch`` uses its argument.

The work goes through the patch's four places for background work, shared
with the buffer objects' loading and editing, and a place stays taken until
the next audio block has collected its result. A bang sent while all four are
taken is dropped, and a line in the log says so. A ``~stretch`` deleted while
working stops.

.. patcher-object:: ~waveform

The state of a waveform display of the buffer of its name: the part shown,
the selection, and what the mouse does. The host draws the display; the
object keeps the numbers, sends them on, and edits the buffer. Every time is
in milliseconds at the buffer's own sample rate, and everything happens as
the message arrives, with the audio stopped too.

- The first four inlets set the display start, the display length (0 or
  less shows the whole buffer, and follows it when it changes), the
  selection start and the selection end. A bang to one of them sends its
  value out of the outlet below it.
- The fifth inlet takes a list ``start length selection-start
  selection-end``, as the right outlet of another ``~waveform`` sends it, and
  sets all four.
- Whenever one of the four changes, the right outlet sends them as one list.
  Wire it into another ``~waveform``'s fifth inlet to show the same part of
  a buffer in both. Two views wired to each other both ways settle rather
  than send back and forth.

.. rubric:: The mouse

The host turns mouse actions into messages: ``mouse <x> <y> <state>``, with
``x`` from 0 (left edge) to 1 (right edge), ``y`` from -1 (bottom) to 1
(top), and ``state`` 1 when the button goes down, 2 while it moves, 0 when
it comes up. ``drag <x> <y>`` is the same as state 2. Every mouse message
sends ``x``, the amplitude under the mouse and the state out of the fifth
outlet. What else it does depends on ``mode`` (``setmode`` as a number):

- ``select`` (1, the default): the selection runs from where the button
  went down to the mouse.
- ``loop`` (2): the selection edge nearer the click follows the mouse.
- ``move`` (3): dragging sideways scrolls, dragging up zooms in around the
  click (by 2 for every half of the display's height), dragging down zooms
  out; ``zoom_orientation 1`` swaps up and down. The display outlets send
  the new start and length.
- ``draw`` (4): the amplitude under the mouse is written into the buffer,
  with a straight line from the last position, so a fast stroke leaves no
  gaps. Every object playing the buffer hears it at once. It cannot be
  undone.
- ``none`` (0): nothing but the mouse outlet.

The amplitude at ``y`` is ``(y - voffset) / vzoom``: ``voffset`` moves the
zero line, ``vzoom`` magnifies. ``clipdraw 1`` keeps drawn values within
what the display shows.

``mouseoutput`` (``outmode`` as a number) says when a gesture sends the
selection: ``none`` (0), ``down`` (1), ``up`` (2), ``downup`` (3) or
``continuous`` (4, the default). ``quiet 1`` sends only the mouse while the
button is held, and the rest when it comes up. ``undo`` swaps the selection
with the one before the last change, so a second ``undo`` returns.

.. rubric:: Snapping, grid and units

``snap`` sets what a selection snaps to: ``none``, ``grid``, ``tick`` (the
grid divided by ``ticks``) or ``zero`` (the nearest zero crossing of the
channel). ``snapto`` takes 0 (none), 1 (grid) or 2 (zero). The grid starts at
``offset`` ms, and its step ``grid`` is counted in ``unit``: ``ms``,
``samples``, ``phase`` (a fraction of the buffer's length) or ``bpm``, where
the step is one bar of ``beats`` beats at the tempo ``bpm <tempo>
[beats]`` sets. ``setbpm`` makes the selection one bar: it sets the tempo,
starts the bars on the selection, switches the unit to ``bpm``, and sends
``bpm <tempo> <beats>`` out of the right outlet.

``line <position>`` places a play-position line, counted in the line's own
unit (``line ms``, ``line samples``, ``line phase`` or ``line bpm``, where
the position is in beats from ``offset``); a negative position hides it.

.. rubric:: The buffer

``name <buffer> [channel]`` or ``set <buffer> [channel]`` shows another
buffer from its start, whole, with an empty selection; ``name`` alone shows
none. The buffer is looked up in the background and shown from the next
message or audio block. ``chanoffset`` picks the channel, from 1.

``crop`` keeps only the selection, ``normalize [peak]`` scales the buffer so
its largest sample is ``peak`` (1 by default), and ``replacebuffercontents
<file>`` reads a sound file into it. They run in the background, in the
order sent, through the same four places for background work as the buffer
objects' work; the display then shows the whole buffer. An edit that finds
them all taken waits in the ``~waveform``, up to 64, and moves on at a later
block; one sent while 64 are waiting is dropped, with a line in the log.

Every parameter can also be sent as a message by its name. Messages are not
saved with the patch: a reloaded ``~waveform`` uses its arguments.

.. code-block:: text

   [~buffer drums]
   [~waveform drums 1 1]    the host draws drums; a drag selects, and the
                            third and fourth outlets send where from and to
