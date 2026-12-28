# SFZ v1 opcode subset specification

Status: **design, pre-implementation**. Tracking issue: [#172][gh-172].
Parent epic: [#148 — Instruments: SFZ sampler, virtual-analog/wavetable,
and FM/DX7 voices][gh-148]. Blocked-by (now satisfied): [#151][gh-151] —
the synth-core voice contract, fixed in
[docs/design/synth_core.md][doc-synth].

This document is the single source of truth for **which SFZ opcodes the
YSE sampler implements** and exactly what each one means in this engine.
It is written *before* any parser or voice code so the two implementing
sub-issues — [#173][gh-173] (SFZ parser + region model) and
[#174][gh-174] (sampler voice) — can each treat it as a fixed contract
and build against it without re-litigating scope.

A sampler is the one instrument whose scope creeps without bound: SFZ has
hundreds of opcodes across v1, v2 and the ARIA extensions. The purpose of
this document is to **draw the line once**, in writing, with a rationale
per decision, so the parser's data model and the voice's RT-ready region
table are both pinned before either is coded.

Design decisions already fixed by the epic ([#148][gh-148]) and carried
in unchanged:

- **SFZ-first.** The sampler is designed around a chosen SFZ v1 opcode
  subset from day one. SFZ is an open, royalty-free text format
  (specification at [sfzformat.com][sfz-spec]).
- **sfizz is the semantic reference, not a dependency.** Where this spec
  is silent on an edge case, the tie-breaker is "what does
  [sfizz][sfizz] (BSD-2-licensed) do?". We read sfizz for behaviour; we
  do **not** link, vendor, or copy it.
- **All parsing is offline.** The parser runs on the setup / slow-pool
  thread only and produces RT-ready structures. The audio thread never
  parses text, opens files, or allocates.
- **What fits a memory budget is preloaded.** An instrument is loaded fully
  into RAM at setup. One that is larger than its budget keeps the start of
  its samples there and streams the rest (#1477). See
  [§9](#preload-policy).

This follows the design-issue-first pattern proven by
[synth_core.md][doc-synth] ([#151][gh-151]) and
[live_coding_dsl.md][doc-dsl] ([#120][gh-120]).

> **Amended 2026-07-07, pre-merge design review.** Four decisions were
> revised after review of the first draft: **region layering** (core SFZ
> v1 semantics — all matching regions sound) is now IN via a bounded
> per-voice layer set; **round-robin** (`seq_position`/`seq_length`),
> **choke groups** (`group`/`off_by`/`off_mode`), and the **`<master>`**
> header are now IN; velocity/key **crossfades** ride in with layering.
> The first draft cut these to protect engine-convenience invariants
> ("one region per voice per note") rather than for reasons intrinsic to
> the format — the review stance (see
> [docs/project_vision.md](../project_vision.md)) is that such cuts don't
> stand. Two honesty fixes were also applied: the preload→streaming
> "wiring change" claim ([§9](#preload-policy)) and the resampler quality
> ceiling ([§6](#pitch-and-tuning)).

## Table of contents

1. [Goals and non-goals](#goals-and-non-goals)
2. [How this builds on the synth core](#how-this-builds-on-the-synth-core)
3. [File model: headers and inheritance](#file-model-headers-and-inheritance)
4. [The opcode subset (normative table)](#the-opcode-subset-normative-table)
5. [Region selection](#region-selection)
6. [Pitch and tuning](#pitch-and-tuning)
7. [Loop handling](#loop-handling)
8. [The amplitude EG (`ampeg_*`)](#the-amplitude-eg-ampeg_)
9. [Preload policy](#preload-policy)
10. [Buffer sharing and the engine loaders](#buffer-sharing-and-the-engine-loaders)
11. [The `samplerConfig` convenience facade](#the-samplerconfig-convenience-facade)
12. [Unknown-opcode and error policy](#unknown-opcode-and-error-policy)
13. [The RT-ready region model](#the-rt-ready-region-model)
14. [Validation strategy](#validation-strategy)
15. [Explicitly out of scope](#explicitly-out-of-scope)
16. [Worked examples](#worked-examples)
17. [Cross-references](#cross-references)

---

## Goals and non-goals

### Goals

- **A bounded, written v1 subset.** Exactly the opcodes in
  [§4](#the-opcode-subset-normative-table) are implemented. Everything
  else is skipped-and-logged ([§12](#unknown-opcode-and-error-policy)),
  never a parse failure. The subset is deliberately bounded: enough to
  load the common multisampled-instrument idiom — key/velocity mapping,
  layering, root key, loop, amplitude envelope, round-robin, choke
  groups — nothing more.
- **A `dspVoice` subclass, nothing structural.** The sampler is a
  `SYNTH::samplerVoice : public SYNTH::dspVoice`
  ([synth_core.md §3][doc-synth]). It gets polyphony, allocation,
  stealing, keyboard/pedal state and lifecycle from the synth core for
  free. This document specifies only *what one sampler voice does with a
  note* and *how a parsed SFZ instrument feeds it*.
- **Offline parse → RT-ready region table.** The parser
  ([#173][gh-173]) turns SFZ text into an immutable, flattened
  `sfzInstrument` (a vector of resolved regions plus shared sample
  buffers). The voice ([#174][gh-174]) does an allocation-free lookup
  into that table on NOTE_ON and never sees the text.
- **Reuse the existing sample machinery.** Sample data lives in the
  engine's existing `DSP::fileBuffer` / `INTERNAL::abstractSoundFile`
  (libsndfile-backed), pitch-shifted with the established 4-point cubic
  interpolator (`DSP::interpolate4`). No new file backend, no new
  resampler.

### Non-goals (explicit)

Inherited from the epic and reaffirmed here; not added under these names
without a new design pass:

- **No SFZ v2 / ARIA extensions**, no scripting/`v2` opcodes, no XML
  `<control>` macros beyond `default_path`, `set_ccN` and `label_ccN`.
- **No SoundFont 2 (`.sf2`) import.** SFZ only.
- **Disk streaming was not part of v1.** It has its own design,
  [sampler_streaming.md](sampler_streaming.md) (#1476), and is IN since #1477
  ([§9](#preload-policy)).
- **No per-region effects, no equaliser, no SFZ v2 envelopes and LFOs**
  (`egN_*`, `lfoN_*`), no effect sends. A filter, the filter and pitch EGs and
  the three LFOs of SFZ v1 are IN since #1473
  ([below](#filter-and-modulation)).
- Round-robin, choke groups, and velocity/key crossfades are **IN** — see
  the amendment note above — and so are random layers, since #1470,
  release triggers, since #1469, key switches, since #1471,
  [controllers](#controllers), since #1472, and first and legato
  regions, since #1474.
- **Nothing sampler-specific about 3D positioning.** The sampler voice is
  an ordinary `dspVoice`; it inherits whatever spatialization the synth
  core provides — including the per-voice pan/distance of the per-note
  positioning epic ([#147][gh-147], designed in parallel in
  [docs/design/per_note_positioning.md](per_note_positioning.md)). This
  spec neither depends on nor constrains it.

---

## How this builds on the synth core

The sampler is not a new subsystem. It is a voice type plugged into the
existing synth core. Concretely:

| Synth-core contract ([synth_core.md][doc-synth]) | What the sampler supplies |
|---|---|
| `dspVoice` subclass with `process(SOUND_STATUS&)` + `clone()` (§3) | `SYNTH::samplerVoice` — reads the shared region table, renders one region per note |
| `addVoices(prototype, n, channel, low, high)` (§4, §12) | An SFZ instrument becomes one voice group; the prototype carries a shared-pointer to the parsed `sfzInstrument` |
| Allocation & stealing (§4) | One bounded extension: the choke-group scan ([§4 Groups / choke](#groups--choke)) rides the allocator's existing audio-thread NOTE_ON pass and reuses the steal fade as its force-release primitive. Polyphony/stealing policy itself is unchanged |
| `frequency(midiNote)` / `getVelocity()` atomics (§3) | The voice reads the delivered MIDI note + velocity to pick and pitch a region |
| `intent` gate: `SS_WANTSTOPLAY` → attack, `SS_WANTSTOSTOP` → release, settle `SS_STOPPED` (§3) | Drives the `ampeg_*` envelope and, for `loop_mode=one_shot`, sample-end → `SS_STOPPED` |
| Everything is allocated in `clone()` on the slow pool (§3, §8) | The voice's scratch buffers and interpolator are sized in `clone()`; the *sample data* is loaded at parse time and shared (see [§10](#buffer-sharing-and-the-engine-loaders)) |

Key consequence: **NOTE_ON must resolve its regions without allocating.**
The voice receives the MIDI note and velocity through the base's atomics
(`getFrequency()` gives Hz; the voice also needs the raw note number and
velocity 0–127 space for `hikey`/`hivel` comparisons — see
[§13](#the-rt-ready-region-model) for how the note number is carried),
and looks them up in the pre-flattened region table. The table layout in
[§13](#the-rt-ready-region-model) makes that lookup a bounded linear scan
over a small array.

A note resolves to a bounded **layer set** rendered inside one voice. In
SFZ — since v1, in every mainstream player — *all* regions matching a
note sound simultaneously; layering is how real instruments are built
(hammer-noise + tone layers, blended mics, octave stacks). The voice
therefore renders up to `YSE_MAX_REGION_LAYERS = 4` matching regions per
note-on (and as many again for each release trigger,
[§4](#release-triggers)), each with its own read position, pitch ratio, and
amp EG, summed inside the voice's `process()`. All layer state is sized in `clone()` on
the slow pool — the layer count is bounded, so this is a constant-size
extension of the voice, not a lifecycle change. If more than 4 regions
match, the deterministic priority rule in [§5](#region-selection)
truncates the set (and the parser warns at parse time — see
[§5](#region-selection)). Worst-case voice cost is `K ×` the single-region
cost, paid only on notes that actually layer.

---

## File model: headers and inheritance

An SFZ file is a flat list of `<header>` lines, each followed by
`opcode=value` assignments until the next header. The subset recognises
exactly these headers:

| Header | In v1? | Meaning in this subset |
|---|---|---|
| `<region>` | **IN** | One playable mapping. The only header that produces a region. |
| `<group>` | **IN** | A set of default opcodes inherited by every `<region>` that follows it, until the next `<group>`. |
| `<global>` | **IN** | Defaults inherited by *every* region in the file. At most one; if repeated, last wins (logged). |
| `<control>` | **partial** | `default_path` (see below), `set_ccN` and `label_ccN` ([§4](#controllers)) are read from it. All other control opcodes skipped-and-logged. |
| `<master>` | **IN** | An ARIA layer between `<global>` and `<group>`. Strictly not SFZ v1, but supporting it is one more dictionary merge in an *offline* parser — negligible cost — and a large share of real-world files from the ARIA/sforzando ecosystem use it for mapping. Skipping it would knowingly mis-map those files to save nothing. The inheritance chain becomes four levels (below). |
| `<curve>`, `<effect>`, `<midi>`, `<sample>` (embedded) | **OUT** | Skipped-and-logged. Curves, effects, embedded base64 samples are v2/ARIA. |

### Opcode inheritance (the only merge rule)

Resolution is a simple four-level override chain, innermost wins:

```
effective(region) = <global> opcodes
                    ⊕ enclosing <master> opcodes
                    ⊕ enclosing <group> opcodes
                    ⊕ the <region>'s own opcodes
```

where `⊕` means "later layer overrides earlier for any opcode it sets".
The spellings of one opcode (`tune` / `pitch`, `group` / `polyphony_group`)
are the same opcode here, and `key` sets all three opcodes it stands for: it
replaces the `lokey`, `hikey` and `pitch_keycenter` of the headers outside it.
This is computed **once, at parse time**, and each resulting region is
stored fully flattened — the voice never walks a hierarchy. A `<group>`
scopes to the regions textually between it and the next `<group>`; a
`<master>` scopes to the groups/regions between it and the next
`<master>` (standard SFZ/ARIA semantics). `<global>` applies file-wide
regardless of position.

### `default_path`

`default_path` (read from `<control>`, or tolerated anywhere for
leniency) is prepended to every relative `sample=` path. Paths are
resolved **at parse time** relative to `default_path`, which is itself
relative to the `.sfz` file's directory. Backslashes in `sample=` /
`default_path` are normalised to the platform separator (SFZ files from
Windows tools use `\`). Absolute `sample=` paths ignore `default_path`.

### `sample`

`sample=<path>` is mandatory for a region to be playable. A `<region>`
with no resolvable `sample` (missing opcode, or file not found) is
**dropped with a logged warning**; it never enters the region table.
The reserved value `sample=*silence` (an ARIA convention some v1 files
use) maps to a region that produces silence for its mapped range —
**supported**, because it is a cheap and common way to "mute" a key
range, and it needs no file.

---

## The opcode subset (normative table)

This is the contract. **IN** = implemented; **OUT** = skipped-and-logged
([§12](#unknown-opcode-and-error-policy)). Anything not in this table is
OUT by default.

### Structural / routing

| Opcode | Status | Rationale / notes |
|---|---|---|
| `sample` | **IN** | Path to the audio file (relative to `default_path`). Mandatory per region. `*silence` supported. |
| `default_path` | **IN** | Prefix for relative sample paths. Parse-time resolution. |
| (headers `<region>`/`<group>`/`<global>`) | **IN** | See [§3](#file-model-headers-and-inheritance). |

### Key / velocity mapping

| Opcode | Status | Default | Rationale / notes |
|---|---|---|---|
| `lokey` | **IN** | `0` | Low end of the key range. |
| `hikey` | **IN** | `127` | High end of the key range. |
| `key` | **IN** | — | Shorthand: sets `lokey = hikey = pitch_keycenter = key`. Any of the three in the same header, in whatever order, or in an inner one refines it. |
| `pitch_keycenter` | **IN** | `60` | The note at which the sample plays at its recorded pitch. |
| `lovel` | **IN** | `1` | Low end of the velocity range (SFZ uses 1..127). |
| `hivel` | **IN** | `127` | High end of the velocity range. Together these give velocity layers. |
| `lorand` / `hirand` | **IN** | `0` / `1` | **Random layers.** One random number per note picks among alternative regions ([below](#groups--choke)). |
| `trigger` | **IN** | `attack` | What starts the region: `attack` (the note-on), `first` or `legato` (a note-on without or with another note held, [below](#legato)), `release` or `release_key` ([below](#release-triggers)). Another value is logged, and the region plays as `attack`. |
| `lochan` / `hichan` | **OUT** | — | Channel filtering is done by the synth-core voice *group* (`addVoices` channel arg), not per region. Rationale: avoids two competing channel filters. |
| `sw_last` | **IN** | — | **Key switches.** The region sounds while this key is the switch pressed last ([below](#key-switches)). |
| `sw_lokey` / `sw_hikey` | **IN** | `0` / `127` | The range of switches that take over from the region's `sw_last`. |
| `sw_default` | **IN** | — | The switch that counts as pressed before the first one is. |
| `sw_down` / `sw_up` | **IN** | — | The region sounds only while this key is down / up. |
| `sw_previous` | **IN** | — | The region sounds only when this key was the note-on before. |
| `sw_label` | **IN** | — | The name of the region's `sw_last` switch, for a host to show. |
| `sw_lolast` / `sw_hilast`, `sw_vel` | **OUT** | — | A range of switches for one region (ARIA), and taking the velocity of the note before. |
| `loccN` / `hiccN` | **IN** | `0` / `127` | The region sounds only while controller N is in this range ([below](#controllers)). |
| `on_loccN` / `on_hiccN` | **IN** | — (`0` / `127` when one is given) | The controller itself starts the region ([below](#controllers)). |
| `lobend`/`hibend` | **OUT** | — | Bend gating of regions; out for v1. |

Key/velocity names accept both note numbers (`0`–`127`) and note names
(`c4`, `f#3`) per the SFZ spec; the parser normalises names to numbers.
**Middle-C convention: `c4 = 60`** (the sfizz/SFZ default), fixed here so
note-name parsing is unambiguous.

### Pitch / tuning

| Opcode | Status | Default | Rationale / notes |
|---|---|---|---|
| `pitch_keycenter` | **IN** | `60` | (Listed above; the anchor for pitch tracking.) |
| `tune` (a.k.a. `pitch`) | **IN** | `0` | Fine tune in cents, ±100. |
| `transpose` | **IN** | `0` | Coarse tune in semitones. |
| `pitch_keytrack` | **IN** | `100` | Cents of pitch change per key. `100` = normal chromatic tracking; `0` = fixed pitch (every key plays the sample untransposed). Any value is exact — it is a scalar in the closed-form speed formula ([§6](#pitch-and-tuning)). |
| `bend_up` / `bend_down` | **IN** | `200` / `-200` | Cents at the top and the bottom of the pitch wheel, held to ±12000. |
| `tune_onccN` (`tune_ccN`, `pitch_onccN`, `pitch_ccN`) | **IN** | `0` | Cents added at the top of controller N ([below](#controllers)). |
| `pitcheg_*`, `pitchlfo_*` | **IN** | — | An envelope and an LFO on the pitch ([below](#filter-and-modulation)). |
| `bend_step`, `bend_smooth` | **OUT** | — | Stepped and smoothed bends. |

### Loop / playback position

| Opcode | Status | Default | Rationale / notes |
|---|---|---|---|
| `loop_mode` | **IN** | see [§7](#loop-handling) | `no_loop`, `one_shot`, `loop_continuous`, `loop_sustain`. |
| `loop_start` | **IN** | file loop marker, else `0` | Loop start frame. |
| `loop_end` | **IN** | file loop marker, else last frame | Loop end frame (inclusive per SFZ). |
| `offset` | **IN** | `0` | Start playback this many frames into the sample. |
| `end` | **IN** | last frame | Last playable frame; `end=-1` disables the region (SFZ convention) — treated as a dropped region. |
| `count` | **OUT** | — | Fixed loop-repeat count; niche, out for v1. |
| `offset_random`, `sync_beats`, etc. | **OUT** | — | Randomised/temporal offsets; out. |

### Amplitude

| Opcode | Status | Default | Rationale / notes |
|---|---|---|---|
| `volume` | **IN** | `0` | Region gain in dB, applied to output. |
| `pan` | **IN** | `0` | −100..100. Applied per region when the voice has 2 or more outputs (`samplerVoice(2)`, `yse_synth_add_voices_sampler_ex` in C, and always in `DSP::sfzSampler`), by the balance law `left = min(1, 1 - pan/100)`, `right = min(1, 1 + pan/100)`; a mono voice ignores it. For a stereo sample it is the balance of its channels ([§4](#stereo-samples)). A synth plays the two outputs left and right of the position of the note ([per_note_positioning.md](per_note_positioning.md#voices-with-two-channels)). |
| `volume_onccN` (`volume_ccN`, `gain_ccN`, `gain_onccN`) | **IN** | `0` | dB added at the top of controller N ([below](#controllers)). |
| `amplitude_onccN` (`amplitude_ccN`) | **IN** | — | The level follows controller N, from silence to this percentage ([below](#controllers)). |
| `pan_onccN` (`pan_ccN`) | **IN** | `0` | Added to `pan` at the top of controller N. |
| `amplitude` | **OUT** | — | A level in percent; use `volume`. |
| `amp_veltrack` | **IN** | `100` | Percent of velocity→amplitude tracking. `100` = full velocity dynamics (velocity 127 = 0 dB, lower velocities attenuate per the SFZ curve); `0` = velocity ignored for amplitude. **IN** because it is the single most audible expressive opcode and trivial to apply as a gain — omitting it makes every multisample play flat. |
| `rt_decay` | **IN** | `0` | Release samples only: dB softer for each second the note lasted ([below](#release-triggers)). Not below 0. |
| `rt_dead`, `rt_decayN` | **OUT** | — | A `trigger=release` region always behaves as `rt_dead=off`; one decay rate per region. |
| `amp_keytrack`, `amp_keycenter` | **OUT** | — | Key-dependent gain; niche, out for v1. |
| `xfin_lovel`/`xfin_hivel`/`xfout_lovel`/`xfout_hivel` | **IN** | — | Velocity **crossfades**. With layering in ([§2](#how-this-builds-on-the-synth-core)) these are nearly free: each is a per-layer constant gain computed once at NOTE_ON from the note's velocity — no per-sample modulation, no extra voices. The crossfade curve follows `xf_velcurve` (default `power`, matching the SFZ default and sfizz). |
| `xfin_lokey`/`xfin_hikey`/`xfout_lokey`/`xfout_hikey` | **IN** | — | Key crossfades — same mechanism as velocity crossfades, evaluated on the note number at NOTE_ON. Curve per `xf_keycurve` (default `power`). |
| `xf_velcurve` / `xf_keycurve` | **IN** | `power` | `gain` (linear-amplitude) and `power` (equal-power) both supported. |
| `xfin_loccN`/`xfin_hiccN`/`xfout_loccN`/`xfout_hiccN` | **IN** | `0`/`0`/`127`/`127` | Controller **crossfades**, live while the note sounds ([below](#controllers)). |
| `xf_cccurve` | **IN** | `power` | The curve of those crossfades, as `xf_velcurve`. |

### Amplitude envelope

| Opcode | Status | Default | Rationale / notes |
|---|---|---|---|
| `ampeg_delay` | **IN** | `0` | Seconds of silence before attack. Cheap, and DX-style pads use it. |
| `ampeg_attack` | **IN** | `0` | Attack time, seconds. |
| `ampeg_hold` | **IN** | `0` | Hold at peak after attack, seconds. |
| `ampeg_decay` | **IN** | `0` | Decay time to sustain, seconds. |
| `ampeg_sustain` | **IN** | `100` | Sustain level, **percent** (SFZ convention), 0..100. |
| `ampeg_release` | **IN** | `0` (see note) | Release time, seconds. A tiny floor (~5 ms) is enforced to avoid a click at note-off even when the file says `0`. |
| `ampeg_vel2delay`, `ampeg_vel2attack`, `ampeg_vel2hold`, `ampeg_vel2decay`, `ampeg_vel2release` | **IN** | `0` | Seconds that the top velocity adds; a lower one adds its share, `velocity / 127`. Negative values shorten. −100..100. |
| `ampeg_vel2sustain` | **IN** | `0` | The same for the level, in percent. |
| `ampeg_*_onccN`, `ampeg_start`, `ampeg_*_shape` | **OUT** | — | Segments that follow a controller, a start level, curved segments. |

The full DAHDSR set (`delay`, `attack`, `hold`, `decay`, `sustain`,
`release`) is **IN** — it maps one-for-one onto the engine's existing
`DSP::ADSRenvelope` breakpoint model ([§8](#the-amplitude-eg-ampeg_)), so
supporting the whole set costs nothing beyond building the breakpoints.

### Filter

| Opcode | Status | Default | Rationale / notes |
|---|---|---|---|
| `cutoff` | **IN** | none | Hz, 0..20000. A region without it has no filter, whatever its other filter opcodes say. |
| `fil_type` | **IN** | `lpf_2p` | `lpf_1p`, `lpf_2p`, `hpf_1p`, `hpf_2p`, `bpf_1p`, `bpf_2p`, `brf_1p`, `brf_2p`. Another type is logged, and the region plays unfiltered. |
| `resonance` | **IN** | `0` | dB at the cutoff, held to ±60. The one-pole types have none, except `brf_1p`, which is `brf_2p`. |
| `fil_keytrack` | **IN** | `0` | Cents that the cutoff rises per key above `fil_keycenter`, held to ±1200. |
| `fil_keycenter` | **IN** | `60` | The key that plays at `cutoff`. |
| `fil_veltrack` | **IN** | `0` | Cents at the top velocity, held to ±12000. |
| `cutoff_onccN` (`cutoff_ccN`) | **IN** | `0` | Cents added at the top of controller N ([below](#controllers)). |
| `fileg_*`, `fillfo_*` | **IN** | — | An envelope and an LFO on the cutoff ([below](#filter-and-modulation)). |
| `cutoff2`, `fil2_*` and family | **OUT** | — | A second filter. |
| `resonance_onccN`, `fil_random`, `fil_gain`, the other types | **OUT** | — | More poles, shelves, `_sv` variants, comb and pink. |

### Filter, pitch envelopes and LFOs

`fileg_X` and `pitcheg_X` take the parts below, `amplfo_X`, `fillfo_X` and
`pitchlfo_X` those of an LFO.

| Opcode | Status | Default | Rationale / notes |
|---|---|---|---|
| `_delay`, `_attack`, `_hold`, `_decay`, `_release` | **IN** | `0` | Seconds, 0..100, as in `ampeg_*`, without its release floor. |
| `_sustain` | **IN** | `100` | Percent. |
| `_depth` | **IN** | `0` | Cents at the top of the envelope, held to ±12000. |
| `_vel2delay` .. `_vel2release`, `_vel2sustain` | **IN** | `0` | As `ampeg_vel2*`. |
| `_vel2depth` | **IN** | `0` | Cents that the top velocity adds to the depth. |
| LFO `_delay` | **IN** | `0` | Seconds before it starts. |
| LFO `_fade` | **IN** | `0` | Seconds from there to its full depth. |
| LFO `_freq` | **IN** | `0` | Hz, 0..100. At 0 it does nothing. |
| LFO `_depth` | **IN** | `0` | How far it swings either way: dB for `amplfo` (±144), cents for the others (±12000). |
| LFO `_depthccN` (`_depth_onccN`, `_depth_ccN`) | **IN** | `0` | Added to the depth at the top of controller N, in its units and held to the same range ([below](#controllers)). |
| LFO `_freqccN` (`_freq_onccN`, `_freq_ccN`) | **IN** | `0` | Hz added at the top of controller N, held to ±200. |
| The other `_*_onccN` and `_*ccN`, `_start`, `_*_shape`, `_*aft`, LFO `_wave` | **OUT** | — | Envelope depths and times, and LFO delays and fades, that follow a controller; anything that follows the pressure; other shapes. |

### Groups / choke

| Opcode | Status | Default | Rationale / notes |
|---|---|---|---|
| `group` (a.k.a. `polyphony_group`) | **IN** | `0` (none) | Choke-group id carried by the region. Implementation below. |
| `off_by` | **IN** | `0` (none) | "Silence me when group `off_by` fires." |
| `off_mode` | **IN** | `fast` | `fast` = engine steal-fade (~5 ms); `normal` = trigger the region's own `ampeg_release`. |
| `seq_position` / `seq_length` | **IN** | `1` / `1` | **Round-robin.** Implementation below. |

**Round-robin (`seq_position`/`seq_length`) — IN.** Round-robin cycles
several samples across successive hits of the same key — the single most
audible realism feature for drums (without it, repeated hits
"machine-gun"). The cross-note state it needs is small and has a natural,
RT-safe home: the voice *group* (the synth impl) owns a per-key hit
counter — 128 integers, zeroed at setup, sized with the group on the slow
pool. NOTE_ON reads and increments `seqCounter[note]` during the
allocator's audio-thread pass — the same single-threaded pass that picks
the slot, so no synchronization is needed and the region table itself
stays immutable. Selection rule: a region with `seq_length = L` matches
only when `(seqCounter[note] % L) + 1 == seq_position`. The per-key
counter is the normative YSE rule (players differ on counter scope; the
golden tests encode this rule).

**Random layers (`lorand`/`hirand`) — IN (#1470).** Every NOTE_ON draws one
number `r` in `[0, 1)`, shared by all regions of that note. A region
matches only when `lorand <= r < hirand`; a region with `hirand=1` also
covers the top. Regions that split the range are therefore alternatives:
exactly one sounds. The filter combines with round-robin and the
key/velocity ranges, and the per-key round-robin counter advances whatever
number is drawn. The generator belongs to the voice, so render threads
share no state. It takes its starting point from the engine generator at
the voice's first note, and again after `YSE::RandomSeed()` /
`YSE::Randomize()`, so a seeded run repeats.

**Choke groups (`group`/`off_by`/`off_mode`) — IN.** "Playing a region in
group N silences sounding regions whose `off_by = N`" (the classic hi-hat
open/closed choke). The primitive this needs already exists: the
engine-owned steal fade ([synth_core.md §4][doc-synth]) is exactly a
force-release-with-declick. On NOTE_ON, after layer resolution, if any
winning layer carries `group = N`, the allocator scans the active slots
(bounded by polyphony, same audio-thread pass) and force-releases every
voice holding a layer with `off_by = N` — via the steal fade
(`off_mode=fast`) or by injecting `SS_WANTSTOSTOP` so the layer's own
`ampeg_release` runs (`off_mode=normal`). Each voice records its layers'
`group`/`off_by` ids at NOTE_ON (two ints per layer, pre-sized), so the
scan is field compares only. This is a small, bounded extension of the
allocator's existing steal pass, not a new lifecycle.

A NOTE_ON chokes the notes before it, not the layers it starts itself.
So `group=N off_by=N` makes an instrument monophonic, or a cymbal that its
next hit chokes (#1486).

"Before" is the order in which the notes arrive, not the order in which their
voices render or start (#1504). Of two notes in one block the later one sounds
on. A note that waits for a steal fade ([synth_core.md §4][doc-synth]) counts
from its arrival: a note that came after it chokes it, though it starts later.

> **Implementation note (#174, #1489).** The round-robin counters and the choke
> coordination live in `SYNTH::samplerCounters`, part of the player's
> `samplerKeyboard` ([Key switches](#key-switches), "Where the state lives"),
> rather than baked into the generic synth allocator. Each voice gets them with
> its note through `noteStarting()`, so the per-key `seqCounter[128]` and the
> per-group choke generations are visible across the voices of one player, yet
> the allocator ([synth_core.md][doc-synth]) stays instrument-agnostic. Players
> that share a `samplerInstrument` share none of it; nor do the parts of one
> synth on different channel arguments. Voices that no player drives share
> theirs with the clones of their prototype. NOTE_ON reads/increments
> `seqCounter[note]` and fires its layers' choke groups on the voice's own
> audio-thread `process()` edge, with the note's place in the order of arrival,
> which the keyboard counts at the event (#1504). A sounding voice chokes itself
> once its `off_by` group was fired by a note with a later place —
> `off_mode=fast` via a ~5 ms voice-side declick fade (the steal-fade
> equivalent), `off_mode=normal` via its own `ampeg_release`. The observable
> behaviour — round-robin cycle order, choke pairs — matches this section; only
> the home of the mutable state differs (player's keyboard state vs allocator),
> which keeps the change self-contained and the region table strictly immutable.

### Release triggers

**`trigger=release` / `release_key` / `rt_decay` — IN (#1469).** A region
with one of these triggers is silent at NOTE_ON and plays later, in the voice
of its note:

- `trigger=release` plays when the note is released, which is when the synth
  core gives the voice `SS_WANTSTOSTOP`: at key-up, or, when a pedal (sustain
  or sostenuto) holds the note, when the pedal lets go. It plays only while an
  attack region of the note still sounds. Once those samples have run out, or
  when the note has none, there is no release sample (`rt_dead=off`, as in
  ARIA and sfizz).
- `trigger=release_key` plays when the key goes up, whatever the pedals do and
  whether or not anything still sounds. The synth core tells the voice through
  `dspVoice::isKeyDown()`. A voice with such a region stays allocated until
  its key is up, silent if its samples have ended.

Rules for both:

- **Selection** uses the note's own numbers: its key, its NOTE_ON velocity (for
  the range and for `amp_veltrack`), its round-robin hit and its random number.
  A release sample recorded for one round-robin or random alternative
  therefore goes with that alternative.
- **Layer limit.** Each trigger has its own set of `YSE_MAX_REGION_LAYERS`
  layers, so release regions never push out an attack layer.
- **Level.** `rt_decay` lowers the region by that many dB for each second
  between the NOTE_ON and the moment the region starts, so a pedal-held note
  counts up to the pedal-up. The time is counted in whole audio blocks.
- **End.** A release sample plays from `offset` to `end` as if `loop_mode` were
  `one_shot`, whatever the region says. The voice is free when it and the
  note's own layers have finished. A steal fades it like any other voice.
- **Choke.** A release region fires its `group`, also at its own note's
  layers, but not at a note that arrives in the block in which it starts. It
  is not choked itself, and a choke is not a release: it starts no release
  regions.

### Legato

**`trigger=first` / `trigger=legato` — IN (#1474).** Both play at the NOTE_ON,
as `attack` does, but on a condition: `first` only when no other note is held,
`legato` only when one is.

- **Held** means that the key is down, or that the sustain or the sostenuto
  pedal keeps the note. The player keeps track of it (`SYNTH::heldNotes`), so a
  keyboard, a MIDI file and a clip get the same answer. It follows the keys and
  not the voices: a key counts until it comes up, also when its sample has ended
  or its voice was stolen. sfizz counts keys only.
- **Another note.** Repeating a note that the pedal holds is not legato. A key
  that sounds nothing, such as a key switch, does not count; nor does a note on
  another channel or one of another instrument. Voice groups that share their
  [key switches](#key-switches) share their held notes too, so a line can cross
  a split.
- **Selection.** Such a region is an attack region for everything else: the
  layer limit, round robin, `loop_mode`, choke. All conditions of a region hold
  together, so `trigger=legato sw_previous=60 key=62` is a recorded transition
  from 60 to 62. The note before keeps sounding unless a choke group or the
  legato mode ends it.
- A region that a controller starts (`on_loccN`) ignores its `trigger`. A voice
  that no player drives plays every note as a first one.

**Legato mode.** For an instrument without recorded transitions the host can
switch on a legato mode on the synth, `synth::legato(on, offset, crossfade,
glide)`; it is off by default and no part of the file. While it is on, a note
that starts while another one is held *and has a voice* is slurred to it:

- It skips its attack. Each region starts `offset` seconds of the recording
  past its own `offset`; a looping one at `loop_start` at the latest; one whose
  sample ends before that point plays from its start. The amp EG begins at
  its sustain level, or at the top of its decay when `ampeg_sustain` is 0. For
  the other envelopes and the LFOs see [below](#filter-and-modulation).
- The voices of the held notes on the channel fade out in `crossfade` seconds
  while the new one fades in: a quarter cosine against a quarter sine, so that
  the power of the two together is constant. The fade takes the place of their
  release, a choke does not shorten it, and they start no release regions.
- With a `glide` the pitch moves in a straight line, in cents, from that of the
  latest held note to its own, times `pitch_keytrack`. While the two notes are
  close in pitch their power does not simply add: they strengthen or weaken each
  other by their phase, which is why the glide should be shorter than the
  crossfade.
- A `trigger=legato` region is the slur itself: it plays from its start with its
  own envelope and does not glide, but takes part in the crossfade.

So a channel plays one line. A note that was slurred away is over: it does not
come back when its key is still down at the end of the next one, and a further
note then has its attack (but its `trigger=legato` regions, since that key is
held). The crossfade needs a voice for both notes. Without a free one the new
note waits for a steal fade ([synth_core.md §4][doc-synth]). `DSP::sfzSampler`
has the triggers, not the mode.

### Key switches

**`sw_last` / `sw_lokey` / `sw_hikey` / `sw_default` / `sw_down` / `sw_up` /
`sw_previous` / `sw_label` — IN (#1471).** An instrument with several
articulations chooses one with keys, mostly outside the playing range. Keys
are numbers or names, `0`–`127`; a region with several of these opcodes sounds
only when all of them hold.

- **`sw_last`.** A key that some region names in `sw_last` is a switch. A region
  sounds while its `sw_last` is the switch pressed last among those in its
  `sw_lokey`..`sw_hikey`. Switches in another range leave it alone, so an
  instrument can have independent sets, at most `SFZ_MAX_SWITCH_RANGES = 8`
  (later ranges share the last one, logged). A key in the range that no region
  names switches nothing, as in sfizz: without that rule an omitted range
  (`0`..`127`) would let every melody note deselect the articulation.
- **`sw_default`** belongs to the instrument, whichever header holds it. It acts
  as if the key had been pressed before the first note; with several, the last
  in the file wins within a range. Without one, `sw_last` regions are silent
  until a switch is pressed.
- **`sw_down` / `sw_up`** follow the key itself. A pedal does not hold it.
- **`sw_previous`** compares with the note-on before this one, switches
  included.
- **Time.** A press counts from its own note on, so a switch key can have a
  region that sounds when it is pressed. A note is tested with the keyboard at
  its NOTE_ON and keeps that to its end: a later switch does not change it,
  and its release regions are those of its own articulation.
- **Voices.** A switch key that sounds no region starts no voice, so it never
  steals one. The round-robin counter of that key does not advance.
- **Where the state lives.** With the player, not in the shared instrument:
  `SYNTH::samplerKeyboard`, which the voice makes through
  `dspVoice::createKeyboardState()` ([synth_core.md §3][doc-synth]). Each synth
  has its own, and so has each `DSP::sfzSampler`; two that share one
  `samplerInstrument` never switch each other. The round-robin counters and the
  choke groups live there too (#1489). Voice groups of one synth with
  the same instrument and the same channel argument share one state, so a split
  instrument is switched as a whole. A group hears only the keys in its own
  note range, so the range given to `addVoices()` must hold the switches.
- **For a host.** `sfzInstrument::keySwitches` lists the `sw_last` keys in
  ascending order with their label and whether each is the default; the C API
  reads the same list with `yse_sfz_get_key_switch_*`. The first label given
  for a key counts.

### Controllers

**`loccN` / `on_loccN` / `xfin_loccN` / `volume_onccN` and family — IN
(#1472).** A region can react to the MIDI controllers of its channel, 0–127.
Opcodes for the extended controllers of ARIA (128 and up) are skipped.

- **Reading.** Every voice type reads its channel with
  `dspVoice::getController(number)` ([synth_core.md §3][doc-synth]): the live
  value, `0`..`1`. The files count in steps of `0`..`127`; a value between two
  steps belongs to the lower one, so ranges that meet at 63 and 64 leave no gap.
- **`loccN` / `hiccN`** are a condition for *starting*: a sounding region does
  not stop when its controller leaves the range. A note is tested with the
  controllers at its NOTE_ON. A release region is tested when it starts, so a
  damper sample can depend on the pedal at that moment.
- **`on_loccN` / `on_hiccN`** start the region when the controller *enters* the
  range. Moving inside it does not start it again. This differs from sfizz,
  which starts it at every new value in the range: a continuous pedal would
  play its noise many times on the way down. The region
  plays at its recorded pitch and full velocity in a voice of its own, to the
  end of its sample as if `loop_mode` were `one_shot`. No key holds it, a
  note-off or a pedal does not end it, and it starts no release regions.
  Round-robin counts per controller, and the random, key-switch and
  `loccN` conditions apply. A key plays such a region too, unless
  `hikey=-1`, which is how files write pedal noises.
- **Crossfades and `*_onccN`** follow the controller live. The voice smooths
  the controller value (one pole, 10 ms) and moves the level linearly within
  each block, so a jump of the controller is no jump in level, and two layers
  that fade against each other stay on their curve on the way. A note starts at
  the current value, without a glide. A layer that is faded out keeps running,
  and counts for `YSE_MAX_REGION_LAYERS`.
- **Combining.** `volume_onccN` adds decibels, `pan_onccN` pan and `tune_onccN`
  cents, each times the value; several add up. `amplitude_onccN` and crossfades
  are factors, and multiply. The spellings of one opcode are the same opcode, so
  the innermost header wins whichever it uses.
- **`set_ccN` / `label_ccN`** are read in `<control>` only.
  `sfzInstrument::controllers` lists every controller that the file uses, sets
  or names, with its label and start value, for a host to show; the C API reads
  it with `yse_sfz_get_controller_*`. Without a `set_ccN` a controller starts at
  0, except volume (7) at 100/127, pan (10) at the centre and expression (11) at
  its top, as in sfizz.
- **Where the values live.** With the player. A synth gives its channel the
  start values of the instrument when it is set up; when two instruments on one
  channel disagree, the voice group added last wins. A `set_cc64` is a value
  for the regions and does not press the pedal. `DSP::sfzSampler` takes them
  with each new instrument and at a controller reset (121).
- **The cutoff** follows `cutoff_onccN` the same way: cents times the value,
  through the same smoother.
- **LFOs** follow `amplfo_depthccN`, `fillfo_freqccN` and the other four (#1518)
  through it too: the depth or frequency of the region plus each value times
  that of the opcode, held to 0..100 Hz, ±144 dB and ±12000 cents. An LFO whose
  depth is 0 runs all the same, delay and fade included, so a controller brings
  it in where it is. The depth moves linearly within each block. A new
  frequency goes on from the phase it finds; at 0 Hz the LFO stands still there.
- **No default mapping.** Controllers 7, 10 and 11 do nothing unless the file
  ties something to them. ARIA and sfizz move volume, pan and expression with
  them.

### Filter and modulation

**`cutoff`, `fil_*`, `fileg_*`, `pitcheg_*`, `amplfo_*`, `fillfo_*`,
`pitchlfo_*` — IN (#1473).** All of it belongs to a layer: two regions of one
note have a filter and envelopes each.

- **Order.** Sample, filter, amplitude envelope and level, pan.
- **Stereo samples** ([§4](#stereo-samples)) go through one filter per channel,
  with the same cutoff at every moment. With one output they are summed first,
  and one filter does.
- **The filter** is `DSP::biQuad`. The two-pole types are the cookbook filters
  that sfizz uses, from `DSP::filterCoefficients`, with
  `Q = 10^(resonance / 20)`: at 0 dB a low or high pass has a gain of 1 at its
  cutoff. `lpf_1p` and `hpf_1p` are 3 dB down there, `bpf_1p`, the two in series,
  6 dB. `brf_1p` is `brf_2p`, as in Sforzando and sfizz.
- **The cutoff** of a note is `cutoff * 2^(cents / 1200)`, with the cents of the
  key and of the velocity, held to 20000 Hz. On top of that come the live ones:
  `fileg`, `fillfo` and the controllers, added up. The filter then runs between
  20 Hz and the lower of 20000 Hz and 0.45 times the sample rate.
- **Envelopes** have the straight segments of the amplitude EG
  ([§8](#the-amplitude-eg-ampeg_)), here in cents; sfizz bends the decay and the
  release. They are released with it, so a `one_shot` region ignores the
  note-off for all of them. The amplitude EG alone ends the layer.
- **LFOs** are sines that start at 0 and rise, from the start of the note, each
  note its own.
- **Resolution.** They are read every 32 samples. Pitch and level move in a
  straight line between, the filter's coefficients through the smoothing of
  `biQuad` (64 samples). The first values of a note are there from its first
  sample.
- **Release regions** use the key and velocity of their note. A region that a
  controller starts has no key to track and the top velocity.
- **A slurred note** ([above](#legato)) starts past the attack of all its
  envelopes. The pitch EG is at its sustain level: the glide leads to the note,
  not a scoop. The filter EG is where the amplitude EG is, at its sustain level
  or, when `ampeg_sustain` is 0, at the top of its decay. The LFOs start as for
  any note, with their delay and fade: a vibrato comes in on a held note, not on
  a quick one. A `trigger=legato` region keeps its envelopes whole.
- **Cost.** A region with none of these opcodes renders as before, and an
  instrument without them gives its voices no filters.

### Stereo samples

**IN (#1521).** SFZ has no opcode for it: a stereo sample plays in stereo.

- **With two outputs** (`samplerVoice(2)`, `yse_synth_add_voices_sampler_ex` in
  C, and always in `DSP::sfzSampler`) the left channel plays from the left output
  and the right one from the right, at full level, and `pan` is their balance: at
  -100 only the left channel sounds. A mono sample plays from both outputs.
- **With one output** the channels are summed, half of each. Where the two
  microphones differ that is softer and sounds different, by 1 to 3 dB for most
  instruments of VSCO 2 CE and VCSL. In stereo their loudest notes therefore peak
  higher, by 2 dB in the middle and 8 dB at most (`check-sfz`), so leave headroom.
- Pitch, loop, envelopes, controllers and fades are of the layer, the same for
  both channels. Only the filter keeps a state for each.
- Of a file with more than two channels the first two play.

---

## Region selection

Given a NOTE_ON `(note, velocity)` — where `note` is the MIDI note
number 0–127 and `velocity` is remapped to SFZ's 1–127 space — a region
**matches** iff:

```
region.lokey <= note     <= region.hikey
region.lovel <= velocity <= region.hivel
```

The synth-core *group* has already filtered by MIDI channel and by the
group's own `[low, high]` key window before the voice is allocated, so
region selection does **not** re-check channel.

Selection order of operations:

1. **Match** on key/velocity as above, among the regions of the trigger at
   hand: `attack` at NOTE_ON, with `first` or `legato` ([§4](#legato)), `release_key` at key-up, `release` at the
   note's release ([§4](#release-triggers)).
2. **Round-robin filter**: drop matching regions whose
   `seq_position`/`seq_length` does not select this hit
   ([§4](#the-opcode-subset-normative-table)).
3. **Random filter**: drop regions whose `lorand`/`hirand` range does not
   hold this note's random number
   ([§4](#the-opcode-subset-normative-table)).
4. **Key-switch filter**: drop regions whose `sw_*` conditions do not hold for
   the keyboard at this note's NOTE_ON ([§4](#key-switches)).
5. **Controller filter**: drop regions whose `loccN`/`hiccN` ranges do not hold
   the controllers of the channel ([§4](#controllers)).
6. **All survivors sound**, as layers of the one allocated voice — SFZ
   v1 semantics — up to the `YSE_MAX_REGION_LAYERS = 4` bound
   ([§2](#how-this-builds-on-the-synth-core)).

### Layer-limit priority rule (deterministic truncation)

If more than 4 regions survive, the set is truncated by a stable,
documented priority order (highest first):

1. **Narrowest velocity range** (`hivel - lovel` smallest) — a
   tightly-targeted velocity layer beats a catch-all.
2. Tie → **narrowest key range**.
3. Tie → **last region in file order** (SFZ's "later overrides" spirit).

The truncation is a corner case, not the norm: the **parser warns at
parse time** when any `(note, velocity)` cell of the mapping grid can
exceed 4 simultaneous layers of one trigger, so an instrument that would be thinned is
flagged before it ever plays. Raising the bound is a constant change.

The golden-file tests ([§14](#validation-strategy)) pin this section:
"for note N, velocity V, which region **set** sounds?" must match
sfizz's layer set for every fixture within the bound; beyond-bound
fixtures assert the priority rule.

If **no** region matches, the voice produces silence and immediately
settles `SS_STOPPED` (the note is dropped cleanly, no stuck voice).

---

## Pitch and tuning

A matched region plays its sample resampled so the recorded pitch tracks
the played note. The playback speed (ratio) fed to the interpolator is:

```
semitoneOffset = (note - pitch_keycenter) * (pitch_keytrack / 100)
                 + transpose
cents          = tune
speed          = 2^( (semitoneOffset + cents/100) / 12 )
                 * (fileSampleRate / deviceSampleRate)
```

- `note - pitch_keycenter` is the chromatic distance from the sample's
  root; `pitch_keytrack/100` scales it (`100` = normal, `0` = fixed).
- `transpose` shifts coarse semitones; `tune` shifts fine cents.
- The trailing `fileSampleRate / deviceSampleRate` term is the same
  sample-rate correction the engine's file playback already applies
  (`_sampleRateAdjustment` in `abstractSoundFile`).

Resampling uses the engine's existing **4-point cubic interpolator**
(`DSP::interpolate4`) — the established precedent for fractional-position
buffer reads and re-pitching. No new resampler is introduced. A voice
owns one `interpolate4` instance **per layer**, sized in `clone()`
([§2](#how-this-builds-on-the-synth-core)); each layer computes its own
`speed` from its own region's tuning opcodes.

**Quality ceiling, stated honestly:** cubic interpolation has limited
image rejection when pitching *up* — expect audible aliasing beyond
roughly a fourth of upward transposition. Densely multisampled
instruments (small per-region transposition distances) mask this
completely; a single sample stretched across the whole keyboard (the
`samplerConfig` case, [§11](#the-samplerconfig-convenience-facade)) will
alias in its upper range. This is an accepted v1 ceiling; a
windowed-sinc/polyphase option is a named possible future enhancement,
not smuggled in here.

Pitch-wheel: the synth core delivers a normalised wheel position in
`[-1,1]` to the voice ([synth_core.md §5][doc-synth]); the sampler bends
each region by `wheel * bend_up` cents above the centre and
`-wheel * bend_down` below it, **±2 semitones** by default, on top of
`speed`. A bend range on the channel, as in an MPE zone, takes the place of
`bend_up` and `bend_down` (#1591). `tune_onccN` adds its cents to that, and so do `pitcheg` and
`pitchlfo` ([§4](#filter-and-modulation)).

---

## Loop handling

`loop_mode` selects one of four behaviours. Loop points default to the
sample file's embedded loop markers (libsndfile exposes these) when the
opcodes are absent; `loop_start` / `loop_end` override them. Points are
in frames; `loop_end` is inclusive (SFZ convention).

Each opcode counts by itself: a region with only `loop_mode` takes its points
from the file, and one with only `loop_start` its mode and its end. Of a file
with several loops the first counts, always played forward. A marked loop that
ends past the file ends at the last frame, and past the region's `end` at `end`.
One that is empty, reversed or starts past the file counts as no marker.

| `loop_mode` | Behaviour |
|---|---|
| `no_loop` | Play once from `offset` to `end` (or file end), then the amp EG release governs the tail. Default when the file has **no** loop markers. |
| `one_shot` | Play once start→end **ignoring note-off** — the note plays to completion regardless of key release, then settles `SS_STOPPED`. Used for drums/percussion. Note-off does *not* trigger the EG release. A region without PCM (`*silence`, a sample that failed to load) is finished at once. |
| `loop_continuous` | Loop `[loop_start, loop_end]` indefinitely while the note is held *and* through the release tail, until the amp EG finishes. Default when the file **has** loop markers. |
| `loop_sustain` | Loop `[loop_start, loop_end]` only while the note is held (EG in sustain); once note-off enters the EG release phase, play through `loop_end` to the sample end (do not loop during release). |

Implementation notes:

- Looping is done in the voice's read loop against the shared sample
  buffer, wrapping the fractional read position across the loop boundary
  (the wrap must be interpolation-safe — keep the 4 taps the cubic
  interpolator needs valid across the seam; guard-samples or an explicit
  boundary check, mirroring the wrap fix landed for the chorus delay
  line).
- `one_shot` is the one mode where the **note ignores `SS_WANTSTOSTOP`
  for sample advancement** but still lets the master/steal declick fade
  apply — the engine-owned steal fade ([synth_core.md §4][doc-synth])
  still guarantees a click-free steal even mid-one-shot.
- Loop points out of range (past sample end, or `loop_start >=
  loop_end`) are clamped and logged; the region still plays as
  `no_loop`.

---

## The amplitude EG (`ampeg_*`)

The `ampeg_*` opcodes map directly onto the engine's existing
`DSP::ADSRenvelope`, which is a breakpoint envelope with an optional
sustain-loop region (`loopStart`/`loopEnd` breakpoints) and `ATTACK` /
`RESUME` / `RELEASE` playback phases driven by the note gate. The parser
builds the breakpoint list once (at setup) and the voice drives it from
the `intent` gate:

| Phase | Breakpoints built from | Driven by |
|---|---|---|
| delay | `ampeg_delay` s at value 0 | `SS_WANTSTOPLAY` |
| attack | ramp 0 → 1 over `ampeg_attack` s | `ATTACK` |
| hold | `ampeg_hold` s at value 1 | `ATTACK` |
| decay | ramp 1 → `ampeg_sustain/100` over `ampeg_decay` s | `ATTACK` |
| sustain | the `loopStart`/`loopEnd` sustain region at `ampeg_sustain/100` | `RESUME` while held |
| release | ramp current → 0 over `ampeg_release` s | `RELEASE` on `SS_WANTSTOSTOP` |

- `ampeg_sustain` is a **percent** (0..100) in SFZ; divide by 100 for the
  linear envelope value.
- A **~5 ms floor** is applied to `ampeg_release` even when the file
  specifies 0, so a released note never hard-cuts and clicks. (This is
  the voice's *own* envelope release; it is independent of the engine's
  steal-declick fade, which handles the exhausted-polyphony case.)
- **Each layer owns its own `ADSRenvelope` instance** (sized in
  `clone()`, [§2](#how-this-builds-on-the-synth-core)) built from its own
  region's `ampeg_*` values. The voice settles `SS_STOPPED` only when
  *every* layer's release has finished (`ADSRenvelope::isAtEnd()` across
  the layer set) — so a short hammer-noise layer ending early never cuts
  off a longer tone layer. This is the `dspVoice` contract from
  [synth_core.md §3][doc-synth], evaluated over the set.
- The envelope multiplies the resampled, `volume`-,
  `amp_veltrack`-, and crossfade-scaled sample stream of its layer.
  Velocity scaling (`amp_veltrack`) and the `xf*` crossfade gains
  ([§4](#the-opcode-subset-normative-table)) are per-note constant gains
  computed on NOTE_ON, not per-sample modulations. What follows a controller
  ([§4](#controllers)) is a second gain, updated per block.

`ampeg_vel2*` changes the times and the sustain level at NOTE_ON. The filter
and pitch EGs are the same envelope with a depth in cents
([§4](#filter-and-modulation)). Segments that follow a controller are OUT.

---

## Preload policy

An instrument has a **memory budget**: 256 MB, or what the host gives to
`samplerInstrument::load`, `samplerVoice::loadSFZ`, `sfzSampler::load` or
`yse_sfz_load_budget`. The full design, with its reasons and measurements, is
[sampler_streaming.md](sampler_streaming.md) (#1476, #1477).

**An instrument that fits its budget is loaded fully into RAM at setup
time.** Rationale and consequences:

- **Real-time safety is structural.** With the whole sample resident, the
  voice's `process()` is a pure in-RAM interpolated read: no disk I/O and
  nothing that can be late. This is the same reason the synth core allocates
  everything in `clone()`.
- **Polyphony is cheap and correct.** Many voices can read the *same*
  resident buffer at *different* positions simultaneously (a struck chord
  across one velocity layer) with no per-voice file handle and no
  contention — see [§10](#buffer-sharing-and-the-engine-loaders).
- **Loading is off the audio thread.** The parse job and the sample loads
  run where the host calls `loadSFZ`, or on the setup/slow pool.

**One that does not fit is streamed.** The start of every sample stays in RAM,
equally long in playing time and at least 0.5 s, and so does a start at each
other place a note can jump to: every `offset`, and the frame after the end of
a `loop_sustain` loop. A layer that plays past what is in RAM claims a stream
from one pool for the process, which two loader threads keep filled:

- The audio thread never waits for the disk. When data is late the layer fades
  out in 5 ms, keeps its place and fades in again. The host sees it in
  `system::sampleDropouts()` and in the log.
- While `renderOffline()` runs, or with `sfzSampler::offline(true)`, a voice
  waits instead, so the render is bit for bit that of the loaded instrument.
- WAV, AIFF and FLAC files are streamed. Ogg Vorbis, Opus and MP3 files are
  loaded whole, because a seek does not give the same samples, and so is
  everything that comes through custom IO.

### Memory budget guidance

- An instrument takes `Σ_files (frames × channels × bytes per value)` when it
  is loaded whole, with at most two channels, and 2 bytes for a 16-bit file, 3
  for a 24-bit one and 4 for any other (#1570). **Unique files, not regions**:
  many regions sharing one multisample file cost that file once
  ([§10](#buffer-sharing-and-the-engine-loaders)).
- A 60-key, 3-velocity-layer, stereo, 2 s-per-sample 44.1 kHz instrument is
  roughly `180 × 2 × 88200 × 3 B ≈ 95 MB` if every layer is a distinct 2 s
  file of 24 bits.
- `samplerInstrument::memory()` is what it takes with its budget, and `size()`
  what it would take whole. The windows of the streams come on top, shared by
  all instruments: at most 0.5 MB for each layer that streams at once.
- A budget of 0 streams all it can, `SIZE_MAX` loads everything. More memory
  means fewer reads, since a note that ends well within the start of its
  sample never touches the disk.

---

## Buffer sharing and the engine loaders

The sampler reuses the engine's existing file machinery rather than
inventing its own:

- **`INTERNAL::abstractSoundFile`** (libsndfile-backed) is the loader. It
  already exposes channel count, frame length, a `FILESTATE`
  (`NEW`/`LOADING`/`READY`/`INVALID`), and a slow-pool load job
  (`threadPoolJob::run()`), plus a `read(filebuffer, pos, length, speed,
  loop, intent, volume)` that does exactly the fractional-position,
  speed-scaled, optionally-looping read the sampler needs. The sampler's
  per-voice read path is modelled on this (or reuses it directly for the
  non-streaming case).
- **Shared, de-duplicated sample buffers.** Regions that name the same
  resolved file path share **one** loaded buffer. The parser builds a
  `path → shared sample buffer` map at setup; each region holds a
  (non-owning) reference into it. This is the whole reason the memory
  budget counts *unique files*: a 128-key multisample split from one WAV
  loads that WAV once. The shared buffers are **immutable after load**,
  so any number of voices read them concurrently on the audio thread
  without synchronisation.
- **`SYNTH::residentSample`** holds one unique file: its first two channels,
  interleaved, in the format of the file (#1570). `samplerVoice::copyFrames`
  is the only place where a voice gets its frames: a run of them, in the order
  they are played, as float. Of an instrument that is streamed it has only parts
  ([§9](#preload-policy)), and the voice gets the rest from a `sampleStream`. An
  instrument built in code can give a
  `DSP::fileBuffer` per channel instead.
- Lifetime: the shared sample buffers are owned by the parsed
  `sfzInstrument`, which is owned (shared-pointer) by the voice-group
  prototype and every clone. They are freed on the slow pool when the
  synth is deleted, after the `OBJECT_DELETE_PENDING` fence guarantees the
  audio thread no longer reads them ([synth_core.md §8][doc-synth]).

**`sfzInstrument` is an engine asset, not sampler-private.** The parsed
instrument — flattened region table + shared immutable buffers — is a
general "mapped sample set" the engine may grow other clients for (see
[docs/project_vision.md](../project_vision.md)); the sampler voice is its
first consumer, not its owner. Two concrete consequences for
[#173][gh-173]: region-resolution logic ([§5](#region-selection)) is
implemented as **free functions over the table** (callable from any
thread — the table is immutable), not as methods buried in
`samplerVoice`; and buffer ownership is expressed against the
`sfzInstrument`'s own lifetime (shared-pointer), with the synth prototype
as *a* holder rather than the assumed-only holder. A cross-instrument
buffer cache (two instruments loading the same file share RAM) is a named
possible enhancement, not v1.

No modification to `abstractSoundFile` / `fileBuffer` is *required* by
this spec; if the parser needs a "load fully, non-streaming, keep
resident, hand me the buffers" entry point that does not yet exist as a
clean call, that is a small additive helper for [#173][gh-173] to define,
not a change to the streaming state machine.

---

## The `samplerConfig` convenience facade

The epic keeps the old chainable `samplerConfig` descriptor (from the
deleted JUCE-era `synthInterface.hpp`) alive as a **convenience facade**:
a one-call way to build a single-sample instrument without writing an
`.sfz` file. It is defined as *sugar that generates a one-region SFZ
instrument internally* — it introduces no second code path; it emits the
same flattened `sfzInstrument` the parser produces.

The old descriptor's surface (recovered from history) and its mapping:

| `samplerConfig` method | Old default | Generated SFZ opcode(s) |
|---|---|---|
| `name(const char*)` | — | Instrument label only (not an SFZ opcode; kept for `removeSound`-style identification). |
| `file(const char*)` | — | `sample=<file>` (absolute, so `default_path` is irrelevant). |
| `channel(U8)` | `0` (omni) | **Not** an SFZ opcode — maps to the synth-core `addVoices(..., channel, ...)` argument. |
| `root(U8 rootNote)` | `60` | `pitch_keycenter=<rootNote>`. |
| `range(U8 low, U8 high)` | `0`–`127` | `lokey=<low>` `hikey=<high>` — and also the `addVoices(..., low, high)` window. |
| `envelope(Flt attack, Flt release, Flt maxLength)` | `0, 0.1, 10` | `ampeg_attack=<attack>` `ampeg_release=<release>`. `maxLength` caps one-shot length: with no loop, `end` is clamped to `maxLength` seconds; it does **not** map to a native SFZ opcode. |

Fixed choices for the generated region (documented so the facade's
behaviour is predictable):

- `loop_mode` defaults to `no_loop` (the descriptor never exposed
  looping), unless the file carries loop markers, in which case
  `loop_continuous` — matching the parser's file-marker default
  ([§7](#loop-handling)). `maxLength` does not apply then.
- `amp_veltrack` defaults to `100` (velocity is expressive by default),
  matching the SFZ default.
- The facade builds the instrument through the **same parse/flatten and
  slow-pool load** path as a real `.sfz` — so a `samplerConfig` sampler
  is playable exactly when its file finishes loading, and behaves
  identically to the equivalent hand-written one-region file.

Exact C++ surface (chainable, mirroring the old shape and the modern
synth API) is [#174][gh-174]'s to finalise; this table fixes the
*semantics* it must produce.

---

## Unknown-opcode and error policy

The parser is **lenient by default** — an SFZ file in the wild is
routinely full of opcodes we do not implement, and refusing to load it
would make the sampler useless. The policy:

| Situation | Action |
|---|---|
| Unknown / OUT opcode | **Skip and log** (debug/info level: file, line, opcode). Parsing continues. Never a failure. |
| Known opcode, malformed value | Skip that opcode, log a **warning**, apply the default. Region still loads. |
| Unknown header | Skip its whole block, log, continue. |
| `<region>` with no resolvable `sample` | **Drop that region**, log a warning. Other regions load. |
| File not found (a `sample` path) | Drop that region, log a warning. |
| `.sfz` file itself unreadable / empty / zero valid regions | The instrument fails to reach `OBJECT_READY`; `synth`/`sound` reports not-valid, logged as an error. This is the *only* hard failure. |

The parser also hands all of it to the caller, in the `skipped`, `badValues`
and `missingSamples` lists of `sfzInstrument`, so a host can show it and
`python yse.py check-sfz` can report it for a whole library (#1475).

Logging uses the engine's existing log facility (off the audio thread —
all parsing is on the slow pool). The log is the primary user-facing
signal for "why did my instrument sound wrong": a mis-mapped `<master>`
file, an unsupported round-robin, a missing sample all surface there.

Rationale for skip-and-log over strict rejection: it matches every real
SFZ player (sfizz, ARIA, sforzando all ignore unknown opcodes), and it
lets the subset grow later without breaking files that already load.

---

## The RT-ready region model

The parser's output — consumed by the voice — is an immutable, flattened
structure with no text, no hierarchy, no allocation on read. Shape
(illustrative, not a final header; [#173][gh-173] owns the types):

```cpp
struct sfzRegion {
  // selection (integer compares on the audio thread)
  int   lokey, hikey;          // 0..127
  int   lovel, hivel;          // 1..127
  int   pitchKeycenter;        // 0..127
  int   seqPosition, seqLength;// round-robin (1/1 = always)
  float lorand, hirand;        // random range (0/1 = always)
  int   trigger;               // enum { ATTACK, RELEASE, RELEASE_KEY }
  int   heldNotes;             // enum { ANY, NONE, SOME }: trigger=attack, first, legato
  // key switches (-1 = no condition)
  int   swLast, swDown, swUp, swPrevious;
  int   swLokey, swHikey;      // the switches that replace swLast
  int   switchRange;           // that range's slot in the player's key state
  // crossfades (NOTE_ON-time constant gains; 0 = unset)
  int   xfinLokey, xfinHikey, xfoutLokey, xfoutHikey;
  int   xfinLovel, xfinHivel, xfoutLovel, xfoutHivel;
  int   xfKeycurve, xfVelcurve;// enum { GAIN, POWER }
  // controllers (empty = none; entries of a controller and its range or depth)
  std::vector<sfzControllerRange> ccRanges, ccTriggers; // locc/hicc, on_locc/on_hicc
  std::vector<sfzControllerFade>  ccFades;              // xfin_locc .. xfout_hicc
  int   xfCccurve;             // enum { GAIN, POWER }
  std::vector<sfzControllerDepth> volumeCC, amplitudeCC, panCC, tuneCC;
  // choke
  int   chokeGroup, offBy;     // 0 = none
  int   offMode;               // enum { OFF_FAST, OFF_NORMAL }
  // pitch
  float tuneCents;             // tune
  int   transposeSemis;        // transpose
  float pitchKeytrack;         // /100
  float bendUp, bendDown;      // cents at the ends of the pitch wheel
  // playback
  int   sampleIndex;           // index into the instrument's shared buffer table
  long  offset, endFrame;      // frames
  int   loopMode;              // enum { NO_LOOP, ONE_SHOT, LOOP_CONTINUOUS, LOOP_SUSTAIN }
  long  loopStart, loopEnd;    // frames
  // amplitude
  float volumeDb;              // volume
  float pan;                   // -100..100
  float ampVeltrack;           // /100
  float rtDecay;               // release regions: dB per second of the note
  // amp EG (seconds; sustain 0..1)
  float egDelay, egAttack, egHold, egDecay, egSustain, egRelease;
  sfzEnvelopeVelocity egVelocity; // ampeg_vel2*, the same six
  // filter (cutoff < 0 = none)
  float cutoff, resonance;     // Hz, dB
  int   filterType;            // enum { OFF, LPF_1P .. BRF_2P }
  float filterKeytrack, filterVeltrack; // cents per key, at the top velocity
  int   filterKeycenter;
  std::vector<sfzControllerDepth> cutoffCC;
  // modulation (depth 0 = unused)
  sfzEnvelope filterEg, pitchEg;        // six stages, their vel2*, depth, vel2depth
  sfzLfo ampLfo, filterLfo, pitchLfo;   // delay, fade, freq, depth, freqCC, depthCC
};

struct sfzInstrument {
  std::vector<sfzRegion>              regions;   // flattened, global/master/group merged
  std::vector<sharedSampleBuffer>     samples;   // de-duped by path; immutable after load
  std::vector<sfzKeySwitch>           keySwitches; // sw_last keys: key, label, isDefault
  sfzKeyState                         initialKeys; // sw_default applied; a player starts from it
  std::vector<sfzController>          controllers; // number, label, start value
  sfzControllerValues                 startControllers; // the same by number; a player starts from it
  // ... + the resolved default_path, source file, parse log summary
};
```

- **Layer-set resolution per note**: NOTE_ON scans `regions`
  ([§5](#region-selection)) — match, round-robin, random, key-switch and controller filters, truncate to the
  4-layer bound — and records the winning `sfzRegion*`s (or copies of
  their scalar fields) into the voice's fixed layer array, computes each
  layer's NOTE_ON-time gains (`amp_veltrack`, `xf*`), arms each layer's
  amp EG, and renders. The scan is bounded and allocation-free.
- **Mutable cross-note state lives in the voice group, not the table.**
  The per-key round-robin counters (`seqCounter[128]`,
  [§4](#the-opcode-subset-normative-table)) belong to the player
  (`samplerKeyboard`, one per synth, instrument and channel argument) and
  are touched only in its audio-thread pass. The region table
  and sample buffers stay strictly immutable after load.
- The voice needs the **raw MIDI note number** (for `lokey`/`hikey`) and
  **velocity in 1..127** (for `lovel`/`hivel`) in addition to the Hz
  frequency the base already stores. The base `dspVoice` stores frequency
  as Hz via `frequency(midiNote)`; the sampler recovers the integer note
  from the delivered value (or the allocator delivers the raw note number
  alongside — a small extension the voice reads, defined by
  [#174][gh-174] within the synth-core atomics contract). Velocity is
  already delivered in `[0,1]` (`getVelocity()`) and remapped to 1..127
  for comparison.
- `samples` is shared and immutable, so it is safe for concurrent voices.

---

## Validation strategy

The subset is only meaningful if "which region sounds for note N /
velocity V" is *testable* against a reference. The strategy
([#173][gh-173]/[#174][gh-174] tests):

1. **Golden-file region-resolution tests.** A set of small `.sfz`
   fixtures (single region; key split; velocity split; overlapping
   layered zones; `key=` shorthand; `<master>` inheritance;
   `default_path`; round-robin cycles; choke pairs; crossfaded velocity
   layers; a >4-layer cell; missing sample; unknown opcodes) each paired
   with a table of `(note, velocity, hit#, random) → expected region index
   set`. The parser resolves each and the test asserts the mapping.
   These are deterministic and need no audio device.
2. **Cross-check against sfizz.** Expected tables are generated by
   observing sfizz's layer set (sfizz as an offline oracle during test
   authoring — **not** a runtime dependency, not linked). With layering
   in, overlapping fixtures now match sfizz too; the only documented
   divergences are the 4-layer truncation ([§5](#region-selection),
   asserted against our priority rule) and the per-key round-robin
   counter scope ([§4](#the-opcode-subset-normative-table), asserted
   against our stated rule).
3. **Pitch/tuning unit tests.** Assert `speed` for representative
   `(note, pitch_keycenter, transpose, tune, pitch_keytrack)` tuples
   against the closed-form in [§6](#pitch-and-tuning) (rate-agnostic:
   factor out `fileSampleRate/deviceSampleRate` so the test is
   sample-rate independent, per the project's rate-agnostic test
   precedent).
4. **Loop-mode behaviour tests.** Drive a short synthetic buffer with a
   known loop region through each `loop_mode` and assert the read
   position sequence (loops while held, one-shot ignores note-off,
   sustain stops looping on release).
5. **Envelope mapping test.** Assert the `ampeg_*` → `ADSRenvelope`
   breakpoint construction (delay/attack/hold/decay/sustain/release
   times, sustain level, the ~5 ms release floor), and the multi-layer
   end-of-life rule (voice settles `SS_STOPPED` only when the *longest*
   layer release finishes, [§8](#the-amplitude-eg-ampeg_)).
5b. **Filter and modulation tests.** The regions of one fixture
   (`sfz_filter.sfz`) play a tone or a ramp; the gain, the pitch and the level
   that come out are compared with the closed forms of
   [§4](#filter-and-modulation) for the numbers in the file.
5c. **Round-robin / choke behaviour tests.** Successive hits of one key
   cycle a 3-region sequence in `seq_position` order; an `off_by` region
   is force-released (fast and normal modes) when its choke group fires.
6. **Lenient-parse tests.** A file stuffed with OUT opcodes, a malformed
   value, an unknown header, and a missing-sample region must still load
   its valid regions and log the rest — assert region count and that no
   exception/failure occurs.

The region-resolution golden files are the **primary** contract test:
they pin [§5](#region-selection) so the parser and voice cannot silently
disagree on what plays.

---

## Explicitly out of scope

Consolidated for quick reference (each justified in
[§4](#the-opcode-subset-normative-table) or the non-goals):

- SFZ v2 / ARIA opcodes and headers (`<curve>`, `<effect>`, embedded
  `<sample>`, scripting). (`<master>` is the one ARIA element pulled IN —
  [§3](#file-model-headers-and-inheritance).)
- `rt_dead`, `rt_decayN`.
- A second filter, filters past two poles, equalisers, effect sends.
- SFZ v2 envelopes and LFOs (`egN_*`, `lfoN_*`).
- Bend gating of regions (`lobend`/`hibend`), and controllers past 127.
- Envelope segments and depths and resonance that follow a controller
  (`ampeg_*_onccN`, `fileg_depthccN`, `resonance_onccN`), anything that follows
  the channel pressure (`*_depthchanaft`, `cutoff_chanaft`), and the
  smoothing and curve of a modulation (`*_smoothccN`, `*_curveccN`).
- Disk streaming through custom IO, and of Ogg Vorbis, Opus and MP3 files
  ([§9](#preload-policy)).
- SoundFont 2 (`.sf2`).
- A windowed-sinc/polyphase resampler (the `interpolate4` quality
  ceiling is stated in [§6](#pitch-and-tuning)).
- A cross-instrument shared sample-buffer cache
  ([§10](#buffer-sharing-and-the-engine-loaders)).

---

## Worked examples

### Example 1 — a minimal one-region instrument

```
<region>
sample=piano_C4.wav
pitch_keycenter=60
```

Plays `piano_C4.wav` across all keys, pitch-tracked from note 60; every
velocity; `no_loop`; instant attack/release (with the ~5 ms release
floor). Equivalent to `samplerConfig().file("piano_C4.wav").root(60)`.

### Example 2 — a key split with a shared default path

```
<control>
default_path=samples/

<group>
loop_mode=loop_continuous
ampeg_release=0.3

<region> sample=bass.wav  lokey=0   hikey=47  pitch_keycenter=36
<region> sample=lead.wav  lokey=48  hikey=127 pitch_keycenter=72
```

Two regions inheriting the group's loop mode and release. `bass.wav`
resolves to `samples/bass.wav`. A note ≤47 selects the bass region, ≥48
the lead. (If their key ranges *overlapped*, both would sound as layers
of the one voice — [§2](#how-this-builds-on-the-synth-core).)

### Example 3 — velocity layers

```
<global> pitch_keycenter=60
<region> sample=soft.wav  lovel=1   hivel=63
<region> sample=hard.wav  lovel=64  hivel=127
```

Velocity 1–63 → `soft.wav`; 64–127 → `hard.wav`. Non-overlapping, so the
choice is unambiguous and cross-checked directly against sfizz in the
golden tests.

### Example 4 — a one-shot drum

```
<region>
sample=kick.wav
loop_mode=one_shot
lokey=36 hikey=36 pitch_keycenter=36
```

Key 36 triggers the kick; it plays to completion ignoring note-off, then
settles `SS_STOPPED`.

### Example 5 — an unsupported file loads leniently

```
<region>
sample=strings.wav
pitch_keycenter=48
lfo01_freq=5        // OUT: SFZ v2 LFO — skipped+logged
eq1_freq=50         // OUT: equaliser — skipped+logged
lobend=0            // OUT: bend gating — skipped+logged
```

The region loads and plays (pitch-tracked, full range, no LFO or EQ);
three OUT opcodes are logged. No parse failure — the instrument is usable,
just without the unsupported modulation.

### Example 6 — round-robin + choke (a hi-hat pair)

```
<group> lokey=42 hikey=42 pitch_keycenter=42 group=1 off_by=2
<region> sample=hat_closed_1.wav seq_length=2 seq_position=1
<region> sample=hat_closed_2.wav seq_length=2 seq_position=2

<region> sample=hat_open.wav lokey=46 hikey=46 pitch_keycenter=46
         group=2 off_by=1 loop_mode=one_shot
```

Successive hits of key 42 alternate the two closed-hat samples
(round-robin, [§4](#the-opcode-subset-normative-table)). Playing the
open hat (key 46, group 2) is choked by the next closed hit (group 1
fires, `off_by=1` matches → steal-fade); the closed hats are likewise
choked by an open hit. The classic kit behaviour, entirely from the
region table.

---

## Cross-references

This document is the contract for the sampler track of Epic
[#148][gh-148]. Each implementing sub-issue cites it and, if
implementation forces a change here, must update this document in the
same PR:

- [#173][gh-173] — DSP: SFZ parser + region model. Implements
  [§3](#file-model-headers-and-inheritance),
  [§4](#the-opcode-subset-normative-table),
  [§12](#unknown-opcode-and-error-policy),
  [§13](#the-rt-ready-region-model); owns the concrete `sfzRegion` /
  `sfzInstrument` types and the shared-buffer de-dup.
- [#174][gh-174] — DSP: Sampler voice (`SYNTH::samplerVoice`).
  Implements [§5](#region-selection), [§6](#pitch-and-tuning),
  [§7](#loop-handling), [§8](#the-amplitude-eg-ampeg_), and the
  [§11](#the-samplerconfig-convenience-facade) facade; consumes the
  synth-core `dspVoice` contract.

Upstream contract this builds on:

- [docs/design/synth_core.md][doc-synth] ([#151][gh-151]) — the voice
  model (`dspVoice`, `clone()`, the `intent` gate, allocation/stealing,
  slow-pool setup). The sampler is a `dspVoice` subclass under that
  contract; every RT and lifecycle rule there applies unchanged.

Current-engine anchors this design builds on (paths as of writing):

- `INTERNAL::abstractSoundFile` (libsndfile loader, streaming/preload,
  `read()`) — `YseEngine/internal/abstractSoundFile.{h,cpp}`.
- `DSP::fileBuffer` (resident buffer with `load`) —
  `YseEngine/dsp/fileBuffer.{hpp,cpp}`.
- `DSP::interpolate4` (4-point cubic interpolator) —
  `YseEngine/dsp/interpolate4.{hpp,cpp}`.
- `DSP::ADSRenvelope` (breakpoint envelope, sustain loop) —
  `YseEngine/dsp/ADSRenvelope.hpp`.
- `SYNTH::dspVoice` (voice base) — `YseEngine/synth/dspVoice.hpp`.
- `SOUND_STATUS` / `OBJECT_*` lifecycle — `YseEngine/headers/enums.hpp`.
- Old `samplerConfig` shape — `YseEngine/synth/synthInterface.hpp` at
  commit `d57fe15^` (JUCE-era, since removed by [#150][gh-150]).

[gh-120]: https://github.com/yvanvds/yse-soundengine/issues/120
[gh-145]: https://github.com/yvanvds/yse-soundengine/issues/145
[gh-148]: https://github.com/yvanvds/yse-soundengine/issues/148
[gh-150]: https://github.com/yvanvds/yse-soundengine/issues/150
[gh-151]: https://github.com/yvanvds/yse-soundengine/issues/151
[gh-172]: https://github.com/yvanvds/yse-soundengine/issues/172
[gh-173]: https://github.com/yvanvds/yse-soundengine/issues/173
[gh-174]: https://github.com/yvanvds/yse-soundengine/issues/174
[doc-synth]: synth_core.md
[doc-dsl]: live_coding_dsl.md
[sfz-spec]: https://sfzformat.com/
[sfizz]: https://github.com/sfztools/sfizz
