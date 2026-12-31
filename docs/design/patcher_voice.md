# Patches as instruments: `SYNTH::patcherVoice`

Status: **the voice is built** (#1479), follows edits (#1480), is in the C API (#1481) and has
benchmarks (#1482).
Tracking issue:
[#1478](https://github.com/yvanvds/yse-soundengine/issues/1478), epic
[#1461](https://github.com/yvanvds/yse-soundengine/issues/1461). Built in
[#1479](https://github.com/yvanvds/yse-soundengine/issues/1479) (the voice),
[#1480](https://github.com/yvanvds/yse-soundengine/issues/1480) (edits),
[#1495](https://github.com/yvanvds/yse-soundengine/issues/1495) (parameters),
[#1481](https://github.com/yvanvds/yse-soundengine/issues/1481) (C API) and
[#1482](https://github.com/yvanvds/yse-soundengine/issues/1482) (benchmarks).

A patch can be a source or an insert, but no clip or keyboard can play it. `~poly` gives a patch
voices, but adds them up inside the patch, so its notes cannot have a place of their own. Here a
patch becomes the sound of one `SYNTH::dspVoice`. The synth keeps what it does for every voice:
allocation, stealing, pedals, clips, and a position per note
([synth_core.md](synth_core.md), [per_note_positioning.md](per_note_positioning.md)).

The direction works. A prototype voice with a patch in it ran in an unchanged `YSE::synth`: 16
voices were cloned on the setup thread, and two notes played at two positions.

## Decisions

| Question | Decision |
| --- | --- |
| Graph | One whole `patcherImplementation` per voice, copied from the patch the host edits (the *source*) |
| Note input | `.voice` for pitch, velocity, gate, pressure, bend and timbre; `.voicectl <n>` for a controller |
| Timing | Values first, gates last, before the first block of the note is rendered |
| End of a voice | `~thispoly` says so; without it, 100 ms of silence after the release; never more than 30 s |
| Channels | Mono. The channels of the `~dac`s are added up |
| `.s` / `.r`, `~send` / `~receive` | Per voice. `.s <name> 1` reaches every voice |
| Named stores, sample buffers | Shared by all voices. A file is loaded once, by the source |
| Edits: numbers | Forwarded to every copy at once |
| Edits: structure | New copies are built in the background; a voice changes over when it starts a note |
| Outside world | MIDI ports, recorders and file writes do nothing in a copy; `~adc` is silent |
| `.metro`, `.clocker` | In a copy they run on the block clock instead of the timer thread |
| `~poly` inside | Allowed |
| Parameters | `.param` and `~param`, objects that declare name, default, range and unit |
| Cost | About 1.7 µs per block for a small patch and 18 µs for one of 61 objects; 0.2 to 0.5 MB per voice |

## One graph per voice

Each voice owns a complete `patcherImplementation`. `process()` calls its `Calculate`.

`~poly` rejected a graph per voice because it would need its own publication, reclamation, id space,
scheduler and name scope ([patcher_lifecycle_subpatchers.md](patcher_lifecycle_subpatchers.md),
"Voices"). That reason does not hold here:

- `~poly` would have had to build a second copy of that machinery *inside* a patcher. A voice that is
  a whole patcher simply has it: it is the same class.
- The host never edits a copy, so a copy is published once, when it is built. What can still change
  one from the inside, such as a `voices` message to a `~poly`, works as in every patcher.
- The synth calls `process()` per voice, and only for voices that sound. A patcher has a block of its
  own to do its work in: drain queues, deliver messages, render.

It costs little time. An empty patcher with one `~dac` takes about 0.1 µs per block. The small patch
below costs the same per voice as a copy (1.6 µs) as it does as a `~poly` voice (1.6 to 1.7 µs).
What it does cost is memory, about 165 KB per copy before the first object; see [Cost](#cost).

**A shared compiled graph with state per voice** is not possible with the objects as they are. A
`GraphState` holds pointers to the objects, and an object keeps its state (phase, filter memory, delay
line) in its own fields. Sharing the graph means moving the state of some 500 object types into
a separate block.

**One graph with every voice in it**, as `~poly` has, rendered in parts by the synth, was rejected.
The work at the start of a block would belong to no voice in particular, and the first voice to
render would have to do it for the others. An edit rebuilds all voices and drops their state, which is
what #1480 forbids.

### Making a copy

`clone()` runs on the setup thread and may allocate. It builds the copy from a *definition*: the text
`DumpJSON` makes of the source, with a revision number. Two changes to a normal load:

- Objects keep their stored IDs. (`ParseJSON` renumbers them, which is right when loading into a
  patcher that already has objects.)
- The copy is told that it is one, before the first object joins. Objects ask this through their
  parent, as they ask for the scheduler now, and behave as described under
  [Names](#names) and [Objects that do not run in a copy](#objects-that-do-not-run-in-a-copy).

A copy takes 40 µs or more for the small patch and 0.3 ms or more for the large one, so 16 large voices
take about 5 ms on the setup thread; see [Cost](#cost).

The definition is held by a shared `voiceSource`, owned by the source patcher and by every
`patcherVoice` made from it. The host may destroy the patcher before the setup thread gets to it, or
while the synth plays. The voices keep the last definition, and there are no edits any more.

## How a note gets in

**`.voice`** has no inlets and seven outlets, from left to right:

| Outlet | Value |
| --- | --- |
| pitch | MIDI note number, float. Moves in a glide and in a mono line (#1588) |
| velocity | 0 to 1. Stays during the release |
| gate | 1 at the start, 0 at the release, 0 and 1 at a restart |
| pressure | 0 to 1 |
| bend | The pitch wheel, -1 to 1. The patch decides the range |
| timbre | 0 to 1. Controller 74, of the note itself in an MPE zone (#1591) |
| semitones | How far to bend: the wheel times the range of the channel, two semitones without one, and in an MPE zone that of the note and the master (#1591) |

**`.voicectl <number> [start value]`** has one outlet with that controller, 0 to 1. The start value is
used until the controller is received: expression (11) at 0 would make a patch silent.

At the start of a note every value is sent. After that a value is sent when it changes. Both objects
can be used more than once, in subpatchers and inside a `~poly`, and send nothing in a patch that is
not a synth voice.

The gate is 1 and not the velocity, so a patch can use one without the other. A patch that wants an
envelope scaled by velocity multiplies.

### On time

The synth handles all notes at the top of a block and has no offsets within it, so a note starts at a
block boundary for every kind of voice. For a patch it comes down to two rules:

1. The note is delivered at the place where MIDI input is now (the pollers in `Calculate`): after the
   values from the host, before the signal objects run. In the prototype the first block of a note
   already sounded at its pitch.
2. **All values go first, then all gates.** The delivery makes three passes over the patch: every
   `.voicectl`, then the values of every `.voice`, then the gates. The order of the pollers cannot be
   used for this: they come out of a map ordered by address.

The voice reads what it sends from `dspVoice`: the frequency, velocity, pressure, pitch wheel, timbre
and bend, and the controllers as #1472 makes them available. The start values go to the synth the way #1472 lets a
voice group give them.

Two bugs in the synth are in the way and are fixed first: a note-off that comes within a block or
during a steal is lost (#1488), and a new note starts with the pressure of the previous note on that
voice (#1492).

### Why not `.in` and `.polymidiin`

`.in` numbers have no meaning of their own; each patch would have its own order of pitch, velocity and
gate, and a host could not tell which. `.polymidiin` gives raw bytes: 128 steps of velocity, and a
patch that starts with a parser. They keep working inside a `~poly`.

A sound that is now the inside of a `~poly` becomes an instrument by replacing its `.in` objects with
one `.voice` and its `~out` with `~dac`. Its `~thispoly` stays.

## How a voice ends

**The patch says so with `~thispoly`**, the object that does this in a `~poly`. Usually the envelope
goes into it as a signal. In a synth voice:

- The voice ends in the first block in which it is not busy after having been busy in this note. This
  may be before the key comes up, as for a drum.
- `mute 1` ends it too, so the third outlet of `~adsr` can be used. `automute` does nothing.
- A bang reports the number of the voice in its group and the size of the group.
- A `~thispoly` inside a `~poly` belongs to that `~poly`.

**A patch without it**, or one that never became busy in this note, ends when the key is up and the
output has stayed below -90 dBFS for 100 ms. Silence while the key is down does not count: the patch
may be waiting for something. A patch with echoes further apart than 100 ms needs a `~thispoly`.

**A patch that ignores the note-off** would sound on:

- If no gate outlet is connected, the voice fades out in 5 ms at the release.
- 30 seconds after the release any voice fades out in 5 ms and ends, whatever `~thispoly` says.
  `patcherVoice` has a setting for this time, and 0 turns it off.

The last block of a voice that ends by `~thispoly` is faded over its length if it is not silent, so a
patch that says it too early does not click.

### A voice that is cut off

The synth can also take a voice away: at the end of a steal, or when the sound stops
(`freeAllVoices()`). The voice is not told now. It keeps its state, so its envelope is still open when
the next note starts. In the prototype the next note began at the old level, with a peak of 0.68 in the
5 ms that `~adsr` needs to get down. The panner's ramp of 50 samples does not
hide that.

`dspVoice` gets a virtual function for it, called on the audio thread when the synth takes the voice
away. The base class does nothing. A `patcherVoice` then starts its next note with a gate of 0 before
the gate of 1, and fades in over 5 ms. That lowers the peak to 0.14 in the same test. Clearing the
state of every object was considered, and left out: it needs a new function in every object with a
memory, and the fade is enough.

## Channels

A voice is mono, since the synth gives it one position. The copy is made with as many channels as the
source patcher was created with, and the voice adds them up. A stereo `~dac` therefore plays, and
loses its width. The same signal on both channels is 6 dB louder than on one.

It is what a `sound` with a stereo patch and the default spread does too.

A patch that needs its left channel only, or a wide voice, has to say so itself. Since #1490 the panner
places the channels of a voice with two outputs left and right of its position
([per_note_positioning.md](per_note_positioning.md#voices-with-two-channels)), so a wide `patcherVoice`
is possible later. It is not part of this.

## Names

The rule: **what a voice does inside itself is private; what has a name and a content is shared.**

| Name | In the copies |
| --- | --- |
| `.s` / `.r`, `.forward` | A `.s` reaches the `.r`s of its own voice. It also goes out on the bus, so the host and other patchers hear it |
| `.s <name> 1` (global only) | Reaches every voice, itself included, at the next `System::update()` |
| `~send` / `~receive` | Per voice |
| `.coll`, `.dict`, `.array`, `.value` with a name | One store for the source and all voices. A `.value` is how a voice leaves its pitch for the next one to glide from |
| The same without a name | Per voice, with the content the source has when the copy is made |
| `~buffer`, `~polybuffer`, `~sflist` | One set of samples, from the source |

**`.s` and `.r`.** A copy has the name of the source, so its bus addresses are the same. The prototype
showed what goes wrong without a further rule: a `.s` in one voice reached the `.r` in another through
the bus. The rule that fixes it exists: a `.r` ignores values published with the origin of its own
patcher (#943). **The copies share the origin of the source.** Tested: the other voice hears nothing, a
bus tap of the host does, and a global `.s` reaches everyone.

The copies do not subscribe to the bus. The source does, and what its `.r`s receive is forwarded like
every other message (below). That keeps 16 voices from subscribing 16 times, and a copy that is freed
in the background never has a subscription to take away. (That goes wrong for a `.r` today: #1491.)

A copy has no OSC handler. A `.s` that no `.r` matches reaches the host through the bus only.

**Sample buffers.** Names of buffers are process-wide ([sample_buffers.md](sample_buffers.md)), so
the copies find the same buffer anyway. Left alone, each copy's `~buffer` would load the file again and
apply its size arguments again, to a buffer that is playing. So in a copy these objects only attach.
Their arguments, and messages that change the content, are for the source; in a copy such a message is
dropped. Objects that write samples (`~record`, `~poke`) do run, as in a `~poly`: all voices write into
the same buffer.

The copies claim the names through the source's `DSP::nameHolder`, which moves into the shared
`voiceSource`. One `patcher::ReleaseSharedNames()` then frees them for all voices (#1459).

**Files that are not shared**, such as the argument of a `.textfile`, are read by each copy when it is
made.

**Random numbers.** Every `~noise` plays the same samples (#1493), so the voices of a chord would add
up to one loud noise. That has to be fixed in the generators, before #1479.

## Edits while notes sound

There is one patch the host edits, and it normally does not render itself. The `voiceSource` keeps a
list of the copies, guarded by a mutex that only control threads and the background pool take. A copy
joins the list when it is made and leaves it before it is retired. Lock order: the source's `mtx`, the
list, the `mtx` of a copy.

### Numbers

These are applied to the source and forwarded to every copy, by the functions that do it for a patcher
now:

- `SetParams` with only numbers
- `PassData` / `PassBang`, and values the source's `.r`s take from the bus
- messages through a `pHandle`
- a new patcher name

A copy finds the object by the `InstanceTag()` of the original, kept in a map made with the copy. IDs
cannot be used: a new object may get the ID of a deleted one, and a voice with the older structure
would then set the wrong object. An object a copy does not have is skipped.

All of them change at once in the sense that every copy has the number by its next block. A number is
a step, as in a patch played by a `sound`. A patch that wants it smooth uses `~param`, which ramps.

**A silent voice renders nothing**, so nobody empties its queues, and a slider dragged between two
notes would fill them. The queues drop what comes last, so the next note would start with an old
value. The render claim of #1414 solves this for `SetParams` already: outside a render run the control
thread takes the claim and applies the numbers itself. The same is done for queued values. A voice
calls `EndRun()` when it ends, and when the synth takes it away. A sound that is paused or stopped has
to tell its synth, and the synth its voices, as a sound tells its patcher now. The source gets the
same treatment, because it is not rendered either. For the source that includes finished file work: its
four places are only freed at the start of a block.

If a note starts just when a control thread holds the claim, the voice is silent for one block and the
note starts in the next. The voice keeps the gate until then.

### Structure

Every other edit (objects, cords, containers, a `SetParams` that rebuilds an object, `SetState`,
`Clear`, `ParseJSON`) makes a new revision:

1. The edit marks the `voiceSource`. `System::update()` starts a job on the background pool once 30 ms
   have passed since the last edit, or 250 ms since the first. (The job does not do the waiting itself:
   the pool has one worker.) An offline render does not wait for a pause: the copies are there in the
   block after the update (#1684).
2. The job takes a new definition and builds one new copy per voice. Edits made while it runs are for
   the next job.
3. It puts the copy in the voice's *pending* slot, with an atomic exchange. What was still waiting
   there was never played and is freed.
4. A voice takes the pending copy when it starts a note, before the note goes in. A note that sounds
   keeps its copy until it ends.
5. The old copy goes into a *retired* slot. `System::update()` sees that and has the pool free it. If
   the slot is still full, the voice keeps its present copy for this note and takes the new one at the
   next.

So a note never changes structure while it sounds: there is nothing to click, and the note-off always
reaches the copy that got the note-on. The audio thread does two atomic exchanges per note and never
waits, allocates or frees.

The work is bounded. A paste of a hundred objects is one or two revisions. A voice has at most three
copies: one that plays, one that waits and one that is being freed. After an edit the memory is about
double until each voice has played a note.

New copies start with the current value of every parameter. Other values the host sent before are not
in them, as after loading a patch. That is a reason to use `.param` for everything a user can turn.

A chord that is held does not follow a new cord. Moving the state of the objects that did not change
to the new graph would allow that, but the copy that plays belongs to the audio thread. The acceptance
in #1480 is "on the next note at the latest", which this meets.

## Objects that do not run in a copy

Refusing a patch because of one object makes it hard to turn a patch into an instrument, so these are
accepted and do nothing. The log names them once, not once per voice, and again when an edit brings
another one.

| Objects | In a copy |
| --- | --- |
| `~adc`, `~ezadc` | Silent. There is no input |
| `.midiin`, `.notein`, `.ctlin` and the others with a MIDI port | Do not subscribe. Each voice would hear every key |
| `.midiout` and the others that send | Do not open the port and send nothing |
| `~sfrecord`, and `write` messages of `.coll`, `.textfile`, `~buffer` and others | Refused. All voices would write the same file |
| `.metro` in ms, `.clocker` | Run on the block clock |
| `~scope`, `~spectroscope`, `~plot` | Compute nothing and have no memory. The host sees the source, not a copy, so nobody is told (#1482) |

**`.metro` and `.clocker`** use the timer thread, for two reasons a problem here. The timer has 256
places for the whole process, and 16 voices with two metronomes take 32 of them. And it goes on while a
voice is silent. In a copy they run on the patcher's own scheduler, as `.delay` does and `.metro` in
beats already does. They stand still when the voice does. A tick is then on a block boundary, 2.7 ms
apart at 48 kHz, and the time of the next tick is counted from the previous *planned* one, so the tempo
does not drift.

**`~poly` is allowed.** A copy is an ordinary patcher, so nothing has to be done for it, and unison
within a note is a good use. The cost multiplies: 16 voices with a `~poly` of 4 are 64. The voices of the
`~poly` are placed together, since they are one note to the synth.

`~sfplay` and `~sfizz` are allowed too. Each voice opens its own stream or instrument.

## Parameters

A patch declares a parameter with an object (#1495):

```
.param <name> <default> <min> <max> [unit]
~param <name> <default> <min> <max> [unit] [ramp ms]
```

`.param` sends a number, `~param` a signal that ramps to a new value (20 ms by default), so a filter
does not step when a knob turns. The ramp is a number and the unit is not, so either can be left out. A
second object with only a name follows the first.

- **An object, not a list in the file or in GUI properties.** It is in the patch at the place where it
  is used, it can be copied with it, and its arguments are saved already. The engine needs the range
  and the default itself, to clamp and to send.
- **It is a receiver of its name.** `PassData`, `.s` and the bus reach it, so live coding and the
  existing C API work without anything new.
- **The host asks the patcher**: the number of parameters, and for each the name, default, minimum,
  maximum and unit, in the order the objects are saved. It sets and reads the current value by name.
- **The source keeps the current value** and gives it to new copies. It is not saved: the patch holds
  the default, and a preset is the host's.
- **The value goes out after loading**, like `.loadbang`.
- It does not depend on voices. A patch in a `sound` or a `DSP::patcherInsert` has the same knobs.

Settled while building it (#1495):

- **The value is in the patcher, not in an object.** There is one cell per name, shared by every object
  of that name and by the name's one subscription on the bus. The host, `PassData` and the bus write the
  cell at once, with no queue and no lock on the audio side, so setting works before anything renders and
  as often as the host likes. Each block starts by sending what was written since the last one. Between
  two blocks only the last value goes out.
- **A `.s` in the patch, or a cord into the inlet, sends in the same block**, once for each write, as to a
  `.r`.
- **Of two declarations of one name, the first in the saved order counts.** The other follows it, and a
  different one is logged. An object with only a name follows; without a declaration it is silent and the
  name takes no values. A name with too few numbers declares nothing and is logged.
- **The value outlives edits**, as long as an object has the name. A new range clamps it. A new default
  replaces it while it still is the old default.
- **`.param` sends after a load, not when it is created**, like `.loadbang`. A voice of a `~poly` made or
  rebuilt while the patch plays does send, in its first block, since it has cords and nobody would send it
  the value again. The copies of a patch synth voice should do the same.
- **`~param` starts at the value**, without a ramp. With only a name it takes the ramp of the declaration,
  or 20 ms from a `.param`. Inside a `~pfft` a block is a run of bins, so it does not ramp.

Label, curve and grouping are for drawing. The host keeps them in the GUI properties of the object,
which the file saves. All voices of a source share their values; two instruments with different
settings are two patchers.

## Settled while building the voice (#1479)

- **The gate also goes to 0 first when the last gate the patch got was still 1**, not only after a cut. A
  voice that ended by `~thispoly` before the note-off never got the 0, and an envelope waits for a rise.
- **The 5 ms fade-in** comes after every note that did not end in silence by itself: a cut, the release
  limit, and a `~thispoly` that said too early that it was done.
- **A patch with an attack of 0** still steps when its envelope restarts, as it does for any note.
  The fade covers the 5 ms in which `~adsr` runs down, not what the patch does after it.
- **`legato` does nothing for these voices.** `keyboardState::slurs()` says so, since a group with start
  values for its controllers has a `keyboardState`. The mono modes and the glide work (#1588): a note that
  takes over a voice in `MONO_RETRIGGER` comes as `SS_WANTSTORESTART`, which sends a gate of 0 and then 1
  without the fades, and a pitch that moves is sent by the rule that a value goes out when it changes. Only
  while a newer copy waits (#1480), `restarts()` says no: the note needs that copy, so the synth fades the
  old one out as for a steal.
- **A voice learns its number in the group** through `dspVoice::place()`, after `clone()`, for a bang to
  `~thispoly`.
- **The log lines** for what does nothing in a copy are warnings: one that names the objects, and one for
  the first refused write.
- **A `.param` is set before the loadbangs of a copy**, which send the values.
- **The path resolver of the host** serves the copies too. Once the source has gone, the copies refuse file
  names if it had one, because the host's function may have gone with it.

## Settled while building the edits (#1480)

- **A message is posted once and delivered in order.** The source puts it in line for every copy, under
  its own `mtx` when the order matters (arguments, parameters, the name), and sends it after the lock is
  gone. A copy that is being built has a line too, from before the definition is taken, so it misses
  nothing. The `voiceSource` never holds a lock while a copy takes a message, because that runs the patch.
- **A copy that has no room keeps its line** (256 messages; past that the last one for each target
  stays). That happens when nothing renders it and nobody ended its run, as with a paused engine.
- **Queued values are delivered by a control thread** whenever no renderer is in a run: `Settle()`
  takes the claim of #1414 without the `mtx`, since it runs the patch. Whoever finds the claim taken marks
  it, and the holder looks again before letting go. Since #1573 every patcher does this, not only the
  copies and their source.
- **A pass over all objects** (loadbang, teardown) holds the claim, so what it sends arrives after the
  whole pass, as it does in a patcher that is rendered.
- **`.r` passes on by name.** Of the `.r`s with one name only the first does, because a copy delivers to all
  of them.
- **A patch that sends to itself ends.** With `.r x` into `.s x 1` the source sends to itself, up to the limit
  of `outlet.cpp`, and passes on the first 8 rounds. The copies send nothing back (#1583). They can do that by
  way of another patcher: then the same value for the same name from several voices is one message. What a
  note sends counts each time.
- **`dspVoice::suspended()`** tells the voices that the sound of the synth no longer renders. The synth had
  the moment already; the voices end their runs there.
- **`~param` starts at the value for each note**, not only in its first block: the value may have changed
  while the voice was silent.
- **The start values of `.voicectl`** can change by an edit. The synth looks at each note-on, and gives the
  new ones to the controllers that no message has set yet.
- **After the patcher is destroyed** nothing is passed on any more, a `.s <name> 1` of a voice included.
  The `.r`s on the bus were the patcher's.

Known limits:

- A file that is read replaces the contents of such a store once per copy, each when its copy gets the
  result.
- What a loadbang starts that comes later, such as by a `.delay`, changes such a store in the source and in
  every copy, and goes out on the bus from every copy when it reaches a `.s`, with or without the 1.
- A message that only a copy lets through to a `.s`, such as by a `.gate` that the note opened, does not go out
  on the bus. A value that a copy works out differently from the source does not either: the source's own goes
  out (#1583, #1584). Within the copy a `.s` without the 1 still delivers it.
- A host that subscribes after the patch was loaded does not hear what the load sent, as with a patch without
  voices (#1584).

## Settled while fixing the named stores (#1574)

- **In a copy, a message that the source passed on does not change a store with a name.** The source has
  done it. An object asks `pObject::LeavesToSource(store)` before it writes. That is true in a copy, for a
  store with a name, while `voiceSource::Causing()` is above 0. What a note causes has 0 there.
- **Also for a change that can be made twice**, such as `clear` or `set 0 5`. A voice that plays takes the
  message in its next block, and by then the source may have made later changes.
- **The object still sends what it can know**: the reference, the entry that `sub` changed. An element
  that was taken out, an order or a count is known in the source only, so a copy does not send it.
- **The result of a file request remembers what asked for it**, so the bang after a `read` counts as
  caused by the message too.

## Settled while fixing the documents (#1576)

- **A parsed document arrives while nothing renders the patch too.** `.array.deserialize` and
  `.dict.deserialize` say `pObject::WantsIdlePoll()`. `voiceSource::Update()` then has `Settle()` call them,
  in any patcher that has one, with or without voices. `Settle()` does it before it delivers a message, so
  that a document that was parsed earlier goes in first.
- **A copy does not parse a document for a store with a name.** The source installs it. The copy only sends
  the reference, and waits with that until the store has the document.
- **What it waits for is a number.** `voiceSource::Send()` numbers each message. The number goes with what
  the message causes (`messageCause`), in the source and in the copies, and the source writes it into the
  store after the install. A copy waits for its number or a later one (`documentWait`), because the source
  refuses a document while it still parses another.
- **The patcher may go right after a document was sent.** `DetachVoices()` first finishes the parse and
  installs it.
- **A file still goes through every copy**: `read` for `.dict.deserialize` works as for `.coll`.

## Settled while fixing the load and the parameters (#1577)

- **A load changes a store with a name once, and the store knows who did it.** The source and every copy run
  the loadbangs. The source has not always done so: a patch built with `CreateObject` was never loaded. So
  the first of them to get to the store with the message of an object makes its changes, and the store
  remembers that (`startWrites`). It is kept per object and per store. A `.loadmess` that gets its cord to
  the store later still sets it, in the first copy that has the cord.
- **An object is known by the tag of the original** (`pObject::StartsAs()`), which the definition gives to
  the copy, and which a voice of a `~poly` takes from the object it is made from. New arguments make another
  object of a `.loadmess`, so the new message goes in once. A `.param` keeps its tag, because its value stays.
- **The cause of a message says which object it started from** (`messageCause::start`), like its number and
  its depth. So it also holds for what the loadbang sends by a name, and for the result of a file.
- **A parameter remembers what wrote it.** Its `.param` sends later than the write, so the cell keeps the
  cause and the send has it. A value the source passed on leaves the store alone in a copy; a value that a
  note sets does not.
- **The source sends a parameter at once when it has voices and nothing renders it**, because the copies
  leave the store to it: in `SetParameter()` and `PassData()`, and in the next `System::update()` for a value
  from the bus or an edit. Without voices a parameter still waits for a block.
- **The stores outlive the source when voices still have to be made** (`SharedContent()`), as sample buffers
  do. Otherwise the first copy would start with the saved contents and add the load to them again.

## Settled while fixing the load on the bus (#1581)

- **What a load sends to a `.s <name> 1` or a `.forward <name> 1` goes out on the bus once**, for the source
  and all copies, also after an edit. The object has a `startWrites` for it (`pObject::LoadSends()`), as a
  store with a name does. The definition carries it, so every copy has the one of the source, and it outlives
  the source.
- **Every copy delivers it to its own `.r`s**, the one that sends it on the bus too, and does not get it from
  the bus. The origin of the value says that it is of a load of this patch (`voiceSource::LoadOrigin()`), and
  then the source's `.r` does not pass it on. Passing it on would give it twice to a copy that is being built,
  and once more to every voice that plays. So a new `.loadmess` does not reach a note that sounds, as with a
  cord.
- **In a copy it counts as a message that the source passed on.** The source has it from the bus, and changes
  the stores with a name.
- **A parameter gets it from the bus only.** The source sets it and passes the value on, and a new copy starts
  with the present value.

## Settled while fixing the messages on the bus (#1583)

- **What a message sends to a `.s <name> 1` or a `.forward <name> 1` goes out from the source only**, as with a
  store with a name (#1574). `SendsOnBus()` says no in a copy while `voiceSource::Causing()` is above 0: for
  what the host sends, a bang to a `.loadbang`, a parameter that is set, and a value from the bus. The source's
  `.r` then passes the value on, so every copy has it once.
- **What a note sends goes out from each voice.** What follows from it in the `.r`s is a message like any other,
  so a next `.s <name> 1` in the chain goes out from the source, once for each voice that sent the first.
- **The voices get a value as often as the source sends it.** Equal values were made one message, because every
  copy sent its own. That is now only done for what comes from a copy (`voiceSource::sending::ofCopy`).

## Settled while fixing what the host hears (#1584)

- **The rules of #1581 and #1583 hold for everything that sends by name**: a `.s` and a `.forward` without the 1,
  and the `send` of a `.bag` and a `.table`. On the bus a load goes out once per patch and a message once, from
  the source. A note goes out from each voice. Each of these objects has a `LoadSends()` for it.
- **Within a copy nothing changes.** These objects deliver to the `.r`s of their own patcher first, and
  `SendsOnBus()` only decides about the bus. So what follows in the copy still counts as the load or the
  message, and not as one more.

## Settled while building the C API (#1481)

- **`yse_synth_add_voices_patcher` takes the release limit as an argument**, since it belongs to a group and
  is fixed with it. `YSE_SYNTH_RELEASE_LIMIT_DEFAULT` is the 30 s.
- **The synth handle owns the `patcherVoice`** it makes, as for the other kinds, and that holds the
  `voiceSource`. So either handle can go first.
- **`yse_patcher_destroy` leaves a resolver that refuses every file** when the host had one. It used to remove
  the host's, and then the voices opened files by the engine's own rules.
- **Name and unit of a parameter have a call each**, `snprintf`-style like all text in the C API, and the
  three numbers one together.

## Cost

Measured for #1482 with `Bench/patcher/bench_patcher_voice.cpp`: `python yse.py bench --filter PatchVoice`
(Release, gcc). AMD Ryzen AI 9 HX 370, 48 kHz, blocks of 128 samples (2.67 ms), one thread. The
machine was in use, with a load of 15 to 18 on 24 threads, so the best of the runs says what the code
costs and the median what was left on that machine.

- **small**: `~saw` into `~svf` with an `~adsr` on the cutoff and the level; 10 objects.
- **large**: four such chains with vibrato, an LFO, a second filter and `~overdrive`; 61 objects, with
  eight `~svf` whose cutoff is a signal. It is heavier than the large patch of the prototype in #1478,
  which took 12 µs.
- **vaVoice**: the built-in voice with one saw and a filter envelope, for comparison.

Time per voice per block, in µs, best and median of 12 runs:

| Voices | small | large | vaVoice |
| --- | --- | --- | --- |
| 1 | 1.6, 2.2 | 16.8, 23.1 | 3.9, 4.2 |
| 8 | 1.7, 2.1 | 17.5, 24.7 | 3.9, 4.3 |
| 16 | 1.7, 2.3 | 18.0, 21.0 | 3.9, 4.3 |
| 32 | 1.8, 2.5 | 17.7, 45.4 | 3.9, 4.2 |
| 16 in a synth, with panning | 1.8, 2.4 | 19.5, 32.7 | 4.1, 4.5 |

In half of a block fit about 750 small voices, 75 large ones or 340 of `vaVoice`, from the best time per
voice at 32. A synth is one task for the render scheduler, so its voices do not spread over cores. Silent
voices take nothing.

**Many large voices depend on the cache.** Some runs with 16 or 32 large voices took 100 to 140 µs per
voice, which leaves room for about 10. Such a voice reads and writes about 130 KB in a block, 32 of them
4 MB, and that is slow when other programs use the shared cache at the same time. It is about 2 KB of
buffers in each of 61 objects, not one object that stands out.

Per copy, before and after #1482 (KB of 1000 bytes; best time of 6 runs):

| Patch | KB before | KB now | µs before | µs now |
| --- | --- | --- | --- | --- |
| no objects | 264 | 165 | 2.2 | 1.6 |
| small | 313 | 214 | 50 | 40 |
| large | 584 | 485 | 362 | 285 |
| `~groove`, `~dac` | 805 | 191 | 134 | 9 |
| small with `~scope` and `~spectroscope` | 983 | 228 | 195 | 90 |
| `vaVoice`, for comparison | 1.4 | 1.4 | 0.1 | 0.1 |

A copy of a `vaVoice` is this small because all voices share its patch. What #1482 took away:

- 98 KB, the queue for messages to the OSC handler. A patcher makes it with its first handler, so a copy
  has none.
- 520 KB, the places for the text of four files. They come with an object that reads or writes a file.
  Every object that plays a buffer used to bring them, only to look up a name. This helps every patcher.
- What `~scope`, `~spectroscope` and `~plot` keep, about 200 KB for a scope and 460 KB for a spectroscope,
  and their time: the small patch with a scope and a spectroscope went from 6.6 to 2.0 µs per voice.

Of the 165 KB that is left without objects, 98 KB is the queue for incoming values, which stays: a copy
has to take everything the source takes. 46 KB is the table of messages for later, which only the objects
with a delay use.

Since #1713 the objects that pass notes on share the places where a message waits for another thread, so a copy
has none. A patch with one of each of these 18 objects went from 476 to 254 KB (`BM_PatchVoice_Copy/notes`). A
`.flush` went from 11.4 to 2.9 KB, a `.midiformat` from 41 to 5 KB and a `~poly` from 53 to 11 KB. See
[patcher_time.md](patcher_time.md).

## What each issue does

| Issue | Part |
| --- | --- |
| #1488, #1492, #1493 | First: a lost note-off, old pressure, equal noise |
| #1479 | `patcherVoice`, `voiceSource` with the definition, the copy mode of a patcher, `.voice`, `.voicectl`, `~thispoly` in a synth voice, the end rules, the names |
| #1495 | `.param` and `~param` |
| #1480 | The list of copies, forwarding (and with it `.s <name> 1`), claims of silent voices, new copies after an edit |
| #1481 | C API for the voice and the parameters |
| #1482 | Benchmarks, and the two savings of memory |

**Not in this epic:** a held chord that follows a new cord, voices with a width, and showing one voice
in the editor. The host sees the source, which does not render, so its meters and scopes stand still.
