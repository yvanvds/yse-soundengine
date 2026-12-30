.. _dsp-classes-guide:

DSP classes
===========

Almost every ``~`` patcher object is a thin wrapper around a public class in
the ``YSE::DSP`` namespace. The class does all the signal processing, and the
object only maps its inlets, outlets and parameters onto it. You can use the
same classes from C++ without a patcher: inside a
:cpp:class:`YSE::SYNTH::dspVoice` (see :doc:`/tutorials/07_custom_dspvoice`),
in your own :cpp:class:`YSE::DSP::dspObject` or
:cpp:class:`YSE::DSP::dspSourceObject`, or offline on your own buffers.

This page groups the classes by the patcher categories of the objects that
run them, with a short example for each group. Every object's entry in the
:doc:`/patcher/objects/index` names its class and links back here. The class
lists below are generated from the same source, so they always match the
objects.

How the classes work
--------------------

The classes follow the same pattern:

- **Construct, then set.** Constructors may allocate, so build an object
  before the audio thread needs it. Setters such as ``cutoff()`` or
  ``delay()`` return the object, so you can chain them.
- **Call once per block.** ``operator()`` processes one block of at most
  ``STANDARD_BUFFERSIZE`` (128) samples. It takes and returns a
  :cpp:class:`YSE::DSP::buffer`. The buffer it returns belongs to the object
  and keeps its contents until the next call, so you can pass it straight
  into the next class. Many classes also have a ``process()`` call for a
  single sample.
- **Real-time safe.** Processing allocates nothing, takes no lock and never
  blocks. A call that does allocate, such as loading or resizing a sample
  buffer, says so in its reference and belongs on a control thread. Use one
  object from one thread at a time, unless its reference says otherwise (the
  meters and the sample buffers are made to be shared).
- **Live sample rate.** Most classes convert times in milliseconds and
  frequencies in Hz at ``YSE::SAMPLERATE`` as it is when the block runs, so
  they keep their settings when the device changes rate.

The examples assume ``#include "yse.hpp"`` and ``using namespace YSE;``. They
are taken from ``Tests/dsp/test_dsp_class_guide.cpp``, which the test suite
compiles and runs, so they stay correct.

Language bindings reach the same classes through the C API:
:ref:`c-api-dsp-processors` describes the ``YseDspProcessor`` handle, and
each group below links to its section.

.. _dsp-classes-signal_generators:

.. _dsp-classes-input_output:

Signal generators
-----------------

Oscillators, noise, a plucked or struck string, struck bars, bells and plates, a
clarinet, drums, FM, envelopes, ramps and the phasor toolkit: classes that make a signal, or
shape a 0 to 1 phase ramp into rhythms. Most take a frequency as a number or a
buffer, and the envelopes are triggered by calls or by a gate signal.

.. literalinclude:: ../../../Tests/dsp/test_dsp_class_guide.cpp
   :language: cpp
   :start-after: // [guide-signal_generators]
   :end-before: // [/guide-signal_generators]
   :dedent:

A :cpp:class:`YSE::DSP::wavetableOscillator` plays a
:cpp:class:`YSE::DSP::wavetableSet`, which any number of oscillators can share:

.. literalinclude:: ../../../Tests/dsp/test_dsp_class_guide.cpp
   :language: cpp
   :start-after: // [guide-wavetable]
   :end-before: // [/guide-wavetable]
   :dedent:

.. _dsp-classes-fm:

A :cpp:class:`YSE::DSP::fmMatrix` is a note of FM: six operators that modulate each other
in any way:

.. literalinclude:: ../../../Tests/dsp/test_dsp_class_guide.cpp
   :language: cpp
   :start-after: // [guide-fm]
   :end-before: // [/guide-fm]
   :dedent:

.. _dsp-classes-drums:

The drums, such as :cpp:class:`YSE::DSP::kickDrum` and :cpp:class:`YSE::DSP::hiHat`,
start with ``trigger()`` and end by themselves:

.. literalinclude:: ../../../Tests/dsp/test_dsp_class_guide.cpp
   :language: cpp
   :start-after: // [guide-drums]
   :end-before: // [/guide-drums]
   :dedent:

.. dsp-classes:: signal_generators input_output

Patcher objects: :doc:`/patcher/objects/signal_generators`, and ``~param`` in
:doc:`/patcher/objects/input_output`. C API:
:ref:`oscillators <c-api-dsp-oscillators>`,
:ref:`envelopes <c-api-dsp-envelopes>` and the
:ref:`phasor toolkit <c-api-dsp-phasor-toolkit>`.

.. _dsp-classes-filters:

Filters
-------

Filters that run on a signal, and the filter-design classes that compute
coefficients and response curves for them. A filter's coefficients follow
its settings, and most filters also take their settings as signals, one value
per sample.

.. literalinclude:: ../../../Tests/dsp/test_dsp_class_guide.cpp
   :language: cpp
   :start-after: // [guide-filters]
   :end-before: // [/guide-filters]
   :dedent:

.. dsp-classes:: filters

Patcher objects: :doc:`/patcher/objects/filters`. C API:
:ref:`filters <c-api-dsp-processors>` and the
:ref:`filter-design toolkit <c-api-dsp-filter-design>`.

.. _dsp-classes-delay:

Delay
-----

Delay lines and the effects built on them. A class that delays by a time
allocates its memory in the constructor, so the longest delay is a
constructor argument.

.. literalinclude:: ../../../Tests/dsp/test_dsp_class_guide.cpp
   :language: cpp
   :start-after: // [guide-delay]
   :end-before: // [/guide-delay]
   :dedent:

.. dsp-classes:: delay

Patcher objects: :doc:`/patcher/objects/delay`. C API:
:ref:`delay lines and shifters <c-api-dsp-delay>`.

.. _dsp-classes-dynamics:

Dynamics
--------

Limiters, compressors, a mixer fader and a normalizer. The multichannel
classes take the number of channels in the constructor. Their gain reduction
getters are there for a meter.

.. literalinclude:: ../../../Tests/dsp/test_dsp_class_guide.cpp
   :language: cpp
   :start-after: // [guide-dynamics]
   :end-before: // [/guide-dynamics]
   :dedent:

.. dsp-classes:: dynamics

Patcher objects: :doc:`/patcher/objects/dynamics`. C API:
:ref:`dynamics processors <c-api-dsp-dynamics>`.

.. _dsp-classes-sampling:

Sampling
--------

Sample buffers, and the classes that play, record and read them, or stream
sound files from disk. A :cpp:class:`YSE::DSP::sampleBuffer` is loaded and
edited on a control thread and shared by name with the patches that use it.
The audio thread reads it through a reader that it pins once per block, so a
reload never pulls the samples out from under a block.

.. literalinclude:: ../../../Tests/dsp/test_dsp_class_guide.cpp
   :language: cpp
   :start-after: // [guide-sampling]
   :end-before: // [/guide-sampling]
   :dedent:

.. _dsp-classes-grains:

A :cpp:class:`YSE::DSP::grainPlayer` plays such a buffer as a cloud of grains, at a
speed and a pitch that do not depend on each other:

.. literalinclude:: ../../../Tests/dsp/test_dsp_class_guide.cpp
   :language: cpp
   :start-after: // [guide-grains]
   :end-before: // [/guide-grains]
   :dedent:

.. dsp-classes:: sampling

Patcher objects: :doc:`/patcher/objects/sampling`. C API:
:ref:`sample buffers <c-api-dsp-sample-buffers>`,
:ref:`buffer processors <c-api-dsp-sampling>` and
:ref:`streaming from disk <c-api-dsp-streaming>`.

.. _dsp-classes-spectral:

Spectral
--------

Fourier transforms and the processors of a phase vocoder.
:cpp:class:`YSE::DSP::stft` cuts a signal into overlapping frames and calls
your code, or a frame processor, once for every frame, inside the block
call. The callback may change the bins in place, and the frames are then
resynthesised into the output, one frame size later than the input.

.. literalinclude:: ../../../Tests/dsp/test_dsp_class_guide.cpp
   :language: cpp
   :start-after: // [guide-spectral]
   :end-before: // [/guide-spectral]
   :dedent:

.. dsp-classes:: spectral

Patcher objects: :doc:`/patcher/objects/spectral`. C API:
:ref:`spectral classes <c-api-dsp-spectral>`.

.. _dsp-classes-analysis:

Analysis
--------

Classes that measure a signal rather than change it: levels, peaks,
crossings, pitch and loudness, and the captures a host draws from. What
happens during a block, such as a peak report or a crossing, is counted by
the block call and read with getters afterwards.

.. literalinclude:: ../../../Tests/dsp/test_dsp_class_guide.cpp
   :language: cpp
   :start-after: // [guide-analysis]
   :end-before: // [/guide-analysis]
   :dedent:

.. dsp-classes:: analysis

Patcher objects: :doc:`/patcher/objects/analysis`. C API:
:ref:`analysers and meters <c-api-dsp-analysis>`.

.. _dsp-classes-math:

Math
----

Signal operators: arithmetic, comparison, rounding, trigonometry, unit
conversion, scaling and the lo-fi effects. The arithmetic of ``~+``, ``~-``,
``~*`` and ``~/`` is the :cpp:class:`YSE::DSP::buffer` operators themselves.

.. literalinclude:: ../../../Tests/dsp/test_dsp_class_guide.cpp
   :language: cpp
   :start-after: // [guide-math]
   :end-before: // [/guide-math]
   :dedent:

.. dsp-classes:: math

Patcher objects: :doc:`/patcher/objects/math`. C API:
:ref:`signal operators <c-api-dsp-operators>`.

.. _dsp-classes-oversampling:

Oversampling
------------

A curve such as a saturator makes partials above half the sample rate, and
those fold back as tones that are not in tune with the rest.
:cpp:class:`YSE::DSP::oversampler` lets your own code run at 2, 4 or 8 times
the sample rate, where there is room for them, and filters them out on the way
back. No patcher object wraps it: it is a part for your own classes.

.. literalinclude:: ../../../Tests/dsp/test_dsp_class_guide.cpp
   :language: cpp
   :start-after: // [guide-oversampling]
   :end-before: // [/guide-oversampling]
   :dedent:

The result is ``latency()`` samples late, a whole number that is the same for
every frequency. Delay a dry signal by as much, with a
:cpp:class:`YSE::DSP::sampleDelay` for example, before you mix the two. Code
inside that computes coefficients from a frequency has to use ``rate()``
instead of ``SAMPLERATE``.

.. _dsp-classes-routing:

Routing
-------

Selectors, a mixing matrix and named signal buses. The channel count is a
constructor argument, and a gain change ramps instead of clicking.

.. literalinclude:: ../../../Tests/dsp/test_dsp_class_guide.cpp
   :language: cpp
   :start-after: // [guide-routing]
   :end-before: // [/guide-routing]
   :dedent:

.. dsp-classes:: routing

Patcher objects: :doc:`/patcher/objects/routing`. C API:
:ref:`routing classes <c-api-dsp-routing>`.

.. _dsp-classes-time:

Time
----

A sample counter: a signal that counts samples from a start, for timing and
for indexing into buffers.

.. literalinclude:: ../../../Tests/dsp/test_dsp_class_guide.cpp
   :language: cpp
   :start-after: // [guide-time]
   :end-before: // [/guide-time]
   :dedent:

.. dsp-classes:: time

Patcher objects: :doc:`/patcher/objects/time`. C API:
:ref:`oscillators <c-api-dsp-oscillators>`, which include the sample counter.

.. _dsp-classes-sequencing:

Sequencing
----------

Sequencers driven by a phase ramp, usually a :cpp:class:`YSE::DSP::phasor`.
The events a block fires are listed after the block call, each with the
sample it fired on.

.. literalinclude:: ../../../Tests/dsp/test_dsp_class_guide.cpp
   :language: cpp
   :start-after: // [guide-sequencing]
   :end-before: // [/guide-sequencing]
   :dedent:

.. dsp-classes:: sequencing

Patcher objects: :doc:`/patcher/objects/sequencing`. C API:
:ref:`envelopes and sequencers <c-api-dsp-envelopes>`.

.. _dsp-classes-subpatchers:

.. _dsp-classes-midi:

Voices
------

The voice allocator behind ``~poly`` (Subpatchers) and ``.poly`` (MIDI): it
assigns notes to a fixed pool of voices, a free one first, and steals the
oldest when all of them are playing.

.. literalinclude:: ../../../Tests/dsp/test_dsp_class_guide.cpp
   :language: cpp
   :start-after: // [guide-voices]
   :end-before: // [/guide-voices]
   :dedent:

.. dsp-classes:: subpatchers midi

Patcher objects: :doc:`/patcher/objects/subpatchers` and
:doc:`/patcher/objects/midi`. C API:
:ref:`routing classes <c-api-dsp-routing>`, which include the voice
allocator.
