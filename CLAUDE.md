# CLAUDE.md

Workflow rules for Claude Code sessions on the YSE Sound Engine. Read at
session start. [PROJECT_OVERVIEW.md](PROJECT_OVERVIEW.md) maps the codebase;
read only the section you need (see Reading).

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
6. **Analyze before committing.** `python yse.py check` runs clang-tidy on the
   changed files; `python yse.py analyze <file>` runs it on one. Clear every
   **new** finding in modified code, with a fix or with a focused
   `// NOLINT(check-name): why` when the check is genuinely wrong for that
   line. Don't fix older findings in passing. The `fix-issues` skill governs
   how to triage findings.
7. **Build the docs when they change.** A commit that touches
   `documentation/`, a patcher object's metadata macros, or its notes under
   `documentation/source/_data/patcher_notes/` runs `python yse.py docs`
   (Doxygen + Sphinx `-W`, the CI docs job) and must build cleanly. The
   `conf.py` patcher-notes rules, such as no mention of Max, run only there,
   and `test`, `analyze` and `format` never run them (#1201).

## Reading

Every call sends the whole context again, so what you read early is paid for
until the end.

- Find the symbol first (grep), then read the part around it, about 150 lines
  at a time. Don't print whole files over 300 lines, or several files in one
  command.
- Look at a diff or a commit with `--stat` first, then only the files you need.
- Don't read again what is still in your context and has not changed.
- `PROJECT_OVERVIEW.md` is 130 KB. List its sections with
  `grep -n '^##' PROJECT_OVERVIEW.md` and read only the one for your subsystem,
  with `cut -c1-1500` because its lines are long. Skip it when the issue already
  names the files. This also holds where a skill says to read the overview.
- Send long output to a file and read only the part you need.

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
python yse.py check --suites dsp # the quick gates in one call; prints only failures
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

## Workflow

Read by the global `/work-issues` skill and its per-issue workers.

- Integration branch: `dev` (`master` is release-only).
- Background, exit codes and reasons for the gates:
  [docs/workflow_gates.md](docs/workflow_gates.md). Read it only when a gate
  fails in a way you don't understand.
- Gates per issue, before its commit. These replace the full suite that
  `/work-issue` asks for by default:
  - `python yse.py check --suites <a,b>`: clang-format as CI runs it, the
    `tests-debug` build, clang-tidy on the changed files, and the suites you
    name. Name the suites with the new tests and those of the code's direct
    users, not of its folder (`ctest --test-dir build-tests -N` lists them).
    It takes the changed files from git, so run it before the commit; after
    it, add `--base HEAD~1`. When you changed a header, also name a `.cpp` that
    includes it, next to the other changed files.
    Run it when the work is ready, not after every edit; while iterating, build
    and run one test case.
  - `python yse.py docs` when the diff reaches `documentation/`, a patcher
    object's metadata or its notes.
- Slow gates are for the PR. Per issue, run one only in these cases:
  - `python yse.py test`: the diff touches `YseEngine/internal/`, a DSP base
    class, the managers, the build or the test harness. When you are unsure
    which suites a change affects, name more suites instead.
  - the Windows gate: the diff touches a compiler or platform `#if`, file
    access, audio or MIDI device code, `cmake/`, `CMakePresets.json`, or a
    `CMakeLists.txt` (not for just a source file added to a list). Threading or
    timing alone is not a reason.
  - `python yse.py mingw-check`: never per issue.
- Gates per PR, once on its last commit before pushing, for a serial chunk too:
  `python yse.py test`; `python yse.py mingw-check` when the diff reaches
  `YseEngine/`, `Tests/`, `cmake/` or a `CMakeLists.txt`; and the Windows gate
  when the diff reaches code Windows compiles. A gate that already ran on that
  same commit counts. A fix after a red gate or red CI runs the failed gate
  again. When one is red, find the commit by running the failing test per
  commit.
- mingw-check: exit 1 is a failing TU, 2 a setup problem.
- The Windows gate, only where the local `win11-test` VM exists:
  `~/claude-config/scripts/win11-vm/msys2-run.sh python yse.py test`. Code
  Windows compiles is `YseEngine/`, `Tests/`, `Bench/`, `cmake/`,
  `CMakeLists.txt` and `CMakePresets.json`; docs-, Python- or Android-only diffs
  skip the gate. About 12 minutes. Expect 52 tests. Exit 124 is a timeout and
  125 a VM or setup failure, not a test result.

### Parallel

- max-lanes: 2
- Env for parallel runs: `CMAKE_BUILD_PARALLEL_LEVEL=10`.
- Setup: none. The first build in a new lane is a full one.
- Memory: 4G (`heavy-run --mem` for `yse.py check`, `yse.py test`, a build or a
  benchmark). Others: TSan 5G, ASan 3G, `yse.py docs` 2G, clang-tidy 2G,
  mingw-check 2G. Give each gate its own `heavy-run`. The Windows gate reserves
  for its VM itself.
- Isolation: lanes share no audio hardware. Timing-sensitive suites (deadlines,
  real-time threads, ctest `TIMEOUT`s) can fail under the load of a second lane:
  re-run alone before blame-hunting. Run the sanitizer presets in a lane only
  when the issue needs them.
- The Windows gate's VM is shared by every lane and session, and runs queue.
  Start it after the Linux gates pass, not while iterating.
- No CPU-load stress runs (busy loops beside the tests) unless a timing bug
  can't be verified without one. Keep those to a few minutes and report them.
