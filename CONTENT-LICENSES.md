# Content pack — provenance & licenses

This file is the audit trail for the **optional** YSE content pack (issue #179,
part of epic #149). The pack is never baked into the library binary: `libyse`
links no asset. It lives under [`content/`](content/) and is assembled by the
opt-in CMake path (`-DYSE_FETCH_CONTENT_PACK=ON`, see
[`cmake/YseContentPack.cmake`](cmake/YseContentPack.cmake) and
[`content/pack-manifest.cmake`](content/pack-manifest.cmake)). Default builds
fetch and install nothing.

Every asset the pack can contain is listed below with its source, license, and
required attribution. Two categories:

- **Committed (CC0 seed)** — small, authored by this project, generated
  deterministically by [`content/tools/generate_content.py`](content/tools/generate_content.py)
  and committed to the repo. Unambiguously CC0.
- **Fetched (third-party)** — pulled on demand by the fetch path; **not**
  committed. Every source is a fixed version, verified on fetch against a pinned
  SHA-256 in `pack-manifest.cmake` or [`content/pins/`](content/pins/) (hashes
  come from the real download, never invented).

## Committed CC0 seed (authored by YSE)

| Asset | Path | License | Source | Attribution |
|-------|------|---------|--------|-------------|
| Single-cycle wavetables (sine/saw/square/triangle) | `content/wavetables/ysewt_*.wav` | CC0-1.0 | This repo (`content/tools/generate_content.py`) | None |
| FM bank — 32 original voices | `content/fm/original/yse_originals.syx` | CC0-1.0 | This repo (`content/tools/generate_content.py`) | None |
| SFZ instrument — pulse | `content/sfz/yse_pulse.sfz` | CC0-1.0 | This repo | None |
| SFZ one-shot sample | `content/sfz/samples/yse_pulse_c4.wav` | CC0-1.0 | This repo (`content/tools/generate_content.py`) | None |

## Fetched third-party sources (not committed; opt-in)

| Asset | Dest under pack | License | Source URL | Attribution |
|-------|-----------------|---------|------------|-------------|
| AKWF single-cycle wavetables | `wavetables/akwf/` | CC0-1.0 | https://github.com/KristofferKarlAxelEkstrand/AKWF-FREE, commit `8de90bf9` | None (CC0) |
| VSCO 2 Community Edition, complete or single instruments | `sfz/vsco2/` | CC0-1.0 | https://github.com/sgossner/VSCO-2-CE, branch `SFZ`, commit `6dd651d5` | None (CC0) |
| VCSL — Versilian Community Sample Library, complete or single instruments | `sfz/vcsl/` | CC0-1.0 | https://github.com/sgossner/VCSL, branch `sfz`, commit `dfcf4a49` | None (CC0) |
| Salamander Grand Piano | `sfz/salamander/` | **CC-BY-3.0** | https://archive.org/details/SalamanderGrandPianoV3 | Required — see [`content/ATTRIBUTION-Salamander.txt`](content/ATTRIBUTION-Salamander.txt) |

For FM, the pack has the CC0 bank `content/fm/original/yse_originals.syx`.
