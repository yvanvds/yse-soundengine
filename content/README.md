# YSE content pack

Optional asset pack for the YSE instruments (issue #179, epic #149):
wavetables for the VA/wavetable voice (#175), SFZ instruments for the sampler
voice (#174, opcode subset #172/#173), and an FM bank for the DX7-class FM voice
(#176) / SysEx importer (#177).

**Nothing here is baked into the library binary** — `libyse` links no asset.
The pack is data, loaded at runtime by the normal file loaders.

## Layout

```
content/
  wavetables/          single-cycle tables (mono WAV) — VA/wavetable voice
  sfz/                 SFZ v1-subset instruments + samples/
  fm/original/         CC0 FM bank authored by us (yse_originals.syx)
  pins/                SHA-256 lists of the instruments that can be fetched alone
  tools/               generate_content.py — deterministic CC0 seed generator
                       pin_instrument.py — writes a file in pins/
  pack-manifest.cmake  third-party fetch sources (opt-in)
```

## What ships in the repo vs. what is fetched

- **Committed:** a small **CC0 seed** authored by this project and produced by
  `tools/generate_content.py` (re-run to regenerate byte-for-byte). This is
  enough to exercise every loader and keeps the smoke test meaningful without a
  network fetch.
- **Fetched on demand:** instruments and wavetables from the large third-party
  CC0/CC-BY collections. These are **not** committed; they are pulled by the
  opt-in CMake path.

## Fetching

```
cmake -S . -B build -DYSE_BUILD_TESTS=ON -DYSE_FETCH_CONTENT_PACK=ON
```

`-DYSE_CONTENT_PACK_SELECT` says what to fetch, as a semicolon list of names:

| Name | What | On disk |
|---|---|---|
| `starter` (default) | `vsco2-clarinet` and `vsco2-piano` | 313 MB |
| `vsco2-…`, `vcsl-…` | one instrument of a library | see [`pack-manifest.cmake`](pack-manifest.cmake) for the names |
| `vsco2-ce`, `vcsl` | the complete library: 75 and 183 instruments | 3.2 GB, 6.2 GB |
| `salamander`, `akwf` | the complete collection | 1.2 GB, 1.2 GB |
| `all` | all complete collections | about 12 GB |

VSCO 2 CE goes to `sfz/vsco2/`, VCSL to `sfz/vcsl/`, both with the folders of
the library itself. An instrument is at the same path whether it was fetched
alone or with its library. `YSE_CONTENT_PACK_DIR` assembles the pack in another
folder; the committed seed is copied there too.

Every source is a fixed version, and what is downloaded must match its pinned
SHA-256 or the configure stops: archives in `pack-manifest.cmake`, single
instruments in `pins/`. To make another instrument available on its own, run
`tools/pin_instrument.py` and add a row to `pack-manifest.cmake`.

To install the pack alongside a build, add `-DYSE_INSTALL_CONTENT_PACK=ON`
(installs to `<prefix>/share/yse/content`).

## Checking instruments

```
python yse.py check-sfz content/sfz/vsco2 --json report.json
```

loads every `.sfz` file under a folder, one at a time, and plays each key it
covers for three seconds, softly (velocity 32) and loudly (127), with every key switch and through
the whole round robin. No audio device is needed. It prints a Markdown table with
one row per instrument:

| Column | What it says |
|---|---|
| Verdict | `ok`, or `check` when the last column lists a problem |
| Regions, Dropped | how many regions play, and how many are left out because their sample is missing |
| Skipped opcodes | what the parser does not know. Labels and `ampeg_dynamic` do not change the sound and are no problem |
| RAM | what the samples take in memory: 16-bit and 24-bit files stay that, the rest is 32-bit float |
| Keys | the range that plays |
| Peak soft, Peak loud | the loudest single note at each velocity |

Problems are: the file does not load, dropped regions, samples that cannot be
read, skipped opcodes and values that change the sound, more than four regions on
one note, no sound until a key switch is pressed, a key with gaps (at some
velocity, round-robin hit or random number no region plays), a note whose peak
stays under -80 dBFS, one over 0 dBFS, and one that is more than 6 dB louder on
some repeats. A chord is louder than one note, so leave
headroom also for an instrument that is `ok`. `--json` writes the same with every
sample, opcode and note named. The tool can't hear a wrong pitch or a bad
recording, and it leaves the pedal and the other controllers where they start.

## Provenance & licenses

Every asset — committed or fetched — is recorded with its source, license, and
required attribution in the repo-root
[`CONTENT-LICENSES.md`](../CONTENT-LICENSES.md). The Salamander piano ships with
[`ATTRIBUTION-Salamander.txt`](ATTRIBUTION-Salamander.txt) per its CC-BY terms.
