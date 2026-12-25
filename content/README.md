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

## Provenance & licenses

Every asset — committed or fetched — is recorded with its source, license, and
required attribution in the repo-root
[`CONTENT-LICENSES.md`](../CONTENT-LICENSES.md). The Salamander piano ships with
[`ATTRIBUTION-Salamander.txt`](ATTRIBUTION-Salamander.txt) per its CC-BY terms.
