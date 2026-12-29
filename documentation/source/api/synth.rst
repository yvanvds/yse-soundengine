Synthesis
=========

The synth subsystem turns libYSE from a sample player into a polyphonic
instrument host. A :cpp:class:`YSE::synth` owns a pool of voices, note
allocation, voice stealing and full keyboard state (pedals, controllers,
pitch wheel, aftertouch); a voice — a :cpp:class:`YSE::SYNTH::dspVoice`
subclass — owns only what a single note sounds like. The synth is rendered
behind an ordinary positioned :cpp:class:`YSE::sound`, so everything the
spatial engine already does (3D panning, channels, reverb) applies to it.

See the tutorials for worked, compilable walk-throughs:
:doc:`/tutorials/06_first_synth`,
:doc:`/tutorials/07_custom_dspvoice`,
:doc:`/tutorials/08_instruments`,
:doc:`/tutorials/10_per_note_3d`, and
:doc:`/tutorials/16_patch_as_instrument`.

.. note::

   The instrument DSP below — the SFZ sampler voice and the DX7-class FM voice
   — is **always compiled** into ``libyse``; there is no ``YSE_ENABLE_FM`` /
   ``YSE_ENABLE_SFZ`` switch. The **factory sounds** these voices load (SFZ
   instruments and samples) are *not* part of the library. They come from an
   **opt-in content pack**, fetched only when libYSE is configured with
   ``-DYSE_FETCH_CONTENT_PACK=ON`` (or ``python yse.py build --content-pack``).
   The repository's ``content/README.md`` lists what can be fetched, and
   ``CONTENT-LICENSES.md`` the sources and licenses.

The synth
---------

.. doxygenfile:: synth/synth.hpp
   :project: libYSE

.. doxygenfile:: synth/synthInterface.hpp
   :project: libYSE

One note at a time, and glides
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

:cpp:func:`YSE::synth::mono` makes a synth play one line per channel, legato or
with a restart for each note, and :cpp:func:`YSE::synth::glide` slides from note
to note. Both work with every voice type, also your own: the pitch moves in
:cpp:func:`YSE::SYNTH::dspVoice::getFrequency`. See
:ref:`the instruments tutorial <tutorial-mono-glide>`. The slur between sampled
notes is :cpp:func:`YSE::synth::legato`.

MPE keyboards and bend ranges
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

:cpp:func:`YSE::synth::mpe` makes each note of an MPE keyboard bend, swell and
change its timbre on its own, for every voice type. In your own voice, read
:cpp:func:`YSE::SYNTH::dspVoice::getPitchBend` and
:cpp:func:`YSE::SYNTH::dspVoice::getTimbre`. Without MPE,
:cpp:func:`YSE::synth::pitchBendRange` sets how far the pitch wheel bends. See
:ref:`the instruments tutorial <tutorial-mpe>`.

The voice model
---------------

Derive from :cpp:class:`YSE::SYNTH::dspVoice` to define a custom voice, or
use one of the built-in voices below.

.. doxygenfile:: synth/dspVoice.hpp
   :project: libYSE

.. doxygenfile:: synth/sineVoice.hpp
   :project: libYSE

Parameters by name
------------------

A voice type can list its settings: a name, a default, a range and a unit for
each, or the labels of a choice such as a waveform. A program can draw a control
for each and set them while notes sound, without knowing the voice type. Ask the
synth with :cpp:func:`YSE::synth::parameterList`; see
:ref:`the instruments tutorial <tutorial-voice-parameters>`. Of the built-in
voices the virtual-analog one, the string, the modal one, the reed and the wavetable
one have a list.

.. doxygenfile:: synth/voiceParameters.hpp
   :project: libYSE

Voices by type
~~~~~~~~~~~~~~

.. doxygenfile:: synth/voiceFactory.hpp
   :project: libYSE

Virtual-analog voice
--------------------

A multi-oscillator virtual-analog + wavetable voice with a live-editable shared
patch. Its filter is a Moog-style ladder, or one of the models of
:cpp:class:`YSE::DSP::analogFilter` when ``filter_model`` says so; those have
``filter_mode`` and ``filter_drive`` too. ``drift`` makes the voices differ a
little from each other and wander slowly, as in an analog synth.

.. note::

   After version 3.4 a patch with a saw, a pulse or a triangle sounds different
   (`#1593 <https://github.com/yvanvds/yse-soundengine/issues/1593>`_).

   - Saw and pulse had the same 64 partials at every pitch, and the higher ones were
     too loud. Now they have all the partials that the sample rate allows, at their
     own level. A low note is brighter, a high one no longer has tones that are not
     in tune, and the fundamental is 2.7 dB louder. At 440 Hz a saw and a pulse of a
     half or a quarter have the level they had, within 0.5 dB, before the filter.
     Through a filter with a low cutoff they are up to 2.7 dB louder.
   - The triangle sounded an octave above its note, and was not a triangle. Now it is
     one, at the pitch of the note. Set the detune 12 semitones higher for the old
     octave.
   - Sine, noise and the wavetables are the same as before.

.. doxygenfile:: synth/vaVoice.hpp
   :project: libYSE

Component drift
~~~~~~~~~~~~~~~

What ``drift`` does, for a voice type of your own.

.. doxygenfile:: synth/componentDrift.hpp
   :project: libYSE

String voice
------------

A plucked or struck string for each note, from nylon to steel and harpsichord to
low piano. The key lets a damper fall, pressure is a hand on the string, and the
pitch wheel bends it. The string itself is :cpp:class:`YSE::DSP::stringModel`.

.. doxygenfile:: synth/stringVoice.hpp
   :project: libYSE

Modal voice
-----------

A mallet that strikes something for each note: a string, a bar, a marimba, a bell,
a plate, a skin, a glass or a box. The key damps it when it comes up, or lets it
ring. Pressure is a hand on it. The resonances themselves are
:cpp:class:`YSE::DSP::modalResonator`.

.. doxygenfile:: synth/modalVoice.hpp
   :project: libYSE

Reed voice
----------

A clarinet that is blown for as long as the key is down. ``breath_source`` chooses
who blows: the envelope and the velocity of the note, the pressure, or controller 2,
the breath controller. With one voice and :cpp:func:`YSE::synth::mono`, legato slurs
the notes on one breath and retrigger tongues each of them. The clarinet itself is
:cpp:class:`YSE::DSP::reedModel`.

.. doxygenfile:: synth/reedVoice.hpp
   :project: libYSE

Wavetable voice
---------------

Two oscillators that move through wavetables, with warps, a sub oscillator, noise and
a filter. The second oscillator can modulate the phase of the first or ring with it.
Unlike the wavetables of the virtual-analog voice, these come from files with many
frames, hardly alias, and can be replaced while notes sound:

.. code-block:: cpp

   YSE::SYNTH::wavetableVoice voice;
   auto patch = voice.patch();
   std::string error;
   if (!patch->loadWavetable(0, "bells.wav", 0, &error)) std::cerr << error;
   synth.create().addVoices(voice, 8);
   patch->list.set("osc1_env_to_position", 0.5f);

The oscillators are :cpp:class:`YSE::DSP::wavetableOscillator`, and the filter is
:cpp:class:`YSE::DSP::analogFilter`.

.. doxygenfile:: synth/wavetableVoice.hpp
   :project: libYSE

A patch as a voice
------------------

Plays a :cpp:class:`YSE::patcher`, one copy per voice. See
:doc:`/patcher/synth_voice` and :doc:`/tutorials/16_patch_as_instrument`.

.. doxygenfile:: synth/patcherVoice.hpp
   :project: libYSE

SFZ sampler voice
-----------------

Loads an SFZ instrument (a region map and its samples, in memory or partly on
the disk) and plays it as a multi-layer sampler voice. See :doc:`/tutorials/08_instruments`.

.. doxygenfile:: synth/samplerVoice.hpp
   :project: libYSE

.. doxygenfile:: synth/residentSample.hpp
   :project: libYSE

FM voice and DX7 banks
----------------------

A DX7-class 6-operator FM voice driven by an :cpp:struct:`YSE::SYNTH::fmPatch`,
plus the SysEx importer that fills patches from a vintage DX7 bank dump.

.. doxygenfile:: dsp/fm/fmVoice.hpp
   :project: libYSE

.. doxygenfile:: dsp/fm/fmPatch.hpp
   :project: libYSE

.. doxygenfile:: dsp/fm/dx7Sysex.hpp
   :project: libYSE

Per-note 3D positioning
-----------------------

Attach a :cpp:class:`YSE::SYNTH::positionHandler` to give every voice its own
3D position and movement — the basis of the "swarm" effect. Steer the whole
swarm live with :cpp:func:`YSE::synth::handlerParam`, or place a single note
imperatively with :cpp:func:`YSE::synth::notePosition`. See
:doc:`/tutorials/10_per_note_3d`.

.. doxygenfile:: synth/positionHandler.hpp
   :project: libYSE

.. doxygenfile:: synth/positionHandlers.hpp
   :project: libYSE
