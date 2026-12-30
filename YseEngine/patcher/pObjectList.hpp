#pragma once

#define DEFOBJ(name, tag) static constexpr char const* name = tag

namespace YSE {
  /**
   *  @brief Compile-time string identifiers for patcher object types.
   *
   *  Pass any of these constants to ``patcher::CreateObject`` instead of the
   *  raw string literal. The ``~`` prefix marks DSP / audio-rate objects,
   *  ``.`` marks control-rate objects.
   *
   *  - DSP generators: ``D_SINE``, ``D_SAW``, ``D_NOISE``, ``D_PHASOR``, ``D_CYCLE``,
   *    ``D_WAVETABLE`` (moves through a set of waveforms, built in or from a file),
   *    ``D_PINK`` (pink noise), ``D_RAND`` (interpolated random signal),
   *    ``D_RECT`` and ``D_TRI`` (antialiased pulse and triangle; ``D_SAW`` is
   *    antialiased too), ``D_CLICK`` (an impulse or short waveform on a bang),
   *    `D_KINK` (phase distortion of a 0..1 ramp),
   *    ``D_OSCBANK`` and ``D_IOSCBANK`` (additive oscillator banks),
   *    ``D_TRIANGLE`` and ``D_TRAPEZOID`` (shapes read by a 0..1 phase),
   *    ``D_SIG`` (a number as a constant signal), ``D_COUNT`` (a sample
   *    counter), ``D_TECHNO`` (a step sequencer read by a 0..1 phase), ``D_UPDOWN``
   *    (a
   * trapezoid envelope with fixed attack and release times), ``D_SHAPE`` (a
   * breakpoint envelope played over the length of a ramp), ``D_RAMP`` (a single
   * ramp started by a trigger signal), ``D_RATE`` (a 0..1 ramp time-scaled in
   * phase with its input), ``D_SUBDIV`` (each cycle of a 0..1 ramp split into
   * whole-number sub-ramps), ``D_STEPDIV`` (a 0..1 ramp per step of a stepped
   * function), ``D_STEPFUN`` (a breakpoint function played one segment per
   * cycle of a 0..1 ramp), ``D_SWING`` (each cycle of a 0..1 ramp split into two unequal
   * ramps), ``D_TWIST`` (a 0..1 ramp bent into an exponential curve),
   * ``D_SNOWFALL`` (a particle of one to four values moving while a 0..1 ramp
   * runs), ``D_TRAIN`` (a 0/1 pulse train with its period in ms), ``D_ADSR`` (a
   * gate- or number-triggered ADSR envelope), ``D_CURVE`` (curved ramp segments
   * played back to back), ``D_ZIGZAG`` (an editable breakpoint function played
   * at any speed), ``D_SEQ`` (events stored at phase positions and sent when
   * a 0..1 ramp crosses them), ``D_SYNC`` (a 0..1 ramp once per beat of a
   * tempo, tap tempo, MIDI beat clock or a click track), ``D_STRING`` (a string
   * that is plucked or struck), ``D_MODAL`` (a bar, bell, plate, skin or glass
   * that is struck, or a body for a signal), ``D_REED`` (a clarinet that is
   * blown), ``D_KICK``, ``D_SNARE``, ``D_TOM``, ``D_HAT`` and ``D_CLAP`` (drums
   * that are hit by a number or a bang).
   *  - DSP analysis: ``D_SNAPSHOT``, ``D_WHERE`` (elapsed and remaining time
   *    of a 0..1 ramp's cycle), ``D_WHAT`` (an impulse each time a 0..1 ramp
   *    passes one of a list of values), ``D_STEPCOUNTER`` (the jumps of a
   *    signal counted through a sequence of counts), ``D_CHANGE`` (1, -1 or 0
   *    as a signal rises, falls or stays the same), ``D_EDGE`` (bangs on
   *    zero / non-zero transitions), ``D_THRESH`` (1 from a high threshold
   *    down to a low one), ``D_SPIKE`` (the time between zero to non-zero
   *    transitions), ``D_ZEROX`` (zero crossings per block and a click on
   *    each), ``D_PEAKAMP`` (the peak amplitude since the last report), ``D_AVERAGE``
   *    (the running average over the last N samples), ``D_AVG`` (the
   *    average absolute value since the last report), ``D_MINMAX`` (the
   *    running minimum and maximum), ``D_CAPTURE`` (signal samples stored
   *    and dumped as lists), ``D_LOUDNESS`` (EBU R 128 loudness in LUFS),
   *    ``D_FZERO`` (the fundamental frequency, peak amplitude and onsets),
   *    ``D_METER`` (a peak meter), ``D_LEVELMETER`` (an RMS meter in dB with
   *    VU or PPM ballistics), ``D_GRIDMETER`` (the levels of several signals
   *    as the brightness of a grid of cells), ``D_NUMBER`` (a signal monitor
   *    and constant generator: MSP's debugging number box), ``D_SCOPE``
   *    (an oscilloscope's traces of a signal or an X/Y pair),
   *    ``D_SPECTROSCOPE`` (a spectrum analyser's frames, for a spectrogram
   *    or a sonogram), ``D_PLOT`` (the data and axes of a 2-D plot, from
   *    lists, a signal or a buffer).
   *  - DSP delay: `D_TAPIN`, `D_TAPOUT`, `D_COMB`, `D_TEETH`, `D_DELAY`,
   *    ``D_PITCHSHIFT`` (a real-time pitch shifter), ``D_RETUNE`` (pitch
   *    detection and correction toward a scale).
   *  - DSP dynamics: ``D_NORMALIZE`` (scaling by the running peak),
   *    ``D_GAIN`` (a mixer fader with a log taper).
   *  - DSP sampling: ``D_BUFFER``, ``D_INFO`` (a buffer's details),
   *    ``D_PEEK`` (one sample read or written by message), ``D_POKE`` (a
   *    signal written at signal-rate indexes), ``D_INDEX`` (a buffer read
   *    at signal-rate indexes, without interpolation), ``D_TABLE`` (a
   *    buffer read as a table of values: lookup, stepping, random draws),
   *    ``D_LOOKUP`` (a buffer used as a transfer function: -1 to 1 in, the
   *    table's value out, for waveshaping),
   *    ``D_RECORD`` (signals recorded into a buffer, once or in a loop),
   *    ``D_PLAY`` (a buffer played from a start to an end point, or at
   *    signal-rate positions), ``D_GROOVE`` (a buffer played at a
   *    signal-rate speed between loop points, with a sync output),
   *    ``D_PHASEGROOVE`` (a buffer's loop read where a 0 to 1 ramp says),
   *    ``D_GRAINS`` (a buffer played as a cloud of grains),
   *    ``D_SFINFO`` (a sound file's channels, rate, length and format),
   *    ``D_WAVE`` (a buffer region read as one cycle at a 0 to 1 phase: a
   *    wavetable), ``D_WAVE2D`` (the same, crossfaded across rows),
   *    ``D_BUFFIR`` (a FIR filter whose taps are part of a buffer),
   *    ``D_STUTTER`` (the latest input copied on a trigger and replayed
   *    by phase), ``D_STRETCH`` (a buffer's length and pitch changed in
   *    the background), ``D_WAVEFORM`` (the view and edits of a waveform
   *    display of a buffer), ``D_POLYBUFFER`` (a numbered collection of
   *    buffers, name.1, name.2 ...), ``D_SFPLAY`` (sound files streamed
   *    from disk, with cues), ``D_SFLIST`` (cues shared by name between
   *    ``~sfplay`` objects), ``D_SFRECORD`` (signals recorded to a sound
   *    file on disk), ``D_PLAYLIST`` (a list of sound files with
   *    selections, played from disk one clip at a time; the host draws),
   *    ``D_SFIZZ`` (an SFZ sampled instrument played by keys or MIDI).
   *  - DSP routing: ``D_GATE`` (a signal sent to one of several outlets),
   *    ``D_SELECTOR`` (one of several signals passed to the outlet),
   *    ``D_MATRIX`` (every input to every output at a ramped gain),
   *    ``D_TYPEROUTE`` (a signal out one outlet, messages out the other),
   *    ``D_SEND`` / ``D_RECEIVE`` (signals sent and received by name,
   *    without a cord).
   *  - DSP spectral: ``D_FFT`` / ``D_IFFT`` (a streaming Fourier transform
   *    and its inverse, frame by frame), ``D_PFFT`` (a subpatch run once per
   *    short-time spectral frame) with ``D_FFTIN`` / ``D_FFTOUT`` /
   *    ``D_FFTINFO`` (its inputs, outputs and frame report), ``D_VECTRAL``
   *    (frames smoothed index by index), ``D_FRAMEDELTA`` /
   *    ``D_FRAMEACCUM`` (the change and the running sum of every bin
   *    across frames), ``D_FRAMEAVERAGE`` / ``D_FRAMESMOOTH`` (every bin
   *    averaged over the last frames, and along its own frame), ``D_FRAME`` /
   *    ``D_FRAMESNAP`` (a list as a frame, and a frame as lists),
   *    ``D_GIZMO`` (a spectral pitch shifter that moves the peaks),
   *    ``D_FBINSHIFT`` (a spectral frequency shifter).
   *  - DSP math: ``D_ADD``, ``D_MULTIPLY``, ``D_CLIP``, ``D_REVERSESUBSTRACT``,
   *    ``D_REVERSEDIVIDE``, ``D_MODULO``, ``D_PLUSEQUALS``,
   *    ``D_DELTA`` (difference between successive samples), ``D_DEGRADE``
   *    (sample-rate and bit-depth reduction), ``D_DOWNSAMPLE`` (sample and
   *    hold every N samples), ``D_OVERDRIVE`` (soft-clipping distortion),
   *    ``D_SATURATE`` (saturation and wavefolding with little aliasing),
   *    ``D_PONG`` (folding, wrapping or clipping into a range), ``D_SCALE``
   *    (mapping one range onto another).
   *  - DSP comparison: ``D_EQUAL``,
   * ``D_NOTEQUAL``, ``D_GREATER``, ``D_GREATEREQUAL``,
   *    ``D_LESS``, ``D_LESSEQUAL``,
   * ``D_MINIMUM``, ``D_MAXIMUM``.
   *  - DSP trigonometry: ``D_COS`` (0..1 phase), ``D_COSX``, ``D_SINX``,
   *    ``D_TANX``, ``D_ACOS``, ``D_ASIN``, ``D_ATAN``, ``D_ATAN2``, ``D_COSH``,
   *    `D_SINH`, `D_TANH`, `D_ACOSH`, `D_ASINH`, `D_ATANH`.
   *  - DSP elementary math: `D_ABS`, `D_SQRT`, `D_POW` (exponent left,
   *    base right, as Max's `pow~`), `D_LOG`, `D_ROUND`, `D_TRUNC`.
   *  - DSP bitwise: `D_BITAND`, `D_BITOR`, `D_BITXOR`, `D_BITNOT`,
   *    `D_BITSHIFT`, `D_BITSAFE` (32-bit float patterns or integers).
   *  - DSP conversion: `D_MTOF`, `D_FTOM`, `D_ATODB`, `D_DBTOA` (dBFS,
   *    0 dB = 1), `D_MSTOSAMPS`, `D_SAMPSTOMS` (live sample rate).
   *  - DSP polar: `D_CARTOPOL`, `D_POLTOCAR`, `D_PHASEWRAP` (-pi..pi).
   *  - Control math: ``G_ADD``, ``G_DIVIDE``, ``G_REVERSESUBSTRACT``,
   *    ``G_REVERSEDIVIDE``, ``G_MODULO``, ``G_INTDIVIDE``.
   *  - Operand order: ``G_SWAP``.
   *  - Elementary math: ``G_ABS``, ``G_SQRT``, ``G_POW``, ``G_ROUND``.
   *  - Range mapping: ``G_SCALE``, ``G_ZMAP``, ``G_LINEDRIVE``.
   *  - Range limiting: ``G_CLIP``, ``G_PONG``.
   *  - Range routing: ``G_SPLIT``.
   *  - Smoothing: ``G_SLIDE``.
   *  - Expressions: ``G_EXPR``, ``G_VEXPR``.
   *  - Trigonometry / hyperbolics: ``G_SIN``, ``G_COS``, ``G_TAN``,
   *    ``G_ASIN``, ``G_ACOS``, ``G_ATAN``, ``G_ATAN2``, ``G_SINH``,
   *    ``G_COSH``, ``G_TANH``, ``G_ASINH``, ``G_ACOSH``, ``G_ATANH``.
   *  - Comparison / logic: ``G_EQUAL``, ``G_LESS``, ``G_LOGICALAND``, ...
   *  - Running comparison: ``G_MAXIMUM``, ``G_MINIMUM``.
   *  - Running extremes: ``G_PEAK``, ``G_TROUGH``.
   *  - Threshold crossing: ``G_PAST``.
   *  - Change detection: ``G_CHANGE``.
   *  - Zero-crossing edges: ``G_TOGEDGE``.
   *  - Bitwise: ``G_BITAND``, ``G_BITOR``, ``G_SHIFTLEFT``, ``G_SHIFTRIGHT``.
   *  - DSP filters: ``D_LOWPASS``, ``D_HIGHPASS``, ``D_BANDPASS``, ``D_VCF``,
   *    ``D_SAH`` (sample and hold), ``D_SASH`` (sample and hold with memory),
   *    ``D_STASH`` (store and recall signal values),
   *    ``D_ONEPOLE`` (single-pole lowpass), ``D_LORES`` (resonant lowpass),
   *    ``D_RESON`` (resonant bandpass), ``D_SVF`` (state-variable filter),
   *    ``D_VAFILTER`` (four analog circuits, with drive),
   *    ``D_BIQUAD`` (coefficient-driven biquad), ``D_ALLPASS`` (Schroeder
   *    allpass), ``D_CASCADE`` (biquads in series),
   *    ``D_FILTERCOEFF`` (biquad coefficients
   * at signal rate), ``D_CROSS`` (third-order crossover),
   *    ``D_FFFB`` (bank of parallel bandpasses), ``D_HILBERT`` (phase
   *    quadrature filter), ``D_FREQSHIFT`` (single-sideband frequency
   *    shifter), ``D_PHASESHIFT`` (second-order allpass),
   *    ``D_SLIDE`` (logarithmic slide), ``D_RAMPSMOOTH`` (linear
   *    smoothing), ``D_DELTACLIP`` (slew limiter).
   *  - Filter design: ``G_FILTERDESIGN`` (Butterworth and Chebyshev
   *    filters as second-order sections), ``G_FILTERDETAIL`` (the response
   *    of a filter given as sections), `D_FILTERGRAPH` (the bands of a filter
   *    editor, sent as coefficients), ``D_ZPLANE`` (sections as poles and
   *    zeroes on the z plane).
   *  - I/O: ``D_DAC``, ``D_ADC``, ``D_EZDAC``, ``D_EZADC``, ``D_LINE``.
   *  - DSP status: ``D_DSPSTATE`` (DSP on/off, sample rate, block size),
   *    ``D_DSPTIME`` (ms of audio rendered), ``D_DSPSTRESS`` (render load).
   *  - Control: ``G_INT``, ``G_FLOAT``, ``G_SLIDER``, ``G_RSLIDER``,
   *    ``G_XYSLIDER``, ``G_MULTISLIDER``, ``G_MATRIXCTRL``, ``G_FUNCTION``,
   *    ``G_KSLIDER``, ``G_NSLIDER``, ``G_DIAL``, ``G_INCDEC``, ``G_RANDOM``.
   *  - Proximity fields: ``G_NODES``.
   *  - Indexed selection: ``G_UMENU``, ``G_RADIOGROUP``, ``G_TAB``.
   *  - Labelled switches: ``G_LED``, ``G_TEXTBUTTON``.
   *  - Text entry: ``G_TEXTEDIT``.
   *  - Presets: ``G_PRESET``.
   *  - Timing: ``G_METRO``, ``G_DELAY``, ``G_PIPE``, ``G_TRANSPORT``,
   *    ``G_SETCLOCK``,
   *    ``G_WHEN``, ``G_TRANSLATE``, ``G_TIMEPOINT``, ``G_TEMPO``,
   *    ``G_CLOCKER``, ``G_TIMER``,
   *    ``G_SPEEDLIM``, ``G_QLIM``, ``G_THRESH``, ``G_QUICKTHRESH``,
   *    ``G_LINE``, ``G_BLINE``.
   *  - Registers: ``G_COUNTER``, ``G_ACCUM``.
   *  - Randomness: ``G_RANDOM``, ``G_DRUNK``, ``G_URN``, ``G_DECIDE``,
   *    ``G_PROB``, ``G_ANAL``, ``G_HISTO``.
   *  - Statistics: ``G_ANAL``, ``G_HISTO``, ``G_MEAN``.
   *  - Shared state: ``G_VALUE``.
   *  - Collections: ``G_COLL``, ``G_BAG``, ``G_CAPTURE``, ``G_FUNBUFF``,
   *    ``G_TABLE``, ``G_TEXTFILE``, ``G_QLIST``, ``G_MTR``, ``G_SEQ``.
   *  - Dictionaries: ``G_DICT``, ``G_DICT_COMPARE``, ``G_DICT_DESERIALIZE``,
   *    ``G_DICT_GROUP``, ``G_DICT_ITER``, ``G_DICT_JOIN``, ``G_DICT_PACK``,
   *    ``G_DICT_PRINT``, ``G_DICT_ROUTE``, ``G_DICT_SERIALIZE``,
   *    ``G_DICT_SLICE``, ``G_DICT_STRIP``, ``G_DICT_UNPACK``.
   *  - Arrays: ``G_ARRAY``, ``G_ARRAY_AT``, ``G_ARRAY_LENGTH``,
   *    ``G_ARRAY_PUSH``, ``G_ARRAY_POP``, ``G_ARRAY_SHIFT``,
   *    ``G_ARRAY_UNSHIFT``, ``G_ARRAY_INSERT``, ``G_ARRAY_REMOVE``,
   *    ``G_ARRAY_INDEXOF``, ``G_ARRAY_INDEX``, ``G_ARRAY_INDEXMAP``,
   *    ``G_ARRAY_REVERSE``, ``G_ARRAY_ROTATE``, ``G_ARRAY_SCRAMBLE``,
   *    ``G_ARRAY_SHUFFLE``, ``G_ARRAY_SORT``, ``G_ARRAY_MIN``,
   *    ``G_ARRAY_MAX``, ``G_ARRAY_MEAN``, ``G_ARRAY_MEDIAN``,
   *    ``G_ARRAY_MODE``, ``G_ARRAY_STDDEV``, ``G_ARRAY_SLICE``,
   *    ``G_ARRAY_SUBARRAY``, ``G_ARRAY_SUB``, ``G_ARRAY_SPLIT``,
   *    ``G_ARRAY_UNION``, ``G_ARRAY_SECT``, ``G_ARRAY_UNIQUE``,
   *    ``G_ARRAY_CONCAT``, ``G_ARRAY_JOIN``, ``G_ARRAY_FILL``,
   *    ``G_ARRAY_FLATTEN``, ``G_ARRAY_TOLIST``, ``G_ARRAY_TOSTRING``,
   *    ``G_ARRAY_TOSYMBOL``, ``G_ARRAY_DESERIALIZE``, ``G_ARRAY_ITER``,
   *    ``G_ARRAY_EXPR``, ``G_ARRAY_MAP``, ``G_ARRAY_FILTER``,
   *    ``G_ARRAY_REDUCE``, ``G_ARRAY_EVERY``, ``G_ARRAY_SOME``,
   *    ``G_ARRAY_FOREACH``, ``G_ARRAY_CHANGE``, ``G_ARRAY_COMPARE``,
   *    ``G_ARRAY_GROUP``, ``G_ARRAY_REPLACE``, ``G_ARRAY_REGEXP``,
   *    ``G_ARRAY_ROUTEPASS``, ``G_ARRAY_RANDOM``, ``G_ARRAY_STREAM``,
   *    ``G_ARRAY_THIN``, ``G_ARRAY_TUPLEWISE``, ``G_ARRAY_WRAP``.
   *  - Debugging: ``G_PRINT``, ``G_DICT_PRINT``.
   *  - Initialisation: ``G_LOADBANG``, ``G_LOADMESS``.
   *  - Encapsulation: ``PATCHER``, ``G_INLET``, ``G_OUTLET``, ``D_INLET``,
   *    ``D_OUTLET``, ``D_MUTE``, ``D_PASS``, ``D_BEGIN``, ``D_POLY``,
   *    ``G_VOICE_IN``, ``G_VOICE_OUT``, ``D_VOICE_IN``, ``D_VOICE_OUT``,
   *    ``D_THISPOLY``.
   *  - Parameters of the patch: ``G_PARAM``, ``D_PARAM``.
   *  - Messaging: ``G_SEND``, ``G_RECEIVE``, ``G_FORWARD``, ``G_ROUTE``,
   *    ``G_ROUTEPASS``,
   *    ``G_SEL``, ``G_TRIGGER``, ``G_BANGBANG``, ``G_ONEBANG``, ``G_NEXT``,
   *    ``G_MATCH``,
   *    ``G_BONDO``, ``G_BUDDY``, ``G_CYCLE``, ``G_BUCKET``, ``G_SPRAY``,
   *    ``G_FUNNEL``, ``G_DECODE``, ``G_GATE``, ``G_SWITCH``, ``G_ROUTER``,
   *    ``G_MATRIX``, ``G_IF``, ``G_REGEXP``.
   *  - Message construction: ``G_PREPEND``, ``G_APPEND``, ``G_SUBSTITUTE``,
   *    ``G_SPRINTF``, ``G_TOSYMBOL``, ``G_FROMSYMBOL``, ``G_COMBINE``,
   *    ``G_SPELL``, ``G_ATOI``, ``G_ITOA``, ``G_TOLOWER``, ``G_TOUPPER``.
   *  - List processing: ``G_ZL``, ``G_PACK``, ``G_PAK``, ``G_UNPACK``,
   *    ``G_JOIN``, ``G_UNJOIN``, ``G_LISTFUNNEL``.
   *  - Iteration: ``G_UZI``, ``G_ITER``.
   *  - MIDI out: ``M_OUT``, ``M_NOTEON``, ``M_NOTEOFF``, ``M_CONTROL``,
   *    ``M_BENDOUT``.
   *  - MIDI in: ``M_IN``, ``M_NOTEIN``, ``M_CTLIN``, ``M_BENDIN``,
   *    ``M_PGMIN``, ``M_TOUCHIN``, ``M_POLYIN``, ``M_RTIN``.
   *  - Extended-precision MIDI: ``M_XBENDIN``, ``M_XBENDIN2``, ``M_XCTLIN``,
   *    ``M_XNOTEIN``, ``M_XMIDIIN``, ``M_XBENDOUT``, ``M_XBENDOUT2``,
   *    ``M_XCTLOUT``, ``M_XNOTEOUT``.
   *  - Parameter numbers: ``M_RPNIN``, ``M_NRPNIN``, ``M_RPNOUT``,
   *    ``M_NRPNOUT``.
   *  - MIDI polyphonic expression: ``M_MPECONFIG``, ``M_MPEFORMAT``,
   *    ``M_MPEPARSE``, ``M_POLYMIDIIN``.
   *  - MIDI codec: ``M_PARSE``, ``M_FORMAT``.
   *  - MIDI system exclusive: ``M_SYSEXIN``, ``M_SXFORMAT``.
   *  - MIDI devices: ``M_MIDIINFO``.
   *  - MIDI hygiene: ``M_MIDIFLUSH``, ``M_MAKENOTE``, ``M_STRIPNOTE``,
   *    ``M_FLUSH``, ``M_SUSTAIN``.
   *  - Voice allocation: ``M_POLY``.
   *  - The note of a synth voice: ``M_VOICE``, ``M_VOICECTL``.
   *  - Note analysis: ``M_BORAX``.
   *  - Note bookkeeping: ``M_OFFER``.
   *  - Conversion: ``MIDITOFREQUENCY``, ``FREQUENCYTOMIDI``, ``G_ATODB``,
   *    ``G_DBTOA``, ``G_CARTOPOL``, ``G_POLTOCAR``.
   */
  struct API OBJ {
    // Encapsulation (issue #545). ``PATCHER`` names two things on purpose: the
    // type a ``YSE::patcher`` itself reports, and the type of a *subpatcher*
    // object created inside one. A subpatcher is a patcher, and the object that
    // stands for it is deliberately not given a second name — Max ships ``p``
    // as an alias for ``patcher`` and one name is enough. The two never collide
    // in practice because the root patcher is not one of its own objects.
    //
    // ``G_INLET`` / ``G_OUTLET`` are the boundary of a subpatcher: the parent's
    // cords land on them, and inside the subpatcher they are ordinary
    // pass-through objects. See genericObjects/gSubpatcher.h for the model.
    //
    // ``D_INLET`` / ``D_OUTLET`` are the audio-rate half of that boundary
    // (issue #764) — the same pass-through with the same index, carrying a
    // buffer instead of a message. They are separate objects rather than a
    // dual-natured `.inlet` because ``IsDSPObject()`` is what the graph
    // compiler, every palette and every binding read to decide what an object
    // *is*, and one object cannot answer both honestly. **The index space is
    // shared**: a subpatcher has one set of pins, so `~inlet 2` and `.inlet 2`
    // both claim boundary inlet 2 and ``Connect(source, 0, sub, 2)`` resolves to
    // whichever of them exists. See genericObjects/dInlet.h.
    DEFOBJ(PATCHER, "patcher");
    DEFOBJ(G_INLET, ".inlet");
    DEFOBJ(G_OUTLET, ".outlet");
    DEFOBJ(D_INLET, "~inlet");
    DEFOBJ(D_OUTLET, "~outlet");
    // Subpatch DSP enable (issue #1137): ``~mute`` mutes the subpatchers its
    // cords reach, ``~pass`` forwards its input (silence while muted, like
    // every muted object) and ``~begin`` is a constant 0. See
    // genericObjects/pMute.h.
    DEFOBJ(D_MUTE, "~mute");
    DEFOBJ(D_PASS, "~pass");
    DEFOBJ(D_BEGIN, "~begin");
    // Voice instancing (issue #1040): ``~poly`` plays N copies of the
    // subpatch inside it; ``.in`` / ``.out`` carry messages and ``~in`` /
    // ``~out`` signals between a voice and the ~poly's pins, and
    // ``~thispoly`` reports a voice's busy and mute state. MSP's ``poly~``,
    // ``in``, ``out``, ``in~``, ``out~`` and ``thispoly~``. See
    // genericObjects/dPoly.h.
    DEFOBJ(D_POLY, "~poly");
    DEFOBJ(G_VOICE_IN, ".in");
    DEFOBJ(G_VOICE_OUT, ".out");
    DEFOBJ(D_VOICE_IN, "~in");
    DEFOBJ(D_VOICE_OUT, "~out");
    DEFOBJ(D_THISPOLY, "~thispoly");

    DEFOBJ(D_DAC, "~dac");
    DEFOBJ(D_ADC, "~adc");
    DEFOBJ(D_EZDAC, "~ezdac");
    DEFOBJ(D_EZADC, "~ezadc");
    // DSP status reports (issue #1172): the patcher's DSP switch, sample rate
    // and block size; ms rendered; the render load. See
    // genericObjects/pDspStatus.h.
    DEFOBJ(D_DSPSTATE, "~dspstate");
    DEFOBJ(D_DSPTIME, "~dsptime");
    DEFOBJ(D_DSPSTRESS, "~dspstress");
    DEFOBJ(G_RECEIVE, ".r");
    DEFOBJ(G_SEND, ".s");
    // The public parameters of a patch, which the host lists and sets by name
    // (issue #1495): as a number and as a signal. See genericObjects/gParam.h.
    DEFOBJ(G_PARAM, ".param");
    DEFOBJ(D_PARAM, "~param");

    DEFOBJ(D_LINE, "~line");

    DEFOBJ(D_SINE, "~sine");
    DEFOBJ(D_SAW, "~saw");
    DEFOBJ(D_RECT, "~rect");
    DEFOBJ(D_TRI, "~tri");
    DEFOBJ(D_PHASOR, "~phasor");
    DEFOBJ(D_CYCLE, "~cycle");
    DEFOBJ(D_WAVETABLE, "~wavetable");
    DEFOBJ(D_NOISE, "~noise");
    DEFOBJ(D_PINK, "~pink");
    DEFOBJ(D_RAND, "~rand");
    DEFOBJ(D_CLICK, "~click");
    DEFOBJ(D_KINK, "~kink");
    DEFOBJ(D_OSCBANK, "~oscbank");
    DEFOBJ(D_IOSCBANK, "~ioscbank");
    DEFOBJ(D_TRIANGLE, "~triangle");
    DEFOBJ(D_TRAPEZOID, "~trapezoid");
    DEFOBJ(D_SIG, "~sig");
    DEFOBJ(D_COUNT, "~count");
    DEFOBJ(D_TECHNO, "~techno");
    DEFOBJ(D_UPDOWN, "~updown");
    DEFOBJ(D_SHAPE, "~shape");
    DEFOBJ(D_RAMP, "~ramp");
    DEFOBJ(D_RATE, "~rate");
    DEFOBJ(D_SUBDIV, "~subdiv");
    DEFOBJ(D_STEPDIV, "~stepdiv");
    DEFOBJ(D_STEPFUN, "~stepfun");
    DEFOBJ(D_SWING, "~swing");
    DEFOBJ(D_TWIST, "~twist");
    DEFOBJ(D_SNOWFALL, "~snowfall");
    DEFOBJ(D_TRAIN, "~train");
    DEFOBJ(D_ADSR, "~adsr");
    DEFOBJ(D_CURVE, "~curve");
    DEFOBJ(D_ZIGZAG, "~zigzag");
    DEFOBJ(D_SEQ, "~seq");
    DEFOBJ(D_SYNC, "~sync");
    DEFOBJ(D_STRING, "~string");
    DEFOBJ(D_MODAL, "~modal");
    DEFOBJ(D_REED, "~reed");
    DEFOBJ(D_KICK, "~kick");
    DEFOBJ(D_SNARE, "~snare");
    DEFOBJ(D_TOM, "~tom");
    DEFOBJ(D_HAT, "~hat");
    DEFOBJ(D_CLAP, "~clap");

    DEFOBJ(D_SNAPSHOT, "~snapshot");
    DEFOBJ(D_WHERE, "~where");
    DEFOBJ(D_WHAT, "~what");
    DEFOBJ(D_STEPCOUNTER, "~stepcounter");
    DEFOBJ(D_CHANGE, "~change");
    DEFOBJ(D_EDGE, "~edge");
    DEFOBJ(D_THRESH, "~thresh");
    DEFOBJ(D_SPIKE, "~spike");
    DEFOBJ(D_ZEROX, "~zerox");
    DEFOBJ(D_PEAKAMP, "~peakamp");
    DEFOBJ(D_AVERAGE, "~average");
    DEFOBJ(D_AVG, "~avg");
    DEFOBJ(D_MINMAX, "~minmax");
    DEFOBJ(D_LOUDNESS, "~loudness");
    DEFOBJ(D_FZERO, "~fzero");
    DEFOBJ(D_METER, "~meter");
    DEFOBJ(D_LEVELMETER, "~levelmeter");
    DEFOBJ(D_GRIDMETER, "~gridmeter");
    DEFOBJ(D_NUMBER, "~number");
    DEFOBJ(D_SCOPE, "~scope");
    DEFOBJ(D_SPECTROSCOPE, "~spectroscope");
    DEFOBJ(D_PLOT, "~plot");
    DEFOBJ(D_CAPTURE, "~capture");

    DEFOBJ(D_TAPIN, "~tapin");
    DEFOBJ(D_TAPOUT, "~tapout");
    DEFOBJ(D_COMB, "~comb");
    DEFOBJ(D_TEETH, "~teeth");
    DEFOBJ(D_DELAY, "~delay");
    DEFOBJ(D_PITCHSHIFT, "~pitchshift");
    DEFOBJ(D_RETUNE, "~retune");

    DEFOBJ(D_NORMALIZE, "~normalize");
    DEFOBJ(D_LIMI, "~limi");
    DEFOBJ(D_PEAKLIM, "~peaklim");
    DEFOBJ(D_COMP, "~comp");
    DEFOBJ(D_MULTIBAND, "~multiband");
    DEFOBJ(D_GAIN, "~gain");

    DEFOBJ(D_BUFFER, "~buffer");
    DEFOBJ(D_INFO, "~info");
    DEFOBJ(D_PEEK, "~peek");
    DEFOBJ(D_POKE, "~poke");
    DEFOBJ(D_INDEX, "~index");
    DEFOBJ(D_TABLE, "~table");
    DEFOBJ(D_LOOKUP, "~lookup");
    DEFOBJ(D_RECORD, "~record");
    DEFOBJ(D_PLAY, "~play");
    DEFOBJ(D_GROOVE, "~groove");
    DEFOBJ(D_PHASEGROOVE, "~phasegroove");
    DEFOBJ(D_GRAINS, "~grains");
    DEFOBJ(D_SFINFO, "~sfinfo");
    DEFOBJ(D_WAVE, "~wave");
    DEFOBJ(D_WAVE2D, "~2d.wave");
    DEFOBJ(D_BUFFIR, "~buffir");
    DEFOBJ(D_STUTTER, "~stutter");
    DEFOBJ(D_STRETCH, "~stretch");
    DEFOBJ(D_WAVEFORM, "~waveform");
    DEFOBJ(D_POLYBUFFER, "~polybuffer");
    DEFOBJ(D_SFPLAY, "~sfplay");
    DEFOBJ(D_SFLIST, "~sflist");
    DEFOBJ(D_SFRECORD, "~sfrecord");
    DEFOBJ(D_PLAYLIST, "~playlist");
    DEFOBJ(D_SFIZZ, "~sfizz");

    DEFOBJ(D_GATE, "~gate");
    DEFOBJ(D_SELECTOR, "~selector");
    DEFOBJ(D_MATRIX, "~matrix");
    DEFOBJ(D_TYPEROUTE, "~typeroute");
    DEFOBJ(D_SEND, "~send");
    DEFOBJ(D_RECEIVE, "~receive");

    DEFOBJ(D_FFT, "~fft");
    DEFOBJ(D_IFFT, "~ifft");
    DEFOBJ(D_PFFT, "~pfft");
    DEFOBJ(D_FFTIN, "~fftin");
    DEFOBJ(D_FFTOUT, "~fftout");
    DEFOBJ(D_FFTINFO, "~fftinfo");
    DEFOBJ(D_VECTRAL, "~vectral");
    DEFOBJ(D_FRAMEDELTA, "~framedelta");
    DEFOBJ(D_FRAMEACCUM, "~frameaccum");
    DEFOBJ(D_FRAMEAVERAGE, "~frameaverage");
    DEFOBJ(D_FRAMESMOOTH, "~framesmooth");
    DEFOBJ(D_FRAME, "~frame");
    DEFOBJ(D_FRAMESNAP, "~framesnap");
    DEFOBJ(D_GIZMO, "~gizmo");
    DEFOBJ(D_FBINSHIFT, "~fbinshift");

    DEFOBJ(G_INT, ".i");
    DEFOBJ(G_FLOAT, ".f");
    DEFOBJ(G_SLIDER, ".slider");
    DEFOBJ(G_RSLIDER, ".rslider");
    // A two-dimensional control pad (issue #563): one gesture carrying two
    // correlated axes, x and y over independently settable ranges. Max's
    // pictslider under an honest name — the picture is a host rendering
    // concern. See guiObjects/gXYSlider.h, including why a position is never
    // sorted the way .rslider's span is.
    DEFOBJ(G_XYSLIDER, ".xyslider");
    DEFOBJ(G_MULTISLIDER, ".multislider");
    DEFOBJ(G_MATRIXCTRL, ".matrixctrl");
    // A breakpoint function editor as one control (issue #561): a bounded,
    // sorted store of (x, y, curve) breakpoints that answers any x with the
    // curved interpolation between its neighbours and bangs out the whole
    // envelope as a ramp list `.line` and `.bline` consume. See
    // guiObjects/gFunction.h — including why it deliberately does not share
    // `.funbuff`'s integer store.
    DEFOBJ(G_FUNCTION, ".function");
    DEFOBJ(G_KSLIDER, ".kslider");
    DEFOBJ(G_NSLIDER, ".nslider");
    // A field of circular nodes a cursor is weighed against (issue #562) — the
    // patcher's morph controller, and the first control whose *output* is a
    // computation over its own state rather than the state itself. One XY
    // position in, per-node distance and normalised weight out. See
    // guiObjects/gNodes.h.
    DEFOBJ(G_NODES, ".nodes");
    // The indexed selector family (issue #556) — one implementation of "a
    // bounded index over a named item list" under the three names a host draws
    // differently. See guiObjects/gItemList.h.
    DEFOBJ(G_UMENU, ".umenu");
    DEFOBJ(G_RADIOGROUP, ".radiogroup");
    DEFOBJ(G_TAB, ".tab");
    DEFOBJ(G_DIAL, ".dial");
    DEFOBJ(G_INCDEC, ".incdec");
    DEFOBJ(G_BUTTON, ".b");
    DEFOBJ(G_TOGGLE, ".t");
    // The labelled switch family (issue #557) — one implementation of "an on/off
    // that carries a name" under the two names a host draws differently. `.b`
    // and `.t` hold the same value and cannot say what they are, which leaves a
    // host rendering a headless patch with a grid of anonymous squares. See
    // guiObjects/gLabelSwitch.h.
    DEFOBJ(G_LED, ".led");
    DEFOBJ(G_TEXTBUTTON, ".textbutton");
    DEFOBJ(G_MESSAGE, ".m");
    DEFOBJ(G_LIST, ".l");
    DEFOBJ(G_TEXT, ".text");
    // An editable string (issue #560) — the one GUI value that is genuinely a
    // mutable string, where `.text` is a fixed label and every other control's
    // string is an immutable creation argument. The input side of the symbol
    // family (`.sprintf`, `.combine`, `.tosymbol`), which until now had no way
    // to receive text from outside a patch. See guiObjects/gTextEdit.h.
    DEFOBJ(G_TEXTEDIT, ".textedit");
    // Snapshot and recall of the patch's control values (issue #564) — Max's
    // preset: numbered slots each holding the captured GUI value of every
    // settable control, restored through the ordinary control-thread message
    // path. Participation is issue #551's settable promise, which is what
    // makes capture and restore the same contract. See guiObjects/gPreset.h.
    DEFOBJ(G_PRESET, ".preset");
    DEFOBJ(G_COUNTER, ".counter");
    DEFOBJ(G_ACCUM, ".accum");
    DEFOBJ(G_SWITCH, ".switch");
    DEFOBJ(G_GATE, ".gate");
    DEFOBJ(G_ROUTE, ".route");
    DEFOBJ(G_ROUTEPASS, ".routepass");
    DEFOBJ(G_ROUTER, ".router");
    DEFOBJ(G_MATRIX, ".matrix");
    DEFOBJ(G_FORWARD, ".forward");
    DEFOBJ(G_VALUE, ".value");
    DEFOBJ(G_SEL, ".sel");
    DEFOBJ(G_TRIGGER, ".trigger");
    DEFOBJ(G_BANGBANG, ".bangbang");
    DEFOBJ(G_ONEBANG, ".onebang");
    DEFOBJ(G_NEXT, ".next");
    DEFOBJ(G_MATCH, ".match");
    DEFOBJ(G_UZI, ".uzi");
    DEFOBJ(G_ITER, ".iter");
    DEFOBJ(G_BONDO, ".bondo");
    DEFOBJ(G_BUDDY, ".buddy");
    DEFOBJ(G_CYCLE, ".cycle");
    DEFOBJ(G_BUCKET, ".bucket");
    DEFOBJ(G_SPRAY, ".spray");
    DEFOBJ(G_FUNNEL, ".funnel");
    DEFOBJ(G_DECODE, ".decode");
    DEFOBJ(G_IF, ".if");
    DEFOBJ(G_REGEXP, ".regexp");
    DEFOBJ(G_PREPEND, ".prepend");
    DEFOBJ(G_APPEND, ".append");
    DEFOBJ(G_SUBSTITUTE, ".substitute");
    DEFOBJ(G_SPRINTF, ".sprintf");
    DEFOBJ(G_TOSYMBOL, ".tosymbol");
    DEFOBJ(G_FROMSYMBOL, ".fromsymbol");
    DEFOBJ(G_COMBINE, ".combine");
    DEFOBJ(G_SPELL, ".spell");
    DEFOBJ(G_ATOI, ".atoi");
    DEFOBJ(G_ITOA, ".itoa");
    // ASCII case folding (issue #810) — the one operation the symbol family was
    // missing. Every comparison in this patcher is exact, so folding both sides
    // to one case is what makes a match case-insensitive. See
    // genericObjects/gCase.h.
    DEFOBJ(G_TOLOWER, ".tolower");
    DEFOBJ(G_TOUPPER, ".toupper");

    DEFOBJ(G_ZL, ".zl");
    DEFOBJ(G_PACK, ".pack");
    DEFOBJ(G_PAK, ".pak");
    DEFOBJ(G_UNPACK, ".unpack");
    DEFOBJ(G_JOIN, ".join");
    DEFOBJ(G_UNJOIN, ".unjoin");
    DEFOBJ(G_LISTFUNNEL, ".listfunnel");

    DEFOBJ(G_COLL, ".coll");
    DEFOBJ(G_BAG, ".bag");
    DEFOBJ(G_CAPTURE, ".capture");
    DEFOBJ(G_FUNBUFF, ".funbuff");
    DEFOBJ(G_TABLE, ".table");
    DEFOBJ(G_TEXTFILE, ".textfile");
    DEFOBJ(G_QLIST, ".qlist");
    DEFOBJ(G_MTR, ".mtr");
    DEFOBJ(G_SEQ, ".seq");

    // A nested key/value dictionary shared by name (issue #550), and the
    // patcher's answer to the reference-passed value question the array (#548),
    // string (#549) and dict epics all asked: an ``OUT_TYPE`` carries a value,
    // never an identity, so a dictionary is **addressed by name** and what
    // travels down a cord is the message ``dictionary <name>``. Storage lives in
    // the ``namedStore.h`` registry (#684) and is resolved once, on the control
    // thread. The twelve ``dict.*`` operations are separate objects written
    // against ``dictStore``; see genericObjects/gDict.h for the whole model.
    DEFOBJ(G_DICT, ".dict");

    // The first of the dict.* operations written against that model (issue
    // #770): both dictionaries are bound from the creation arguments —
    // ``.dict.compare <left> <right>`` — because a dictionary is addressed by
    // name and never passed down a cord. A bang, or the left dictionary's
    // ``dictionary <name>`` reference, reports whether the two hold the same
    // entries.
    DEFOBJ(G_DICT_COMPARE, ".dict.compare");

    // Builds a dictionary from serialised text (issue #771): the target
    // dictionary is bound from the creation argument —
    // ``.dict.deserialize <name>`` — and a list message holding one JSON
    // object (exactly what ``.dict.serialize`` emits) replaces it whole,
    // then announces ``dictionary <name>`` out the outlet. The read half of
    // the interchange pair. The parse runs on the background pool — nlohmann
    // allocates, and the inlet may be the audio thread — and the result is
    // installed by the patcher's block poll one block later.
    DEFOBJ(G_DICT_DESERIALIZE, ".dict.deserialize");

    // Groups a dictionary's entries by a value (issue #772): the source and
    // target dictionaries are bound from the creation arguments —
    // ``.dict.group <source> <target> [<key>]`` — and every grouped entry is
    // written into the target as ``<groupValue>::<originalPath>``, the
    // dictionary of dictionaries the flat store expresses as a path prefix.
    DEFOBJ(G_DICT_GROUP, ".dict.group");

    // Outputs a dictionary's key/value pairs one at a time (issue #773): the
    // dictionary is bound from the creation argument — ``.dict.iter <name>``
    // — and a bang, or the dictionary's ``dictionary <name>`` reference,
    // streams one ``<path> <value...>`` list per entry in storage order,
    // then a done bang. The walk is a snapshot taken at the trigger, so a
    // mutation arriving mid-walk changes the dictionary but not the walk.
    DEFOBJ(G_DICT_ITER, ".dict.iter");

    // Merges two dictionaries into one (issue #774): all three dictionaries
    // are bound from the creation arguments — ``.dict.join <left> <right>
    // <target>`` — and a bang, or the left dictionary's ``dictionary <name>``
    // reference, replaces the target with the left dictionary's entries
    // overlaid by the right's. On a colliding key path the right overwrites
    // the left — Max's own rule — so the left is the base and the right the
    // override, which is the preset-over-defaults layering the object exists
    // for.
    DEFOBJ(G_DICT_JOIN, ".dict.join");

    // Builds a dictionary from a list of named inlets (issue #775): the
    // dictionary is bound from the first creation argument and every
    // argument after it is a key path declaring one inlet — ``.dict.pack
    // <name> <key> [<key> ...]`` — the dictionary counterpart of ``.pack``,
    // with its hot/cold rule: only inlet 0 releases. A trigger replaces the
    // bound dictionary whole with one entry per key path and sends its
    // ``dictionary <name>`` reference, the unit the rest of the family
    // consumes.
    DEFOBJ(G_DICT_PACK, ".dict.pack");

    // Prints a dictionary's contents to the engine log (issue #776): the
    // dictionary is bound from the creation argument — ``.dict.print
    // <name>`` — and a bang, or the dictionary's ``dictionary <name>``
    // reference, dumps it as a nested multi-line JSON document through
    // ``.print``'s lock-free log on-ramp. The debugging instrument for
    // structured data: a dictionary is the one patcher value a patch cannot
    // see by wiring it to a sink, because what a cord carries is only its
    // name.
    DEFOBJ(G_DICT_PRINT, ".dict.print");

    // Routes a dictionary by the keys it holds (issue #777): the dictionary
    // is bound from the first creation argument and every argument after it
    // is a key declaring one outlet, plus a rightmost reject —
    // ``.dict.route <name> <key> [<key> ...]``. A bang, or the dictionary's
    // ``dictionary <name>`` reference, sends the reference — never the
    // contents — out the outlet of the leftmost key present, so a patch
    // that receives dictionaries of several shapes dispatches each to the
    // part of the graph that understands it: what ``.route`` does for list
    // text, for dictionaries. ``gRoute`` is the model, including its
    // rightmost-outlet-is-the-reject rule.
    DEFOBJ(G_DICT_ROUTE, ".dict.route");

    // Serialises a dictionary to text (issue #778): the dictionary is bound
    // from the creation argument — ``.dict.serialize <name>`` — and a bang,
    // or the dictionary's ``dictionary <name>`` reference, sends the whole
    // dictionary out the outlet as one list message holding a single-line
    // compact JSON object — the same document ``DictToJson`` builds for a
    // saved patch, and exactly what ``.dict.deserialize`` parses back. The
    // write half of the pair that makes a dictionary the patcher's
    // interchange format rather than only its store. A document longer than
    // the patcher's list payload bound is refused whole, never truncated.
    DEFOBJ(G_DICT_SERIALIZE, ".dict.serialize");

    // Splits a dictionary at a key path (issue #779): all three dictionaries
    // are bound from the creation arguments —
    // ``.dict.slice <source> <slice> <remainder> [<path>]`` — and a bang, or
    // the source's ``dictionary <name>`` reference, partitions the source:
    // every entry under the path replaces the slice target with the prefix
    // stripped, so the sub-tree becomes a dictionary rooted at itself, and
    // every other entry replaces the remainder target unchanged. Each
    // target's reference then leaves its outlet, remainder first. The
    // operation the flat store makes explicit — a sub-tree is not a value,
    // so extracting one is a bounded prefix scan rather than a lookup.
    DEFOBJ(G_DICT_SLICE, ".dict.slice");

    // Removes a dictionary's entries under a key path, in place (issue
    // #780): the dictionary is bound from the creation argument —
    // ``.dict.strip <name> [<path>]`` — and a bang, or the dictionary's
    // ``dictionary <name>`` reference, erases every entry whose key begins
    // ``<path>::``, leaving everything else untouched, including a leaf
    // stored at exactly the path. The dictionary's reference then leaves the
    // outlet. The branch removal ``.dict``'s ``delete`` cannot spell — one
    // path, not a sub-tree — and the in-place half of ``.dict.slice``'s
    // partition: what a slice leaves in its remainder is what a strip of the
    // same path leaves behind.
    DEFOBJ(G_DICT_STRIP, ".dict.strip");

    // Outputs a dictionary's values on separate outlets (issue #781): the
    // dictionary is bound from the first creation argument and every
    // argument after it is a key path declaring one outlet —
    // ``.dict.unpack <name> <path> [<path> ...]`` — the dictionary
    // counterpart of ``.unpack`` and ``.dict.pack``'s inverse, sharing its
    // key-path conventions so the pair reads as a pair. A bang, or the
    // dictionary's ``dictionary <name>`` reference, snapshots the bound
    // dictionary and sends each path's value out its outlet right to left
    // through ``SendAtom``, so a number leaves as a number; a path the
    // dictionary does not hold sends nothing rather than a zero, ``.dict``'s
    // miss rule.
    DEFOBJ(G_DICT_UNPACK, ".dict.unpack");

    // An ordered, index-addressed sequence shared by name (issue #548), the
    // second type built on the value model ``.dict`` settled: an ``OUT_TYPE``
    // carries a value, never an identity, so an array is **addressed by name**
    // and what travels down a cord is the message ``array <name>``. Storage
    // lives in the ``namedStore.h`` registry (#684) and is resolved once, on the
    // control thread. An element is one atom, so an array and the list text it
    // spells are the same thing seen twice. The ``array.*`` operations are
    // separate objects written against ``arrayStore``; see
    // genericObjects/gArray.h for the whole model.
    DEFOBJ(G_ARRAY, ".array");

    // The first of the array.* operations written against that model (issue
    // #782): the array is bound from the creation argument —
    // ``.array.at <name> [<index>]`` — because an array is addressed by name
    // and never passed down a cord. An int fetches the element at that
    // position, a bang re-fetches at the stored index, and a list of indices
    // is answered whole, as one list in the order asked; a position the
    // array does not have bangs the miss outlet instead. The object a
    // running patch wires an index into, where ``.array``'s own ``get``
    // needs the index inside the message text.
    DEFOBJ(G_ARRAY_AT, ".array.at");

    // The bound array's length, asked for with a bang and answered as one
    // int — ``store->count`` as it stood at the trigger (issue #783). The
    // number every ``.uzi``-driven walk over an array needs before it can
    // start, and the one ``.zl len`` gives for a list. Asked, never
    // announced: a write to the array emits nothing, ``.value``'s rule that
    // an object driven by its inlet does not emit on its own. Zero is a
    // length, not a miss — an empty or unnamed array answers 0 — so there
    // is no miss outlet where ``.array.at`` needs one.
    DEFOBJ(G_ARRAY_LENGTH, ".array.length");

    // The end-mutators (issue #784): the stack and queue operations that turn
    // a shared array into the buffer a generative patch pushes events onto
    // and pops them off. Each binds the array from its creation argument and
    // acts under one hold of the store's guard. ``.array.push`` adds at the
    // end and ``.array.unshift`` at the front — an int, float or symbol as
    // one element, a list whole in the order sent or refused whole — and both
    // emit the array's reference after an add that lands, so the family
    // chains. ``.array.pop`` removes from the end and ``.array.shift`` from
    // the front; both **emit the element they removed** — the difference from
    // ``.array``'s own ``delete`` — and bang a second outlet when the array
    // is empty, a queue-draining loop's exit condition.
    DEFOBJ(G_ARRAY_PUSH, ".array.push");
    DEFOBJ(G_ARRAY_POP, ".array.pop");
    DEFOBJ(G_ARRAY_SHIFT, ".array.shift");
    DEFOBJ(G_ARRAY_UNSHIFT, ".array.unshift");

    // The position-mutators (issue #785): the middle-of-the-array
    // counterparts of the end-mutators, for a position that arrives on a
    // cord — the edit ``.array``'s own ``insert`` / ``delete`` messages
    // cannot take from a patch. Each binds the array from its creation
    // argument and applies at a stored, per-object position under one hold
    // of the store's guard. ``.array.insert`` adds an element — or a list,
    // whole in the order sent or refused whole — shifting the rest up, and
    // emits the array's reference after an insert that lands; a position
    // past the end is a counted refusal. ``.array.remove`` drops the element
    // at the position and **emits it**, the difference from ``.array``'s own
    // ``delete``; a position the array does not have bangs the miss outlet
    // instead. Exact inverses over ``ArrayInsertAt`` / ``ArrayEraseAt``.
    DEFOBJ(G_ARRAY_INSERT, ".array.insert");
    DEFOBJ(G_ARRAY_REMOVE, ".array.remove");

    // The search objects (issue #786): both are one ``ArrayFind`` — the
    // position of the first element spelling a value, scanned under one hold
    // of the store's guard — and they differ only in how the answer leaves.
    // Each binds the array from its creation argument; a value on the hot
    // inlet searches and stores, a bang re-searches with the stored value,
    // seeded by the second creation argument. ``.array.indexof`` answers
    // in-band: one int, the first matching position or -1 on a miss — Max's
    // own answer, the one a patch can test with ``.sel -1``.
    // ``.array.index`` answers on the family's split: the position out one
    // outlet on a hit, a bang out the miss outlet otherwise, so membership
    // is a cord choice rather than a comparison.
    DEFOBJ(G_ARRAY_INDEXOF, ".array.indexof");
    DEFOBJ(G_ARRAY_INDEX, ".array.index");

    // The reordering primitive (issue #787): Max's ``array.indexmap``, the
    // object every custom permutation is built from and the one ``.zl
    // indexmap`` already gives for a list — with the family's zero-based
    // positions. Binds the array from its creation argument; a bang applies
    // the stored map, seeded by the trailing arguments and replaced by a
    // list on the map inlet, and a list on the trigger is applied at the
    // moment it arrives. Each entry picks the element at that position, in
    // map order — entries may repeat, an index naming no element
    // contributes nothing (``AssignOrder``'s rule), and a negative index
    // refuses the whole map. The whole reorder is one hold of the store's
    // guard, through a scratch table the object owns; a reorder that lands
    // emits the array's reference, so the family chains.
    DEFOBJ(G_ARRAY_INDEXMAP, ".array.indexmap");

    // The four permutations (issue #788): each is an index order plus the
    // shared "apply this order to the store" helper, exactly as ``.zl``'s
    // reordering modes each reduce to ``AssignOrder``. All bind the array
    // from the creation argument, permute it under one hold of the store's
    // guard through a scratch table the object owns, and emit the array's
    // reference after a permutation that lands, so the family chains.
    // ``reverse`` counts the order down; ``rotate`` is where the wrapping
    // the base type refuses actually lives, so it takes a signed amount —
    // any magnitude modulo the length, positive toward the end, negative
    // toward the start; ``scramble`` and ``shuffle`` are one Fisher-Yates
    // body under Max's two names for it, seedable per object, publishing
    // the applied order for ``.array.indexmap`` to put a parallel array
    // into the same new order.
    DEFOBJ(G_ARRAY_REVERSE, ".array.reverse");
    DEFOBJ(G_ARRAY_ROTATE, ".array.rotate");
    DEFOBJ(G_ARRAY_SCRAMBLE, ".array.scramble");
    DEFOBJ(G_ARRAY_SHUFFLE, ".array.shuffle");

    // The fifth permutation (issue #789), and the one with a decision the
    // other four do not have: what the comparison is. ``.zl sort``'s
    // ordering over the store's elements — numbers before symbols in both
    // directions, numbers by value, symbols by their characters — through a
    // stable bounded merge sort, under one hold of the store's guard.
    // Negative direction sorts descending, anything else ascending; a sort
    // that lands publishes the applied zero-based order before the array's
    // reference, so ``.array.indexmap`` can put a parallel array into the
    // same new order.
    DEFOBJ(G_ARRAY_SORT, ".array.sort");

    // The six statistics (issue #790): the read-only reducers, each one read
    // of the store under one hold of its guard, answered as a scalar after
    // the guard is released — ``gArrayLength``'s kin, never the mutating
    // permute base. Five reduce the **numeric** elements (a symbol is
    // skipped, not part of the population) and ``mode`` counts every element
    // by its spelling. ``min``/``max``/``mode`` answer with the element
    // itself, typed the way the patcher spells it; ``mean``/``median``/
    // ``stddev`` answer one float. An empty population bangs the empty
    // outlet — the minimum of nothing does not exist, and a sentinel would
    // be indistinguishable from a real answer. ``median`` and ``mode`` sort
    // a scratch the object owns, never the shared store.
    DEFOBJ(G_ARRAY_MIN, ".array.min");
    DEFOBJ(G_ARRAY_MAX, ".array.max");
    DEFOBJ(G_ARRAY_MEAN, ".array.mean");
    DEFOBJ(G_ARRAY_MEDIAN, ".array.median");
    DEFOBJ(G_ARRAY_MODE, ".array.mode");
    DEFOBJ(G_ARRAY_STDDEV, ".array.stddev");

    // The range readers (issue #791): each outputs a *piece* of the array —
    // as the list text it spells, never as a new named array, since creating
    // one would resolve a name on a message path — collected under one hold
    // of the store's guard. Bounds are zero-based and refused negative; past
    // the end they are bounds of a range, so the piece is the intersection
    // with the live elements, and an ask that selects nothing bangs the
    // empty outlet. ``slice`` is JS's exclusive end (0 or absent extends to
    // the array's end, no reverse); ``subarray`` is the inclusive end with
    // the reversed piece permitted, and ``sub`` is its second Max name over
    // one implementation — scramble/shuffle's arrangement. ``split`` cuts
    // head from tail at a boundary, tail sent first, an empty half silent.
    DEFOBJ(G_ARRAY_SLICE, ".array.slice");
    DEFOBJ(G_ARRAY_SUBARRAY, ".array.subarray");
    DEFOBJ(G_ARRAY_SUB, ".array.sub");
    DEFOBJ(G_ARRAY_SPLIT, ".array.split");

    // The set operations (issue #792): read-only, ``.zl``'s semantics for
    // lists — a set operation produces a set, each element once at its
    // first occurrence, equality by the spelling. ``union`` and ``sect``
    // bind **two** names at creation (gDictCompare's arrangement, snapshot
    // included so no two guards are ever held at once — the same-store
    // case would trip over its own try-lock); ``unique`` thins one array,
    // ``.zl thin``'s selection under Max's array.unique name. The result
    // leaves as the list it spells, never as a new named array, and an
    // empty result bangs the empty outlet.
    DEFOBJ(G_ARRAY_UNION, ".array.union");
    DEFOBJ(G_ARRAY_SECT, ".array.sect");
    DEFOBJ(G_ARRAY_UNIQUE, ".array.unique");

    // The "put these together" pair (issue #793), both read-only. ``concat``
    // outputs the left array's elements followed by the right's — everything
    // kept, repeats included, where the set operations thin — on the
    // two-name binding and snapshot ``union``/``sect`` established, as the
    // list text it spells. ``join`` glues one array's elements into one
    // token, the separator (second creation argument, empty by default)
    // between each pair, sent typed the way the patcher spells it and
    // bounded by what a cord carries rather than by the store's element
    // rule — the result is a message, not an element. An empty result bangs
    // the empty outlet on both.
    DEFOBJ(G_ARRAY_CONCAT, ".array.concat");
    DEFOBJ(G_ARRAY_JOIN, ".array.join");

    // The initialiser (issue #794): the one write that *sizes*. A fill
    // replaces the contents — the array becomes exactly ``<count>`` copies
    // of ``<value>``, so a shorter fill shrinks it and 0 clears it — which
    // is what gives an index-addressed write pattern positions to land on,
    // the store refusing an index past the end rather than growing. Count
    // bounded at the store's 256 and refused rather than truncated; the
    // value one atom, Max's left-inlet datum, defaulting to 0.
    DEFOBJ(G_ARRAY_FILL, ".array.fill");

    // The group collapser (issue #795): Max's array.flatten, read-only. An
    // element is one atom, so an array cannot hold an array — what stands
    // where Max's nesting stood is a group of **named** arrays, the names
    // creation arguments (the one portable answer: a name resolves only on
    // the control thread). The result is the arrays' elements in argument
    // order, everything kept — ``concat``'s keep-everything walk over as
    // many as sixteen names, each source read under its own guard alone so
    // no two guards are ever held at once — leaving as the list it spells.
    // An empty result bangs the empty outlet; a result past what a cord
    // carries, or a creation line past the slot table, is refused whole.
    DEFOBJ(G_ARRAY_FLATTEN, ".array.flatten");

    // The converters (issue #796): the array out to everything that is not
    // an array, all three read-only over one binding. One render — the
    // elements collected under one guard hold — three sends: ``tolist`` the
    // list the array spells, typed (one element leaves as the int, float or
    // symbol it is, SendAtoms' rule); ``tostring`` the same characters
    // always as text, never retyped; ``tosymbol`` one whitespace-free token,
    // the elements butted together and never retyped — a symbol is a name.
    // List text past what a cord carries loses its tail, counted
    // (``getvalue``'s rule); the one-token result is refused whole instead
    // (``join``'s rule). An empty result bangs the empty outlet on all
    // three.
    DEFOBJ(G_ARRAY_TOLIST, ".array.tolist");
    DEFOBJ(G_ARRAY_TOSTRING, ".array.tostring");
    DEFOBJ(G_ARRAY_TOSYMBOL, ".array.tosymbol");

    // The reader (issue #797): an array back in from serialised text — one
    // JSON array of typed elements, the exact form ``.array`` saves with a
    // patch, read by the same ``ArrayFromJson`` a saved patch loads through
    // and replacing the bound array whole. The parse runs on the background
    // pool (nlohmann allocates, and the inlet may be the audio thread), so
    // the inlet is a wait-free hand-off and the block poll installs the
    // result and announces ``array <name>`` a block later —
    // ``.dict.deserialize``'s arrangement. A document past what a list
    // payload carries, or one arriving mid-parse, is refused whole; one that
    // is not a JSON array fails, counted, changing nothing.
    DEFOBJ(G_ARRAY_DESERIALIZE, ".array.deserialize");

    // The iterator (issue #798): every element out one at a time, first to
    // last, each typed the way the patcher spells it, then a bang out the
    // done outlet — the ``.uzi`` / ``.iter`` shape applied to stored data.
    // The walk is a snapshot of the array as it stood at the trigger, so a
    // renumbering write arriving mid-walk moves the store, never the walk in
    // flight, and two on one name walk independently — ``.coll``'s
    // per-object pointer rule. A trigger arriving mid-walk is refused and
    // counted, ``.uzi``'s re-entrant start rule. The done bang fires even
    // for an empty array, never for a refused walk.
    DEFOBJ(G_ARRAY_ITER, ".array.iter");

    // The per-element expression family (issue #799): the seven objects
    // that decide what "a function" is in a patcher with no lambda — the
    // per-element computation is text, compiled once on the control thread
    // by ``.expr``'s own ``ExprProgram``, never parsed on a message path.
    // The decisions, settled once for all seven on ``gArrayExprBase``: the
    // expression is a creation argument; ``$1`` binds the element and
    // ``$2`` its position (``reduce`` alone shifts — ``$1`` accumulator,
    // ``$2`` element, ``$3`` position); a symbol element is never seen by
    // the expression — ``expr``/``map``/``foreach`` pass it through
    // unchanged, ``filter`` cannot keep what the expression never
    // accepted, and the fold and the quantifiers skip it (the statistics'
    // population rule); ``map`` writes back and ``filter`` compacts in
    // place, both one hold of the store's guard, announcing the reference
    // — with ``expr`` as the emitting form and ``foreach`` as the
    // streaming one, ``.array.iter``'s snapshot walk with the expression
    // applied in flight. ``every``/``some`` answer 1/0, vacuously on an
    // empty population; an empty fold bangs the empty outlet. A malformed
    // expression fails loudly at parse time and the object then refuses
    // every trigger, counted — never a silent 0 written into shared data.
    DEFOBJ(G_ARRAY_EXPR, ".array.expr");
    DEFOBJ(G_ARRAY_MAP, ".array.map");
    DEFOBJ(G_ARRAY_FILTER, ".array.filter");
    DEFOBJ(G_ARRAY_REDUCE, ".array.reduce");
    DEFOBJ(G_ARRAY_EVERY, ".array.every");
    DEFOBJ(G_ARRAY_SOME, ".array.some");
    DEFOBJ(G_ARRAY_FOREACH, ".array.foreach");

    // The comparison pair (issue #800): both are an element-by-element
    // comparison — count and spelling, in order, the family's byte-compare
    // equality — one against a baseline the object keeps and one against a
    // second bound array. ``change`` polls the bound array against the
    // baseline it replaces on a difference (starting from the empty array,
    // the scalar ``.change``'s creation-argument rule) and emits the
    // reference only on a change — the guard a patch puts in front of
    // expensive downstream work; ``compare`` binds two names at creation
    // (gDictCompare's arrangement, snapshot included so no two guards are
    // ever held at once) and answers 1/0 on every ask.
    DEFOBJ(G_ARRAY_CHANGE, ".array.change");
    DEFOBJ(G_ARRAY_COMPARE, ".array.compare");

    // The bucketer (issue #801): the array's elements grouped by value — one
    // message per distinct value out the group outlet, each bucket whole (the
    // value repeated as often as it occurs, so its length is the value's
    // frequency), buckets in order of first occurrence and equality by the
    // spelling, ``.array.mode``'s rule — then a bang out the done outlet. An
    // element is one atom, so a group of groups cannot leave as one value;
    // the per-bucket message is ``.array.iter``'s shape, over the same
    // snapshot (a write arriving mid-grouping moves the array, never the
    // buckets in flight) and the same re-entrant refusal. A grouping any
    // bucket of which cannot leave whole is refused whole before anything is
    // sent. Deliberately not Max's count batcher of the same name — on the
    // value model that accumulation is ``.array``'s own ``append``.
    DEFOBJ(G_ARRAY_GROUP, ".array.group");

    // The search-and-replace (issue #802): the mutating half of the search
    // pair — ``.array.indexof`` answers where a value is, this rewrites it.
    // EVERY occurrence is replaced (first-only is already ``.array.indexof``
    // into ``.array``'s own ``set``), equality is the spelling, and the
    // number of elements rewritten leaves the count outlet before the
    // reference — right to left — so a patch can tell replaced-nothing from
    // replaced-everything: a replace that matched nothing still landed and
    // reports 0, where a refused one reports nothing. Find hot, replacement
    // cold, both seeded by creation arguments; the whole replace is one hold
    // of the store's guard, and nothing renumbers — every element keeps its
    // position, only its spelling changes.
    DEFOBJ(G_ARRAY_REPLACE, ".array.replace");

    // The pattern filter (issue #803): the elements a regular expression
    // matches, sent as one typed message — order kept, repeats kept — or a
    // no-match bang when nothing matched. The text filter ``.array.filter``
    // cannot be, since its expression never sees a symbol; the pattern is one
    // token, compiled once on the control thread by ``.regexp``'s bounded
    // engine, and the whole scan is one hold of the store's guard with a step
    // budget shared across every element. Deliberately not Max's byte-buffer
    // ``array.regexp`` — on the value model an array is not a subject buffer,
    // and the per-element reporting is ``.array.iter`` into ``.regexp``.
    DEFOBJ(G_ARRAY_REGEXP, ".array.regexp");

    // The dispatcher (issue #804): route an array by the values it holds —
    // ``.route``'s job with the array as the selector, ``.dict.route``'s
    // shape on sequences. One outlet per value argument plus a rightmost
    // reject; a trigger sends the array's reference, never its contents, out
    // the outlet of the leftmost value some element spells exactly — the
    // family's byte compare, presence anywhere in the array. The decision is
    // one hold of the store's guard, released before the send.
    DEFOBJ(G_ARRAY_ROUTEPASS, ".array.routepass");

    // The picker (issue #805): one random element out — one guarded read at
    // a position drawn from the per-object, seedable source .drunk, .urn and
    // .array.scramble share, exactly one draw per element that leaves, so a
    // seeded patch replays its picks. Repeats allowed — drawing without
    // replacement is .urn's behaviour, a second object rather than a mode.
    // The element leaves typed by its spelling; an empty or unnamed
    // (private) array bangs the empty outlet instead, taking no draw.
    DEFOBJ(G_ARRAY_RANDOM, ".array.random");

    // The window builder (issue #806): a stream of values collected into the
    // last N of them, sliding in a *shared, named* array — ``.zl stream``'s
    // operation on the value model, so the window is addressable by the whole
    // family rather than travelling as text. Every arriving value appends and
    // the oldest slides off the front — the O(n) shift accepted, bounded at
    // the store's 256, one hold of the store's guard per message. The
    // shortfall leaves the right outlet after every collect that lands; the
    // reference leaves only when the window is full — ``.zl stream``'s rule,
    // so downstream statistics never run over a partial population.
    DEFOBJ(G_ARRAY_STREAM, ".array.stream");

    // The decimator (issue #807): near-duplicate neighbours removed — the
    // neighbour thin, not Max's wholesale dedupe, which ``.array.unique``
    // already is here. One scan against the last *survivor* (so a drift in
    // small steps is kept, not erased), tolerance 0 — the default — the
    // family's byte compare and a positive tolerance a numeric distance for
    // the pairs that can carry one. The removed count leaves before the
    // reference — right to left — so a patch can tell thinned-nothing
    // (count 0, landed) from a refused thin, which emits nothing. One hold
    // of the store's guard, survivors closing ranks in original order.
    DEFOBJ(G_ARRAY_THIN, ".array.thin");

    // The vector arithmetic (issue #808): two arrays combined element by
    // element — what ``.vexpr`` does for lists, applied to stored arrays,
    // where Max's own ``array.tuplewise`` is a stream-side collector. Both
    // names bound at creation on ``gArraySetOpBase``'s body (snapshot the
    // left, build against the right, never two guards at once); the
    // operation is the expression family's spelling — $1 the left element,
    // $2 the right, $3 the position — compiled once on the control thread.
    // The result is as long as the shorter array, leaves as the list it
    // spells, and the left element passes through for a pair the expression
    // cannot see.
    DEFOBJ(G_ARRAY_TUPLEWISE, ".array.tuplewise");

    // The wrapping fetch (issue #809): the element at an index taken modulo
    // the length, so every index lands — 5 into a three-element array reads
    // position 2 and -1 the last element, the modulo addressing a sequencer
    // does every bar. The family treats an index as a position — out of
    // range a miss, negative a refusal, decided once on ``arrayStore`` — and
    // this is the object that exists to provide the alternative, which is
    // why its inlets are ``.array.at``'s: an int fetches and stores, a bang
    // re-fetches, a list is answered whole in the order asked. An empty
    // array bangs the empty outlet — nothing to wrap onto, the one miss the
    // wrapping cannot remove.
    DEFOBJ(G_ARRAY_WRAP, ".array.wrap");

    DEFOBJ(G_PRINT, ".print");

    DEFOBJ(G_LOADBANG, ".loadbang");
    DEFOBJ(G_LOADMESS, ".loadmess");

    DEFOBJ(G_ADD, ".+");
    DEFOBJ(G_SUBSTRACT, ".-");
    DEFOBJ(G_MULTIPLY, ".*");
    DEFOBJ(G_DIVIDE, "./");

    DEFOBJ(G_REVERSESUBSTRACT, ".!-");
    DEFOBJ(G_REVERSEDIVIDE, ".!/");
    DEFOBJ(G_SWAP, ".swap");
    DEFOBJ(G_MODULO, ".%");
    DEFOBJ(G_INTDIVIDE, ".div");

    DEFOBJ(G_SCALE, ".scale");
    DEFOBJ(G_ZMAP, ".zmap");
    DEFOBJ(G_LINEDRIVE, ".linedrive");

    DEFOBJ(G_CLIP, ".clip");
    DEFOBJ(G_PONG, ".pong");

    DEFOBJ(G_SPLIT, ".split");

    DEFOBJ(G_SLIDE, ".slide");

    DEFOBJ(G_EXPR, ".expr");
    DEFOBJ(G_VEXPR, ".vexpr");

    DEFOBJ(G_ABS, ".abs");
    DEFOBJ(G_SQRT, ".sqrt");
    DEFOBJ(G_POW, ".pow");
    DEFOBJ(G_ROUND, ".round");

    DEFOBJ(G_SIN, ".sin");
    DEFOBJ(G_COS, ".cos");
    DEFOBJ(G_TAN, ".tan");
    DEFOBJ(G_ASIN, ".asin");
    DEFOBJ(G_ACOS, ".acos");
    DEFOBJ(G_ATAN, ".atan");
    DEFOBJ(G_ATAN2, ".atan2");
    DEFOBJ(G_SINH, ".sinh");
    DEFOBJ(G_COSH, ".cosh");
    DEFOBJ(G_TANH, ".tanh");
    DEFOBJ(G_ASINH, ".asinh");
    DEFOBJ(G_ACOSH, ".acosh");
    DEFOBJ(G_ATANH, ".atanh");

    DEFOBJ(G_EQUAL, ".==");
    DEFOBJ(G_NOTEQUAL, ".!=");
    DEFOBJ(G_LESS, ".<");
    DEFOBJ(G_LESSEQUAL, ".<=");
    DEFOBJ(G_GREATER, ".>");
    DEFOBJ(G_GREATEREQUAL, ".>=");
    DEFOBJ(G_LOGICALAND, ".&&");
    DEFOBJ(G_LOGICALOR, ".||");

    DEFOBJ(G_MAXIMUM, ".maximum");
    DEFOBJ(G_MINIMUM, ".minimum");

    DEFOBJ(G_PEAK, ".peak");
    DEFOBJ(G_TROUGH, ".trough");

    DEFOBJ(G_PAST, ".past");

    DEFOBJ(G_CHANGE, ".change");
    DEFOBJ(G_TOGEDGE, ".togedge");

    DEFOBJ(G_BITAND, ".&");
    DEFOBJ(G_BITOR, ".|");
    DEFOBJ(G_SHIFTLEFT, ".<<");
    DEFOBJ(G_SHIFTRIGHT, ".>>");

    DEFOBJ(G_RANDOM, ".random");
    DEFOBJ(G_DRUNK, ".drunk");
    DEFOBJ(G_URN, ".urn");
    DEFOBJ(G_DECIDE, ".decide");
    DEFOBJ(G_PROB, ".prob");
    DEFOBJ(G_ANAL, ".anal");
    DEFOBJ(G_HISTO, ".histo");
    DEFOBJ(G_MEAN, ".mean");
    DEFOBJ(G_METRO, ".metro");
    DEFOBJ(G_DELAY, ".delay");
    DEFOBJ(G_TRANSPORT, ".transport");
    DEFOBJ(G_SETCLOCK, ".setclock");
    DEFOBJ(G_WHEN, ".when");
    DEFOBJ(G_TRANSLATE, ".translate");
    DEFOBJ(G_TIMEPOINT, ".timepoint");
    DEFOBJ(G_TEMPO, ".tempo");
    DEFOBJ(G_CLOCKER, ".clocker");
    DEFOBJ(G_TIMER, ".timer");
    DEFOBJ(G_PIPE, ".pipe");
    DEFOBJ(G_SPEEDLIM, ".speedlim");
    DEFOBJ(G_QLIM, ".qlim");
    DEFOBJ(G_THRESH, ".thresh");
    DEFOBJ(G_QUICKTHRESH, ".quickthresh");
    DEFOBJ(G_LINE, ".line");
    DEFOBJ(G_BLINE, ".bline");

    DEFOBJ(D_ADD, "~+");
    DEFOBJ(D_SUBSTRACT, "~-");
    DEFOBJ(D_MULTIPLY, "~*");
    DEFOBJ(D_DIVIDE, "~/");
    DEFOBJ(D_REVERSESUBSTRACT, "~!-");
    DEFOBJ(D_REVERSEDIVIDE, "~!/");
    DEFOBJ(D_MODULO, "~%");
    DEFOBJ(D_PLUSEQUALS, "~+=");
    DEFOBJ(D_DELTA, "~delta");
    DEFOBJ(D_DEGRADE, "~degrade");
    DEFOBJ(D_DOWNSAMPLE, "~downsamp");
    DEFOBJ(D_OVERDRIVE, "~overdrive");
    DEFOBJ(D_SATURATE, "~saturate");
    DEFOBJ(D_PONG, "~pong");
    DEFOBJ(D_SCALE, "~scale");
    DEFOBJ(D_EQUAL, "~==");
    DEFOBJ(D_NOTEQUAL, "~!=");
    DEFOBJ(D_GREATER, "~>");
    DEFOBJ(D_GREATEREQUAL, "~>=");
    DEFOBJ(D_LESS, "~<");
    DEFOBJ(D_LESSEQUAL, "~<=");
    DEFOBJ(D_MINIMUM, "~minimum");
    DEFOBJ(D_MAXIMUM, "~maximum");
    DEFOBJ(D_COS, "~cos");
    DEFOBJ(D_COSX, "~cosx");
    DEFOBJ(D_SINX, "~sinx");
    DEFOBJ(D_TANX, "~tanx");
    DEFOBJ(D_ACOS, "~acos");
    DEFOBJ(D_ASIN, "~asin");
    DEFOBJ(D_ATAN, "~atan");
    DEFOBJ(D_ATAN2, "~atan2");
    DEFOBJ(D_COSH, "~cosh");
    DEFOBJ(D_SINH, "~sinh");
    DEFOBJ(D_TANH, "~tanh");
    DEFOBJ(D_ACOSH, "~acosh");
    DEFOBJ(D_ASINH, "~asinh");
    DEFOBJ(D_ATANH, "~atanh");
    DEFOBJ(D_ABS, "~abs");
    DEFOBJ(D_SQRT, "~sqrt");
    DEFOBJ(D_POW, "~pow");
    DEFOBJ(D_LOG, "~log");
    DEFOBJ(D_ROUND, "~round");
    DEFOBJ(D_TRUNC, "~trunc");
    DEFOBJ(D_BITAND, "~bitand");
    DEFOBJ(D_BITOR, "~bitor");
    DEFOBJ(D_BITXOR, "~bitxor");
    DEFOBJ(D_BITNOT, "~bitnot");
    DEFOBJ(D_BITSHIFT, "~bitshift");
    DEFOBJ(D_BITSAFE, "~bitsafe");
    DEFOBJ(D_MTOF, "~mtof");
    DEFOBJ(D_FTOM, "~ftom");
    DEFOBJ(D_ATODB, "~atodb");
    DEFOBJ(D_DBTOA, "~dbtoa");
    DEFOBJ(D_MSTOSAMPS, "~mstosamps");
    DEFOBJ(D_SAMPSTOMS, "~sampstoms");
    DEFOBJ(D_CARTOPOL, "~cartopol");
    DEFOBJ(D_POLTOCAR, "~poltocar");
    DEFOBJ(D_PHASEWRAP, "~phasewrap");

    DEFOBJ(D_CLIP, "~clip");

    DEFOBJ(MIDITOFREQUENCY, ".mtof");
    DEFOBJ(FREQUENCYTOMIDI, ".ftom");

    DEFOBJ(G_ATODB, ".atodb");
    DEFOBJ(G_DBTOA, ".dbtoa");
    DEFOBJ(G_CARTOPOL, ".cartopol");
    DEFOBJ(G_POLTOCAR, ".poltocar");

    DEFOBJ(D_LOWPASS, "~lp");
    DEFOBJ(D_HIGHPASS, "~hp");
    DEFOBJ(D_BANDPASS, "~bp");
    DEFOBJ(D_VCF, "~vcf");
    DEFOBJ(D_SAH, "~sah");
    DEFOBJ(D_SASH, "~sash");
    DEFOBJ(D_STASH, "~stash");
    DEFOBJ(D_ONEPOLE, "~onepole");
    DEFOBJ(D_LORES, "~lores");
    DEFOBJ(D_RESON, "~reson");
    DEFOBJ(D_SVF, "~svf");
    DEFOBJ(D_VAFILTER, "~vafilter");
    DEFOBJ(D_BIQUAD, "~biquad");
    DEFOBJ(D_ALLPASS, "~allpass");
    DEFOBJ(D_CASCADE, "~cascade");
    DEFOBJ(D_FILTERCOEFF, "~filtercoeff");
    DEFOBJ(D_CROSS, "~cross");
    DEFOBJ(D_FFFB, "~fffb");
    DEFOBJ(D_HILBERT, "~hilbert");
    DEFOBJ(D_FREQSHIFT, "~freqshift");
    DEFOBJ(D_PHASESHIFT, "~phaseshift");
    DEFOBJ(D_SLIDE, "~slide");
    DEFOBJ(D_RAMPSMOOTH, "~rampsmooth");
    DEFOBJ(D_DELTACLIP, "~deltaclip");

    // Filter design (issue #1101): control objects that design a filter into
    // second-order sections for ~cascade, and detail a filter given as
    // sections, wrapping DSP::filterDesign and DSP::filterResponse.
    DEFOBJ(G_FILTERDESIGN, ".filterdesign");
    DEFOBJ(G_FILTERDETAIL, ".filterdetail");

    // The filter editor (issue #1102): the bands a host draws, held by the
    // engine and sent as coefficients for ~biquad and ~cascade, wrapping
    // DSP::filterBands. Control only, like ~buffer.
    DEFOBJ(D_FILTERGRAPH, "~filtergraph");

    // Poles and zeroes on the z plane (issue #1103): sections a host draws
    // and drags, held by the engine and converted by DSP::filterDesign,
    // wrapping DSP::zPlane. Control only, like ~filtergraph.
    DEFOBJ(D_ZPLANE, "~zplane");

    DEFOBJ(M_OUT, ".midiout");
    DEFOBJ(M_IN, ".midiin");
    DEFOBJ(M_NOTEIN, ".notein");
    DEFOBJ(M_CTLIN, ".ctlin");
    DEFOBJ(M_BENDIN, ".bendin");
    DEFOBJ(M_PGMIN, ".pgmin");
    DEFOBJ(M_TOUCHIN, ".touchin");
    DEFOBJ(M_POLYIN, ".polyin");
    DEFOBJ(M_RTIN, ".rtin");
    DEFOBJ(M_NOTEON, ".noteon");
    DEFOBJ(M_NOTEOFF, ".noteoff");
    DEFOBJ(M_CONTROL, ".controlchange");
    DEFOBJ(M_POLYPRESS, ".polypressure");
    DEFOBJ(M_CHANPRESS, ".channelpressure");
    DEFOBJ(M_PROGCHANGE, ".programchange");
    DEFOBJ(M_BENDOUT, ".bendout");
    DEFOBJ(M_PARSE, ".midiparse");
    DEFOBJ(M_FORMAT, ".midiformat");
    DEFOBJ(M_SYSEXIN, ".sysexin");
    DEFOBJ(M_SXFORMAT, ".sxformat");
    DEFOBJ(M_XBENDIN, ".xbendin");
    DEFOBJ(M_XBENDIN2, ".xbendin2");
    DEFOBJ(M_XCTLIN, ".xctlin");
    DEFOBJ(M_XNOTEIN, ".xnotein");
    DEFOBJ(M_XMIDIIN, ".xmidiin");
    DEFOBJ(M_XBENDOUT, ".xbendout");
    DEFOBJ(M_XBENDOUT2, ".xbendout2");
    DEFOBJ(M_XCTLOUT, ".xctlout");
    DEFOBJ(M_XNOTEOUT, ".xnoteout");
    DEFOBJ(M_RPNIN, ".rpnin");
    DEFOBJ(M_NRPNIN, ".nrpnin");
    DEFOBJ(M_RPNOUT, ".rpnout");
    DEFOBJ(M_NRPNOUT, ".nrpnout");
    DEFOBJ(M_MPECONFIG, ".mpeconfig");
    DEFOBJ(M_MPEFORMAT, ".mpeformat");
    DEFOBJ(M_MPEPARSE, ".mpeparse");
    // Inside a ``~poly`` voice: the MIDI the ~poly's ``midievent`` and
    // ``mpeevent`` give that voice (issue #756). See genericObjects/dPoly.h.
    DEFOBJ(M_POLYMIDIIN, ".polymidiin");
    // The note of a patch that plays as a synth voice (issue #1479). See
    // SYNTH::patcherVoice.
    DEFOBJ(M_VOICE, ".voice");
    DEFOBJ(M_VOICECTL, ".voicectl");
    DEFOBJ(M_MIDIINFO, ".midiinfo");
    DEFOBJ(M_MIDIFLUSH, ".midiflush");
    DEFOBJ(M_MAKENOTE, ".makenote");
    DEFOBJ(M_STRIPNOTE, ".stripnote");
    DEFOBJ(M_FLUSH, ".flush");
    DEFOBJ(M_SUSTAIN, ".sustain");
    DEFOBJ(M_POLY, ".poly");
    DEFOBJ(M_BORAX, ".borax");
    DEFOBJ(M_OFFER, ".offer");
  };
} // namespace YSE
