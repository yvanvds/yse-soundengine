#!/usr/bin/env python3
"""Syntax-check the engine and test TUs as Windows code, on Linux (#1389).

PR CI has no Windows job (windows.yml runs on pushes to dev, #1266), so a
change that only breaks the Windows build lands on dev before anything sees
it. #1387 was one: <windows.h> in a test header let wingdi.h's RELATIVE macro
clobber an enumerator in sound/sound.hpp. Most breakage of that kind is in the
preprocessor and the headers, and it shows up without linking or running
anything.

This script compiles every YseEngine/ and Tests/ TU with
`clang++ --target=x86_64-w64-mingw32 -fsyntax-only` against the mingw-w64
headers and libstdc++. The TU list and each TU's flags come from the
compile_commands.json of a normal Linux configure with YSE_BUILD_TESTS=ON, so
a source added to YSE_TEST_SOURCES or the engine is checked without editing
anything here. Per-file definitions (PORTAUDIO_BACKEND, LIBSOUNDFILE_BACKEND,
YSE_REPO_ROOT) come along with it, and so does RtMidi's include directory: the
configure fetches the pinned RtMidi.h that Windows compiles against too
(YSE_STATIC_RTMIDI, #1418).

What it does not cover: MSYS2 clang64 builds against libc++, and this uses the
distribution's mingw libstdc++, so a libc++-only error still waits for
windows.yml. Nothing is linked, and the Linux configure decides the flags, so
a Windows-only CMake branch is not exercised either.

Toolchain:
  Ubuntu: apt-get install clang mingw-w64-x86-64-dev g++-mingw-w64-x86-64-win32
          (plus cmake, git, pkg-config, portaudio19-dev, libsndfile1-dev,
          libasound2-dev for the configure step)
  Other:  any mingw-w64 sysroot clang can use, passed with --sysroot.
  Use the Win32 thread model libstdc++. With the posix one (winpthreads, the
  only one Fedora ships) std::thread::native_handle() is a pthread_t, not the
  HANDLE that libc++ and MSVC give, so internal/thread.cpp fails there and
  nowhere else.

Third-party headers that live straight in the host's /usr/include
(sndfile.h, sndfile.hh, portaudio.h) are symlinked into a private directory
that is searched after the mingw headers (-idirafter), so no glibc header can
stand in for a Windows one. Other include directories outside the repo, the
ones pkg-config adds, are moved behind the mingw headers in the same way.

Usage, from the repo root:
  python3 tools/ci-linux/mingw_syntax_check.py              # configure + check
  python3 tools/ci-linux/mingw_syntax_check.py --jobs 10 --filter Tests/patcher
  python3 tools/ci-linux/mingw_syntax_check.py --sysroot /path/to/mingw/sysroot

Exit status: 0 when every TU passes, 1 when a TU fails, 2 when the setup is
broken: the toolchain, the configure step, a missing host header or
compile_commands.json (a probe TU checks the toolchain first, so an
environment problem is reported as one and not as 600 failing TUs).
"""

from __future__ import annotations

import argparse
import concurrent.futures
import json
import os
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
TARGET = "x86_64-w64-mingw32"

# Headers the TUs take from the host's own include root, where they sit next
# to glibc. Only these are made visible; a missing one is a setup error.
HOST_HEADERS = ("sndfile.h", "sndfile.hh", "portaudio.h")
HOST_INCLUDE_ROOTS = (Path("/usr/local/include"), Path("/usr/include"))
# Mixed-case spellings of Windows SDK headers the sources use. A new one shows
# up as "'X.h' file not found": add it here (or include the lowercase name).
CASE_ALIASES = {"Windows.h": "windows.h"}

# Arguments that produce output or dependency files; a syntax-only run drops
# them. The ones in TAKES_VALUE consume the next argument too.
DROP = {"-c", "-MD", "-MMD"}
TAKES_VALUE = {"-o", "-MF", "-MT", "-MQ"}
# Flags that mean something only for an ELF build (or instrument one) and
# that the mingw target would reject or warn about.
DROP_PREFIX = ("-fPIC", "-fpic", "-fPIE", "-fpie", "--coverage", "-fprofile-", "-fsanitize")

PROBE = """\
#include <windows.h>
#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <sndfile.hh>
#include "portaudio.h"
int probe() { std::string s("x"); std::mutex m; return (int)s.size() + RELATIVE; }
"""


class SetupError(Exception):
    """The environment is broken, not the code: main() turns it into exit 2."""


def configure(build_dir: Path) -> None:
    cmd = [
        "cmake", "-S", str(REPO), "-B", str(build_dir),
        "-DYSE_BUILD_TESTS=ON", "-DCMAKE_EXPORT_COMPILE_COMMANDS=ON",
        # The TUs see the RtMidi.h of the pinned release, the header Windows
        # compiles against (#1418). Spelled out, so a build dir configured
        # with OFF earlier does not keep the system header from its cache.
        "-DYSE_STATIC_RTMIDI=ON",
    ]
    print("+ " + shlex.join(cmd), flush=True)
    try:
        result = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    except OSError as e:  # no cmake on PATH
        raise SetupError(f"cannot run cmake: {e}") from e
    if result.returncode != 0:
        print(result.stdout)
        raise SetupError("CMake configure failed (are portaudio19-dev, libsndfile1-dev "
                         "and libasound2-dev installed, and can git reach GitHub?)")


def stage_host_headers(dest: Path) -> None:
    for name in HOST_HEADERS:
        for root in HOST_INCLUDE_ROOTS:
            found = root / name
            if found.is_file():
                # Fedora's multilib sndfile.h is a wrapper that picks
                # sndfile-64.h through glibc's <bits/wordsize.h>. Take the
                # 64-bit header itself.
                wide = found.with_name(f"{found.stem}-64{found.suffix}")
                if wide.is_file() and "bits/wordsize.h" in found.read_text(errors="replace"):
                    found = wide
                (dest / name).symlink_to(found)
                break
        else:
            raise SetupError(f"{name} not found under {', '.join(map(str, HOST_INCLUDE_ROOTS))}; "
                             "install the -dev package that ships it")
    # Windows looks headers up case-insensitively and system.cpp includes
    # <Windows.h>; mingw-w64 ships only windows.h. Searched after the mingw
    # headers, so this only answers the spelling the sysroot lacks.
    for spelling, real in CASE_ALIASES.items():
        (dest / spelling).write_text(f"#include <{real}>\n")


def inside(path: Path, roots: list[Path]) -> bool:
    return any(path == r or r in path.parents for r in roots)


def retarget(args: list[str], src: Path, own_dirs: list[Path], extra: list[str]) -> list[str]:
    """Turn one compile_commands entry into a mingw syntax-only command."""
    out: list[str] = []
    it = iter(args[1:])  # args[0] is the host compiler
    for a in it:
        if a in DROP or a == str(src) or a.startswith(DROP_PREFIX):
            continue
        if a in TAKES_VALUE:
            next(it, None)
            continue
        if a.startswith("-o") and len(a) > 2:
            continue
        # An include dir outside the repo and the build dir came from
        # pkg-config. Search it after the mingw headers, never before them.
        m = re.fullmatch(r"(-I|-isystem)(.*)", a)
        if m:
            d = m.group(2) or next(it, "")
            if not inside(Path(d).resolve(), own_dirs):
                out += ["-idirafter", d]
            else:
                out += [m.group(1), d] if m.group(1) == "-isystem" else ["-I" + d]
            continue
        out.append(a)
    if src.suffix != ".c" and not any(a.startswith("-std=") for a in out):
        # clang's default, and what the presets build with: pin it so a
        # different clang can't move the check to another dialect.
        out.append("-std=gnu++17")
    lang = ["-x", "c"] if src.suffix == ".c" else ["-x", "c++"]
    return [*extra, *out, *lang, str(src)]


def load_tus(build_dir: Path, pattern: str | None) -> list[tuple[Path, list[str]]]:
    db = build_dir / "compile_commands.json"
    if not db.is_file():
        raise SetupError(f"{db} missing after configure")
    seen: dict[Path, list[str]] = {}
    for entry in json.loads(db.read_text()):
        src = Path(entry["directory"], entry["file"]).resolve()
        rel = src.relative_to(REPO).as_posix() if REPO in src.parents else None
        if rel is None or not rel.startswith(("YseEngine/", "Tests/")):
            continue  # generated sources in the build dir, dependencies/
        if pattern and not re.search(pattern, rel):
            continue
        args = entry.get("arguments") or shlex.split(entry["command"])
        seen.setdefault(src, args)  # the same file in two targets: check once
    return sorted(seen.items())


def run(cmd: list[str], cwd: Path) -> tuple[int, str]:
    r = subprocess.run(cmd, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    return r.returncode, r.stdout


def main() -> int:
    # sys.exit("message") would exit 1, the status of a failing TU (#1454).
    try:
        return check()
    except SetupError as e:
        print(f"error: {e}: this is a setup problem, not a code problem", file=sys.stderr)
        return 2


def check() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--build-dir", type=Path, default=REPO / "build-mingw-check",
                    help="CMake build dir for the Linux configure (default: build-mingw-check)")
    ap.add_argument("--clang", default=os.environ.get("CLANGXX", "clang++"))
    ap.add_argument("--sysroot", help="mingw-w64 sysroot, when clang can't find the installed one")
    ap.add_argument("--jobs", "-j", type=int, default=os.cpu_count() or 2)
    ap.add_argument("--filter", help="regex on the repo-relative path: check only matching TUs")
    ap.add_argument("--no-configure", action="store_true",
                    help="reuse the build dir's compile_commands.json as it is")
    ns = ap.parse_args()

    if shutil.which(ns.clang) is None:
        print(f"error: {ns.clang} not found", file=sys.stderr)
        return 2
    build_dir = ns.build_dir.resolve()
    if not ns.no_configure:
        configure(build_dir)

    with tempfile.TemporaryDirectory(prefix="yse-mingw-") as tmp:
        host = Path(tmp, "host-include")
        host.mkdir()
        stage_host_headers(host)
        extra = [ns.clang, f"--target={TARGET}", "-fsyntax-only", "-w"]
        if ns.sysroot:
            extra.append(f"--sysroot={ns.sysroot}")
        extra += ["-idirafter", str(host)]

        # Probe the toolchain first. If this fails the environment is broken,
        # not the code, and the job should say so instead of failing every TU.
        probe = Path(tmp, "probe.cpp")
        probe.write_text(PROBE)
        rc, log = run([*extra, "-std=gnu++17",
                       "-I", str(REPO / "dependencies/portaudio/include"), str(probe)], REPO)
        if rc != 0:
            print(log)
            print("error: the mingw-w64 toolchain probe failed: this is a setup problem, "
                  "not a code problem", file=sys.stderr)
            return 2

        tus = load_tus(build_dir, ns.filter)
        if not tus:
            print("error: no YseEngine/ or Tests/ TUs in compile_commands.json", file=sys.stderr)
            return 2
        own = [REPO.resolve(), build_dir]
        jobs = [(src, retarget(args, src, own, extra)) for src, args in tus]
        n_tests = sum(1 for src, _ in tus if src.relative_to(REPO).parts[0] == "Tests")
        print(f"checking {len(jobs)} TUs ({n_tests} Tests/, {len(jobs) - n_tests} YseEngine/) "
              f"as {TARGET}, {ns.jobs} at a time", flush=True)

        start = time.monotonic()
        failed: list[tuple[Path, str]] = []
        with concurrent.futures.ThreadPoolExecutor(max_workers=ns.jobs) as pool:
            futures = {pool.submit(run, cmd, build_dir): src for src, cmd in jobs}
            for fut in concurrent.futures.as_completed(futures):
                rc, log = fut.result()
                if rc != 0:
                    failed.append((futures[fut], log))
        elapsed = time.monotonic() - start

    for src, log in sorted(failed):
        print(f"\n=== FAIL {src.relative_to(REPO)} ===\n{log}", end="")
    print(f"\n{len(jobs) - len(failed)}/{len(jobs)} TUs pass as {TARGET} ({elapsed:.0f} s)")
    if failed:
        print("A failure here is a Windows build break: a <windows.h> macro (RELATIVE, ERROR, "
              "min/max, near/far) or a _WIN32-only branch. See #1389.")
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
