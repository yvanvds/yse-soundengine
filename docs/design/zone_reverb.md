# Zones: every note feeds the reverb of the place it is in

Status: **a design, nothing of it is built.** The numbers come from a prototype that is not merged.
Tracking issue:
[#1603](https://github.com/yvanvds/yse-soundengine/issues/1603), epic
[#1466](https://github.com/yvanvds/yse-soundengine/issues/1466). It is the answer to the forward notes in
[send_return_buses.md §12b](send_return_buses.md#forward-notes-spatial-reverb-and-modulated-sends) and
[per_note_positioning.md §5](per_note_positioning.md#what-per-note-spatialization-means-here). It builds on
returns and sends, on the panner of each note, and on `clear()` and `silence()` of
[#1672](https://github.com/yvanvds/yse-soundengine/issues/1672).

The notes of one synth can each have a place, but they share one reverb. A note deep in a cave and a note in
a house next to it sound as if they are in the same room, and that room is the one the listener is in. This
document settles how each note gets the room it is in.

The idea in one paragraph: **two questions that are asked apart. How much of a note is in a zone? That is
its send, one gain per note, before the reverb. How does the listener hear that zone? That is one gain and
a direction per zone, after the reverb.** Because the second comes after the reverb, a tail gets softer when
the listener walks out of the cave, and it keeps ringing when the note has left. Each zone that is in use
has a reverb of its own, so two rooms sound at the same time and are never mixed into one that is halfway.

A *zone* is a region in space with a return and a reverb. A *source* is a note of a synth or a sound. The
*share* of a zone in a point is how much that point is in it, from 0 to 1.

## Decisions

| Question | Decision |
| --- | --- |
| What a zone is | A sphere, a box or `everywhere`, with a falloff around it, a priority, and a return with a reverb |
| Who owns the reverb | The zone. Its return is an ordinary one, so the host can put any effect in its place |
| Zones that overlap, or lie in each other | The shares of a point add up to at most 1. A higher priority takes first |
| Outside all zones | No reverb, or that of an `everywhere` zone |
| Which zone hears a note | The one the note is in, wherever the listener is |
| What the listener hears | The own zone all around; another zone softer, from where it is |
| How much leaks out | -12 dB at the edge, then softer with distance. A setting per zone |
| Who computes the sends | Each note, next to its panner, once per block and only when something moved |
| Notes to zones | A synth adds its notes up per zone first, in mono. A note never writes to a return itself |
| Smoothing | A line over the block. A new note starts at its level at once |
| Sounds that are not synths | The same zones, with the one place they have |
| A channel's own `send()` | Unchanged, next to it. It can go to the return of a zone too |
| Render order | Voices, channels, zone returns, master. A zone feeds another only when the host wires it |
| Which reverb | The comb reverb of today with its presets, wet only, in a form made for this. `plateReverb` as a choice |
| A zone that is not in use | Sleeps, and wakes in the same block. No click, no cut tail |
| The old `YSE::reverb` | Stays beside it, unchanged. The documentation starts with zones |
| Virtual sounds | A sound counts by what is heard of it, direct and wet together |
| Offline | The same input gives the same output. Two faults in patches are left, see [Offline](#offline) |

## What a zone is

| Setting | Meaning | Default |
| --- | --- | --- |
| Shape | `sphere(center, radius)`, `box(center, halfSize, yaw)` or `everywhere()` | `everywhere` |
| `falloff` | How far around the shape its share goes from 1 to 0 | 2 |
| `priority` | Who takes first where zones overlap. A whole number | 0 |
| `leak` | What passes the wall, as a gain | 0.25 (-12 dB) |
| `opening` | The point where the leak comes from, such as a door | The nearest point of the shape |
| `level` | The fader of its return | 1 |
| `distanceFade` | How much the reverb of a source follows its distance to the listener | 0; for `everywhere` 1 |
| Reverb | A preset, or values | `REVERB_GENERIC` |

The share is 1 inside the shape. Outside it goes to 0 over the falloff, along a smoothstep curve, with `d` the
distance to the shape. A sphere and a box are one formula: a box with round corners of a given radius, where
a sphere has a box of size 0. All of it is the same few instructions for each zone, without a branch.

**Zones that overlap.** The zones are gone through from the highest priority to the lowest. Each takes its
share from what is left. Zones with the same priority divide it in proportion when together they want more
than there is. So:

- **A zone in a zone**, such as a shrine in a cave: give the inner one a higher priority. A note in the shrine
  is then only in the shrine. On the falloff of the shrine it goes over to the cave.
- **Two zones side by side:** let their falloffs meet, and a note goes from one to the other.
- **`everywhere`** has the lowest priority there is and gets what is left: the forest around the houses.
- **Outside all of them** the shares are 0 and the note is dry.

The shares never add up to more than 1, so a note never gets louder by being in more zones at a time.

**From share to gain: the square root.** Two rooms are two signals that do not look alike, so their powers
add up. Halfway between two halls the wet signal was 3.0 dB too soft with the share itself as the gain, and
0.0 dB off with its root.

**Two zones with one preset must not have the same reverb.** With the same tunings they are the same signal,
and halfway it is 3.0 dB too loud. Each zone takes its tunings from its name.

**Who owns what.** The zone makes its return, with a reverb on it, and both go with the zone. `zone.bus()`
gives the return: an ordinary one, with a chain of inserts, a meter and sends of its own. A host that wants
another effect calls `zone.bus().setDSP(effect)`. The place under water, a hall with a long delay, a room of
steel: a zone is any effect that belongs to a place.

**Rejected:**

- *The host makes the return and gives it to the zone.* Two objects that must live equally long, for a case
  that `bus().setDSP()` has too.
- *Many zones share one reverb.* It would save time, but then the tail of one house sounds in the other.
- *The zone with the highest share takes all.* A note that crosses the edge would jump.
- *Priority by size, the smallest first.* It guesses right most of the time, and cannot be corrected when
  it does not.

## What is heard

**The own zone is all around. Another zone comes from its direction.** With `h` the share of the zone at the
place of the listener, and `d` the distance from the listener to its shape:

```
gain² = h + (1 - h) · (leak · falloff / max(falloff, d))²
```

The second part is what comes through the wall. It is `leak` at the end of the falloff, and from there it gets
softer with the distance, by the rolloff setting that the engine has for a sound too. An `opening` changes
only the direction it comes from.

How it sounds depends on `d` as well. At 0 each speaker plays its own channel of the reverb. At the end of the
falloff the reverb is added up to one channel and panned to the opening, as a source is. In between both play,
with powers that add up to 1. (They are the same reverb, so the sum is up to 1.8 dB louder than the formula
there. It still only goes down on the way out.) The bed is fixed to the speakers: who turns the head in the
cave hears no change, who turns it outside hears the cave go round.

The prototype rendered these cases from end to end: noise through the panner, the sends, the reverbs and the
listener part, in stereo. The scene has a cave (radius 15, falloff 4, `REVERB_CAVE`), a shrine in it (radius
3, falloff 1, priority 1, `REVERB_STONEROOM`) and a house at 60 from the cave (radius 6, falloff 2,
`REVERB_ROOM`). 0 dB is the note itself at distance 1.

| Note | Listener | Direct | Reverb | What is heard |
| --- | --- | --- | --- | --- |
| In the cave | In the cave, 3 away | -6 | 0.5 | The cave all around |
| In the cave | In the cave, 12 away | -21 | 0.5 | The same cave. The note sounds far, since only the direct sound is softer |
| In the cave | Halfway in the falloff | -16 | -0.5 | Almost the full cave, and it begins to come from inside |
| In the cave | Outside, at the end of the falloff | -24 | -11.5 | The cave, softer, from its opening |
| In the cave | Outside, 10 from the wall | -26 | -19.5 | A note with a long tail, both from the cave |
| In the cave | Outside, 40 from the wall | -34 | -31 | The same, far away. The tail stays as loud as the note |
| Outside, 10 from the wall | In the cave | -23 | none | The note, dry. The cave does not answer |
| In the falloff of the cave, halfway | In the cave | -16 | -2.5 | The cave answers with half its power |
| In the cave | In the house | -35 | cave -32.5 | The cave in the distance. The room of the house does not answer |
| In the house | In the cave | -35 | house -62 | The note from the house, almost without its room. The cave does not answer |
| Outside | Outside | -12 | none | Dry, or `everywhere` if there is one |
| In the shrine | In the cave | -19 | shrine -31 | The shrine from its place, soft. No cave |
| In the cave | In the shrine | -19 | cave -11.5 | The cave through the wall, all around, since it is |
| Walks from the cave to the house | Anywhere | | | Each part of the note rings in the room where it was played |
| In the cave | Walks out while it rings | | | The tail gets softer and goes to the opening. It is not cut |
| Ended | In the cave | | | The tail rings to its end |
| Relative to the listener, or a click of the interface | Anywhere | | none | Feeds no zone, unless the host sets its `zones` |

An `everywhere` zone is at distance 0 wherever the listener is. In the house the forest is then heard at `leak`,
all around, as the cave is in the shrine.

Four choices are in this table:

- **The cave does not answer a note outside it.** In the real world some of it gets in. Here only the falloff
  lets something in. That keeps the sends few: a note is in one or two zones and not a little in all of
  them, which is what the cost hangs on. A host that wants it makes the falloff wider.
- **The send does not get softer with the distance to the listener.** In a room the reverb is about as loud
  everywhere. That the direct sound gets softer in it is how a listener hears distance. The old reverb
  comes after the panner, so its wet and dry sound fall together: from distance 5 to 40 both went from -12
  to -32 dB.
- **For `everywhere` it does.** Otherwise a bird at 500 would be all reverb. `distanceFade` sets this for each
  zone, as a power of the rolloff of the source.
- **Walls do not dampen the direct sound.** That is what occlusion is for, and it stays so. Occlusion works
  on the direct sound only.

### How loud a preset is

The balance of dry and wet in a preset was made for an effect in the path of the sound. On a return there is
no dry sound to turn down. **The wet value of the preset is used, and the direct sound is not touched.** The
direct sound then falls below the reverb at a distance that depends on the room:

| Preset | Reverb of a note, dB | As loud as the direct sound at | Below -90 dBFS after |
| --- | --- | --- | --- |
| `REVERB_CAVE` | 0.5 | 1.9 | 13.9 s |
| `REVERB_BATHROOM` | 0.3 | 2.0 | 1.0 s |
| `REVERB_STONEROOM` | -1.8 | 2.2 | 1.3 s |
| `REVERB_SEWERPIPE` | -11.1 | 4.6 | 1.7 s |
| `REVERB_UNDERWATER` | -13.2 | 5.6 | 0.8 s |
| `REVERB_HALL` | -14.5 | 6.3 | 2.3 s |
| `REVERB_GENERIC` | -17.6 | 8.6 | 1.4 s |
| `REVERB_LARGEROOM` | -20.1 | 11 | 2.1 s |
| `REVERB_ROOM` | -21.3 | 13 | 1.0 s |
| `REVERB_PADDED` | -31.4 | 38 | 0.7 s |

The last column is after two seconds of loud noise (-11 dBFS), so a real note is there sooner. The tank was
measured and the early reflections were added as powers; for the cave the table before this one confirms it.

## The send of a note

### Where it is computed

In the synth, next to the panner of the note, which already has its place. `DSP::zoneSender` has a gain for
each zone and a mask of those that are not 0. Once per block it compares the place of the note and the version
of the zones with those of the last block. Only when one is different it computes the shares again.

```
note -> its inserts -> voice_level -> panner -> bed of the synth
                                  \-> zone sends, mono, one bus per zone
```

- **After the inserts and the level of the note,** with the same fader. A steal or a fade of `voice_level`
  is then a fade in the reverb too.
- **Before the pan, in mono.** The place in the stereo image is not a property of the room. A note with two
  outputs gives half of each, as each speaker gets from its panner.
- **A line over the block** from the old gain to the new. When a send jumps from 0 to 1 under a tone of
  220 Hz, the sound above 3 kHz in the wet is -55 dB without a ramp, -82 dB with one of 50 samples and
  -88 dB with one of a block. It costs the same, so it is the whole block.
- **A new note starts at its gain at once.** A ramp there would take away the attack.
- **A note without a handler or a position** is at the origin, for the zones as for the panner.

### The synth adds its notes up first

| | Notes add into | 128 notes, stereo | 128 notes, 8 outputs |
| --- | --- | --- | --- |
| **One mono bus per zone, in the synth** | One buffer for each zone in use | **1.7 to 5** | **1.7 to 5** |
| Each note its own buffer, added up by the return | One buffer for each note and zone | 3.2 to 7 | 3.3 to 7 |
| As the sends of a channel do now | A buffer for each output, zone and synth | 4.7 to 9 | 21 to 26 |

µs per block, with each note in one zone; the first number is for notes that stand still and the second for
notes that move.

- **A note writing to the return itself is not possible.** Synths render at the same time on more threads,
  so two would write in one buffer. A buffer for each note solves that at twice the price, and takes
  512 bytes for each note and zone.
- **Mono is enough,** since the reverb makes the room. This is the difference between 1.7 and 21 µs with 8
  outputs.

From there the buses go up as the sound does, one writer to a buffer:

1. The sound that plays the synth adds the buses of the synth to those of its voice slice, with its own
   fader, its fade when it goes virtual, and its `zones` level.
2. The channel adds the buses of its slices and its children, in a fixed order, and applies its fader. A
   channel that fades out takes its reverb with it.
3. The return of the zone adds up what the slices and children of the master have for it.

One step for one zone takes 15 ns, and a mask of the zones in use keeps the rest out.

**The level goes to all outputs** as `1 / √n`, with n the number of real speakers. The power of the reverb is
then the same in each layout.

### Sounds and channels

- **A sound** has one place, so one set of sends, computed next to its own gains. The channels of its file are
  added up, as they are in the direct sound.
- **A sound that is relative to the listener** has `zones` at 0. When the host sets it, such as for the
  weapon in the hands of the player, its zones are those of the listener.
- **A channel** has `zones(level)`, default 1, for everything in it. `ChannelGui()` and `ChannelMusic()` start
  at 0. A sound has the same.
- **`channel.send()` stays what it is:** the mix of a channel to a return, whatever its place. It is for what
  has no place, and for a delay on one instrument. Both can be used at once. A channel that sends to a
  reverb of its own and must not get that of the zones sets `zones(0)`.
- **It can go to `zone.bus()`,** to put a voice without a place in the cave. The listener part still applies:
  outside the cave it is soft.
- **Inserts of a sound are heard in the zones, inserts of a channel are not.** The channel has only the mix of
  all its sounds, where the zones can no longer be told apart. The insert on the sound of a synth is the
  same case. An effect that must be heard in the room goes on the note
  ([#1673](https://github.com/yvanvds/yse-soundengine/issues/1673)) or on the sound.

## Render order

```
once per block, audio thread   changes of zones and listener -> one table, read only from here
voice slices, all threads      sounds and synths -> bed and zone buses
channels, all threads          slices + children, inserts, fader; zone buses with the fader
zone returns                   zone buses + sends -> reverb -> fader -> sends of its own
master                         listener part of each zone, returns, inserts, fader
```

- **A zone return waits for the children of the master and for the slices of the master.** Other returns do
  not wait for the last, since the master cannot send. A sound without a channel is on the master, and it does
  feed zones.
- **The listener part is in the master,** where the returns are added up now. A send of the return is taken
  before it.
- **A zone does not feed another by itself.** The host can wire it: `shrine.bus().send(cave.bus(), 0.2)` lets
  the tail of the shrine ring in the cave, from a door that is open. The rules for returns hold: no circles,
  and the engine says so.

### The returns must be able to use more threads

The document on returns says that they render at the same time. **Today they do not.** All returns wait for
the same channels. The thread that finishes the last of these then runs them one after the other, because the
scheduler never hands such a task to another thread. The same reverbs as inserts on ordinary channels do use
the workers. The time of a whole block, µs, best:

| Reverbs | Outputs | As returns, 0 / 3 / 8 workers | On channels, 0 / 3 / 8 workers |
| --- | --- | --- | --- |
| 4 | 2 | 35 / 33 / 33 | 28 / 11 / 14 |
| 8 | 2 | 53 / 53 / 52 | 49 / 25 / 23 |
| 4 | 8 | 98 / 98 / 98 | 94 / 29 / 94 |
| 8 | 8 | 200 / 200 / 200 | 211 / 103 / 81 |

The 94 with 8 workers stands out. The machine was busy, and it was not looked into.

**Decision: tasks that become ready at the same moment are offered to the other threads.** The thread that
made them ready keeps one. It also has to count in the estimate of whether waking the workers is worth it:
that looks at the number of tasks at the start of a block, and says "one thread" for one synth with eight
zones. This is an issue of its own. Zones work without it, and other returns gain by it too.

**Rejected:** *the reverb of a zone works on the sends of the block before.* It would not have to wait for
anything, and 2.7 ms later is not heard in a reverb. But it is heard in an effect that lets part of the dry
sound through, such as a filter: together with the direct sound that is a comb filter.

## The reverb

**The comb reverb of today, wet only, in a form of its own:** `DSP::MODULES::zoneReverb`, with the presets and
the slow change between two sets of values that `morphingReverb` has.

| | Comb reverb | `plateReverb` |
| --- | --- | --- |
| µs per block at 1 / 2 / 6 / 8 outputs | 3.3 / 6.7 / 19 / 25 | 5.5 at any number |
| With modulation (`SEWERPIPE`, `UNDERWATER`) | 4.6 / 8.5 / 23 / 30 | always has it |
| Memory now, at 2 / 8 outputs | 4.6 / 18.5 MB | 0.16 MB |
| Outputs that do not sound alike | All | Two. With 8 speakers four play the same |
| Presets, and going from one to the other | Yes | No |

The plate is a good choice in stereo, and for a weak machine with many speakers. A host sets it with
`bus().setDSP()`.

`morphingReverb` itself is almost right, but not as it is:

- **Its early reflections are part of the dry sound.** On a return, where dry is 0, they are gone. For the
  cave they are more than half of the power, 4 dB. In a zone they belong to the wet.
- **It has a line of 3 seconds for each output,** 2.25 MB at the highest sample rate. All outputs of a zone
  get the same input, so one line is enough. The longest reflection of a preset is 1.1 s. With one line of 1.2
  s a zone takes about 1 MB in stereo and 1.4 MB with 8 outputs (calculated). 32 zones with 8 outputs would be
  590 MB now, and 45 MB then.
- **Its tunings start at a random number,** so a render depends on what was made before. A zone draws them
  from its name. Two outputs never have the same one, which is so for `morphingReverb` too since
  [#1679](https://github.com/yvanvds/yse-soundengine/issues/1679).

It is made on the control thread, in 0.1 to 2.4 ms, and prepared for a new layout as other inserts are.

### Sleeping

A zone costs nothing while nothing is in it. Its return is asleep when both hold for 100 ms, plus the
`silence()` of its chain:

- the input is silent;
- **what is heard of it is below -90 dBFS,** so after the listener part.

It also sleeps when there is input, but the input times the gain of the listener is below that. When it falls
asleep with a tail that is louder than -90 dBFS in itself, it is emptied. That takes 9 µs in stereo and 44 µs
with 8 outputs, so it is done one output per block. A module that does not say how long it can be silent gets
3 s.

**Waking has no delay.** The return runs in each block, looks at its input and, when there is something,
renders that same block. There is nothing to hear when it starts, since the reverb is silent.

In the prototype a reverb that sleeps was compared with one that is always on, with notes of 0.25 s, one each
20 s:

| | Asleep | Largest difference |
| --- | --- | --- |
| `REVERB_ROOM` | 91 % | -90 dBFS |
| `REVERB_CAVE` | 31 % | -82 dBFS |
| `plateReverb` | 87 % | Another tail, just as good: its modulation stands still while it sleeps |

It goes by level and not by a clock, so an offline render sleeps at the same sample each time.

### A listener that moves

The gain of each zone and the pan of its leak have a ramp over the block. That is all it needs:

- Two rooms that go over into each other are two signals. There is no room halfway that has to be computed.
- A tail has no doppler. It comes from walls that stand still.
- The settings of a reverb do not follow the listener. When a zone gets another preset, the change takes as
  long as it does in `morphingReverb`.

### Layouts

| Layout | In the zone | Outside |
| --- | --- | --- |
| Mono | One channel | The same, softer. There is no direction |
| Stereo | Left and right | Panned between them |
| 4 to 8 speakers, or its own layout | A channel for each speaker | Panned over them |
| LFE | Gets nothing | Gets nothing |

The reverb has no height, and the early reflections come from everywhere, not from the wall that is near.

## Virtual sounds

The engine plays the 50 sounds that matter most and stops the others. Now it goes by distance and volume. A
note at 40 in the cave of the listener counts as far away, but its reverb is as loud as that of a note at 3.
Stopping it takes away what is heard best.

**A sound counts by its direct and wet sound together.** With `d` the distance it has now and `w` the distance
where the direct sound would be as loud as its reverb is for the listener:

```
d' = d · w / √(d² + w²)          w = R / (gain of the listener · gain of the send · level)
```

`R` is the third column of the table with presets, and 1 for a chain of the host. Without a zone `w` has no
end and `d'` is `d`, so nothing changes. In one cave the sounds that are near still come first.

- **A synth is one entry,** as now. It counts as its loudest note. There is no virtual state per note, and
  this design adds none.
- **The last block of a sound that stops** fades its sends out too. Its tail rings on, since it is in the
  reverb and not in the sound.
- **A sound that comes back** starts its sends from 0 with a ramp, as its gains do.

## Offline

An offline render gives the same samples each time, and this design keeps to that:

- the shares follow from the places, once per block;
- the buses are added up in a fixed order, whichever threads run;
- the tunings come from the name of the zone;
- sleeping goes by level.

Twelve things in the engine were in the way, without zones too. They are solved:

- an offline render no longer divides the sounds of a channel over threads by the time they took, which made
  two renders differ in the last bits ([#1678](https://github.com/yvanvds/yse-soundengine/issues/1678));
- it waits until a new sound is set up, so the block in which that starts no longer depends on how fast the
  machine is ([#1680](https://github.com/yvanvds/yse-soundengine/issues/1680));
- it waits for what a streamed sound reads, so that starts at a position, jumps and plays on without a gap
  ([#1683](https://github.com/yvanvds/yse-soundengine/issues/1683));
- it waits for what a patch loads in the background
  ([#1684](https://github.com/yvanvds/yse-soundengine/issues/1684));
- doppler goes by the samples that were rendered, and no longer by the clock on the wall
  ([#1681](https://github.com/yvanvds/yse-soundengine/issues/1681));
- so do the milliseconds of `.metro`, `.clocker`, `.timer` and `.borax`
  ([#1685](https://github.com/yvanvds/yse-soundengine/issues/1685));
- sounds that share a sample buffer take turns, so what one patch loads or records in a block is heard by
  another in the same block in every render
  ([#1686](https://github.com/yvanvds/yse-soundengine/issues/1686));
- so do sounds whose patches have the same name and share a `.value`, `.coll`, `.dict` or `.array`
  ([#1689](https://github.com/yvanvds/yse-soundengine/issues/1689));
- an object that starts right after its `clock <name>` message, such as a `.metro`, counts from its start
  ([#1688](https://github.com/yvanvds/yse-soundengine/issues/1688));
- what several patches send with `.s` in a block arrives in the same order in every render
  ([#1690](https://github.com/yvanvds/yse-soundengine/issues/1690));
- of several patches that set the tempo of one clock in a block, the same one wins in every render
  ([#1694](https://github.com/yvanvds/yse-soundengine/issues/1694));
- a `~sfplay` plays what another patch changes in its `~sflist` from the next block on, in every render
  ([#1695](https://github.com/yvanvds/yse-soundengine/issues/1695)).

These are the ones that were found, and each has a test. An object that lets sounds share something new can
add one.

## The old way

**`YSE::reverb` stays beside zones, unchanged.** Presets, `Demo05_Reverb`, the C API and patches keep working
and sound the same. Of the three ways:

| | Why, or why not |
| --- | --- |
| **Left beside it** | It is another thing: one reverb for the whole mix, that takes on the settings of the places around the listener. For a game with one room at a time it is enough, and it costs one reverb |
| Built on zones | It would sound different: its reverb falls with the distance of the sound, follows the listener and changes slowly from room to room. A copy of that in zones is the old code with a detour |
| Marked as old | A warning for all who use it, without anything being wrong with it. It can still be done when zones have proven themselves |

- The documentation starts with zones and says when the old one is enough.
- Its code gets no new features, as [send_return_buses.md](send_return_buses.md) already says.
- **Do not use both on one mix.** The old one works on the channel that has `attachReverb()`. When
  that is the master, it gives the zones reverb a second time. `YSE::reverb` and a zone at the same time give one line in the log.
- The presets are shared. `REVERB_PRESET` and `REVERB::presetValues` are used by both.

## API

### C++

```cpp
YSE::zone cave;
cave.create("cave");
cave.sphere(Pos(0, 0, 0), 15).falloff(4).preset(REVERB_CAVE);

YSE::zone shrine;
shrine.create("shrine");
shrine.box(Pos(8, 0, 0), Pos(3, 2, 3)).falloff(1).priority(1).preset(REVERB_STONEROOM);

YSE::zone forest;
forest.create("forest");                       // everywhere, below all others
forest.preset(REVERB_PADDED);
```

| | |
| --- | --- |
| `create(name)`, `name()`, `valid()` | As a channel. The name also sets the tunings |
| `sphere()`, `box()`, `everywhere()`, `position()` | A shape can move and change while it sounds: a cabin on wheels |
| `falloff()`, `priority()`, `leak()`, `opening()`, `level()`, `distanceFade()`, `active()` | As above. `active(false)` stops the input; the tail rings on |
| `preset()`, `reverb(values)` | The built-in reverb |
| `bus()` | The return: inserts, meter, sends |
| `share(pos)` | The share of this zone in a point, for the host: which room is the player in |

And `channel::zones(level)` and `sound::zones(level)`. There is nothing to set on a synth: its notes do it.

- Setters come from the control thread and reach the audio thread as messages, in one block.
- **At most 32 zones at a time.** `create()` says so when they are used up. The buffers grow with the number
  of zones, in steps of 8, on the control thread. A program without zones has none of them and pays nothing.
- A host with a large world makes the zones around the player and takes away those that are far, as it does
  with the rest of the world. Taking one away cuts its tail, with the fade that a return has.

### C

`yse_zone_create`, `_destroy` and a function for each setter, next to `yse_reverb_*`, which stays.
`yse_zone_bus` gives a `YseChannel*` that the zone owns. `yse_channel_set_zones`, `yse_sound_set_zones` and
their getters. A preset is the enum that exists.

### The bus

`zone.<name>.level`, `.leak`, `.falloff`, `.radius`, `.fade` and `.position`; `channel.<name>.zones` and
`sound.<name>.zones`. The prefix `zone` is new and goes in the two documents on addresses.

### Patches

A patch that plays as a sound or as the voice of a synth feeds the zones **without a change**, since it is a
sound or a voice. A patch cannot write to `zone.x.level` directly, as it cannot to a channel now: its sends
stay under the name of the patcher, and the host or a script passes them on. One new object is worth it,
`.zone <name>`: a position goes in, the share comes out. A patch can then change with the room. It is the last
issue, and nothing waits for it.

## Cost

A prototype outside the tree, linked with the objects of the bench build (Release, gcc): the real
`DSP::panner`, `morphingReverb` and `plateReverb`, with the sends, the shares and the listener part as
described here. AMD Ryzen AI 9 HX 370, 48 kHz, blocks of 128 samples (2667 µs), one thread on one fast core.
Another build ran on the machine at the same time, with a load of 7 to 20 on 24 threads. So all variants ran
in turn, in 40 to 60 rounds of 50 to 200 blocks. The sends were measured in three runs and the reverbs in
five. The numbers are best times: for the sends the lowest of the runs or near it, for the reverbs those of a
run in the middle. The medians were mostly less than 10 % higher.

**What the sends add, µs per block:**

| Notes | Zones | Panner alone, 2 / 8 outputs | Each in one zone | Each in two | Each in all |
| --- | --- | --- | --- | --- | --- |
| 32, still | 2 | 1.1 / 3.0 | 0.4 | | |
| | 4 | | 0.4 | 0.8 | 1.5 |
| | 8 | | 0.5 | 0.8 | 3.1 |
| 32, moving | 2 | 4.7 / 11.3 | 1.1 | | |
| | 4 | | 1.2 | 1.6 | 2.1 |
| | 8 | | 1.4 | 1.9 | 3.8 |
| 128, still | 2 | 4.6 / 12.3 | 1.7 | | |
| | 4 | | 1.7 | 3.0 | 6.0 |
| | 8 | | 1.7 | 3.3 | 12 |
| 128, moving | 2 | 18.6 / 46 | 4.8 | | |
| | 4 | | 4.8 | 5.7 | 8.6 |
| | 8 | | 5.5 | 7.5 | 15 |

- **Per note 0.015 µs when it stands still and 0.04 µs when it moves.** That is a quarter to a third of its
  panner in stereo, and less with more outputs, since the sends are mono.
- Memory: 512 bytes per zone, for each synth and each voice slice.
- For comparison: 32 VA voices take 125 µs in themselves, and 32 sine voices 6.
- The number of zones that a note is in counts, not the number that there is. That is what the falloff is for.
- The shares of 128 moving notes take 1.6 µs with 2 zones, 3.8 with 8 and 12 with 32.

**What a zone adds, µs per block:**

| | 2 outputs | 6 | 8 |
| --- | --- | --- | --- |
| Its reverb | 6.7 | 19 | 25 |
| The listener part, inside / outside | 0.04 / 0.2 | 0.14 / 0.35 | 0.2 / 0.5 |
| Asleep: a look at the mask of zones in use | not measured | | |

**So the zones that sound are the cost, and not the notes.** 128 moving notes, 8 zones, each note in two of
them, and three zones that sound: 28 µs in stereo, 1.1 % of the block, and 84 µs with 8 outputs, 3.1 %. With
all eight zones: 63 µs and 212 µs, 2.4 % and 8 %.

Not measured: a phone. The code is of the kind of the panner and the reverb of today, so the ratios should
hold.

## Limits

| Limit | What would take it further |
| --- | --- |
| A zone has one shape. A cave with a bend is two zones, with two reverbs | A list of shapes in a zone, with the highest share. Only the function for the share changes |
| Rooms are not coupled. No sound goes through a door by itself | Doors as objects between two zones. Until then the host wires a send, and sets `leak` |
| A wall does nothing to the direct sound | Occlusion by the host, as now |
| What leaks is softer, but not duller | A low pass on the leak, set by the host per zone |
| A listener in a house hears the cave with the wall of the cave only | The product of both leaks |
| The effects of a channel are not in the zones | Sends of the channel, or the effect on the notes |
| Reflections do not depend on the place in the room | A model of the room: another engine |
| 32 zones, and all that are heard run at once | A limit on those that sound, the loudest first, as for sounds |
| The reverb does not turn with the head | A reverb with directions, such as ambisonics |
| No virtual state per note | A budget for voices, apart from zones |

## For the maintainer to judge

Matters of taste. Each has a default here and none changes the design:

- How much leaks out: 0.25, -12 dB at the edge.
- How far a zone reaches: a falloff of 2.
- How loud the reverb is: the wet value of the preset, with the dry sound untouched. The cave is then as loud
  as the note at 1.9, a room only at 13. The old reverb adds about 3.5 dB more wet, and turns the dry sound of
  the cave down by 4.4 dB.
- `ChannelGui()` and `ChannelMusic()` feed no zones.
- `everywhere` follows the distance fully (1), other zones not at all (0).
- Whether `YSE::reverb` is marked as old later. The [vision](../project_vision.md) keeps it "until then".
- The name. MPE has zones too, and the documents of the old reverb use the word. `space` is free.

## The work, in order

Each part is one issue. They are **not filed yet**: the design is read first. 1 and 3 stand on their own, and
2 needs only #1672. 4 needs 1 and 2. After 4 the rest goes in order, except where it says so.

### 1. The shares of a point

- **Result:** `ZONE::table` and its two functions, the shares of a point and the distance to each shape, and
  `DSP::zoneSender`, which makes ramps of them and adds a buffer to the buses. No engine around it.
- **Test:** inside, in the falloff and outside, for each shape and a box that is turned. The shares never pass
  1, for 10 000 random points in random zones. A higher priority takes first, equal ones divide, `everywhere`
  gets the rest. Halfway between two zones both gains are 0.71. A jump of place gives a line over the block. A
  zone in the place of one that is gone starts at 0. Nothing is computed when nothing moved. A benchmark with
  32 and 128 notes and 2, 4 and 8 zones.
- **Files:** new `YseEngine/zone/zoneTable.*`, new `YseEngine/dsp/zoneSender.*`, `Tests/zone/`, `Bench/dsp/`,
  `PROJECT_OVERVIEW.md`.

### 2. A reverb for a zone

After #1672, for `clear()` and `silence()`.

- **Result:** `DSP::MODULES::zoneReverb`: wet only with the early reflections in it, one line for all outputs,
  tunings from a seed. Presets and the change between them as in `morphingReverb`, which does not change.
- **Test:** the tank is that of `morphingReverb` with the same tunings, sample for sample. The early
  reflections come at their time and gain. No two outputs are alike, for 1000 seeds with 8 outputs. The same
  seed gives the same samples. The level is the same with 2, 6 and 8 outputs, within 0.5 dB. After `clear()`
  the output is that of a new one. Memory below 2 MB with 8 outputs. No allocation in `process()`. A
  benchmark next to the other two.
- **Files:** new `YseEngine/dsp/modules/zoneReverb.*`, `YseEngine/internal/reverbDSP.*`, `Tests/dsp/`,
  `Bench/dsp/`.

### 3. Returns on more than one thread

- **Result:** tasks that become ready together are offered to other threads, and count in the estimate of
  whether waking them is worth it.
- **Test:** the golden render is the same bit for bit for each number of workers. Eight returns with a reverb
  take at most 60 % of the time of one thread with 3 workers. A scene without returns is not slower. A send
  from a return to a return still waits. TSan.
- **Files:** `YseEngine/internal/renderScheduler.*`, `YseEngine/channel/channelManager.*`, `Tests/internal/`,
  `Tests/channel/`, `Bench/integration/`, `docs/design/render_scheduler.md`.

### 4. `YSE::zone`

After 1 and 2.

- **Result:** the class, its manager, its return with the reverb, the listener part, and sleeping. The input
  is what a channel sends to `bus()`; notes do not feed it yet.
- **Test:** the cases with a listener in the table of "What is heard", within 1 dB. The leak comes from the
  opening. A listener who walks out gives no step. A zone sleeps and wakes: no difference above -80 dBFS with
  one that does not, and the first sample of a note is there. A tail that was emptied does not come back.
  Making and removing zones while they sound. The 33rd zone. Another layout while it sounds. No allocation on
  the audio thread. TSan.
- **Files:** new `YseEngine/zone/zoneInterface.*`, `zoneImplementation.*`, `zoneManager.*`,
  `YseEngine/channel/channelManager.*`, `channelImplementation.*`, `YseEngine/yse.hpp`, `Tests/zone/`,
  `PROJECT_OVERVIEW.md`.

### 5. Sounds feed the zones they are in

- **Result:** zone buses in the voice slices and the channels, sends for each sound, `sound.zones()` and
  `channel.zones()`.
- **Test:** the cases of the table with a sound, direct and wet, within 1 dB. A channel that fades takes its
  reverb with it, also through a parent. A sound on the master. A relative sound feeds nothing, and with
  `zones(1)` the zone of the listener. A file with two channels. A sound that moves to another channel while
  it plays. A scene without zones is bit for bit as before, and not slower. The same render for each number of
  workers.
- **Files:** `YseEngine/sound/soundImplementation.*`, `soundInterface.*`, `YseEngine/channel/`, `Tests/zone/`,
  `Tests/channel/`, `Bench/integration/`.

### 6. Notes feed the zones they are in

- **Result:** each note of a synth has its sends, added up per zone in the synth.
- **Test:** one synth with a note in the cave and one in the house: each reverb gets only its own. A note that
  moves from one to the other. A steal, a note-off and a tail. A note with two outputs. A handler and
  `notePosition()`. A new note has its attack in the reverb. 128 notes in 8 zones add at most half of what the
  panners take, in stereo. A synth without zones is bit for bit as before. End to end: an offline render with
  32 notes in 4 zones is the same twice.
- **Files:** `YseEngine/synth/synthImplementation.*`, `YseEngine/sound/soundImplementation.*`, `Tests/synth/`,
  `Tests/zone/`, `Bench/integration/`, `docs/design/synth_core.md`.

### 7. Virtual sounds count with their reverb

After 5. It can go beside 6, apart from the entry for a synth.

- **Result:** `d'` as in "Virtual sounds", for sounds and for the loudest note of a synth.
- **Test:** with room for one sound, a note at 40 in the cave of the listener wins from a dry one at 15
  outside. Without zones the order is as before. The sends of a sound that stops fade, and its tail rings. A
  sound that comes back gives no click.
- **Files:** `YseEngine/internal/virtualFinder.*`, `YseEngine/sound/`,
  `YseEngine/synth/synthImplementation.*`, `Tests/sound/`.

### 8. The C API and the bus

After 5.

- **Result:** `yse_zone_*`, the `zones` functions for channels and sounds, and the addresses.
- **Test:** each function with good and bad arguments and NULL. The bus of a zone cannot be destroyed by the
  host. Each address, and one of a zone that is gone. A scene in C sounds as the same one in C++.
- **Files:** new `YseEngine/c_api/yse_zone.cpp` and `include/yse_c/yse_zone.h`, `yse_channel.*`,
  `yse_sound.*`, `Tests/system/`, `docs/design/named_bus_addressing.md`, `live_coding_dsl.md`.

### 9. Documentation, a demo and sounds to judge

After 6 and 8.

- **Result:** a tutorial "Zones", with a cave, a shrine and a house; the reverb tutorial says which of the two
  is for what; the pages of the classes. A demo in which the listener walks. Sounds for the maintainer: a
  melody of which each note is in another room, a walk out of the cave while it rings, and the levels of the
  presets.
- **Test:** `python yse.py docs`; the sounds are for listening.
- **Files:** `documentation/`, `Demo.Windows.Native/`, `README.md`.

### 10. `.zone` in the patcher

After 4. Nothing waits for it.

- **Result:** an object that gives the share of a named zone in a position.
- **Test:** a position in, in the falloff and out of a zone. A zone that is made later, and one that is gone.
  Its notes pass `python yse.py docs`.
- **Files:** `YseEngine/patcher/`, `Tests/patcher/`, `documentation/source/_data/patcher_notes/`.

**Not in this epic:** doors and rooms that are coupled, walls that dampen the direct sound, reflections that
depend on the shape of a room, a reverb with directions, a virtual state per note, and changes to
`YSE::reverb`.
