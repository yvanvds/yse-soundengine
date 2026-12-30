C ABI (language bindings)
=========================

libYSE ships a flat ``extern "C"`` API alongside the C++ one, folded into the
same shared library by the ``YSE_BUILD_C_API=ON`` CMake option (default on).
It exists so language bindings — Dart FFI, Python ctypes, etc. — can consume
``libyse.dll`` / ``libyse.so`` without C++ ABI compatibility.

Single entry point:

.. code-block:: c

   #include "yse_c/yse_all.h"

This umbrella header pulls in every subsystem header below. The headers
compile as C99 or later, and as C++. Several of them forward-declare the same
handle type; each of those typedefs sits behind a ``YSE_C_HANDLE_<Type>``
guard, so a strict C99 compiler never sees one twice. The test build compiles
every header, and ``yse_all.h``, as ``-std=c99 -pedantic-errors``.

The first half of this page is a guide: the rules every function follows, in
one place, so a binding can be written against them. The second half is the
reference, generated from the headers. The patcher has its own guide,
:doc:`/patcher/c_api`.

.. _c-api-guide:

Guide
-----

A first session
~~~~~~~~~~~~~~~

.. code-block:: c

   #include <stdio.h>
   #include "yse_c/yse_all.h"

   int main(void) {
     YseSystem* sys = yse_system_get();           /* borrowed: never destroyed */

     yse_system_request_sample_rate(sys, 48000);  /* before init; 0 clears it */
     if (yse_system_init(sys) != YSE_OK) {         /* YSE_ERR_AUDIO_DEVICE: no device opened */
       fprintf(stderr, "init: %s\n", yse_last_error());
       return 1;
     }

     YseSound* snd = yse_sound_create();          /* owned: a handle, not yet a sound */
     YseStatus st = yse_sound_load_file(snd, "drums.ogg", yse_channel_master(), 1, 0.8f, 0);
     if (st != YSE_OK) {
       /* snd is still a live handle: its calls are no-ops until a load works */
       fprintf(stderr, "load (%d): %s\n", (int)st, yse_last_error());
     } else {
       yse_sound_play(snd);
     }

     for (int frame = 0; frame < 600; ++frame) {
       yse_system_update(sys);                    /* same thread as init, once per frame */
       yse_system_sleep(sys, 16);
     }

     yse_sound_destroy(snd);
     yse_system_close(sys);
     return 0;
   }

``yse_system_init()`` returns ``YSE_OK`` only when a stream on the default
output device is running. With no device, or one that refuses the stream, it
returns ``YSE_ERR_AUDIO_DEVICE`` and leaves no session behind; call
``yse_system_init_offline()`` to run the engine without a device.
:doc:`/intro/sessions_and_devices`
covers sessions, sample rates and devices, and :doc:`/intro/threading`
explains what ``yse_system_update()`` does on your thread.

Handles and ownership
~~~~~~~~~~~~~~~~~~~~~

Every object crosses the ABI as a pointer to an opaque struct (``YseSound*``,
``YseChannel*``, …). The comment on each typedef says which of these kinds
it is:

.. list-table::
   :header-rows: 1
   :widths: 22 78

   * - Kind
     - Rule
   * - **Owned**
     - You created it with a ``yse_<type>_create*`` function, and you release
       it with the matching ``yse_<type>_destroy``. The library never frees
       it for you. Every destroy function accepts ``NULL``.
   * - **Borrowed**
     - The engine owns it: the singletons (``yse_system_get``,
       ``yse_listener_get``, ``yse_log_get``), the pre-built channels
       (``yse_channel_master`` and its siblings), the global reverb, and the
       device descriptors from ``yse_system_get_device``. Never destroy one.
   * - **Owned by a parent**
     - A ``YsePHandle`` belongs to its ``YsePatcher``. Remove it with
       ``yse_patcher_delete_object``; it goes away with the patcher.
   * - **Reference-counted asset**
     - ``YseSfzInstrument`` and ``YseDx7Bank``. A synth keeps its own share,
       so you may destroy the handle right after handing it over, and before
       or after ``yse_system_close()``. A double destroy, or a call on a
       destroyed handle, is logged and ignored instead of crashing. No other
       handle type has this protection.

**Destroy a handle with its own type's function.** A ``YseSound*`` goes to
``yse_sound_destroy``, a ``YseDspObject*`` to ``yse_dsp_object_destroy``,
and so on. The handles are distinct C types, so passing one to another type's
destroy needs a cast and is undefined behaviour. Two handle types cover a
family, and each family has one destroy for all its members:

- ``yse_dsp_buffer_destroy`` releases every ``YseDspBuffer``, whichever of the
  four constructors made it. The handle remembers its constructor, so destroy
  frees the right object
  (`#662 <https://github.com/yvanvds/yse-soundengine/issues/662>`_).
- ``yse_dsp_object_destroy`` releases every effect, including a patcher
  insert. Destroying an insert never destroys the patcher it wraps.
- ``yse_dsp_processor_destroy`` releases every ``YseDspProcessor``, the
  standalone signal processors of the MSP port (a ``yse_dsp_one_pole_create``
  filter, a ``yse_dsp_svf_create`` filter, …).

**Lifetimes that you enforce.** Several calls keep a pointer to an object you
own, and the library does not track it. The object must outlive its user:

- A ``YseDspBuffer``, ``YseDspMultiBuffer`` or ``YsePatcher`` loaded into a
  sound must outlive the sound. Destroy the sound first. A buffer may be
  destroyed as soon as ``yse_sound_destroy`` returns: no update has to run in
  between
  (`#1337 <https://github.com/yvanvds/yse-soundengine/issues/1337>`_).
- A synth attached to a sound, or connected to a ``YseMidiIn`` or MIDI file,
  must outlive that connection.
- An effect set with ``yse_sound_set_dsp`` or ``yse_channel_set_dsp`` is
  borrowed by the sound or channel: the audio thread reads it. Detach it
  (``set_dsp(..., NULL)``) or destroy the owner before destroying the effect.
  The effect may be destroyed as soon as that call returns: no update has to
  run in between
  (`#1636 <https://github.com/yvanvds/yse-soundengine/issues/1636>`_).
- A patcher insert borrows its patcher. The voices of
  ``yse_synth_add_voices_patcher`` do not: the patcher and the synth may be
  destroyed in either order.

``yse_system_close()`` frees the engine's side of every sound and channel,
but never your handles. Bus taps and subscriptions stop firing at close and
do not come back after a new init; release them and create new ones.

Handles and loaded objects
~~~~~~~~~~~~~~~~~~~~~~~~~~

A handle that is not ``NULL`` is not necessarily usable yet. A ``YseSound*``
from ``yse_sound_create`` is an empty shell until a ``yse_sound_load_*``
call succeeds. Until then, and after a failed load, its setters and transport
calls do nothing and its queries return 0
(`#579 <https://github.com/yvanvds/yse-soundengine/issues/579>`_). They never
crash. ``yse_sound_is_valid()`` returns 1 only once a load has succeeded, so
it tells the two states apart. Channels, synths, reverbs and SFZ instruments
have an ``_is_valid`` function too; it returns 1 only when a live engine
object stands behind the handle.

The general rule for a ``NULL`` handle is the same:

- A ``void`` function (a setter, ``play``, ``stop``) does nothing.
- A query returns 0, false or ``NULL``. Where 0 is itself a real answer the
  header names a sentinel instead, for example ``YSE_PATCHER_ID_NONE``.
- A function that returns ``YseStatus`` returns ``YSE_ERR_INVALID_HANDLE``.

A dangling handle (one you already destroyed) is not detected, except for
the reference-counted assets above. Clear your own pointer when you destroy.

The DSP subclass contract
~~~~~~~~~~~~~~~~~~~~~~~~~

``YseDspBuffer`` stands for four engine classes that form one chain:
``buffer`` ← ``drawableBuffer`` ← ``fileBuffer`` ← ``wavetable``. The chain
has no virtual functions, so the library cannot check at run time which one
a handle is. Functions for a subclass (``yse_dsp_buffer_draw_line``,
``yse_dsp_buffer_load_file``, ``yse_dsp_wavetable_create_saw``, …)
``static_cast`` the handle and trust you
(`#582 <https://github.com/yvanvds/yse-soundengine/issues/582>`_):

- A handle works with the functions of its own class and of every class
  above it. A wavetable handle may be drawn on and filled; a file buffer
  handle may be drawn on.
- Passing a handle to a function of a class *below* it (a plain
  ``yse_dsp_buffer_create`` handle to ``yse_dsp_wavetable_create_saw``) is
  undefined behaviour. The call returns ``YSE_OK`` and writes through the
  wrong type.

.. code-block:: c

   YseDspBuffer* wt = yse_dsp_wavetable_create(2048);
   yse_dsp_wavetable_create_saw(wt, 32, 2048);  /* wavetable entry point: fine */
   yse_dsp_buffer_draw_flat(wt, 0, 16, 0.0f);   /* drawableBuffer is above it: fine */
   yse_dsp_buffer_fill(wt, 0.0f);               /* buffer is above it: fine */
   yse_dsp_buffer_destroy(wt);                  /* one destroy for all four */

   YseDspBuffer* plain = yse_dsp_buffer_create(2048, 0);
   /* yse_dsp_wavetable_create_saw(plain, 32, 2048);   undefined behaviour */
   yse_dsp_buffer_destroy(plain);

A binding enforces this by remembering which constructor made each handle,
for example with one wrapper class per subclass. The effect handles in
``yse_dsp_modules.h`` follow the same contract: ``yse_dsp_object_*``
functions accept any effect, and a module's own setters (such as
``yse_dsp_lowpass_set_frequency``) need a handle from that module's
constructor.

``YseDspProcessor`` is the exception: its handle remembers its class, and a
processor function checks it
(`#1173 <https://github.com/yvanvds/yse-soundengine/issues/1173>`_). Passing a
``yse_dsp_lores_create`` handle to ``yse_dsp_reson_set_q`` is treated like
passing ``NULL``: the setter does nothing, a getter returns 0 and a process
function returns 0 samples.

.. _c-api-dsp-processors:

Signal processors
~~~~~~~~~~~~~~~~~

The ``YseDspProcessor`` headers (``yse_dsp_processor.h`` and one header per
category, such as ``yse_dsp_filters.h``) wrap the standalone ``YSE::DSP``
classes behind the patcher's ``~`` objects. The engine never runs a
processor. You call it on your own sample arrays, on any thread, for
offline rendering, for analysis, or inside your own audio callback:

.. code-block:: c

   YseDspProcessor* lp = yse_dsp_lores_create();
   yse_dsp_lores_set_cutoff(lp, 800.0f);
   yse_dsp_lores_set_resonance(lp, 0.5f);
   yse_dsp_lores_process(lp, in, out, 512);  /* out may be in itself */
   yse_dsp_processor_destroy(lp);

- A process function takes ``length`` samples from each input array and
  writes ``length`` to each output. It returns ``length``, or 0 when the
  handle or a required array is ``NULL`` (nothing is written).
- Any length is accepted. The engine classes work in blocks of 128 samples,
  so a longer array is processed as consecutive blocks of 128.
- Processing and setters allocate nothing and take no lock, so they are safe
  on a real-time thread. Constructors allocate. Use one handle from one
  thread at a time.

.. _c-api-dsp-filter-design:

The filter-design toolkit in ``yse_dsp_filter_design.h``
(`#1296 <https://github.com/yvanvds/yse-soundengine/issues/1296>`_) uses the
same handle for classes that process no samples: ``filterDesign`` designs
Butterworth and Chebyshev filters, ``filterResponse`` computes the curves of a
cascade, and ``filterBands`` and ``zPlane`` hold the state of a filter editor.
Their lists of coefficients, roots and curves are copied out in the
``snprintf`` style. A list getter returns the size of the whole list and
writes as many whole entries as your array holds, so you can call it with
``NULL`` and 0 first to size the array:

.. code-block:: c

   YseDspProcessor* d = yse_dsp_filter_design_create();
   yse_dsp_filter_design_set_order(d, 6);
   yse_dsp_filter_design_set_frequency(d, 800.0f);
   yse_dsp_filter_design_design(d);
   unsigned int n = yse_dsp_filter_design_get_coefficients(d, NULL, 0);
   float* c = malloc(n * sizeof(float));
   yse_dsp_filter_design_get_coefficients(d, c, n);
   yse_dsp_biquad_cascade_set_coefficients(cascade, c, n);

.. _c-api-dsp-oscillators:

The oscillators, noise generators and phase shapers in
``yse_dsp_oscillators.h``
(`#1297 <https://github.com/yvanvds/yse-soundengine/issues/1297>`_) follow the
same rules. A generator has no audio input, so its process function takes only
an output array and the settings it reads as numbers. ``_process_signal``
variants read every setting per sample from your arrays instead. The noise
generators take a seed, so a render can be repeated exactly:

.. code-block:: c

   YseDspProcessor* saw = yse_dsp_bl_saw_create();
   yse_dsp_bl_saw_process(saw, 220.0f, out, 512);
   YseDspProcessor* pink = yse_dsp_pink_noise_create();
   yse_dsp_pink_noise_seed(pink, 42u);
   yse_dsp_pink_noise_process(pink, noise, 512);

A few outputs that the engine keeps per 128-sample block cross as optional
second arrays that cover the whole call. The ``pulseTrain`` onsets are 1 at
each onset sample, and the ``sampleCounter`` carry is the wrap count. Pass
``NULL`` when you don't need them. ``yse_dsp_cycle_set_table`` borrows your
array instead of copying it, so the array must outlive the table.

.. _c-api-dsp-envelopes:

The envelopes, ramps and sequencers in ``yse_dsp_envelopes.h``
(`#1298 <https://github.com/yvanvds/yse-soundengine/issues/1298>`_) take their
segment and breakpoint lists as parallel arrays of targets, times and curves.
Their events are polled, not called back. A call such as
``yse_dsp_adsr_get_finished`` reports what happened during the whole of the
last process call, so you check it after each one. The ``eventSequencer``
copies the events it fires into an array of ``YseDspEventFiring`` that you
pass in, each with its sample offset in the call and its text:

.. code-block:: c

   const float targets[] = {1.0f, 0.0f};
   const float times[] = {10.0f, 200.0f};
   YseDspProcessor* line = yse_dsp_line_segments_create(0);
   yse_dsp_line_segments_set(line, targets, times, 2);
   yse_dsp_line_segments_process(line, out, NULL, 512);
   if (yse_dsp_line_segments_get_finished(line)) { /* the list ran out */ }

   YseDspEventFiring fired[16];
   YseDspProcessor* seq = yse_dsp_event_sequencer_create(0, 0);
   yse_dsp_event_sequencer_add(seq, 0, 0.5f, "note 60", 7);
   yse_dsp_event_sequencer_set_play(seq, 1);
   yse_dsp_event_sequencer_process(seq, phase, fired, 16, 512);
   unsigned int n = yse_dsp_event_sequencer_get_fired(seq);

.. _c-api-dsp-phasor-toolkit:

The phasor toolkit in ``yse_dsp_phasor_toolkit.h``
(`#1299 <https://github.com/yvanvds/yse-soundengine/issues/1299>`_) reads a
0..1 ramp, usually a phasor's output, and derives rhythm from it: swing,
subdivisions, step ramps, impulses at listed phases, step counts, breakpoint
functions, sample and hold memories and particles. A second output such as
a step index or a remaining time is an optional array, and each class has a
``_process_sample`` call for a per-sample loop. A list setter takes an array
and a count; a count of 0 clears the list.

To follow a beat clock, read a beat span once per block of at most 128
samples with the beat and tempo your transport gives at the end of that
block, then hand the span to ``yse_dsp_phasor_process_span`` or
``yse_dsp_clock_follower_process_span``. The span call writes the span's
length, so the output array needs room for it. The clock follower's taps,
clicks, ticks and MIDI clock bytes are gathered over the whole process call.
The clock bytes go into an array of ``YseDspClockByte`` that you pass in:

.. code-block:: c

   YseDspProcessor* span = yse_dsp_beat_span_create();
   YseDspProcessor* ramp = yse_dsp_phasor_create();
   /* Each block: the clock's beat at the end of the block, and its tempo. */
   yse_dsp_beat_span_read(span, beat, bpm, 128);
   yse_dsp_phasor_process_span(ramp, span, 4.0, 1, 0.0f, phase, 128);

   YseDspClockByte clock[64];
   YseDspProcessor* follower = yse_dsp_clock_follower_create();
   yse_dsp_clock_follower_tap(follower);
   yse_dsp_clock_follower_process(follower, out, clock, 64, 512);
   unsigned int sent = yse_dsp_clock_follower_get_clock_bytes(follower);

.. _c-api-dsp-operators:

The signal operators in ``yse_dsp_operators.h``
(`#1300 <https://github.com/yvanvds/yse-soundengine/issues/1300>`_) cover
arithmetic the buffer operators leave out (reversed subtraction and division,
remainder), bit manipulation, comparison, minimum and maximum, rounding,
folding and scaling, trigonometry, polar conversion, unit conversion and the
lo-fi effects (bitcrusher, downsampler, overdrive). A binary operator's
``_process`` call takes its right operand as one number and its
``_process_signal`` call as an array. The stateless operators also have a
handle-free ``_value`` call that takes every setting as an argument:

.. code-block:: c

   YseDspProcessor* gate = yse_dsp_compare_create(YSE_DSP_COMPARE_GREATER);
   yse_dsp_compare_process(gate, in, 0.5f, out, 512);

   float db = yse_dsp_amp_to_db_value(0.5f); /* about -6 */
   float y = yse_dsp_scale_value(x, 0.f, 1.f, 20.f, 20000.f, 3.f, YSE_DSP_SCALE_MODERN);

.. _c-api-dsp-analysis:

The analysers and meters in ``yse_dsp_analysis.h``
(`#1301 <https://github.com/yvanvds/yse-soundengine/issues/1301>`_) measure a
signal rather than change it: direction, edges, a Schmitt trigger, spikes,
zero crossings, peaks, moving averages, minimum and maximum, BS.1770 loudness,
YIN pitch, a sample store, and the four classes a host draws from: a level
meter, an oscilloscope capture, a spectrum analyser and plot data. What the
engine reports per 128-sample block (rises, crossings, peak reports, finished
meter windows) is gathered over the whole process call: a count getter, plus
the positions in an optional array you pass in with its capacity.

The drawing classes let one other thread read while the analysing thread
runs. The analysing thread processes and publishes; a reader thread copies
the newest published frame out with ``yse_dsp_level_meter_read``,
``yse_dsp_scope_capture_acquire``, ``yse_dsp_spectrum_analyzer_acquire`` or
``yse_dsp_plot_data_acquire`` and ``yse_dsp_plot_data_held_subplot``. A reader
call never waits for the analysing thread, takes no lock and allocates
nothing, and a frame it holds is never overwritten. The header says which call
belongs to which thread:

.. code-block:: c

   /* The audio thread. */
   yse_dsp_level_meter_process(meter, in, 512);
   yse_dsp_spectrum_analyzer_process(spectrum, in, 512);

   /* The UI thread, while the audio thread goes on. */
   YseDspLevelReading level;
   yse_dsp_level_meter_read(meter, &level);

   YseDspSpectrumFrame frame;
   float bins[YSE_DSP_SPECTRUM_DEFAULT_SIZE / 2 + 1];
   unsigned int count = yse_dsp_spectrum_analyzer_acquire(spectrum, &frame, bins, 2049);

.. _c-api-dsp-delay:

The delay lines and shifters in ``yse_dsp_delay.h``
(`#1302 <https://github.com/yvanvds/yse-soundengine/issues/1302>`_) are a comb
filter, a sample-counted delay, a pitch shifter, a frequency shifter, a
retune (autotune) with its tuning, and a delay line that any number of taps
read. A line and its taps are the one exception to "any length": they work one
block of at most ``YSE_DSP_DELAY_LINE_BLOCK`` (128) samples at a time, because
a tap reads relative to the line's last ``begin_block``. That is what lets a
tap read before or after the block's write and give the same output, so
feedback through a line works. A tap names its line on every call and does not
hold it. A retune's notes are a tuning handle of their own, copied in:

.. code-block:: c

   YseDspProcessor* line = yse_dsp_delay_line_create(500.f, 0);
   YseDspProcessor* tap = yse_dsp_delay_tap_create();
   for (unsigned int o = 0; o < frames; o += 128) {
     yse_dsp_delay_line_begin_block(line);
     yse_dsp_delay_tap_process(tap, line, 250.f, echo + o, 128);
     /* mix echo back into the input here for feedback */
     yse_dsp_delay_line_write(line, in + o, 128);
   }

   YseDspProcessor* notes = yse_dsp_tuning_create();
   const float major[6] = {200.f, 400.f, 500.f, 700.f, 900.f, 1100.f};
   yse_dsp_tuning_set_notes(notes, major, 6);
   YseDspProcessor* autotune = yse_dsp_retune_create(YSE_DSP_PITCH_BASIC);
   yse_dsp_retune_set_tuning(autotune, notes);
   yse_dsp_retune_process(autotune, voice, out, NULL, 512);

.. _c-api-dsp-dynamics:

The dynamics processors in ``yse_dsp_dynamics.h``
(`#1302 <https://github.com/yvanvds/yse-soundengine/issues/1302>`_) are a
brickwall lookahead limiter, a multiband compressor, a mixer fader on a log
taper and a real-time normalizer. The limiter and the multiband compressor
take several channels as planar arrays: an array of channel pointers and a
count. A ``NULL`` entry, or a channel past the count, reads as silence and is
not written. Their gain reduction getters report the deepest reduction over
the whole call, not just its last 128-sample block.

.. _c-api-dsp-sample-buffers:

The shared sample buffers in ``yse_dsp_sample_buffer.h``
(`#1303 <https://github.com/yvanvds/yse-soundengine/issues/1303>`_) are the
memory behind Max's ``buffer~``: a multichannel block of samples that the host
and patches share by name (``~buffer drums`` and
``yse_dsp_sample_buffer_acquire("drums", NULL)`` are the same buffer). A
``YseDspSampleBuffer`` is one share of a reference-counted buffer, not the
buffer itself: the buffer lives while any handle, bound processor, sample
reader or writer, sample set or patch holds it, so destroying a handle never
frees samples something still reads. Loads, resizes, edits and file I/O are
control-thread calls; the engine publishes each change in one atomic store and
frees old storage on a control thread, so a reader never sees half a change
and the audio thread never frees memory. A sample reader or writer (a
``YseDspProcessor``) is one claim to read or write a buffer from the audio
thread, allocation- and lock-free. ``yse_dsp_sample_set_*`` mirrors
``polybuffer~``: numbered buffers ``kit.1``, ``kit.2``, ... loaded one file at a
time or a folder at once.

.. _c-api-dsp-sampling:

The processors in ``yse_dsp_sampling.h`` play, record and read those buffers:
``~play`` and ``~groove`` players, a recorder, ``~peek`` / ``~poke`` /
``~index`` access, table and transfer-function lookups, a wavetable reader, a
FIR filter with taps from a buffer, a stutter, the offline time stretcher and
a waveform display's state. A class that reads a buffer block after block
binds it with its ``set_buffer`` and holds its own share; ``set_buffer`` may
run on a control thread while the audio thread processes, and is taken at the
next process call. A call that touches a buffer once (``sampleAccess``,
``stutter`` copy, ``waveformView`` mouse, ``plotData``'s buffer frame) takes a
sample reader or writer for that call. ``cycle`` reads a buffer as its table
through ``yse_dsp_cycle_set_buffer``:

.. code-block:: c

   YseDspSampleBuffer* drums = yse_dsp_sample_buffer_acquire("drums", NULL);
   yse_dsp_sample_buffer_read(drums, "loop.wav", 0.f, -1.f, 0); /* control thread */
   YseDspProcessor* play = yse_dsp_groove_player_create(2);
   yse_dsp_groove_player_set_buffer(play, drums);
   yse_dsp_groove_player_set_loop(play, YSE_DSP_GROOVE_LOOP_ON);
   yse_dsp_sample_buffer_destroy(drums); /* the player keeps its own share */

   float* outs[2] = {left, right};                         /* audio thread */
   yse_dsp_groove_player_process_speed(play, 1.f, outs, 2, NULL, frames);

.. _c-api-dsp-streaming:

The processors in ``yse_dsp_streaming.h`` work on files rather than buffers:
``fileStreamPlayer`` streams sound files from disk with cues (``~sfplay``,
with ``YseDspFileStreamCues`` as the shared cue table of ``~sflist``),
``filePlaylist`` plays a list of clips (``~playlist``), ``fileRecorder``
records to a file (``~sfrecord``) and ``sfzSampler`` plays an SFZ instrument
(``~sfizz``). Each has a control side that opens files and an audio side that
plays, and the two may run on two threads at once. The control calls that
open a file are file tasks: the call copies its arguments into one of the
processor's ``YSE_DSP_FILE_TASK_CAPACITY`` slots and returns at once with a
task id, the engine's background file thread makes the engine call, and the
host learns the result by polling ``yse_dsp_file_task_poll``, which never
waits. A processor's tasks run one at a time in submission order. A finished
task keeps its slot until its result is polled; a task submitted without an
id is detached and frees its slot when it finishes.
``yse_dsp_file_task_dropped`` and ``yse_dsp_file_task_failed`` count the
refusals and the failures. What the audio side lets go is freed, and what a
recorder records is written, by a background job the process call queues, so
the ``collect`` calls are only needed to free at a moment of the host's
choosing. A standalone processor is not in a patch: names are opened as
given, and a ``YsePatcherPathResolverCallback`` is not asked.

.. code-block:: c

   YseDspProcessor* sf = yse_dsp_file_stream_player_create(2);
   unsigned int task = 0;
   yse_dsp_file_stream_player_open(sf, "song.wav", &task);    /* control thread */
   /* ... later, without waiting: */
   if (yse_dsp_file_task_poll(sf, task, NULL) == YSE_DSP_FILE_TASK_DONE)
     yse_dsp_file_stream_player_play(sf, 1);                  /* the audio side */

   float* outs[2] = {left, right};                            /* audio thread */
   yse_dsp_file_stream_player_process(sf, outs, 2, NULL, frames);

.. _c-api-dsp-routing:

The routing classes in ``yse_dsp_routing.h``
(`#1305 <https://github.com/yvanvds/yse-soundengine/issues/1305>`_) are a
selector that picks one of several inputs or sends one input to one of several
outputs (``selector~`` / ``gate~``), a mixing matrix with a ramped gain at every
crosspoint (``matrix~``), and the voice allocator behind ``.poly`` and
``~poly``. Their channels are planar arrays, as for the dynamics processors: a
``NULL`` entry, or a channel past the count, is a silent input, and an output
past the class's channels is written as silence. The allocator's busy and skip
tests are flag arrays indexed by voice. The named signal buses behind
``~send`` / ``~receive`` are not wrapped: they run one block per tick of the
engine's own render clock, which a standalone processor does not have.

.. code-block:: c

   YseDspProcessor* mix = yse_dsp_mix_matrix_create(2, 2, 1.f);
   yse_dsp_mix_matrix_connect(mix, 0, 1);          /* input 0 to output 1 */
   yse_dsp_mix_matrix_set(mix, 1, 0, 0.5f);        /* ramped over 10 ms */
   const float* ins[2] = {a, b};
   float* outs[2] = {left, right};
   yse_dsp_mix_matrix_process(mix, ins, 2, outs, 2, frames);

.. _c-api-dsp-spectral:

The spectral classes in ``yse_dsp_spectral.h``
(`#1305 <https://github.com/yvanvds/yse-soundengine/issues/1305>`_) are the
streaming transforms of ``fft~`` / ``ifft~``, the short-time Fourier transform
with its analysis and synthesis halves and their frame clock, ``vectral~``,
and the frame processors of a phase vocoder: ``framedelta~``,
``frameaccum~``, ``frameaverage~``, ``framesmooth~``, ``frame~``,
``framesnap~``, ``gizmo~`` and ``fbinshift~``. A frame crosses as a
``YseDspStftFrame``, the run of bins it holds. ``yse_dsp_stft_process`` calls
the host's ``YseDspStftFrameCallback`` on the calling thread, inside the call,
for every frame that completes; the callback may change the bins in place, and
hand the frame to a frame processor:

.. code-block:: c

   static void YSE_C_CALLBACK shift(YseDspStftFrame* frame, void* user) {
     yse_dsp_spectral_pitch_shift_process_in_place((YseDspProcessor*)user, frame);
   }

   YseDspProcessor* fx = yse_dsp_stft_create(1024, 4, 0, 0);
   YseDspProcessor* up = yse_dsp_spectral_pitch_shift_create(1.5f, 1024);
   yse_dsp_stft_process(fx, in, out, frames, shift, up);

Errors
~~~~~~

Functions that can fail in a way you need to know about return
``YseStatus``. Loaders and constructors that return a handle return ``NULL``
on failure instead.

.. list-table::
   :header-rows: 1
   :widths: 36 64

   * - Status
     - Meaning
   * - ``YSE_OK`` (0)
     - Success.
   * - ``YSE_ERR_INVALID_HANDLE``
     - The handle argument was ``NULL``. That is all it means: it is never a
       type check, and a handle of the wrong subclass is not reported (see
       above). One call adds a case, and says so:
       ``yse_synth_fm_set_patch`` also returns it for a synth that has no FM
       voice group.
   * - ``YSE_ERR_INVALID_ARGUMENT``
     - A ``NULL`` or empty string, an out-of-range index, a duplicate name,
       lengths that do not match.
   * - ``YSE_ERR_NOT_INITIALIZED``
     - The call needs a running engine, for example a bus publish before
       ``yse_system_init``.
   * - ``YSE_ERR_FILE_NOT_FOUND``
     - A sound file could not be loaded.
   * - ``YSE_ERR_AUDIO_DEVICE``
     - ``yse_system_open_device`` could not open the setup you gave it. The
       running stream is left alone.
   * - ``YSE_ERR_MIDI``
     - The MIDI backend refused the call, or the build has no MIDI device
       support where the call needs it.
   * - ``YSE_ERR_UNSUPPORTED``
     - The platform cannot do this for any input: a MIDI virtual port
       (``yse_midi_in_open_virtual``, ``yse_midi_out_open_virtual``) on
       Windows MM, which has none, or on a build without MIDI device support.
   * - ``YSE_ERR_EXCEPTION``
     - The engine threw a C++ exception. The library catches it at the ABI
       boundary and reports it as this status.
   * - ``YSE_ERR_GENERIC``
     - Any other failure.

**The last error.** ``yse_last_error()`` returns a message about the most
recent failure:

- Every error status except ``YSE_ERR_INVALID_HANDLE`` comes with a
  message, and so does a constructor or loader that fails and returns
  ``NULL``. A ``NULL`` handle may return ``YSE_ERR_INVALID_HANDLE`` without
  one. Test the status first, and read the message second.
- A ``void`` function that catches an exception also records the message,
  though it has no status to return.
- The message is kept per thread. A failure on another thread never
  overwrites yours.
- A successful call does **not** clear it. The message stays until the next
  failure on the same thread, or until you call ``yse_clear_last_error()``.
  Reading ``yse_last_error()`` after a call that returned ``YSE_OK`` can show
  an old message.
- The returned pointer belongs to the library and is valid until the next
  ``yse_*`` call on the same thread. Copy the text if you keep it.

Strings
~~~~~~~

Strings are NUL-terminated UTF-8 in both directions. Strings you pass in are
copied before the call returns unless the header says otherwise. Strings come
back in one of three ways:

- **Into your buffer, snprintf-style.** Functions shaped
  ``size_t f(..., char* buf, size_t cap)`` write at most ``cap - 1`` bytes and
  a NUL, and return the full length. Pass ``buf = NULL, cap = 0`` to ask for
  the size first. A return value of ``cap`` or more means the text was cut
  short. On a ``NULL`` handle they write an empty string and return 0.
- **Owned by the library.** ``yse_version()``, ``yse_last_error()`` and the
  patcher metadata getters return ``const char*`` that you never free.
- **Owned by you.** ``yse_patcher_get_metadata_json()`` returns a ``char*``
  that you release with ``yse_free_string()``. Callbacks that pass you a
  string you own say so, and name the function that frees it (see
  `Callbacks`_).

Bound-checked getters
~~~~~~~~~~~~~~~~~~~~~

Getters that take an index check it against the matching count, so a count
that changed since you read it cannot make them read out of bounds
(`#565 <https://github.com/yvanvds/yse-soundengine/issues/565>`_,
`#581 <https://github.com/yvanvds/yse-soundengine/issues/581>`_):

- ``yse_system_get_device(sys, i)`` returns ``NULL`` and sets the last error
  when ``i`` is not below ``yse_system_num_devices()``. An offline session
  lists no devices until ``yse_system_refresh_devices()`` enumerates them
  (`#1026 <https://github.com/yvanvds/yse-soundengine/issues/1026>`_), and
  a refresh replaces the list, so device pointers from before it are stale.
- The device descriptor getters (channel names, sample rates, buffer sizes)
  return an empty string or 0 for an index out of range, the same as for a
  ``NULL`` descriptor.
- The MIDI device name getters return an empty string for an ``id`` with no
  device, so a name that is not empty always means a real port.

A ``NULL`` descriptor is accepted too, so a loop over devices needs no extra
checks:

.. code-block:: c

   unsigned int n = yse_system_num_devices(sys);
   for (unsigned int i = 0; i < n; ++i) {
     YseDevice* dev = yse_system_get_device(sys, i);  /* borrowed; NULL if i is stale */
     char name[128];
     size_t len = yse_device_get_name(dev, name, sizeof name);
     printf("%u: %s%s\n", i, name, len >= sizeof name ? " (truncated)" : "");
   }

Threading
~~~~~~~~~

The C API follows the engine's threading model, described in
:doc:`/intro/threading`. In short:

- Call ``yse_system_init``, ``yse_system_update`` and ``yse_system_close``
  from one thread, the **control thread**, and make the object calls from
  there too. The functions marked "control thread" in the headers (clocks,
  clips, bus subscriptions, ``yse_midi_in_connect_synth``,
  ``yse_patcher_set_name``, …) must be called from it.
- The patcher is the exception: several of your threads may drive one
  patcher at once. See :doc:`/patcher/realtime`.
- Never call the library from a real-time audio callback of your own.
- ``yse_last_error()`` is per thread, so read it on the thread that made the
  failed call.

Callbacks
~~~~~~~~~

Callback typedefs carry ``YSE_C_CALLBACK``, which fixes the calling
convention (``__cdecl`` on Windows, nothing elsewhere). Declare your
functions the same way or use the typedef. Except for the synth note hook,
every callback comes with a ``void* user_data`` that the library passes back
untouched. Installing a new callback replaces the old callback and
``user_data`` together: no call ever receives one install's callback with
another's ``user_data``. A call already in progress on another thread may
still finish with the old pair, so keep the old ``user_data`` alive until it
has.

Each callback runs on a known thread:

.. list-table::
   :header-rows: 1
   :widths: 30 32 38

   * - Callback
     - Thread
     - Rules
   * - ``YseLogCallback`` (``yse_log_set_callback``)
     - Whichever engine thread logged: the control thread, the background
       pool, a MIDI thread, a render worker while it starts. Never the audio
       thread.
     - You own ``msg``; release it with ``yse_log_free_message``. Calls are
       one at a time, under the engine's log lock, so they never overlap.
       Do not call the library from inside it (see below). Do not block.
   * - ``YseOcclusionCallback`` (``yse_system_set_occlusion_callback``)
     - The thread that calls ``yse_system_update()``.
     - May lock, allocate and query a physics engine. The positions are
       copies, valid for the call only.
   * - ``YseBusTapCallback``, ``YseBusSubCallback``
     - The control thread: inline for a publish made on it, otherwise during
       ``yse_system_update()``.
     - Every pointer is valid for the call only. Copy what you keep. Create
       and release taps and subscriptions on the control thread; then none
       fires after the release returns.
   * - ``YseScriptErrorCallback``
     - The thread that calls ``yse_system_update()``. On a build without
       Python, inside ``yse_python_run_script``.
     - The traceback is valid for the call only.
   * - ``YsePatcherSendCallback``
     - The thread that sent the message: yours for a ``yse_patcher_pass_*``
       call, the patcher timer thread for a ``.metro``. Never the audio
       thread.
     - You own ``address`` (and ``s`` with it); release it with
       ``yse_patcher_free_message(address)``. ``yse_patcher_destroy`` waits
       for calls in progress, so do not destroy the patcher from inside its
       own callback.
   * - ``YsePatcherPathResolverCallback``
       (``yse_patcher_set_path_resolver``)
     - The engine's background file thread. Never the audio thread.
     - You own ``name`` (and ``object_type`` with it); release it with
       ``yse_patcher_free_message(name)``. Answer with
       ``yse_patcher_resolve_reply`` from any thread, inside the callback or
       later; the file job waits parked. See :doc:`/patcher/files`.
   * - ``YseMidiInRawCallback``, ``YseMidiInParsedCallback``
     - RtMidi's input thread for that port.
     - Return quickly. You own the raw callback's ``bytes``; release them with
       ``yse_midi_in_free_message``. The parsed callback transfers nothing.
       Do not call ``yse_midi_in_connect_synth`` from inside either.
   * - ``YseSynthNoteCallback`` (``yse_synth_set_note_callback``)
     - The thread that renders the synth: the audio thread or a render
       worker.
     - Real-time rules: no allocation, no locks, no I/O, no library calls.
       There is no ``user_data``; reach your state through globals.

**The log callback must not call back into the library.** The engine holds
its log lock while your callback runs. A call that logs, or one that takes
the same lock (``yse_log_send_message``, ``yse_log_set_callback``,
``yse_log_set_logfile``), waits for that lock on the thread that already
holds it, and the program hangs. Most ``yse_*`` functions can log, so the safe
rule is: copy or queue the message, free it, and return.

.. code-block:: c

   static void on_log(char* msg, void* user_data) {
     FILE* out = (FILE*)user_data;
     fprintf(out, "%s\n", msg);    /* no yse_* call in here except the free below */
     yse_log_free_message(msg);    /* the callback owns msg */
   }

   yse_log_set_callback(yse_log_get(), on_log, stderr);

Language bindings that marshal callbacks asynchronously (Dart's
``NativeCallable.listener``, for one) are the reason several callbacks hand
you an allocated copy: the string is still valid when your handler runs
later, and you free it there.

MIDI channel numbers
~~~~~~~~~~~~~~~~~~~~

The API counts MIDI channels in two ways. ``yse_midi_out_*`` and the parsed
MIDI input callback use the wire value, 0 to 15. The synth calls, clip events
and the ``channel_filter`` of ``yse_midi_in_connect_synth`` use 1 to 16, and
0 there means every channel. MIDI channel 1 is therefore 0 on a
``yse_midi_out_*`` call and 1 on a synth or clip call.

Changes since v2.4.0
~~~~~~~~~~~~~~~~~~~~

The C ABI breaks once, with v3.0. Update a v2.4.0 binding for these changes.

**Signatures that changed:**

.. list-table::
   :header-rows: 1
   :widths: 44 56

   * - Function or type
     - Change
   * - ``yse_patcher_init``, ``yse_patcher_parse_json``
     - ``void`` → ``YseStatus``. Malformed JSON now returns an error, and
       parsing before init returns ``YSE_ERR_NOT_INITIALIZED``.
   * - ``yse_system_create_clock``, ``yse_clip_bind``
     - ``int`` (1 = success) → ``YseStatus`` (0 = success). **The meaning of
       0 is reversed.**
   * - ``yse_channel_get_name``
     - Returned ``const char*``; now copies into your buffer, snprintf-style.
   * - ``yse_run_script``, ``yse_set_script_error_callback``
     - Renamed ``yse_python_run_script``,
       ``yse_python_set_script_error_callback``.
   * - ``yse_bus_tap_cb``, ``yse_bus_sub_cb``, ``yse_script_error_cb``
     - Renamed ``YseBusTapCallback``, ``YseBusSubCallback``,
       ``YseScriptErrorCallback``.
   * - ``yse_free_string``
     - Moved from ``yse_patcher.h`` to ``yse_common.h``. Same symbol.
   * - ``yse_system_open_device``
     - Returns ``YSE_ERR_AUDIO_DEVICE`` when the engine refuses the setup; it
       used to return ``YSE_OK``.

**Functions added:**

.. list-table::
   :header-rows: 1
   :widths: 30 70

   * - Area
     - Functions
   * - Session
     - ``yse_system_request_sample_rate``,
       ``yse_system_get_requested_sample_rate``,
       ``yse_system_set_channel_configuration``,
       ``yse_system_set_render_threads``, ``yse_system_get_render_threads``,
       ``yse_system_get_active_render_threads``, ``yse_block_size``,
       ``yse_randomize``, ``yse_random_seed``,
       ``yse_system_set_occlusion_callback``,
       ``yse_device_setup_get_output_channels``
   * - Named bus
     - ``yse_bus_publish_bang`` / ``_int`` / ``_float`` / ``_string`` /
       ``_list``, ``yse_bus_subscribe``, ``yse_bus_unsubscribe``,
       ``yse_sound_set_name``, ``yse_channel_set_name``
   * - Sounds and buffers
     - ``yse_sound_load_multi_buffer``, ``yse_dsp_multi_buffer_create`` /
       ``_destroy`` / ``_get_channel_count``, ``yse_dsp_buffer_add_buffer`` /
       ``_sub_buffer`` / ``_mul_buffer`` / ``_div_buffer``,
       ``yse_dsp_buffer_copy_from``, ``yse_dsp_buffer_swap``,
       ``yse_dsp_buffer_get_file_sample_rate``, ``yse_buffer_io_exists``,
       ``yse_buffer_io_remove``
   * - Effects and reverb
     - ``yse_dsp_underwater_create`` / ``_set_depth`` / ``_get_depth``,
       ``yse_dsp_object_get_next``, ``yse_reverb_preset_get_values``,
       ``yse_reverb_preset_morph``
   * - Patcher
     - ``yse_patcher_set_name``, ``yse_patcher_get_name``,
       ``yse_patcher_set_container``, ``yse_patcher_get_container``,
       ``yse_patcher_subpatcher_inlets`` / ``_outlets``,
       ``yse_patcher_set_send_callback``, ``yse_patcher_free_message``,
       ``yse_phandle_get_gui_value_count``,
       ``yse_phandle_get_gui_value_at``,
       ``yse_phandle_gui_value_is_settable``
   * - Synth, MIDI and music
     - ``yse_synth_note_on_note``, ``yse_synth_note_off_note``,
       ``yse_dx7_import_sysex_memory``, ``yse_dx7_find_patch``,
       ``yse_midi_out_raw``, ``yse_pnote_set_channel``,
       ``yse_pnote_get_channel``

**Enums.** ``YsePCategory`` gained values 8 to 18. Existing values keep their
numbers; enum values are only ever appended.

Changes since v3.0
~~~~~~~~~~~~~~~~~~

3.1 and 3.2 only add to the C ABI. No existing function changes its
signature, so a binding written for 3.0 keeps working.

.. list-table::
   :header-rows: 1
   :widths: 12 88

   * - Version
     - Added
   * - 3.1
     - ``yse_system_refresh_devices``, ``yse_system_auto_reconnect_config``,
       ``yse_system_get_reconnect_state``,
       ``yse_system_get_reconnect_count``, ``yse_system_active_device``,
       ``yse_system_active_host``, and the ``YseReconnectState`` enum.
   * - 3.2
     - The ``YseDspProcessor`` and ``YseDspSampleBuffer`` handles, with the
       processor headers ``yse_dsp_processor.h``, ``yse_dsp_filters.h``,
       ``yse_dsp_filter_design.h``, ``yse_dsp_oscillators.h``,
       ``yse_dsp_envelopes.h``, ``yse_dsp_phasor_toolkit.h``,
       ``yse_dsp_operators.h``, ``yse_dsp_analysis.h``,
       ``yse_dsp_delay.h``, ``yse_dsp_dynamics.h``,
       ``yse_dsp_sample_buffer.h``, ``yse_dsp_sampling.h``,
       ``yse_dsp_streaming.h``, ``yse_dsp_routing.h`` and
       ``yse_dsp_spectral.h`` (see `Signal processors`_).

       ``yse_patcher_set_path_resolver`` and ``yse_patcher_resolve_reply``
       with ``YsePatcherPathResolverCallback`` and ``YsePathAccess``;
       ``yse_midi_in_inject``; ``yse_system_set_clock_host_owned`` and
       ``yse_system_clock_host_owned``.

       In ``yse_dsp_modules.h``, the compressor's further controls:
       ``yse_dsp_compressor_create_ex`` and the ``_set_`` / ``_get_`` pairs
       for ``range``, ``freeze``, ``progressive_release``,
       ``gain_smoothing``, ``gate``, ``gate_threshold``, ``lookahead``,
       ``sidechain_filter``, ``sidechain_frequency`` and ``linked``, with
       ``yse_dsp_compressor_get_latency``, ``_get_max_lookahead`` and
       ``_get_max_channels``.

       ``YsePCategory`` gained values 19 to 23 (``YSE_PCAT_ANALYSIS``,
       ``YSE_PCAT_DYNAMICS``, ``YSE_PCAT_SAMPLING``, ``YSE_PCAT_SPECTRAL``,
       ``YSE_PCAT_DELAY``). A binding that switches over the categories should
       handle values it does not know.

Reference
---------

Umbrella header
~~~~~~~~~~~~~~~

.. doxygenfile:: c_api/include/yse_c/yse_all.h
   :project: libYSE

System and listener
~~~~~~~~~~~~~~~~~~~

.. doxygenfile:: c_api/include/yse_c/yse_system.h
   :project: libYSE

.. doxygenfile:: c_api/include/yse_c/yse_listener.h
   :project: libYSE

Sound objects, channels, and reverb
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

.. doxygenfile:: c_api/include/yse_c/yse_sound.h
   :project: libYSE

.. doxygenfile:: c_api/include/yse_c/yse_channel.h
   :project: libYSE

.. doxygenfile:: c_api/include/yse_c/yse_reverb.h
   :project: libYSE

Audio device
~~~~~~~~~~~~

.. doxygenfile:: c_api/include/yse_c/yse_device.h
   :project: libYSE

DSP and patcher
~~~~~~~~~~~~~~~

.. doxygenfile:: c_api/include/yse_c/yse_dsp.h
   :project: libYSE

.. doxygenfile:: c_api/include/yse_c/yse_dsp_modules.h
   :project: libYSE

.. doxygenfile:: c_api/include/yse_c/yse_dsp_processor.h
   :project: libYSE

.. doxygenfile:: c_api/include/yse_c/yse_dsp_filters.h
   :project: libYSE

.. doxygenfile:: c_api/include/yse_c/yse_dsp_filter_design.h
   :project: libYSE

.. doxygenfile:: c_api/include/yse_c/yse_dsp_oscillators.h
   :project: libYSE

.. doxygenfile:: c_api/include/yse_c/yse_dsp_envelopes.h
   :project: libYSE

.. doxygenfile:: c_api/include/yse_c/yse_dsp_phasor_toolkit.h
   :project: libYSE

.. doxygenfile:: c_api/include/yse_c/yse_dsp_operators.h
   :project: libYSE

.. doxygenfile:: c_api/include/yse_c/yse_dsp_analysis.h
   :project: libYSE

.. doxygenfile:: c_api/include/yse_c/yse_dsp_delay.h
   :project: libYSE

.. doxygenfile:: c_api/include/yse_c/yse_dsp_dynamics.h
   :project: libYSE

.. doxygenfile:: c_api/include/yse_c/yse_dsp_sample_buffer.h
   :project: libYSE

.. doxygenfile:: c_api/include/yse_c/yse_dsp_sampling.h
   :project: libYSE

.. doxygenfile:: c_api/include/yse_c/yse_dsp_streaming.h
   :project: libYSE

.. doxygenfile:: c_api/include/yse_c/yse_dsp_routing.h
   :project: libYSE

.. doxygenfile:: c_api/include/yse_c/yse_dsp_spectral.h
   :project: libYSE

.. doxygenfile:: c_api/include/yse_c/yse_patcher.h
   :project: libYSE

Synth and instruments
~~~~~~~~~~~~~~~~~~~~~

``yse_synth_add_voices`` adds a group of voices by type. The settings of its
voices have names: ``yse_synth_get_parameter_count``, ``_name``, ``_unit``,
``_range`` and ``_label`` tell a host what to draw a control for, and
``yse_synth_set_parameter`` sets one while notes sound. They work as the
parameters of a patch do (``yse_patcher_get_parameter_count``), with the voice
group as an extra argument.

.. code-block:: c

   yse_synth_add_voices(synth, YSE_VOICE_VA, 8, 0, 0, 127);   /* group 0 */
   for (unsigned int i = 0; i < yse_synth_get_parameter_count(synth, 0); ++i) {
     char name[64];
     float start, low, high;
     yse_synth_get_parameter_name(synth, 0, i, name, sizeof name);
     yse_synth_get_parameter_range(synth, 0, i, &start, &low, &high);
     printf("%s: %g to %g, starts at %g\n", name, low, high, start);
   }
   yse_synth_set_parameter(synth, 0, "filter_cutoff", 800.0f);

A group of ``YSE_VOICE_WAVETABLE`` also takes a wavetable for each of its two
oscillators, before the synth is attached or while notes sound.
``yse_synth_load_wavetable_file`` reads one from a sound file, and
``yse_synth_load_wavetable`` takes samples. When that fails the old wavetable stays:

.. code-block:: c

   if (yse_synth_load_wavetable_file(synth, 1, 0, "bells.wav") != YSE_OK)
     fprintf(stderr, "%s\n", yse_last_error());

A group of ``YSE_VOICE_GRANULAR`` plays a :ref:`sample buffer <c-api-dsp-sample-buffers>`,
and is silent without one. ``yse_synth_set_sample_buffer`` gives it one, also while
notes sound. The group keeps a share of the buffer, so you may destroy your handle:

.. code-block:: c

   YseDspSampleBuffer* choir = yse_dsp_sample_buffer_create(1, 0, 0.0f);
   if (yse_dsp_sample_buffer_replace(choir, "choir.wav") == YSE_OK)
     yse_synth_set_sample_buffer(synth, 2, choir);
   yse_dsp_sample_buffer_destroy(choir);
   yse_synth_set_parameter(synth, 2, "root_key", 57.0f);

.. doxygenfile:: c_api/include/yse_c/yse_synth.h
   :project: libYSE

.. doxygenfile:: c_api/include/yse_c/yse_instrument.h
   :project: libYSE

MIDI and music
~~~~~~~~~~~~~~

.. doxygenfile:: c_api/include/yse_c/yse_midi.h
   :project: libYSE

.. doxygenfile:: c_api/include/yse_c/yse_music.h
   :project: libYSE

Clip transport
~~~~~~~~~~~~~~

Beat-timed note clips dispatched from the audio thread against a domain
clock, targeting internal synths or an external MIDI-out port. The clocks
themselves are created and steered with the ``yse_system_*_clock`` functions
in ``yse_system.h`` above. :doc:`/tutorials/15_clocks_and_clips` walks through
both, with a C example.

.. doxygenfile:: c_api/include/yse_c/yse_clip.h
   :project: libYSE

Live coding: scripting and bus tap
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

The embedded-Python live-coding surface (``YSE_ENABLE_PYTHON`` builds; the
symbols exist in every build) and the host bus tap, which subscribes the
host to a bus-address prefix and delivers ``(address, value)`` frames on the
thread that drives ``yse_system_update()``.

.. doxygenfile:: c_api/include/yse_c/yse_python.h
   :project: libYSE

.. doxygenfile:: c_api/include/yse_c/yse_bus.h
   :project: libYSE

Logging and buffer I/O
~~~~~~~~~~~~~~~~~~~~~~

.. doxygenfile:: c_api/include/yse_c/yse_log.h
   :project: libYSE

.. doxygenfile:: c_api/include/yse_c/yse_buffer_io.h
   :project: libYSE

Common types and enums
~~~~~~~~~~~~~~~~~~~~~~

.. doxygenfile:: c_api/include/yse_c/yse_common.h
   :project: libYSE

.. doxygenfile:: c_api/include/yse_c/yse_enums.h
   :project: libYSE
