Loading SFZ instruments and DX7 banks
=====================================

Goal: play a sampled instrument from an SFZ file, and an FM instrument from a
vintage DX7 SysEx bank.

The synth voice model ships two instrument voices that load their sound from
standard, portable formats rather than being coded in C++:

- :cpp:class:`YSE::SYNTH::samplerVoice` reads an **SFZ** instrument — a text
  file mapping key/velocity regions to PCM samples.
- :cpp:class:`YSE::SYNTH::fmVoice` plays a **DX7** voice; the
  :cpp:class:`YSE::SYNTH::dx7SysEx` importer fills its patch from a ``.syx``
  bank dump.

Both draw on the optional bundled content pack; the demos degrade with a
clear message when it is absent.

Sources: `Demo19_SfzPiano.cpp
<https://github.com/yvanvds/yse-soundengine/blob/master/Demo.Windows.Native/Demo19_SfzPiano.cpp>`_
and `Demo18_FMKeyboard.cpp
<https://github.com/yvanvds/yse-soundengine/blob/master/Demo.Windows.Native/Demo18_FMKeyboard.cpp>`_.

Loading an SFZ instrument
-------------------------

Construct a :cpp:class:`YSE::SYNTH::samplerVoice`, load an SFZ file into it,
then use it as the prototype for a synth. ``loadSFZ`` parses the file and
decodes every referenced sample into memory off the audio thread (see `Large
instruments`_ for when that is too much); it returns ``false`` if the instrument
is not playable:

.. literalinclude:: ../../../Demo.Windows.Native/Demo19_SfzPiano.cpp
   :language: cpp
   :lines: 40-52

From here it is an ordinary synth: ``noteOn`` plays a mapped region,
pitch-shifting and layering as the SFZ describes. Regions can also be
alternatives for the same key: ``seq_position`` / ``seq_length`` play them in
turn, and ``lorand`` / ``hirand`` pick one at random for each note.

Regions with ``trigger=release`` play when the note is released, such as the
damper falling back on a piano string: at the note-off, or when the pedal comes
up if it held the note. They need the note to be sounding still.
``trigger=release_key`` regions play when the key itself goes up, whatever the
pedal does. ``rt_decay`` makes either softer by that many dB for each second
the note lasted. The release sample plays to its end in the voice of its note,
so an instrument that has them keeps its voices a little longer.

Large instruments
-----------------

The samples of a grand piano can take more than a gigabyte. ``loadSFZ`` has a
memory budget for them, 256 MB by default. An instrument that fits is loaded
whole and plays from memory. Of a larger one only the start of each sample is in
memory, at least half a second, and the rest is read from the disk while a note
plays:

.. code-block:: cpp

   proto_->loadSFZ(path);                      // up to 256 MB in memory
   proto_->loadSFZ(path, 600 * 1024 * 1024);   // up to 600 MB
   proto_->loadSFZ(path, SIZE_MAX);            // everything
   proto_->loadSFZ(path, 0);                   // as little as possible

   std::cout << proto_->instrument()->memory() << " of "
             << proto_->instrument()->size() << " bytes\n";

It sounds the same either way. A larger budget makes the starts longer, so fewer
notes need the disk. Every sample that plays from it takes up to 0.5 MB more
while it does.

The audio thread never waits for the disk. When a disk is too slow, the note
fades out for a moment and comes back in its place.
``System().sampleDropouts()`` counts how often that happened since ``init()``,
and the log names the file. A larger budget helps. During
``System().renderOffline()`` a note waits for its samples, so nothing drops out
there.

Keep the files where they are while the instrument is loaded. WAV, AIFF and FLAC
files play from the disk; Ogg Vorbis, Opus and MP3 files are always loaded whole,
and so is everything that comes through custom IO (:cpp:class:`YSE::io`).

In C the functions are ``yse_sfz_load_budget``, ``yse_sfz_get_memory``,
``yse_sfz_get_size`` and ``yse_system_sample_dropouts``. A
:cpp:class:`YSE::DSP::sfzSampler` has the same budget in its ``load``. If you
render one yourself, faster than real time, call ``offline(true)`` on it, so that
it waits for the disk too.

Loops
-----

A sample ends when its recording does, however long the key is down. To hold a
note, a region loops part of its sample: ``loop_mode=loop_continuous`` (or
``loop_sustain``, only while the key is down) with ``loop_start`` and
``loop_end`` in frames. A sample file can mark its own loop, as audio editors do
in the ``smpl`` chunk of a WAV file. The region then uses that for whatever it
does not say itself, so it loops without any opcode. ``loop_mode=no_loop`` turns
that off. A ``YSE::sound`` that plays the same file ignores the mark.

Legato
------

A region with ``trigger=first`` plays only when no other note is held, one with
``trigger=legato`` only when one is, by its key or by a pedal. With
``sw_previous`` a file can so choose the recorded transition from one pitch to
another.

Most instruments have no such samples, and every note starts with its attack.
For those the synth has a legato mode, off by default:

.. code-block:: cpp

   synth_->legato(true);                    // slur overlapping notes
   synth_->legato(true, 0.1f, 0.05f, 0.03f); // offset, crossfade, glide in seconds
   synth_->legato(false);

A note that starts while another one is held then skips the first ``offset``
seconds of its sample and crossfades with the other one, which ends. With a
``glide`` it also slides from the old pitch to its own. Notes that do not
overlap keep their attack. Each channel plays one line this way, so leave it off
for chords, and give the instrument at least two voices. In C it is
``yse_synth_legato``.

.. _tutorial-mono-glide:

Mono lines and glides
---------------------

A bass or a lead often plays one note at a time, whatever keys are down. That is
a mode of the synth, for every voice type:

.. code-block:: cpp

   using namespace YSE::SYNTH;
   synth_->mono(MONO_LEGATO);                       // one line per channel
   synth_->mono(MONO_RETRIGGER, PRIORITY_HIGHEST);  // each note starts its envelopes
   synth_->mono(MONO_OFF);

   synth_->glide(0.08f);              // slide to every note, in seconds
   synth_->glide(0.08f, GLIDE_HELD);  // only when the notes overlap
   synth_->glide(0.f);                // off

In a mono mode a new note takes over the voice that sounds, without a click. With
``MONO_LEGATO`` the envelopes go on as long as another key is down and only the
pitch moves, so a filter sweep runs over the whole phrase. With
``MONO_RETRIGGER`` each note starts them again, from the level they have. When you
let go of the key that sounds and others are still down, the line goes back to one
of them: the last one, or the highest or the lowest if you ask for that.

A glide takes the same time for every interval. It works without a mono mode too:
each note of a chord then slides from the note that started last.

Both count for the notes that start after the call. A sampler voice does not
glide, because its samples belong to their keys; it has the ``glide`` of
``legato()``. A sampled mono line takes another voice for each note, so give it at
least two. In C these are ``yse_synth_mono`` and ``yse_synth_glide``.

.. _tutorial-mpe:

MPE keyboards and bend ranges
-----------------------------

On an ordinary MIDI keyboard the pitch wheel bends all notes at once. An MPE
keyboard (MIDI Polyphonic Expression) sends each note on a channel of its own, so
that each finger bends its own note, presses it and moves over the key. Switch it on
with the number of channels that the keyboard uses for notes:

.. code-block:: cpp

   synth_->mpe(15);    // master channel 1, notes on channels 2 to 16
   synth_->mpe(7, 7);  // or two zones: masters 1 and 16, seven channels each
   synth_->mpe(0);     // off

The voices need nothing for it. In a zone the pitch wheel of a note bends it by up to
48 semitones, pressure is per note, and controller 74 is the timbre of the note. What
the keyboard sends on the master channel counts for all notes of the zone: the
pedals, the other controllers, and a pitch wheel of two semitones. Once MPE is on, a
keyboard or a MIDI file can change the zones itself.

A voice group on channel 0 plays all zones. To give each zone its own instrument, make
one group on channel 1 and one on channel 16.

How far the pitch wheel bends is yours to set, also without MPE:

.. code-block:: cpp

   synth_->pitchBendRange(1, 12.f);  // an octave on channel 1

Without a range a channel bends by what is usual for the voice: two semitones, three
for the FM voice, and what its instrument says for a sampler. ``mpe()`` sets the ranges
of its zones, so call ``pitchBendRange()`` after it. In C these are ``yse_synth_mpe``
and ``yse_synth_pitch_bend_range``.

Key switches
------------

An instrument with several articulations often chooses one with keys outside
its playing range: press the switch, and the next notes are staccato. Send the
switch as an ordinary ``noteOn``. Notes that already sound do not change, and a
switch without a region of its own takes no voice. The opcodes are ``sw_last``,
``sw_lokey`` / ``sw_hikey`` and ``sw_default``; ``sw_down`` / ``sw_up`` play a
region while a key is held or not, and ``sw_previous`` after a given note.

The loaded instrument lists its switches, so a program can show them:

.. code-block:: cpp

   for (const auto& s : proto_->instrument()->model.keySwitches)
     std::cout << s.key << ' ' << s.label << (s.isDefault ? " (default)" : "") << '\n';

In C, ``yse_sfz_get_key_switch_count`` and its companions read the same list.
Each synth remembers its own switches, also when several play one loaded
instrument. A voice group hears only the keys in the note range it was given in
``addVoices``, so that range must include the switches.

Controllers
-----------

An instrument can react to MIDI controllers while its notes sound. Send them
with ``controller(channel, number, value)``, the value from 0 to 1:

- ``xfin_loccN`` / ``xfout_loccN`` crossfade between recorded dynamics, so the
  mod wheel or a breath controller swells a held note.
- ``volume_onccN``, ``amplitude_onccN``, ``pan_onccN`` and ``tune_onccN`` tie a
  level, the pan or the pitch to a controller. The pan, also the fixed ``pan`` of
  a region, needs a voice with two outputs (see `Stereo`_).
- ``cutoff_onccN`` opens or closes the filter of a region.
- ``pitchlfo_depthccN`` and ``amplfo_depthccN`` bring in a vibrato or a tremolo,
  and ``pitchlfo_freqccN`` changes its speed (see `Filter, envelopes and LFOs`_).
- ``loccN`` / ``hiccN`` choose the regions of the next notes, for example other
  samples while the pedal is down.
- ``on_loccN`` / ``on_hiccN`` start a region from the controller itself, such as
  the noise of the pedal. It sounds once each time the controller enters the
  range.

Changes are smoothed over about 10 ms. The file can set start values
(``set_ccN``) and names (``label_ccN``), which a program can show as knobs:

.. code-block:: cpp

   for (const auto& c : proto_->instrument()->model.controllers)
     std::cout << c.number << ' ' << c.label << " starts at " << c.start << '\n';

In C, ``yse_sfz_get_controller_count`` and its companions read the same list.
``bend_up`` and ``bend_down`` set how far the pitch wheel bends a region, two
semitones either way without them. A bend range on the channel goes before them.

Stereo
------

``samplerVoice()`` has one output: it adds up the two channels of a stereo
sample, half of each, and ignores the ``pan`` of the regions. For an instrument
that was recorded in stereo, make a voice with two:

.. code-block:: cpp

   proto_ = std::make_unique<YSE::SYNTH::samplerVoice>(2);

In C that is ``yse_synth_add_voices_sampler_ex`` with 2 as its last argument.
Each channel of the sample then has its own output, and ``pan`` is their balance;
a mono sample plays from both. The synth places the two outputs left and right of
the position of the note.

Filter, envelopes and LFOs
--------------------------

A soft note made from a loud sample is too bright. A region can have a filter
that corrects this, and envelopes and slow oscillations that shape the sound
further:

.. code-block:: text

   <region> sample=string_ff.wav
   cutoff=1500 fil_type=lpf_2p resonance=3   // a lowpass at 1500 Hz
   fil_keytrack=100 fil_veltrack=2400        // brighter for high and loud notes
   fileg_attack=0.2 fileg_depth=1200         // opens an octave in 0.2 s
   ampeg_attack=0.1 ampeg_vel2attack=-0.08   // loud notes start faster
   pitchlfo_freq=5 pitchlfo_depth=15         // a vibrato
   pitchlfo_delay=0.4 pitchlfo_fade=0.6      // that comes in on held notes

- ``cutoff`` turns the filter on; without it the other filter opcodes do
  nothing. ``fil_type`` is ``lpf``, ``hpf``, ``bpf`` or ``brf`` (low, high and
  band pass, band reject) with ``_1p`` or ``_2p``, one or two poles.
- ``fileg_*`` moves the cutoff and ``pitcheg_*`` the pitch, with the stages of
  ``ampeg_*`` and a ``depth`` in cents: 1200 is an octave.
- ``amplfo_*``, ``fillfo_*`` and ``pitchlfo_*`` swing the level (in dB), the
  cutoff and the pitch (in cents) with a ``freq``, a ``depth``, a ``delay`` and a
  ``fade``. With ``pitchlfo_freq=5 pitchlfo_depthcc1=30`` the mod wheel is the
  depth of the vibrato: none at the bottom, 30 cents at the top.
- ``ampeg_vel2attack`` and its family add to a stage by the velocity of the note.

Every region has its own. In the legato mode a slurred note starts past the
attack of all its envelopes. Regions without these opcodes cost nothing extra.

The sustain pedal
-----------------

Sampled instruments feel right only with pedals. The synth handles CC 64
(sustain) for you — while it is down, note-offs are deferred until the pedal
lifts:

.. literalinclude:: ../../../Demo.Windows.Native/Demo19_SfzPiano.cpp
   :language: cpp
   :lines: 146-151

``sostenuto`` (CC 66) and ``softPedal`` (CC 67) work the same way; see
:cpp:class:`YSE::synth`.

Loading a DX7 bank
------------------

An FM instrument comes from a DX7 SysEx bank. Parse the ``.syx`` file into a
:cpp:class:`YSE::SYNTH::dx7Bank`, then apply one of its patches to an
:cpp:class:`YSE::SYNTH::fmVoice` prototype with ``setPatch``:

.. literalinclude:: ../../../Demo.Windows.Native/Demo18_FMKeyboard.cpp
   :language: cpp
   :lines: 40-51

A bank holds up to 32 voices; ``bank_.size()`` and ``bank_.name(i)`` let you
browse them. Because the FM core bakes operator state at key-down, a
``setPatch`` takes effect on the *next* note-on — so switching patches while
notes ring does not glitch the held voices; retrigger to hear the change.

.. _tutorial-voice-parameters:

Parameters of a voice
---------------------

The virtual-analog voice, :cpp:class:`YSE::SYNTH::vaVoice`, loads nothing: its
sound is a set of parameters. The synth lists those of each voice group. Groups
are numbered from 0, in the order of ``addVoices``:

.. code-block:: cpp

   #include "synth/vaVoice.hpp"

   YSE::SYNTH::vaVoice proto;
   synth.create().addVoices(proto, 8);

   auto list = synth.parameterList(0);
   for (int i = 0; i < list->size(); ++i) {
     const auto* p = list->info(i);
     std::cout << p->name << ' ' << p->minimum << " to " << p->maximum << ' ' << p->unit << '\n';
   }

   list->set("osc1_wave", YSE::SYNTH::VA_PULSE); // or the index in p->labels
   list->set("filter_cutoff", 800.f);

A new value is heard in the next block, also in the notes that sound. ``set``
brings a value into its range, and returns ``false`` for a name that is not
there. Each group has values of its own. The list stays valid when ``proto`` is
gone, and ``parameterList`` returns null for voices without one, such as the
sampler and ``fmVoice``.

When the synth has a name, a script or a patch reaches the same parameters by
address, in all groups at once: ``synth.lead.param.filter_cutoff``. In C,
``yse_synth_add_voices`` adds a group by its type, and
``yse_synth_get_parameter_count`` and its companions list and set the parameters.

Three of these make the voice more like an analog synth. ``filter_model`` chooses
another circuit for the filter, such as ``transistor`` or ``diode``, and
``filter_drive`` pushes the sound harder into it, so that it saturates.
``filter_mode`` then makes it a ``bandpass`` or a ``highpass``, if the model has
that. ``drift`` lets the voices of a chord differ a little in pitch, filter and
envelopes, and wander slowly: 0.2 is a synth in good order, 1 is one that needs a
service.

The string voice, :cpp:class:`YSE::SYNTH::stringVoice`, has parameters too:
``excitation`` chooses between a pluck and a strike, ``decay`` and ``brightness``
make it ring, and ``position`` and ``hardness`` say where and with what it is
played. The modal voice, :cpp:class:`YSE::SYNTH::modalVoice`, has the same ones for
something that is struck. Its ``table`` chooses what that is, such as ``marimba`` or
``bell``, and ``key_up`` whether a note rings on when its key comes up. The reed voice,
:cpp:class:`YSE::SYNTH::reedVoice`, is a clarinet. Its ``breath_source`` lets a note
be blown by its envelope, by the pressure of the key or by a breath controller, and
``stiffness`` and ``embouchure`` change the reed.

The wavetable voice, :cpp:class:`YSE::SYNTH::wavetableVoice`, has two oscillators that
each move through the frames of a wavetable. ``osc1_position`` is the place in it, and
``osc1_env_to_position``, ``osc1_lfo_to_position`` and ``osc1_pressure_to_position`` move
that place. ``osc1_warp`` bends the wave, and ``phase_modulation`` lets the second
oscillator modulate the first. A wavetable comes from a sound file, such as other
synthesizers use:

.. code-block:: cpp

   #include "synth/wavetableVoice.hpp"

   YSE::SYNTH::wavetableVoice proto;
   auto patch = proto.patch();
   patch->loadWavetable(0, "bells.wav");  // 0 is the first oscillator
   synth.create().addVoices(proto, 8);

   patch->list.set("osc1_env_to_position", 0.6f);
   patch->list.set("env_decay", 1.5f);

``loadWavetable`` returns ``false`` for a file without one, and then the old wavetable
stays. It may be called while notes sound: they fade to the new one. It reads the file
before it returns, so call it where a short wait does no harm. In C it is
``yse_synth_load_wavetable_file``.

.. _tutorial-drum-kit:

A drum kit
----------

:cpp:class:`YSE::SYNTH::drumVoice` is a drum kit without samples. Any of its voices plays
any drum, on the notes of General MIDI: 36 is the kick, 38 the snare, 42 the closed hat, 46
the open hat. :doc:`/api/synth` has the whole table. A keyboard, a MIDI file or a clip
plays it. Here a clip loops one bar (:doc:`15_clocks_and_clips`):

.. code-block:: cpp

   #include "yse.hpp"

   YSE::SYNTH::drumVoice kit;                // must outlive the synth's setup
   YSE::synth synth;
   synth.create().addVoices(kit, 16, 10);    // on channel 10, where MIDI files have drums
   YSE::sound sound;
   sound.create(synth);
   sound.play();

   //                  startBeat  duration  channel  pitch  velocity  pitchBend
   std::vector<YSE::clipEvent> bar = {
     {0.0, 0.1, 10, 36, 1.0f, 0.f}, {2.5, 0.1, 10, 36, 0.8f, 0.f},  // kick
     {1.0, 0.1, 10, 38, 0.9f, 0.f}, {3.0, 0.1, 10, 38, 0.9f, 0.f},  // snare
     {0.0, 0.1, 10, 42, 0.7f, 0.f}, {0.5, 0.1, 10, 42, 0.4f, 0.f},  // closed hat
     {1.0, 0.1, 10, 42, 0.7f, 0.f}, {1.5, 0.1, 10, 42, 0.4f, 0.f},
     {2.0, 0.1, 10, 42, 0.7f, 0.f}, {2.5, 0.1, 10, 42, 0.4f, 0.f},
     {3.0, 0.1, 10, 42, 0.7f, 0.f}, {3.5, 0.1, 10, 46, 0.7f, 0.f},  // open hat
   };

   YSE::System().createClock("main", 110.f);
   YSE::clip clip;
   clip.create("main");
   clip.setEvents(bar).loopLength(4.0).connect(synth).play();

   auto list = synth.parameterList(0);
   list->set("kick_decay", 0.8f);       // seconds
   list->set("hat_open_level", 0.4f);
   list->set("variation", 0.2f);        // no two hits are quite the same

The durations do not matter, because a drum rings out when its key comes up. The closed
hat at the start of the bar stops the open one, as on a real hi-hat. All notes off stops
every drum, and so does stopping the sound. Give the kit enough voices: a hit that has none
left takes that of the oldest one.

Each drum can have a place of its own. A position handler (:doc:`10_per_note_3d`) puts the
kit around the listener:

.. code-block:: cpp

   class KitPlaces : public YSE::SYNTH::positionHandler {
   public:
     YSE::SYNTH::positionHandler* clone() override { return new KitPlaces(*this); }
     YSE::Pos noteOn(const YSE::SYNTH::voiceContext& hit) override { return placeOf(hit.note); }
     YSE::Pos update(const YSE::SYNTH::voiceContext& hit, Flt) override { return placeOf(hit.note); }

   private:
     static YSE::Pos placeOf(int note) {
       switch (note) {
       case 35: case 36: return {0.f, 0.f, 3.f};            // the kick in front
       case 38: case 40: return {1.f, 0.f, 3.f};            // the snare beside it
       case 39: return {0.f, 0.f, -3.f};                    // the clap behind
       case 42: case 44: case 46: return {-3.f, 0.f, 1.f};  // the hats on the left
       default: {                                           // the toms from right to left
         float around = 0.35f * (note - 45);
         return {-3.f * std::sin(around), 0.f, 3.f * std::cos(around)};
       }
       }
     }
   };

   KitPlaces places;
   synth.create().addVoices(kit, 16, 10).positionHandler(places);

When your code plays the notes itself, ``notePosition`` does the same without a handler,
also in C:

.. code-block:: cpp

   synth.noteOn(10, 42, 0.8f);
   synth.notePosition(10, 42, YSE::Pos(-3.f, 0.f, 1.f));

In C the voice type is ``YSE_VOICE_DRUMS`` for ``yse_synth_add_voices``.

.. _tutorial-granular:

A recording as a cloud
----------------------

:cpp:class:`YSE::SYNTH::granularVoice` cuts a recording in short grains and plays many of
them at once. So a key can hold one moment of a voice for as long as you like, at any
pitch:

.. code-block:: cpp

   std::shared_ptr<YSE::DSP::sampleBuffer> choir = YSE::DSP::sampleBuffer::create();
   choir->replace("choir.wav");

   YSE::SYNTH::granularVoice cloud;          // must outlive the synth's setup
   auto patch = cloud.patch();               // shared by all its voices
   patch->setBuffer(choir);
   patch->rootKey = 57.f;                    // the choir sings an A
   patch->position = 0.3f;                   // from 0, the start, to 1, the end

   YSE::synth synth;
   synth.create().addVoices(cloud, 8);

These settings make three different instruments of it:

.. code-block:: cpp

   // A crawl: five times slower than it was sung.
   patch->speed = 0.2f;

   // A scatter: short grains from all over the recording, half of them backward.
   patch->start = YSE::SYNTH::GRANULAR_ANYWHERE;
   patch->spray = 3000.f;                    // ms before or after the place of the note
   patch->size = 60.f;                       // ms
   patch->density = 20.f;                    // grains per second
   patch->reverse = 0.5f;

   // A finger that presses harder blurs the sound.
   patch->pressureSpray = 400.f;

A change is heard in the next grain, also in notes that sound. ``setBuffer`` can give them
another recording as well. In C the voice type is ``YSE_VOICE_GRANULAR``, and
``yse_synth_set_sample_buffer`` gives it the recording. In a patch, ``~grains`` makes the
same cloud, in stereo.

.. _tutorial-matrix-fm:

FM of your own
--------------

``fmVoice`` plays the patches of a DX7. To make an FM sound yourself, take
:cpp:class:`YSE::SYNTH::matrixFmVoice`: six sines, the operators, of which any can modulate
any other. Here the second one makes the first brighter, and does so less and less:

.. code-block:: cpp

   #include "synth/matrixFmVoice.hpp"

   YSE::SYNTH::matrixFmVoice proto;          // must outlive the synth's setup
   YSE::synth synth;
   synth.create().addVoices(proto, 8);

   auto list = synth.parameterList(0);
   list->set("mod_2_to_1", 3.f);             // radians: more is brighter
   list->set("op2_decay", 0.8f);             // seconds
   list->set("op2_sustain", 0.f);
   list->set("op2_velocity", 1.f);           // brighter when it is struck harder

The ratio of the two decides what it sounds like. Whole numbers are in tune, and others
sound like metal:

.. code-block:: cpp

   list->set("op2_ratio", 1.f);              // a brass instrument, or a bass
   list->set("op2_ratio", 14.f);             // the tine of an electric piano; at 1 radian
   list->set("op2_ratio", 3.51f);            // a bell

From here on it is no DX7 any more. An operator can modulate itself, and operators can do so
in a ring. They can have other waves, and all of it moves while a note sounds:

.. code-block:: cpp

   list->set("mod_2_to_2", 1.5f);            // feedback: the sine becomes a saw
   list->set("mod_1_to_2", 0.8f);            // and now they modulate each other
   list->set("op1_wave", YSE::DSP::fmMatrix::TRIANGLE);
   list->set("op3_output", 0.5f);            // the third one is heard as well
   list->set("quality", 2.f);                // "4x": less that folds back in high notes

In C the voice type is ``YSE_VOICE_MATRIX_FM``. :ref:`synth-which-fm` compares the two FM
voices.

Hearing the parameters
----------------------

To hear what the parameters do, let ``python yse.py render-voice va out --set
filter_cutoff=500`` play a fixed phrase to WAV files. For ``drums`` that is a pattern, and
``granular`` makes a recording of its own.

What you learned
----------------

- ``samplerVoice::loadSFZ(path)`` builds a multi-layer sampled instrument;
  check the return value.
- An instrument that does not fit its memory budget plays from the disk;
  ``System().sampleDropouts()`` tells when that is too slow.
- The synth handles the sustain / sostenuto / soft pedals as CC 64 / 66 / 67.
- ``synth.parameterList(group)`` lists the parameters of a voice group, and sets
  them while notes sound.
- ``drumVoice`` is a drum kit on the General MIDI notes; a clip plays it, and a position
  handler gives each drum its place.
- ``granularVoice`` plays a sample buffer as a cloud of grains, at the pitch of the key.
- ``matrixFmVoice`` has six FM operators that modulate each other in any way, with
  parameters by name.
- ``dx7SysEx::loadBank(path, bank)`` parses a DX7 ``.syx``; apply a patch to
  an ``fmVoice`` with ``setPatch``, which lands on the next note-on.

Next
----

- :doc:`06_first_synth` — the synth basics.
- :doc:`09_mixing_inserts_sends` — run instruments through a mixer.
- :doc:`/api/synth` — sampler, FM and importer reference.
