# Workflow gates: background

Why the gates in [CLAUDE.md](../CLAUDE.md) are set up as they are, and what
their results mean. CLAUDE.md holds the rules. Read this file when a gate
fails in a way you don't understand, or before you change a gate.

## clang-tidy baseline

43 distinct findings existed across `YseEngine/` and `Tests/` on 2026-09-28.
2 of them are in headers, and one is an analyzer path that ends in vendored
doctest. #426 widened `HeaderFilterRegex` so that headers in subdirectories are
checked, and #573 cleared the ~280 findings that this brought up. Count distinct
file:line pairs, not output lines.

## Slow gates run at the PR

Of 33 issues worked in December 2026, 26 ran the full suite, 25 the Windows
gate and 18 mingw-check, and the assembled branch then ran them again (#1740).
So they run once per PR, with narrow exceptions per issue. The price: a fault
that only a slow gate sees, such as a threading bug on Windows, shows up at the
PR, and the commit has to be found by running the failing test per commit.

## mingw-check

It is the check of PR CI's `windows-headers.yml`, run in the
`tools/ci-linux/Dockerfile.mingw` image with podman or docker. The first run
builds the image. It compiles every engine and test TU as Windows code, so it
is the only local gate that sees a source CMake builds only on Linux: #1445's
`<dlfcn.h>` passed every other gate, the Windows VM included (#1452).

It takes about 2 minutes at `CMAKE_BUILD_PARALLEL_LEVEL=10`, which also sets its
`--jobs`. Exit 1 is a failing TU. Exit 2 is a setup problem, not a code result:
no podman or docker, the image build, the toolchain probe, the CMake configure,
a missing host header or a missing `compile_commands.json`.

## The Windows gate

It builds and runs ctest in MSYS2 CLANG64, in the local `win11-test` VM reset to
a snapshot (see `~/claude-config/scripts/win11-vm/README.md`). Every run is a
full build of about 12 minutes. Where the VM does not exist, `windows.yml` on
`dev` is the backstop.

PR CI only syntax-checks against mingw headers. The VM's packages are newer than
those of `windows.yml`, and it has a real audio device. So this gate catches what
the Linux gates and CI miss (#1396, #1397, #1398).

The VM is one machine shared by every lane and session. Runs queue on
`~/.cache/win11-test.lock`.

## Memory and lanes

The `heavy-run --mem` numbers in CLAUDE.md were measured at
`CMAKE_BUILD_PARALLEL_LEVEL=10` over 280 runs, one gate per job. Without that
variable ninja takes every core in every lane.

The first build in a new lane is a full build of `build-tests/` (~2.5 GB).
Later batches reuse it, because lane worktrees persist. Lanes share the
`yse-ci-mingw` image, and each worktree keeps the mingw gate's configure in its
own `build-mingw-container/`. Tests run on the null device and the offline
engine, so lanes share no audio hardware.
