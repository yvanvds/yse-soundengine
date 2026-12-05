.. Notes for the Dynamics category. Format: _data/patcher_notes/README.md.

.. patcher-object:: ~normalize

Scales a signal so that its loudest sample so far comes out at a target
amplitude: every sample is multiplied by the amplitude divided by the peak,
the largest absolute input value received so far. The peak only rises, so the
output never exceeds the amplitude, and a quiet passage after a loud one stays
quiet. Use it to match the level of analysis or control signals whose range is
not known in advance.

The amplitude goes into the right inlet, as a number or a signal read per
sample; the creation argument sets it (default 1) and is what is saved with
the patch. A negative amplitude inverts the signal.

The peak starts at 0.000001. A number in the left inlet sets it, and a louder
input sample raises it again. ``reset`` sets it back to 0.000001 and
``reset <peak>`` sets it to that value; both work in either inlet, also as
text through a receive. An input sample that is not a finite number gives 0
and leaves the peak alone. Unconnected, the left inlet reads 0.

.. code-block:: text

   [~adc] -> [~* 0.01] -> [~normalize 0.8]
   a quiet input brought up so its loudest moment so far is at 0.8

.. patcher-object:: ~limi

A brickwall peak limiter that looks ahead. The signal is delayed by the
lookahead, and the gain is worked out from the signal before the delay, so it
can come down gradually and reach what a peak needs by the time that peak
comes out. No output sample is louder than the threshold (then the postamp),
and there is no overshoot on a sudden peak. The cost is latency: the output is
``lookahead`` samples late.

The first two arguments are the number of channels (1-64, default 1), one
inlet and one outlet each, and the size of the delay line in samples (default
512), which is the longest lookahead the object can use. All channels share
one gain, taken from the loudest of them, so a peak on one channel turns the
others down by the same amount and the balance between them stays put.

After those, the settings as words and values, which are saved with the patch;
the same words sent as messages to the left inlet change them while it plays,
but are not saved:

- ``threshold <dB>``: the highest output level, default 0 (full scale).
- ``lookahead <samples>``: how far ahead the gain looks, default 100, at most
  the delay-line size. Changing it empties the delay line, so expect a short
  gap.
- ``release <ms>``: how long the gain takes to come back up after a peak,
  default 100.
- ``mode <0|1>``: the shape of the release: 0 a straight line, 1 (the
  default) a curve that slows as it gets close.
- ``preamp <dB>`` and ``postamp <dB>``: gain before and after the limiter,
  default 0. Raising the preamp drives the signal harder into the limiter.
- ``dcblock <0|1>``: remove DC offset before limiting, default 0.
- ``bypass <0|1>``: send the signal through unchanged, still delayed by the
  lookahead so switching does not jump in time.

``clear`` empties the delay line and lets the gain return to 1 at once. An
unconnected inlet reads the last number sent to it, else 0.

.. code-block:: text

   [~limi 2 512 threshold -1 lookahead 64 release 50]
   a stereo master limiter holding both channels under -1 dB, 64 samples late

.. patcher-object:: ~peaklim

A stereo peak limiter for the end of a master bus, with a gain-reduction
meter. It uses the same limiter as ``~limi``, with two linked channels and a
fixed lookahead of 64 samples, so the output is 64 samples late.

The settings are words and values, as arguments (saved with the patch) or as
messages to the left inlet (not saved):

- ``threshold <dB>``: the highest output level before the output gain, default
  0.
- ``ingain <dB>`` and ``outgain <dB>``: gain before and after the limiter,
  default 0.
- ``mode <0|1>``: the shape of the release (100 ms): 0 a straight line, 1 (the
  default) a curve.
- ``bypass <0|1>``: send the signal through unchanged, still delayed.
- ``meters <0|1>``: whether the right outlet reports, default 1.
- ``meterrate <ms>``: how often it reports, default 100; 0 reports every audio
  block.

The right outlet sends the deepest gain reduction since the last report, in
dB: 0 when nothing was limited, -6 when the signal was halved. ``meterdata``
asks for one report after the next block, even with the meters off. An
unconnected inlet reads the last number sent to it, else 0.

.. code-block:: text

   [~peaklim threshold -0.3 ingain 3] -> right outlet -> [.f]
   a louder master held under -0.3 dB, with the gain reduction shown in a number box

.. patcher-object:: ~comp

A stereo compressor. When the level goes over the threshold, the signal is
turned down: with a ratio of 4, a level 8 dB over the threshold comes out 2 dB
over it. Both channels share one gain, taken from the louder of them, so the
balance between them stays put. The attack sets how quickly the gain comes
down when the level rises, the release how quickly it comes back up. Without
a ``delay`` the output is not delayed, and a sudden peak can get through
before the gain has come down.

Connect a signal to the right inlet and the level is taken from it instead of
from the left and right signal: a kick drum there makes a bass line duck on
every hit. Unconnected, the compressor listens to its own input.

The settings are words and values, as arguments (saved with the patch) or as
messages to the left inlet (not saved):

- ``threshold <dB>``: the level above which the signal is compressed, default
  -18, from -60 to 0.
- ``ratio <n>``: how hard it is compressed, default 4, from 1 (not at all) to
  20.
- ``attack <ms>`` and ``release <ms>``: default 10 and 100, from 0.1 to 2000.
- ``makeup <dB>``: gain after compression, to bring the level back up,
  default 0, from -24 to 24.
- ``detector <0|1>``: how the level is measured: 0 (the default) the peak of
  every sample, 1 the average power over 10 ms, which is smoother and closer
  to how loud it sounds.
- ``mix <0-1>``: how much of the compressed signal comes out, default 1; lower
  values blend in the signal as it came in.
- ``bypass <0|1>``: send the signal through unchanged. The level is still
  followed, so switching back does not jump.
- ``range <dB>``: the most the signal is turned down, default 120 (no limit),
  from 0 to 120. With ``range 6`` a loud passage is never more than 6 dB
  quieter.
- ``smoothgain <ms>``: smooth the gain changes further, after the attack and
  release, default 0 (off), up to 1000.
- ``freezelevel <0|1>``: hold the gain where it is, default 0. The level is
  still followed, so switching back picks up from there.
- ``progressiverelease <0|1>``: let the gain come back up faster the more the
  signal was turned down: twice as fast at 6 dB, three times at 12, default 0.
- ``ngenabled <0|1>``: a noise gate, default 0. While the level stays under
  ``ngthreshold <dB>`` (default -60, from -96 to 0) the signal fades out over
  the release time, and it fades back in over the attack time.
- ``delay <ms>``: look ahead, default 0. The signal is delayed by this much
  while the level is taken from it undelayed, so the gain is already down
  when a peak comes out. The output is that much late; the delay is rounded
  to samples, at most 4096. Changing it empties the delay, so expect a short
  gap.
- ``sidechainfilterenabled <0|1>``: take the level from the signal with its
  lows cut, below ``sidechainfilterfreq <Hz>`` (default 100, from 10 to
  20000), default 0. A bass or kick drum then no longer pumps the rest of
  the mix. Only the level is filtered, not the signal that comes out.
- ``channelcoupling <0|1>``: 1 (the default) turns both channels down by the
  same amount; 0 gives each channel a gain of its own, so a loud left channel
  does not turn the right one down. With a sidechain, each channel then
  listens to the sidechain alone.
- ``meters <0|1>``: whether the rightmost outlet reports, default 1.
- ``meterrate <ms>``: how often it reports, default 100; 0 reports every audio
  block.

The rightmost outlet sends the deepest gain reduction since the last report,
in dB, read at the end of each audio block: 0 when nothing was compressed, -6
when the signal was halved. The noise gate counts as gain reduction too.
``meterdata`` asks for one report after the next block, even with the meters
off. An unconnected left or middle inlet reads the last number sent to it,
else 0.

.. code-block:: text

   [~comp threshold -24 ratio 6 attack 2 release 80 makeup 4]
   a bass line held in place, brought back up by 4 dB after compression

   [~comp threshold -20 ratio 10 attack 0.1 delay 2 sidechainfilterenabled 1]
   a mix held under control without the kick pumping it, 2 ms late

.. patcher-object:: ~multiband

A multiband compressor for a stereo signal, the kind used in mastering. The
signal is split into frequency bands, each band is compressed on its own, and
the bands are added back together. A loud bass then only turns the bass down,
and the cymbals above it keep their level. The first argument is the number
of bands, from 2 to 5 (default 4): ``~multiband 4`` and ``~multiband 5`` are
the usual choices.

The bands are split by crossovers that fall off at 18 dB per octave. Added
back together without compression, the bands give the input back at the same
level at every frequency; only the phase moves a little around each
crossover. The channels share one gain per band, so the balance between left
and right stays put, while the bands each have a gain of their own. There is
no lookahead and no latency.

The settings are words and values, after the band count as arguments (saved
with the patch) or as messages to the left inlet (not saved). A band word
sets every band, or only one when the band's number follows it:
``threshold -20`` sets them all, ``threshold2 -26`` only the second band from
the bottom.

- ``threshold <dB>``: the level above which a band is compressed, default
  -18, from -60 to 0.
- ``ratio <n>``: how hard, default 4, from 1 (not at all) to 20.
- ``attack <ms>`` and ``release <ms>``: default 10 and 100, from 0.1 to 2000.
- ``makeup <dB>``: gain after the compression, default 0, from -24 to 24.
- ``drive <dB>``: gain into the band's compressor, default 0, from -96 to 24.
  More drive is more compression.
- ``level <dB>``: the band's level in the mix, default 0, from -96 to 24.
- ``freq1`` to ``freq4 <Hz>``: the crossovers, from the bottom up. ``freq1``
  lies between bands 1 and 2. The defaults are 1000 for 2 bands; 300 and 3000
  for 3; 200, 1000 and 5000 for 4; 120, 500, 2000 and 8000 for 5.
- ``output <dB>``: gain on the sum of the bands, default 0.
- ``detector <0|1>``: how the level is measured: 0 (the default) the peak of
  every sample, 1 the average power over 10 ms.
- ``bypass <0|1>``: send the signal through unchanged. The bands are still
  followed, so switching back does not jump.
- ``meters <0|1>``: whether the meter outlets report, default 1.
- ``meterrate <ms>``: how often they report, default 100; 0 reports every
  audio block.

After the left and right outlets comes one outlet per band, from the bottom
up. Each sends its band's deepest gain reduction since the last report, in
dB, read at the end of each audio block: 0 when nothing was compressed.
``meterdata`` asks for one report after the next block, even with the meters
off. An unconnected inlet reads the last number sent to it, else 0.

.. code-block:: text

   [~multiband 5 threshold -24 ratio 3 ratio1 6 freq1 90 output 2]
   a mix held together, the lowest band held hardest, 2 dB louder overall

.. patcher-object:: ~gain

A mixer fader. The signal in the left inlet comes out multiplied by the gain
of a slider position, and when the position changes the gain moves to the new
value in a straight line over the interpolation time, 10 milliseconds unless
the first argument or the right inlet says otherwise (0 jumps), so moving the
fader does not click.

The slider has ``size`` steps, 158 by default: positions 0 to 157. Position 0
is silence. Above it the taper is logarithmic: the gain at position ``p`` is
``scale * inc ^ (p - size)``, so each step multiplies the gain by ``inc``.
With the defaults (``scale`` 7.94321, ``inc`` 1.071519) a step is 0.6 dB and
ten steps are 6 dB, position 128 is unity gain, position 1 is 76.2 dB below
unity, and the top position, 157, is 17.4 dB above unity. The arguments are
``interp``, ``size``, ``scale`` and ``inc``, in that order; the words
``interp``, ``size``, ``scale`` and ``inc`` followed by a number change them
while it plays, but are not saved. A position above a new, smaller size moves
down to the top of the slider.

A number in the left inlet sets the position (a fraction is dropped, and the
position is held to the slider) and sends it out the right outlet; a bang
sends it again. ``set <n>`` sets the position without sending it. The
position is not saved with the patch, so a fader starts at silence.

The engine keeps the slider; the host draws it. Its GUI value is two numbers,
the position and the size, and it can be written back: as a list
``<position> <size>``, which sets the size first and then the position as a
number would, or one number at a time, with ``set 0 <position>`` and
``set 1 <size>``. A host lets the user drag the fader by sending the position
to the left inlet; how it looks is up to the host.

.. code-block:: text

   [~adc] -> [~gain 20] -> [~dac]
   [.i 128] -> left inlet of [~gain 20]   the input at unity, faded in over 20 ms
