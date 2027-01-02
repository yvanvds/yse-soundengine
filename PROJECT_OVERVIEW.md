<!-- META
last_updated_commit: f993602b
last_updated_at: 2026-12-21
-->

# YSE Sound Engine — Project Overview

**Version:** 3.1.0 (single source of truth: [`YseEngine/system.hpp`](YseEngine/system.hpp); upgrade guide: [documentation/source/upgrading.rst](documentation/source/upgrading.rst), release notes: [docs/release-notes/v3.1.md](docs/release-notes/v3.1.md))
**Language:** C++17
**Platforms:** Windows (MSYS2/Clang64, MSVC), Linux (gcc/clang), Android (NDK r27+, API 26+, arm64-v8a + x86_64)
**Build:** CMake 3.20+ via `CMakePresets.json`; Android wraps the same CMake invocation through Gradle in `Tests/Android/`
**Key Dependencies:** PortAudio (desktop audio I/O), Oboe (Android audio I/O), libsndfile (file loading), RtMidi (MIDI device I/O — desktop only, gated by `YSE_ENABLE_MIDI_DEVICE`), pthreads, nlohmann/json (vendored, patcher serialisation), pybind11 (fetched, only with `YSE_ENABLE_PYTHON`), doctest + google-benchmark (vendored / fetched for tests + benches). Full table: [Vendored / Fetched Dependencies](#vendored--fetched-dependencies)
**Vision:** what YSE is trying to be — and the design-review stance every scoping decision assumes — lives in [`docs/project_vision.md`](docs/project_vision.md)

---

## Repository Layout

The top-level directory table lives in [README.md](README.md#project-structure); this is the finer-grained view.

`
YseEngine/                       # Core C++ sound engine — compiled to libyse (SHARED)
  c_api/                         # extern "C" ABI bridge (yse_*) folded into libyse for FFI bindings
    include/yse_c/               # Public C headers (yse_all.h aggregates all subsystems)
  python/                        # Embedded-CPython live-coding runtime + pybind11 yse module (YSE_ENABLE_PYTHON)
Tests/                           # doctest suite (~7000 TEST_CASEs across ~318 .cpp files) — gated by YSE_BUILD_TESTS
  Android/                       # Gradle wrapper that packages libyse_tests.so into a NativeActivity APK
  support/                       # audio_helpers, null_device, alloc_probe, android_asset_bridge, fixtures
  TEST_PLAN.md                   # Historical 2.0 phased roadmap + how the suite runs today
Bench/                           # google-benchmark suite — gated by YSE_BUILD_BENCHMARKS (see Bench/README.md)
Demo.Windows.Native/             # 22 C++ console demos (Demo00–Demo21 + Test01_Pitch + combined Demo)
Yse.Windows.Native/              # Legacy Visual Studio project for the library (not used by the CMake build)
documentation/                   # Doxygen + Sphinx + Breathe (sphinx-book-theme); published to GitHub Pages
  source/intro/                  # install, hello_sound, mental_model, sessions_and_devices, threading
  source/tutorials/              # 16 tutorial pages (sounds, 3D, channels, reverb, synths, mixing, patcher, clocks/clips)
  source/patcher/                # Patcher guide (14 pages) + objects/ (per-category reference rendered from metadata)
  source/live_coding/            # Live-coding DSL page
  source/api/                    # Breathe-driven API reference (16 grouped pages + index)
  source/upgrading.rst           # 2.4 → 3.0 upgrade guide
  source/_data/                  # Inputs to the Sphinx patcher-reference hook: patcher_objects.json + patcher_notes/<slug>.rst
  source/_templates/             # Jinja templates rendered by the pre-build hook in conf.py
docs/                            # project_vision.md, design records (design/), release notes (release-notes/; its linux-runtime-deps.md heads every release's notes, #1412)
content/                         # Instrument content pack: committed CC0 seed + fetched assets (pack-manifest.cmake)
cmake/                           # YseContentPack.cmake, YsePython.cmake, YseRtMidi.cmake, YseRtMidiLocal.map (libyse.so version script, #1420), demo_main.cpp.in
tools/ci-linux/                  # Docker images for local Linux CI reproduction (Dockerfile, .audio, .sanitizers, .mingw: the mingw-w64 syntax check behind `yse.py mingw-check`, #1452); check_glibc_baseline.sh, check_linux_needed.sh, smoke_load_libyse.py (release gates); check_rtmidi_local.sh (release gate and the `yse_rtmidi_local` ctest, #1420); mingw_syntax_check.py (windows-headers.yml, #1389)
tools/check_sfz/                 # check_sfz — loads and plays every .sfz in a folder and reports dropped regions, skipped opcodes, silent or clipping notes (#1475; content/README.md)
tools/render_voice/              # render_voice — plays a fixed phrase on each preset of a synth voice type and writes WAV files (#1586)
tools/dump_patcher_metadata/     # dump_patcher_meta — emits the patcher_objects.json snapshot used by the docs hook
tools/lsan/                      # LeakSanitizer suppressions for the embedded CPython interpreter
tools/tsan/                      # ThreadSanitizer suppressions for the uninstrumented host audio libs (local tests-tsan-local/-host, #1219)
TestResources/                   # Audio files used by demos (drone.ogg, kick.ogg, demo.mid, …)
dependencies/                    # Vendored, read-only: doctest/, portaudio/, rtmidi/, libsndfile{,64}/ (legacy VS build)
logo/                            # SVG artwork (yse-logo.svg, yse-icon.svg)
dist/                            # Release archives written by yse.py package (gitignored)
CMakeLists.txt                   # Root build
CMakePresets.json                # Named configure/build/test presets (see Build System)
yse.py                           # Python CLI wrapper over cmake --preset / ctest --preset
.clang-tidy                      # Opt-in baseline; analyze-before-commit workflow via yse.py analyze
.clang-format                    # Repo style: 2-space indent, K&R/attach braces, 100-col (used by yse.py format)
sonar-project.properties         # SonarCloud analysis configuration
.github/workflows/               # build, windows, windows-headers, format, release, benchmark, documentation (see CI / Distribution)
.github/actions/                 # ccache-restore, ccache-save: the compile cache build.yml's PR jobs share (#1271)
`

The old .NET/Xamarin wrappers, the WPF demo, the UWP build, and the JUCE backend have all been removed.

---

## Build System

### Recommended entry point: `CMakePresets.json` + `yse.py`

`CMakePresets.json` at the repo root defines every named build configuration. IDEs with CMake Tools support (VS Code, CLion, Visual Studio) auto-discover the presets. `yse.py` wraps them for terminal use:

| Configure preset | Binary dir | Purpose |
|--------|-----------|---------|
| `debug` | `build-debug/` | Library + demos, no tests |
| `release` | `build/` | Optimized release |
| `tests-debug` | `build-tests/` | Debug + `YSE_BUILD_TESTS=ON` |
| `debug-python` / `release-python` | `build-debug-python/` / `build-python/` | `debug` / `release` + `YSE_ENABLE_PYTHON=ON` (desktop only) |
| `tests-debug-python` | `build-tests-python/` | `tests-debug` + `YSE_ENABLE_PYTHON=ON` — runs the embedded-interpreter suite |
| `tests-debug-python-asan` | `build-tests-python-asan/` | Python tests under clang ASan/LSan (its test preset runs label `python`) |
| `tests-asan` | `build-tests-asan/` | clang ASan (Linux); its test preset runs `yse_tests_patcher`, `yse_tests_sendstress`, `yse_tests_samplestream` and `yse_tests_patchervoicesynth` |
| `tests-asan-windows` | `build-tests-asan-windows/` | clang ASan on Windows (adds `-fsized-deallocation`) |
| `tests-tsan` | `build-tests-tsan/` | clang TSan (Linux/clang); its test preset skips `yse_unit_tests` + `yse_tests_contentpack`, the `tests-tsan-full` test preset runs everything |
| `bench` | `build-bench/` | Release + `YSE_BUILD_BENCHMARKS=ON` |
| `coverage` | `build-coverage/` | Linux only — gcc/clang `--coverage` instrumentation |
| `coverage-windows` | `build-coverage/` | Windows/Clang only — LLVM source-based coverage |

Every configure preset has a matching build preset; test presets exist for the `tests-*` and `coverage*` configurations, plus `tests-tsan-full` and two local-only variants of the `tests-tsan` gate that CI never runs (#1219). Both load `tools/tsan/host-audio.supp` for the uninstrumented libasound, libpipewire and libspa. `tests-tsan-local` (the `yse.py test --sanitizer tsan` default) also hides the host audio server, so a desktop matches CI's device-less runners. `tests-tsan-host` (`--host-audio`) keeps the server and drives a real stream.

```sh
python yse.py build                # cmake --preset debug + build
python yse.py build --release      # release variant
python yse.py build --python       # debug variant with embedded-Python live-coding (YSE_ENABLE_PYTHON=ON, desktop only)
python yse.py build --content-pack  # also fetch the optional SFZ/wavetable content pack (YSE_FETCH_CONTENT_PACK=ON);
                                   # --install-content-pack also installs it (YSE_INSTALL_CONTENT_PACK=ON)
python yse.py test                 # tests-debug preset + ctest (includes the integration suite)
python yse.py test --python        # tests-debug-python preset — also runs the embedded-interpreter suite
python yse.py test --sanitizer asan  # tests-asan (Linux) / tests-asan-windows preset + ctest
python yse.py test --sanitizer tsan  # tests-tsan build, tests-tsan-local ctest: host audio hidden like CI (Linux/clang only)
python yse.py bench                # bench preset + run yse_benchmarks; --filter <regex>, --json
python yse.py coverage             # coverage preset + report (gcovr → coverage.xml on Linux,
                                   # llvm-profdata+llvm-cov → coverage-llvm.json on Windows)
python yse.py run [Demo]           # run a demo from build-debug/bin/ (default: Demo00)
python yse.py debug Demo00         # launch a demo under lldb
python yse.py clean [--yes]        # remove all build dirs + coverage artefacts
python yse.py analyze [path]       # clang-tidy via compile_commands.json (sonar-scanner fallback)
python yse.py format               # clang-format -i over YseEngine/ and Tests/
python yse.py check --suites dsp  # format check + tests-debug build + clang-tidy on the changed files + named suites; prints only failures (#1739)
python yse.py mingw-check          # windows-headers.yml's mingw-w64 syntax check, in tools/ci-linux/Dockerfile.mingw (--native: on the host)
python yse.py package              # release archive in dist/ (consumed by CI); --platform, --android-libs, --strip-tool
python yse.py release patch --bump-only  # bump VERSION + commit on release/vX.Y.Z-prep; `release --tag <commit>` tags + pushes; --dry-run
python yse.py dump-patcher-meta    # regenerate documentation/source/_data/patcher_objects.json
python yse.py check-sfz <folder>   # check_sfz (Release, build-tools-release/): dropped regions, skipped opcodes, silent or clipping notes per .sfz (#1475)
python yse.py render-voice <type> <folder>   # render_voice (Release, build-tools-release/): WAV files of a synth voice type; --set name=value, --rate (#1586)
python yse.py docs                 # Doxygen + Sphinx -W in documentation/, the CI docs job locally (#1201)
```

Direct `cmake -B build ...` invocations remain fully valid — the presets are additive.

### CMake options

| Option | Default | Description |
|--------|---------|-------------|
| `YSE_BUILD_TESTS` | OFF | Build the `Tests/` doctest suite; adds `yse_tests` target and enables CTest |
| `YSE_BUILD_BENCHMARKS` | OFF | Build the `Bench/` google-benchmark suite (fetched via FetchContent, pinned tag) |
| `YSE_BUILD_C_API` | **ON** | Fold the `extern "C"` ABI bridge (yse_*) into `libyse` so language bindings (Dart FFI, Python ctypes, …) can consume the DLL without C++ ABI compatibility |
| `YSE_BUILD_TOOLS` | OFF | Build developer tools under `tools/` (`dump_patcher_meta`, `check_sfz`, `render_voice`). Enabled automatically by `python yse.py dump-patcher-meta`, `check-sfz` and `render-voice` |
| `YSE_ENABLE_MIDI_DEVICE` | ON on desktop, OFF on Android | RtMidi-backed MIDI device backend. OFF compiles MIDI device source files out and skips the RtMidi configure-time dependency |
| `YSE_STATIC_RTMIDI` | ON (Linux, Windows) | Fetch RtMidi 6.0.0 and link it statically into `libyse.so` / `libyse.dll` (`cmake/YseRtMidi.cmake`), so the Linux release does not need a distro `librtmidi` soname (#1412) and every TU compiles against the `RtMidi.h` of the RtMidi it links (#1418). OFF links the system `librtmidi` with the `RtMidi.h` its pkg-config file points at |
| `YSE_ENABLE_LTO` | OFF | Link-time optimization for Release builds |
| `YSE_NATIVE_ARCH` | OFF | `-march=native` (local dev only — not distributable) |
| `YSE_ENABLE_COVERAGE` | OFF | gcov/gcovr coverage; forces `YSE_BUILD_TESTS=ON`; Linux only (GCC/Clang) |
| `YSE_LLVM_COVERAGE` | OFF | LLVM source-based coverage (`-fprofile-instr-generate`); Clang only — mutually exclusive with `YSE_ENABLE_COVERAGE` |
| `YSE_ENABLE_PYTHON` | OFF | Embed a CPython interpreter for the live-coding DSL (desktop only; fatal error on Android). OFF is byte-for-byte equivalent to a build without the option. See **Python embedding** below |
| `YSE_FETCH_CONTENT_PACK` / `YSE_INSTALL_CONTENT_PACK` | OFF | Download (what `YSE_CONTENT_PACK_SELECT` names) / install the optional instrument content pack (`cmake/YseContentPack.cmake`, `content/pack-manifest.cmake`) — see [README.md](README.md#content-pack-optional-instrument-assets) |

`CMAKE_EXPORT_COMPILE_COMMANDS=ON` is set unconditionally so `compile_commands.json` is always generated for clangd and SonarCloud.

### Python embedding (`YSE_ENABLE_PYTHON`)

Optional embedded CPython for the live-coding DSL (epic [#119](https://github.com/yvanvds/yse-soundengine/issues/119); this infrastructure is issue [#124](https://github.com/yvanvds/yse-soundengine/issues/124)). **Desktop only** — enabling it on Android is a configure-time `FATAL_ERROR`. **OFF by default**, and when OFF no Python headers, symbols, or runtime cost enter the build.

- **Build.** `cmake/YsePython.cmake` finds a system libpython (≥ 3.10, `Development.Embed`; on MSYS2 Clang64 the toolchain's own) and fetches pybind11 v2.13.6. Linkage and interpreter version follow the host.
- **Runtime.** `INTERNAL::ScriptRuntime` (`YseEngine/python/`) boots an isolated interpreter (no site-packages, no environment, no signal handlers) after the device opens and finalizes it in `system::close`. A dedicated script thread holds the GIL and exchanges eval requests/results with the engine over two lock-free SPSC queues; the `yse` module (`python/yse_module.cpp`) routes `send`/`on`/`schedule`/… through the global named bus. The TU must define `PYBIND11_SIMPLE_GIL_MANAGEMENT`.
- **Design record:** [docs/design/python_embedding.md](docs/design/python_embedding.md) (sourcing, isolation, lifecycle/threading, pybind11 module).
- **CI and presets.** Three presets enable it (`debug-python`, `release-python`, `tests-debug-python`, plus the `tests-debug-python-asan` variant), and `build.yml`'s `build-python` job builds `tests-debug-python` and `tests-debug-python-asan` on Linux/clang and runs `ctest -L python` (the `yse_tests_python` entry, registered only when the option is ON). The ASan leg filters CPython's own interpreter-lifetime state through `tools/lsan/python.supp`. The 50× init/finalize leak case is meaningful only in that isolated process (the suite owns the interpreter).

**Compiler flags (GCC/Clang):** `-Wall -Wextra -Wpedantic`, plus `-O3 -fno-math-errno` (Release). `-ffast-math` is **deliberately not used** — it breaks IEEE 754 semantics in ways that produce subtle DSP bugs (NaN propagation, denormal flushing). Linux/macOS builds use `CXX_VISIBILITY_PRESET hidden` + per-symbol `API` annotations — issue [#34](https://github.com/yvanvds/yse-soundengine/issues/34) was closed in commit `e080c16`.

### Platform dependencies

**MSYS2/Clang64 (Windows):**

```
pacman -S mingw-w64-clang-x86_64-portaudio \
          mingw-w64-clang-x86_64-libsndfile \
          git
```

On Windows, RtMidi 6.0.0 is fetched (hence `git`) and linked statically into `libyse.dll` with its WinMM backend (`YSE_STATIC_RTMIDI`, #1418); the release archive bundles no `librtmidi` DLL. `-DYSE_STATIC_RTMIDI=OFF` links MSYS2's `mingw-w64-clang-x86_64-rtmidi` instead.

**Debian/Ubuntu (Linux):**

```
sudo apt install cmake ninja-build clang \
                 libportaudio-dev libsndfile1-dev libasound2-dev libjack-jackd2-dev
```

On Linux, RtMidi 6.0.0 is fetched at configure time and linked statically (`YSE_STATIC_RTMIDI`, `cmake/YseRtMidi.cmake`, #1412); ALSA headers are required, JACK headers optional. `-DYSE_STATIC_RTMIDI=OFF` links the system `librtmidi` (`librtmidi-dev`) instead.

For `YSE_ENABLE_PYTHON=ON` add the Python embedding headers + libpython:
`mingw-w64-clang-x86_64-python` (MSYS2 Clang64) or `python3-dev` (Debian/Ubuntu).

**Android (NDK):** No pkg-config in the sysroot. libsndfile is fetched from source (1.2.2, WAV-only, no external codec libs), Oboe is fetched at tag 1.9.3, RtMidi is not used. Link options include `-Wl,-z,max-page-size=16384` for Android 15+ 16 KB page-size compatibility (Play Store requirement, Nov 2025+).

---

## CI / Distribution

Seven GitHub Actions workflows under `.github/workflows/`. PR-event runs whose head is `dev` or `master` (release/sync PRs) are skipped where the push already ran the same SHAs.

The `build.yml` jobs PRs wait on (`build-gcc`, `build-sanitizers`, `build-python` and the x86_64 leg of `build-android`) use ccache through the `ccache-restore` and `ccache-save` actions (#1271). It is enabled with the `CMAKE_<LANG>_COMPILER_LAUNCHER` environment variables, so the presets don't mention it. Each job and leg has its own cache, keyed on the compiler's `--version`. Pushes to `dev` save, and PRs restore from their base branch. `forced-rate` builds the same as `build-gcc`, so it reads that job's cache and saves none (#1624). `ccache -s` at the end of each job shows the hit rate. `build` (Sonar build-wrapper plus `--coverage`), arm64-v8a and `windows.yml` are not cached, because none of them affects a PR into `dev`.

| Workflow | Triggers | What it does |
|----------|----------|--------------|
| `build.yml` | push (master/dev), PR | `build` (pushes only, #1269): Linux Debug + `YSE_ENABLE_COVERAGE=ON`, one ctest pass at the native rate without `yse_tests_dsp` (`yse_unit_tests` runs the same cases, #1624), gcovr, SonarCloud scan (`yvanvds_yse-soundengine`, skipped on master). `forced-rate` (same events, beside `build`): `tests-debug` under GCC without coverage, the full ctest set at a forced 44.1 kHz. So Sonar findings and sample-rate bugs surface on `dev`, not on the PR. Reproduce the forced-rate pass locally with `YSE_TEST_FORCED_RATE=44100 python yse.py test`. `build-gcc`: `tests-debug` under GCC, one full ctest pass, on feature-branch PRs and pushes to dev. `android-gate` + `build-android`: NDK cross-compile of `libyse.so` + `libyse_tests.so` (both ABIs on push/PR to master, x86_64 only on path-matched PRs to dev, #630). `build-python`: `tests-debug-python` and `tests-debug-python-asan` on Linux/clang, `ctest -L python`. `build-sanitizers`: ASan over the patcher suite (+ lifecycle/logsafety), TSan over every ctest entry bar `yse_unit_tests` and `yse_tests_contentpack` (#824), widened on a push to `dev` to the `tests-tsan-full` sweep |
| `windows.yml` | push to dev, manual, PRs that change the workflow file | `tests-debug` on MSYS2 Clang64 on a real Windows runner: the full ctest set through `python yse.py test` (#1266). Not on ordinary PRs, so it adds no time to them |
| `windows-headers.yml` | push to dev, PR | `tools/ci-linux/mingw_syntax_check.py` on a Linux runner (#1389): every `YseEngine/` and `Tests/` TU from a Linux configure's `compile_commands.json`, compiled with `clang++ --target=x86_64-w64-mingw32 -fsyntax-only` against Ubuntu's mingw-w64 headers and Win32-thread-model libstdc++. Catches Windows header and macro breakage (`<windows.h>`'s `RELATIVE`, `min`/`max`, ...) and `_WIN32`-only branches on the PR, a few minutes, no link. Not a substitute for `windows.yml`: MSYS2 clang64 uses libc++. Locally `python yse.py mingw-check` runs it in the `tools/ci-linux/Dockerfile.mingw` image (the job's Ubuntu release and packages, podman or docker), or on the host with `--native` (#1452) |
| `format.yml` | push (master/dev), PR | `clang-format --dry-run --Werror` over `YseEngine/` + `Tests/`, pinned to clang-format 22.1.4 |
| `release.yml` | tag `v*`, manual | Builds Linux x64 (on pinned `ubuntu-24.04`, RtMidi linked statically; fails if `libyse.so` needs glibc > 2.39 or a library outside `check_linux_needed.sh`'s soname list, or if its dynamic symbol table holds an RtMidi symbol (`check_rtmidi_local.sh`, #1420); `smoke-linux` then loads it with `smoke_load_libyse.py` in stock `ubuntu:24.04` and `ubuntu:26.04` containers that have only the documented packages, and gates publishing, #1412), Windows x64, and Android multi-ABI release archives (Android: stripped libs, plus a separate `-android-symbols` archive and the LGPL `libsndfile-*-src.tar.gz`) → `dist/` → uploaded as GH release assets |
| `benchmark.yml` | push (master/dev), PR to master, manual | Runs google-benchmark; results pushed to the `bench-history` orphan branch; PR comments on regressions |
| `documentation.yml` | push to dev/master, PR to dev (docs/engine paths), manual | Doxygen 1.17.0 (pinned) + Sphinx `-W`; GitHub Pages deploy on master only |

Headless audio coverage on GHA is **not** feasible — `snd-aloop`, `PulseAudio null sink`, and JACK-dummy all fail for kernel-module / capability reasons on the Azure-hosted runner kernel. The Linux Docker image at `tools/ci-linux/Dockerfile.audio` reproduces the headless JACK-dummy environment locally (requires `--cap-add IPC_LOCK --ulimit memlock=-1 --shm-size=512m`).

`sonar-project.properties` declares:
- `sonar.projectKey=yvanvds_yse-soundengine`, `sonar.organization=yvanvds`
- `sonar.sources=YseEngine`, `sonar.tests=Tests`
- Exclusions: `dependencies/**`, vendored `YseEngine/dsp/fm/msfa/**` and `YseEngine/utils/json.hpp`, all `build*/`, legacy native projects
- `sonar.cfamily.compile-commands=build/compile_commands.json`
- `sonar.coverageReportPaths=coverage.xml`

---

## Sound Engine Architecture (`YseEngine/`)

The engine is compiled as a **shared library** (`libyse.dll` / `libyse.so`). Two public entry points:

- `yse.hpp` — full C++ API, single header.
- `yse_c/yse_all.h` — flat `extern "C"` ABI for language bindings (Dart FFI, Python ctypes, …).

### Build target structure

- **`yse_objects`** — `OBJECT` library containing every engine source file plus (if `YSE_BUILD_C_API=ON`) the `yse_*` C bridge. Compiled with `YSE_DLL_BUILD` and `POSITION_INDEPENDENT_CODE ON` so the same objects can link into either a SHARED library or a static test binary. Hidden default ELF visibility; public symbols marked with the `API` macro from `headers/defines.hpp`.
- **`yse`** — `SHARED` library that consumes `yse_objects` via `PRIVATE` linkage. Propagates `YSE_DLL` to consumers via `INTERFACE`, which switches `API` to `__declspec(dllimport)` on Windows.

The test executable / shared-lib (on Android, a `.so` loaded by NativeActivity) links `yse_objects` directly, bypassing the DLL export boundary so white-box tests can reach internal symbols.

### Subsystem Map

```
Application
    │
    ├── YSE::System()          global lifecycle, device, config
    ├── YSE::Listener()        3D reference point (singleton)
    │
    ├── sound                  playback objects  ──→ channel (mixer tree)
    ├── reverb                 positional room effects
    ├── player                 polyphonic note sequencer
    ├── patcher                modular DSP graph (Max/MSP-style)
    ├── MIDI                   file + (optionally) device I/O
    └── synth                  polyphonic instrument host (sine / VA / SFZ sampler / DX7 FM voices,
                               per-note 3D handlers) ──→ sound ──→ channel
```

---

### 1. Sound Objects

**Files:** [sound/soundInterface.hpp](YseEngine/sound/soundInterface.hpp), [sound/soundImplementation.cpp](YseEngine/sound/soundImplementation.cpp), [sound/soundManager.cpp](YseEngine/sound/soundManager.cpp)

Each public `YSE::sound` wraps a private `SOUND::implementationObject`. State changes are posted as messages to the audio thread — they are never applied directly.

**Creation variants:**

```cpp
sound.create(fileName, channel, loop, volume, streaming);
sound.create(DSP::buffer, channel, loop, volume);
sound.create(MULTICHANNELBUFFER, channel, loop, volume);
sound.create(dspSourceObject, channel, volume);   // procedural source
sound.create(patcher, channel, volume);           // modular synthesis
```

**Implementation state machine:** `OBJECT_CONSTRUCTED → OBJECT_CREATED → OBJECT_SETTING_UP → OBJECT_SETUP → OBJECT_READY → OBJECT_RELEASE → OBJECT_DELETE_PENDING → OBJECT_DELETE` with a documented use-after-free fence around the `OBJECT_DELETE_PENDING` handshake (see soundManager.cpp comments). A sound that borrows its source (a caller-owned `DSP::buffer` / `MULTICHANNELBUFFER`, a `dspSourceObject`, or a post-DSP insert) gives it back in `~sound` through a lock-free `sourceAccess` CAS handshake in `removeInterface()`. The audio thread never waits, and the control thread yields only while one block is being read. So once `~sound` / `yse_sound_destroy` returns, the caller may free the source (#1337, #1340). A file or buffer sound destroyed while playing fades out over one block.

**Play intent states:** `SI_NONE / SI_PLAY / SI_STOP / SI_PAUSE / SI_TOGGLE / SI_RESTART`

**Per-sound properties:** position (Pos), size (rolloff distance), speed (negative → reverse playback), volume (with fade time), spread, relative, doppler, occlusion (0–1 gain duck: `finalGain *= 1 - occlusion`).

---

### 2. 3D Spatialization

**Files:** [listener.hpp](YseEngine/listener.hpp), [implementations/listenerImplementation.cpp](YseEngine/implementations/listenerImplementation.cpp)

`YSE::Listener()` is a singleton representing the listener's point of view. Per-frame pipeline for each active sound: inverse-distance attenuation, angle → stereo/surround pan, doppler shift from radial velocity, optional user-supplied occlusion callback → gain duck (`finalGain *= 1 - occlusion`).

**Occlusion hook:**

```cpp
system& occlusionCallback(float(*func)(const Pos& source, const Pos& listener));
```

The callback runs on the **control thread** (inside `System().update()`), once per occlusion-enabled sound per tick — never on the audio callback thread. The clamped result reaches the audio thread over the sound message queue, so a raycast may lock or allocate (#209). C ABI: `yse_system_set_occlusion_callback(sys, cb, user_data)` (#906), a static trampoline over an atomically swapped `(cb, user_data)` pair.

**Output channel configurations:** `CT_MONO CT_STEREO CT_QUAD CT_51 CT_51SIDE CT_61 CT_71 CT_CUSTOM`. The `.1` layouts follow the platform-standard channel order (`FL FR FC LFE …`) with the LFE at index 3; the LFE output is flagged and excluded from azimuth panning, so positional sounds are never panned into the subwoofer ([#203](https://github.com/yvanvds/yse-soundengine/issues/203)).

**Changing the layout (#1634):** the audio thread allocates nothing for it. `CHANNEL::Manager().setChannelConf()` makes an immutable `outputLayout` on the calling thread, has every channel, every sound, every synth (its bed, and the gains of each voice, #1646) and the global reverb prepare a second set of buffers for it (`prepareLayout`), and only then publishes it. The next audio callback starts with `changeChannelConf()`, which lets them all exchange the two sets (`takeLayout`), also when no sound is alive. `getLayout()` is the layout that was set last, `getRenderedLayout()` the one that the audio thread has taken; a channel or sound joins the mix only when it is sized for the latter. The audio thread never waits: while a next layout is being prepared it goes on with the one it has. A `setup()` job holds `layoutMutex` while it sizes its object, so that none is missed. A synth has its bed from the moment it is made, so `synth::create()` holds it too, and a sound can play one that is not set up yet.

---

### 3. Channel System (Hierarchical Mixer)

**Files:** [channel/channelInterface.hpp](YseEngine/channel/channelInterface.hpp), [channel/channelImplementation.cpp](YseEngine/channel/channelImplementation.cpp), [channel/channelManager.cpp](YseEngine/channel/channelManager.cpp)

Channels form a **tree** rooted at `MainMix`, with five pre-made leaves (`FX`, `Music`, `Ambient`, `Voice`, `GUI`) and arbitrary user-created children. Sounds can be reparented via `moveTo` at runtime. A channel that is destroyed passes its sounds and subchannels to its parent. The engine deletes it only once every sound and channel that was still on its way there has arrived, such as a sound that is still loading (#1652), and once every send that was still on its way to it has been read (#1657). `moveTo` refuses a loop on the calling thread: the manager keeps the tree of the host, `trySetHostParent()`, which is ahead of the one that the audio thread has. Each channel has its own message queue, so the audio thread can read moves in another order than they were made; it lets a move wait while the target is still below the channel (`goToNextParent()`, #1658). A channel or sound that plays also waits while its target is not in the mix yet, because the slow pool still prepares it or a channel above it (`isInMix()`, #1661). Sounds beyond a distance threshold are virtualized to save CPU.

Each channel also carries a pre-fader **insert** DSP chain (`setDSP`) and up to N **aux sends** to **return buses** (`makeReturn` / `send` / `setSendLevel` / `clearSend`), plus pre/post-fader peak metering (linear + dBFS, combined and per-output). See the signal-path diagram below for how inserts and sends sit in the mix. Send levels are ramped internally, so they are click-free to set every control tick.

**Render path — task graph (epic #856).** `deviceManager::renderOneBlock()` calls `CHANNEL::Manager().render(master)`, which runs one block of a task graph on [internal/renderScheduler.h](YseEngine/internal/renderScheduler.h). Each channel is up to `CHANNEL::MAX_SLICES` (16) `voiceSlice` leaves plus a `mixTask`; a return waits for every source and every lower-generation return, and the master's `mixTask` is the root. The graph is rebuilt in place on the audio thread only when the tree, the returns or a channel's slice count change (#859). Sounds are spread over slices by count, then by measured cost (#860, #861), and by count alone in an offline render, so that it is repeatable (#1678). For the same reason tasks that touch a shared `DSP::sampleBuffer` or a named store of several patches (`PATCHER::storeUsers`, #1689), or hand a patcher's job to the background pool, take turns there: `renderScheduler::awaitTurn()` waits until every task before it in graph order is done (#1686). On a device it returns at once. A `~sfplay` does not wait to see whether its cue list changes: it goes by `fileStreamCues::versionBeforeBlock()` (#1695). A block whose work outside its critical path could save the audio thread less than opening it measurably costs is rendered by the audio thread alone (serial gating, #861, #1399).

**Mixer bus order (behaviour change in #859).** A channel's mix task sums its voice slices and children *first*, then runs its insert chain, reverb, meters, send taps and fader; before #859 a bus insert processed only the bus's own sounds. Sends write into per-slot `tap` buffers that the return gathers in a fixed order, so the mix is bit-identical for any worker count (`rendergolden` suite). Full as-built description: [render_scheduler.md](docs/design/render_scheduler.md#as-built-render-path-voice-slices-cost-tracking-workers).

---

### 4. Reverb System

**Files:** [reverb/reverbInterface.hpp](YseEngine/reverb/reverbInterface.hpp), [reverb/reverbImplementation.cpp](YseEngine/reverb/reverbImplementation.cpp), [reverb/reverbManager.cpp](YseEngine/reverb/reverbManager.cpp), [internal/reverbDSP.cpp](YseEngine/internal/reverbDSP.cpp), [internal/underWaterEffect.cpp](YseEngine/internal/underWaterEffect.cpp)

One Freeverb-derived reverb processor; multiple `YSE::reverb` objects each represent a positioned zone. The engine blends them by proximity to the listener. A global reverb is available via `System().getGlobalReverb()`. It sits on no channel until `channel::attachReverb()` / `yse_channel_attach_reverb()` puts it on one. It then processes that channel's summed bus after the inserts and before the fader, and it detaches again when that channel is released or the session closes (#1341, #1343). Its delay lines depend on the sample rate: `REVERB::Manager().prepareSampleRate()` sizes them once the rate is settled and before anything renders, in the backend between opening and starting the stream, or in `initOffline()` (#1648).

**Reverb properties:** position, size, rollOff, roomSize, damping, dryWetBalance, modulation.
**Built-in presets:** `REVERB_OFF, GENERIC, PADDED, ROOM, BATHROOM, STONEROOM, LARGEROOM, HALL, CAVE, SEWERPIPE, UNDERWATER`

The underwater treatment is an ordinary insert module (`dsp/modules/underWater.hpp`, issue #327). `system::underWaterFX(channel)` binds the engine's default instance to a channel's insert slot through the normal `setDSP` path, and `setUnderWaterDepth(...)` drives it at control rate (listener depth below the water plane) alongside a matching `REVERB_UNDERWATER` zone; user code can instantiate and drive the module directly instead.

---

### 5. DSP System

**Files:** [dsp/dspObject.hpp](YseEngine/dsp/dspObject.hpp), [dsp/buffer.hpp](YseEngine/dsp/buffer.hpp), [dsp/fileBuffer.hpp](YseEngine/dsp/fileBuffer.hpp), `dsp/modules/`

```cpp
class dspObject {          // filter / effect in a chain
  virtual void process(MULTICHANNELBUFFER&) = 0;
  void link(dspObject& next);   // splice `next` in after this node
  void unlink();                // clear the forward edge (#391) — lets a chain be reordered in place
  dspObject& bypass(Bool); dspObject& impact(Flt);
  dspObject& lfoType(LFO_TYPE); dspObject& lfoFrequency(Flt);
};

class dspSourceObject {    // audio generator (replaces file)
  virtual void process(SOUND_STATUS& intent) = 0;
  virtual void frequency(float value) = 0;
};
```

`DSP::buffer` — single-channel float buffer with arithmetic operators.
`MULTICHANNELBUFFER` — `std::vector<DSP::buffer>`; supports mono-to-surround spreading.

| Category | Modules |
|----------|---------|
| Oscillators | sine, cosine, saw, noise, VCF, wavetable; `dsp/generators/wavetableOscillator` on a `wavetableSet` (#1597: up to 256 frames, each in 11 versions an octave of partials apart, made by FFT off the audio thread; from a WAV or FLAC file, memory or a formula; morphing, four warps, and a set that is replaced through an `objectHandoff` with a fade; `~wavetable`); `dsp/generators/clockFollower` (a 0..1 beat ramp at a tempo set by number, taps, a click track or MIDI beat clock — least-squares tick tempo, phase locked by absorbing the error over the next tick or beat — with a MIDI clock out; `~sync`, #1131, whose `rtport` drains a `MIDI::inHub` subscription in `CALC()` like the `.rtin` family); `dsp/generators/beatSpan` (#1278: one block's per-sample beats on a domain clock from its per-block reading — the clock advances before the render, so a reading is the block's end and the block starts where the last reading ended; `DSP::phasor` follows it with a period in beats, unlocked or locked, and `clockFollower` has a clock mode on it; the patcher side is `patcher/time/signalClock`, which binds a clock name through `clockBridge` in `SetParent` and reads it wait-free in `CALC()` for `~phasor`'s `periodbeats`/`lock`/`transport` and `~sync`'s `transport`) |
| Filters | lowPass, highPass, bandPass, biQuad, sampleHold, sweep, phaser, ladderFilter (Moog-style ZDF ladder), raw filters; `dsp/filters/analogFilter` (#1590: a transistor ladder, a diode ladder, a Sallen-Key and a state variable filter with drive; zero-delay feedback, each step costs the same, twice the sample rate inside by default; `~vafilter`) |
| Envelopes | envelope, ADSRenvelope, ramp; `dsp/generators/lineSegments` (sample-accurate straight segment lists with stop/pause/resume, a busy signal and a finished flag over preallocated storage; `~line`, #1042) and `curveSegments` (`~curve`) |
| Modulators | LFO, delay, basicDelay, highpassDelay, lowpassDelay; `dsp/delay/pitchShifter` (#1153: `~pitchshift`, a granular dual delay line whose grains start at a correlation-aligned offset (BASIC / GOOD, latency ceil(|1 - r| G/2) + 2 + G/8, or constant), or an stft frame loop + `spectralPitchShift` (BETTER / BEST, latency = frame size); every engine preallocated, the ratio settable per block); `dsp/delay/retune` (#1154: `~retune`, a `pitchTracker` + a `pitchShifter` fed a per-sample cents buffer, corrected toward the nearest enabled degree of a `DSP::tuning` — a plain-value scale in cents on a base note with an enabled bitmask, settable from a `YSE::scale`; the wrapper hands tuning edits to the audio thread through a triple buffer) |
| Physical models | `dsp/physical/` — `stringModel` (#1594: a waveguide string, one line or two for the polarizations; the stretched tuning and the fractional delay are in the same two allpass filters; `~string`, `stringVoice`), `modalResonator` (#1595: up to 64 decaying rotations over tables of modes from the literature, 16 at a time so that the compiler vectorizes them; struck, or driven by a signal as a body; `~modal`, `modalVoice`), `reedModel` (#1596: a clarinet, a tube with a reed that has no mass and a bell; it runs at twice the sample rate below 80 kHz; `~reed`, `reedVoice`) |
| Drums | `dsp/drums/` — `kickDrum`, `snareDrum`, `tomDrum`, `hiHat`, `handClap` on the base `drum` (#1599): `trigger(velocity)`, `choke()`, `process()`, `isActive()`, and settings by function or by number with name, range and unit. A new hit or a choke renders the last 6 ms of the old one into a tail that fades out, so a drum needs the state of one hit only. `~kick`, `~snare`, `~tom`, `~hat`, `~clap` share `dDrumBase` |
| Oversampling | `dsp/oversampling/oversampler` (#1587: up to 2, 4 or 8 times the sample rate and back, for a nonlinear stage in between; linear-phase half-band FIR stages, latency 27, 31 or 32 samples; for C++ code only, no patcher object) |
| Waveshaping | `dsp/operators/saturator` (#1589: soft, hard, asymmetric and fold, with drive and bias; the average of the curve between two samples, at twice the sample rate by default, with an FIR filter in front that makes the latency a whole number and the response flat; `~saturate`); `overdrive` and `fold` (`~overdrive`, `~pong`) work sample by sample and alias |
| Math | clip, sqrt, rSqrt, wrap, midiToFreq, freqToMidi, dbToRms, rmsToDb |
| Spectral | Hilbert transformer, ring modulator |
| Granular | `granulator` (an effect on the input); `dsp/sampling/grainPlayer` (#1601: a sample buffer as at most 64 grains from a fixed pool, each with the values it started with, started between samples; the level is divided by the root of the expected overlap; `~grains`, `granularVoice`) |
| FM | difference (FM pair); 6-operator DX7-class engine under `dsp/fm/` (`fmVoice`, `fmPatch`, `dx7Sysex`, MSFA core); `dsp/fm/fmMatrix` (#1602, shares nothing with it: six operators with a free 6 x 6 matrix, sample by sample, in order where there is no loop and with one sample of delay where there is; everything that moves goes in lines of 32 samples that count from the start of the note, so the block size makes no difference; the operators run at 1, 2 or 4 times the rate) |
| Mix / channel-strip | parametric EQ, compressor, saturation, chorus/flanger, plate reverb (Dattorro), feedback delay — N-channel `dspObject` modules for channel inserts and return buses |
| Fourier | fft.cpp + mayer.cpp (real-input FFT; the trig generator's work tables are per call, so transforms on two render threads do not race, #1160); `dsp/spectral/streamingFft` (`streamingFft` / `streamingInverseFft`, `~fft` / `~ifft`, #1160: frames on a `dsp/spectral/frameClock` — size, interval, offset — transformed at the exact sample they complete inside the block and put out one bin per sample over the next frame, with a sync ramp; the clock is the frame schedule `DSP::stft` / `~pfft` share); `dsp/spectral/stft` (#1041: `stft` = `stftAnalysis` + frame callback + `stftSynthesis` on one `frameClock`, frames handled at the sample they complete, latency = size; periodic `stftWindow`s; the overlap-add divided per sample by the overlapping analysis x synthesis window sum, so an unchanged spectrum is the input exactly; `stftFrame` is the per-bin run a frame callback and a `~pfft` pass both hand frame-domain classes); `dsp/spectral/frameDelta` (#1161: `frameDelta` / `frameAccumulate`, `~framedelta` / `~frameaccum`, the per-bin difference and running sum across frames, state at `firstBin + i` sized at construction; outside a `~pfft` a block is a frame); `dsp/spectral/frameAverage` (#1162: `frameAverage` / `frameSmooth`, `~frameaverage` / `~framesmooth`, the per-bin running average over the last frames and an average along each frame, `centred()` on whole frames (`~framesmooth` inside a `~pfft`, frame-wide, #1280) or trailing on runs that stream in (outside a `~pfft` a block, or a `frameSize` stream across blocks, is a frame)); `dsp/spectral/frameList` (#1163: `frameSource` / `frameSnapshot`, `~frame` / `~framesnap`, a stored frame put out bin by bin (fill value, offsets that build a frame from pieces, mirror above Nyquist) and the last whole frame of a stream kept as values; `~framesnap` sends a report from the #1037 flush as lists an AtomList holds, each after its first bin, which `~frame`'s right inlet takes to rebuild a large frame; `~frame` hands lists to the audio thread through a triple buffer taken at pass 0); `dsp/spectral/spectralPitchShift` (#1164: `spectralPitchShift`, `~gizmo`, peak-moving pitch shift on whole frames: peaks found per frame, regions split at the quietest bin, true frequency from the phase deviation, each region moved to round(ratio * w + shift) and turned by an angle accumulated per peak (nearest peak of the frame before), out-of-range bins folded or clipped; `~gizmo` is frame-wide, a `spectralFrameStore` of 2 in / 2 out, the ratio read at pass 0); `dsp/spectral/spectralFreqShift` (#1165: `spectralFreqShift`, `~fbinshift`, every bin moved round(shift) bins and the frame turned by an angle advancing 2 pi shift hop / SAMPLERATE a frame, so fractional shifts sound right; frame-wide like `~gizmo`, the shift read at pass 0); `dsp/spectral/spectralBins.hpp` (internal: the lower-half range, fold-or-clip placement and mirrored write-out both shifters share) |
| Analysis | `dsp/analysis/` — level, edge, zero-crossing and loudness meters; `pitchTracker` (YIN fundamental frequency, peak amplitude and onsets over a preallocated history, own FFT for the difference function; `~fzero`, #1130, and the planned `~retune`, #1154) |

`dspObject` carries an N-channel processing contract (issue #158): `process(std::vector<DSP::buffer>&)` handles the full device layout, so inserts and return effects work at any output width. A `dspObject` has a single owner: `setDSP` on a second sound or channel moves it there.

An insert sets itself up in `dspObject::prepare(channels)`, never on the audio thread, so that its first `process()` allocates nothing (#1632). A sound and a channel each have an [internal/insertSlot.h](YseEngine/internal/insertSlot.h) `INTERNAL::insertSlot` with their chain and the number of channels it can get; whichever comes last prepares the chain. For a sound that number comes from its setup job, for a channel from the output layout. `setChannelConf` prepares the chains of all channels, and of the sounds that play a synth, before it publishes a new layout. [dsp/perChannel.hpp](YseEngine/dsp/perChannel.hpp) holds the state per channel: `reserve` in `prepare` never moves a state, so it can run while the audio thread plays the module.

The caller owns the insert and may destroy it once `setDSP` has taken it out, so its pointer never goes to the audio thread in a message (#1636). The audio thread reads the chain from the `insertSlot` for each block, between two steps of a counter, and `attach()` waits for the end of a block that is inside the old chain. The audio thread never waits. A chain in an empty slot starts at the next `sync()`, with the other changes; to replace or detach one takes effect at once. `~dspObject` empties the slot it is in.

[dsp/smoother.hpp](YseEngine/dsp/smoother.hpp) holds the shared one-pole smoother primitives (#614): a sample-rate-aware coefficient (`1 - exp(-1/(τ·fs))`, computed off the audio thread or at block rate) paired with an allocation-free per-sample `onePoleSmooth` step, so parameter smoothing behaves the same at every sample rate. The engine default sample rate is 48 kHz.

---

### 6. Audio Device Layer

**Files:** [device/deviceInterface.hpp](YseEngine/device/deviceInterface.hpp), [device/portaudioDeviceManager.cpp](YseEngine/device/portaudioDeviceManager.cpp), [device/oboeImplementation.cpp](YseEngine/device/oboeImplementation.cpp), [device/androidDeviceManager.cpp](YseEngine/device/androidDeviceManager.cpp)

Abstracts the OS audio API behind a single interface.

- **Desktop:** PortAudio handles Windows (WASAPI/DirectSound/WDM — ASIO is not available with the MSYS2 package; see [issue #38](https://github.com/yvanvds/yse-soundengine/issues/38)) and Linux (ALSA/JACK).
- **Android:** Oboe 1.9.3 negotiates AAudio on API 26+ (our minSdk) and falls back to OpenSL ES on rare devices where AAudio is unavailable. `androidDeviceManager.cpp` is the platform-specific entry point.

`system::refreshDevices()` enumerates devices without opening a stream — before `init()`, on an `initOffline()` session, or while a device plays — and restarts PortAudio to pick up hot-plugged devices when no stream is open. A refresh replaces the device list, so hosts look devices up again by name and host (#1026).

The engine monitors for missed callbacks and can auto-reconnect on device dropout (`system::autoReconnect(bool, int delayMs[, bool fallbackToDefault, int maxAttempts])`; a newly started stream gets a half-second start-up grace, #681). A reconnect reopens the last opened device by name and host, falls back to the default device only on request, and reports its outcome through `reconnectState()`, `reconnectCount()` and `getActiveDevice()` / `getActiveHost()` (#1027). The PortAudio callback copies only the channels both the speaker layout and the stream have and writes silence to the rest, including when no sound is playing (#1028, #1029). `cpuLoad()` is measured from the audio callback itself (#82).

---

### 7. File Loading & Streaming

**Files:** [dsp/fileBuffer.hpp](YseEngine/dsp/fileBuffer.hpp), [internal/abstractSoundFile.cpp](YseEngine/internal/abstractSoundFile.cpp), [internal/lsfSoundfile.cpp](YseEngine/internal/lsfSoundfile.cpp)

- **Buffered (default):** file loaded fully into memory by a slow-pool worker; shared across all sounds using the same path; auto-released when unused.
- **Streaming:** per-sound disk read; for large files where memory is the constraint.
- Custom file-reader callbacks (e.g., network streams) via [internal/customFileReader.cpp](YseEngine/internal/customFileReader.cpp).

libsndfile is the only file backend (`LIBSOUNDFILE_BACKEND` is defined on every platform). On Android, libsndfile is FetchContent-built (WAV only, no external codec libs).
---

### 8. Patcher (Modular DSP Graph)

**Files:** [patcher/patcher.hpp](YseEngine/patcher/patcher.hpp) (public `YSE::patcher`), [patcher/patcherImplementation.cpp](YseEngine/patcher/patcherImplementation.cpp), [patcher/pObject.h](YseEngine/patcher/pObject.h) (object base + the host/audio-thread contract), [patcher/graphState.h](YseEngine/patcher/graphState.h), [patcher/pRegistry.cpp](YseEngine/patcher/pRegistry.cpp); objects live in `patcher/{dynamics,filters,generatorObjects,genericObjects,guiObjects,io,math,midi,time}/`.

A Max/MSP-style node graph for building synthesis and effect networks in code or from JSON. The registry holds **524 objects** (the maintained count is at the top of [documentation/source/patcher/index.rst](documentation/source/patcher/index.rst)): control objects carry a `.` prefix (`.metro`, `.coll`, `.dict`), signal objects a `~` prefix (`~sine`, `~lp`, `~dac`), and `patcher` is a subpatcher.

```cpp
YSE::patcher patch;
patch.create(1);                                     // one main output
YSE::pHandle* osc = patch.CreateObject("~sine", "440");
YSE::pHandle* dac = patch.CreateObject("~dac");
patch.Connect(osc, 0, dac, 0);
std::string json = patch.DumpJSON();                 // serialize
patch.ParseJSON(json);                               // restore
```

**Per-object behaviour is not documented here.** Each object's constructor declares its description, category, inlet/outlet roles and parameter schema with the `ADD_DESCRIPTION` / `ADD_CATEGORY` / `INLET_DOC` / `OUTLET_DOC` / `PARAM_DOC` macros ([patcher/pObject.h](YseEngine/patcher/pObject.h)), and the `YSE::DSP` classes it runs with `ADD_DSP_CLASS` (#1174: the snapshot's `dsp_classes`, which links each object's entry to its C++ class and lists the objects under each class in the DSP classes guide, `api/dsp_classes.rst`; its examples are compiled and run by `Tests/dsp/test_dsp_class_guide.cpp`). `tools/dump_patcher_metadata` (`python yse.py dump-patcher-meta`) writes that metadata to [documentation/source/_data/patcher_objects.json](documentation/source/_data/patcher_objects.json), and a `conf.py` hook renders it into the per-category object reference under `documentation/source/patcher/objects/` (objects that need the MIDI device backend carry a `requires_midi_device` flag, #870; a last parameter declared with `PARAM_DOC_REST` takes every remaining word and is marked `variadic`, #1372). Since #997 `ADD_DESCRIPTION` is a short summary (1–3 sentences, ≤ 300 characters; it is also what `yse_patcher_get_type_description` and editor tooltips show). Long-form notes live in `documentation/source/_data/patcher_notes/<slug>.rst`, one file per category, each object's section opened by a `.. patcher-object:: <name>` marker (format: [patcher_notes/README.md](documentation/source/_data/patcher_notes/README.md)); the `conf.py` hook renders them under the summary and fails the `-W` build on unknown/duplicate/miscategorised objects or the word "Max". All 305 objects were rewritten to this scheme in #998 (#1002–#1012). [Tests/patcher/test_doc_coverage.cpp](Tests/patcher/test_doc_coverage.cpp) fails if a registered object lacks metadata, a `~` object names no DSP class without being on its list of graph objects, an object has a description over 300 characters, or names Max in its description or any pin/parameter doc (`DocRuleExempt()` is empty and must stay so); [Tests/patcher/test_c_api_metadata.cpp](Tests/patcher/test_c_api_metadata.cpp) asserts C API parity.

**Key mechanisms, in one line each** (design records in `docs/design/`, user-facing pages in [documentation/source/patcher/](documentation/source/patcher/)):

- **Wait-free edits** — structural edits build a new immutable `GraphState` and publish it with one atomic swap; retired graphs and objects are reclaimed on the background pool as soon as no block or control-side pin can still reach them, with no further edit and whether or not anything renders the patcher (epic #189, #1426, [patcher_graphstate.md](docs/design/patcher_graphstate.md)). A patcher a sound was the last to own is deleted there too, by its last pin if a send is still inside it, so the pool never waits for a send (#1513). Nor does it wait for a tick of a `.metro`, `.clocker` or `.preset`: `timerBridge` cancels the timer and the running tick holds a pin (#1525). A patcher that goes closes all its timers before anything is freed (#1526, #1531). Live `SetParams` is deferred or rebuilds the object ([patcher_live_params.md](docs/design/patcher_live_params.md)). What the host sends (`PassData`, numeric `SetParams`) goes through two queues: a block empties them while a renderer is in a run, and `patcherImplementation::Settle` does it on the sending thread otherwise, so a paused or unmounted patcher never fills them (#1573).
- **Signal loops** — `Connect` refuses a signal cord that would close a loop and logs it, so the signal graph is always loop-free; feedback goes through *link* cords (`ADD_OUT_LINK` / `REG_LINK_IN`, `~tapin` → `~tapout`), which carry no samples and are no dependency, read via `inlet::LinkedObject()` from `GraphState::inletLinkSources` (#1038, [messages.rst](documentation/source/patcher/messages.rst), [extending.rst](documentation/source/patcher/extending.rst)).
- **Named signal buses** — `~send` / `~receive` (`patcher/routing/`) carry samples over `DSP::signalBus` (`dsp/routing/signalBus.hpp`), a process-wide registry addressed by `ScopedAddress()`. Each sender keeps two blocks; a receiver hears a sender of its own patcher at its latest block and any other at exactly the previous one, by a block clock the engine advances in `deviceManager::renderOneBlock`. `BuildRenderOrder` adds *soft edges* (send before receive of its name, storage-ID order, cut where one would close a loop), and a `set` reaches the graph through `patcherImplementation::RequestSignalBusSync`, a background job that rebinds and rebuilds under `mtx` (#1136).
- **List objects** — `.unpack`, `.pack`, `.pak`, `.join`, `.unjoin`, `.iter`, `.listfunnel` and `.zl` (`patcher/genericObjects/`) work on the bounded `AtomList` (`patcher/pAtomList.h`). Messages that meet in one of them on two threads take turns (`patcher/textTurns.h`, #1708): the second one waits in one of 1024 places for the whole process, at most 256 for one object, and not in the object itself, so a synth voice's copy stays small, and what one list sends comes out together.
- **Text objects** — `.prepend`, `.append`, `.sprintf`, `.substitute`, `.combine`, `.tosymbol`, `.fromsymbol`, `.spell`, `.tolower`, `.toupper`, `.atoi` and `.itoa` (`patcher/genericObjects/`) make a text of what comes in and send it through `patcher/textSender.h` (#1710). They take turns as the list objects do, but also carry out what comes back from their own outlet, inside the send. The text of such a send is in one of 128 places for the whole process, so it does not overwrite the text that is still being sent. `.route` keeps nothing and takes no turns: it copies the rest it sends into a text of the process (`ProcessTexts`, `patcher/sendTexts.h`, #1721).
- **Dictionary and array objects** — `.dict.pack`, `.dict.unpack`, `.dict.iter`, `.dict.route`, `.dict.serialize`, `.dict.print`, `.array.iter`, `.array.foreach`, `.array.group` and `.array.routepass` take turns through `textTurns` too (#1712), so two threads that meet in one object both get what they asked for. Two objects that meet in a store with a name is another matter: see *Shared values*.
- **Other objects with a state** — `.if`, `.regexp`, `.match`, `.buddy`, `.cycle`, `.bucket`, `.funnel`, `.spray`, `.trigger`, `.uzi`, `.onebang`, `.decode`, `.next`, `.matrix`, `.router`, `.forward`, `.loadmess`, `.coll`, `.capture`, `.textfile`, `.value`, `.table`, `.funbuff`, and the `.dict` and `.array` objects that are not in the line above take turns at their inlets (`pObject::Turns()`, `patcher/objectTurns.h`, #1714). `inlet` hands a message to it before a handler runs, so the object itself needs no guard for its messages. A message from the same thread, back from an outlet, is carried out at once. Such an object sends a text from a `turnText`, a place in the process that is of that send alone, and never from a member.
- **Number objects** — the objects in `patcher/math/` that do sums, and the number boxes, dials, sliders and switches in `patcher/guiObjects/`, have no guard (#1716): a message sends the number that it brought, a stored operand is a `coldFloat` or `coldNumber` (`patcher/coldInt.h`) that belongs first to the event that stored it, and an object with a state changes it in one atomic step. A text of theirs is in a `sendTexts` of the process (`ProcessTexts`, `patcher/sendTexts.h`). Only `.vexpr`, which stores lists, takes turns.
- **Bus addressing** — every patcher has a name (`patcher::name()`); `.s`/`.r` and the named stores use `patcher.<name>.<slot>` on the global named bus, spelled only by `patcherImplementation::ScopedAddress()` (#893). Sounds, channels and synths use `sound.` / `channel.` / `synth.<name>.<prop>` ([named_bus_addressing.md](docs/design/named_bus_addressing.md)).
- **Parameters** — `.param` / `~param` (`patcher/genericObjects/gParam`, `dParam`, #1495) declare the values a host can list and set (`patcher::Parameters`, `GetParameterInfo`, `SetParameter`, `GetParameter`; C: `yse_patcher_get_parameter_*`, `yse_patcher_set_parameter`, #1481). The value is in a `parameterCell`, one per name, owned by the patcher (`parameters_`) and shared by the objects of that name; every way in only writes the cell, and each `.param` sends at the top of the next `Calculate` when the cell's write count is not the one it sent last. The cell holds the name's one place on the bus (`SyncParameterBus`, after the publish), and the first declaration in storage-ID order counts (`SyncParameters`, before it) ([patcher_voice.md](docs/design/patcher_voice.md) "Parameters").
- **Time** — `.metro`, `.delay`, `.qlist`, `.seq` (and, per block, `~phasor` and `~sync` through `PATCHER::signalClock`, #1278) bind to [domain clocks](#12b-domain-clocks) through `PATCHER::clockBridge` and to `timerThread` through `timerBridge`, both wait-free on the audio callback ([patcher_time.md](docs/design/patcher_time.md)). Of two messages, or a message and a wakeup, that meet on two threads, `.metro`, `.clocker`, `.tempo`, `.delay`, `.timepoint`, `.seq`, `.mtr` and `.qlist` lose none that starts, stops or drives them: the thread that has the guard does what the other came for (`patcher/time/askGuard.h`, #1700, #1701, #1702). Where every message counts, as in `.flush`, `.sustain`, `.poly`, `.borax`, `.midiflush`, `.midiparse`, `.mpeparse`, `~poly`, `.line`, `.thresh` and `.bondo`, the second one waits in a queue (`patcher/messageTurns.h`, #1702, #1704), in places that all objects of the process share (`patcher/waitingQueue.h`, #1713), and a note-off goes through even when that is full (`patcher/midi/noteTurns.h`; for a stream of bytes every note ends then, `patcher/midi/byteTurns.h`). A pitch plays with the velocity that its own thread sent in the same message event, not with that of another thread's note (`patcher/coldInt.h`, #1705), also when it waited and another thread carries it out (`waitingInts`, #1708). `.pack` and `.pak` send their list with the numbers of their own event in the same way (`coldRow`), and so do `.join`, `.sprintf`, `.combine`, `.prepend`, `.append`, `.substitute` and `.dict.pack` with what they make of the texts in their inlets (`patcher/coldText.h`, #1720). `.zl`, `.tosymbol` and `.fromsymbol` use the argument or separator of their own event when it is one number (#1737). `.bag` adds or removes a number by the flag of its own event (#1711), and the y of `.offer` is only for the x of its own event as long as that goes on, also in another thread (`patcher/coldOnce.h`, `patcher/openEvent.h`, #1709). The MIDI senders do the same with what their cold inlets hold, the channel of `.midiformat` and `.mpeformat` too, and send from the handler of the hot inlet, so a number goes out once (#1707). `.sxformat` does so for its placeholders, and the messages that `.rpnout`, `.nrpnout`, `.xctlout` and `.mpeconfig` send for one number stay together (`patcher/midi/controlTurns.h`, #1715). In an offline session `renderOffline()` runs the timers of `timerThread`, by the samples it rendered, and `.clocker`, `.timer` and `.borax` measure in that time (#1685).
- **File I/O** — `read`/`write` messages go through `patcher/io/fileScheduler.h` (fixed slot table, disk work on the background pool, completion delivered at the top of `Calculate`) ([patcher_file_io.md](docs/design/patcher_file_io.md)). `RequestTask` runs caller-supplied background work through the same slots (#1039). A host `pathResolver` (`patcher::SetPathResolver`, C: `yse_patcher_set_path_resolver` / `yse_patcher_resolve_reply`) places every file name a patch reads or writes, `~buffer`'s sound files included (`RequestPathTask`): the job posts the request on the background pool and parks its slot, a reply from any thread re-arms it, a refusal / timeout / destroyed patcher fails it (#1255). Without a resolver, `fileScheduler::ConfineUnresolvedWrite` refuses a write to a rooted name or one that climbs out of the working directory through `..`, for text writes (`WriteSlot`, #1315) and sound-file path tasks (`RunSlot`, `~sfrecord` / `~buffer` / `~polybuffer`, #1321) alike; reads stay permissive. A slot stays taken until a render delivers its result, so a message box can outrun the four: `OfferTask` / `OfferPathTask` report a full table (`FILE_REQUEST::FULL`) without counting it as dropped, and `patcher/io/fileBacklog.h` keeps what it turns away — `fileBacklog<Record>`, a bounded per-object queue allocated at construction that the object's block poll (`WantsBlockPoll`, `T_GUI`) drains in order — for `~buffer` (#1374), `~polybuffer`, `~waveform`, `~sfplay`, `~sflist` and `~playlist`; the other users (`~sfizz`, `~sfrecord`, `~sfinfo`, `~info`, `~stretch`, `~cycle`, `~oscbank`, `bufferBinding`) drop it through `SettleFileRequest`, and self-retrying housekeeping (stream releases, syncs, record writes) offers without counting. Every lost request is counted in `patcher::FileRequestsDropped` and logged through `fileLossNotice` (RtLog, one line per object per drain) (#1377).
- **Sample buffers** — `DSP::sampleBuffer` (`dsp/sampling/`) is a shared multichannel buffer in a process-wide, unscoped name registry (`DSP::sampleBufferRegistry`), shared by the host and every patcher; edits are copy-on-write on control/background threads, the audio thread reads through a per-reader hazard pointer (`sampleBufferReader::pin`), and retired storage is freed by the edit or by `system::update()`, never on the audio thread. `~buffer` turns every message into a `fileScheduler` task, run in order (#1039, [sample_buffers.md](docs/design/sample_buffers.md)). Objects name buffers, sets and cue lists through their patcher's `DSP::nameHolder` (`pObject::SharedNames()`), so `patcher::ReleaseSharedNames` (C: `yse_patcher_release_shared_names`) can free a closing patcher's names while it keeps the buffers (#1459). `sampleBuffer::info()` is the control-side snapshot of shape, rate and the last file's path, channels, loops and instrument data; `~info` reads it in a task that resolves the buffer by name (#1138). Audio-rate writers (`~poke`, `~peek`, `~record`) hold a `sampleBufferWriter`: the same hazard claim, writing the published block in place with relaxed atomic stores, which every overlapping read and control-side copy loads as relaxed atomics; an edit during writes wins (#1144). `set <name>` on the sampling family rebinds through `PATCHER::bufferBinding<Binding>` (`patcher/sampling/bufferBinding.h`): a `fileScheduler` task binds, a one-slot mailbox hands it to the pinning thread, a further task frees the old one (#1256; `~peek`, `~poke`, `~index`, `~table`, `~lookup`, `~wave`, `~2d.wave`, `~buffir`, `~record`, `~play`, `~groove`, `~phasegroove`). `~index` reads a buffer at signal-rate indexes through `DSP::sampleIndexReader` on a `sampleBufferReader` view, truncating and clamping each index (#1145). `~table` reads one as a table of values through `DSP::tableLookup` (interpolation, Max's extend rules, inmap/outscale, stepping and weighted random draws), its table-reading messages queued as commands for `CALC()` (#1148). `~lookup` uses a buffer span as a transfer function through `DSP::transferLookup`: -1 to 1 spread across frames offset to size (Max's "size minus offset" table), linearly interpolated, 0 beyond ±1, for waveshaping (#1147). `~wave` / `~2d.wave` read a `sampleRegion` (ms) as one cycle at a wrapping 0-1 phase through `DSP::waveReader`: seven interpolation modes (none, linear, cosine, cubic, Catmull-Rom, Hermite with tension/bias) whose neighbours wrap round the cycle, N outputs for N buffer channels, and rows crossfaded by a second 0-1 phase for the 2-D table (#1146). `~buffir` convolves a signal with up to 4096 taps of a buffer through `DSP::firFilter`: direct form over a preallocated, doubled input history, the taps copied out of the pinned view at the top of each block, `clear` a flag the next block acts on (#1149). `~stutter` records its input into a preallocated ring through `DSP::stutter` and, on a sample-accurate trigger edge or a bang, copies the latest fragment (at once or spread over blocks) for N phase-driven outputs, with seeded repeat/dropout/gain chances; its `setbuf` writes the fragment into a buffer through a `bufferBinding<sampleBufferWriter>` (#1150). `~record` records signals into a buffer through `DSP::bufferRecorder` on a pinned `sampleBufferWriter` view, between loop points that `DSP::sampleRegion` (`dsp/sampling/sampleRegion.hpp`, the shared ms-to-frames span and 0-1 sync phase for the looping players) turns into frames each block, with append, loop and a sync signal (#1143). `~play` plays a buffer through `DSP::bufferPlayer`: start/end/duration in ms (backward when the end comes first), pause/resume, loop with a crossfade across the jump (`DSP::loopCrossfade`, `dsp/sampling/loopCrossfade.hpp`), or the positions of a connected signal; reads go through `sampleView::cubic` (the `interpolate4` kernel), and the done bang is an armed outlet (#1140). `~groove` plays one at a signal-rate speed through `DSP::groovePlayer`, between `sampleRegion` loop points it jumps across (crossfaded) or swings over (pendulum), with a `sampleRegion::phase` sync outlet (#1141); `~phasegroove` drives the same class by a 0-1 ramp (`groovePlayer::phase`) instead of a speed, for tempo-locked loops (#1142); both players share their outputs and channel-mixing read through `DSP::playerOutputs` (`dsp/sampling/playerOutputs.hpp`). `~sfinfo` reports a sound file's header (channels, bits, rate, length, sample type, name) from a `RequestPathTask`, so the host's path resolver places the name; it has no DSP class (#1157). `~stretch` changes a buffer's length and pitch independently through `DSP::timeStretch` (`dsp/sampling/timeStretch`: an offline phase vocoder with identity phase locking on `stftAnalysis`/`stftSynthesis`, onsets copied at slope 1 and anchored at `r * t` in the rhythmic modes, the pitch by cubic resampling, optional correction through `DSP::retune`), run as a `fileScheduler` task that publishes with `sampleBuffer::setContents` (one change); cancel, progress and `readagain`'s copy live in a state shared with the task by id (#1152); `dictionary <name>` makes it a time map: the task finds the `.dict` with `FindNamedStore` (`patcher/namedStore.h`, a lookup that never creates), copies it out under its guard and hands the markers (source frame -> destination frame, a pitch per segment) to `timeStretch::markers`, whose segments the vocoder's time map and the resampling's pitch curve follow (#1285). `~waveform` is a waveform display's state, the host drawing: `DSP::waveformView` (`dsp/sampling/waveformView`) holds the display span, the selection, snapping and the mouse gestures (select, loop, move, draw), returning per call which outlets to send; drawing writes in place through a `sampleBufferWriter`, `crop`/`normalize`/`replacebuffercontents` are `fileScheduler` tasks, `name`/`set` rebind through `bufferBinding`; the GUI value carries the buffer id, and `sampleBuffer::peaks`/`peaksMs` give hosts min/max per pixel bucket (#1151). `~polybuffer` fills a numbered collection of named buffers through `DSP::sampleBufferSet` (`dsp/sampling/sampleBufferSet`: a set shared by name in its own weak registry, holding `name.1`, `name.2` ... acquired from `sampleBufferRegistry`, so players reach them by name; `append`, `appendEmpty`, `readFolder` in natural order, `writeToFolder`, `clear` empties before letting go); its messages are `fileScheduler` tasks in a preallocated record (queries answer from a reply area in it), `send` reuses `~buffer`'s parsing and edits (`patcher/sampling/bufferMessage`), and `embed` saves the file list as object state, restored by the object that created the set (#1139). `~sfplay` streams sound files from disk through `DSP::fileStreamPlayer` (`dsp/sampling/fileStreamPlayer`): each cue (1 the open file, 2+ from a `DSP::fileStreamCues` table, the object's own or an `~sflist`'s shared by name) is the engine's own streaming `INTERNAL::soundFile` (two `STREAM_BUFFERSIZE` buffers, the slow pool refilling one while the audio thread plays the other), opened and primed at its start off the audio thread (`abstractSoundFile::loadStream` / `region` / `prime`: a fill now wraps or ends at a region instead of the file's end, and `reset` returns to its start); a negative speed plays a `reversible` stream backward: the fill reads the frames before the position, the swap steps the front base down, the region wraps at its start, and a sign change turns the stream around its front buffer (`streamTurn`); preload's direction flag primes a cue from its end (#1288); the control side builds a set of streams and hands it over through one atomic slot, the retired set freed by a later task; the audio side plays, switches with the engine's 200-sample fades, follows the live rate, and runs `DSP::pitchShifter` per output for `pitchshift` / `timestretch`. Its messages are `fileScheduler` tasks finding the player by id; transport waits for them; a changed `~sflist` is re-synced from the next block; `embed` saves the open file and own cues (#1155). `~sfrecord` records signals to a sound file through `DSP::fileRecorder` (`dsp/sampling/fileRecorder`): the audio thread copies each block into a preallocated SPSC ring (frame counters plus a small queue of START/STOP marks; a full ring drops and counts frames, never waits), and `write()` on a background thread moves it to disk with libsndfile, quantizing/dithering integer samples itself, wrapping a `loop` recording in place (rotated by `sortloop` when it closes) and closing the file after a stop; `open`/`start` are `fileScheduler` path tasks (`PA_WRITE`) finding the recorder by id, and each block queues one write task while the ring holds something (#1156). `~playlist` is a list of sound files the host draws, played through `DSP::filePlaylist` (`dsp/sampling/filePlaylist`): each clip is a cue of a private `fileStreamPlayer` table under a stable cue number (so moving clips keeps their streams), its selection the cue's span and its own settings (`loop`, `speed`, pitch, `quality`; NaN follows the playlist) applied to the player while it plays; the control side hands the audio thread a copy of the list through one atomic slot (as the player's stream sets), a play waits until the player holds the clip's stream, a clip whose stream a new selection replaced plays again from its start, and `fileStreamPlayer::looped()` counts loops for `loopnotify`. Its edits are `fileScheduler` tasks finding the list by id, notifications and `getcontent` lines are armed messages, the GUI value is the list and the playhead, and the clips are saved as object state (#1158). `~sfizz` plays an SFZ instrument through `DSP::sfzSampler` (`dsp/sampling/sfzSampler`): the engine's own SFZ model (`dsp/sfzModel`) and `SYNTH::samplerVoice` voices, driven without a `YSE::synth` — the control side parses the file, decodes the samples into a `samplerInstrument` and clones a voice pool for it, handed to the audio side through one atomic slot (the retired pool freed by a later `collect`); the audio side allocates voices (free, else oldest released, else oldest), keeps the sustain pedal and pitch wheel, reads raw MIDI, pans each voice by its first region's `pan` into a stereo pair, smooths the volume, and retunes keys by `base`/`ref` and a Scala scale above `mid` through `samplerVoice::tune` (cents per note; `dspVoice::pitchWheel` sets the wheel). `read`, `readagain`, `voices` and `scalename` are `fileScheduler` tasks finding the sampler by id; keys and `midievent` cross threads through an `mpmcQueue` that waits for those tasks (#1159).
- **Audio I/O and the DSP switch** — `~dac` / `~adc` (and `~ezdac` / `~ezadc`, the same with an on/off GUI value) derive from `patcher/genericObjects/pAudioIO`: one atomic channel route per signal pin, from the arguments (none: one pin per patcher channel) or `set` / lists, read by `Calculate`'s ~dac mix and `ProcessAsInsert`'s ~adc feed. `start` / `stop` / a number flip `patcherImplementation::SetDspOn`, an atomic the audio thread reads once per block after the drains; while off, messages and polls still run, no signal object renders and the output is silence. No DSP class (graph I/O; #1043). `~dspstate` / `~dsptime` / `~dspstress` (`patcher/genericObjects/pDspStatus`) report it: `~dspstate` polls `DspOn` each block and reports the switch, `SAMPLERATE` and the block size on a change or a bang; `~dsptime` sends `patcherImplementation::DspTimeMs` (block lengths at the live rate, restarted at the off-to-on transition); `~dspstress` averages `RenderLoad` (the whole `Calculate` timed with two `steady_clock` reads, only while `GraphState::measureLoad` says the patch holds one) over an interval and sends it on change. No DSP class (engine queries; #1172).
- **Load/teardown and subpatchers** — `Loadbang` runs after `ParseJSON` publishes, `Teardown` before `Clear()`/`DeleteObject`; subpatchers are flat storage with a `Container()` annotation, and `~inlet`/`~outlet` forward buffer pointers ([patcher_lifecycle_subpatchers.md](docs/design/patcher_lifecycle_subpatchers.md)). `~mute` sets an atomic mute word on the subpatchers its cords reach (`GraphState::inletSubpatcher`); each render step carries a slice of the enclosing subpatchers' mute words (`GraphState::muteChain`), and a muted step sends silence (`pObject::SendSilence` → `inlet::SetSilence`) instead of computing. `~pass` forwards its input, `~begin` is a constant 0; `SetContainer` publishes (#1137).
- **Spectral subpatchers** — `~pfft` (`patcher/spectral/dPfft`, #1041) is a second container type (`patcherImplementation::IsContainer`): the objects whose nearest enclosing `~pfft` it is form its *domain*, compiled by `BuildRenderOrder` into `GraphState::spectralDomain` instead of `renderOrder` (signal cords between domains are refused by `Connect` and left out of `outletTargets` / `inletDspSources`). The `~pfft`'s `CALC` walks its block on a `DSP::frameClock`, and at each completed frame analyses its inlets (`DSP::stftAnalysis`), renders the domain as passes of ≤ `STANDARD_BUFFERSIZE` bins with `PATCHER::CurrentSpectralPass()` set (`~fftin` loaded per pass, `~fftout` summed after it), and synthesises its outlets (`DSP::stftSynthesis`). Frame-wide objects (`pObject::SpectralFrameWide`, #1280: they need bins of later passes) cut the domain into *stages*, compiled by `BuildSpectralStages`: an object's stage is the largest its sources deliver in (a frame-wide source one later); a frame-wide object gets a consume step in its stage and an emit step (`renderStep::emit`, `spectralPass::emitting`) at the start of the next, keeping the frame in a `patcher/spectral/spectralFrameStore`; the `~pfft` renders all passes of stage 0, then of stage 1 ...; a `~fftout` is collected in its own stage; a cord into a later stage than its source delivers in is carried (`spectralCarry`, `dPfft.h`: a tap inlet in `outletTargets` stores a frame, replayed to the target per pass of its stage).
- **Voices** — `~poly` (`patcher/genericObjects/dPoly`, #1040) is a third container type: its contents are the *template* of a voice and do not run (`patcherImplementation::PolyTemplateOf`; left out of everything `BuildGraph` compiles but the owner tables). `SyncPolyVoicesUnlocked`, first in every `RebuildAndPublish`, keeps per `~poly` a `polyInstance` (`polyInstances_`, no handles, never saved): per voice a `polyVoice` root and a registry-made copy of every template object, wired like the template, rebuilt when the template's fingerprint changes, retired through the epoch reclaimer. A new voice count (`voices` at run time, #1294, applied by the deferred `RequestSignalBusSync` job) only trims voices from the end or builds new ones after them; the allocator's size follows the published count under the routing guard. Each voice is a domain (`DomainOf`) compiled into `GraphState::polyDomain` (render order, `~in` / `~out` / `.in` objects, `VoiceEventSink` sinks); the `~poly`'s `CALC` loads `~in`, walks each unmuted voice and sums `~out` into its outlets. No cord crosses a `~poly` boundary; a `~poly` cannot nest in a `~poly` or `~pfft`. Routing (`target`, `note`, `midinote`, `mute`, `setvalue` ...) uses `DSP::voiceAllocator` (`dsp/routing/voiceAllocator`, shared with `.poly`) with busy flags from `~thispoly`, an `exclude` skip test, `bypass`, `busymap` / `mutemap` and `~thispoly`'s `automute` (#1294). MIDI reaches a voice without a cord (#756): `midievent` (allocated by key) and `mpeevent` (direct by voice, what `.mpeparse`'s rightmost outlet sends) become `voiceEvent`s of kind `MIDI` / `MPE` for the voice's `VoiceEventSink` objects, and `.polymidiin` (`mPolyMidiIn`, in `dPoly`) outputs them as byte lists. Voice roots carry a `gSubpatcher`-style mute word in each copy's `muteChain`. Design: [patcher_lifecycle_subpatchers.md](docs/design/patcher_lifecycle_subpatchers.md) "Voices".
- **Synth voices** — `SYNTH::patcherVoice` (`synth/patcherVoice`, #1479; C: `yse_synth_add_voices_patcher`, #1481) plays a patch as the voice of a `YSE::synth`: `clone()` builds a whole `patcherImplementation` per voice from a `voiceDefinition` (the source's `DumpJSON`, with IDs kept and a revision). `PATCHER::voiceSource` (`patcher/voiceSource`), owned by the source and every voice, holds the definition, the shared `nameHolder`, the bus origin and the list of copies. The copies follow the source (#1480): a value goes to each as a `voiceMessage` (`patcherImplementation::TakeFromSource`), delivered by the control thread when no block runs (`Settle`), and a structural edit has `voiceSource::UpdateAll()`, from `System::update()`, build new copies on the background pool, which a voice takes from its `voiceSlot` at the next note. A forwarded message does not change a named store in a copy, because the source did (`pObject::LeavesToSource`, #1574); after a document for `.array.deserialize` / `.dict.deserialize` it sends the reference once the source has installed it (`documentWait`, #1576). What a load sends (`.loadbang`, `.loadmess`, `.param`) changes such a store once: the store remembers which patcher did it (`startWrites`, #1577). A `.s <name> 1` / `.forward <name> 1` likewise puts a load on the bus once, and each copy delivers it to its own `.r`s (`patcherImplementation::SendsOnBus`, #1581); what a forwarded message sends there only the source puts on the bus (#1583). Both hold for the bus copy of a plain `.s` / `.forward` and of `send` on `.bag` / `.table` too (#1584). `UpdateAll()` also has any patcher that nothing renders install its parsed documents (`pObject::WantsIdlePoll`). The note goes in through a `voiceNote` that `patcherImplementation::DeliverNote` sends in passes after the pollers: every `.voicectl`, the values of every `.voice`, then the gates (`patcher/midi/mVoice`). `~thispoly` answers through the same struct. A copy joins no bus subscriptions, opens no MIDI port, writes no file (`pObject::InVoiceCopy`), and runs `.metro` in ms and `.clocker` on `patcher/time/blockTicker.h` ([patcher_voice.md](docs/design/patcher_voice.md)).
- **GUI value protocol** — `GetGuiValue()` / `GetGuiValueAt(i)` read state as string cells; state goes back in as an inlet-0 message, no setter (#551, [patcher_gui_protocol.md](docs/design/patcher_gui_protocol.md)). In the C API, a `yse_phandle_get_gui_value[_at]` read that doesn't fit (a NULL size query, or a buffer that is too small) is held on the handle and returned by the next read of the same value without another poll. So a size query doesn't use up a `.b` or momentary `.led` / `.textbutton` press (#1338).
- **Host queries** — `pHandle::GetState` / `SetState` (C: `yse_phandle_get_state` / `_set_state`) read and write the JSON a dump saves under one object's `"state"` key (#1350). `patcher::Connect` returns a `YSE::CONNECT_RESULT` with the refusal reason (C: `yse_patcher_connect_ex`), and link pins are reported by `yse_patcher_get_outlet_is_link`, `yse_phandle_is_link_output` / `_accepts_link_input` and `YSE_IN_ACCEPTS_LINK` (#1410). `patcher::IsMounted` (C: `yse_patcher_is_mounted`) reads the three-state owner field that hands a mounted patch back between host and sound (#1351, #1359). `patcher::FileRequestsInFlight` (C: `yse_patcher_file_requests_in_flight`) lets a host wait out file requests before destroying a patcher (#1371).
- **Shared values** — `.value`, `.coll`, `.dict*`, `.array*` share storage by name through `patcher/namedStore.h`; cords carry the name, never the contents. A rename of a rendering patcher swaps each object's `storeBinding` between two messages and retires the old store through the reclaimer (#1427, [patcher_shared_values.md](docs/design/patcher_shared_values.md)). Two objects that meet in a store on two threads both have their effect, and neither waits (`patcher/storeLock.h`, #1717): any number read at once, a change that needs no answer is left in the store for the thread that has it (`storeBinding::Change()`), and any other message comes again at the next block (`textTurns::Again()`, `patcherImplementation::ResumeSoon()`).
- **MIDI input** — `midi/midiInHub.h` moves RtMidi input-thread messages to the patcher's audio thread through per-port lock-free SPSC queues (#529; see [§11](#11-midi)).

Patcher TUs share warning suppressions for `-Wno-unused-parameter` plus Clang-specific noise from the vendored `utils/json.hpp`.

---

### 9. C ABI Bridge (`YseEngine/c_api/`)

A flat `extern "C"` surface compiled into `libyse` so language bindings (Dart FFI, Python ctypes, …) can consume the DLL without C++ ABI compatibility. Source files are folded into `yse_objects` via `include(c_api/CMakeLists.txt)` — never `add_subdirectory()`'d, the goal is to extend the existing target.

```
c_api/include/yse_c/         # Public C headers — Dart's ffigen entry point
  yse_all.h                  # Aggregate header (includes the rest)
  yse_system.h yse_listener.h yse_channel.h yse_sound.h yse_reverb.h
  yse_device.h yse_dsp.h yse_dsp_modules.h yse_patcher.h yse_midi.h
  yse_dsp_processor.h yse_dsp_filters.h yse_dsp_filter_design.h
  yse_dsp_oscillators.h yse_dsp_envelopes.h yse_dsp_phasor_toolkit.h
  yse_dsp_operators.h yse_dsp_analysis.h yse_dsp_delay.h yse_dsp_dynamics.h
  yse_dsp_sample_buffer.h yse_dsp_sampling.h yse_dsp_streaming.h
  yse_dsp_routing.h yse_dsp_spectral.h
  yse_clip.h yse_music.h yse_synth.h yse_instrument.h yse_python.h
  yse_bus.h yse_log.h yse_buffer_io.h yse_common.h yse_enums.h
c_api/                       # Wrappers (yse_*.cpp) and the internal helper header yse_c_internal.hpp
```

`yse_dsp_processor.h` (issue #1173) is the C shape for the standalone block-processing `YSE::DSP` classes of the MSP port: one owned, class-checked `YseDspProcessor` handle per object, released with `yse_dsp_processor_destroy()`. Its owning wrapper, in `yse_dsp_processor_internal.hpp`, stages host float arrays through preallocated scratch buffers in 128-sample blocks, so process calls are allocation-free. Each category gets its own header. `yse_dsp_filters.h` comes first. `yse_dsp_filter_design.h` (#1296) adds the filter-design toolkit (filterDesign, filterResponse, filterBands, zPlane): classes that hold a design or an editor's state rather than process samples, so their handles stage no input and their list getters copy coefficients, roots and curves out snprintf-style. `yse_dsp_oscillators.h` (#1297) adds the oscillators, noise generators and phase shapers of `dsp/generators/`, plus the shared `drive` block helper in the internal header. `yse_dsp_envelopes.h` (#1298) adds the envelopes, ramps and sequencers (adsr, curveSegments, lineSegments, zigzag, techno, eventSequencer, updown, shapeEnvelope, triggeredRamp). Their per-block events (an envelope that finished, the events a sequencer fired) are gathered over a whole process call in bridge-side state that `handle`'s optional `State` parameter holds, and polled after the call. The generator block helpers (`generate`, `one_signal`, ...) moved into the internal header with it. `yse_dsp_phasor_toolkit.h` (#1299) adds the phasor toolkit and clock followers (phasorRate, phasorSubdiv, phasorStepDiv, phasorSwing, phasorTwist, phasorWhere, phasorWhat, stepCounter, stepFunction, sampleHoldMemory, signalStash, snowfall, beatSpan, clockFollower). A beat span is the one handle another class reads: `phasor` and `clockFollower` take it to follow a beat clock, so its wrapper type and the `follow` block helper live in the internal header. `yse_dsp_operators.h` (#1300) adds the signal operators of `dsp/operators/` (accumulator, the reversed arithmetic and remainder, the bitwise family, compare / minimum / maximum, degrade, delta, downsample, fold, overdrive, the polar converters, round / trunc, scale, trig / arcTangent2 and the unit converters), one C class per engine class, with handle-free `_value` calls for the stateless ones. `yse_dsp_analysis.h` (#1301) adds the analysers and meters of `dsp/analysis/` (direction, edgeDetector, schmittTrigger, spikeDetector, zeroCrossing, peakTracker, movingAverage, minMax, loudnessMeter, pitchTracker, sampleCapture, levelMeter, scopeCapture, spectrumAnalyzer, plotData). Their per-block reports are gathered over the call into a count plus optional host position arrays. The four drawing classes have a reader thread: scopeCapture, spectrumAnalyzer and plotData expose the engine's own triple buffer through copy-out `_acquire` / `_held` calls, and levelMeter, which has none, gets the same triple buffer of readings in its bridge-side state. `in_enum` and `set_list` moved into the internal header with it. `yse_dsp_delay.h` (#1302) adds the delay lines and shifters (comb, delayLine, delayTap, sampleDelay, pitchShifter, tuning, retune, frequencyShifter). A delay line and its taps work one engine block per call, since a tap reads relative to the line's last `begin_block`; a tap names its line on every call. A retune's notes are a `tuning` handle copied in. `yse_dsp_dynamics.h` (#1302) adds the dynamics processors (lookaheadLimiter, multibandCompressor, gainFader, normalize). The limiter and the multiband compressor take planar channels and report the deepest gain reduction over the whole call. The `at`, `one`, `plain` and `paired` helpers moved into the internal header with them. `yse_dsp_sample_buffer.h` (#1303) gives the shared sample buffers a C surface: `YseDspSampleBuffer` and `YseDspSampleSet` are each one share (a `std::shared_ptr`) of the engine's reference-counted buffer or `polybuffer~` set, so a buffer lives while any handle, bound processor, reader or writer holds it, and the engine's own publish / hazard / collect model keeps it safe across threads. Its sample reader and writer are `YseDspProcessor`s: one claim each, pinned per call. `yse_dsp_sampling.h` (#1303) adds the buffer processors of `dsp/sampling/` (sampleAccess, sampleIndexWriter / Reader, tableLookup, transferLookup, waveReader, firFilter, stutter, bufferRecorder, bufferPlayer, groovePlayer, timeStretch, waveformView). A class that streams a buffer binds it through `yse_dsp_sample_buffer_internal.hpp`'s `binding<R>`, a three-pointer mailbox: `set_buffer` builds the claim on a control thread and publishes it, the processing thread takes it at its next call, and the claim it lets go is freed on the control side, so rebinding works while audio runs. One-shot calls, and plotData's buffer frame, take a reader or writer handle per call; cycle's buffer table binds like the streaming classes. `yse_dsp_streaming.h` (#1304) adds the disk-streaming classes (fileStreamCues, fileStreamPlayer, filePlaylist, fileRecorder, sfzSampler). Their control calls that open a file are file tasks: copied into one of a processor's `YSE_DSP_FILE_TASK_CAPACITY` (4, the patcher file scheduler's capacity) slots, run in order on the engine's background file thread, and reported to the host through a non-blocking `yse_dsp_file_task_poll`, with dropped and failed counts. A per-processor service job, armed wait-free by the process call, collects what the audio side let go and writes a recorder's ring to its file. The planar `stage_channel` and `emit_planar` helpers moved into the internal header with it. `yse_dsp_routing.h` (#1305) adds the routing classes (signalSelector, mixMatrix, voiceAllocator); the selector and the matrix stage one planar input per channel in bridge-side state sized by their constructor, and the allocator takes its busy and skip tests as flag arrays. `yse_dsp_spectral.h` (#1305) adds the spectral classes (streamingFft / streamingInverseFft, stftWindow, stftAnalysis, stftSynthesis, stft, frameClock, vectral, frameDelta, frameAccumulate, frameAverage, frameSmooth, frameSource, frameSnapshot, spectralPitchShift, spectralFreqShift). A frame crosses as the `YseDspStftFrame` struct, and `yse_dsp_stft_process` calls a host frame callback synchronously on the calling thread. The named signal buses (signalBus and its sender / receiver) are not wrapped: they run on the engine render's block clock. With these, every public DSP class of the MSP port is wrapped or listed as not wrapped with a reason (#1173).

`yse_bus.h` (issue #389) is the host bus tap: `yse_bus_tap_create(prefix, cb, user_data)` subscribes the host to a bus-address prefix and delivers `(address, value)` frames on the thread that drives `yse_system_update()` — the outbound counterpart to the script-error callback, and the blocking dependency for the Phi live-coding control plane. Issue #904 adds the inbound side: `yse_bus_publish_bang/_int/_float/_string/_list(address, ...)` publish as a control-rate producer (the same `T_GUI` attribution as a script's `yse.send()`), and `yse_bus_subscribe(address, cb, user_data)` / `yse_bus_unsubscribe` register an exact-address subscription delivered like a tap. Every C header is wired into the Sphinx API reference and guarded against drift by [Tests/system/test_api_doc_coverage.cpp](Tests/system/test_api_doc_coverage.cpp) (issue #398).

Callback bridge conventions (atomic-swap callback pointer, no mutex, no malloc on audio-callback-reachable paths, `YSE_C_CALLBACK` on the typedef) are documented in `yse_c_internal.hpp` and enforced by the `c-api-extend` skill.

---

### 10. Threading & Concurrency Model

**Files:** [internal/threadPool.cpp](YseEngine/internal/threadPool.cpp), [internal/renderScheduler.cpp](YseEngine/internal/renderScheduler.cpp), [internal/cpuTopology.cpp](YseEngine/internal/cpuTopology.cpp), [internal/thread.cpp](YseEngine/internal/thread.cpp), [utils/lfQueue.hpp](YseEngine/utils/lfQueue.hpp), [utils/atomicOps.hpp](YseEngine/utils/atomicOps.hpp)

- **Audio callback thread** — managed by PortAudio/Oboe; runs DSP chain at buffer rate. FTZ/DAZ enabled per thread (issue [#81](https://github.com/yvanvds/yse-soundengine/issues/81)); `renderOffline()` enables it per block on the calling thread and puts the host's mode back ([#1744](https://github.com/yvanvds/yse-soundengine/issues/1744)).
- **Application thread** — drives `system::update()` each frame; only flags for update, the audio thread drains.
- **Thread pool** — `threadPool` is the background pool only: `threadPoolThread` workers on a lock-free job ring with a timed backoff. The "slow pool" is single-threaded by construction (`slowThreads(1)`) so file loads + the manager setup/delete jobs are serialised. Inside `renderOffline()` the sound, channel and synth managers wait for their setup job, and for the files of new sounds, so the block in which a sound starts does not depend on the speed of the machine (#1680); `abstractSoundFile::requestRefill()` waits there for the refill of a stream (#1683). For patchers it waits until the whole pool is idle (`global::awaitSlowJobs()`): before every block, and inside `patcherImplementation::Calculate()` as soon as the patch asks for a job (`global::slowJobsAtOnce`). After an `update()`, `voiceSource::UpdateOffline()` also delivers what is ready to patches that nothing renders and builds the new copies of synth voices, before the block (#1684). A test that parks the pool has to render as a device does, or it hangs.
- **Sample loaders** — `SYNTH::sampleStreamer` ([synth/sampleStream.h](YseEngine/synth/sampleStream.h), #1477) has two threads of its own that read what sampler voices play past the starts of their samples in RAM. They run while an instrument is streamed, also between sessions. A voice claims one of 512 `sampleStream`s from a lock-free queue and only reads and writes atomics in it; when data is late it fades out, which `system::sampleDropouts()` counts. During `renderOffline()` (`sampleStreamer::offlineRender`) a voice waits for the loaders instead.
- **Render scheduler** — `renderScheduler` (`Global().renderer()`) owns the raised-priority render workers and runs the channel task graph once per block with the audio thread as worker 0 (see [§3](#3-channel-system-hierarchical-mixer); epic #856). Worker count (#861): `System().renderThreads(n)` / `yse_system_set_render_threads()` — `-1` auto = physical cores − 1 inside the process affinity mask, capped at `MAX_AUTO_WORKERS` (8); `0` = the audio thread alone; `n` = exactly n (≤ 64). This replaced #650's two-worker stopgap. Workers are placed performance-cores-first by [internal/cpuTopology.h](YseEngine/internal/cpuTopology.h) (#862), spin 50 µs after a block and then park in the kernel (futex / `WaitOnAddress`, #858). Details: [render_scheduler.md](docs/design/render_scheduler.md#as-built-render-path-voice-slices-cost-tracking-workers).
- **Communication** — cross-thread state changes use a lock-free SPSC inbox (`utils/lfQueue.hpp`) between the main and audio threads. The audio thread never takes a mutex on the hot path. A whole new object (the streams of a `fileStreamPlayer`, the list of a `filePlaylist`, the voices of an `sfzSampler`) goes through `utils/objectHandoff.hpp`, which takes the old one back to be freed off the audio thread, and never makes the audio thread wait for that (#1607).
- **Lifecycle fences** — `OBJECT_DELETE_PENDING` handshake prevents the slow-pool deleter from freeing an impl while the audio thread still has it in `toLoad`; a sound whose source is refused after `create()` keeps its impl until the host's next call on it, or `~sound`, lets go of it, so the slow pool never deletes an impl the host may be using and never writes to the host's `YSE::sound` (#1565); `connectedToParent` atomic flag coordinates parent-channel disconnect. Each manager keeps its delete request (`runDelete`) set until a delete job actually runs (`managerDeleteJob` clears it), so a request raised while the previous job is in flight carries to the next tick, and one whose job `close()` drops carries to the next session, instead of stranding the impl (#817 SOUND, #990 CHANNEL, #992 the rest, #1572 `close()`; regression cases stage the window with `Tests/support/inflight_delete.hpp`).
- **Destructor error reporting** — a destructor's teardown is wrapped in `try { ... } catch (...) { ... }` and the handler **must** report through `INTERNAL::EmitNoThrow(code, "message")` ([implementations/logImplementation.h](YseEngine/implementations/logImplementation.h)), never `LogImpl().emit(...)`: `emit()` and a host `logHandler` can throw back out of the handler into `std::terminate()`, and `EmitNoThrow` also survives being called after the log itself is destroyed (#433). Coverage: `Tests/internal/test_log_nothrow.cpp` (`yse_tests_logsafety`).
- **Engine time** — `INTERNAL::time` ([internal/time.h](YseEngine/internal/time.h)) measures update ticks with `std::chrono::steady_clock` (monotonic wall time, RT-safe), replacing `std::clock()` process-CPU time (#667). Inside `renderOffline()` a tick is as long as the samples rendered since the last one, so velocities and doppler do not depend on the speed of the machine (#1681). `System().update()` sets a flag that the next block takes: calls that nothing rendered in between are one tick (#1733).
- **Thread names** ([internal/threadName.h](YseEngine/internal/threadName.h)) — every engine thread carries an OS-visible name so a host can attribute CPU per thread (Linux `/proc/<pid>/task/*/comm`, Windows `GetThreadDescription`, #1259): `YSE audio` (the PortAudio/Oboe callback, named on its first entry behind a `thread_local` flag), `YSE worker N` (render workers), `YSE background` (slow pool), `YSE sampler` (sample loaders), `YSE MIDI out`, `YSE MIDI in` (the driver's input thread, first callback), `YSE timer` (patcher timers), `YSE python` (script runtime). Names are cut to 15 characters (the Linux limit); `SetThreadDescription` is resolved from kernel32 at load time.
- **Atomic wrappers:** `aBool`, `aInt`, `aUInt`, `aFlt` (thin `std::atomic<T>` aliases in `utils/atomicOps.hpp`).
- **Global named bus** ([internal/namedBus.h](YseEngine/internal/namedBus.h)) — `INTERNAL::Bus()` is the by-name addressing substrate underneath the live-coding DSL (epic #119). Main-thread publishes dispatch synchronously; audio-thread (`T_DSP`) publishes go through a pre-sized SPSC `lfQueue` per render thread, drained from `system::update()`, allocation-free and lock-free, so only `int` and `float` payloads survive from `T_DSP` (strings and lists are dropped). A queue goes with the number of the render thread (`renderScheduler::threadIndex()`), so a worker after `renderThreads()` or a new device callback thread goes on with the one of the thread before it, and there is one for every worker (#1696). After an offline render the drain merges those queues in graph order (`renderScheduler::position()`), so what several patchers sent arrives as from one thread (#1690). Registration takes a `std::shared_mutex` and never runs on the audio thread; state lives from `System::init` to `System::close`. A subscriber that another thread may free passes a `BusDeliveryHold`, held around each delivery: a new `.r` joins the bus after the publish that first holds it (#1512), one that outlives the session joins the next bus in `System::init` (#1645), a removed one leaves the bus before it is retired, and the reclaimer frees it only after a delivery that is running (#1491). **Prefix taps** (#389) match an address prefix on the control thread and back the [`yse_bus.h`](#9-c-abi-bridge-yseenginec_api) host tap. Address grammar: [docs/design/named_bus_addressing.md](docs/design/named_bus_addressing.md), [docs/design/live_coding_dsl.md](docs/design/live_coding_dsl.md).
- **Log sink serialisation** ([implementations/logImplementation.h](YseEngine/implementations/logImplementation.h)) — `logMessage()` delivers each line under a mutex, so a host `logHandler` is never entered from two threads at once and needs no lock of its own, but must not log back from inside (#820). The lock is safe because nothing on the audio callback reaches this class. Coverage: `Tests/internal/test_log_sink_concurrency.cpp` (`yse_tests_logsafety`).
- **Real-time log queue** ([internal/rtLogQueue.h](YseEngine/internal/rtLogQueue.h)) — `INTERNAL::RtLog()` is the only way onto the log from a thread that may be the audio callback (#546). `post()` copies the line into a fixed record on a bounded lock-free `mpmcQueue` and never allocates, locks or blocks; `drain()`, once per `system::update()`, forwards the lines to `logImplementation::emit`. A push onto a full queue is refused and counted, and the next drain logs one overflow line. The patcher's `.print` is the first consumer.

---

### 11. MIDI

**Files:** `midi/` directory

- **File playback** — load and play standard MIDI files; always available.
- **Device I/O** — RtMidi-backed; gated by `YSE_ENABLE_MIDI_DEVICE` (ON by default on Windows/Linux desktop, OFF on Android/Mac). Issue [#35](https://github.com/yvanvds/yse-soundengine/issues/35) was closed in commit `899260b`. At exit `MIDI::DeviceManager()` sends what `midiOutSender` still holds and closes every output port, but neither is ever destroyed, so a `midiOut` in a static of the host can go later (#1580).
- **Patcher integration** — `patcher/midi/` registers the patcher's MIDI objects (formatters/parsers such as `.midiformat` / `.midiparse`, senders such as `.xnoteout` / `.midiout`, receivers such as `.notein` / `.ctlin` / `.midiin` / `.sysexin`); the per-object reference is the `midi` page of the generated object reference.
- **MIDI input hub** — [midi/midiInHub.h](YseEngine/midi/midiInHub.h) (#529, device builds only) is `midiOutSender` in reverse: each RtMidi input thread copies incoming messages into per-port bounded lock-free SPSC queues, and the patcher's audio thread drains them in `Calculate()`. Neither side allocates or locks; a SysEx dump is queued whole or dropped and counted, never truncated (#950). A port holds up to 64 subscriptions across every patcher, each slot's queue allocated when it is first claimed (#1246). A listener joins an open connection only while its index still names that port, and keeps its own port when the device list shifts, so an index can have several connections (#1430). Whether a connection, in or out, still exists is asked of ALSA or JACK (`midi/alsaConnections.h`, `midi/jackConnections.h`, #1429, #1433), since a port recreated under the same name is another port. `yse_midi_in_inject` hands a message to `inHub::Deliver` as RtMidi's thread would, so a host can drive the input objects without hardware, on a port the hub has not opened on a real device (#1247).
- **Virtual ports** — `midiIn::createVirtual` / `midiOut::createVirtual` (C: `yse_midi_{in,out}_open_virtual`, #1411) open a port of the process's own under a host-chosen name, listed live in every device list so a patch's `.midiout` / `.midiin` can open it by index. Virtual output ports live in the device manager's reference-counted port map under negative keys, so they are held and closed like device ports; a backend without virtual ports (Windows MM) answers `VP_UNSUPPORTED` / `YSE_ERR_UNSUPPORTED`.
- **Shared headers** — [midi/midiSynthRouting.hpp](YseEngine/midi/midiSynthRouting.hpp) maps a raw channel-voice message onto the synth's normalized API (file playback and device input); [midi/midiBytes.hpp](YseEngine/midi/midiBytes.hpp) holds the standard-MIDI-file byte primitives (#698) shared by `midifileImplementation.cpp` and the patcher's `.seq`. The reads are pure and allocation-free; the `Append*` writers grow a `std::string`. The *parsers* above them stay deliberately separate — see [docs/design/patcher_file_io.md](docs/design/patcher_file_io.md).

---

### 12. Music / Composition

**Files:** `music/`, `player/`

Polyphonic note player with scale constraints, motif sequencing, and randomised pitch/velocity/gap ranges. Exposes `YSE::scale`, `YSE::motif`, `YSE::player`, `YSE::note`, `YSE::pNote`, `YSE::chord` as public objects.

Scales and motifs follow the manager model of [§10](#10-threading--concurrency-model) (#1566): the host's thread edits the pitches or notes in the interface and hands the implementation a finished copy through [utils/snapshotHandoff.hpp](YseEngine/utils/snapshotHandoff.hpp), so the audio thread neither allocates nor frees. A player holds a reference on every scale and motif it was given, and a motif on its first-pitch scale; the implementation is deleted, on the slow pool, once the interface and all of those are gone.

---

### 12b. Domain Clocks

**Files:** [clock/domainClock.h](YseEngine/clock/domainClock.h) / [.cpp](YseEngine/clock/domainClock.cpp), [clock/clockManager.h](YseEngine/clock/clockManager.h) / [.cpp](YseEngine/clock/clockManager.cpp)

A set of named musical (beat) clocks derived from the single sample clock (issue #249). Each clock is a **beat accumulator**: `CLOCK::Manager().update(blockSeconds)` runs once per rendered 128-sample block and advances each clock by `blockSeconds × tempo / 60`, so polytemporal relationships stay exact. Tempo is rampable (`setTempo(name, bpm, rampSeconds)`), never clamped (0 pauses, negative runs backward). Of several requests in a block the last one counts, in an offline render the last in graph order (#1694). The manager follows the PLAYER lock-free lifecycle; the audio thread never allocates, locks or frees, and `beatPosition` / `currentTempo` are safe to poll from the UI.

Public surface: `YSE::system::createClock / destroyClock / clockExists / setTempo / beatPosition / currentTempo`, mirrored as `yse_system_*`. `lookup(name)` returns a `std::shared_ptr`, so `destroyClock` retires a clock and a holder still bound reads a frozen beat (#707). Clips bind to these clocks ([§12c](#12c-clip-transport)); the patcher binds through `PATCHER::clockBridge` ([§8](#8-patcher-modular-dsp-graph)). A host can mark a clock host-owned (`setClockHostOwned` / `yse_system_set_clock_host_owned`, one atomic on `domainClock`): patches still read it, but tempo writes from `.transport`, `.setclock` and `.tempo` are refused on both routes and logged once per run of refusals (#1254). Details: [docs/design/clocks_and_clips.md](docs/design/clocks_and_clips.md).

---

### 12c. Clip Transport

**Files:** [clip/clip.hpp](YseEngine/clip/clip.hpp) (public `YSE::clip` + `YSE::clipEvent`), [clip/clipTransport.h](YseEngine/clip/clipTransport.h) / [.cpp](YseEngine/clip/clipTransport.cpp) (audio-thread timing impl), [clip/clipManager.h](YseEngine/clip/clipManager.h) / [.cpp](YseEngine/clip/clipManager.cpp), [clip/clipInterface.cpp](YseEngine/clip/clipInterface.cpp), [midi/midiOutSender.h](YseEngine/midi/midiOutSender.h) / [.cpp](YseEngine/midi/midiOutSender.cpp) (external MIDI-out sender thread)

A `YSE::clip` loops a flat, immutable list of beat-timed note events (`clipEvent`) against a bound [domain clock](#12b-domain-clocks), evaluated per audio block from the audio thread (issue #250): `CLIP::Manager().update()` runs right after `CLOCK::Manager().update()` and fires the events whose beats fall in the block's `(from, to]` window, so tempo changes bend a clip immediately. `setEvents` swaps a new list in at a block boundary without allocating, locking or freeing on the audio thread, and note-offs for notes that vanished from the new list still arrive. `play()` counts event times from the clock's beat 0; `playAt(beat)` starts on a beat and counts from there, `stopAt(beat)` ends on one, and the manager sends every transport's note-offs before any note-on so two clips can hand over on one beat (#1428). Output goes to `YSE::synth` instances or, with `YSE_ENABLE_MIDI_DEVICE`, to an RtMidi port through the `MIDI::outSender` thread (`clip::connect(midiOut&)`, #350). C ABI: `yse_clip_*`. Details: [docs/design/clocks_and_clips.md](docs/design/clocks_and_clips.md).

---

### 13. Synth (Polyphonic instrument host)

**Files:** `synth/` — `synthInterface.hpp/.cpp`, `synthManager.h/.cpp`, `synthImplementation.h/.cpp`, `synthMessage.h`, `synthReleaseQueue.h/.cpp` (synths a MIDI file or clip let go of, held until the audio thread releases its notes in them, #1442, #1443), `dspVoice.hpp` (voice base), `voiceParameters.hpp/.cpp` (the settings of a voice type by name, #1586), `voiceFactory.hpp/.cpp` (`createVoice(type)`), `heldNotes.hpp` (the notes held by key or pedal, which decide what is legato, #1474), `noteLine.hpp` (the keys a mono mode chooses from, and where a glide starts, #1588), `mpeZones.hpp` (which channels are in an MPE zone, #1591), `unheardNotes.hpp` (the keys struck while the sound does not render, #1502), `lostReleases.hpp` (note-offs and pedals that found the inbox full, #1502), `positionHandler.hpp` + `positionHandlers.hpp/.cpp` (per-note 3D). Built-in voices: `sineVoice.hpp/.cpp` (reference sine + ADSR), `vaVoice.hpp/.cpp` (virtual-analog + wavetable → `DSP::ladderFilter` or a model of `DSP::analogFilter` → amp/filter ADSR + LFO, live `vaParams` patch; saw, pulse and triangle are plain waves with a windowed-sinc BLEP of 8 samples on either side of each edge, #1593), `componentDrift.hpp/.cpp` (how far the parts of one voice are from what they should be, for any voice type, #1593), `stringVoice.hpp/.cpp` (a plucked or struck `DSP::stringModel`, #1594), `modalVoice.hpp/.cpp` (a struck `DSP::modalResonator`, #1595), `reedVoice.hpp/.cpp` (a blown `DSP::reedModel`, whose breath is an envelope, the pressure or controller 2, #1596), `wavetableVoice.hpp/.cpp` (two `DSP::wavetableOscillator`s that can modulate each other, a sub oscillator and noise → `DSP::analogFilter`, each source through it or past it; what moves a setting is added up in `modulate()`; `wavetableParams::loadWavetable` hands a new wavetable to all voices of the group while they play, #1598), `drumVoice.hpp/.cpp` (a kit of `DSP::drum`s on the General MIDI notes, one of each class per voice; its `keyboardState` keeps the closed hats and the all-notes-off per channel, #1600), `granularVoice.hpp/.cpp` (a sample buffer as a cloud of `DSP::grainPlayer` grains; `granularParams::setBuffer` rebinds the readers of all voices while they play, #1601), `matrixFmVoice.hpp/.cpp` (a `DSP::fmMatrix` with a parameter for each operator setting and each cell of the matrix, #1602), `vaADSR.hpp/.cpp` (the envelope of the VA and the wavetable voice), `samplerVoice.hpp/.cpp` (SFZ sampler) with `residentSample.hpp/.cpp` (one sample in memory, whole or in parts, in the format of its file: 16-bit, 24-bit or float, #1570), `samplePlan.h/.cpp` (which parts, for a memory budget, #1477), `sampleStream.h/.cpp` (the rest, from the disk; see [§10](#10-threading--concurrency-model)) and `sampleFile.h/.cpp` (opens and decodes a file for both), `patcherVoice.hpp/.cpp` (a patch, #1479; see [§8](#8-patcher-modular-dsp-graph)), and the FM voice under `dsp/fm/` (`fmVoice`, `fmPatch`, `dx7Sysex` importer, MSFA core in `dsp/fm/msfa/`).

The synth subsystem (epics [#145](https://github.com/yvanvds/yse-soundengine/issues/145)–[#149](https://github.com/yvanvds/yse-soundengine/issues/149)) is now public. A `YSE::synth` owns a pool of voices, note allocation, voice stealing and full keyboard state (pedals, controllers, pitch wheel, aftertouch); a `SYNTH::dspVoice` subclass owns only what one note sounds like. Build the pool with `create().addVoices(prototype, n)`, attach behind a positioned `YSE::sound` via `sound::create(synth&, …)`, then drive with `noteOn` / `noteOff`. Cloning happens off the audio thread on the setup pool (the synth becomes playable a moment after `addVoices`, like a file-backed sound). Once the synth is attached to a sound, `addVoices` and `setPositionHandler` are refused, even before setup has run. The C API returns `YSE_ERR_GENERIC` (#1336). Voice `process()` / `clone()` follow the RT contract: allocate in the constructor / `clone()` (setup thread), never in `process()` (audio thread). `dspVoice::takenAway()` tells a voice, on the audio thread, that its note is cut off without a release: at the end of a steal's fade and when the sound stops (#1479).

**Named-bus addressing (issue #388).** A named synth (`name()`, C `yse_synth_set_name`) registers `synth.<name>.note` / `.off` / controller addresses on the [global named bus](#10-threading--concurrency-model), reusing the RT-safe note message path — see [docs/design/named_bus_addressing.md](docs/design/named_bus_addressing.md). All four voice-group builders (`addVoices` and `yse_synth_add_voices_sine/_va/_fm/_sampler`, #390) carry a MIDI-channel + note-range filter, so one transport can drive a multitimbral or key-split rack.

**Voice parameters (#1586).** `dspVoice::parameterList()` returns a `SYNTH::voiceParameters`: a fixed list of names, ranges and units (or labels) over the atomics of the shared patch, so any thread sets a value and the voices have it at their next block. `vaVoice`, `stringVoice`, `modalVoice`, `reedVoice`, `wavetableVoice`, `drumVoice`, `granularVoice` and `matrixFmVoice` have one; a test compares it with their settings class (`vaSettings` and so on), so give a new field there an entry. `synth::parameterList(group)` gives the list of the nth `addVoices()`, the bus address `synth.<name>.param.<parameter>` sets it in every group, and C has `yse_synth_get_parameter_*` / `yse_synth_set_parameter`. A new voice type adds a value to `VOICE_TYPE` and `YseVoiceType`, a case in `createVoice()` and presets in `tools/render_voice`.

**MPE and bend ranges (#1591).** `synth::mpe(lower, upper)` gives each note of an MPE keyboard its own bend, pressure and timbre; RPN 6 changes the zones once it is on. `pitchBendRange(channel, semitones)` and RPN 0 set how far a channel bends. A voice reads `dspVoice::getPitchBend()` (semitones) and `getTimbre()`, not `getPitchWheel()`. See [synth_core.md](docs/design/synth_core.md#mpe-zones-and-bend-ranges).

**Channel mode messages (#1619).** Controllers 120 (all sound off), 121 (reset all controllers) and 123 to 127 (all notes off) act on their channel; 123 leaves what a pedal holds, unlike `allNotesOff()`. See [synth_core.md](docs/design/synth_core.md#channel-mode-messages).

**Per-note 3D positioning (Route 2, #169–#171).** Attach a `SYNTH::positionHandler` prototype with `synth::positionHandler(...)` to give every voice its own 3D position, updated per block — the "swarm". Ship-in handlers: `staticHandler`, `randomSpreadHandler`, `orbitHandler`. Steer the whole swarm from the control thread with `handlerParam(index, value)` (indices 0..2 = centre) or place a note imperatively with `notePosition(...)`; both are bounded, allocation-free messages.

Instruments load from portable formats off the audio thread: `samplerVoice::loadSFZ(path, budget)` (SFZ region model in `dsp/sfzModel.hpp` / `dsp/sfzParser`; an instrument over its budget, 256 MB by default, is streamed: [docs/design/sampler_streaming.md](docs/design/sampler_streaming.md)), and `dx7SysEx::loadBank(path, bank)` → `fmVoice::setPatch(...)` (applied on the next note-on). What a sampled instrument remembers of the keys (key switches, #1471; round robin and choke groups, #1489) is a `SYNTH::keyboardState` that each synth, and each `DSP::sfzSampler`, keeps for itself, not part of the shared `samplerInstrument`. Every voice reads its channel's controllers live with `dspVoice::getController(n)` (#1472); the sampler's CC opcodes use that, and a `keyboardState` can start a voice from a controller. A region with a filter, filter or pitch EG or LFO (#1473) renders through `samplerVoice::renderShaped` (`DSP::biQuad`, modulation every 32 samples); the others keep the plain loop. Both get their audio from `samplerVoice::readLayer`, which copies the frames it needs, in the order they are played, to a small float buffer and interpolates from there (#1570). `synth::legato(...)` (C `yse_synth_legato`, #1474) is a legato mode for sampled voices: overlapping notes on a channel crossfade past the attack. `synth::mono(...)` and `synth::glide(...)` (C `yse_synth_mono` / `_glide`, #1588) play one note at a time and slide between notes, for every voice type: the core moves the pitch, `dspVoice::followsPitch()` says that a voice cannot follow (the sampler) and `restarts()` that it can start a note from the level it has (`SS_WANTSTORESTART`). The C API mirror lives in `c_api/include/yse_c/yse_synth.h` + `yse_instrument.h` (built-in voices / handlers only; custom C-side voices are deferred).

---

### Full Audio Signal Path

```
sound.play()
    └── DSP source (file buffer / dspSourceObject / patcher / synth voice pool)
         └── speed / pitch shifting
              └── user DSP chain (dspObject link list)
                   └── 3D attenuation + pan (distance, angle)  [per-voice with a position handler]
                        └── doppler pitch adjustment
                             └── occlusion low-pass filter
                                  └── channel insert chain (pre-fader, setDSP)
                                       └── channel volume / fader (tree)
                                            ├── aux sends ──→ return bus (makeReturn) ──┐
                                            │                   └── return insert (e.g. plate reverb)
                                            └── reverb blend  ◄─────────────────────────┘
                                                 └── device output (PortAudio / Oboe)
```

Channel routing (epic [#146](https://github.com/yvanvds/yse-soundengine/issues/146)): each `YSE::channel` carries an optional pre-fader **insert** chain (`setDSP`, a linked `dspObject` list) and up to N **aux sends** to **return buses** (`makeReturn` / `send` / `setSendLevel`). Returns are ordinary channels flagged as returns — they keep their own inserts and may send onward to other returns (the send graph must stay acyclic). Mix-grade effect modules for these slots live in `dsp/modules/` (`parametricEQ`, `compressor`, `chorus`, `plateReverb`, `morphingReverb`, `underWater`, `delay/feedbackDelay`).

---

### Key Architectural Patterns

| Pattern | Where used |
|---------|-----------|
| Interface + Implementation (pimpl) | `sound`, `channel`, `reverb`, `synth` — public API decoupled from audio-thread objects |
| Lock-free SPSC inbox | Main → audio handoff for new impls (no mutex on the audio path) |
| Manager singletons | `soundManager`, `channelManager`, `reverbManager`, `motifManager`, `scaleManager`, `playerManager`, `midifileManager` |
| Manager job templates | `managerSetupJob`/`managerDeleteJob` factor the common setup/delete-tick body across sound/channel/reverb |
| Singleton globals | `YSE::System()`, `YSE::Listener()`, `INTERNAL::Global()` |
| Single-threaded "slow pool" | Serialises file loads + manager setup/delete jobs |
| Chain of Responsibility | DSP `link()` — each processor hands buffer to next |
| Proximity blending | Reverb zones blended by listener distance |
| OBJECT-library + SHARED-library split | `yse_objects` consumed by both `yse` (DLL export) and `yse_tests` (direct linkage, full symbol visibility) |
| Atomic-swap callback bridge | C API wraps C++ callbacks with `YSE_C_CALLBACK` typedefs; no mutex on the audio path |
| `noexcept` destructor guard | `try`/`catch (...)` around every teardown body, reporting via `INTERNAL::EmitNoThrow` — the only log call a destructor may make |

---

## Demo Applications

**Location:** [Demo.Windows.Native/](Demo.Windows.Native/) — Windows-only (uses Windows console APIs and relies on RtMidi for MIDI demos).
22 demos (Demo00–Demo21) plus `Test01_Pitch` and a combined `Demo` executable that wires every page through `MenuTop.cpp`. Demo18–Demo21 are the synth & effects end-to-end showcases (issue #180); they read bundled assets from the optional content pack (issue #179) and degrade with a clear message when it is absent.

| Demo | Topic | Demo | Topic |
|------|-------|------|-------|
| Demo00 | Basic playback (`drone.ogg`) | Demo11 | Virtual I/O |
| Demo01 | Sound properties | Demo12 | AudioTest |
| Demo02 | 3D positioning | Demo13 | Patcher synthesis |
| Demo03 | Virtual sounds | Demo14 | Load patcher from JSON |
| Demo04 | Channel mixer | Demo15 | Audio device restart |
| Demo05 | Reverb zones | Demo16 | MIDI device output |
| Demo06 | Device enumeration | Demo17 | MIDI patcher |
| Demo07 | DSP source | Demo18 | FM + MIDI keyboard (DX7 bank) |
| Demo08 | Occlusion | Demo19 | SFZ piano (sustain pedal) |
| Demo09 | Streaming | Demo20 | Swarm (orbiting notes) |
| Demo10 | File position | Demo21 | Mixer (insert chain + send/return reverb) |
| Test01_Pitch | Pitch test | | |

Each standalone executable is generated from a per-target `main_<Demo>.cpp` produced by `configure_file()` against `cmake/demo_main.cpp.in`. Shared menu/page infrastructure lives in the `yse_demo_common` static library.

---

## Tests (`Tests/`)

**Framework:** [doctest](https://github.com/doctest/doctest) v2.4.11 vendored at `dependencies/doctest/doctest.h`.
**Scale:** ~7000 TEST_CASEs across ~318 `.cpp` files.
**Build gate:** `YSE_BUILD_TESTS=ON` (default OFF — demos and Android library builds are unaffected).
**Plan:** [Tests/TEST_PLAN.md](Tests/TEST_PLAN.md) (the 2.0 phased roadmap, kept as history, and how the suite runs today).

All test files compile into a single executable (`yse_tests`) — except on Android where it's built as `libyse_tests.so` loaded by a NativeActivity APK (`Tests/Android/`). Both variants link `yse_objects` directly, bypassing the DLL boundary so internal symbols are reachable without `API` annotations.

```
Tests/
  main.cpp                            # doctest entry point
  test_sanity.cpp                     # smoke test
  Android/                            # Gradle wrapper → NativeActivity APK
  support/
    audio_helpers.hpp                 # makeBuffer, measureRms, peakBinIndex, …
    null_device.hpp                   # engineInit / engineInitWithAudio helpers
    alloc_probe.{hpp,cpp}             # Replaced operator new/new[]; ProbeScope counts RT-path allocations on the arming thread
    test_alloc_probe.cpp              # Self-test: the probe must see every allocation shape it claims to, and only its own thread
    stepped_atomic.hpp                # Runs one side of a lock-free hand-over between two steps of the other (#1604, #1606, #1607)
    together.hpp                      # Runs two functions at the same moment on two threads, again and again (#1699)
    temp_root.hpp                     # tempRoot(): this process's own scratch folder; use it, never temp_directory_path() (#1505)
    test_tsan_runtime.cpp             # TSan only: destroying a locked mutex must not wedge the runtime (#1263)
    android_asset_bridge.cpp          # Extracts assets/fixtures/ to internal data path
    fixtures/
      test_mono_44100.wav             # 244 B mono PCM, 100 frames, all zero: not for tests of a level (#1494)
      test_type0.mid                  # 41 B Type-0 MIDI
  channel/  clip/   clock/     dsp/      integration/  internal/  io/      listener/
  midi/     music/  patcher/   python/   reverb/       sound/     synth/   system/   utils/
```

### Per-suite CTest entries

`Tests/CMakeLists.txt` registers **53 CTest entries** on Linux (52 without `YSE_ENABLE_PYTHON`, which `yse_tests_python` needs; the entries are desktop-only — on Android the APK runs the suite). CTest is the entry point — running `yse_tests` with no `--test-suite=` / `--test-case=` filter is refused (#712; `YSE_TESTS_ALLOW_MONOLITHIC=1` overrides), and `yse_tests_monolithic_refused` pins that refusal.

- `yse_unit_tests` — the catchall: every suite except the ones that drive `System::close()` / `initOffline()`, mutate process-global engine state, or need a device, which each run in their own process.
- Per-suite entries with CTest labels, e.g. `yse_tests_patcher`, `_patcher_concurrency`, `_channel`, `_rendergolden` (bit-exact multi-worker mix, #857), `_sendstress`, `_synth*`, `_lifecycle`, `_logsafety`, `_devicelayer`, `_offlinesession`, `_devicerefresh`, `_capilowcov` / `_capilowcovlife` / `_close_interleaving`, `_clock`, `_clip`, `_probe`, `_contentpack`.
- `yse_tests_integration` (label `integration`) runs in the default ctest set (since 948e1c77); its cases that need a real audio device return early when none opens, so it passes headless. `ctest --preset tests-debug -L integration` runs it alone.
- `yse_tests_temp_root` fails for a test that uses `temp_directory_path()` directly, or if a run leaves scratch files behind (#1505).

### Audio-thread allocation probe

`Tests/support/alloc_probe` replaces the global `operator new` / `new[]` and counts calls inside a `ProbeScope` (~150 scopes across ~110 test files assert a path does not allocate). On MinGW the test binary links the C++ runtime statically so libc++'s own allocations bind to the replacement (#697); the count is `thread_local` and a scope arms only its own thread (#701), so probed code must run on the arming thread. `yse_tests_probe` fails if either property is lost.

### Test fixture path

Exposed via `YSE_TEST_FIXTURES_DIR` compile definition:
- Desktop: `${CMAKE_CURRENT_SOURCE_DIR}/support/fixtures`
- Android: `/data/user/0/net.attrx.yse.tests/files/fixtures` (populated by `android_asset_bridge.cpp` extracting from APK assets at startup)

---

## Benchmarks (`Bench/`)

**Framework:** google-benchmark, fetched at tag `v1.9.0`.
**Build gate:** `YSE_BUILD_BENCHMARKS=ON`.
**CI:** `.github/workflows/benchmark.yml` runs on push to master/dev and PRs to master; results are pushed to the orphan `bench-history` branch (never merged into mainline) so historical bench data accumulates without polluting `dev`/`master`.

Layout:
```
Bench/
  dsp/         (bench_buffer, bench_delay, bench_filters, bench_math, bench_oscillators, bench_reverb,
               bench_plate_reverb, bench_va_voice, bench_string_voice, bench_modal_voice, bench_reed_voice, bench_wavetable_voice, bench_drum_voice, bench_grain_player, bench_matrix_fm_voice,
               bench_sampler_voice, bench_fm_voice)
  internal/    (bench_mpmcqueue)
  patcher/     (bench_patcher, bench_patcher_voice)
  integration/ (bench_mixing, bench_synth_effects, bench_render_heavy, bench_yse_dsl)
  support/     (bench_helpers.hpp)
```

Per-voice benches carry a `sineVoice` baseline and the macro scenarios run offline via `System().renderOffline(blocks)` (#181). `bench_render_heavy` (#857) sweeps heavy scenes over the render worker count through `INTERNAL::Global().setRenderWorkerCount()`, pairs with the bit-exact golden test `Tests/channel/test_render_golden.cpp`, and reports a `serial` counter (#861). Protocol and baselines: [docs/design/render_scheduler.md](docs/design/render_scheduler.md); how to run: [Bench/README.md](Bench/README.md).

---

## Documentation (`documentation/`)

**Tooling:** Doxygen (CI pins 1.17.0; `WARN_AS_ERROR = FAIL_ON_WARNINGS`) → XML → Sphinx + Breathe + sphinx-book-theme → HTML.
**Output:** [github.io/yse-soundengine/](https://yvanvds.github.io/yse-soundengine/) (deployed by `documentation.yml` on push to master; the same job builds with warnings-as-errors on dev PRs and pushes, #868).

```
documentation/
  Doxyfile                         # Doxygen config (XML output → source/_doxygen/xml/)
  requirements.txt                 # Sphinx + Breathe + sphinx-book-theme (upper-bounded; breathe exact-pinned)
  Makefile / make.bat              # `make html`, `make sphinx`, `make doxygen`, `make serve`
  source/
    conf.py                        # Reads VERSION from YseEngine/system.hpp (PR #89); renders the patcher object reference;
                                   # the `dsp-classes` directive lists each category's DSP classes and their objects (#1174)
    _data/                         # patcher_objects.json (metadata snapshot) + patcher_notes/<slug>.rst (long-form notes, #997)
    index.rst                      # Landing page
    intro/                         # install, hello_sound, mental_model, sessions_and_devices, threading
    tutorials/                     # 16 pages: sounds, 3D, channels, reverb, synths/voices/instruments,
                                   # mixing, per-note 3D, patcher (5 pages), clocks and clips
    patcher/                       # Patcher guide: 14 pages (messages, realtime, subpatchers, host_io, time,
                                   # data, files, gui, midi, extending, c_api, file_format, api, building)
      objects/                     # Per-category object reference, rendered from _data/patcher_objects.json + _data/patcher_notes/
    live_coding/                   # Live-coding DSL
    api/                           # 16 grouped Breathe pages + index (core, sounds, channels, dsp, dsp_modules,
                                   # effects, synth, devices, midi, music, clips, patcher, player, types, utils, c_api),
                                   # and dsp_classes: the DSP classes guide, one example per patcher category (#1174)
    upgrading.rst                  # 2.4 → 3.0 upgrade guide
```

The version string in `conf.py` is auto-synced from `YseEngine/system.hpp` so the published docs always match the released library.

---

## Vendored / Fetched Dependencies

| Library | Source | Used for |
|---------|--------|---------|
| PortAudio headers | `dependencies/portaudio/include/` | Windows-specific extension headers not shipped by the MSYS2 package; the library itself comes from the system |
| RtMidi (prebuilt) | `dependencies/rtmidi/` | `RtMidi.h` 4.0.0 + the matching `.lib` files for the legacy Visual Studio project only; the CMake build never uses them (#1418) |
| RtMidi 6.0.0 | FetchContent (`cmake/YseRtMidi.cmake`, Linux and Windows with `YSE_STATIC_RTMIDI=ON`, the default) | `RtMidi.cpp` built as a static library, linked into `libyse`. Linux: PIC, ALSA (+ JACK when found), symbols kept local: the archive's by `--exclude-libs`, and RtMidi.h's inline members and typeinfo emitted into YSE's objects by the version script `cmake/YseRtMidiLocal.map` (#1420). Windows: WinMM; nothing is exported, as RtMidi.h marks nothing `dllexport` |
| libsndfile (prebuilt) | `dependencies/libsndfile/`, `dependencies/libsndfile64/` | Headers + import libs for the legacy Visual Studio projects only; the CMake build uses the system libsndfile on desktop |
| libsndfile 1.2.2 | FetchContent (Android only) | WAV-only static build, no external codec libs |
| Oboe 1.9.3 | FetchContent (Android only) | Audio I/O — AAudio with OpenSL ES fallback |
| nlohmann/json | `YseEngine/utils/json.hpp` (vendored single header) | Patcher `DumpJSON` / `ParseJSON`, object state, `.dict`/`.array` JSON |
| pybind11 v2.13.6 | FetchContent (`cmake/YsePython.cmake`, only with `YSE_ENABLE_PYTHON=ON`) | The embedded `yse` Python module |
| doctest 2.4.11 | `dependencies/doctest/doctest.h` | Single-header C++ test framework (MIT) |
| google-benchmark 1.9.0 | FetchContent (when `YSE_BUILD_BENCHMARKS=ON`) | Benchmarks |
