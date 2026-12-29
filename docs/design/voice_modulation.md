# Modulation, unison and inserts for every voice

Status: **a design, nothing of it is built.** The numbers come from a prototype that is not merged.
Tracking issue:
[#1592](https://github.com/yvanvds/yse-soundengine/issues/1592), epic
[#1463](https://github.com/yvanvds/yse-soundengine/issues/1463). It builds on the parameters of
[#1586](https://github.com/yvanvds/yse-soundengine/issues/1586). Mono modes and glide
([#1588](https://github.com/yvanvds/yse-soundengine/issues/1588)) and MPE
([#1591](https://github.com/yvanvds/yse-soundengine/issues/1591)) are used as they are.

An envelope on the filter, vibrato that fades in, velocity that makes a pluck brighter: each voice type now
has a few of these built in, or none. The same goes for a thick sound of several detuned copies, and for an
effect that belongs to one note. This document settles them once, for all voice types.

The idea in one paragraph: **the synth core does it, per note, and the voice only reads the result.** The
core has the envelopes, the LFOs and the routes. For each block it hands the voice a line for each
parameter that something moves. It also renders the copies of a note and runs its effects. All of it is
asked for per voice group; a group that does not ask sounds bit for bit as now and costs what it costs now.

A *note* below is one voice slot of the synth: what the allocator hands out, and what can be stolen.

## Decisions

| Question | Decision |
| --- | --- |
| Where a modulated value lives | In the note, in the core. The parameter keeps its one value for all voices |
| How a voice reads it | `modulated(parameter)`: nine points for this block, or null when nothing moves it |
| A voice type that knows nothing of this | Still gets pitch, level, position, unison and inserts |
| Rate | A point each 16 samples (0.33 ms at 48 kHz), straight lines between them. Not per sample |
| Which parameters are targets | Those the voice type marks; the matrix settings too. Never a choice such as a waveform |
| Sources | 4 envelopes, 4 LFOs, 4 random values, velocity, key, pressure, timbre, bend, any controller |
| One source scales another | Yes, each route has one optional `via` |
| Routes | 16 places per group. A route is one 64-bit atomic, so no lock. Changes fade over 10 ms |
| Envelopes | A new class: delay, attack, hold, decay, sustain, release, with curves; in seconds or beats |
| LFOs | A new class: eight shapes, delay, fade-in, start phase; per note or shared; in Hz or beats |
| `vaADSR`, `DSP::adsr`, `DSP::lfo` | Stay as they are, for what uses them now |
| Envelopes and LFO of the VA voice | Stay, with their parameters and their sound. The matrix comes on top |
| When a note ends | The voice type decides, as now. The matrix never ends a note or keeps one |
| Unison | Copies inside one note, not several voices from the allocator. Every voice type |
| Unison in VA and wavetable voices | They copy their oscillators instead of the whole voice: three to four times cheaper |
| Inserts | A chain per note, after the copies, before level and position. Cloned from the modules of the host |
| Tail of an insert | The note keeps its slot until the tail is silent, and is the first to be stolen |
| Patch voices | Pitch, level, position, unison, inserts. Inside the patch, cords do this already |
| Cost | 16 VA voices with 8 routes, 3 envelopes and 2 LFOs: 71 µs per block instead of 68.5 |

## How a voice gets its own value

### In the core

Three parts:

- **`SYNTH::modulation`**, one for each group: the settings of the envelopes and LFOs, the routes, and the
  LFOs that all notes share. The voices share it as they share a patch.
- **`SYNTH::modulator`**, one in each note: where its envelopes and LFOs are, its random values, and the
  points of this block. 1.1 KB in the prototype.
- **`dspVoice::modulated(parameter)`**, how a voice reads the points.

```cpp
// in process() of a voice type
const Flt* hertz = modulated(CUTOFF);           // the index in parameterList()
if (hertz == nullptr) {                         // nothing moves it: as before
  filter.setCutoff(settings->cutoff.load());
  // ... render the block
} else {
  for (int p = 0; p < MOD_STEPS; ++p) {         // 8 parts of 16 samples
    filter.setCutoff(hertz[p + 1]);             // hertz[p] is the start of this part
    // ... render 16 samples
  }
}
```

The points are final: the value of the parameter plus all its routes, in the unit of the parameter and
within its range. So an engine has one thing to read and nothing to add up. What an engine adds by itself
now, such as the key tracking and drift of the VA voice, it still adds, to either value.

The core computes the points just before `process()`, after it moved the glide. When the host moves a
parameter that has a route, the points draw a line from the old value to the new one.

**Rejected:**

- *A copy of the settings for each voice*, with the modulated values written into it. An engine would not
  have to change, but it would get one value per block, which is too slow (see [Rate](#rate)). All settings
  would be copied for each note and block, also the 40 that nothing moves.
- *A function that the engine calls for a value at a sample.* It hides the cost, and each engine would
  choose a rate of its own.
- *Modulation in each engine*, with shared classes. That is what there is now: each engine then has its own
  names, sources and limits, and a user's voice has none.

### Which parameters can move

An entry of `voiceParameters` gets two more properties, which the author of a voice type sets:

- **When it is heard:** *never moves* (the default, and always so for a choice), *at a note*, or *while a
  note sounds*. "At a note" is for a setting the engine reads at the start only, such as where a string is
  plucked. Velocity, key, random and controllers are useful there. The engine reads the first point.
- **Its scale:** linear or logarithmic. The amount of a route counts in the unit of a linear parameter and
  in octaves for a logarithmic one, such as a cutoff. That is how `filter_env_amount` counts now. A host can
  use the scale to draw its control.

The default is "never", so a type that does not mark its parameters is not offered as a target that does
nothing. The sum of all routes is added once and then clamped to the range; for a logarithmic parameter it
is `value * 2^sum`.

### Targets that every voice has

The core serves these itself:

| Target | Unit | What the core does |
| --- | --- | --- |
| `voice_pitch` | semitones | Adds it to the bend of the note |
| `voice_level` | gain, 0 to 2 | Scales the output, per sample, in the fader that the panner has already |
| `position_x`, `_y`, `_z` | units of the world | Adds it to the position of the note, or to what its handler makes of it |

Position is a target like any other, as [project_vision.md](../project_vision.md) asks. It moves once per
block; the panner smooths it as it does now.

**Pitch goes by the bend and not by `getFrequency()`.** The frequency is the pitch of the *note*: key
tracking and the choice of a sample follow it, and vibrato should not move those. A voice has two ways to
read it, and uses one of them:

- `getPitchBend(range)`, as now: one value for the block, which includes the matrix. All voices of the
  engine read it, and tutorial 07 teaches it. A voice of a user that does so has vibrato without a change,
  in steps of a block.
- `pitchPoints(range)`: the same at each point, for a pitch without steps. Null when nothing moves it.

Two built-in voices scale the wheel themselves on a channel without a bend range: FM and the sampler. They
add `pitchPoints(0)`, which leaves the wheel out. `voiceContext::pitchBend`, for position handlers, stays
the bend that is played, without the matrix.

### A user's `dspVoice` that knows nothing of this

| It has | It gets |
| --- | --- |
| Nothing but `process()` | `voice_level`, position, inserts, and unison without detune |
| `getPitchBend()` too | `voice_pitch` in steps of a block, detuned unison |
| A `parameterList()` without marks | The same. Its parameters are no targets |
| Marks and `modulated()` | Everything |

## Rate

Measured on the VA voice of the prototype. *Now* is what `vaVoice` does: one value per block, from the
start of the block. The others are straight lines between points. All are compared with a value for each
sample.

**A filter that opens 5 octaves in 5 ms**, and in 1 ms. The sound error is the difference from the sound
with a value per sample, over the first 20 ms, where 0 dB is as loud as the sound:

| Points | Largest error, 5 ms | Sound error, 5 ms | Largest error, 1 ms | Sound error, 1 ms |
| --- | --- | --- | --- | --- |
| each 8 samples | 0.00 octaves | -34 dB | 0.06 octaves | -26 dB |
| **each 16** | **0.01** | **-28 dB** | **0.24** | **-19 dB** |
| each 32 | 0.29 | -24 dB | 0.83 | -19 dB |
| each 64 | 0.25 | -16 dB | 1.5 | -12 dB |
| a line over the block | 0.46 | -11 dB | 1.3 | -12 dB |
| now | 2.7 | -13 dB | 5.0 | -12 dB |

**A pitch that drops 24 semitones in 20 ms**, as in a kick or a zap, and **vibrato** of half a semitone at
5.5 Hz on a sine of 1 kHz:

| Points | Largest error of the drop | Strongest false tone in the vibrato |
| --- | --- | --- |
| each 8 samples | 0.01 semitones | -138 dB |
| **each 16** | **0.02** | **-136 dB** |
| each 32 | 0.07 | -132 dB |
| each 64 | 0.27 | -116 dB |
| a line over the block | 1.2 | -98 dB |
| now | 11 | -60 dB |

So **16 samples**. It has both test cases of the issue: the 5 ms attack has its shape, and the pitch has no
steps. What 8 samples add is mostly an attack of 1 ms. At 32 the 5 ms attack is a third of an octave off.

The false tones were looked for below 2 kHz and more than 300 Hz from the sine; -139 dB is what the version
with a value per sample has there.

Between the points of a cutoff the ladder smooths by itself, over 1 ms. `DSP::analogFilter` takes a number to
its new value over a whole block, which is too slow here, but it also takes a signal. A signal drawn through
the nine points costs no more than a number, for each of its four models (4.0 to 6.7 µs per block both ways).

**A value per sample is not offered**, not even for some targets. It adds 31 to 45 µs for 16 voices where the
points add 2 to 4 (see [Cost](#cost)), and what needs it is not modulation of this kind. A filter or a pitch
that moves at audio rate is part of the engine: the operators of FM, one oscillator that modulates the other.
The engine does that per sample, and its *depth* is a parameter that the matrix can move.

An engine need not follow all points. The string, modal and reed voices smooth their settings themselves and
take the last one, as they take the value of a parameter now. The sampler shapes its sound each 32 samples
and takes every second one.

## Sources

| Source | Range | Notes |
| --- | --- | --- |
| `env1` .. `env4` | 0 to 1 | Per note |
| `lfo1` .. `lfo4` | -1 to 1 | Per note, or one for the whole group |
| `random1` .. `random4` | -1 to 1 | Drawn at the start of the note, each on its own |
| `velocity` | 0 to 1 | |
| `key` | octaves from middle C | Follows a glide. An amount of 1 on a cutoff tracks the key exactly |
| `pressure` | 0 to 1 | `getAftertouch()`: of the note where there is one, else of the channel |
| `timbre` | -1 to 1 | `getTimbre()`, with 0 at rest |
| `bend` | -1 to 1 | The wheel. It bends the pitch by itself; a route is for other targets |
| `controller 0` .. `controller 127` | 0 to 1 | The controller of the note's channel, such as 1 for the mod wheel |

- **Per note or shared:** all are per note, but an LFO can be set to shared. Then the group has one, which
  is computed once, and all notes move together. Controllers come from a channel, so they are as shared as
  the channel is; in an MPE zone pressure, timbre and bend are per note, by #1591.
- **`via`:** a route can have a second source, which its value is multiplied by. This is vibrato on the mod
  wheel, or an envelope that opens the filter further for a loud note. One is enough for these, and it
  keeps a route small. More factors, or an amount that is a target, would be a second matrix.
- **Smooth:** what does not move by itself (controllers, pressure and so on) is read once per block and goes
  to its new value in a line. A new note starts at the value.
- **Repeatable:** the random values come from a generator in each note with its own seed, as the noise of
  the voices does (#1515). So `YSE::RandomSeed()` and an offline render repeat them.

**Not a source:** *macros*, one control for several things. They belong to the host, which has the controls
and can send a controller. *The level of the sound* (an envelope follower): it needs the output of the voice,
which comes after its settings. A compressor as insert, or a patch, does what it is used for most.

## Envelopes and LFOs

Both are new classes that count in steps of 16 samples, for the matrix and for any voice type. They are not
wrappers around the ones there are: `DSP::adsr` and `DSP::lfo` compute each sample, and three and two of
them for 16 notes take 26 µs per block, against 1.9 µs for the whole matrix with all its routes.

### `DSP::modEnvelope`

Settings `envN_delay`, `_attack`, `_hold`, `_decay`, `_sustain`, `_release`, `_attack_curve`,
`_decay_curve`, `_release_curve` and `_time`.

- **Curves** go from -1 to 1, with 0 for a straight line. Each step is `y = a * y + b`, which is a line or an
  exponential. `exp` is only needed where a segment starts or a time changes. Default: a straight attack,
  and a decay and release that fall fast first.
- **Without delay and attack it starts at its top.** The first prototype rose in one step from 0, and a
  drop in pitch started 24 semitones too low.
- **A note that is released** goes to the release from where it is. **A restart** in a mono mode starts from
  the level it has, as the voice does. **Legato** goes on. After a steal it starts at 0; the voice is silent
  then.
- **Time** is in seconds or in beats of the clock.
- **It does not decide when the note ends**, and no route can keep a note alive. That stays with the voice
  type, since only that knows: a string rings, a sample ends, a patch says so. So the amplitude envelope
  stays in the engine too, where it is computed per sample.

### `DSP::modLfo`

Settings `lfoN_shape`, `_rate`, `_beats`, `_sync`, `_delay`, `_fade`, `_phase`, `_smooth` and `_shared`.

- **Shapes:** sine, triangle, saw up, saw down, square, pulse of a quarter, random in steps, and random that
  glides.
- **No clicks from jumps.** A jump of a saw, square or random is spread over 2 ms, or longer with `smooth`.
  When the level of a 100 Hz tone jumps by half, what is new above 1 kHz is at -20 dB if it takes one step
  of 16 samples, -38 dB in 2 ms and -52 dB in 10 ms.
- **Up to 50 Hz**, as the LFO of the VA voice. The straight lines are then at most -57 dB off for a sine; at
  200 Hz that would be -33 dB. Faster is audio rate, and belongs in the engine.
- **Delay and fade-in** count from the note-on. A shared LFO has no note, so it ignores them; its start phase
  is a fixed shift.
- **A change of the rate** never makes the phase jump: the phase is added up.

### In time with a clock

`modulation::clock(name)` names a domain clock ([clocks_and_clips.md](clocks_and_clips.md)), one for each
group. The name is looked up outside the audio thread. The patcher has a class for just this, `clockBridge`,
which also finds a clock that is made later.

| | Shared LFO | LFO of a note | Envelope |
| --- | --- | --- | --- |
| Phase or place | The beat of the clock, divided by the length of a cycle | Beats since the note-on | Beats since the segment began |
| The tempo changes, also gradually | Stays exactly on the beat | Follows at once | Follows at once |
| Tempo 0 | Stands still | Stands still | Stands still |
| The host names another clock | Goes to its beat, over 2 ms | Goes on | Goes on |
| Negative tempo | Runs backward | Runs backward | Stands still |
| No such clock | Stands still | Stands still | Stands still |

They read where the clock was at the start and the end of the block and divide that over the 8 steps, so
they follow a tempo ramp from block to block. An envelope that stands still in its release does not keep
the note sounding, since it cannot.

### What becomes of what there is

| Now | Then |
| --- | --- |
| `vaADSR` | Stays, for amplitude and the fixed filter envelope of the VA voice |
| `DSP::adsr` | Stays: it is `~adsr`, with a signal as output |
| `DSP::lfo` | Stays, for `dspObject` and the VA voice |
| Filter envelope, LFO and their amounts in `vaVoice` | Stay. The matrix moves the value they work on, so `filter_cutoff` with a route and `filter_env_amount` add up. Without routes the voice is bit for bit the same, and so are saved patches |
| The fixed second envelope and LFO of `wavetableVoice` (#1598) | Replaced by a matrix of its own, with those routes already in it, if that comes before the first release with that voice. Otherwise they stay, as in the VA voice |
| Envelopes and LFOs in an SFZ file | Stay. They are part of the instrument |
| Engines still to come (#1462, #1464) | An amplitude envelope of their own; for the rest, marks and `modulated()` |

The VA voice then has two ways to do one thing. That is the price of not changing a patch. Its page in the
documentation says that the matrix is the one to use for something new.

A voice type can bring its own matrix, with routes that belong to its sound: its `modulation()` returns one
that its clones share, as `parameterList()` does. The default is null.

## Routes

A route is `{source, via, target, amount}`, in 64 bits: 8 for the source and 8 for the via, which is room
for the 128 controllers and all others in one numbering, 16 for the target and 32 for the amount. A group has
16 places for them, each a `std::atomic` of 8 bytes.

- **A change is one store**, from any thread. It is never half done, and there is nothing to allocate, lock
  or free. The audio thread looks at the 16 words once per block and group. When one is different it makes
  its list of what to compute.
- **Without a click:** an amount goes to its new value in 10 ms, once for the group. A place that gets
  another source or target first fades out its old route and then fades in the new one. Taking a route away
  is an amount of 0.
- **Only what a route uses is computed.** An envelope that nothing uses costs nothing. When a route starts to
  use one in the middle of a note, it starts then, as if the note did.
- **A whole preset** is up to 16 stores and not one step. A note that starts in between has the mix of old
  and new for a block, and then fades as above. A host that wants it cleaner sets the preset between notes.
- **Order does not matter**, since routes to one target add up.

16 places are twice what the issue takes as its example. The prototype without routes looks at all 16 too,
and that cannot be measured. Raising the number later changes no interface.

**The settings of the matrix are targets too**, such as `lfo1_rate` and `env2_decay`. They are read at the
end of a block and work in the next, 2.7 ms later, so two LFOs that move each other cannot lock up. A route
to a setting of a shared LFO does nothing, since that has no note.

**Rejected:** a list that is swapped with a pointer, as a patcher does with its graph. It has no limit, but
each move of a slider would allocate, and the old list has to be freed when no block reads it any more.

### How the host asks for it

```cpp
synth.addVoices(va, 16, 0);
auto mod = synth.modulate(0);                       // before the synth gets a sound
mod->route(0, {"env1", "filter_cutoff", 3.f, "velocity"}); // three octaves at full velocity
mod->route(1, {"lfo1", "voice_pitch", 0.3f, "controller 1"});
synth.parameterList(0)->set("env1_attack", 0.005f);
```

`modulate(group)` appends the settings of the matrix and the common targets to the parameters of the group,
after those of the voice, which keep their index. So everything that knows parameters knows these: the C API,
`synth.<name>.param.lfo1_rate` on the bus, `render-voice`. A group that does not ask has the list it has now.
It must be called before the synth is attached, because the memory of each note is made with its voices.
`envN_`, `lfoN_`, `voice_`, `position_` and `unison_` become reserved at the start of a name; no built-in
voice uses them. When a patch has a parameter with the same full name, that one is found first.

## Unison

### Copies inside a note

A note has up to `most` copies of its voice, which play together. `synth.unison(group, most)`, before the
synth is attached, makes them: from 2 to 8. Then there are three parameters:

- `unison_voices`, 1 to `most`: how many play, from the next note on.
- `unison_detune`, in cents: from the lowest copy to the highest. The others are spread evenly between them.
- `unison_spread`, 0 to 1: how far they stand to the left and right. Neighbours in pitch take opposite sides,
  so the image is not low on one side and high on the other.

The other way is to let the allocator start several voices for each note. Compared:

| | Copies in a note (chosen) | Several voices per note |
| --- | --- | --- |
| Polyphony | Counts notes. 16 is 16 notes | 16 voices are 2 notes of 8 |
| Stealing | A note goes as a whole, with its 5 ms fade | Can take 3 of the 8 copies, and the note gets thinner |
| Mono modes, glide, legato | One line, no change to #1588 | A line has to move a set of voices together |
| Envelopes, LFOs, random | One set for the note, computed once | One for each copy, or a link between slots |
| Position | One panner and handler | One for each copy |
| Inserts | One chain | One for each copy |
| Copies at different places in the room | No | Yes |

Only the last speaks for the allocator, and a host that wants it can play several notes with a position each.

The steal order, `voices` and the size of the group keep their meaning. `dspVoice::place()` numbers the
copies through the group, so each has its own noise and its own drift.

### Level, phase and pitch

- **Level:** each copy is scaled by `1 / sqrt(copies)`.
- **Phase:** the first copy starts as a single voice does. The others start their oscillators at a random
  phase; a new `dspVoice::copy()` tells a voice which one it is. This matters: seven saws of 20 cents, scaled
  like this, start 7.1 dB louder than one saw when they start together (over the first 100 ms, with a peak of
  8.4 dB), and 0.5 dB louder with random phases (a peak of 3.2 dB).
- **Pitch:** the detune is added to `getPitchBend()` and `pitchPoints()`, per copy. A type that ignores the
  bend plays its copies in tune.
- The copies share the modulator of the note, so they move together.

### Outputs

With a spread above 0 the note has two outputs, around its position as in
[Voices with two channels](per_note_positioning.md#voices-with-two-channels). A copy at `p`, from -1 to 1,
gets the balance the sampler uses: left times `min(1, 1 - p)` and right times `min(1, 1 + p)`. For a voice
with one output both sides start from that; for one with two, its own left and right do, so it keeps its
image. A copy in the middle sounds like the voice without unison. The copies of a voice with three or more
outputs are not spread.

### It works for every type, at a price

| Voice | Memory of a copy | What to know |
| --- | --- | --- |
| Sine, VA, FM, modal, reed | 3 to 43 KB | |
| String | 79 KB | Each copy is plucked with its own noise, so it sounds like more strings |
| Sampler | 8 KB, the sample is shared | All copies start at the start of the sample, so the attack can be up to 8.5 dB louder with 7 copies. A streamed file is read once for each |
| Patch | 165 to 485 KB | A copy is a whole patch. Phases are what the patch makes of them |

Time is that of the voice, times the copies. 16 notes of the VA voice, in µs per block (the best round; the
prototype with its own oscillators has no fixed envelope or LFO, which makes it a little cheaper):

| Copies | Whole voices | Own oscillators, one output | Own oscillators, two outputs |
| --- | --- | --- | --- |
| 1 | 71 | 62 | 87 |
| 2 | 143 | 60 | 94 |
| 4 | 286 | 61 | 114 |
| 7 | 506 (19 % of the block) | 108 | 124 |
| 7, with 3 oscillators each | 510 | 160 | 187 |

**The filter is what a VA voice costs**, not its oscillators: a voice with three saws takes as long as one
with one. So copying the oscillators, and filtering their sum, is three to four times cheaper. That is also
how wavetable synths do it. The voice needs one filter for each output.

So **a type may make the copies itself**. `rendersUnison(most)`, asked on the setup thread, says so; the core
then makes no copies, and gives the voice the number, the detune and the two gains of each. The VA voice and
the wavetable voice do this. The host sees the same three parameters. The difference in sound: a filter with
drive works on the sum and not on each copy, as in any synth with one filter.

## Inserts inside a voice

A chain of `dspObject`s for each note. `synth.insert(group, module)` takes the head of a chain that the host
built with `link()`, as `setDSP` does.

### Where it stands

```
copies of the voice -> their sum -> inserts -> voice_level -> panner
```

- **After the copies:** one chain for the note, and distortion of all copies together, which is the sound one
  expects of it. An effect for each copy belongs in the voice.
- **Before the level:** a tremolo on `voice_level` then does not change how hard the chain is driven. The
  envelope of the voice itself does, since that is part of its output. A `voice_level` that an envelope
  closes also closes the tail.
- The chain has one channel, or two when the voice has two or the copies are spread.
- The insert on the sound of the synth stays what it is: one, for all notes together.

### One module becomes many

The host makes a module and keeps it. The core makes a clone for each note, on the setup thread. For that
`dspObject` gets three functions, next to `prepare()`, which it has:

| Function | Thread | What it does |
| --- | --- | --- |
| `clone()` | setup | A module with a state of its own that **shares the settings** of the original. Null, the default, means it cannot |
| `prepare(channels)` | setup | Everything `process()` needs: `create()`, buffers, tables |
| `clear()` | audio | Silence in the state, for the next note |
| `silence()` | audio | How long it can be silent and still have something to say; for a delay, its longest time |

- **Sharing the settings** is what the voices do with their patch. The setters a host already has, in C++ and
  in C, then reach all notes. The settings move from the module to an object it shares. `parametricEQ` has
  one flag for "something changed", which the first clone would clear for the others; it needs a counter.
- **`prepare()` is there because modules set themselves up in their first `process()`**, on the audio
  thread: up to 65 allocations, and 5.3 ms for the tables of a `sweepFilter`, twice the length of a block.
  The engine calls it now for an insert on a sound or channel
  ([#1632](https://github.com/yvanvds/yse-soundengine/issues/1632)); the core has to do so for each clone.
- **`clear()` must be quick.** To zero the line of a stereo delay takes 57 µs, and up to 295. So a delay does
  not: it counts what was written since the clear, and before that it reads silence.
- **Another chain while notes sound:** new clones are made in the background, and a note takes them when it
  starts, as a patch voice does with an edited patch. Switching a module off is its `bypass`.

### Which modules

Per note, at 48 kHz, for one channel; the memory is that after the first block:

| Module | KB | µs per block | |
| --- | --- | --- | --- |
| `lowPassFilter`, `highPassFilter`, `bandPassFilter` | 3 | 0.4 to 0.9 | yes |
| `parametricEQ` | 2 | 2.0 | yes |
| `ringModulator`, `difference` | 3 | 0.5 | yes |
| `phaser` | 7 | 4.0 | yes |
| `chorus` | 12 | 2.3 | yes |
| `compressor` | 20 | 5.1 | yes, but it costs more than a VA voice |
| saturation (#1589) | | | yes. Its delay is the same for all notes of the group |
| `sweepFilter` | 5 | 1.9 | yes. The 192 KB of its table is shared (#1632) |
| `basicDelay`, `lowPassDelay`, `highPassDelay` (not measured), `feedbackDelay` | 1600 | 0.3 to 1.8 | yes, with care: 16 notes in stereo are 50 MB |
| `granulator` | 960 | | no: it records the past, and a note has none |
| `plateReverb`, `morphingReverb` | 168, 2380 | 12, 6 | no: a reverb for each note is what #1466 is for |
| `underWater` | 3 | | no: it follows the listener |
| `patcherInsert` | | | no: it borrows one patcher. Use a patch voice |
| One of a user | | | when it has a `clone()` |

`insert()` with a chain that has a module without `clone()` does nothing and says so.

**Their settings are no targets of the matrix.** A module has no list of parameters, only functions of its
own. A list for modules, like that of voices, would solve it and would help hosts too. That is a design of its
own; the matrix would take it as it is, since a target is an entry in a list.

### The tail

A note with inserts is not over when its voice is. It keeps its slot, the voice is no longer called, and the
chain gets silence. The slot is free when the output has been below -90 dBFS for 100 ms plus the `silence()`
of the chain. Without that last part a delay of a second would be cut off between two echoes. After 30 s it
fades out in any case, the limit that patch voices have.

- A tail is **stolen first**, before a note that is released, with the 5 ms fade. Then `clear()`.
- A tail still counts as a voice. The `feedbackDelay` at its defaults rings for 3.8 s, so 16 voices are soon
  all in use, and new notes cut old echoes. The document says so, and advises such an effect on the channel.
- LFOs and the position handler go on during a tail, so an echo moves with its note.
- In a mono mode there is one chain for the line, and a new note plays into the tail of the last. A restart
  does not clear it.

**Rejected:** a pool of tails apart from the voices. A tail could then outlive its slot, but it needs its own
panner, handler, modulator and limits: a second allocator.

## Patch voices

| | In `patcherVoice` | Why |
| --- | --- | --- |
| Routes to parameters of the patch | No | `.param` is one value for all copies, by #1495. In a patch, cords are the matrix: `~adsr`, `~lfo`, `.voice` and `.voicectl` go to anything, also per sample |
| `voice_pitch` | Yes | In the bend outlet of `.voice`, once per block, as the bend now |
| `voice_level`, position | Yes | Position is useful: a patch cannot move its own note |
| Unison | Yes | A patch can also do it inside with `~poly`, which costs less memory |
| Inserts | Yes | A patch can have them inside too; `patcherInsert` stays for sounds and channels |

So an instrument host shows the same controls for a patch as for each other voice, and what is special to
the patch stays in the patch.

## C API

All in `yse_synth.h`. Functions return a `YseStatus`, and text is `snprintf`-style, as there.

| Function | |
| --- | --- |
| `yse_synth_modulate(h, group)` | Before the attach. From then on the parameter functions list the settings |
| `yse_synth_unison(h, group, most)` | Before the attach |
| `yse_synth_set_insert(h, group, head)` | Any time. NULL takes it away |
| `yse_synth_get_parameter_scale(h, group, index, ...)` | Linear or logarithmic |
| `yse_synth_get_parameter_moves(h, group, index, ...)` | Never, at a note, while a note sounds |
| `yse_synth_get_source_count()`, `_get_source_name(...)`, `_get_source_range(...)` | For a menu; the controllers are one entry with a number |
| `yse_synth_get_route_count(h, group)` | The number of places |
| `yse_synth_set_route(h, group, place, source, via, target, amount)` | All by name. `via` may be NULL |
| `yse_synth_set_route_amount(h, group, place, amount)` | For a slider |
| `yse_synth_get_route(h, group, place, ...)`, `yse_synth_clear_route(h, group, place)` | |
| `yse_synth_set_modulation_clock(h, group, name)` | |
| `yse_synth_draw_envelope(h, group, envelope, held, points, count)` | The curve as the engine plays it, so that a host does not copy the formula |
| `yse_synth_get_modulated(h, group, name, value)` | Where a parameter or source is now, for the newest note |

**Showing movement without a callback:** the audio thread stores the last point of each target and source of
the newest note once per block, in atomics. The host asks when it draws. Two values can be of two blocks; for
a moving knob that does not matter. Without a note it is the value of the parameter.

**On the bus** `synth.<name>.route.<place>` takes a number, the amount. Making a route is not on the bus.

**Saving:** parameters and routes by name are all there is to a sound, next to what the voice type itself
loads. The engine does not write a preset file.

## Cost

A prototype outside the tree: a copy of `vaVoice` that reads points, and the matrix, linked with the
objects of the bench build (Release, gcc). It leaves out the fade of a changed route, clocks and shared
LFOs, and it computes `voice_level` but does not apply it: in the engine that goes in a fader that runs
anyway. AMD Ryzen AI 9 HX 370, 48 kHz, blocks of 128 samples (2667 µs), one thread on one fast core.
Another build ran on the machine at the same time, with a load of 10 to 23 on 24 threads, so all variants
ran in turn, 40 rounds of 200 blocks. The best of the rounds says what the code costs, the median what was
left. The table is one of five runs. In all five the matrix with points each 16 samples added 2.2 to 2.6 µs
to the best time, for one saw.

Eight routes from three envelopes, two LFOs, velocity, key, random and the mod wheel. The 4 targets are
cutoff, pitch, pulse width and level, with up to three routes to one. **16 voices with one saw, µs per
block:**

| | Best | Median |
| --- | --- | --- |
| `vaVoice` as it is | 68.5 | 72.6 |
| The prototype without routes | 68.1 | 72.1 |
| **8 routes to 4 targets, points each 16 samples** | **70.7** | **75.5** |
| 8 routes to 8 targets, each 16 | 70.9 | 75.2 |
| 8 routes to 4 targets, each 8 | 73.0 | 76.6 |
| each 32 | 69.9 | 74.1 |
| each 64 | 69.2 | 73.5 |
| each 128 | 68.6 | 73.4 |
| every sample | 102 | 110 |
| Only the matrix, each 16 | 1.9 | 2.0 |
| Only the matrix, every sample | 20 | 22 |
| Three `DSP::adsr` and two `DSP::lfo` per voice, without any route | 26 | 28 |

- **The matrix adds 2 to 4 µs to 16 VA voices**, 3 to 5 %. About 2 of that is the matrix, 0.12 µs for each
  note. The rest is the voice that follows it.
- With three saws the runs differ more: four of the five added 3 to 6 µs, and one nothing.
- Without routes it costs nothing that can be measured.
- For a cheap voice it weighs more. The matrix alone is the same for each type.
- Per note 1.1 KB, per group 0.6 KB.
- Not measured: a phone. The matrix and the voice are the same kind of code, so the ratio should hold.

The costs of unison and inserts are in their sections.

## Limits

| Limit | What would take it further |
| --- | --- |
| Nothing in the matrix is faster than 0.33 ms or 50 Hz | The engine itself, as in FM. Its depth is a target |
| An attack of 1 ms is a quarter of an octave off at worst | Points each 8 samples: one constant, 2 µs more |
| 4 envelopes, 4 LFOs, 16 routes per group | Constants |
| The copies of a note share its modulation | A source "which copy", with points for each copy |
| The copies of a note have one position | Several notes, each with its own |
| Copies of a sample start together | A start a few ms apart, in the sampler |
| Parameters of a patch and of an insert are no targets | A `.param` value per copy; a list of parameters for modules |
| The matrix cannot shape the end of a note | An engine that takes its amplitude from an envelope of the matrix |
| `modulate()` and `unison()` only before the attach | The same as for the number of voices: make the synth again |

## For the maintainer to judge

Matters of taste. Each has a default here and none changes the design:

- How far the default curves of decay and release bend (0.6 in the prototype).
- The 10 ms of a route that changes and the 2 ms of an LFO that jumps.
- Unison defaults: 15 cents and a spread of 0.5.
- Names: `voice_level` or `level`, `via` or `scale`.

## The work, in order

Each part is one issue. They are **not filed yet**: the design is read first. 1 and 2 stand on their own, and
so does 7. After 3 the others can go side by side, except where it says so.

### 1. `DSP::modEnvelope` and `DSP::modLfo`

- **Result:** both classes, in seconds and Hz, in steps of 16 samples, without a synth.
- **Test:** the length of each segment within a step, at 44.1, 48 and 96 kHz. The value at the end of each.
  Curve 0 is a line. No delay and attack starts at 1. A release from every segment, and a restart, without a
  jump. A new time in the middle of a segment. Each LFO shape at given phases, its mean, a jump that takes
  2 ms, a rate that changes without a jump, the same random values for the same seed. A benchmark next to
  `DSP::adsr` and `DSP::lfo`.
- **Files:** new `YseEngine/dsp/generators/modEnvelope.*` and `modLfo.*`, `Tests/dsp/`, `Bench/dsp/`,
  `PROJECT_OVERVIEW.md`.

### 2. Parameters say how they move

- **Result:** the scale and "when it is heard" in `voiceParameter`, set for all built-in types; both in the C
  API.
- **Test:** each type lists what it should. No choice moves. A parameter with a logarithmic scale has a
  minimum above 0. A user's list compiles as before and moves nothing. C API tests.
- **Files:** `YseEngine/synth/voiceParameters.*`, the entries in `vaVoice.cpp`, `stringVoice.cpp`,
  `modalVoice.cpp`, `reedVoice.cpp` (and `wavetableVoice.cpp`), `YseEngine/c_api/yse_synth.cpp` and its
  header, `Tests/synth/`.

### 3. The matrix in the synth core

- **Result:** `synth.modulate()`, `modulation`, `modulator`, all sources, routes with `via`, the common
  targets, `modulated()` and `pitchPoints()`, the bus address of a route.
- **Test:** with a voice of the test that records what it reads. Each source to each common target. Amounts
  in units and octaves, clamped once. A route that is added, changed and taken away while a note sounds: no
  step larger than its fade allows. Two threads that write routes while a third renders (TSan). A steal, a
  legato note, a restart and a glide. MPE: two notes with their own pressure. A user's voice that only reads
  `getPitchBend()` bends. A synth without `modulate()` renders bit for bit as before, for each type. No
  allocation on the audio thread.
- **Files:** new `YseEngine/synth/modulation.*` and `modulator.*`; `dspVoice.hpp`, `synthInterface.*`,
  `synthImplementation.*`; `Tests/synth/`; `docs/design/live_coding_dsl.md` and `synth_core.md`.

### 4. The VA voice follows the matrix

- **Result:** `vaVoice` reads points for pitch, cutoff, resonance, drive, levels, widths, wavetable position
  and gain, for all filter models.
- **Test:** the numbers under [Rate](#rate): the 5 ms attack within 0.02 octaves at the points, no false tone
  above -90 dB in the vibrato. Bit for bit the same without routes. Fixed envelope and route together add up.
  `BM_VaVoice_Matrix`: 16 voices with 8 routes within 8 % of 16 without.
- **Files:** `YseEngine/synth/vaVoice.*`, `Tests/synth/`, `Bench/dsp/bench_va_voice.cpp`,
  `tools/render_voice/`.

### 5. The other voices follow the matrix

- **Result:** sine, FM and sampler read `pitchPoints()`; string, modal and reed take the last point of their
  marked parameters. The fixed second envelope and LFO of `wavetableVoice` become routes in a matrix of its
  own, if no release has it yet.
- **Test:** vibrato on each type, measured as in 4. FM and sampler with and without a bend range. Velocity to
  where a string is plucked. The presets of `render-voice wavetable` sound as before.
- **Files:** `YseEngine/synth/{sineVoice,samplerVoice,stringVoice,modalVoice,reedVoice,wavetableVoice}.*`,
  `YseEngine/dsp/fm/fmVoice.*`, `Tests/synth/`.

### 6. In time with a clock

- **Result:** `modulation::clock()`, and envelopes and LFOs in beats.
- **Test:** each cell of the table under [In time with a clock](#in-time-with-a-clock). A shared LFO after
  1000 beats with tempo ramps is on the beat to the sample. A clock that is made after the synth, and one that
  is destroyed.
- **Files:** `YseEngine/synth/modulation.*` and `modulator.*`, `modEnvelope.*`, `modLfo.*`, `Tests/synth/`.
  `clockBridge` is used as it is.

### 7. Modules that can be cloned

- **Result:** `clone()`, `clear()` and `silence()` in `dspObject`, for all modules with "yes" in the table.
  `prepare()` is there since #1632.
- **Test:** for each module: a clone in the same state gives the same sound. A setting on the original reaches
  the clone, also the EQ, with two clones. `process()` after `prepare()` never allocates. After `clear()` the
  output is that of a new module. The time of `clear()` is in the benchmarks.
- **Files:** `YseEngine/dsp/dspObject.*`, `YseEngine/dsp/modules/**`, `YseEngine/dsp/delay.*`, `Tests/dsp/`.

### 8. Inserts for each note

After 7. It does not need 3, except for the order with `voice_level`.

- **Result:** `synth.insert()`, tails, the new order of stealing, another chain while notes sound, and
  `yse_synth_set_insert`.
- **Test:** two notes through a distortion have no tones of the difference between them, which one insert on
  the sound does have. A delay of 1 s plays its echoes to the end. Tails are stolen first and without a click.
  A new note hears nothing of the note before. A chain that cannot be cloned is refused. No allocation on the
  audio thread, also when the chain changes.
- **Files:** `YseEngine/synth/synthImplementation.*`, `synthInterface.*`, `YseEngine/c_api/yse_synth.cpp` and
  its header, `Tests/synth/`.

### 9. Unison in the synth core

After 3, for the pitch.

- **Result:** `synth.unison()` and its parameters, for each voice type, and `yse_synth_unison`.
- **Test:** the copies have the pitch and the side they should. One copy is bit for bit the voice without
  unison, in the middle. The level at the start stays within 4 dB of one voice with 7 saws. Stealing, mono
  modes, glide and polyphony count notes. A voice with two outputs keeps its image. The position is the same
  as without. Patches and streamed samples too.
- **Files:** `YseEngine/synth/synthImplementation.*`, `synthInterface.*`, `dspVoice.hpp`, `vaVoice.cpp` for
  the start phase, `YseEngine/c_api/`, `Tests/synth/`, `Bench/dsp/`.

### 10. Unison in the oscillators

After 4 and 9.

- **Result:** `rendersUnison()`, and the VA and wavetable voices that use it. Each copy keeps its own drift.
- **Test:** without drive in the filter the spectrum is that of the whole copies, within 0.5 dB. 16 notes with
  7 copies take at most 40 % of the time of whole copies. Everything of 9 for these two types.
- **Files:** `YseEngine/synth/dspVoice.hpp`, `vaVoice.*`, `wavetableVoice.*`, `synthImplementation.*`,
  `Tests/synth/`, `Bench/dsp/`.

### 11. The rest of the C API

After 3 and 6.

- **Result:** sources, routes, clock, drawing an envelope, and where a parameter is now.
- **Test:** each function with good and bad arguments and NULL. A preset that is read back by name and set on
  a second synth renders the same. Reading values while the audio thread writes them (TSan).
- **Files:** `YseEngine/c_api/`, `YseEngine/synth/modulation.*`, `Tests/synth/`.

### 12. Documentation and sounds to judge

Last.

- **Result:** a tutorial, the synth and C API pages, tutorial 07 with `modulated()`, and `render-voice` with
  routes, unison and inserts. Sounds for the maintainer: a bass with a fast filter, a wide pad, a lead with
  vibrato on the wheel, a string with a distortion for each note.
- **Test:** `python yse.py docs`; the sounds are for listening.
- **Files:** `documentation/`, `tools/render_voice/`.

**Not in this epic:** macros, presets as files, arpeggiators and other changes to the notes, a reverb for each
note (#1466), matrix targets inside a patch or an insert, and modulation at audio rate outside an engine.
