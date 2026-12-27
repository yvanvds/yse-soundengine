# Sampler disk streaming

Status: **built**. Designed in
[#1476](https://github.com/yvanvds/yse-soundengine/issues/1476), epic
[#1460](https://github.com/yvanvds/yse-soundengine/issues/1460), and built in
[#1570](https://github.com/yvanvds/yse-soundengine/issues/1570) (the file format in RAM and one way to
read) and [#1477](https://github.com/yvanvds/yse-soundengine/issues/1477) (streaming).

The sampler loaded every sample completely, which took 1.8 GB for the VCSL Steinway B. Now the start of each
sample of such an instrument stays in RAM, and the rest is read from the disk while a note plays.

Numbers marked *measured* come from a prototype outside the repository, made before any of this was built;
"now" in the text is the sampler of that moment. See [Measurements](#measurements). The rest is arithmetic
or a choice.

The code is in `YseEngine/synth/`: `samplePlan` (what stays in RAM, and loading it), `residentSample` (what
is there), `sampleStream` (the streams, the pool and its threads), `sampleFile` (what opens and decodes a
file for both) and the streaming part of `samplerVoice`.

## Decisions

| Question | Decision |
| --- | --- |
| What stays in RAM | The start of each sample (its *head*), equally long in playing time for all samples |
| How long | As long as fits the memory budget of the instrument, but at least 0.5 s |
| When streaming is used | When the samples do not fit the budget: 256 MB, or what the host gives |
| Format in RAM | 16-bit and 24-bit samples stay that; the rest is 32-bit float |
| Windows | One *stream* per layer that plays past its head: 65536 frames, from a pool for the whole process |
| Who fills them | Two threads of their own, 16384 frames at a time |
| Order | The stream that runs out first goes first |
| Loops | The loader follows the loop, so a stream holds the frames in the order they are played |
| Late data | The layer fades out in 5 ms, keeps its place, and fades in when there is data again |
| The host finds out | `system::sampleDropouts()` counts, and the log names the file |
| FLAC | Streamed like WAV |
| Ogg Vorbis, Opus, MP3 | Stay in RAM: a seek does not give the same samples |
| Offline | The voice waits for the disk. The render is the same as from RAM |
| 32 voices of 4 layers | 50 MB of windows, 34 MB/s from the disk, 4 % of a block on the audio side |

## What stays in RAM

A voice can start any sample at any moment, and it cannot wait for the disk. So the start of every
sample is in RAM, and it has to last until the first read for that note is done.

**At least 0.5 s.** When 128 layers start in the same block, with nothing in the page cache, the last
one had its first data after 82 to 117 ms (*measured*, two loader threads, NVMe). A head of 0.5 s leaves
0.38 s to spare there. It is also enough for a device that takes 2 ms for every open and every read
(0.34 s until the last one, *measured* with a delay put into each read), which a head of 0.25 s was not.

**The budget makes it longer.** All heads together get the budget of the instrument, and the length is
the same for all samples: the longest that fits. For the Steinway:

| Budget | Head |
| --- | --- |
| 56 MB (the minimum) | 0.5 s |
| 128 MB | 1.2 s |
| 256 MB (default) | 2.9 s |
| 1340 MB | everything |

One number thus covers all cases. If everything fits, everything is in RAM, as now. If it does not, more
memory means fewer reads, since a note that ends well within its head never touches the disk
(see [The order](#the-order)). A budget below the
minimum gives heads of 0.5 s and a line in the log with what they take. The budget does not make the
heads shorter than that: such an instrument would only seem to work.

**The length is playing time, not file time.** A sample played an octave up is read twice as fast. The
head of a sample is `length × file rate × ratio` frames. The ratio is the highest at which its regions can
play it: the top key, `transpose`, `tune` and `bend_up`, held between 1 and 4. In the two libraries it is
at most 1.5 in every large instrument. Without the limit of 4, one sample spread over the whole keyboard
would eat the budget. Such a sample just has less time from two octaves up.

**A head at every place a note can jump to.** That is the start of each region, so its `offset`, which
many VCSL regions have. It is also the frame after `loop_end` for a region with `loop_sustain`: at the
release the voice leaves the loop, and nobody knows when. Heads that overlap are one. A normal turn of a
loop needs none, because the loader sees it coming. Nothing is kept past the last frame that a region
plays.

A sample that would leave less than 16384 frames on the disk is kept whole, as far as its regions play it.
Many release samples are short enough for that, and need no rule of their own: they start from their head like
any other region.

### The budget

`samplerInstrument::load`, `samplerVoice::loadSFZ` and `sfzSampler::load` get a budget in bytes, 256 MB if
left out. In C it is a new function, `yse_sfz_load_budget`; `yse_sfz_load` uses the default. The two
extremes are the override: 0 streams everything past the shortest head, `SIZE_MAX` loads everything. A
`samplerConfig` and the patcher's `~sfizz` use the default.

256 MB because 249 of the 254 instruments of VSCO 2 CE and VCSL that load fit in it whole, in the format of
[the next section](#samples-keep-their-file-format), and so play as they do now. The five that do not are
three pianos and two files with the same timpani.

The budget is per instrument. A budget for the process was considered: a second instrument would then
have to shorten the heads of the first while it plays, or get what is left. A host that loads many
instruments can divide its own total, and asks with `samplerInstrument::memory()` and `size()`
(`yse_sfz_get_memory`, `yse_sfz_get_size`) what one takes and what it would take whole.

The windows are not part of it. Instruments share them, see [Streams](#streams).

## Samples keep their file format

A 16-bit sample is kept as 16-bit and a 24-bit one as packed 24-bit, interleaved, at most two channels.
Float files, 32-bit integers and the compressed formats that decode to float are 32-bit float. This also
holds for instruments that are not streamed.

- **It saves memory.** 18.4 GB becomes 11.6 GB over the 254 instruments, 1786 MB becomes 1340 MB for the
  Steinway.
- **It costs nothing.** The voice copies the frames of a block into a small float buffer and interpolates
  from there. That is faster than what it does now, because the ends and the loop are checked once per run
  of frames and not for each point (*measured*, µs for one stereo layer of one block):

| Ratio | Now | From float | From 16-bit | From 24-bit |
| --- | --- | --- | --- | --- |
| 1 to 1.7 | 1.0 – 1.3 | 0.7 – 0.8 | 0.6 – 0.7 | 0.7 – 0.8 |
| 4 | 1.5 – 1.8 | 0.9 – 1.0 | 0.7 – 0.8 | 1.0 |

- **It changes nothing.** 16 and 24 bits fit exactly in a float, and libsndfile makes the same float of
  them. The output was the same bit for bit in every test.

### One way to read

This copy is the only place where a voice gets its frames. It asks for a run of frames in playing order and
does not know if they come from a whole sample, a head or a stream. So a streamed layer has the same
interpolation, loop and end as one from RAM, because it is the same code. That is the reason to build
#1570 first, by itself.

At a high ratio one block needs many frames, so a block is split into runs of at most some 1000 source
frames, and the buffer has a fixed size.

One detail of the present output is kept: just after the jump back to `loop_start`, the point before it is
the recorded frame before the loop, not the last frame of the loop. A stream therefore keeps that one frame
of its sample in RAM.

## Streams

A **stream** is what one layer needs to read past its head: an open file, a ring of 65536 frames (a
*window*), and a few atomics. A layer takes one when it starts, if its region goes past what is in RAM, and
gives it back when it ends. Attack, release and `release_key` layers are the same here.

**One pool for the process.** The disk is one device, so the order of the reads has to be decided over all
instruments anyway. A window per layer of every voice was considered: a voice has 12 layers, so 32 voices
would take 200 MB, most of it never used. The pool has room for 512 streams. A loader thread allocates the
window the first time a stream is used, so the memory follows the most streams that ever played at once:
0.5 MB each at most, 256 MB for all. It is freed with the last streamed instrument.

**65536 frames** is 1.5 s at 44.1 kHz. Half of that worked as well on the test machine. The rest is for
a disk that is busy with something else.

**One file open per stream, not per sample.** The Steinway has 351 files, and an open one is a handle and,
for FLAC, a decoder. The loader opens the file for the first read (0.2 to 0.3 ms, *measured*) and closes it
when the stream comes back. A file with another length, rate or number of channels than at loading counts
as unreadable.

### Who fills them

Two threads, started with the first streamed instrument and stopped with the last.

- **Not the slow pool.** It has one worker, which also decodes whole files for sounds, clones voices and
  frees patchers. One long sound would silence every streamed note.
- **Two and not one.** One was enough for the amount (busy for 6 % of the time), but a single slow read then
  holds up everything. With two, a big chord also has its data sooner: 82 to 117 ms instead of 122 to 136
  (*measured*). Four gave 73 ms, which the head does not need, and more readers make a hard disk seek more.

They look for work every millisecond while a stream is in use, and every 5 ms otherwise, as the slow pool
does. The audio thread never wakes them, so it does not lock or make a system call.

### The order

Each voice writes in its stream how far it is and how fast it reads. A loader takes, of all streams with room
for 16384 frames, the one with the least playing time left. It reads that much, and looks again. A new note
has its head left and a high note runs through its window faster, so both go in the right place without a rule
of their own. The first read for a note is not before it has less than 1 s of its head left, or less than
16384 frames. So a note that ends before that never touches the disk. With heads of the minimum of
0.5 s the first read is due at once. Eight layers at 48 times their speed, whose windows last some 30 ms,
still had their data in time (*measured*).

16384 frames is 96 KB for a 24-bit stereo sample. Half of that takes almost as long to read (0.65 against
0.69 ms, *measured*), and twice that keeps the next stream waiting longer.

### Jumps and loops

The ring holds frames in playing order. The loader wraps at `loop_end` itself, so a loop is not a special
case for the voice.

A voice asks for "from this frame on, looping or not" when a note starts and when it leaves a
`loop_sustain` loop. It numbers these requests, and a loader puts the number with what it read, so data
for an old request is never played. `abstractSoundFile` does the same after a seek. What was read of the
loop up to its end stays valid when the voice leaves it. After that the loader goes on behind the head that
follows the loop.

A place in the ring counts the turns of the loop: it is the number of the frame plus the length of the loop
for every turn before. A loop that fits in the window is read once; the next turns are copies.

**A slur** (`synth::legato`) skips up to 10 s of the recording. If that ends inside the head, there is only
less head left: 0.4 s of 0.5 with the default of 0.1. If it ends past the head, the note is late in the
sense of the next section, by about one read. Holding the jump back to the head was considered, but then a
streamed instrument plays something else than one in RAM, also offline.

### Between the threads

- The voice claims a stream by popping it from a lock-free queue, as the thread pool uses. No allocation,
  no lock.
- The voice writes its position, the loader how many frames are ready. The loader never writes to frames
  the voice still needs, the one before its position included.
- When a layer ends, is stolen or is destroyed, the voice marks the stream as given back. A loader closes
  the file and puts the stream in the queue. The voice never waits for that.
- An instrument is freed after its voices, never on the audio thread. Its destructor waits until no loader
  works on one of its streams.
- The pool does not belong to a session. An instrument survives `System::close()`, and so do its streams.

A voice that the synth cuts off is told so with `dspVoice::takenAway()`
([patcher_voice.md](patcher_voice.md#a-voice-that-is-cut-off), #1479), and gives its streams back there.
`DSP::sfzSampler` calls it too, for `allSoundOff()` and for the voices of an instrument it replaces.

## When the disk is too slow

Before each block a voice looks whether its stream has this block and 10 ms more. If not, the layer fades
out in 5 ms, over frames it still has. So it never clicks.

It then plays silence but keeps its place: the position, the envelopes and the loop go on. The loader reads
from where the voice is at that moment, plus twice the time its last read took. When those frames are there,
the layer fades in over 5 ms. The other layers and voices do not notice.

Ending the note was considered. It is simpler, and right for a piano that has almost died away, but a held
string or organ note would be gone for good after one slow read. Waiting with the position, as a streaming
`sound` does, would put the note out of time.

The same happens when all 512 streams are in use, and when a file cannot be read any more. Then the layer
stays silent to its end, and the voice ends as it would have. While its head lasts, a layer without a stream
asks for one before each block.

**How the host finds out.** `system::sampleDropouts()` (`yse_system_sample_dropouts`) is the number of fades
since `init()`, over all instruments. A host shows a warning when it rises, as it does for
`missedCallbacks()`. A loader thread writes a line in the log, at most one per second, with the file and the
reason: a slow disk, no free stream or an unreadable file. What the host can do is give a larger budget.

## Which files are streamed

A stream starts with a seek, and what it reads there has to be what follows the head. With libsndfile 1.2.2,
1000 random seeks per file, compared with reading it from the start (*measured*):

| Format | Reads that differ | First read of a stream, cold |
| --- | --- | --- |
| WAV, 16-bit and 24-bit | none | 0.7 ms (24-bit, at most 0.9) |
| FLAC, with or without a seek table | none | 0.4 ms (at most 1.4) |
| Ogg Vorbis | 8 to 10 % | 0.5 ms |
| Opus | 36 %, all by less than -60 dB | – |
| MP3 | 0 to 4 % | 0.3 ms |

The time of a seek is no reason to treat a format differently, but its accuracy is. **Everything libsndfile
calls PCM or float is streamed, FLAC included. Vorbis, Opus and MP3 stay in RAM**, whole. They take part in
the budget first, and what is left is for the heads of the others. An instrument that goes over its budget
for this reason says so in the log. A library of that size in a lossy format is unusual, and converting it to
FLAC solves it.

FLAC costs little: it decodes at 2200 times real time (*measured*), so 128 streams take about 6 % of one
core. From a cold disk it was as fast as WAV, since there is less to read.

**An instrument loaded through custom IO** (`YSE::IO()`, `BufferIO`) stays in RAM too. With `BufferIO` the
file is in memory already. And the host may switch its reader off at any time after loading, which would
end every note.

## Offline

`System::renderOffline()` is faster than the disk, and must give the same result each time. While it runs,
a voice that misses frames waits for them, instead of fading. It may, since no device is waiting. The
loaders are threads of their own, so render workers can wait at the same time. There is no limit of 512
streams either: one that is not there is allocated.

So nothing is ever late offline, whatever the disk does. Only a file that cannot be read any more ends in
silence.

The voice does not decide this from the session: a `DSP::sfzSampler` also plays outside one, in a callback
of the host. `renderOffline()` sets a flag for as long as it runs. A host that renders an `sfzSampler` by
itself, not in real time, sets it on the sampler (`offline(true)`). The default is never to wait.

## The case: 32 voices with 4 layers

128 layers at once, stereo, 24-bit, 44.1 kHz:

| | |
| --- | --- |
| Heads of the Steinway, at the minimum / the default budget | 56 MB / 256 MB |
| Windows | 50 MB (67 MB for float files) |
| For comparison, all in RAM | 1786 MB now, 1340 MB in the file format |
| Read from disk | 34 MB/s in 344 reads per second |
| Reading on the audio thread, all layers | 0.1 ms per block of 2.7 ms |
| First data, nothing in the page cache | about 1.5 ms for one layer, 82 to 117 ms for the last of 128 |
| Loading, cold | 0.4 s, now 1.8 s |

`BM_SamplerVoice_32Voices4Layers` in `Bench/` renders it, from RAM and from the disk. The prototype ran
without a late block, also with a new sample for each layer every second on average (70 MB/s, since
a stream fills its window for a note that ends early), and beside a write of 3 GB. 512 streams at once
worked as well, at 144 MB/s.

**Other disks** were imitated by a delay in every open and every read, so take these as an indication:

| Delay | Result, heads of 0.5 s |
| --- | --- |
| 1 or 2 ms (slow flash, a USB stick) | 128 layers |
| 5 ms | too slow for 128 |
| 12 ms, one reader (a hard disk) | 16 layers; 32 drop out |

A hard disk is thus enough for a piano line, not for an orchestra. Larger heads help there, with the budget.

## Rejected

- **`abstractSoundFile`.** It has one playhead per file, and two buffers of a second in float. One per layer
  would need another way to start from a head, loop inside a region, and release a loop, and it fills through
  the slow pool.
- **Mapping the files into memory.** The first touch of a page that is not there makes the audio thread wait
  for the disk. It does not work for FLAC either.
- **Blocks shared between voices**, kept by sample and position. Two voices that play the same sample would
  read it once. The page cache of the system does that already, and blocks with several readers need counting
  and a rule for which one goes.
- **Shorter heads for quiet or rare samples.** Nobody knows which they are, and the shortest head decides if
  a chord is on time.

## What each issue does

| Issue | Part |
| --- | --- |
| #1570 | Samples in their file format, the block reader. Went first |
| #1477 | Heads and the budget, streams, loader threads, late data, the counter, offline, the C API, the benchmark |

**Not in this epic:** streaming through custom IO, a budget for the process, and Vorbis, Opus or MP3 from
disk.

## Measurements

Made on 27 December 2026 with a prototype outside the repository, built with gcc -O3 and libsndfile 1.2.2.
AMD Ryzen AI 9 HX 370, Linux 7.3, NVMe SSD (MTFDKBA1T0QGN), btrfs. The machine was in use, with a load of
1 to 9 on 24 threads.

- **Libraries.** VSCO 2 CE and VCSL at the commits in `content/pack-manifest.cmake`, parsed with the engine's
  own parser. 254 of the 258 `.sfz` files load
  ([#1475](https://github.com/yvanvds/yse-soundengine/issues/1475)). Only one instrument has loop markers.
- **Disk.** The files of the Steinway that last over 4 s, dropped from the page cache first
  (`POSIX_FADV_DONTNEED`), and 160 of them as FLAC.
- **Streaming.** Streams, loaders and order as described here, against a clock of 128 frames at 48 kHz.
  128 layers with different samples, 3 to 12 s per run. The layers were read, not mixed into sound.
- **Same as from RAM.** 40 renders each of a 16-bit WAV, a 24-bit WAV and a FLAC file, at ratios from 1/4 to
  4, with random heads, offsets and loops, a third of them `loop_sustain` with a release at a random moment.
  Every sample of the first channel was equal. Of 40 renders of an Ogg Vorbis file 5 were not, which led to
  the table above.
- **Loading.** `samplerInstrument::load()` for the Steinway, against reading all headers and then heads of
  2.9 s.
