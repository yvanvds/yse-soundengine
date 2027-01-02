# Patcher time: domain clocks and timers

How patcher objects reach the engine's [domain clocks](../../PROJECT_OVERVIEW.md#12b-domain-clocks)
and `timerThread` without locking on the audio callback. User-facing behaviour is in
[documentation/source/patcher/time.rst](../../documentation/source/patcher/time.rst). Moved out of
PROJECT_OVERVIEW.md by issue #890.

**Patcher domain clocks.** [patcher/time/clockBridge.h](../../YseEngine/patcher/time/clockBridge.h)
/ [.cpp](../../YseEngine/patcher/time/clockBridge.cpp) is the patcher's side of the [domain
clocks](../../PROJECT_OVERVIEW.md#12b-domain-clocks) (issue
[#688](https://github.com/yvanvds/yse-soundengine/issues/688)), and it exists for the reason the
file scheduler ([patcher_file_io.md](patcher_file_io.md)) does: `CLOCK::Manager().lookup(name)`
walks the manager's list under a mutex, and a patcher message handler cannot know it is off the
audio callback. So the bridge splits the problem where the lock is — `Bind(name, length)` claims a
slot from a fixed table with one CAS per slot (wait-free, a bounded `memcpy` of the name, refusals
counted rather than logged) and returns a permanent `Handle`, a pre-allocated per-slot
`threadPoolJob` does the `lookup` on the background pool (in an offline session `Bind` does it itself,
[#1688](https://github.com/yvanvds/yse-soundengine/issues/1688)), and `Beat(handle, beat)` is then two
acquire loads — the slot's clock pointer and `domainClock::beatPosition()`. Bindings are never
released, so there is no generation counter and no stale handle; `CAPACITY` bounds *clock names* per
patcher rather than objects, since `Bind` is idempotent by name. A resolved slot also keeps the
`shared_ptr` the lookup returned ([#707](https://github.com/yvanvds/yse-soundengine/issues/707)) —
that is what reconciles a permanent binding with a `destroyClock` that can arrive at any moment: the
clock stops advancing but cannot be freed under the binding, so `Beat` reads a frozen beat and a
wait armed on it simply never comes due. The share is taken on the pool and released in
`~clockBridge` after `WaitIdle`, so no refcount work lands on a read path. A name with no live clock
stays unresolved and `Beat` answers **false** (not zero), and `Poll` — called from the top of
`Calculate`, rate-limited — retries it, so a patch that names its clock before the host creates it
starts when the clock appears. Objects reach it through `pObject::Clocks()`. `messageScheduler`
consumes it: `ScheduleBangOnClock(target, tag, binding, beats)` arms the *same* slot with a beat
deadline instead of a block deadline — slot lifecycle, arm-order delivery, cancellation and
`GraphState` target re-resolution are untouched, only the deadline test differs — and a wait armed
before its binding resolved is baselined at `clockBridge::ResolveBeat`, i.e. the wait starts when
the clock starts existing. An object that keeps a grid or a count of its own (`.metro`, `.clocker`,
`.tempo`, `.seq`) takes the same beat as its baseline, so none is skipped when it starts right after
its `clock <name>` ([#1692](https://github.com/yvanvds/yse-soundengine/issues/1692)). `.qlist` is the first consumer: `clock <name>` reads the leading number
of a numeric cue as beats on that clock instead of milliseconds (`clock` alone goes back), so a cue
list follows tempo changes and ramps and holds where it stands when the domain pauses. The binding
is run-time state and is not saved with the patch. `.seq` is the second consumer
([#704](https://github.com/yvanvds/yse-soundengine/issues/704)) and a different shape of one: `clock
<name>` does not change what a stored number means — the tape stays milliseconds and a millisecond
`start` is untouched — it supplies the **ticks** of Max's `start -1`, one tick to 1/24 of a beat,
which is the MIDI clock Max's "48 tick messages per second" is at 120 BPM. So the sequence follows
the domain's tempo, a `tick` from the patch is ignored while a clock drives, and a bare `clock`
hands the ticks back. Its tick count is read off `Beat` at each wakeup rather than counted from the
wakeups themselves: a beat deadline is armed relative to the beat it was armed at but delivered at
the first block boundary past it, so counting deliveries would drop that overshoot every tick — and
above ~215 BPM, where a tick is shorter than a block, would cap the rate at one tick per block. The
arm is a polling rate; the clock is the time base. `.delay` and `.metro` are the third and fourth
consumers ([#705](https://github.com/yvanvds/yse-soundengine/issues/705)), and the first two where
`clock` is a **port** rather than an addition — Max's `setclock` names both objects explicitly. They
gain two independent things, as Max keeps them independent: `clock <name>` names the clock (bare
`clock` gives back Max's millisecond clock), and a *tempo-relative time* — a note value (`4n`,
`4nd`, `8nt`) or a tick count (`1440 ticks`) — is the delay/interval in beats instead of
milliseconds. The syntax is parsed by
[patcher/time/timeValue.h](../../YseEngine/patcher/time/timeValue.h), shared between the two for the
reason `pSelector` is shared: two objects reading one syntax must read it identically. The unit
travels with the *value*, not with the clock — any plain number puts the object back on
milliseconds, Max's "the number is stored as the number of milliseconds" — and `bars.beats.units`,
`quantize` and `transport` stay out because all three need a meter and a `domainClock` is a bare
beat accumulator with none. Three departures, all documented in the object headers: a bound clock
does **not** scale milliseconds (a `domainClock` has no millisecond scale, only beats), a
tempo-relative time with **no** clock bound does not fire at all (this patcher has no transport to
fall back on, and re-reading `4n` as 1 ms would be worse), and `.metro` decides which engine a run
uses — `timerThread` (through `timerBridge`, see **Patcher timers** below) for milliseconds, the
scheduler for beats — at the toggle, so a unit change reaches the next start. `.metro` carries
`.seq`'s drift lesson twice over: its bang count is `floor((beat - base) / interval)` read off the
clock, *and* each wakeup is armed at the **absolute** next grid point rather than one interval from
here. Both halves are load-bearing and both are pinned by tests that fail without them — the first
stops a sub-block interval capping at one bang per block, the second stops the wakeups clumping onto
every other block. That grid is also what decided
[#711](https://github.com/yvanvds/yse-soundengine/issues/711)'s question — `.metro` had only Max's
`int` of the four start/stop methods its left inlet documents, and `bang`, `float` and `stop` all
now route through the one `Toggle` path: a start (bang, or a non-zero `int`/`float`) cancels the
armed wakeup and takes a **new** `beatBase` at the beat the message landed on, which is Max's own
"the metro will re-start itself and begin scheduling subsequent bang messages from the moment we
triggered it" and the reason one button re-phases several metros into sync, while a stop (`stop`, or
a zero `int`/`float`) clears `beatOn`, cancels the wakeup and emits nothing. Neither edits a running
grid — a start replaces it whole, a stop retires it — so neither can disturb the two disciplines
above. The start bang stays synchronous, unlike `.delay`'s deferral: Max documents it as immediate,
and `outlet::Send*`'s send-depth ceiling
([#236](https://github.com/yvanvds/yse-soundengine/issues/236)) already bounds the
outlet-into-own-inlet cycle a `bang` method makes drawable.

**Two things at once.** A message of `.metro`, `.clocker`, `.tempo`, `.delay`, `.timepoint`, `.seq`, `.mtr` or `.qlist` can meet
another one, or a wakeup, on another thread. None may wait, and none may be dropped: a wakeup that gives up
is never armed again, so the object falls silent for good
([#1700](https://github.com/yvanvds/yse-soundengine/issues/1700),
[#1701](https://github.com/yvanvds/yse-soundengine/issues/1701),
[#1702](https://github.com/yvanvds/yse-soundengine/issues/1702)). So their state is behind an
[askGuard](../../YseEngine/patcher/time/askGuard.h). A message stores what it wants in atomics (is there a
run, which clock, which interval) and asks for it; the owner's `Arrange` brings the grid and the wakeup in
line with them, on this thread or, when another one has the guard, on that one as it lets go. A wakeup that
finds the guard held asks to come again in the next block. `Arrange` never sends. In `.seq`, `.mtr` and
`.qlist` this covers what starts, stops or drives a run; a message that edits the tape or the list, and a
`next`, is still dropped when it meets something. A step of `.mtr` or `.qlist` carries the number of its
walk, and a start and every armed step take a new number, so an old step does not play along with a new one.
What these two send is a copy from [sendTexts](../../YseEngine/patcher/sendTexts.h), one for each send that
is under way: two threads can be sending from one object at the same time.

Where every message counts, and not only the last wish, that is not enough: two note-ons are two notes.
`.flush`, `.sustain`, `.poly`, `.midiflush`, `~poly`, `.line`, `.bline`, `.thresh`, `.quickthresh` and `.bondo`
use [messageTurns](../../YseEngine/patcher/messageTurns.h) (#1702), and so do `.borax`, `.midiparse` and
`.mpeparse` ([#1704](https://github.com/yvanvds/yse-soundengine/issues/1704)). A message that finds the guard held waits
in a queue, and the thread that has the guard carries it out after its own, with its own `THREAD` and
as part of the event the message came in with. The guard is held while the object sends, so what goes out is
in the order in which the messages were taken. A message that comes back from downstream on the same thread
does not wait: each object decides what it does with it, as before. A wakeup is one bit beside the queue, so
it is never lost.

A message that waits keeps its `messageCause` too ([#1718](https://github.com/yvanvds/yse-soundengine/issues/1718)).
In a synth voice that decides who changes a store with a name: the voice for a note, the patch for a message that it
passed on to its voices ([patcher_voice.md](patcher_voice.md)). What is one bit beside the queue has a cause as well,
one for all bits together, which is that of the last. A wakeup always gets its own then. Only of the note-offs that
found no place, when one is of a note and another one was passed on, one can count as the other.

The places where messages wait are not in the object: each voice of a synth has its own copy of every object, and
a place is seldom needed. [waitingQueue](../../YseEngine/patcher/waitingQueue.h) shares them over the whole
process ([#1713](https://github.com/yvanvds/yse-soundengine/issues/1713)) and links them into a queue for each
object, which has 24 bytes for it. There are 1024 for a note or a number, and 512 of 640 bytes for a message with
bytes, text or a list in it, so a flood of long messages never takes the place of a note. That is 400 KB, and
memory only from the moment a place is used.

An object lets no more than a fixed number of messages wait, 16 to 128. So an object that gets more than it can
handle, or in which a thread is held up, leaves places for all others: it takes eight objects that are full at the
same moment to use every place. Where the oldest gives way, twice the number can wait while a thread is held up just
as it takes a message out, so then four can be enough. A message that finds no place is treated as one that finds the
queue of its object full, so the note objects below lose no note-off then either.

The queue is full only when more messages come in than may wait while the object is busy. Then the oldest message
gives way in `.line`, `.bline` and `.bondo`, where the last one counts, and `.thresh` and `.quickthresh` refuse the
value. When every place of the process is taken, and none of them by the object itself, there is no older message to
give way, and only then the new one is lost. The note objects drop a note-on, but never a note-off:
[noteTurns](../../YseEngine/patcher/midi/noteTurns.h) counts it for its key and sends it once the queue is
empty, so after the note-on it ends. A message of `.midiflush` that could end a note and finds no place
releases every note instead. What is lost is counted on `Dropped()`.

`.midiparse` and `.mpeparse` do that too, and there the bytes that were lost must not put the next ones out of
step. [byteTurns](../../YseEngine/patcher/midi/byteTurns.h) keeps what they would have left the decoder in: the
last status, and whether half of a pair came after it. As long as that waits to be read, nothing else goes into
the queue.

`.midiformat` and `.mpeformat` have no guard. A message is built on the stack, or from `sendTexts` when it is
long, and the channel is an atomic, so two threads can send at the same time. `.midiformat` refuses a message
that comes back from its outlet by looking at what its own thread is sending from
([sendingScope](../../YseEngine/patcher/midi/sendingScope.h)). `.sxformat` works the same way
([#1715](https://github.com/yvanvds/yse-soundengine/issues/1715)). The texts of both, 96 of 1 KB and 96 of 0.5 KB,
are shared by the whole process, as each voice of a synth has its own copy of the object. In `.midiformat` only a
raw list of more than three bytes needs one, so a note-off goes out also when all are in use (#1713). `.mtr` and
`.qlist` still have their own `sendTexts`, 11 KB and 38 KB: they keep a whole recording or list too, so that each
is about 190 KB anyway, and a voice seldom has one.

That does not do for `.rpnout`, `.nrpnout`, `.xctlout` and `.mpeconfig`, which send two to four messages for one
number: a device has one parameter selected, and when another thread selects its own in between, the value is
written to that one. They use `messageTurns` through [controlTurns](../../YseEngine/patcher/midi/controlTurns.h)
(#1715). 128 numbers can wait in each. When that is full the oldest gives way, so that a parameter ends at its last
value. It takes a host that sends a preset of more than that in a loop while the patch sends too.

The list objects (`.unpack`, `.pack`, `.pak`, `.join`, `.unjoin`, `.iter`, `.listfunnel` and `.zl`) take turns
in the same way, as a note often goes through them
([#1708](https://github.com/yvanvds/yse-soundengine/issues/1708)). Without a guard two lists that meet in
`.unpack` would both be sent, but in between one another, and a pitch would find the velocity of the other
note. Their messages are text, and each voice of a synth has its own copy of every object, so
[textTurns](../../YseEngine/patcher/textTurns.h) keeps what waits outside the object: 1024 places for the whole
process, linked into a queue for each object. One object gets at most 256 of them, so an object that gets more than
it can handle leaves places for a note in another one. The object itself has 80 bytes for its turns. A message that
finds no place is refused and counted on `Dropped()`.

The objects that make a text and send it (`.prepend`, `.append`, `.sprintf`, `.substitute`, `.combine`,
`.tosymbol`, `.fromsymbol`, `.spell`, `.tolower`, `.toupper`, `.atoi` and `.itoa`) take turns through
[textSender](../../YseEngine/patcher/textSender.h)
([#1710](https://github.com/yvanvds/yse-soundengine/issues/1710)). They had no guard, so two threads wrote in one
text. One thing differs from the list objects: a message that comes back from the outlet on the same thread is
carried out, inside the send that it came from. That send still hands its text to the objects that come after, so
the inner one has a text of its own: one of 128 places for the whole process, each with room for the longest text
that an object made so far asked for. That is about 70 KB in all with only a `.prepend`, and about 1.1 MB once
there is a `.substitute`. When every place is taken, the message is not sent and is counted on `Dropped()`.

The objects that pack a `.dict` or walk a `.dict` or an `.array` (`.dict.pack`, `.dict.unpack`, `.dict.iter`,
`.dict.route`, `.dict.serialize`, `.dict.print`, `.array.iter`, `.array.foreach`, `.array.group` and
`.array.routepass`) take turns through `textTurns` as well
([#1712](https://github.com/yvanvds/yse-soundengine/issues/1712)). These turns are for one object.

Two objects that use the same `.dict`, `.array`, `.coll` or `.value` can still meet in the store
([#1717](https://github.com/yvanvds/yse-soundengine/issues/1717)). A message can't be left there for the thread that is
busy, as with the turns: that thread can be in another patcher, and has nothing that keeps this one alive. So
there are three rules, in [storeLock](../../YseEngine/patcher/storeLock.h) and `textTurns::Again`:

- Objects that only read are in the store at the same time. The lock counts them.
- A change that needs no answer (a `set`, `append`, `insert`, `delete` or `clear` of `.dict` and `.array`, a value for
  `.value`, what `.dict.pack` packs) is left in the store as text. The thread that has the store makes it before it
  lets go. That touches only the store, so it does not matter which object left it. No new reader comes in before it
  is made, so a thread always reads what it has written. `.dict.pack` sends its reference at once.
- Any other message comes again. It stays in its own object, in front of what waits there, and the object sleeps: what
  comes in after it stays behind it. The patcher wakes it at the start of the next block, before the parameters and the
  values that are queued. A next message to the object is earlier, and in a patcher that nothing renders
  `System::update()` does it. The message is carried out from the start, so an object calls `Again` before it changes
  or sends anything. `.dict.slice` and the `dump` of `.coll` have done a part by then, and go on where they were
  (`Step`).

What came again is later than what the same thread sent after it by way of other objects. So a note that looks up its
pitch in a `.coll` that is busy starts at the next block; it takes its velocity along like any message that waits.
A message is still lost when 256 wait in its object or store already, or when its text is longer than 1280 characters,
and then it is counted on `Dropped()`. An object that is removed or rebuilt takes what waits in it along. In an
offline render the patches take turns at a store ([#1689](https://github.com/yvanvds/yse-soundengine/issues/1689)), so nothing waits
between two sounds.

`.table`, `.funbuff`, `.capture` and `.textfile` are not shared by name, and still have a flag of their own. So a
message for a `.table` or a `.funbuff` that comes just when the patch is saved does nothing, and so does one for a
`.textfile` that comes just when a `read` is done ([#1734](https://github.com/yvanvds/yse-soundengine/issues/1734)).

In most of the other objects with a state (`.if`, `.regexp`, `.match`, `.buddy`, `.coll`, `.table`, `.value`, `.dict`,
the `.array` family and more, each with `Turns()`) the inlets do it
([#1714](https://github.com/yvanvds/yse-soundengine/issues/1714)): an inlet hands what comes in to the
[objectTurns](../../YseEngine/patcher/objectTurns.h) of its object, before any handler runs. That keeps what waits
outside the object too, and carries out a message that comes back from an outlet at once, inside its send, as these
objects always did. So what they send has to be a text of that send alone (`turnText`): 96 places of 1280
characters for the whole process, about 123 KB, and 96 of 8 KB (787 KB) once there is a `.regexp`, `.match` or
`.matrix`, or a `.buddy` with more than five inlets. One thread gets at most 64 texts, so a cycle in one patch leaves
some for a note on another thread. A send that finds no text is left out, and counts as one that was nested too deep:
a cycle that branches ends by that count ([#1573](https://github.com/yvanvds/yse-soundengine/issues/1573)), also when
the texts run out before the depth does. `.if` and `.uzi` also work with the values that the event of the
message sent to their cold inlets.

None of that keeps together what comes in as two messages: a velocity on a cold inlet, and then the pitch that
plays with it. Between the two another thread can store the velocity of its own note, and a note-off goes out as
a note-on. In `.flush`, `.sustain`, `.poly`, `.borax`, `.stripnote` and `.makenote` the velocity is a
[coldInt](../../YseEngine/patcher/coldInt.h) ([#1705](https://github.com/yvanvds/yse-soundengine/issues/1705)).
A pitch gets the velocity that its own thread stored in the same event (`CurrentMessageEvent`), and without one
the last velocity of any thread. The event and not the thread decides: a thread that set the velocity once would
otherwise keep it whatever a slider does later, and a patch moves from one render thread to another. So what
belongs together has to be one event: a send from an outlet opens one for all of its cords, and a MIDI input for
each message it reports. Two calls from a host are two events. A host that is not the only one to play an object
sends the note as a list.

A pitch can also have to wait on its way there (#1705 and #1708 together): the velocity goes from `.unpack 0 0` straight
into `.flush`, and the pitch through an `.iter` in which another thread is busy. That thread carries the pitch out, and
never stored the velocity. So a message that waits takes along what its thread stored in the event so far (`waitingInts`
in [coldInt.h](../../YseEngine/patcher/coldInt.h)), and only when there is something. The whole process has 2560 places
for that, as many as there are messages that can wait in all objects together: without its own velocity a note-off can
go out as a note-on. While it is carried out (`carriedInts`), only that and what it stores itself counts. After it the
thread has its own values back, however many messages it carried out.

A velocity that has to wait is another matter: its pitch can be there first, as nothing may wait for it, and then
plays with the last velocity. So the velocity has to go straight to its inlet, or the note as one list through an
object that two threads share.

Other objects that take what belongs together over two inlets are no note objects
([#1709](https://github.com/yvanvds/yse-soundengine/issues/1709)). `.pack` and `.pak` have a row of cold inlets, and
their values are in the list that they send. A `coldRow` (also in coldInt.h) keeps the numbers that an event stored in
them, so the object itself needs no memory for it. When it sends, it compares those with its elements, and only when
another thread changed one it builds the list again with its own. A symbol element does not have this: there the last
value of any thread counts, and the documentation says to give each source its own `.pack`.

`.join`, `.sprintf`, `.combine`, `.prepend`, `.append`, `.substitute` and `.dict.pack` make one message of their inlets
as well ([#1720](https://github.com/yvanvds/yse-soundengine/issues/1720)), but keep a text for each. So
[coldTexts](../../YseEngine/patcher/coldText.h) is a `coldRow` that reads the number from a text and spells it again. An
inlet that still has the number of the event sends it as it was spelled, `007` for example. After a word or a list of more
than one item the event has no number there any more (`SetNone`), and then the last value of any thread counts, as with a
symbol element. A number that the object refuses, because it comes back from the outlet of a `.join` or `.dict.pack`, is
not kept for the event either.

`.zl`, `.tosymbol` and `.fromsymbol` do the same with the one value on their right inlet, the argument of the mode and the
separator ([#1737](https://github.com/yvanvds/yse-soundengine/issues/1737)). The lists that a `.zl` holds are not of an
event.

`.bag` adds a number or removes it by the flag on its cold inlet
([#1711](https://github.com/yvanvds/yse-soundengine/issues/1711)). The flag that an event stored goes along with the
number, from a `coldRow` of one inlet, and a list has its own. Without one, the last flag counts at the moment that the
number is carried out. That is why a flag takes turns too, through `textTurns` as every message of `.bag`: a number that
waits comes before the flag that its thread sent after it. What comes back from the outlet is carried out at once,
inside the send, except a `send` inside a `send`.

`.offer` uses its cold number once, and an x without one is a question. There it is not enough that an x finds the y
of its own event. A note-off is an x without a y, and when it takes the y that another thread just stored, the note is
stored again and never ends. So as long as an event goes on, its y is for that event alone
([coldOnce](../../YseEngine/patcher/coldOnce.h)), and only after it for the next x of any event, as two host calls
need. [openEvent](../../YseEngine/patcher/openEvent.h) knows when an event is over: its own thread is out of it
(`~messageEventScope`), and no message of it waits or is carried out by another thread, which `waitingInts` keeps
count of. Only events that store such a number are followed. Their places and those of the numbers, 256 of each, are
for the whole process. The messages of `.offer` take turns through `textTurns`, and what comes back from its outlet is
carried out at once, inside the send.

The number objects (`.+` and the rest of `patcher/math/`, the number boxes, the dials and the sliders) have no
guard and need none ([#1716](https://github.com/yvanvds/yse-soundengine/issues/1716)). They used to store the
number of the left inlet and read it back to send it, so of two notes that two threads transposed, one went out
twice and the other one not at all. Now the number that a message brought is the number that goes out, and nothing
else is read back. The right operand is a `coldFloat`, or a `coldNumber` where an int and a float differ (`.swap`):
a `coldInt` for a float, in the same ring per thread, that waits and is carried out in the same way. A number box
has to keep its number for the GUI, so there that is a `coldFloat` too, and the message sends the one of its own
event. An object with a state changes it in one atomic step and sends what its own step made of it: `.counter`,
`.accum`, `.slide`, `.peak`, `.trough`, `.change`, `.togedge`, `.histo`, `.incdec`, `.t`, `.led` and `.textbutton`.
So each bang counts and each edge is reported once. The results of two threads can still leave such an object in
another order than the one in which the state changed. That order takes a guard.

`.rslider`, `.xyslider`, `.nodes`, `.umenu`, `.radiogroup`, `.tab`, `~mstosamps` and `~sampstoms` also send
a text. They make it in a `sendTexts` of the process (`ProcessTexts` in
[sendTexts.h](../../YseEngine/patcher/sendTexts.h)). `.vexpr` stores lists of up to 256 numbers, which no ring can
hold, so it takes turns through `textTurns`. A list on one of its cold inlets is still that of whoever stored it
last.

**Signal objects on a clock.** [patcher/time/signalClock.h](../../YseEngine/patcher/time/signalClock.h)
/ [.cpp](../../YseEngine/patcher/time/signalClock.cpp) is the bridge's per-block reader for
signal objects (issue [#1278](https://github.com/yvanvds/yse-soundengine/issues/1278)): `~phasor`'s
`periodbeats` / `lock` / `transport` and `~sync`'s `transport` read a clock every block rather than
when a message asks. Binding happens in the owner's `SetParent`, on the control thread: the clock
is named by a string parameter, and a string parameter makes a live re-parse a rebuild, so the name
never changes under a rendering object. `CALC()` then reads `Beat` and `Tempo` (four acquire loads)
and hands them to [DSP::beatSpan](../../YseEngine/dsp/generators/beatSpan.hpp), which settles the
one question the bridge leaves open: which end of the block a reading is. `deviceManager` advances
the domain clocks *before* it renders a block (`renderOneBlock`, and `renderOffline` in the same
order), so the beat a renderer reads is the **end** of the block it is rendering, and the block
starts where the previous reading ended. Interpolating straight between the two keeps a locked ramp
continuous across blocks and exact at every boundary; a reading that does not continue the last one
(the first, one after a lost clock, or one after blocks went by unrendered) starts a block's worth
of the tempo back instead, so the ramp jumps once rather than racing through missed beats. A name
with no clock gives no reading and the ramps hold, which is the bridge's answer for waits too.

**Patcher timers.** [patcher/time/timerBridge.h](../../YseEngine/patcher/time/timerBridge.h) /
[.cpp](../../YseEngine/patcher/time/timerBridge.cpp) is `.metro`'s side of `timerThread`, and it
exists for the reason the file scheduler and the clock bridge above do (issue
[#718](https://github.com/yvanvds/yse-soundengine/issues/718)): every entry point `timerThread` has
is forbidden on the audio callback — `Add` takes a mutex and allocates two container nodes plus the
caller's `std::function`, `SetPeriod` takes the same mutex, and `ClearTimer` blocks on a condition
variable until an in-flight callback returns — and `.metro`'s toggle called all three straight from
a message handler, which a `.delay` wired into its left inlet puts on the callback. The engine is
unchanged (a millisecond metro is still a real OS timer at millisecond resolution, still ticking
while the engine is paused); what changed is the caller. Each `.metro` claims a slot for its
lifetime, a start / stop / retime writes *wanted* state into it — running or not, at which period,
since which start — and a per-slot pre-allocated `threadPoolJob` reconciles the timer to match. The
object picks the mechanism itself from `patcherImplementation::CallingThread`
([#690](https://github.com/yvanvds/yse-soundengine/issues/690)) rather than from the `THREAD` tag,
forwarding the tag unaltered: on the callback the request is wait-free and the pool does the locking
a hop later, off it the reconcile is inline, so a control-thread toggle keeps the exact timing and
the exact stop-means-stopped handshake it always had. The slot table is a process singleton rather
than an object member on purpose — the [#227](https://github.com/yvanvds/yse-soundengine/issues/227)
reclaimer frees retired objects *on the background pool* and `~threadPoolJob` joins, so an
object-owned job would spin its own destructor on the single worker already inside it — and
`Release` therefore never joins, it only takes the slot's mutex and does `ClearTimer`'s blocking
handshake, which a destructor may. The pool itself never waits for a tick
([#1525](https://github.com/yvanvds/yse-soundengine/issues/1525)): a tick runs the patch, and with it
host callbacks that may wait for the pool. The job cancels a timer and leaves a running tick to
finish; that tick holds a pin on the patcher, which is how the pool knows when it may free one
([patcher_graphstate.md](patcher_graphstate.md)). Nobody holds the slot's mutex while waiting for a
tick.

**Offline time.** In an offline session `timerThread` runs nothing by itself
([#1685](https://github.com/yvanvds/yse-soundengine/issues/1685)). Its time stands still until
`renderOffline()` moves it on by a block (`AdvanceOffline`), after the block is rendered. What comes due
in that block then runs on the calling thread, in order of time, and is heard in the next block, as on a
device. During a tick, time is the instant it was due. The background pool finishes what a tick asked for
before the next tick. `.clocker`, `.timer` and `.borax` read the same time, `timerThread::NowNs`, so what
they report agrees with the ticks. It never goes back, also not from one session to the next. Ticks of two
patchers at the same instant run in the order the patchers were made, as the order in which they were
armed depends on the render threads. A device session is not touched: there it is `steady_clock`, plus what
earlier offline sessions of the process rendered faster than real time.
