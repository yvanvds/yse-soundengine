# CLAUDE.md

Workflow rules for Claude Code sessions on the YSE Sound Engine. Read at
session start. Pair with [PROJECT_OVERVIEW.md](PROJECT_OVERVIEW.md).

## How we work

1. **Issues first.** Every bug, feature, or enhancement is filed as a
   GitHub issue *before* code is written. Branch from `dev` as
   `<issue-number>-<short-slug>` and PR back to `dev`. `dev` is the
   integration branch; periodic PRs from `dev` to `master` cut releases.
   The only exception is a trivial doc fix.
2. **Tests where sensible** (not dogmatically). DSP nodes, the C API
   surface, lifecycle/threading code, and reverb get tests first. Demos
   and one-off scripts don't need tests. The broader plan lives in
   [Tests/TEST_PLAN.md](Tests/TEST_PLAN.md).
3. **Real-time discipline.** Code on the audio callback path must not
   allocate, lock, or block on I/O. Never trade audio-thread speed for
   stylistic cleanliness — see the `fix-issues` skill for the project
   stance.
4. **Don't modify vendored deps.** Anything under `dependencies/` or
   `build*/_deps/` is read-only. File upstream issues where appropriate.
5. **Layered structure.** Engine internals → C API → bindings/demos.
   `YseEngine/c_api/` is the only entry point for FFI consumers. Keep
   `PROJECT_OVERVIEW.md` current after structural changes.
6. **Analyze before committing.** Run `python yse.py analyze <changed-files>`
   on the files touched in a commit and address any **new** findings. The
   project's [.clang-tidy](.clang-tidy) baseline keeps the noise floor low
   (43 distinct pre-existing findings across `YseEngine/` and `Tests/`,
   measured 2026-09-28 — 2 of them in headers, one an analyzer path ending
   in vendored doctest — don't fix in passing). #426 widened the
   `HeaderFilterRegex` so subdirectory headers are checked, and the ~280
   header findings that surfaced were cleared by #573. Judge by distinct
   file:line, not raw line count. New findings in *modified* code should be cleared
   before the commit, fixing or with a focused `// NOLINT(check-name): why`
   when the check is genuinely wrong for that line. The `fix-issues` skill
   governs how to triage findings.
7. **Build the docs when they change.** A commit that touches
   `documentation/`, a patcher object's metadata macros, or its notes under
   `documentation/source/_data/patcher_notes/` runs `python yse.py docs`
   (Doxygen + Sphinx `-W`, the CI docs job) and must build cleanly. The
   `conf.py` patcher-notes rules, such as no mention of Max, run only there,
   and `test`, `analyze` and `format` never run them (#1201).

## Issue templates

The `.github/ISSUE_TEMPLATE/` directory defines four forms: **bug**,
**feature**, **enhancement**, and **task**. Blank issues are disabled —
every new issue picks a template. The bug form has a "Real-time /
audio-thread path?" checkbox so RT-critical bugs are easy to filter.

## Layer taxonomy

The templates ask which area of the codebase an issue touches. The
canonical terms are:

- `engine` — Core lifecycle, scene, sound objects, manager threading
- `dsp` — DSP nodes, channels, mixing, reverb
- `audio-io` — PortAudio backends, output devices, file loading
- `midi` — MIDI device I/O, MIDI file playback
- `music` — Music primitives, generative player, scales/chords
- `c-api` — C API surface in `YseEngine/c_api/`
- `tests` — doctest suite + benchmarks + demos
- `android` — NDK, Oboe, Gradle/APK
- `infra` — CMake/presets, `yse.py`, CI, docs

These are informational dropdowns, not enforced labels — maintainers
apply repository labels at triage.

## Running locally

Requires CMake ≥ 3.20 and one of: Windows (MSYS2 Clang64 or MSVC), Linux
(gcc/clang), or the Android NDK toolchain. The Python wrapper drives
every preset:

```powershell
python yse.py build              # debug preset
python yse.py build --release    # release preset
python yse.py build --python     # debug + embedded-Python live-coding (YSE_ENABLE_PYTHON, desktop only)
python yse.py test               # tests-debug preset + ctest
python yse.py test --python      # tests-debug-python preset + ctest (runs the embedded-interpreter suite)
python yse.py test --sanitizer asan   # tests-asan (Linux) / tests-asan-windows preset + ctest
python yse.py test --sanitizer tsan   # tests-tsan preset + ctest (Linux/clang only)
python yse.py bench              # bench preset (Release) + run yse_benchmarks; --filter <regex>
python yse.py run Demo00         # run a demo from build-debug/bin/
python yse.py analyze            # clang-tidy
python yse.py format             # clang-format -i
python yse.py docs               # Doxygen + Sphinx -W, the CI docs job (patcher-notes rules included)
python yse.py mingw-check        # the CI mingw-w64 syntax check, in a podman/docker image (--native on Ubuntu)
python yse.py coverage           # gcovr (Linux) / llvm-cov (Windows)
```

CTest is the test entry point. Running `yse_tests` bare refuses to start
(#712): with no filter it would put the suites that drive
`System::close()` / `initOffline()` back into one process, which faults
mid-run and can leave a `yse_tests.exe` that blocks the next link. Narrow
a direct run with `--test-suite=<name>` / `--test-case=<pattern>`
(`YSE_TESTS_ALLOW_MONOLITHIC=1` overrides the refusal). On Windows, TSan
runs through `tools/ci-linux/Dockerfile.sanitizers`. Benchmarks: see
[Bench/README.md](Bench/README.md).

See [README.md](README.md) and [PROJECT_OVERVIEW.md](PROJECT_OVERVIEW.md)
for the full toolchain matrix.

## Boundaries

- **Don't** push to `master` without confirmation.
- **Don't** skip hooks (`--no-verify`) or bypass signing.
- **Don't** modify vendored sources under `dependencies/` or
  `build*/_deps/`.
- **Don't** allocate, lock, or block on audio-thread paths.
- **Don't** broaden scope on a bug fix — no opportunistic refactors, no
  surrounding cleanup, no abstractions for hypothetical use.
- **Do** prefer `yse.py` over hand-rolled `cmake` invocations so the
  presets stay the source of truth.

## Memory

There is a Claude Code memory store for this project under
`~/.claude/projects/d--yse-soundengine/memory/`. It captures durable
preferences and project facts that survive between sessions.

## Workflow

Read by the global `/work-issues` skill and its per-issue workers.

- Integration branch: `dev` (`master` is release-only).
- Gates per issue, before its commit. These replace the full suite that
  `/work-issue` asks for by default:
  - the clang-format check exactly as `format.yml` runs it (clang-format
    22.1.4):
    `find YseEngine Tests \( -name '*.cpp' -o -name '*.hpp' -o -name '*.h' \) -print0 | xargs -0 clang-format --style=file --dry-run --Werror`;
  - `python yse.py analyze` on the changed files;
  - the new tests, and every suite the change can affect:
    `cmake --build build-tests`, then
    `ctest --test-dir build-tests -R '^yse_tests_(sound|dsp)$' --output-on-failure`
    (one ctest entry per suite; `ctest --test-dir build-tests -N` lists them).
    Go by who uses the changed code, not by its folder. Run all of
    `python yse.py test` when that is unclear, or when the change is in shared
    code (`YseEngine/internal/`, a DSP base class, the managers, the build or
    the test harness);
  - `python yse.py docs` when the diff reaches `documentation/`, a patcher
    object's metadata or its notes;
  - the Windows gate below, only when the change is platform-sensitive:
    threading or timing, file access, audio or MIDI devices, compiler or
    platform `#if`s, `cmake/`, `CMakePresets.json`, or a `CMakeLists.txt`
    (not for just a source file added to a list).
- Gates per PR, once on its last commit before pushing, for a serial chunk too:
  `python yse.py test`; `python yse.py mingw-check` when the diff reaches
  `YseEngine/`, `Tests/`, `cmake/` or a `CMakeLists.txt`; and the Windows gate
  when the diff reaches code Windows compiles. A gate that already ran on that
  same commit counts. A fix after a red gate or red CI runs the failed gate
  again. When one is red, find the commit by running the failing test per
  commit.
- The mingw gate is PR CI's `windows-headers.yml` check, run in the
  `tools/ci-linux/Dockerfile.mingw` image with podman or docker (the first run
  builds the image). It compiles every engine and test TU as Windows code, so
  it is the only local gate that sees a source CMake builds only on Linux:
  #1445's `<dlfcn.h>` passed every other gate, the Windows VM included
  (#1452). About 2 minutes at `CMAKE_BUILD_PARALLEL_LEVEL=10`, which also sets
  its `--jobs`. Exit 1 is a failing TU; 2 is a setup problem (no podman or
  docker, the image build, the toolchain probe, the CMake configure, a missing
  host header or `compile_commands.json`), not a code result.
- The Windows gate, only where the local `win11-test` VM exists (see
  `~/claude-config/scripts/win11-vm/README.md`; elsewhere `windows.yml` on
  `dev` stays the backstop): `~/claude-config/scripts/win11-vm/msys2-run.sh
  python yse.py test`. Code Windows compiles is `YseEngine/`, `Tests/`,
  `Bench/`, `cmake/`, `CMakeLists.txt` and `CMakePresets.json`; docs-, Python-
  or Android-only diffs skip the gate. It builds
  and runs ctest in MSYS2 CLANG64 in a VM reset to a snapshot, so it takes
  about 12 minutes (a full build every run). Expect 47 tests. Exit 124 is a
  timeout and 125 a VM or setup failure, not a test result. PR CI only
  syntax-checks against mingw headers, the VM's packages are newer than
  `windows.yml`'s, and it has a real audio device, so this gate catches what
  the Linux gates and CI miss (#1396, #1397, #1398).

### Parallel

- max-lanes: 2
- Env for parallel runs: `CMAKE_BUILD_PARALLEL_LEVEL=10`. Without it ninja
  takes every core in every lane.
- Setup: none. The first `python yse.py test` in a new lane is a full build
  of `build-tests/` (~2.5 GB); later batches reuse it, because lane worktrees
  persist. Lanes share the `yse-ci-mingw` image, and each worktree keeps the
  mingw gate's configure in its own `build-mingw-container/`.
- Memory: 4G (`heavy-run --mem` for `yse.py test`, a build or a benchmark).
  Others: TSan 5G, ASan 3G, `yse.py docs` 2G, clang-tidy 2G, mingw-check
  2G. Measured at `CMAKE_BUILD_PARALLEL_LEVEL=10` over 280 runs, one gate
  per job: give each gate its own `heavy-run`. The Windows gate reserves for
  its VM itself.
- Isolation: tests run on the null device and the offline engine, so lanes
  share no audio hardware. Timing-sensitive suites (deadlines, real-time
  threads, ctest `TIMEOUT`s) can fail under the load of a second lane: re-run
  alone before blame-hunting. Run the sanitizer presets in a lane only when
  the issue needs them.
- The Windows gate's VM is one machine shared by every lane and session: runs
  queue on `~/.cache/win11-test.lock`. Run it once per PR (and for a
  platform-sensitive issue once on its commit), after the Linux gates pass, not
  while iterating.
- No CPU-load stress runs (busy loops beside the tests) unless a timing bug
  can't be verified without one. Keep those to a few minutes and report them.
