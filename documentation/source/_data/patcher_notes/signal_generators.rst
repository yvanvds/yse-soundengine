.. Notes for the Signal generators category. Format: _data/patcher_notes/README.md.

.. patcher-object:: ~line

Plays straight ramp segments back to back, each a target and a time in
milliseconds, for envelopes, fades and glides. Each segment starts from
wherever the output is, and the output holds the last target when the list
is done. Ramps are timed to the sample.

- A number at the left inlet starts a ramp from the current value to that
  target, over the time set at the right inlet (or by the second argument).
  The time is kept for every later number until a new one arrives, and a
  new time does not change a ramp that is already running. With a time of 0
  the output jumps to the target. Sending a target again starts a new ramp
  from wherever the output is, taking the full time.
- A list at the left inlet is ``target time`` pairs, played one after the
  other; the kept time is not used. A number left over at the end is a jump
  once the pairs are done, and a list of one number is a jump. A new list,
  or a number, replaces whatever is still playing.
- ``value, target time ...`` (a number with a comma after it, then pairs)
  jumps to ``value`` first and plays the pairs from there.
- A jump and a list sent in the same block both happen, in the order they
  were sent, so a jump to 0 followed by ``1 500`` rises from 0.
- ``stop`` holds the current value and drops the rest of the list. A new
  time on its own does not restart it; the next target or list does.
  ``pause`` holds the value but keeps the place in the list, and ``resume``
  carries on from there. A new target or list also ends a pause.
- The middle outlet bangs after the block in which the last segment of a
  list arrived, or in which a jump happened. A stop does not count.
- The right outlet is a signal: 1 while a list is still heading for a
  target, 0 from the sample that reaches its last target, while paused or
  stopped, and for a jump.
- The arguments are the initial value (the output before the first target,
  without a ramp), the time for numbers, and ``maxpoints``: the most
  segments a list keeps, 129 by default and at most 1024, with the leading
  ``value,`` counting as one. A longer list is cut to that and a line is
  written to the log. The arguments are saved with the patch; numbers,
  lists and messages are not.

.. code-block:: text

   [~line 0 20]   left <- 1.   =>   rises from 0 to 1 over 20 ms

   [.m 0, 1 10 0.3 200 0 500] -> [~line] -> [~*] <- [~saw 220]
                 a 10 ms attack, a fall to 0.3, then a half-second fade

.. patcher-object:: ~phasor

The output rises from 0 towards 1 and wraps back to 0, ``frequency`` times a
second. It is a phase, not an audio sawtooth: use it to read a wavetable,
step through a sequence, or shape it into other waveforms. A negative
frequency runs the ramp from 1 down to 0.

- A number at the left inlet sets the frequency while no signal is connected
  to it. With a signal connected, the signal sets it sample by sample.
- A number at the right inlet jumps to that phase at the start of the next
  block. Values outside 0-1 wrap, so ``1.25`` and ``-0.75`` both mean
  ``0.25``.
- ``phaseoffset <x>`` sets the phase the ramp starts at when the patch
  starts, and ``reset`` jumps back to it. A jump from the right inlet does not
  change ``phaseoffset``.
- ``syncupdate 1`` holds a new frequency until the ramp next wraps to 0, so a
  wavetable read from it changes pitch at the start of a cycle and never in
  the middle of one. A ``bang`` takes the new frequency at once. A frequency
  signal is not held.

**Following a clock.** With ``transport`` naming a domain clock (one made by a
``.transport``, a ``.setclock`` or the host), the speed can be an interval on
that clock instead of a frequency: a note value such as ``4n`` (a quarter
note, one beat), ``8nt`` or ``1nd``, or ``<n> ticks`` (480 a beat), sent to
the left inlet or saved as ``periodbeats`` (in beats, so ``4n`` is 1 and
``1n`` is 4). The ramp then speeds up and slows down with the clock's tempo
and stands still while the clock is stopped. A plain number at the left inlet
goes back to a frequency in Hz.

- ``lock 1`` locks the phase to the clock: the ramp is at 0 on every beat
  that is a whole number of intervals, so a ``1n`` ramp starts its cycle every
  fourth beat, and every locked ramp on the same clock agrees. ``phaseoffset``
  then shifts the ramp against the clock, and the right inlet and ``reset``
  have nothing to change. Without ``lock`` the ramp only takes its speed from
  the clock and keeps its own phase.
- Without a clock of that name, or with ``transport`` empty, a ramp with an
  interval holds where it is. A clock the host creates after the patch is
  picked up within a fraction of a second. There is no default clock: name
  one.
- The arguments are ``frequency``, ``phaseoffset``, ``periodbeats``, ``lock``,
  ``syncupdate`` and ``transport``. Changing them on a running object makes it
  anew, so the ramp starts again from ``phaseoffset``.

.. code-block:: text

   [~phasor 2 0.25]   ramps twice a second, starting a quarter of the way up

   [.transport main] <- start
   [~phasor 0 0 4 1 0 main] -> [~wave buf]   a bar-long wavetable sweep,
                                              always on the clock's downbeat

.. patcher-object:: ~wavetable

An oscillator with a set of waveforms, the frames, that it moves through. The
position, from 0 for the first frame to 1 for the last, is the sound: sweep it
with a ``~line`` or a slow ``~sine``. High notes hardly alias, and low ones keep
their top. Name a set, then the frequency, the position and the amount of the
warp (``~wavetable vowels 110 0.5``). Without arguments it is ``saw 440 0 0``.

**Sets.** Three are built in:

- ``saw``: from a sine to a sawtooth.
- ``pulse``: from a square wave to a narrow pulse.
- ``vowels``: a, e, i, o and u, at positions 0, 0.25, 0.5, 0.75 and 1.

Any other first word is a sound file with a wavetable, as other synthesizers use
them (WAV or FLAC, up to 256 frames; of a stereo file the left channel). Most of
those files say how long a frame is. If one does not, add it in samples, as in
``~wavetable bell.wav 110 0 frame 1024``. Without that a file of up to 4096 samples
is a single frame, and a longer one has frames of 2048.

``saw``, ``pulse``, ``vowels`` or ``read <file>`` in a message changes the set. It is
made in the background, and the sound fades to it in 512 samples. A file that can't
be used gives a line in the log, and the old set plays on. The new set is saved with
the patch; other messages are not.

**Warp.** Changes the shape of the cycle, by the amount in the third inlet, from 0
to 1. At 0 nothing changes.

- ``bend``: the first half of the cycle goes faster and the second slower.
- ``sync``: the cycle repeats up to 8 times inside the period, for the sound of hard
  sync. Sweep the amount.
- ``mirror``: mixes in the cycle played forward and back.
- ``phase``: the amount is how strongly the right inlet modulates the phase.
- ``none``: no warp.

A high amount on a high note can alias.

**Inlets.** The frequency, the position, the amount and the phase are each a number
or a signal. While a signal is connected it wins. The position and the amount are
smoothed over 128 samples. The phase is added to that of the oscillator, in cycles.
An oscillator there is phase modulation, with any warp.

The words ``frequency <Hz>``, ``position <x>``, ``amount <x>``, a warp, or a list of
up to three numbers work in every inlet, and a message can have several of these, as
in ``sync 220 0.3 0.8``. ``reset`` starts the cycle again.

.. code-block:: text

   [~sine 0.1] -> [~* 0.5] -> [~+ 0.5] -> second inlet of [~wavetable vowels 110]
   a voice that goes slowly from vowel to vowel

   [~line 1] -> third inlet of [~wavetable saw 110 1 1 sync]
   send the line ``0 800`` for a sync sweep

.. patcher-object:: ~saw

A sawtooth that rises from -1 to 1 once per cycle and drops back: every
harmonic, the bright starting point of subtractive synthesis. The drop is
antialiased, so high notes do not fill with folded, out-of-tune tones.
Without an argument the frequency is 440 Hz.

- A number at the left inlet sets the frequency while no signal is connected
  to it; a connected signal sets it sample by sample (FM). A negative
  frequency runs the ramp backwards.
- The right inlet is a sync input. Whenever its signal rises across 0.5 the
  cycle restarts, so a ``~phasor`` at a lower frequency hard-syncs the
  oscillator. ``synctrig <x>`` at the left inlet moves the level from 0.5.
  The restart itself is not antialiased.

.. code-block:: text

   [~phasor 110] -> right inlet of [~saw 330]   a hard-synced saw; sweep 330
                                                 for the classic sync lead

.. patcher-object:: ~rect

A pulse wave: 1 for the first ``width`` of each cycle, -1 for the rest, with
both edges antialiased. A width of 0.5 is a square wave, hollow and woody;
narrow pulses sound thin and nasal. A signal at the middle inlet sweeps the
width (pulse-width modulation), the chorused sound of analog string pads.
The width wraps into 0-1. Any width but 0.5 carries a DC offset, as the
analog original does. Frequency, the sync inlet (on the right) and
``synctrig`` work as for ``~saw``.

.. code-block:: text

   [~rand 0.5] -> [~* 0.2] -> [~+ 0.5] -> middle inlet of [~rect 110]

.. patcher-object:: ~tri

A triangle wave, rising for the first ``duty`` of each cycle and falling for
the rest, with the corners antialiased. At 0.5 it is symmetric, soft and
flute-like; towards 0.05 or 0.95 it leans into a sawtooth and gets brighter.
The duty, at the middle inlet, wraps into 0-1 and is then held within
0.05-0.95. Frequency, the sync inlet (on the right) and ``synctrig`` work as
for ``~saw``.

.. code-block:: text

   [~tri 220 0.5]   a soft 220 Hz triangle

.. patcher-object:: ~cycle

A cosine at ``frequency`` Hz, read from a 16384-point table with linear
interpolation. At phase 0 the output is 1.

- A number at the left inlet sets the frequency while no signal is connected
  to it; a connected signal sets it sample by sample.
- The right inlet is a phase in cycles, added to the running phase. A number
  is a fixed offset (``0.25`` turns the cosine into a sine); a signal is phase
  modulation, which sounds like FM.
- ``reset <phase>`` restarts the running phase there at the next block
  (``reset`` alone restarts at 0), so several oscillators can be brought in
  step. ``frequency <hz>`` and ``phase <x>`` set the two numbers by name.

With a buffer name as the second argument the waveform is the first channel
of that sample buffer instead: ``offset`` samples in, ``size`` samples long
(0 means 512, -1 the rest of the buffer, and it stops at the buffer's end).
``buffer_offset <n>`` and ``buffer_sizeinsamps <n>`` change those two while
the patch runs. The buffer is read fresh every block, so a new file or an
edit is heard at once; an empty buffer gives silence.

To switch buffers while the patch runs, send ``set <name> [offset]`` (from
``offset``, 0 if not given; the size stays), ``setall <name>`` (the whole
buffer, from 0) or ``buffer <name>`` (offset and size stay). ``set`` alone
goes back to the cosine. The new buffer is looked up in the background and
heard from a later block on, without a gap; the phase runs on. A switch is
not saved with the patch: saving keeps the buffer argument, so a reloaded
patch starts from that again.

.. code-block:: text

   [~cycle 220]               a 220 Hz cosine
   [~cycle 110 wave 0 -1]     plays the whole of buffer "wave" as one cycle

.. patcher-object:: ~noise

Every ``~noise`` plays its own random sequence, so two of them on the left and
the right channel are wide, independent noise, and the voices of a ``~poly``
add up to denser noise. For the same noise on both channels, connect one
``~noise`` to both. ``~pink``, ``~rand`` and the other objects that make random
choices from a signal work the same way.

The sequences repeat from run to run until the host calls
``YSE::Randomize()``. ``YSE::RandomSeed()`` (``yse_random_seed()`` in C) before
the patch is built makes a render repeatable: the same patch built after the
same seed plays the same samples. A patch that already exists keeps its
sequences.

.. patcher-object:: ~pink

Noise with the same energy in every octave: the level falls by 3 dB per
octave, where ``~noise`` (white noise) has the same energy per hertz and so
sounds brighter. Pink noise sounds like wind or rain, and it is the usual
signal for checking a room or a speaker by ear. It has no inlets; the output
is about -14 dBFS RMS and stays within -1 to 1. Every ``~pink`` plays its own
sequence (see ``~noise``).

.. code-block:: text

   [~pink] -> [~lp 400]   a soft wind texture

.. patcher-object:: ~rand

A random signal that moves smoothly: at the given frequency it picks a new
random value between -1 and 1 and glides to it in a straight line. Slow
rates make gentle drift for vibrato, a filter cutoff or a pan position;
audio rates give a rough noise whose energy lies below the frequency. The
frequency is a number or a signal; its sign is ignored and 0 holds the
current value. The output starts at 0. Every ``~rand`` has its own sequence
(see ``~noise``).

.. code-block:: text

   [~rand 3] -> [~* 0.01]   a slow random drift, scaled down for vibrato

.. patcher-object:: ~click

An impulse: each bang outputs a single sample of 1, followed by silence. A
number plays it scaled by that number. The creation arguments, or
``set <values...>``, store a short waveform of up to 256 values to play
instead (``set`` alone goes back to the single sample). A click is the usual
excitation for a filter or a resonator: its response is the filter's own
sound. A bang or a number lands at the start of the next audio block; for a
trigger on an exact sample, connect a signal, which plays the waveform at
every sample where it moves from 0 to another value. A ``set`` is not saved
with the patch; the arguments are.

.. code-block:: text

   [.metro 250] -> [~click 1 0.5 0.25] -> [~lp 800]   a soft tick four times a second

.. patcher-object:: ~kink

Bends a phase, a ramp from 0 to 1 such as the output of ``~phasor``. The
ramp is multiplied by the slope until it reaches 0.5; from there a second,
straight line takes it on to 1, so the bent ramp still runs from 0 to 1 in
the same cycle, with a kink where the two lines meet. A slope of 1 changes
nothing; a larger slope reaches 0.5 sooner and then rises more slowly. At a
slope of 0.5 or less the ramp never reaches 0.5 and there is no second line:
the output is the input times the slope.

Read a cosine with the bent phase and the waveform's first half is squeezed
and its second half stretched: the more slope, the brighter the sound. This
is phase distortion synthesis. Sweep the slope with a signal for a filter-like
sweep without a filter.

Inputs outside 0-1 are not wrapped; they follow the same two lines.

.. code-block:: text

   [~phasor 110] -> [~kink 3] -> [~cycle 0] (right inlet)   a bright 110 Hz tone

.. patcher-object:: ~oscbank

A bank of sine oscillators, summed into one signal: additive synthesis, and
resynthesis from analysis data. The first argument is how many oscillators
the bank has room for (64 by default, up to 4096); ``size <n>`` runs fewer.

Each oscillator has a frequency and a magnitude. The fourth inlet names an
oscillator by number, from 0; the first two set its frequency and magnitude.
Numbers do this one at a time, in the order they arrive, so a loop that sends
an index, a frequency and a magnitude for each partial sets them all.
Signals do it sample by sample: at every sample, the oscillator the index
signal names gets that sample's frequency and magnitude. That is how an
analysis stream with one bin per sample drives the bank. An unconnected inlet
reads its last number. ``set f m f m ...`` sets the first oscillators from a
list of pairs and fades all others out.

A new frequency or magnitude is not jumped to but ramped to, in a straight
line over the number of samples the second and third arguments give
(``freqsmooth`` and ``magsmooth``; 0 or 1 jumps). This smooths the steps
between analysis frames.

With ``framesync 1`` values sent by signal are held back, and all of them
take effect together at the next sample whose index is 0: the start of the
next frame. Only then does the phase inlet do anything: a phase sent to an
oscillator is jumped to when its frame takes effect.

``silence`` mutes every oscillator at once; ``clear`` also sets every
frequency to 0. ``~oscbank`` reads its sine table without interpolation, so
its size matters: the fourth argument, or ``tabpoints <n>``, sets it to a
power of two (4096 by default). ``~ioscbank`` interpolates and needs no
choice. Messages are not saved with the patch; the arguments are.

``copybuf <buffer> [offset]`` makes the table, shared by every oscillator,
from the first channel of a ``~buffer``, starting at sample ``offset``. The
table keeps its size; samples the buffer does not have are 0. A name no
buffer has changes nothing, and a later ``tabpoints`` goes back to the sine.
The copy is made in the background and takes effect at the start of a later
block, so the audio never stops for it; like the other messages it is not
saved with the patch.

.. code-block:: text

   [~phasor 0.5] -> [~* 300] -> [~+ 200] -> [~oscbank 1 1 0 256] -> [~dac]
   [~sig 0.3] -> [~oscbank] (second inlet)   a sweep through a coarse 256-point sine

.. patcher-object:: ~ioscbank

The interpolating ``~oscbank``: the same inlets, messages and smoothing, but
the sine table is read between its points, so each oscillator is a clean
sine at a little more cost. There is no table size to choose, and no
``tabpoints``. The arguments are the number of oscillators and the
frequency and magnitude smoothing.

.. code-block:: text

   [~sig 330] -> [~ioscbank 1 1 64] (left inlet)
   [~sig 0.5] -> [~ioscbank] (second inlet)   one sine, fading in over 64 samples

.. patcher-object:: ~triangle

Reads a triangle with a phase, a ramp from 0 to 1 such as the output of
``~phasor``. The output rises in a straight line from ``lo`` to ``hi`` at the
peak position, then falls back to ``lo`` by the end of the cycle. A peak of
0.5 is a symmetric triangle; towards 0 it becomes a falling ramp, towards 1 a
rising sawtooth. Driven by a slow ``~phasor`` it is an LFO; driven once
through a cycle by a ramp, an attack-release envelope.

The phase is wrapped, so 1.25 reads as 0.25. The arguments are the peak
position and the range (-1 to 1 by default); ``lo <x>`` and ``hi <x>`` change
the range while it plays, but are not saved with the patch.

.. code-block:: text

   [~phasor 2] -> [~triangle 0.2 0 1] -> [~*] (right inlet)   a fast-rise, slow-fall tremolo

.. patcher-object:: ~trapezoid

Reads a trapezoid with a phase: a straight rise from ``lo`` to ``hi`` up to
the ramp-up point, ``hi`` held until the ramp-down point, then a straight fall
back to ``lo`` by the end of the cycle. The defaults 0.1 and 0.9 give a
trapezoid with short ramps; 0.5 and 0.5 a triangle; 0 and 0 a falling ramp. A
ramp-down point before the ramp-up point is moved to it.

The phase is wrapped to its fractional part by default (``wrapmode 1``), so
-0.4 reads as 0.6; with ``wrapmode 0`` it is clipped to 0-1 instead, so a
one-shot ramp that runs past 1 stays at ``lo``. The arguments are the
ramp-up and ramp-down points, the range (0 to 1 by default) and the wrap
mode. ``lo``, ``hi`` and ``wrapmode`` messages are not saved with the patch.

.. code-block:: text

   [~phasor 2] -> [~trapezoid 0.05 0.5] -> [~*] (right inlet)   a gate with soft edges, twice a second

.. patcher-object:: ~updown

A trapezoid envelope whose edges take a fixed time, however fast the ramp
that drives it runs. Where ``~trapezoid`` places its ramps at fractions of the
cycle, ``~updown`` rises over ``up`` milliseconds when the input leaves 0 or
the ramp resets (jumps by more than ``reset``, 0.5 by default), and falls over
``down`` milliseconds so that it reaches 0 just as the ramp ends. It predicts
the end from the ramp's slope, so it works for rising (0-1) and falling (1-0)
ramps alike.

The envelope only ever moves at the up and down rates, so a ramp that resets
early, a gate that closes half-way or a time changed while it plays never
makes it jump. Fed a gate instead of a ramp (any constant non-zero number or
signal) it rises and holds ``level``, and falls when the gate goes back to 0.
``bang`` restarts the rise from 0.

The arguments are ``up``, ``down`` (10 ms each by default), ``level`` (1) and
``reset`` (0.5), and they are saved with the patch. The ``up``, ``down``,
``level`` and ``reset`` messages change the same settings while it plays but
are not saved.

.. code-block:: text

   [~phasor 4] -> [~updown 5 20] -> [~*] (right inlet)   click-free 4 Hz chopping with 5 ms attacks

.. patcher-object:: ~shape

A breakpoint envelope played over the length of a ramp. Where ``.line`` takes
its times as milliseconds, ``~shape`` treats them as proportions: one cycle of
the ``~phasor`` (or any 0-1 or 1-0 ramp) that drives it is one pass through
the whole envelope, so the same shape plays faster or slower with the ramp's
frequency and every pass starts sample-accurately when the ramp starts (leaves
0 or wraps).

The envelope is a list in ``.line``'s format: ``<value> <time>`` pairs, each
the next target and the time to reach it, optionally led by the starting
value. That is what ``.function`` sends from its ramp outlet. A number on its
own is the starting value for the next list and changes nothing by itself.
With ``curvemode`` 1 the list is ``<value> <time> <curve>`` triplets, the
curve (-1 to 1) bending the segment the way ``.function`` bends its own: 0 is
linear, a positive curve leaves slowly and arrives quickly. With ``curvemode``
0 curves play as straight lines; 2 reads pairs and still plays curves.

``constant <n>`` plays the first ``n`` segments at their own times in
milliseconds, however long the ramp is (rising ramps only), and scales the
rest into what is left of the ramp: a fixed-length attack on an envelope whose
release follows the note. ``syncupdate 1`` makes a new list wait for the ramp
to start again, so a pass never changes shape half-way.

The arguments are ``constant``, ``curvemode`` and ``syncupdate`` (all 0 by
default), and they are saved with the patch. The messages change the same
settings while it plays but are not saved, and neither is the envelope.

.. code-block:: text

   [.function] (ramp outlet) -> [~shape] <- [~phasor 2]   one envelope per half second

.. patcher-object:: ~ramp

A single ramp from a start to an end value, started sample-accurately when the
signal in its left inlet goes from 0 to non-zero: a one-shot envelope driven
at audio rate, by a ``~click``, a ``~sig`` or a comparison such as ``~>``.
The other three inlets are the duration in milliseconds, the start value and
the end value, each a signal or a number used while no signal is connected. A
number in the left inlet also sets the duration.

``curve`` (-1 to 1) bends the ramp the way ``~shape`` and ``.function`` bend
their segments: 0 is linear, below 0 a rising ramp runs above the straight
line and above 0 below it. The curve is computed exactly at every sample; an
``interval <n>`` message is accepted and changes nothing.

With ``mode`` 0 the duration is read when the ramp starts. With ``mode`` 1 it
is read all the time and a change stretches or shrinks what is left: a
1000 ms ramp changed to 1500 ms after 400 ms runs 1100 ms more. ``reset 1``
returns the output to 0 when the ramp ends (otherwise it holds the end
value), and ``retrigger 1`` lets a new trigger restart a ramp that is still
running (otherwise it is ignored). The start and end values are read at every
sample, so a running ramp follows them.

The arguments are ``duration`` (100 ms by default), ``start`` (0), ``end``
(1), ``curve``, ``mode``, ``reset`` and ``retrigger`` (all 0), and they are
saved with the patch. The messages change the same settings while it plays
but are not saved.

.. code-block:: text

   [~click] -> [~ramp 50 1 0 0.5] -> [~*] (right inlet)   a 50 ms curved decay per click

.. patcher-object:: ~rate

Follows a 0-1 ramp, usually a ``~phasor``, and plays a faster or slower ramp
that stays in phase with it: several clocks derived from one master ramp.
The multiplier in the right inlet scales the length of a cycle, so 0.25 plays
four ramps per input ramp and 2 one ramp over two input ramps. A negative
multiplier runs backwards; 0 is ignored and the last multiplier stays.

In phase means both ramps start a new cycle together whenever their periods
line up. A steady multiplier keeps them so; ``sync`` decides what happens when
a new multiplier breaks it. With ``sync 2`` (``off``, the default) the speed
changes and the ramp runs on without a jump. With ``sync 1`` (``lock``) the
output jumps to the in-phase position at once. With ``sync 0`` (``cycle``)
the speed changes at once and the output jumps back in phase when the input
next wraps.

A number in the left inlet, or ``goto <value>``, jumps the output to that
value now; ``goto <value> <time>`` does so when the input reaches ``time``.
``reset`` restarts in phase on the next input wrap. With ``oneshot 1`` the
output stops at the end of its ramp and holds there until a ``goto`` or a
``reset``.

The arguments are ``multiplier`` (1), ``sync`` (2) and ``oneshot`` (0), and
they are saved with the patch.

.. code-block:: text

   [~phasor 0.5] -> [~rate 0.25] -> [~techno]   four sequencer passes per master ramp

.. patcher-object:: ~subdiv

Follows a 0-1 ramp, usually a ``~phasor``, and splits each of its cycles into
a whole number of shorter ramps, in phase with it: tuplets, ratchets and
uneven grooves from one master ramp. A number, or ``div <n>``, sets the number
of subdivisions (1 to 16384). The right outlet is a signal with the number of
the step playing.

``pattern <steps...>`` gives the steps uneven lengths, counted in
subdivisions: with 3 subdivisions, ``pattern 1 2`` plays a ramp of a third
of the cycle, then one of two thirds. A pattern that does not fill a whole
number of cycles is padded with one last step that does, and a pattern
longer than one cycle spans several. ``pattern`` alone clears it.

``prob <chances...>`` gives each step a chance to play, 0 to 1, cycling on
its own. A step that does not play outputs 0, and the index either keeps the
last step that played (``silentmode 0``) or reads -1 (``silentmode 1``).
With ``lockprob 0`` the chances count subdivisions, so each keeps its place
on the grid; with ``lockprob 1`` they count the steps of the pattern.
``prob none`` clears them.

``syncupdate`` decides when a new subdivision or pattern lands: at once
(0), when the next output step starts (1) or when the input next wraps (2).

The arguments are ``div`` (1), ``syncupdate`` (0), ``silentmode`` (0) and
``lockprob`` (0), and they are saved with the patch. The two patterns are
not.

.. code-block:: text

   [~phasor 0.5] -> [~subdiv 3] -> [~techno]   a triplet pass per master ramp

.. patcher-object:: ~stepdiv

Plays a fresh 0-1 ramp for each step of a stepped function, and sends the
number of the step playing from its right outlet: per-step envelopes in a
sequence. The steps come from a list of times. ``pattern 50 25`` gives two
steps; a list in line format, as ``.function`` sends on a bang, gives the
times of its breakpoints (``curvemode 1`` reads value-time-curve triples);
a single number is a pattern of one step. ``what <onsets...>`` gives the
moments the steps end instead, from the start: ``what 0.25 0.5 0.75`` makes
four equal steps.

With a ramp such as a ``~phasor`` connected, the steps share each of its
cycles by their times: ``pattern 50 25`` plays a ramp over the first two
thirds of the cycle and one over the last third. With nothing connected,
the times are milliseconds and a bang plays the steps once, or over and over
with ``loop 1``. A number in the right inlet jumps to that step. When the
steps have run out the ramp holds at 1.

A step of time 0 never plays but keeps its number, so with a function's
list the index is the number of the breakpoint the ramp travels to.
``syncupdate 1`` holds a new pattern back until the input ramp wraps, or
until the free-running steps end or restart.

The arguments are ``curvemode`` (2, which reads pairs), ``loop`` (0) and
``syncupdate`` (0), and they are saved with the patch. The pattern is not.

.. code-block:: text

   [~phasor 1] -> [~stepdiv] -> [~techno]   one ramp per step, per cycle

.. patcher-object:: ~stepfun

Plays a breakpoint function one segment per cycle of an input ramp: stepped
modulation and pitch sequences timed by a ``~phasor``. The pattern is a list
of values. Step ``k`` travels from value ``k - 1`` to value ``k`` as the
ramp goes from 0 to 1, and step 0 from the last value to the first, so the
pattern loops without a jump. Each forward wrap of the ramp moves to the
next step, each backward wrap (a falling ramp) to the one before. A bent
ramp bends the output the same way.

``pattern <values...>`` sets the values, up to 64. A list is a breakpoint
function in line format, as ``.function`` sends it, whose values become the
pattern; its times are ignored, as the ramp does the timing. ``curvemode 1``
reads value-time-curve triples and sets the curves too, ``curvemode 0`` and
2 (auto, the default) read pairs. A single number makes the pattern that one
value, and is the first value of a list that follows it at once.
``curvepattern <curves...>`` bends each step, from -1 to 1: 0 is linear, a
positive curve moves late and a negative one early.

The right inlet sets the step. Connect ``~stepdiv``'s index to it, and its
ramp to the left inlet, to play the function with the times of its steps:
``~stepdiv`` numbers its steps by the breakpoint each ramp travels to, which
is the numbering here. A number in the right inlet, or ``step <n>``, sets the
step when nothing is connected there; a bang goes back to step 0.
``syncupdate`` says when a new pattern takes effect: 0 at once, 1 when the
ramp wraps, 2 when the sequence ends. The creation arguments are the first
pattern, with ``curvepattern`` (the numbers after it are curves, until
``pattern``), ``curvemode`` and ``syncupdate`` among them if needed. They are
saved with the patch, later messages are not.

.. code-block:: text

   [~phasor 2] -> [~stepfun 0 1 0.5]   0.5 to 0, 0 to 1, 1 to 0.5, twice a second

.. patcher-object:: ~swing

Follows a 0-1 ramp, usually a ``~phasor``, and splits each of its cycles
into two full ramps of unequal length, in phase with it: swing or shuffle on
a phasor clock. A number, or ``swing <value>``, sets the share of the cycle
the first ramp takes, from 0.15 to 0.85. At 0.5 both ramps are equal; at
0.75 the first lasts three quarters of the cycle and the second one quarter.

A new swing applies at once, so the output can jump halfway through a ramp.
With ``syncupdate 1`` it waits until the input ramp wraps, so every ramp
keeps the length it started with.

The arguments are ``swing`` (0.5) and ``syncupdate`` (0), and they are saved
with the patch.

.. code-block:: text

   [~phasor 1] -> [~swing 0.66] -> [~techno]   two swung steps per master ramp

.. patcher-object:: ~twist

Follows a 0-1 ramp, usually a ``~phasor``, and bends it into an exponential
curve with the same start and end, in phase with it: a clock that speeds up
or slows down within each cycle, or a curved envelope from a phasor. A
number, or ``curve <value>``, sets the curvature from -1 to 1. At 0 the ramp
passes unchanged; above 0 it starts slow and speeds up, below 0 it starts
fast and slows down, and the bend gets much steeper towards -1 and 1.

With ``shapemode 1`` (the default) a falling ramp is bent the same way as a
rising one; with ``shapemode 0`` it follows the rising curve backwards.

A new curve applies at once, so the output can jump. With ``syncupdate 1``
it waits until the input ramp wraps or turns around, so the output stays
smooth.

The arguments are ``curve`` (0), ``shapemode`` (1) and ``syncupdate`` (0),
and they are saved with the patch.

.. code-block:: text

   [~phasor 1] -> [~twist 0.5] -> [~techno]   steps that bunch up late in each cycle

.. patcher-object:: ~snowfall

A particle of one to four values, its dimensions, that moves while a 0-1
ramp runs: one voice of a cloud of drifting, overlapping events. Give each
voice its own ``~phasor`` and use the outputs as pitch, pan, filter or grain
position. The first argument sets the number of dimensions, and of outlets.

A particle starts when the ramp rises above 0 or wraps, and ends when it
wraps (the next one starts at once) or goes back to 0. A number in the inlet
works as a gate: above 0 starts a particle, 0 ends it.

Each dimension starts at ``initial`` and moves at ``direction`` units per
second; ``initialdev`` and ``directiondev`` add a random deviation either
way. ``energyramp`` speeds the motion up as the ramp rises: at 1 it is twice
as fast at the end of the cycle as at its start. Every ``interval`` ms (100,
plus a random ``intervaldev``) the speed is drawn again, and with the
probability ``wanderprob`` the direction reverses.

``min`` and ``max`` bound each dimension. ``boundarymode`` says what happens
there: 0 bounces back (``squish`` multiplies the speed at each bounce), 1
ends the particle, 2 wraps to the other boundary, 3 stays at the boundary.
The output maps ``min`` - ``max`` onto ``scalemin`` - ``scalemax``. Once a
particle ends, ``endmode 0`` outputs ``endvalue`` and ``endmode 1`` holds
the last value; ``startmode 1`` starts the next particle where the last one
left instead of at ``initial``.

The messages that take a value per dimension take up to four numbers, one
for each dimension in order: ``direction 0.5 -0.2`` moves the first dimension
up and the second down. The arguments are the number of dimensions, then any
of the messages as keywords, and they are saved with the patch:

.. code-block:: text

   [~phasor 0.5] -> [~snowfall 2 direction 0.3 -0.1 directiondev 0.2 0.2]
                     two values drifting on every two-second cycle

.. patcher-object:: ~train

A pulse train: 1 for the first ``width`` of each period, 0 for the rest,
with the period in milliseconds rather than as a frequency. Use it as a
clock, a gate for ``~sah`` or an envelope trigger, or at short periods as an
audible pulse. The right outlet bangs after each block in which a pulse
began, so the object doubles as a metronome with a fractional interval;
several pulses in one block are one bang.

- The three inlets take the period, the width and the phase, each as a
  signal or a number used while no signal is connected. The arguments set
  the same three and ``resetmode`` (``~train 250 0.25 0 1``); they default
  to 1000, 0.5, 0 and 0 and are saved with the patch.
- The width runs from 0, a pulse of a single sample, to 1, the whole period
  but one sample.
- The phase delays the pulse by that fraction of the period; 1 is the same
  as 0.
- A period of 0 stops the train where it is. The tempo follows the sample
  rate the engine runs at.
- A bang at the left inlet restarts the cycle: a pulse begins at the next
  block, and the period counts from there.
- By default a new period applies at once. With ``resetmode 1`` it waits
  until the running period ends, so a tempo change never cuts a period short.
- ``interval <ms>``, ``width <0-1>``, ``phase <0-1>`` and
  ``resetmode <0|1>`` set the same values as messages. Numbers and messages
  are not saved; the arguments are.

.. code-block:: text

   [~train 125] -> right outlet -> [.counter]   counts eighth notes at 240 bpm

.. patcher-object:: ~adsr

The standard synth envelope: a straight rise to the trigger's amplitude over
the attack time, a fall to the sustain level over the decay time, a hold,
and a fall to 0 over the release time once released. The middle outlet is a
gate signal, 1 during attack, decay and sustain and 0 otherwise; its rise
marks the exact sample each attack starts, for ``~sah`` and the like.

- A signal at the left inlet is a gate: a rise from 0 starts the envelope at
  the signal's value, a return to 0 releases it. A change between two
  non-zero values does nothing, so the gate has to return to 0 before it can
  start the envelope again.
- A number at the left inlet starts (or restarts) the envelope at that
  amplitude at the next block; 0 releases it. A list of up to four numbers
  sets attack, decay, sustain and release.
- Inlets 2 to 5 take attack, decay and release in milliseconds and the
  sustain level, each as a signal or a number used while no signal is
  connected. The sustain is a factor of the amplitude: 0.5 holds at half the
  peak, 2 at twice it.
- The arguments set attack, decay, sustain, release, ``legato``,
  ``retrigger``, ``maxsustain`` and ``triggermode``, in that order
  (``~adsr 10 50 0.6 300``). They default to 0, 0, 1, 0, 0, 5, -1 and 0, so
  a bare ``~adsr`` is a plain gate, and they are saved with the patch.
- A restart while the envelope is still sounding first ramps it down to 0
  over the ``retrigger`` time (5 ms) so it does not click, then attacks from
  0. With ``legato 1`` it attacks from where it is instead.
- ``maxsustain`` limits the sustain to that many milliseconds, after which
  the release starts on its own; 0 makes an attack-decay-release envelope,
  and a negative value holds until released.
- With ``triggermode 1`` each start runs the whole envelope, with a sustain
  of ``maxsustain`` milliseconds, and ignores triggers and releases until it
  has finished.
- The right outlet sends 0 after a block in which the envelope started from
  rest and 1 after one in which it came to rest: the mute state for a voice
  in a polyphonic patch.
- ``attack``, ``decay``, ``sustain``, ``release``, ``legato``,
  ``retrigger``, ``maxsustain`` and ``triggermode`` with one number set the
  same values as messages. Numbers, lists and messages are not saved; the
  arguments are.

.. code-block:: text

   [.m 0.8] / [.m 0] -> [~adsr 10 100 0.5 400] -> [~*] <- [~saw 220]
                        a note at 0.8 on the first click, released on the second

.. patcher-object:: ~curve

Plays ramp segments back to back, each with a target, a time in milliseconds
and a curvature, so envelopes, fades and glides can bend rather than run
straight. Each segment starts from wherever the output is, and the output
holds the last target when the list is done.

- A list at the left inlet is ``target time curve`` triplets. If one or two
  numbers are left over, a pair takes the curve set at the right inlet and a
  single number is a jump. A new list replaces one that is still playing,
  starting from the current value.
- A number at the left inlet is a single target, reached over the time set
  at the middle inlet with the right inlet's curve. The middle inlet's time
  is used once: the next number jumps unless a new time arrives first.
- Curvature runs from -1 to 1. 0 is a straight line. A positive curve starts
  slowly and arrives quickly, which makes a fade-in sound even. A negative
  curve does the opposite. At +1 the output holds until the end of the
  segment, and at -1 it jumps at the start.
- ``shapemode 0`` (the default) bends segments the way ``.function`` draws
  them, so a shape copied from a ``.function`` plays as drawn.
  ``shapemode 1`` uses a true exponential, gentler at both ends.
- ``stop`` holds the current value and drops the list. ``pause`` holds it
  but keeps the place, and ``resume`` carries on from there. ``factor`` sets
  the right inlet's curve.
- The middle outlet bangs after the block in which a list finished. A stop
  does not count as finishing. The right outlet sends 1 when a list starts
  or resumes and 0 when it finishes, stops or pauses.
- The arguments set the starting value, the curve and the ``shapemode``
  (``~curve 0 0.5``). They are saved with the patch; numbers, lists and
  messages are not.
- A list holds up to 128 segments; a longer one is cut to that.

.. code-block:: text

   [.m 1 50 0.6 0 800 -0.6] -> [~curve] -> [~*] <- [~saw 220]
                               a quick curved attack and a long fading tail

.. patcher-object:: ~zigzag

Plays a list of points as straight ramps, each point a value and the time in
milliseconds it takes to get there from the point before. Unlike a one-shot
ramp, the list stays: it can be played again, played backward or at another
speed, looped, and edited while it plays.

- A list at the left inlet is ``value time`` pairs. It replaces the points
  and plays them from the first. A value left over at the end takes time 0.
  The first point's time is how long the output takes to get there from
  wherever it is, so ``0 0 1 500`` jumps to 0 and rises to 1 over half a
  second.
- A number at the left inlet is a list of one point, reached over the time
  set with ``ramptime`` (0 by default, a jump).
- ``setline`` stores a list without playing it. ``append <value> <time>``
  adds a point at the end and ramps to it. ``insert <index> <value> <time>``
  puts points in before an index, ``delete <index> ...`` removes points, and
  ``set`` or ``setindex <index> <value> <time>`` changes one. Points count
  from 0. An edit made while the list plays takes effect at once: the ramp
  in progress keeps heading for the same point, wherever the edit moved it.
- ``bang`` restarts from the first point, reached over the ``bangdelta``
  time. ``jump <index> [time]``, ``jumpstart``, ``jumpend``, ``next``,
  ``prev`` and ``skip <points>`` move to a point and play on from there;
  the optional time is how long the move takes. ``stop`` holds the output.
- The right inlet sets the speed: 1 plays as written, 0.5 half as fast, 0
  holds, and a negative speed plays backward. Reversing mid-ramp turns back
  towards the point it came from. A signal there is read once per block.
- ``start <index>``, ``end <index>`` and ``bound <start> <end>`` limit
  playing to part of the list. At the end of that range, ``loopmode 0``
  stops, ``loopmode 1`` starts again from the other end, and ``loopmode 2``
  turns round. Each time it gets there the right outlet bangs.
- ``mode`` sets what a bang and a signal at the left inlet do. In mode 0 a
  signal is an index into the points (1.5 is halfway between points 1 and
  2), so a ``~phasor`` scaled to the number of points scans the list. In
  mode 1 a falling signal, such as a ``~phasor`` wrapping, restarts like a
  bang. In mode 2 a bang or a falling signal steps to the next point.
- The second outlet is the index of the point being played towards. The
  third answers ``dump`` with one ``index value time`` list per point.
- The arguments set the starting value, the ``loopmode`` and the ``mode``
  (``~zigzag 0 1``). They are saved with the patch; the points and other
  messages are not.
- The list holds up to 2048 points; a longer one is cut to that.

.. code-block:: text

   [.m 0 0 1 20 0.2 300] -> [~zigzag 0 1] -> [~*] <- [~saw 110]
                            a looping attack and decay; [.m append 0 400]
                            stretches it while it plays

.. patcher-object:: ~string

A string as a physical model: a wave runs up and down it, and loses a little at
each end. It sounds when something plays it, and rings until it has died out, so
it needs no envelope.

- A bang at the left inlet plucks the string, and a number plucks it at that
  velocity, from 0 to 1. ``pluck 0.5`` does the same, and ``strike 0.5`` strikes
  it with a hammer. Louder is also brighter. A pluck adds to what still rings.
  If more than one arrives before a block, only the last pluck and the last
  strike count.
- A signal at the left inlet plays the string too: it rings with whatever the
  signal has at its partials. A short burst of noise makes a pluck of your own.
- The middle inlet sets the frequency in Hz. Changes glide in a few milliseconds
  and do not click, so a ``~line`` or a slow ``~cycle`` makes a bend or a vibrato.
- The right inlet is a hand on the string: 0 lets it ring, 1 stops it, and values
  between them make it shorter and duller.
- ``decay <seconds>`` is the time in which the fundamental falls by 60 dB, and
  ``brightness <0-1>`` tells how long the high partials last beside it: at 0 only
  the fundamental rings on, and at 1 they all ring about as long.
- ``stiffness <0-1>`` stretches the partials upwards, as in thick steel strings.
  At 0 they are exact multiples of the fundamental.
- ``position <0-1>`` is where the string is played, as a part of its length: near
  0 it is thin and nasal, and at 0.5 it is hollow, without its even partials.
  ``hardness <0-1>`` goes from the flesh of a thumb to a hard plectrum. These two
  count from the next pluck or strike.
- ``detune <cents>`` lets the string also swing in a second direction, a little
  sharper. The tone then beats slowly, and dies quickly at first and slowly
  later. At 0 there is one direction, for half the work.
- ``clear`` silences the string at once.
- The arguments set the frequency and the decay (``~string 110 6``). They default
  to 220 and 4 and are saved with the patch. The messages are not.

.. code-block:: text

   [.metro 500] -> [~string 110 3] -> [~dac]
                a string that is plucked twice a second

   [.m brightness 0.8] -> [~string 196 8]
   [~cycle 5] -> [~* 2] -> [~+ 196] -> (inlet 2)
                a bright string with vibrato

.. patcher-object:: ~modal

Something that is struck, as a physical model: a bar, a bell, a plate, a skin or a
glass. It is a set of up to 64 resonances, the modes, and rings until they have
died out, so it needs no envelope. A signal can play through it as well, as a
string does through the body of a guitar.

- A bang at the left inlet strikes it, and a number strikes it at that velocity,
  from 0 to 1. ``strike 0.5`` does the same. Louder is also brighter. A strike adds
  to what still rings. If more than one arrives before a block, only the last one
  counts.
- A signal at the left inlet drives it. At the frequency of a mode it comes out as
  loud as that mode is, and softer between the modes. Mix in some of the signal
  itself for the part above the highest mode. A click or a short burst needs a lot
  more level than a tone, since it is over before the modes have built up: for a
  strike, use a bang.
- The middle inlet sets the frequency in Hz, which the ratios below multiply.
  Changes glide in a few milliseconds and do not click.
- The right inlet sets where it is struck or driven, from 0 to 1. On most tables
  that is from one end or edge to the other, with the middle at 0.5. On a bell and a
  glass 0 is the rim. A mode is not heard when it does not move at that place: a
  string that is struck in the middle has no even partials.
- ``table <name>`` chooses the modes:

  - ``string``: 1, 2, 3, 4 and so on.
  - ``bar``: a metal or wooden bar of one thickness, 1, 2.76, 5.40, 8.93.
  - ``marimba``: a bar that is tuned by cutting it away below, 1, 4, 10.
  - ``bell``: a church bell, 0.5, 1, 1.2, 1.5, 2, 3. The note it is called by is 1.
  - ``plate``: a rectangular plate, with many modes close together.
  - ``membrane``: a drum skin, 1, 1.59, 2.14, 2.30.
  - ``glass``: a wine glass, 1, 2.29, 4.26, 6.83.
  - ``box``: a wooden box with a hole, for a signal. Use a frequency near 100 and a
    decay near 0.3 for the size of a guitar.
  - ``own``: the modes that you set with ``mode``.

- ``mode <index> <ratio> <level> <decay>`` sets a mode of ``own``, from index 0 to 63.
  The level is from -1 to 1 and the decay multiplies that of the object. Without them
  they are 1. A mode that is not set is silent.
- ``structure <0-1>`` moves all modes on their way to the next table in the list, and
  from ``box`` and ``own`` to ``string``.
- ``decay <seconds>`` is the time in which the mode with ratio 1 falls by 60 dB.
  ``brightness <0-1>`` tells how long the high modes last beside it.
- ``hardness <0-1>`` is the mallet, from soft felt to metal. It counts from the next
  strike.
- ``damping <0-1>`` is a hand on it: 1 stops it.
- ``modes <1-64>`` limits the number of modes, from the lowest up. Fewer take less
  work.
- ``spread <0-1>`` puts the modes left and right in the two outlets. At 0 both are the
  same.
- ``clear`` silences it at once.
- The arguments set the table, the frequency and the decay (``~modal bell 440 6``).
  They default to ``bar``, 220 and 2 and are saved with the patch. The messages are
  not.

.. code-block:: text

   [.metro 700] -> [~modal marimba 262 1] -> [~dac]
                a marimba that repeats one note

   [~string 196 5] -> [~modal box 100 0.3] -> [~dac]
   [~string 196 5] -> [~* 0.3] -> [~dac]
                a string on a wooden body, with some of the string itself

.. patcher-object:: ~reed

A clarinet, as a physical model: a tube with a reed at one end and a bell at the
other. It sounds for as long as it is blown.

- The left inlet is the breath, from 0 to 1, as a signal or as a number. Nothing
  sounds below about 0.25. Above that, more breath is louder and brighter. A
  ``~line`` or an envelope makes notes of it, and a number is smoothed over a few
  milliseconds.
- The second inlet sets the frequency in Hz. When it changes while there is breath,
  the notes are slurred.
- The third inlet is how stiff the reed is, from 0 to 1. A stiff reed needs more
  breath and sounds darker.
- The right inlet is how far the lips leave the reed open, from 0 to 1. A more open
  reed needs more breath and sounds brighter.
- ``noise <0-1>`` is the noise of the breath. ``bell <0-1>`` is how bright the bell
  makes it.
- ``vibrato <cents> <Hz>`` moves the pitch up and down by that much, up to 100 cents
  and 12 Hz. Without a second number the rate stays as it was.
- ``clear`` silences it at once.
- The argument sets the frequency (``~reed 294``). It defaults to 220 and is saved
  with the patch. The messages are not.

.. code-block:: text

   [0.7 50( -> [~line] -> [~reed 294]
   [0 80(   -> [~line]
                the note starts in 50 ms and stops in 80 ms

   [~sine 5] -> [~* 0.1] -> [~+ 0.6] -> [~reed 294]
                a tremolo with the breath

.. patcher-object:: ~kick

A synthesized kick drum. The sine of its body starts high and falls to the pitch, and
a click marks the start.

- A bang at the left inlet hits it at full velocity, and a number hits it at that
  velocity, from 0 to 1. A softer hit is also darker and has less click. 0 does
  nothing. If more than one hit arrives before a block, only the last one counts.
- It ends by itself, so it needs no envelope. A new hit starts at once, and the last
  one fades out below it.
- The middle inlet sets the pitch after the drop, in Hz. The right inlet sets the
  decay: the seconds in which it falls by 60 dB.
- ``drop <0-60>`` is how many semitones higher the pitch starts, and ``drop_time
  <0.005-0.5>`` how many seconds it takes to come down.
- ``click <0-1>`` is the beater. ``drive <0-1>`` clips the body softly, which makes it
  fuller but not louder.
- ``dynamics <0-1>`` is how much darker a soft hit is. At 0 only the level changes.
- ``variation <0-1>`` makes each hit a little different in pitch, decay and level. It is
  0 by default.
- ``choke`` stops the sound in a few milliseconds.
- The arguments set the pitch and the decay (``~kick 45 0.8``). They default to 50 and
  0.5 and are saved with the patch. The messages are not.

.. code-block:: text

   [.metro 500] -> [~kick 45 0.6] -> [~dac]
                a kick on each beat at 120 BPM

.. patcher-object:: ~snare

A synthesized snare drum: two tones for the skin, and noise for the snares.

- A bang or a number at the left inlet hits it, as for ``~kick``. ``choke``,
  ``dynamics`` and ``variation`` work as they do there.
- The middle inlet sets the pitch of the skin in Hz, and the right inlet the decay of
  the skin in seconds.
- ``tone <0-1>`` goes from the low tone of the skin to the high one.
- ``snap <0-1>`` is how loud the snares are, and ``snap_decay <0.03-3>`` how many
  seconds they last. A softer hit has less of them.
- ``brightness <0-1>`` is the colour of the snares.
- The arguments set the pitch and the decay (``~snare 200 0.15``). They default to 185
  and 0.18 and are saved with the patch. The messages are not.

.. patcher-object:: ~tom

A synthesized tom. The pitch falls a little after the hit, and a second mode of the
skin and some noise of the stick are heard at the start.

- A bang or a number at the left inlet hits it, as for ``~kick``. ``choke``,
  ``dynamics`` and ``variation`` work as they do there.
- The middle inlet sets the pitch after the drop, in Hz, and the right inlet the decay
  in seconds.
- ``drop <0-24>`` is how many semitones higher the pitch starts. It takes a tenth of a
  second to come down.
- ``noise <0-1>`` is how loud the stick is.
- The arguments set the pitch and the decay (``~tom 90 0.8``). They default to 110 and
  0.6 and are saved with the patch. The messages are not.

.. patcher-object:: ~hat

A synthesized hi-hat: six square waves that are out of tune with each other, mixed with
noise, of which only the high part is heard.

- A bang or a number at the left inlet hits it, as for ``~kick``. ``dynamics`` and
  ``variation`` work as they do there.
- The middle inlet sets the pitch of the lowest square wave in Hz. It moves the colour
  of the metal. The right inlet sets the decay in seconds: about 0.08 for a closed hat,
  and 0.5 or more for an open one.
- ``choke`` stops it in a few milliseconds. Send it to an open hat when the closed one is
  hit.
- ``metal <0-1>`` goes from only noise to only the square waves.
- ``brightness <0-1>`` is how high the part is that is heard.
- The arguments set the pitch and the decay (``~hat 420 0.6``). They default to 420 and
  0.08 and are saved with the patch. The messages are not.

.. code-block:: text

   [.b] -> [~hat 420 0.08] -> [~dac]
   [.b] -> [choke( -> [~hat 420 0.8] -> [~dac]
                the closed hat stops the open one

.. patcher-object:: ~clap

A synthesized hand clap: a few bursts of noise close together, of which the last one
rings on.

- A bang or a number at the left inlet hits it, as for ``~kick``. ``choke``,
  ``dynamics`` and ``variation`` work as they do there.
- The middle inlet sets the middle of the band of noise that is heard, in Hz. The right
  inlet sets the decay of the last burst in seconds.
- ``bursts <1-8>`` is how many there are, from the next hit on. ``spread
  <0.002-0.04>`` is the time from one to the next, in seconds.
- The arguments set the pitch and the decay (``~clap 1300 0.2``). They default to 1100
  and 0.3 and are saved with the patch. The messages are not.

.. patcher-object:: ~sync

The output rises from 0 to 1 once per beat (a quarter note) and wraps, like a
``~phasor`` whose frequency is a tempo. The tempo comes from whichever source
spoke last:

- **A number.** A float, or ``bpm <x>``, sets it in beats per minute, held to
  1-1000. An int is not a tempo (see below), so send ``bpm 100`` rather than a
  plain ``100`` from a message box.
- **Tapping.** Each ``bang`` is a beat. Three taps whose two gaps agree within
  20 % set the tempo from their mean gap, and every further tap that agrees
  with the one before updates it. A gap longer than 2 seconds or shorter than
  a quarter of a second (outside 30-240 BPM) starts the count again.
- **A click track.** A signal at the inlet is read the same way, to the
  sample: a click is the signal rising to 0.1 or more (either polarity) after
  it was below, at least an eighth of a second after the click before.
- **MIDI beat clock.** An int is a MIDI byte, so ``.rtin`` connects straight
  in. 248 is a clock tick, ``ppq`` of them a beat (24 by default). The tempo
  is read from the last two beats of ticks, first after a sixteenth of a
  beat, and then follows the clock, ignoring changes under 0.1 % so the
  ramp does not wobble with the timing of the ticks. 250 (start) puts the ramp
  at 0 and holds it there until the next tick, which is the first beat; 251
  (continue) and 252 (stop) resume and halt it. Ticks that stop for more than
  2 seconds are forgotten, so a new clock is read on its own. Any other
  number is ignored.
- **A MIDI port.** With ``rtport`` set to a MIDI input port (counted from 0;
  ``.midiinfo`` lists them) the object reads that port's clock bytes itself,
  as if from a ``.rtin``. -1, the default, reads none.

Taps, clicks and ticks also say where the beat is. When the ramp is near it
(within a quarter of a beat for a tap or a click, a quarter of a tick for
MIDI) it speeds up or slows down slightly until it is on it again, so the
output never jumps; further off, it jumps there. Ticks without a 250 before
them lock to the nearest tick of the ramp.

- ``start`` restarts the ramp from 0, ``stop`` holds it where it is. It runs
  from the moment the object is made. While stopped, taps, clicks and ticks
  still set the tempo.
- ``offset <0-1>`` shifts the output by that much of a beat.
- The middle outlet reports, after each block: ``midi``, ``click`` and ``tap``
  when one or more of each arrived, then ``bpm <x>`` when the tempo changed.
  Send it into ``.route bpm`` for the number.
- The right outlet is a MIDI beat clock that follows the ramp, one byte at a
  time for a ``.midiout``: 248 ``ppq`` times a beat while running, and 250,
  251 or 252 when the ramp starts, continues or stops. ``midioffset <0-1>``
  shifts these ticks by that much of a beat, to make up for the latency of
  the device that follows them. ``ppq`` sets the ticks per beat both ways,
  1-192: 12 makes the clock out half as fast, 48 twice as fast.
- The arguments ``bpm``, ``offset``, ``midioffset``, ``ppq``, ``rtport`` and
  ``transport`` are saved with the patch (``~sync 100 0 0 24 -1``); the
  messages are not.

**Following a domain clock.** With ``transport`` naming a domain clock (one
made by a ``.transport``, a ``.setclock`` or the host), the ramp is that
clock's beat: it rises once per beat of the clock, bends with its tempo and
stands still while the clock is stopped. The tempo reported is the clock's,
and the MIDI clock out follows it as ever, with 252 when the clock stops and
251 when it moves again (a domain clock carries on from where it stopped, so
it continues rather than starts). Taps, MIDI bytes, a click track, a tempo,
``start`` and ``stop`` are ignored, since the clock decides all of them.
Without a clock of that name the ramp holds and nothing is sent.

.. code-block:: text

   [.rtin 0] -> [~sync] -> [~subdiv 2] -> [~techno]
                eighth-note steps locked to an external sequencer's clock

   [.transport main] <- start, stop, tempo 100
   [~sync 120 0 0 24 -1 main] (right outlet) -> [.midiout 0]
                send the patch's clock to a drum machine

   [.b] -> [~sync] -> [.route bpm] -> [.f]
           tap three times to set the tempo, and read it back
