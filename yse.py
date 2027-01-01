#!/usr/bin/env python3
"""YSE Sound Engine — development workflow CLI.

Wraps cmake --preset / ctest --preset calls so you don't need to remember
preset names or build-directory paths.  On Windows run via:

    python yse.py <command>

On Unix you can also chmod +x yse.py and use ./yse.py <command>.

All commands print the underlying cmake/ctest invocation before running it,
so the behaviour is fully transparent.  Exit codes from the underlying tool
are propagated unchanged.
"""

import argparse
import concurrent.futures
import contextlib
import datetime
import fnmatch
import importlib.util
import io
import json
import os
import platform
import re
import shutil
import subprocess
import sys
import tarfile
import urllib.error
import urllib.request
import zipfile
from pathlib import Path

ROOT = Path(__file__).parent.resolve()
IS_WINDOWS = platform.system() == "Windows"

# Anchored to the exact form in YseEngine/system.hpp so we never edit the wrong
# constant. Captures: (prefix)(major).(minor).(patch)(suffix)
VERSION_RE = re.compile(
    r'^(\s*const\s+std::string\s+VERSION\s*=\s*")'
    r'(\d+)\.(\d+)\.(\d+)'
    r'("\s*;\s*)$',
    re.MULTILINE,
)
VERSION_FILE = ROOT / "YseEngine" / "system.hpp"
REPO_URL = "https://github.com/yvanvds/yse-soundengine"
# Runtime packages of the Linux archive: its README and the release notes.
LINUX_RUNTIME_DEPS = ROOT / "docs" / "release-notes" / "linux-runtime-deps.md"

# ---------------------------------------------------------------------------
# Helpers
# ---------------------------------------------------------------------------

def _print_cmd(cmd, cwd=None):
    if cwd:
        print(f"+ cd {cwd}", flush=True)
    print("+", " ".join(str(c) for c in cmd), flush=True)


def run(cmd, cwd=None):
    """Print and run *cmd*, exiting with the child's return code on failure."""
    _print_cmd(cmd, cwd)
    result = subprocess.run(cmd, cwd=str(cwd) if cwd else None)
    if result.returncode != 0:
        sys.exit(result.returncode)


# Windows caps an entire process command line at 32767 characters
# (CreateProcess), and exceeding it fails the spawn outright with
# "[WinError 206] The filename or extension is too long" — no partial work.
# POSIX allows far more (ARG_MAX, typically megabytes) but is not unlimited
# either, so both platforms get batched; only the budget differs.  See #598.
MAX_CMDLINE = 30000 if IS_WINDOWS else 120000


def _cmdline_cost(arg):
    """Characters *arg* is worth on a command line: the text, the separating
    space, and headroom for the quotes the platform may add around it."""
    return len(str(arg)) + 3


def batch_args(prefix, arguments, limit=MAX_CMDLINE):
    """Split ``prefix + arguments`` into command lines shorter than *limit*.

    Every batch repeats *prefix* and carries a slice of *arguments*.  An
    argument too long to fit even alone still gets its own batch rather than
    being dropped — a hopeless command line is better than a silently skipped
    file.  Returns a list of command lists (never empty when *arguments* is
    non-empty).
    """
    prefix = [str(c) for c in prefix]
    base = sum(_cmdline_cost(c) for c in prefix)
    batches = []
    current = []
    size = base
    for arg in arguments:
        arg = str(arg)
        cost = _cmdline_cost(arg)
        if current and size + cost > limit:
            batches.append(prefix + current)
            current = []
            size = base
        current.append(arg)
        size += cost
    if current:
        batches.append(prefix + current)
    return batches


def run_batched(prefix, arguments, cwd=None):
    """Run ``prefix + arguments`` over as many batches as the command-line
    limit requires.

    Only valid for tools whose per-argument work is independent (clang-format
    -i, clang-tidy): splitting the list must not change the result.  Every
    batch runs even if an earlier one failed, so a failure part-way through
    still reports the remaining files; the first non-zero return code is then
    propagated, matching ``run``.
    """
    batches = batch_args(prefix, arguments)
    total = len(batches)
    failure = 0
    for index, batch in enumerate(batches, start=1):
        count = len(batch) - len(prefix)
        if cwd:
            print(f"+ cd {cwd}", flush=True)
        label = f" [batch {index}/{total}]" if total > 1 else ""
        print("+", " ".join(str(c) for c in prefix),
              f"<{count} file(s)>{label}", flush=True)
        result = subprocess.run(batch, cwd=str(cwd) if cwd else None)
        if result.returncode != 0 and failure == 0:
            failure = result.returncode
    if failure:
        sys.exit(failure)


# ctest rewrites Testing/Temporary/LastTest.log — the only place the per-test
# output of a run survives — on every invocation.  For an intermittent failure
# that is fatal to diagnosis: the run that destroys the evidence is the re-run
# you start to see whether it reproduces.  Both occurrences of the #738
# yse_unit_tests flake were lost exactly that way, leaving LastTestsFailed.log
# naming the entry and no assertion text to blame-hunt from.  Every ctest
# invocation in this script therefore goes through run_ctest, which copies the
# failing run's logs somewhere no later run can reach before propagating the
# exit code.
CTEST_LOG_NAMES = ("LastTest.log", "LastTestsFailed.log", "CTestCostData.txt")


def test_preset_build_dir(preset):
    """Return the build directory ``ctest --preset <preset>`` runs in.

    Resolved from CMakePresets.json (test preset → configure preset →
    binaryDir) rather than hard-coded, because the names do not follow from
    each other: tests-debug builds in build-tests, and coverage-windows shares
    build-coverage with coverage.  Returns None if the preset, its configure
    preset, or the binaryDir cannot be resolved.
    """
    try:
        with open(ROOT / "CMakePresets.json", "r", encoding="utf-8") as f:
            presets = json.load(f)
    except (OSError, json.JSONDecodeError):
        return None
    configure = next(
        (p.get("configurePreset") for p in presets.get("testPresets", [])
         if p.get("name") == preset),
        None,
    )
    binary_dir = next(
        (p.get("binaryDir") for p in presets.get("configurePresets", [])
         if p.get("name") == configure),
        None,
    )
    if not binary_dir:
        return None
    return Path(binary_dir.replace("${sourceDir}", str(ROOT)))


def archive_ctest_logs(preset):
    """Copy the ctest logs of *preset*'s build dir out of Testing/Temporary/.

    Returns the archive directory, or None when there was nothing to copy.
    The archive lands in Testing/failures/ inside the same build directory, so
    it is covered by the existing .gitignore rules and removed by `yse.py
    clean` along with the build tree.
    """
    build_dir = test_preset_build_dir(preset)
    if build_dir is None:
        return None
    temp_dir = build_dir / "Testing" / "Temporary"
    sources = [temp_dir / name for name in CTEST_LOG_NAMES]
    sources = [p for p in sources if p.is_file()]
    if not sources:
        return None

    stamp = datetime.datetime.now().strftime("%Y%m%d-%H%M%S")
    parent = build_dir / "Testing" / "failures"
    dest = parent / f"{preset}-{stamp}"
    # Two failures inside the same second would otherwise land on top of each
    # other, which is the exact loss this function exists to prevent.
    counter = 2
    while dest.exists():
        dest = parent / f"{preset}-{stamp}-{counter}"
        counter += 1
    dest.mkdir(parents=True)
    for src in sources:
        shutil.copy2(src, dest / src.name)
    return dest


# The archived LastTest.log is tens of thousands of lines (the presets pass
# --duration=true, so every test case prints), and the question it has to
# answer first is one line long: did the failing assertion fail *only* in the
# monolithic yse_unit_tests entry, or also in the isolated entry that runs the
# same suite on its own?  Monolithic-only is the cross-suite / load-flake shape
# (#298, #304, #352, #834 — the one #738 archive that caught the flake); a
# failure that also shows in the isolated entry is ordinary deterministic
# breakage.  summarize_ctest_log answers it so the archive is triaged at a
# glance instead of by hand.
_CTEST_ENTRY_RE = re.compile(r"^\d+/\d+ Test: (\S+)")
_CTEST_SUITE_FILTER_RE = re.compile(r'"--test-suite=([^"]*)"')
_DOCTEST_SUITE_RE = re.compile(r"^TEST SUITE:\s+(.*)$")
_DOCTEST_CASE_RE = re.compile(r"^TEST CASE:\s+(.*)$")
_DOCTEST_ASSERT_RE = re.compile(r"^(.+?):(\d+): (?:FATAL )?ERROR: ")
_SUMMARY_LINE_MAX = 300


def _clip(line):
    """Shorten *line* for the summary; the full text stays in LastTest.log."""
    if len(line) <= _SUMMARY_LINE_MAX:
        return line
    return line[:_SUMMARY_LINE_MAX] + f" ... [{len(line)} chars, see LastTest.log]"


def _entry_ran(entry, case_name, suite):
    """Whether a ctest entry demonstrably executed *case_name*.

    Either doctest printed the case (entries run with --duration=true print
    every case), or the entry's --test-suite filter selects the case's suite.
    """
    if case_name in entry["cases"]:
        return True
    return suite is not None and any(fnmatch.fnmatchcase(suite, pattern)
                                     for pattern in entry["suites"])


class _CtestLogParser:
    """Line-by-line reader of a ctest LastTest.log.

    Builds ``entries``: ctest entry name -> {"asserts": [(location, case,
    [lines])], "last_case": str, "cases": {case names printed}, "suites":
    [--test-suite= patterns]}, plus ``case_suite``: case name -> the TEST
    SUITE doctest printed above it.
    """

    def __init__(self):
        self.entries = {}
        self.case_suite = {}
        self.current = None
        self.case = None
        self.suite = None
        self.pending = None  # assertion whose `values:` lines are collected

    def feed(self, line):
        m = _CTEST_ENTRY_RE.match(line)
        if m:
            self._start_entry(m.group(1))
        elif self.current is None:
            return
        elif line.startswith("Command:"):
            self._command(line)
        elif line.startswith("====="):
            self.suite = None  # every doctest block restates its suite, if any
        elif self._suite(line) or self._case(line) or self._assert(line):
            return
        elif self.pending is not None:
            self._continuation(line)

    def _start_entry(self, name):
        self.current = self.entries.setdefault(
            name, {"asserts": [], "last_case": None, "cases": set(), "suites": []})
        self.case = self.suite = self.pending = None

    def _command(self, line):
        m = _CTEST_SUITE_FILTER_RE.search(line)
        # A --test-case filter narrows the suite filter to an unknown subset,
        # so such an entry only counts for the cases it printed.
        if m and "--test-case=" not in line:
            self.current["suites"] = [s for s in m.group(1).split(",") if s]

    def _suite(self, line):
        m = _DOCTEST_SUITE_RE.match(line)
        if m:
            self.suite = m.group(1).strip()
        return m is not None

    def _case(self, line):
        m = _DOCTEST_CASE_RE.match(line)
        if m is None:
            return False
        self.case = m.group(1).strip()
        self.current["last_case"] = self.case
        # --duration=true makes doctest print every case it runs, pass or
        # fail, so this is the set of cases the entry actually executed.
        self.current["cases"].add(self.case)
        if self.suite is not None:
            self.case_suite[self.case] = self.suite
        self.pending = None
        return True

    def _assert(self, line):
        m = _DOCTEST_ASSERT_RE.match(line)
        if m is None:
            return False
        location = f"{Path(m.group(1)).name}:{m.group(2)}"
        self.pending = [line.strip()]
        self.current["asserts"].append((location, self.case, self.pending))
        return True

    def _continuation(self, line):
        if line.startswith("  ") and line.strip():
            self.pending.append(line.strip())
        else:
            self.pending = None


def _read_failed_entries(failed_log):
    """Entry names from a LastTestsFailed.log (``<index>:<name>`` per line)."""
    if failed_log is None or not Path(failed_log).is_file():
        return []
    lines = Path(failed_log).read_text(encoding="utf-8",
                                       errors="replace").splitlines()
    return [n for n in (l.partition(":")[2].strip() for l in lines) if n]


def _verdict(parser, name, location, case_name, failed_in):
    """One line classifying a failing assertion against the other entries."""
    others = sorted(failed_in[location] - {name})
    if others:
        return (f"    -> also failed in: {', '.join(others)} (reproduces "
                "outside this entry: likely deterministic)")
    suite = parser.case_suite.get(case_name)
    passed_in = sorted(n for n, e in parser.entries.items()
                       if n != name and _entry_ran(e, case_name, suite))
    if passed_in:
        return (f"    -> failed ONLY here; the same case passed in "
                f"{', '.join(passed_in)}: cross-suite interference or a "
                "load-dependent race (see #738)")
    return ("    -> no other entry ran this case, so there is no isolated run "
            "to compare against")


def _format_entry(parser, name, failed_in):
    """Summary lines for one failing ctest entry."""
    out = ["", f"== {name}"]
    entry = parser.entries.get(name)
    if entry is None:
        return out + ["  (entry not found in LastTest.log)"]
    if not entry["asserts"]:
        # No assertion: a crash, a hang killed by the timeout, or a failed
        # pass-regex.  The last case started is where to look.
        return out + ["  no doctest assertion captured (crash, timeout, or "
                      "pass-regex failure?)",
                      f"  last TEST CASE started: {entry['last_case']}"]
    # One block per location: a CHECK inside a loop can fail thousands of
    # times, and the first occurrence plus a count is what a reader needs.
    by_location = {}
    for location, case_name, lines in entry["asserts"]:
        by_location.setdefault(location, []).append((case_name, lines))
    for location, hits in by_location.items():
        case_name, lines = hits[0]
        out.append(f"  TEST CASE: {case_name}")
        out.extend(f"    {_clip(l)}" for l in lines)
        if len(hits) > 1:
            out.append(f"    (+{len(hits) - 1} more failure(s) at {location})")
        out.append(_verdict(parser, name, location, case_name, failed_in))
    return out


def summarize_ctest_log(last_test_log, failed_log=None):
    """Return a short plain-text triage of a failing ctest run.

    *last_test_log* is ctest's LastTest.log; *failed_log* its optional
    LastTestsFailed.log, which is the authoritative list of failing entries —
    an entry can fail without any doctest assertion (crash, timeout, a failed
    pass-regex).
    """
    parser = _CtestLogParser()
    text = Path(last_test_log).read_text(encoding="utf-8", errors="replace")
    for line in text.splitlines():
        parser.feed(line)

    failed_entries = _read_failed_entries(failed_log) or [
        n for n, e in parser.entries.items() if e["asserts"]]

    # Where did each assertion location fail?  Keyed by location, not by test
    # case name, so the same CHECK is matched across entries.
    failed_in = {}
    for name, entry in parser.entries.items():
        for location, _, _ in entry["asserts"]:
            failed_in.setdefault(location, set()).add(name)

    out = [f"Failing ctest entries: {', '.join(failed_entries) or '(none found)'}"]
    for name in failed_entries:
        out.extend(_format_entry(parser, name, failed_in))
    return "\n".join(out) + "\n"


def run_ctest(preset):
    """Print and run ``ctest --preset <preset>``.

    On success this behaves exactly like ``run``.  On failure the run's logs
    are archived (see archive_ctest_logs) before the child's return code is
    propagated, so an intermittent failure stays diagnosable after the
    confirming re-run has overwritten Testing/Temporary/ (#738).  A triage
    summary (see summarize_ctest_log) is written next to them and printed.
    """
    cmd = ["ctest", "--preset", preset]
    _print_cmd(cmd)
    result = subprocess.run(cmd)
    if result.returncode == 0:
        return
    dest = archive_ctest_logs(preset)
    if dest is None:
        print("\nctest failed and no Testing/Temporary/ logs were found to "
              "preserve.", flush=True)
    else:
        print(f"\nctest failed — logs preserved in {dest}", flush=True)
        print("  Testing/Temporary/ is overwritten by the next ctest run; "
              "this copy is not.", flush=True)
        write_ctest_summary(dest)
    sys.exit(result.returncode)


def write_ctest_summary(archive_dir):
    """Write summary.txt into *archive_dir* and echo it; never raises.

    The summary is a convenience on top of the archive: a parse problem must
    not replace the test run's exit code with a Python traceback.
    """
    log = Path(archive_dir) / "LastTest.log"
    if not log.is_file():
        return
    try:
        summary = summarize_ctest_log(log, Path(archive_dir) / "LastTestsFailed.log")
        (Path(archive_dir) / "summary.txt").write_text(summary, encoding="utf-8")
    except Exception as exc:  # deliberate catch-all: see docstring
        print(f"  (could not summarize the failure: {exc})", flush=True)
        return
    print("\n" + summary, flush=True)


def run_to_file(cmd, output_path, cwd=None):
    """Print and run *cmd*, writing stdout to output_path."""
    _print_cmd(cmd, cwd)
    print(f"  (stdout → {output_path})", flush=True)
    with open(output_path, "w") as f:
        result = subprocess.run(cmd, stdout=f, cwd=str(cwd) if cwd else None)
    if result.returncode != 0:
        sys.exit(result.returncode)


def _check_json_report(path):
    """Exit with an error unless *path* is a non-empty, parseable JSON file."""
    path = Path(path)
    if not path.exists() or path.stat().st_size == 0:
        print(f"error: {path} is empty — the report generator wrote nothing.")
        sys.exit(1)
    try:
        with open(path, "r", encoding="utf-8") as f:
            json.load(f)
    except (json.JSONDecodeError, UnicodeDecodeError) as exc:
        print(f"error: {path} is not valid JSON: {exc}")
        sys.exit(1)


def _demo_exe(name):
    """Return the Path to a demo executable in the debug build."""
    suffix = ".exe" if IS_WINDOWS else ""
    return ROOT / "build-debug" / "bin" / (name + suffix)


# ---------------------------------------------------------------------------
# Subcommands
# ---------------------------------------------------------------------------

def cmd_build(args):
    preset = "release" if args.release else "debug"
    if args.python:
        preset += "-python"
    # The presets carry no -D for the optional content pack, so append the
    # opt-in cache variables on top of the preset when requested. --install
    # implies --fetch: installing an un-assembled pack would ship only the
    # committed CC0 seed, which is never what a user asking to install wants.
    configure = ["cmake", "--preset", preset]
    if args.content_pack is not None or args.install_content_pack:
        configure.append("-DYSE_FETCH_CONTENT_PACK=ON")
    if args.content_pack:
        configure.append("-DYSE_CONTENT_PACK_SELECT=" + ";".join(args.content_pack))
    if args.install_content_pack:
        configure.append("-DYSE_INSTALL_CONTENT_PACK=ON")
    run(configure)
    run(["cmake", "--build", "--preset", preset])


def cmd_test(args):
    sanitizer = getattr(args, "sanitizer", None)
    if getattr(args, "host_audio", False) and sanitizer != "tsan":
        print("error: --host-audio only applies to --sanitizer tsan.")
        sys.exit(1)
    if sanitizer:
        # Sanitizer gates. The two presets scope differently (CMakePresets.json):
        #   - tests-asan (Linux) is the #229 patcher concurrency gate: its test
        #     preset filters to the patcher suite, the send/return stress tests,
        #     the sample streaming suite (#1477) and the synth voices made from a
        #     patch (#1480).
        #   - tests-tsan (Linux) is the engine-wide race gate since #824: the
        #     whole ctest set bar a short exclude list (the monolithic
        #     yse_unit_tests and the content-pack suite).
        #
        # TSan stays Linux-only: MSYS2 Clang64 ships no ThreadSanitizer runtime
        # at all. ASan does ship, and issue #671 made the test binary linkable
        # under it, so Windows gets its own preset — it runs the whole ctest set
        # rather than the Linux ASan gate's patcher filter, and adds
        # -fsized-deallocation so new-delete-type-mismatch is observable there
        # (issue #662). Windows ASan has no leak detector either way.
        if IS_WINDOWS and sanitizer == "tsan":
            print("error: --sanitizer tsan requires Linux/clang (MSYS2 Clang64 "
                  "ships no ThreadSanitizer runtime); use --sanitizer asan on "
                  "Windows.")
            sys.exit(1)
        if sanitizer == "asan":
            preset = "tests-asan-windows" if IS_WINDOWS else "tests-asan"
            test_preset = preset
        else:
            preset = "tests-tsan"
            # Same build and filter as CI's tests-tsan gate (issue #1219). A
            # desktop's PortAudio can reach a live PipeWire server, and the
            # uninstrumented libasound / libpipewire / libspa then report
            # races TSan can't order. tests-tsan-local hides the server, so the
            # run matches CI's device-less runners. tests-tsan-host
            # (--host-audio) keeps the server and drives a real stream. Both
            # load tools/tsan/host-audio.supp. CI runs
            # `ctest --preset tests-tsan` directly and uses neither.
            test_preset = ("tests-tsan-host" if getattr(args, "host_audio", False)
                           else "tests-tsan-local")
        run(["cmake", "--preset", preset])
        run(["cmake", "--build", "--preset", preset])
        run_ctest(test_preset)
        return

    # The ctest run includes yse_tests_integration (label `integration`): it
    # has not been DISABLED since 948e1c77, and its device-dependent cases
    # return early when no audio device opens, so it is headless-safe.
    preset = "tests-debug-python" if args.python else "tests-debug"
    run(["cmake", "--preset", preset])
    run(["cmake", "--build", "--preset", preset])
    run_ctest(preset)


def cmd_bench(args):
    run(["cmake", "--preset", "bench"])
    run(["cmake", "--build", "--preset", "bench"])

    suffix = ".exe" if IS_WINDOWS else ""
    exe = ROOT / "build-bench" / "bin" / ("yse_benchmarks" + suffix)
    if not exe.exists():
        print(f"error: {exe} not found after build.")
        sys.exit(1)

    cmd = [str(exe)]
    if args.filter:
        cmd.append(f"--benchmark_filter={args.filter}")
    if args.json:
        cmd.append("--benchmark_format=json")
    cmd.extend(args.extra)

    # Working dir = bin/ so libyse.dll / libyse.so is found alongside the
    # binary, matching how Tests/ runs.
    bin_dir = exe.parent
    _print_cmd([exe.name] + cmd[1:], cwd=bin_dir)
    result = subprocess.run(cmd, cwd=str(bin_dir))
    sys.exit(result.returncode)


def _cmd_coverage_linux():
    run(["cmake", "--preset", "coverage"])
    run(["cmake", "--build", "--preset", "coverage"])
    run_ctest("coverage")

    if shutil.which("gcovr") is None:
        print("\nNote: gcovr not found — skipping coverage report generation.")
        print("Install: pip install gcovr  or  sudo apt install gcovr")
        return

    report = ROOT / "coverage.xml"
    # The --exclude-*-branches flags must match the gcovr invocation in
    # .github/workflows/build.yml, otherwise local and CI coverage disagree.
    # They drop gcov's implicit exception-unwind / never-entered edges, which
    # are not reachable by any test and otherwise dominate the condition
    # coverage figure.  See #416.
    run([
        "gcovr",
        "--root", str(ROOT),
        "--filter", "./YseEngine/",
        "--filter", "./Tests/",
        "--exclude-throw-branches",
        "--exclude-unreachable-branches",
        "--sonarqube",
        "--output", str(report),
    ])
    print(f"\nCoverage report written to {report}")
    print(f"SonarQube property: sonar.coverageReportPaths={report.name}")


def _cmd_coverage_windows():
    for tool in ("llvm-profdata", "llvm-cov"):
        if shutil.which(tool) is None:
            print(f"error: {tool} not found on PATH.")
            print("These ship with the MSYS2 Clang64 compiler package:")
            print("  pacman -S mingw-w64-clang-x86_64-clang")
            sys.exit(1)

    build_dir = ROOT / "build-coverage"
    profdata = build_dir / "coverage.profdata"
    test_exe = build_dir / "bin" / "yse_tests.exe"
    report = ROOT / "coverage-llvm.json"

    run(["cmake", "--preset", "coverage-windows"])
    run(["cmake", "--build", "--preset", "coverage-windows"])

    # LLVM_PROFILE_FILE controls where the instrumented binary writes its raw
    # profile data.  %p expands to PID, keeping per-process files distinct.
    os.environ["LLVM_PROFILE_FILE"] = str(build_dir / "coverage-%p.profraw")
    run_ctest("coverage-windows")

    profraw_files = sorted(build_dir.glob("coverage-*.profraw"))
    if not profraw_files:
        print("error: no .profraw files found after running tests.")
        sys.exit(1)

    # One .profraw per test process, so this list is unbounded in the same way
    # the format/analyze file lists are (#598).  Chunking is not an option here
    # — a merge must see every input at once — so the paths go through
    # llvm-profdata's --input-files response file instead of argv.
    profraw_list = build_dir / "profraw-files.txt"
    profraw_list.write_text(
        "".join(f"{f}\n" for f in profraw_files), encoding="utf-8")
    run(["llvm-profdata", "merge", "-sparse",
         f"--input-files={profraw_list}", "-o", str(profdata)])

    # llvm-cov export writes the JSON to stdout; redirect to report file.
    # SonarQube ingests this via sonar.cfamily.llvm-cov.reportPath.
    #
    # Do NOT pass --format=json here: `export` emits JSON by default and its
    # --format option only accepts text/lcov (json is a `show`/`report` value).
    # Passing it made llvm-cov exit 1 with "Cannot find option named 'json'!"
    # *after* the expensive configure/build/ctest steps had already run.  See
    # #567.
    run_to_file(
        ["llvm-cov", "export",
         str(test_exe),
         f"--instr-profile={profdata}",
         str(ROOT / "YseEngine"),
         str(ROOT / "Tests")],
        output_path=str(report),
    )

    # llvm-cov can exit 0 having written nothing useful (bad filter paths, a
    # future flag rename).  Fail loudly here rather than leaving a truncated
    # report for SonarQube to silently ingest as "no coverage".
    _check_json_report(report)

    print(f"\nCoverage report written to {report}")
    print(f"SonarQube property: sonar.cfamily.llvm-cov.reportPath={report.name}")


def cmd_coverage(args):
    if IS_WINDOWS:
        _cmd_coverage_windows()
    else:
        _cmd_coverage_linux()


def cmd_run(args):
    demo = args.demo
    exe = _demo_exe(demo)
    if not exe.exists():
        print(f"error: {exe} not found.")
        print(f"Run 'python yse.py build' first, then try again.")
        sys.exit(1)

    # Demos reference audio via hardcoded paths ("../../TestResources/..."),
    # so they must be launched from build-debug/bin/.
    bin_dir = exe.parent
    _print_cmd([exe.name], cwd=bin_dir)
    result = subprocess.run([str(exe)], cwd=str(bin_dir))
    sys.exit(result.returncode)


def cmd_debug(args):
    demo = args.demo
    exe = _demo_exe(demo)
    if not exe.exists():
        print(f"error: {exe} not found.")
        print(f"Run 'python yse.py build' first, then try again.")
        sys.exit(1)

    if shutil.which("lldb") is None:
        print("error: lldb not found on PATH.")
        if IS_WINDOWS:
            print("Install: pacman -S mingw-w64-clang-x86_64-lldb")
        else:
            print("Install: sudo apt install lldb  (or equivalent)")
        sys.exit(1)

    bin_dir = exe.parent
    run(["lldb", str(exe)], cwd=bin_dir)


def cmd_clean(args):
    dirs_to_remove = [
        ROOT / "build",
        ROOT / "build-debug",
        ROOT / "build-tests",
        ROOT / "build-coverage",
        ROOT / "build-bench",
        ROOT / "build-tools",
        ROOT / "build-tools-release",
        ROOT / "build-debug-python",
        ROOT / "build-python",
        ROOT / "build-tests-python",
    ]
    files_to_remove = [
        ROOT / "coverage.xml",
        ROOT / "coverage-llvm.json",
    ]

    existing = [p for p in dirs_to_remove + files_to_remove if p.exists()]

    if not existing:
        print("Nothing to clean.")
        return

    if not args.yes:
        print("Will delete:")
        for p in existing:
            kind = "dir " if p.is_dir() else "file"
            print(f"  [{kind}] {p}")
        answer = input("Continue? [y/N] ").strip().lower()
        if answer != "y":
            print("Aborted.")
            return

    for p in existing:
        print(f"Removing {p}")
        if p.is_dir():
            shutil.rmtree(p)
        else:
            p.unlink()

    print("Done.")


def cmd_analyze(args):
    # Find compile_commands.json. Prefer build-tests because it includes both
    # engine and test sources; build-debug omits the Tests/ targets and would
    # fail clang-tidy on test files with "doctest/doctest.h not found".
    candidates = [
        ROOT / "build-tests" / "compile_commands.json",
        ROOT / "build-debug" / "compile_commands.json",
        ROOT / "build" / "compile_commands.json",
    ]
    compile_commands_dir = None
    for c in candidates:
        if c.exists():
            compile_commands_dir = c.parent
            break

    if compile_commands_dir is None:
        print("error: compile_commands.json not found.")
        print("Run 'python yse.py build' first to generate it.")
        sys.exit(1)

    clang_tidy = shutil.which("clang-tidy")
    sonar_scanner = shutil.which("sonar-scanner")

    if clang_tidy:
        target = getattr(args, "target", None)
        if target:
            target_path = Path(target)
            if not target_path.is_absolute():
                target_path = (ROOT / target_path).resolve()
            if not target_path.exists():
                print(f"error: target {target} not found.")
                sys.exit(1)
            if target_path.is_file():
                if target_path.suffix != ".cpp":
                    print(f"error: target {target} is not a .cpp file.")
                    sys.exit(1)
                files = [target_path]
            else:
                files = sorted(target_path.rglob("*.cpp"))
        else:
            files = []
            for d in [ROOT / "YseEngine", ROOT / "Tests"]:
                if d.exists():
                    files.extend(sorted(d.rglob("*.cpp")))

        if not files:
            if target:
                print(f"No .cpp files found under {target}.")
            else:
                print("No .cpp files found under YseEngine/ or Tests/.")
            return

        if sonar_scanner:
            print(f"Note: sonar-scanner is also on PATH ({sonar_scanner}) "
                  "and provides a deeper analysis including SonarCloud upload.\n")

        # Batched: the full file list is already ~19 KB of argv and growing,
        # and clang-tidy treats each translation unit independently, so
        # splitting the list cannot change the findings.  See #598.
        run_batched([clang_tidy, f"-p={compile_commands_dir}"],
                    [str(f) for f in files])

    elif sonar_scanner:
        print("clang-tidy not found — falling back to sonar-scanner (heavier analysis).")
        run([sonar_scanner])

    else:
        print("Neither clang-tidy nor sonar-scanner found on PATH.")
        if IS_WINDOWS:
            print("  Windows (MSYS2/Clang64):")
            print("    pacman -S mingw-w64-clang-x86_64-clang-tools-extra")
        else:
            print("  Debian/Ubuntu:  sudo apt install clang-tidy")
            print("  Fedora/RHEL:    sudo dnf install clang-tools-extra")
        sys.exit(1)


def cmd_dump_patcher_meta(args):
    # Configures + builds the dump_patcher_meta executable in its own
    # build dir (build-tools/) so it doesn't collide with the demo/test
    # presets, then runs it and writes the JSON snapshot consumed by the
    # Sphinx documentation hook. Uses a dedicated build dir so toggling
    # YSE_BUILD_TOOLS doesn't force a reconfigure of the normal debug
    # build.
    build_dir = ROOT / "build-tools"
    run([
        "cmake", "-S", str(ROOT), "-B", str(build_dir),
        "-G", "Ninja",
        "-DCMAKE_BUILD_TYPE=Debug",
        "-DYSE_BUILD_TOOLS=ON",
    ])
    run(["cmake", "--build", str(build_dir), "--target", "dump_patcher_meta"])

    suffix = ".exe" if IS_WINDOWS else ""
    exe = build_dir / "bin" / ("dump_patcher_meta" + suffix)
    if not exe.exists():
        print(f"error: {exe} not found after build.")
        sys.exit(1)

    out_path = Path(args.output) if args.output else (
        ROOT / "documentation" / "source" / "_data" / "patcher_objects.json"
    )
    if not out_path.is_absolute():
        out_path = (ROOT / out_path).resolve()
    out_path.parent.mkdir(parents=True, exist_ok=True)

    _print_cmd([exe.name, str(out_path)], cwd=exe.parent)
    result = subprocess.run([str(exe), str(out_path)], cwd=str(exe.parent))
    if result.returncode != 0:
        sys.exit(result.returncode)
    print(f"\nPatcher metadata snapshot written to {out_path}")


def cmd_check_sfz(args):
    # A Release build of its own, beside the Debug build-tools/: it decodes and
    # plays whole libraries.
    build_dir = ROOT / "build-tools-release"
    run([
        "cmake", "-S", str(ROOT), "-B", str(build_dir),
        "-G", "Ninja",
        "-DCMAKE_BUILD_TYPE=Release",
        "-DYSE_BUILD_TOOLS=ON",
    ])
    run(["cmake", "--build", str(build_dir), "--target", "check_sfz"])

    exe = build_dir / "bin" / ("check_sfz" + (".exe" if IS_WINDOWS else ""))
    cmd = [str(exe)] + [str(Path(p).resolve()) for p in args.paths]
    if args.json:
        cmd += ["--json", str(Path(args.json).resolve())]
    _print_cmd(cmd, cwd=exe.parent)
    sys.exit(subprocess.run(cmd, cwd=str(exe.parent)).returncode)


def cmd_render_voice(args):
    # Shares the Release build of check-sfz.
    build_dir = ROOT / "build-tools-release"
    run([
        "cmake", "-S", str(ROOT), "-B", str(build_dir),
        "-G", "Ninja",
        "-DCMAKE_BUILD_TYPE=Release",
        "-DYSE_BUILD_TOOLS=ON",
    ])
    run(["cmake", "--build", str(build_dir), "--target", "render_voice"])

    exe = build_dir / "bin" / ("render_voice" + (".exe" if IS_WINDOWS else ""))
    cmd = [str(exe), args.type, str(Path(args.folder).resolve()), "--rate", str(args.rate)]
    for setting in args.set:
        cmd += ["--set", setting]
    _print_cmd(cmd, cwd=exe.parent)
    sys.exit(subprocess.run(cmd, cwd=str(exe.parent)).returncode)


def cmd_docs(args):
    # Same two steps as the "Build (Doxygen + Sphinx)" job in
    # .github/workflows/documentation.yml, so the conf.py checks (the
    # patcher-notes forbidden-word rule among them) fail here before CI.
    # See #1201.
    docs_dir = ROOT / "documentation"
    doxygen = shutil.which("doxygen")
    if doxygen is None:
        print("error: doxygen not found on PATH (CI pins 1.17.0; older versions "
              "emit a different warning set).")
        print("  Install: https://www.doxygen.nl/download.html")
        sys.exit(1)
    if importlib.util.find_spec("sphinx") is None:
        print("error: Sphinx is not installed for this Python.")
        print(f"  Install: {Path(sys.executable).name} -m pip install -r "
              "documentation/requirements.txt")
        sys.exit(1)

    run([doxygen, "Doxyfile"], cwd=docs_dir)
    run([sys.executable, "-m", "sphinx", "-W", "--keep-going",
         "-b", "html", "source", "build/html"], cwd=docs_dir)
    print(f"\nDocs built cleanly: {docs_dir / 'build' / 'html' / 'index.html'}")


# The mingw-w64 syntax check (#1389) and the image that runs it locally (#1452).
MINGW_CHECK = ROOT / "tools" / "ci-linux" / "mingw_syntax_check.py"
MINGW_DOCKERFILE = ROOT / "tools" / "ci-linux" / "Dockerfile.mingw"
MINGW_IMAGE = "yse-ci-mingw"
# A container configure gets its own build dir: a CMakeCache.txt written in
# the container names the container's compiler and the /workspace mount.
MINGW_CONTAINER_BUILD_DIR = "build-mingw-container"


def cmd_mingw_check(args):
    # The "Syntax-check as mingw-w64" job of windows-headers.yml. The Linux
    # gates build only Linux sources and the Windows build only what CMake
    # configures for Windows, so a source built only on Linux reaches this job
    # unchecked: #1445's <dlfcn.h> did (#1452). Exit status is the script's:
    # 0 every TU passes, 1 a TU fails, 2 a setup problem (here also: no
    # container engine, or the image build failed).
    jobs = args.jobs
    if jobs is None:
        # The cap a parallel lane sets for its builds (CLAUDE.md, ### Parallel).
        level = os.environ.get("CMAKE_BUILD_PARALLEL_LEVEL", "")
        jobs = int(level) if level.isdigit() and int(level) > 0 else (os.cpu_count() or 2)
    check_args = ["--jobs", str(jobs)]
    if args.filter:
        check_args += ["--filter", args.filter]

    if args.native:
        cmd = [sys.executable, str(MINGW_CHECK), *check_args]
        _print_cmd(cmd)
        sys.exit(subprocess.run(cmd, cwd=str(ROOT)).returncode)

    engine = shutil.which("podman") or shutil.which("docker")
    if engine is None:
        print("error: mingw-check runs in tools/ci-linux/Dockerfile.mingw and needs "
              "podman or docker on PATH.")
        print("  On Ubuntu with windows-headers.yml's packages installed, use --native.")
        sys.exit(2)

    build = [engine, "build", "-t", MINGW_IMAGE, "-f", str(MINGW_DOCKERFILE)]
    if args.rebuild_image:
        build += ["--pull", "--no-cache"]
    # The Dockerfile copies nothing in, so the context is its own small directory
    # rather than the repo with its multi-GB build dirs.
    build.append(str(MINGW_DOCKERFILE.parent))
    _print_cmd(build)
    if subprocess.run(build).returncode != 0:
        print("error: building the image failed: a setup problem, not a code problem.")
        sys.exit(2)

    # label=disable: an SELinux host (Fedora) refuses the bind mount otherwise,
    # and the alternative, :z, relabels the whole checkout. Rootless podman
    # maps the container's root to the caller, so build-mingw-container/ stays
    # the caller's; docker runs as root unless told the caller's ids.
    cmd = [engine, "run", "--rm", "--security-opt", "label=disable",
           "-v", f"{ROOT}:/workspace", "-w", "/workspace"]
    if Path(engine).stem == "docker" and hasattr(os, "getuid"):
        cmd += ["--user", f"{os.getuid()}:{os.getgid()}", "-e", "HOME=/tmp"]
    elif platform.system() == "Linux" and Path(engine).stem == "podman":
        # Keep the container in the caller's cgroup, so a job runner that
        # limits or measures its job by cgroup sees the compilers too.
        cmd += ["--cgroups=disabled"]
    cmd += [MINGW_IMAGE, "python3", "tools/ci-linux/mingw_syntax_check.py",
            "--build-dir", MINGW_CONTAINER_BUILD_DIR, *check_args]
    _print_cmd(cmd)
    rc = subprocess.run(cmd).returncode
    if rc not in (0, 1, 2):
        print(f"error: {Path(engine).stem} run exited {rc}: a setup problem, not a TU result.")
        sys.exit(2)
    sys.exit(rc)


def cmd_format(args):
    clang_format = shutil.which("clang-format")
    if clang_format is None:
        print("error: clang-format not found on PATH.")
        if IS_WINDOWS:
            print("  Install: pacman -S mingw-w64-clang-x86_64-clang-tools-extra")
        else:
            print("  Install: sudo apt install clang-format  (or equivalent)")
        sys.exit(1)

    config = ROOT / ".clang-format"
    if not config.exists():
        print(f"error: .clang-format not found at {config}.")
        sys.exit(1)

    files = []
    for d in [ROOT / "YseEngine", ROOT / "Tests"]:
        if d.exists():
            for ext in ("*.cpp", "*.hpp", "*.h"):
                files.extend(sorted(d.rglob(ext)))

    if not files:
        print("No source files found to format.")
        return

    # Batched: the tree is well past Windows' 32 KB command-line cap, and
    # clang-format -i rewrites each file independently, so splitting the list
    # cannot change the result.  See #598.
    run_batched([clang_format, "-i"], [str(f) for f in files])
    print(f"Formatted {len(files)} file(s).")


# ---------------------------------------------------------------------------
# check: the quick gates in one call, with only the failures printed (#1739)
# ---------------------------------------------------------------------------

CHECK_PRESET = "tests-debug"
CHECK_SOURCE_DIRS = ("YseEngine", "Tests")
CHECK_SOURCE_SUFFIXES = (".cpp", ".hpp", ".h")
CHECK_MAX_LINES = 30
_DIAGNOSTIC_RE = re.compile(
    r"^(?P<path>.+?):(?P<line>\d+):\d+: (?P<kind>warning|error|fatal error): (?P<text>.*)$")
_BUILD_ERROR_RE = re.compile(
    r"(: (fatal )?error:|^FAILED: |^ninja: error|^CMake Error|undefined reference|"
    r"undefined symbol|error LNK|error C\d)")


def _check_say(step, state, detail=""):
    print(f"{step:<8} {state}{': ' + detail if detail else ''}", flush=True)


def _check_list(lines, log):
    """Print at most CHECK_MAX_LINES of *lines*, then where the full log is."""
    for line in lines[:CHECK_MAX_LINES]:
        print(f"    {_clip(line)}")
    if len(lines) > CHECK_MAX_LINES:
        print(f"    (+{len(lines) - CHECK_MAX_LINES} more)")
    print(f"    full log: {log}", flush=True)


def _check_run(cmd, log, append=False):
    """Run *cmd* with all its output in *log*; return (exit code, output)."""
    result = subprocess.run(cmd, cwd=str(ROOT), stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, encoding="utf-8",
                            errors="replace")
    with open(log, "a" if append else "w", encoding="utf-8") as f:
        f.write("+ " + " ".join(str(c) for c in cmd) + "\n" + result.stdout)
    return result.returncode, result.stdout


def _git_lines(*git_args):
    result = subprocess.run(["git", *git_args], cwd=str(ROOT), encoding="utf-8",
                            errors="replace", stdout=subprocess.PIPE,
                            stderr=subprocess.PIPE)
    if result.returncode != 0:
        print(f"error: git {' '.join(git_args)}: {result.stderr.strip()}")
        sys.exit(2)
    return result.stdout.splitlines()


def _check_files(args):
    """The C++ sources to analyze, as absolute paths: named, or from git."""
    if args.files:
        paths = [Path(f).resolve() for f in args.files]
        for path in paths:
            if not path.is_file():
                print(f"error: {path} is not a file.")
                sys.exit(2)
    else:
        names = _git_lines("diff", "--name-only", "--diff-filter=d", args.base)
        names += _git_lines("ls-files", "--others", "--exclude-standard")
        paths = [ROOT / n for n in names]
    roots = [ROOT / d for d in CHECK_SOURCE_DIRS]
    return sorted({p for p in paths if p.suffix in CHECK_SOURCE_SUFFIXES
                   and any(r in p.parents for r in roots)})


def _check_format(log):
    # The whole tree, as format.yml checks it: it takes seconds, and a file
    # left out of the list would still turn CI red.
    clang_format = shutil.which("clang-format")
    if clang_format is None:
        _check_say("format", "FAILED", "clang-format not found on PATH")
        return False
    files = [str(f) for d in CHECK_SOURCE_DIRS for f in sorted((ROOT / d).rglob("*"))
             if f.suffix in CHECK_SOURCE_SUFFIXES]
    prefix = [clang_format, "--style=file", "--dry-run", "--Werror"]
    failed, bad = False, set()
    for index, cmd in enumerate(batch_args(prefix, files)):
        code, output = _check_run(cmd, log, append=index > 0)
        failed = failed or code != 0
        bad.update(m["path"] for m in map(_DIAGNOSTIC_RE.match, output.splitlines()) if m)
    if failed:
        _check_say("format", "FAILED", f"{len(bad)} file(s); fix with 'yse.py format'")
        _check_list(sorted(bad), log)
        return False
    _check_say("format", "ok", f"{len(files)} files")
    return True


def _check_diagnostics(output, wanted):
    """Split the compiler or clang-tidy diagnostics in *output*.

    Returns two sets of (path, line, text), the ones in the *wanted* files and
    the ones elsewhere. Paths are normalized and duplicates collapse: a
    header's diagnostic repeats for every source that includes it.
    """
    inside, outside = set(), set()
    for match in map(_DIAGNOSTIC_RE.match, output.splitlines()):
        if match is None:
            continue
        path = Path(os.path.normpath(ROOT / match["path"]))
        name = path.relative_to(ROOT) if ROOT in path.parents else path
        entry = (str(name), int(match["line"]), match["text"])
        (inside if path in wanted else outside).add(entry)
    return inside, outside


def _check_build(files, log):
    for index, cmd in enumerate((["cmake", "--preset", CHECK_PRESET],
                                 ["cmake", "--build", "--preset", CHECK_PRESET])):
        code, output = _check_run(cmd, log, append=index > 0)
        lines = output.splitlines()
        if code != 0:
            _check_say("build", "FAILED", f"exit {code}")
            _check_list([l for l in lines if _BUILD_ERROR_RE.search(l)] or lines[-15:], log)
            return False
    # Only what this build compiled: an up-to-date object repeats no warning.
    warnings, _ = _check_diagnostics(output, set(files))
    _check_say("build", "ok", f"{len(warnings)} compiler warning(s) in the checked files"
               if warnings else "")
    if warnings:
        _check_list([f"{p}:{n}: {t}" for p, n, t in sorted(warnings)], log)
    return True


def _check_analyze(files, log):
    sources = [f for f in files if f.suffix == ".cpp"]
    headers = [f for f in files if f.suffix != ".cpp"]
    if headers:
        print("    headers are analyzed only through a .cpp in this run that "
              f"includes them: {', '.join(h.name for h in headers)}")
    if not sources:
        _check_say("analyze", "NOT RUN", "no changed .cpp file; name one to analyze")
        return None
    clang_tidy = shutil.which("clang-tidy")
    if clang_tidy is None:
        _check_say("analyze", "FAILED", "clang-tidy not found on PATH")
        return False
    build_dir = test_preset_build_dir(CHECK_PRESET)
    level = os.environ.get("CMAKE_BUILD_PARALLEL_LEVEL", "")
    jobs = int(level) if level.isdigit() and int(level) > 0 else (os.cpu_count() or 2)
    # Four at most: a clang-tidy process can take several hundred MB.
    with concurrent.futures.ThreadPoolExecutor(min(jobs, 4)) as pool:
        results = list(pool.map(
            lambda f: subprocess.run([clang_tidy, f"-p={build_dir}", "--quiet", str(f)],
                                     cwd=str(ROOT), stdout=subprocess.PIPE,
                                     stderr=subprocess.STDOUT, encoding="utf-8",
                                     errors="replace"), sources))
    with open(log, "w", encoding="utf-8") as f:
        f.writelines(f"== {s}\n{r.stdout}\n" for s, r in zip(sources, results))

    findings, elsewhere = _check_diagnostics("\n".join(r.stdout for r in results),
                                             set(files))
    broken = [s.name for s, r in zip(sources, results) if r.returncode != 0]
    other = f"; {len(elsewhere)} in files outside this check" if elsewhere else ""
    if not findings and not broken:
        _check_say("analyze", "ok", f"{len(sources)} file(s){other}")
        return True
    detail = f"{len(findings)} finding(s) in {len(files)} file(s){other}"
    if broken:
        detail += f"; clang-tidy failed on {', '.join(broken)}"
        findings |= elsewhere
    _check_say("analyze", "FAILED", detail)
    _check_list([f"{p}:{n}: {t}" for p, n, t in sorted(findings)], log)
    return False


def _check_suites(suites, log):
    _, listing = _check_run(["ctest", "--preset", CHECK_PRESET, "-N"], log)
    known = set(re.findall(r"^\s*Test\s+#\d+: (\S+)", listing, re.MULTILINE))
    entries = []
    for suite in suites:
        entry = suite if suite in known else f"yse_tests_{suite}"
        if entry not in known:
            _check_say("tests", "FAILED", f"no ctest entry for suite '{suite}' "
                       f"('ctest --test-dir build-tests -N' lists them)")
            return False
        entries.append(entry)
    pattern = "^(" + "|".join(map(re.escape, entries)) + ")$"
    code, output = _check_run(["ctest", "--preset", CHECK_PRESET, "-R", pattern], log)
    lines = output.splitlines()
    if code == 0:
        skipped = [l.strip() for l in lines if "***Skipped" in l or "***Not Run" in l]
        _check_say("tests", "ok", f"{len(entries)} entries: {', '.join(entries)}"
                   + (f"; {len(skipped)} skipped" if skipped else ""))
        if skipped:
            _check_list(skipped, log)
        return True
    _check_say("tests", "FAILED", f"ctest exit {code}")
    dest = archive_ctest_logs(CHECK_PRESET)
    if dest is not None:
        with contextlib.redirect_stdout(io.StringIO()) as summary:
            write_ctest_summary(dest)
        lines, log = summary.getvalue().strip().splitlines(), dest
    _check_list(lines, log)
    return False


def cmd_check(args):
    suites = [s for s in (args.suites or "").split(",") if s]
    files = _check_files(args)
    log_dir = test_preset_build_dir(CHECK_PRESET) / "check-logs"
    log_dir.mkdir(parents=True, exist_ok=True)

    # Every step that can still say something runs, so one call reports it all.
    # analyze needs only the configure step's compile_commands.json.
    results = [_check_format(log_dir / "format.log")]
    built = _check_build(files, log_dir / "build.log")
    results += [built, _check_analyze(files, log_dir / "analyze.log")]
    if not suites:
        _check_say("tests", "NOT RUN", "no --suites given")
    elif not built:
        _check_say("tests", "NOT RUN", "the build failed")
    else:
        results.append(_check_suites(suites, log_dir / "tests.log"))
    sys.exit(1 if False in results else 0)


# ---------------------------------------------------------------------------
# Release / package helpers
# ---------------------------------------------------------------------------

def _read_version():
    """Parse (major, minor, patch) from YseEngine/system.hpp.

    Returns (text, match, (major, minor, patch))."""
    if not VERSION_FILE.exists():
        print(f"error: {VERSION_FILE} not found.")
        sys.exit(1)
    text = VERSION_FILE.read_text(encoding="utf-8")
    m = VERSION_RE.search(text)
    if not m:
        print(f"error: could not find `const std::string VERSION = \"X.Y.Z\";` in {VERSION_FILE}.")
        sys.exit(1)
    return text, m, (int(m.group(2)), int(m.group(3)), int(m.group(4)))


def _version_string(triple):
    return f"{triple[0]}.{triple[1]}.{triple[2]}"


def _git_branch():
    return subprocess.check_output(
        ["git", "rev-parse", "--abbrev-ref", "HEAD"], cwd=str(ROOT), text=True
    ).strip()


def _git_tag_exists(tag):
    return subprocess.run(
        ["git", "rev-parse", "--verify", "--quiet", tag],
        cwd=str(ROOT), stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
    ).returncode == 0


def _release_tag_only(args):
    """Tag an existing commit with the VERSION it carries and push the tag."""
    sha = subprocess.run(
        ["git", "rev-parse", "--verify", "--quiet", f"{args.tag}^{{commit}}"],
        cwd=str(ROOT), capture_output=True, text=True,
    ).stdout.strip()
    if not sha:
        print(f"error: {args.tag!r} does not name a commit.")
        sys.exit(1)
    text = subprocess.check_output(
        ["git", "show", f"{sha}:{VERSION_FILE.relative_to(ROOT).as_posix()}"],
        cwd=str(ROOT), text=True,
    )
    m = VERSION_RE.search(text)
    if not m:
        print(f"error: no VERSION line in {VERSION_FILE.name} at {sha[:12]}.")
        sys.exit(1)
    tag = f"v{m.group(2)}.{m.group(3)}.{m.group(4)}"

    print(f"Commit:  {sha}")
    print(f"Git tag: {tag}  (from VERSION at that commit)")

    if args.dry_run:
        print("\n--dry-run: not tagging or pushing.")
        return

    if _git_tag_exists(tag):
        print(f"\nerror: tag {tag} already exists locally.")
        sys.exit(1)

    run(["git", "tag", tag, sha], cwd=ROOT)
    if args.no_push:
        print(f"\n--no-push: stopped before push. To publish:")
        print(f"    git push origin {tag}")
        return
    run(["git", "push", "origin", tag], cwd=ROOT)
    print(f"\nTagged {tag}. CI release workflow:")
    print(f"    {REPO_URL}/actions")


def cmd_release(args):
    if args.tag:
        if args.level or args.bump_only:
            print("error: --tag takes no bump level and cannot be combined with --bump-only.")
            sys.exit(1)
        _release_tag_only(args)
        return
    if not args.level:
        print("error: a bump level (patch/minor/major) is required unless --tag is given.")
        sys.exit(1)

    text, m, (major, minor, patch) = _read_version()
    if args.level == "major":
        new = (major + 1, 0, 0)
    elif args.level == "minor":
        new = (major, minor + 1, 0)
    else:  # patch
        new = (major, minor, patch + 1)

    cur_str = _version_string((major, minor, patch))
    new_str = _version_string(new)
    tag = f"v{new_str}"

    print(f"Current version: {cur_str}")
    print(f"New version:     {new_str}")
    print(f"Git tag:         {tag}")

    prep_branch = f"release/{tag}-prep"
    if args.bump_only:
        print(f"Branch:          {prep_branch}  (--bump-only: commit, no tag, no push)")

    if args.dry_run:
        print("\n--dry-run: not writing, committing, or pushing.")
        return

    # Pre-flight: --bump-only runs on the release-prep branch for this exact
    # version; the legacy path runs on master or dev (the two branches CI watches).
    branch = _git_branch()
    if args.bump_only:
        if branch != prep_branch:
            print(f"\nerror: current branch is {branch!r}; --bump-only to {tag} must run on {prep_branch!r}.")
            sys.exit(1)
    elif branch not in ("master", "dev"):
        print(f"\nerror: current branch is {branch!r}; releases must come from 'master' or 'dev'.")
        sys.exit(1)

    # Pre-flight: working tree must be clean.
    status = subprocess.check_output(
        ["git", "status", "--porcelain"], cwd=str(ROOT), text=True
    )
    if status.strip():
        print("\nerror: working tree is dirty. Commit or stash before releasing:")
        print(status)
        sys.exit(1)

    # Pre-flight: tag must not exist locally or on origin.
    if _git_tag_exists(tag):
        print(f"\nerror: tag {tag} already exists locally.")
        sys.exit(1)

    # Rewrite the VERSION line in-place, preserving surrounding whitespace.
    new_line = f'{m.group(1)}{new[0]}.{new[1]}.{new[2]}{m.group(5)}'
    new_text = text[:m.start()] + new_line + text[m.end():]
    VERSION_FILE.write_text(new_text, encoding="utf-8")
    print(f"\nUpdated {VERSION_FILE.relative_to(ROOT)}.")

    run(["git", "add", str(VERSION_FILE)], cwd=ROOT)
    run(["git", "commit", "-m", f"Release {tag}"], cwd=ROOT)
    if args.bump_only:
        print(f"\n--bump-only: committed `Release {tag}` on {branch}; not tagged, not pushed.")
        print(f"After the dev -> master PR merges, tag its merge commit:")
        print(f"    python yse.py release --tag origin/master")
        return
    run(["git", "tag", tag], cwd=ROOT)

    if args.no_push:
        print(f"\n--no-push: stopped before push. To publish:")
        print(f"    git push && git push origin {tag}")
        return

    run(["git", "push"], cwd=ROOT)
    run(["git", "push", "origin", tag], cwd=ROOT)
    print(f"\nReleased {tag}.")
    print(f"CI release workflow:")
    print(f"    {REPO_URL}/actions")


# ---------------------------------------------------------------------------
# Package
# ---------------------------------------------------------------------------

def _collect_mingw_dlls(dll_path, mingw_prefix):
    """Walk libyse.dll's PE imports recursively and return every dep DLL that
    lives under <mingw_prefix>/bin/.  System DLLs (KERNEL32.dll, etc.) are
    filtered out automatically because they don't live in MINGW_PREFIX."""
    objdump = shutil.which("objdump")
    if objdump is None:
        print("error: objdump not found on PATH; cannot enumerate runtime DLLs.")
        sys.exit(1)

    bin_dir = Path(mingw_prefix) / "bin"
    if not bin_dir.is_dir():
        print(f"error: MINGW_PREFIX/bin not found at {bin_dir}.")
        sys.exit(1)

    found = set()                   # Path objects of MinGW DLLs to ship
    seen_names = {dll_path.name.lower()}
    queue = [dll_path]
    while queue:
        cur = queue.pop()
        try:
            out = subprocess.check_output(
                [objdump, "-p", str(cur)], text=True, errors="replace"
            )
        except subprocess.CalledProcessError:
            continue
        for line in out.splitlines():
            line = line.strip()
            if not line.startswith("DLL Name:"):
                continue
            dep_name = line.split(":", 1)[1].strip()
            key = dep_name.lower()
            if key in seen_names:
                continue
            seen_names.add(key)
            candidate = bin_dir / dep_name
            if candidate.exists():
                found.add(candidate)
                queue.append(candidate)
    return sorted(found)


# Upstream license files, as found in share/doc/<pkg>/ or an upstream tarball.
_LICENSE_NAME_RE = re.compile(r"^(licen[sc]e|copying|copyright|notice)([.-].*)?$", re.IGNORECASE)
MSYS2_SOURCES_URL = "https://repo.msys2.org/mingw/sources"


def _pacman(msys_root, *pacman_args):
    """Run pacman (PATH first, else <msys_root>/usr/bin) and return its stdout."""
    pacman = shutil.which("pacman") or str(msys_root / "usr" / "bin" / "pacman.exe")
    if not Path(pacman).exists():
        print(f"error: pacman not found (looked on PATH and at {pacman}); "
              "cannot resolve the licenses of the bundled DLLs.")
        sys.exit(1)
    return subprocess.check_output([pacman, *pacman_args], text=True, errors="replace")


def _msys2_package(msys_root, dll):
    """Return {name, version, base, licenses, files} of the MSYS2 package that
    owns `dll` (pacman -Qqo / -Qi / -Qlq, and %BASE% from the local db)."""
    try:
        # pacman only resolves forward-slash Windows paths.
        name = _pacman(msys_root, "-Qqo", Path(dll).as_posix()).strip()
    except subprocess.CalledProcessError:
        print(f"error: no MSYS2 package owns {dll}; cannot ship its license.")
        sys.exit(1)
    info = {}
    for line in _pacman(msys_root, "-Qi", name).splitlines():
        key, sep, value = line.partition(":")
        if sep and key.strip() and not key.startswith(" "):
            info[key.strip()] = value.strip()
    version = info["Version"]
    desc = msys_root / "var" / "lib" / "pacman" / "local" / f"{name}-{version}" / "desc"
    base = re.search(r"^%BASE%\n(\S+)", desc.read_text(encoding="utf-8"), re.MULTILINE)
    files = []
    for entry in _pacman(msys_root, "-Qlq", name).splitlines():
        if entry.endswith("/"):
            continue
        path = msys_root / entry.lstrip("/")
        parts = Path(entry).parts
        if "licenses" in parts or ("doc" in parts and _LICENSE_NAME_RE.match(path.name)):
            files.append(path)
    return {
        "name": name,
        "version": version,
        "base": base.group(1) if base else name,
        "licenses": info.get("Licenses", "unknown"),
        "files": files,
    }


def _open_zst_tar(path):
    """Open a .tar.zst (Python 3.14+ natively, else via the zstd CLI)."""
    try:
        return tarfile.open(path, "r:*")
    except tarfile.TarError:
        pass
    zstd = shutil.which("zstd")
    if zstd is None:
        print(f"error: cannot read {path}: needs Python 3.14+ or zstd on PATH.")
        sys.exit(1)
    data = subprocess.check_output([zstd, "-d", "-c", str(path)])
    return tarfile.open(fileobj=io.BytesIO(data), mode="r:")


def _msys2_source_package(pkg, cache):
    """Download (once, into `cache`) the MSYS2 source package that built `pkg`
    at its installed version, and return its path."""
    cache.mkdir(parents=True, exist_ok=True)
    stem = f"{pkg['base']}-{pkg['version']}.src"
    for ext in (".tar.zst", ".tar.gz"):
        cached = cache / (stem + ext)
        if cached.is_file():
            return cached
    for ext in (".tar.zst", ".tar.gz"):
        url = f"{MSYS2_SOURCES_URL}/{stem}{ext}"
        try:
            with urllib.request.urlopen(url, timeout=120) as resp:
                data = resp.read()
        except urllib.error.HTTPError as e:
            if e.code == 404:
                continue
            raise
        target = cache / (stem + ext)
        partial = target.with_name(target.name + ".part")
        partial.write_bytes(data)
        partial.replace(target)
        print(f"Fetched {url}")
        return target
    print(f"error: MSYS2 source package {stem}.tar.{{zst,gz}} not found at "
          f"{MSYS2_SOURCES_URL}/. Place it in {cache} to package offline.")
    sys.exit(1)


def _license_files_from_source(src_pkg):
    """Return [(name, bytes)] of the top-level license files of the upstream
    tarball inside an MSYS2 source package (for packages whose binary package
    carries none, e.g. lame and libvorbis)."""
    found = []
    with _open_zst_tar(src_pkg) as outer:
        for member in outer.getmembers():
            if not member.isfile() or not re.search(r"\.tar\.(gz|xz|bz2|zst)$", member.name):
                continue
            inner_bytes = outer.extractfile(member).read()
            try:
                inner = tarfile.open(fileobj=io.BytesIO(inner_bytes), mode="r:*")
            except tarfile.TarError:
                continue
            with inner:
                for m in inner.getmembers():
                    parts = Path(m.name).parts
                    if m.isfile() and len(parts) == 2 and _LICENSE_NAME_RE.match(parts[1]):
                        found.append((parts[1], inner.extractfile(m).read()))
    return found


def _add_windows_license_files(stage, bundled, mingw_prefix, cache):
    """Ship each bundled DLL's license texts under licenses/<package>/ and, for
    packages whose declared license includes the (L)GPL, the exact MSYS2 source
    package under third_party/
    (#979). Writes licenses/BUNDLED-DLLS.txt mapping each DLL to its package."""
    msys_root = Path(mingw_prefix).parent
    packages = {}   # name -> package info
    owners = []     # (dll name, package name)
    for dll in bundled:
        pkg = _msys2_package(msys_root, dll)
        packages.setdefault(pkg["name"], pkg)
        owners.append((dll.name, pkg["name"]))

    licenses = stage / "licenses"
    third_party = stage / "third_party"
    licenses.mkdir(exist_ok=True)
    manifest = [
        "DLLs bundled in bin/ and the MSYS2 Clang64 packages they come from.",
        "License texts are in licenses/<package>/. Packages whose declared",
        "license includes the (L)GPL ship their complete MSYS2 source package",
        "(PKGBUILD, patches, upstream tarball) under third_party/; see NOTICE.",
        "",
    ]
    for name, pkg in sorted(packages.items()):
        short = re.sub(r"^mingw-w64-(?:clang-|ucrt-)?(?:x86_64|i686|aarch64)-", "", name)
        dest = licenses / short
        dest.mkdir(exist_ok=True)
        copyleft = "GPL" in pkg["licenses"]
        src_pkg = None
        if copyleft or not pkg["files"]:
            src_pkg = _msys2_source_package(pkg, cache)
        if pkg["files"]:
            for f in pkg["files"]:
                shutil.copy2(f, dest / f.name)
            copied = [f.name for f in pkg["files"]]
        else:
            texts = _license_files_from_source(src_pkg)
            if not texts:
                print(f"error: no license file found for {name} in its binary "
                      f"or source package ({src_pkg.name}).")
                sys.exit(1)
            for fname, data in texts:
                (dest / fname).write_bytes(data)
            copied = [fname for fname, _ in texts]
        dlls = ", ".join(d for d, owner in owners if owner == name)
        manifest.append(f"{dlls}")
        manifest.append(f"    package:  {name} {pkg['version']}")
        manifest.append(f"    license:  {pkg['licenses']}")
        manifest.append(f"    texts:    " + ", ".join(f"licenses/{short}/{c}" for c in copied))
        if copyleft:
            third_party.mkdir(exist_ok=True)
            shutil.copy2(src_pkg, third_party / src_pkg.name)
            manifest.append(f"    source:   third_party/{src_pkg.name}")
            manifest.append(f"              ({MSYS2_SOURCES_URL}/{src_pkg.name})")
        manifest.append("")
    (licenses / "BUNDLED-DLLS.txt").write_text("\n".join(manifest), encoding="utf-8")
    shipped = sorted(p.name for p in third_party.iterdir()) if third_party.is_dir() else []
    print(f"Added licenses/ for {len(packages)} package(s); "
          f"LGPL sources: {', '.join(shipped) or 'none'}.")


def _linux_runtime_deps():
    """The Linux archive's runtime packages, from LINUX_RUNTIME_DEPS (#1412).
    release.yml puts the same file at the top of the GitHub release notes, so
    the two cannot disagree. Its heading is for the release notes; the README
    has its own."""
    text = LINUX_RUNTIME_DEPS.read_text(encoding="utf-8").strip()
    lines = text.splitlines()
    if lines and lines[0].startswith("#"):
        lines = lines[1:]
    return "\n".join(lines).strip()


def _make_release_readme(version, platform_name, dlls):
    today = datetime.date.today().isoformat()
    if platform_name == "windows":
        layout = (
            "    include/        Public C++ headers (use `#include \"yse.hpp\"`)\n"
            "    include/yse_c/  Public C API headers (use `#include \"yse_c/yse_all.h\"`)\n"
            "    bin/            libyse.dll + bundled runtime dependencies\n"
            "    lib/            libyse.dll.a (MinGW import library)\n"
            "    licenses/       License texts of the bundled DLLs (see BUNDLED-DLLS.txt)\n"
            "    third_party/    MSYS2 source packages of the LGPL DLLs (see NOTICE)"
        )
        deps_section = (
            "All runtime dependencies are bundled in `bin/`. Just drop the contents of\n"
            "`bin/` next to your executable (or add `bin/` to `PATH`). The bundled DLLs\n"
            "come from MSYS2 Clang64 and include:\n\n"
        )
        deps_section += "\n".join(f"- `{d.name}`" for d in dlls) if dlls else "- (none — see bin/)"
        deps_section += (
            "\n\nEach DLL's license text is in `licenses/`. For the LGPL ones (libsndfile,\n"
            "mpg123 and LAME; FLAC's package also declares LGPL) the complete source,\n"
            "as built by MSYS2, is in `third_party/`; see `licenses/BUNDLED-DLLS.txt`.\n"
            "You may replace any of these DLLs with a compatible build of your own."
        )
        link_hint = (
            "Compile: `-I<archive>/include`\n"
            "Link:    `-L<archive>/lib -lyse`\n"
            "Run:     ensure `<archive>/bin/` is on `PATH` or copy its contents next to your `.exe`."
        )
    elif platform_name == "android":
        tag = f"v{version}"
        sndfile_asset = _sndfile_src_asset(_fetchcontent_pin("sndfile")[1])
        layout = (
            "    include/                Public C++ headers (use `#include \"yse.hpp\"`)\n"
            "    include/yse_c/          Public C API headers (use `#include \"yse_c/yse_all.h\"`)\n"
            "    lib/<abi>/libyse.so     One stripped libyse.so per Android ABI shipped"
        )
        layout += (
            "\n    licenses/               License texts of the statically linked libraries"
        )
        deps_section = (
            "libYSE on Android uses Oboe for audio I/O — it is statically linked\n"
            "into `libyse.so`, so the only system requirement is `android-26` (API 26\n"
            "/ Android 8.0 Oreo) or newer.\n\n"
            "libsndfile (LGPL-2.1-or-later) is also statically linked into\n"
            "`libyse.so`. Its complete source is the release asset\n"
            f"`{sndfile_asset}`, attached to the same GitHub release as this\n"
            f"archive:\n<{REPO_URL}/releases/tag/{tag}>\n"
            "`NOTICE` explains how to relink `libyse.so` against a modified\n"
            "libsndfile.\n\n"
            "The libraries in `lib/` are stripped. The unstripped builds, with full\n"
            "debug info for symbolicating native crashes, are the release asset\n"
            f"`libyse-{tag}-android-symbols.tar.gz` (same `lib/<abi>/` layout)."
        )
        link_hint = (
            "Gradle:   copy the `lib/` directory into your module's\n"
            "          `src/main/jniLibs/` source set (e.g. `app/src/main/jniLibs/`).\n"
            "          Reference from JNI / Kotlin code with `System.loadLibrary(\"yse\")`.\n"
            "CMake:    point your toolchain at `include/` for headers and link the\n"
            "          ABI-matching `lib/<abi>/libyse.so`."
        )
    else:  # linux
        layout = (
            "    include/        Public C++ headers (use `#include \"yse.hpp\"`)\n"
            "    include/yse_c/  Public C API headers (use `#include \"yse_c/yse_all.h\"`)\n"
            "    lib/            libyse.so"
        )
        deps_section = _linux_runtime_deps()
        link_hint = (
            "Compile: `-I<archive>/include`\n"
            "Link:    `-L<archive>/lib -lyse`\n"
            "Run:     ensure `<archive>/lib/` is on `LD_LIBRARY_PATH` (or install libyse.so system-wide)."
        )

    arch_label = "multi-ABI" if platform_name == "android" else "x86_64"
    platform_blurb = (
        "**Android** with one `libyse.so` per ABI (see `lib/<abi>/`)"
        if platform_name == "android"
        else f"**{platform_name} x86_64**"
    )
    return f"""# libYSE {version} — {platform_name} ({arch_label})

A cross-platform sound engine written in C++. This archive contains the
prebuilt shared library and public headers for {platform_blurb}.

- Repository:   <{REPO_URL}>
- Version:      {version}
- Built:        {today}
- Architecture: {arch_label}

## Contents

```
{layout}
    LICENSE.md      GNU General Public License, version 3
    NOTICE          Third-party attributions and license obligations
    README.md       This file
```

## Runtime dependencies

{deps_section}

## Using libYSE

{link_hint}

See the [project README]({REPO_URL}#readme) and
[GitHub Issues]({REPO_URL}/issues) for build instructions, the full API
surface, and known issues.

## License

libYSE is free software under the GNU General Public License, version 3 or
any later version (GPL-3.0-or-later). See `LICENSE.md` for the full text. A
program that ships libYSE must be under a compatible license; audio made with
it is not affected. The complete source of this version is the tag v{version}
of <{REPO_URL}>. Third-party components keep their own licenses; see `NOTICE`.
"""


def _make_android_symbols_readme(version):
    return f"""# libYSE v{version} — Android debug symbols

The unstripped `lib/<abi>/libyse.so` files of the libYSE v{version} Android
release, with full debug info. They are the exact builds the stripped
libraries in `libyse-v{version}-android.tar.gz` were made from (they share
the GNU build-id), for symbolicating native crash stacks, e.g. with
`ndk-stack -sym lib/<abi>` or as native debug symbols in the Play Console.

Do not ship these in an app; use the stripped libraries instead.

libYSE is licensed under the GNU GPL, version 3 or any later version; see
`LICENSE.md`, and `NOTICE` and `licenses/` for the statically linked libraries.
libsndfile (LGPL-2.1-or-later) is one of them; its complete source is attached
to the same GitHub release:
<{REPO_URL}/releases/tag/v{version}>
"""


def _fetchcontent_pin(name):
    """Return (GIT_REPOSITORY, GIT_TAG) of `FetchContent_Declare(<name> ...)` in
    the top-level CMakeLists.txt, so packaging uses the exact pinned source."""
    text = (ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
    m = re.search(
        r"FetchContent_Declare\(\s*" + re.escape(name)
        + r"\s+GIT_REPOSITORY\s+(\S+)\s+GIT_TAG\s+(\S+)",
        text,
    )
    if not m:
        print(f"error: no FetchContent_Declare({name} ...) pin in CMakeLists.txt.")
        sys.exit(1)
    return m.group(1), m.group(2)


def _android_third_party(args, out_root):
    """Resolve the libsndfile and Oboe source trees the Android archive needs to
    meet their licenses (#892): libsndfile is LGPL-2.1 and statically linked, so
    its full source ships next to the archive (#1187); Oboe is Apache-2.0, so
    its license text ships in it. Trees come from --sndfile-src / --oboe-src, or are shallow-cloned
    at the CMakeLists.txt pins. Returns {name: (path, tag)}."""
    trees = {}
    for name, given in (("sndfile", args.sndfile_src), ("oboe", args.oboe_src)):
        repo, tag = _fetchcontent_pin(name)
        if given:
            src = Path(given)
            if not src.is_absolute():
                src = (ROOT / src).resolve()
        else:
            src = out_root / "_third_party" / f"{name}-{tag}"
            if not src.is_dir():
                print(f"Fetching {name} {tag} from {repo} ...")
                src.parent.mkdir(parents=True, exist_ok=True)
                subprocess.run(
                    ["git", "-c", "advice.detachedHead=false", "clone", "--quiet",
                     "--depth", "1", "--branch", tag, repo, str(src)],
                    check=True,
                )
        if not src.is_dir():
            print(f"error: {name} source tree {src} not found.")
            sys.exit(1)
        trees[name] = (src, tag)

    sndfile, sndfile_tag = trees["sndfile"]
    cmake_lists = sndfile / "CMakeLists.txt"
    declared = re.search(
        r"project\(\s*libsndfile\s+VERSION\s+(\S+?)\s*\)",
        cmake_lists.read_text(encoding="utf-8") if cmake_lists.exists() else "",
    )
    if not declared or declared.group(1) != sndfile_tag:
        found = declared.group(1) if declared else "unknown"
        print(f"error: {sndfile} is libsndfile {found}, but the linked version is {sndfile_tag}.")
        sys.exit(1)
    for name, required in (("sndfile", "COPYING"), ("oboe", "LICENSE")):
        if not (trees[name][0] / required).is_file():
            print(f"error: {trees[name][0] / required} not found.")
            sys.exit(1)
    return trees


def _add_android_license_files(stage, trees, out_root):
    """Ship the Android archive's third-party license texts, and write the LGPL
    libsndfile source as its own release asset next to the archive (#1187).
    The source used to sit in the archive's third_party/, so every consumer
    downloading the binaries paid for it; LGPL-2.1 section 6(d) is met by
    offering it from the same place (the same GitHub release). Returns the
    source tarball's path."""
    sndfile, sndfile_tag = trees["sndfile"]
    oboe, _ = trees["oboe"]

    licenses = stage / "licenses"
    licenses.mkdir()
    shutil.copy2(sndfile / "COPYING", licenses / "libsndfile-COPYING.txt")
    shutil.copy2(oboe / "LICENSE", licenses / "oboe-LICENSE.txt")

    tarball = out_root / _sndfile_src_asset(sndfile_tag)
    if tarball.exists():
        tarball.unlink()

    def _skip_git(info):
        return None if ".git" in Path(info.name).parts else info

    with tarfile.open(tarball, "w:gz") as tf:
        tf.add(sndfile, arcname=f"libsndfile-{sndfile_tag}", filter=_skip_git)
    print(f"Added licenses/; libsndfile source written to {tarball.name}.")
    return tarball


def _sndfile_src_asset(sndfile_tag):
    """File name of the libsndfile source release asset (#1187)."""
    return f"libsndfile-{sndfile_tag}-src.tar.gz"


def _find_llvm_strip(given):
    """Resolve the llvm-strip that strips the Android libyse.so files (#1187):
    --strip-tool if given, else an NDK's under $ANDROID_NDK_HOME /
    $ANDROID_NDK_ROOT / $ANDROID_NDK, else llvm-strip on PATH. Exits when none
    is found: an Android archive never ships unstripped libraries."""
    if given:
        tool = Path(given)
        if not tool.is_file():
            print(f"error: --strip-tool {tool} not found.")
            sys.exit(1)
        return tool
    exe = "llvm-strip.exe" if IS_WINDOWS else "llvm-strip"
    for var in ("ANDROID_NDK_HOME", "ANDROID_NDK_ROOT", "ANDROID_NDK"):
        ndk = os.environ.get(var)
        if not ndk:
            continue
        hits = sorted(Path(ndk).glob(f"toolchains/llvm/prebuilt/*/bin/{exe}"))
        if hits:
            return hits[0]
    on_path = shutil.which("llvm-strip")
    if on_path:
        return Path(on_path)
    print("error: llvm-strip not found. Pass --strip-tool <ndk>/toolchains/llvm/"
          "prebuilt/<host>/bin/llvm-strip or set ANDROID_NDK_HOME.")
    sys.exit(1)


def cmd_package(args):
    _, _, version_triple = _read_version()
    version = _version_string(version_triple)

    # Resolve target platform.
    requested = args.platform
    if requested == "auto":
        platform_name = "windows" if IS_WINDOWS else "linux"
    else:
        platform_name = requested

    # Resolve source layout differently per platform:
    #   - windows/linux: read from a single CMake build dir's bin/.
    #   - android: per-ABI .so files arrive separately (from CI matrix
    #     artefacts), grouped under --android-libs. No host build dir.
    dll = None
    import_lib = None
    shared = None
    abi_libs = {}  # only populated for android: { abi_name -> Path(libyse.so) }

    if platform_name == "windows":
        build_dir = Path(args.build_dir)
        if not build_dir.is_absolute():
            build_dir = (ROOT / build_dir).resolve()
        bin_dir = build_dir / "bin"
        lib_dir_src = build_dir / "lib"
        if not bin_dir.is_dir():
            print(f"error: {bin_dir} not found. Run 'python yse.py build --release' first.")
            sys.exit(1)
        dll = bin_dir / "libyse.dll"
        import_lib = lib_dir_src / "libyse.dll.a"
        if not dll.exists():
            print(f"error: {dll} not found.")
            sys.exit(1)
        if not import_lib.exists():
            # MSVC fallback path: yse.lib in lib/, yse.dll in bin/. Not the
            # configuration we ship, but warn rather than miss it silently.
            print(f"warning: {import_lib} not found; archive will lack an import library.")
    elif platform_name == "linux":
        build_dir = Path(args.build_dir)
        if not build_dir.is_absolute():
            build_dir = (ROOT / build_dir).resolve()
        bin_dir = build_dir / "bin"
        if not bin_dir.is_dir():
            print(f"error: {bin_dir} not found. Run 'python yse.py build --release' first.")
            sys.exit(1)
        shared = bin_dir / "libyse.so"
        if not shared.exists():
            print(f"error: {shared} not found.")
            sys.exit(1)
    elif platform_name == "android":
        # Android packaging consumes per-ABI build outputs from CI
        # download-artifact: each subdir under --android-libs holds one
        # libyse.so. The subdir name (with an optional "android-libs-"
        # prefix stripped) becomes the ABI in the bundle's lib/<abi>/ tree.
        libs_root = Path(args.android_libs)
        if not libs_root.is_absolute():
            libs_root = (ROOT / libs_root).resolve()
        if not libs_root.is_dir():
            print(f"error: --android-libs {libs_root} not found.")
            sys.exit(1)
        prefix = "android-libs-"
        for sub in sorted(libs_root.iterdir()):
            if not sub.is_dir():
                continue
            so = sub / "libyse.so"
            if not so.exists():
                continue
            abi = sub.name[len(prefix):] if sub.name.startswith(prefix) else sub.name
            abi_libs[abi] = so
        if not abi_libs:
            print(f"error: no per-ABI libyse.so found under {libs_root}.")
            sys.exit(1)
        print(f"Including ABIs: {', '.join(sorted(abi_libs))}")
        strip_tool = _find_llvm_strip(args.strip_tool)
    else:
        print(f"error: unknown platform {platform_name!r}.")
        sys.exit(1)

    # Prepare staging directory.
    out_root = Path(args.out_dir)
    if not out_root.is_absolute():
        out_root = (ROOT / out_root).resolve()
    # Resolve before staging so a missing/mismatched source tree fails fast.
    android_trees = _android_third_party(args, out_root) if platform_name == "android" else None
    arch_suffix = "android" if platform_name == "android" else f"{platform_name}-x64"
    pkg_name = f"libyse-v{version}-{arch_suffix}"
    stage = out_root / pkg_name
    if stage.exists():
        shutil.rmtree(stage)
    stage.mkdir(parents=True)

    # Copy headers — every .hpp under YseEngine/, preserving subdirectory layout.
    # The C API's *_internal.hpp files are implementation details of the
    # c_api/ translation units, not part of any public contract (#1184).
    src_engine = ROOT / "YseEngine"
    include_root = stage / "include"
    header_count = 0
    for hpp in sorted(src_engine.rglob("*.hpp")):
        if hpp.name.endswith("_internal.hpp"):
            continue
        rel = hpp.relative_to(src_engine)
        target = include_root / rel
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(hpp, target)
        header_count += 1
    print(f"Copied {header_count} header(s) into include/.")

    # Public C API headers -> include/yse_c/, so a binding can generate its
    # FFI from the archive alone (#1184). Consumers include "yse_c/yse_all.h".
    c_api_src = src_engine / "c_api" / "include" / "yse_c"
    c_headers = sorted(c_api_src.glob("*.h"))
    if not c_headers:
        print(f"error: no C API headers found in {c_api_src}.")
        sys.exit(1)
    (include_root / "yse_c").mkdir(parents=True, exist_ok=True)
    for h in c_headers:
        shutil.copy2(h, include_root / "yse_c" / h.name)
    print(f"Copied {len(c_headers)} C API header(s) into include/yse_c/.")

    # Copy the library + (Windows only) bundled runtime DLLs.
    bundled = []
    if platform_name == "windows":
        out_bin = stage / "bin"
        out_lib = stage / "lib"
        out_bin.mkdir()
        out_lib.mkdir()
        shutil.copy2(dll, out_bin / dll.name)
        print(f"Copied {dll.name} into bin/.")
        if import_lib.exists():
            shutil.copy2(import_lib, out_lib / import_lib.name)
            print(f"Copied {import_lib.name} into lib/.")

        mingw_prefix = os.environ.get("MINGW_PREFIX")
        if not mingw_prefix:
            # On a regular Windows shell (cmd/powershell) MINGW_PREFIX is unset.
            # Try a sensible default for MSYS2 CLANG64.
            mingw_prefix = "C:/msys64/clang64"
            print(f"note: MINGW_PREFIX not set; defaulting to {mingw_prefix}")
        elif mingw_prefix.startswith("/"):
            # Inside an MSYS2 shell, MINGW_PREFIX is a POSIX path ("/clang64").
            # The Windows-native Python can't dereference that — convert with cygpath.
            cygpath = shutil.which("cygpath")
            if cygpath is not None:
                try:
                    mingw_prefix = subprocess.check_output(
                        [cygpath, "-w", mingw_prefix], text=True
                    ).strip()
                except subprocess.CalledProcessError:
                    pass
        bundled = _collect_mingw_dlls(out_bin / dll.name, mingw_prefix)
        for d in bundled:
            shutil.copy2(d, out_bin / d.name)
        print(f"Bundled {len(bundled)} runtime DLL(s) into bin/.")
    elif platform_name == "android":
        # JNI-convention lib/<abi>/libyse.so layout. Apps can drop the lib
        # tree straight into src/main/jniLibs/. The archive ships stripped
        # libraries (--strip-unneeded, as the Android Gradle plugin strips
        # them); the unstripped ones, with full debug info for symbolication,
        # go into a separate -symbols archive with the same layout (#1187).
        # Stripping keeps the GNU build-id note, so the two match by build-id.
        out_lib = stage / "lib"
        out_lib.mkdir()
        symbols_stage = out_root / f"{pkg_name}-symbols"
        if symbols_stage.exists():
            shutil.rmtree(symbols_stage)
        for abi, so in abi_libs.items():
            abi_dir = out_lib / abi
            abi_dir.mkdir()
            sym_dir = symbols_stage / "lib" / abi
            sym_dir.mkdir(parents=True)
            shutil.copy2(so, sym_dir / "libyse.so")
            stripped = abi_dir / "libyse.so"
            subprocess.run(
                [str(strip_tool), "--strip-unneeded", "-o", str(stripped), str(so)],
                check=True,
            )
            print(f"Stripped lib/{abi}/libyse.so: {so.stat().st_size // 1024} KiB -> "
                  f"{stripped.stat().st_size // 1024} KiB (unstripped copy in symbols archive).")
    else:  # linux
        out_lib = stage / "lib"
        out_lib.mkdir()
        shutil.copy2(shared, out_lib / shared.name)
        print(f"Copied {shared.name} into lib/.")

    # LICENSE.md
    license_src = ROOT / "LICENSE.md"
    if not license_src.exists():
        print(f"error: {license_src} not found.")
        sys.exit(1)
    shutil.copy2(license_src, stage / "LICENSE.md")

    # NOTICE — third-party attributions (#892).
    notice_src = ROOT / "NOTICE"
    if not notice_src.exists():
        print(f"error: {notice_src} not found.")
        sys.exit(1)
    shutil.copy2(notice_src, stage / "NOTICE")
    if platform_name == "windows":
        _add_windows_license_files(stage, bundled, mingw_prefix,
                                   out_root / "_third_party" / "msys2")
    sndfile_src = None
    if android_trees is not None:
        sndfile_src = _add_android_license_files(stage, android_trees, out_root)

    # Generated README.md
    (stage / "README.md").write_text(
        _make_release_readme(version, platform_name, bundled),
        encoding="utf-8",
    )
    if platform_name == "android":
        # The symbols archive is a binary distribution of the same libraries,
        # so it carries the same license texts and NOTICE.
        shutil.copy2(stage / "LICENSE.md", symbols_stage / "LICENSE.md")
        shutil.copy2(stage / "NOTICE", symbols_stage / "NOTICE")
        shutil.copytree(stage / "licenses", symbols_stage / "licenses")
        (symbols_stage / "README.md").write_text(
            _make_android_symbols_readme(version), encoding="utf-8")

    # Archive — .zip on Windows, .tar.gz on Linux.
    if platform_name == "windows":
        archive = out_root / f"{pkg_name}.zip"
        if archive.exists():
            archive.unlink()
        with zipfile.ZipFile(archive, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=6) as zf:
            for path in sorted(stage.rglob("*")):
                if path.is_file():
                    zf.write(path, arcname=path.relative_to(out_root))
    else:
        archive = out_root / f"{pkg_name}.tar.gz"
        if archive.exists():
            archive.unlink()
        with tarfile.open(archive, "w:gz") as tf:
            tf.add(stage, arcname=pkg_name)

    print(f"\nPackage written to {archive}")
    print(f"Staging dir:       {stage}")
    if platform_name == "android":
        symbols_archive = out_root / f"{pkg_name}-symbols.tar.gz"
        if symbols_archive.exists():
            symbols_archive.unlink()
        with tarfile.open(symbols_archive, "w:gz") as tf:
            tf.add(symbols_stage, arcname=f"{pkg_name}-symbols")
        print(f"Debug symbols:     {symbols_archive}")
        print(f"LGPL source:       {sndfile_src}")




def build_parser():
    parser = argparse.ArgumentParser(
        prog="yse.py",
        description="YSE Sound Engine development workflow CLI.",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog="""examples:
  python yse.py build              configure + build (debug)
  python yse.py build --release    configure + build (release)
  python yse.py build --python     configure + build (debug) with embedded-Python live-coding (YSE_ENABLE_PYTHON=ON)
  python yse.py build --content-pack   configure + build (debug) and fetch the optional SFZ/wavetable content pack (YSE_FETCH_CONTENT_PACK=ON)
  python yse.py test               build tests-debug preset, run ctest (includes the integration suite)
  python yse.py test --python      build tests-debug-python preset so the embedded-interpreter suite runs
  python yse.py bench              build bench preset, run benchmark binary
  python yse.py bench --filter Buffer  run only benchmarks matching 'Buffer'
  python yse.py coverage           coverage preset + report (Linux: gcovr→coverage.xml; Windows: llvm-cov→coverage-llvm.json)
  python yse.py run                run Demo00 from build-debug/bin/
  python yse.py run Demo05         run Demo05 (Reverb) from build-debug/bin/
  python yse.py debug Demo00       launch Demo00 under lldb
  python yse.py clean              remove all build directories
  python yse.py clean --yes        same, without confirmation prompt
  python yse.py analyze            run clang-tidy across YseEngine/ and Tests/ (slow)
  python yse.py analyze YseEngine/dsp/     same, limited to one directory
  python yse.py analyze YseEngine/sound.cpp  same, limited to a single file
  python yse.py format             run clang-format on YseEngine/ and Tests/
  python yse.py dump-patcher-meta  regenerate documentation/source/_data/patcher_objects.json
  python yse.py docs               Doxygen + Sphinx -W, the same docs build CI runs
  python yse.py mingw-check        syntax-check every TU as mingw-w64 code, as CI does (in a container)
  python yse.py package          build a release archive in dist/ (used by CI)
  python yse.py package --platform linux    explicit target platform
  python yse.py package --platform android --android-libs <dir>   multi-ABI bundle from CI per-ABI artefacts
  python yse.py release patch --bump-only   on release/vX.Y.Z-prep: bump VERSION + commit (no tag/push)
  python yse.py release --tag origin/master   tag the dev -> master merge commit, push the tag
  python yse.py release minor --dry-run     preview without writing
""",
    )
    sub = parser.add_subparsers(dest="command", metavar="command")
    sub.required = True

    # build
    p = sub.add_parser(
        "build",
        help="Configure and build the project",
        description="Run cmake --preset debug (or release) followed by cmake --build.",
    )
    p.add_argument(
        "--release", action="store_true",
        help="Use the release preset instead of debug",
    )
    p.add_argument(
        "--python", action="store_true",
        help="Enable the embedded-CPython live-coding feature (YSE_ENABLE_PYTHON=ON; "
             "uses the *-python preset; desktop only)",
    )
    p.add_argument(
        "--content-pack", nargs="*", metavar="NAME",
        help="Fetch the optional instrument content pack (SFZ instruments and "
             "wavetables; YSE_FETCH_CONTENT_PACK=ON). The instrument DSP is "
             "always compiled; this only pulls the factory assets. NAMEs are "
             "what to fetch (YSE_CONTENT_PACK_SELECT, see content/README.md), "
             "by default a small starter selection.",
    )
    p.add_argument(
        "--install-content-pack", action="store_true",
        help="Install the content pack under <prefix>/share/yse/content "
             "(YSE_INSTALL_CONTENT_PACK=ON; implies --content-pack)",
    )
    p.set_defaults(func=cmd_build)

    # test
    p = sub.add_parser(
        "test",
        help="Build the tests-debug preset and run ctest",
        description=(
            "Configures with YSE_BUILD_TESTS=ON (tests-debug preset), builds, "
            "then runs ctest --preset tests-debug.\n\n"
            "The ctest run includes the integration suite "
            "(yse_tests_integration, label `integration`). Its cases that need "
            "a real audio output device return early when none opens, so it "
            "passes headless; on a machine with a device it exercises the live "
            "audio path. Run it alone with "
            "`ctest --preset tests-debug -L integration`.\n\n"
            "If ctest fails, the run's Testing/Temporary/ logs are copied to "
            "Testing/failures/<preset>-<timestamp>/ inside the build directory "
            "before the exit code is propagated, so an intermittent failure is "
            "still readable after the re-run that overwrites them (#738)."
        ),
    )
    p.add_argument(
        "--python", action="store_true",
        help="Enable the embedded-CPython live-coding feature (YSE_ENABLE_PYTHON=ON; "
             "uses the tests-debug-python preset so the embedded-interpreter suite "
             "runs; desktop only)",
    )
    p.add_argument(
        "--host-audio", action="store_true",
        help="With --sanitizer tsan: run the tests-tsan-host ctest preset, which "
             "keeps the host audio server reachable so the device cases drive a "
             "real stream. tools/tsan/host-audio.supp filters out the "
             "uninstrumented libasound/libpipewire/libspa (#1219). Device-timing "
             "assertions are unreliable under TSan on a real stream.",
    )
    p.add_argument(
        "--sanitizer", choices=["asan", "tsan"],
        help="Build the test binary under Address- or ThreadSanitizer. asan: on "
             "Linux the tests-asan preset, filtered to the patcher, send/return, "
             "sample streaming and patch voice tests (the #229 concurrency gate); "
             "on Windows the "
             "tests-asan-windows preset, which runs the whole suite. tsan: the "
             "tests-tsan preset, which runs the whole ctest set minus "
             "yse_unit_tests and yse_tests_contentpack (the engine-wide race "
             "gate, #824). Locally it runs through the tests-tsan-local ctest "
             "preset, which hides the host audio server so the run matches CI's "
             "device-less runners (#1219). Linux/clang only.",
    )
    p.set_defaults(func=cmd_test)

    # bench
    p = sub.add_parser(
        "bench",
        help="Build the bench preset and run the benchmark binary",
        description=(
            "Configures with YSE_BUILD_BENCHMARKS=ON (bench preset), builds in "
            "Release mode, then runs yse_benchmarks from build-bench/bin/.  "
            "google-benchmark is fetched on first configure via FetchContent — "
            "no system package required.\n\n"
            "Filter to a subset with --filter (passed to Google Benchmark as "
            "--benchmark_filter, supports regex).  Use --json for machine-readable "
            "output suitable for the CI comparison action.  Anything after `--` "
            "is forwarded verbatim to the binary."
        ),
    )
    p.add_argument(
        "--filter", default=None,
        help="Regex passed to --benchmark_filter (e.g. 'Buffer.*')",
    )
    p.add_argument(
        "--json", action="store_true",
        help="Emit JSON output (--benchmark_format=json)",
    )
    p.add_argument(
        "extra", nargs="*",
        help="Extra arguments forwarded to yse_benchmarks (use -- to separate)",
    )
    p.set_defaults(func=cmd_bench)

    # coverage
    p = sub.add_parser(
        "coverage",
        help="Coverage build + ctest + report (Linux: gcovr; Windows: llvm-cov)",
        description=(
            "Builds with coverage instrumentation, runs ctest, then generates a "
            "coverage report.\n\n"
            "Linux: uses the 'coverage' preset (YSE_ENABLE_COVERAGE=ON, --coverage "
            "flags, GCC/Clang).  Calls gcovr --sonarqube and writes coverage.xml.  "
            "Configure SonarQube with sonar.coverageReportPaths=coverage.xml.\n\n"
            "Windows (MSYS2 Clang64): uses the 'coverage-windows' preset "
            "(YSE_LLVM_COVERAGE=ON, -fprofile-instr-generate/-fcoverage-mapping).  "
            "Merges .profraw files with llvm-profdata, exports JSON with llvm-cov, "
            "and writes coverage-llvm.json.  "
            "Configure SonarQube with sonar.cfamily.llvm-cov.reportPath=coverage-llvm.json.  "
            "Requires llvm-profdata and llvm-cov on PATH (ship with "
            "mingw-w64-clang-x86_64-clang)."
        ),
    )
    p.set_defaults(func=cmd_coverage)

    # run
    p = sub.add_parser(
        "run",
        help="Run a demo from the debug build",
        description=(
            "Runs a demo executable from build-debug/bin/.  "
            "The working directory is set to build-debug/bin/ because demos "
            "reference audio files via hardcoded relative paths "
            "(../../TestResources/...).  "
            "Default demo: Demo00 (plays drone.ogg — the simplest self-contained demo)."
        ),
    )
    p.add_argument(
        "demo", nargs="?", default="Demo00",
        help="Demo name without path or extension (default: Demo00)",
    )
    p.set_defaults(func=cmd_run)

    # debug
    p = sub.add_parser(
        "debug",
        help="Launch a demo under lldb",
        description=(
            "Launches the named demo under lldb from build-debug/bin/.  "
            "Requires lldb on PATH."
        ),
    )
    p.add_argument(
        "demo", nargs="?", default="Demo00",
        help="Demo name without path or extension (default: Demo00)",
    )
    p.set_defaults(func=cmd_debug)

    # clean
    p = sub.add_parser(
        "clean",
        help="Remove build directories and coverage artifacts",
        description=(
            "Removes build/, build-debug/, build-tests/, build-coverage/, "
            "and coverage.xml.  Asks for confirmation unless --yes is passed."
        ),
    )
    p.add_argument(
        "--yes", "-y", action="store_true",
        help="Skip the confirmation prompt",
    )
    p.set_defaults(func=cmd_clean)

    # analyze
    p = sub.add_parser(
        "analyze",
        help="Run clang-tidy (or sonar-scanner) against the source",
        description=(
            "Runs clang-tidy against compile_commands.json.  "
            "With no target, analyzes every .cpp file under YseEngine/ and "
            "Tests/ (slow — full tree).  "
            "Pass a file or directory to narrow the scope, e.g. "
            "'analyze YseEngine/dsp/' or 'analyze YseEngine/sound.cpp'.  "
            "If clang-tidy is not found but sonar-scanner is on PATH, falls back "
            "to sonar-scanner (target argument is ignored in that case).  "
            "If neither is found, prints install hints."
        ),
    )
    p.add_argument(
        "target", nargs="?",
        help="Optional .cpp file or directory to limit analysis to (default: full tree)",
    )
    p.set_defaults(func=cmd_analyze)

    # check
    p = sub.add_parser(
        "check",
        help="Run the quick gates in one call and print only the failures",
        description=(
            "Runs clang-format (whole tree, check only), a tests-debug build, "
            "clang-tidy on the changed .cpp files and the ctest entries of "
            "--suites.  A step that passes prints one line; a step that fails "
            "prints its findings and the path of its full log in "
            "build-tests/check-logs/.  Exits 1 if a step failed, 2 on bad "
            "arguments.  Not covered: the full suite, mingw-check, docs."
        ),
    )
    p.add_argument(
        "files", nargs="*",
        help="Files to analyze (default: changed and untracked files, from git)",
    )
    p.add_argument(
        "--suites", metavar="A,B",
        help="Test suites to run, comma-separated, e.g. patcher,dsp",
    )
    p.add_argument(
        "--base", default="HEAD",
        help="Without files: take the files that differ from this commit (default: HEAD)",
    )
    p.set_defaults(func=cmd_check)

    # dump-patcher-meta
    p = sub.add_parser(
        "dump-patcher-meta",
        help="Regenerate the patcher_objects.json snapshot consumed by the docs",
        description=(
            "Builds the dump_patcher_meta executable (YSE_BUILD_TOOLS=ON, "
            "build-tools/ directory) and runs it to (re)generate the JSON "
            "snapshot of every registered patcher object's in-code metadata.\n\n"
            "The default output path is documentation/source/_data/patcher_objects.json, "
            "which is rendered into the per-category pages under "
            "documentation/source/patcher/objects/ by "
            "the Sphinx pre-build hook in documentation/source/conf.py. Re-run this "
            "command after changing ADD_DESCRIPTION / ADD_CATEGORY / INLET_DOC / "
            "OUTLET_DOC / PARAM_DOC in any patcher object so the rendered docs match."
        ),
    )
    p.add_argument(
        "-o", "--output", default=None,
        help="Override the output path (default: documentation/source/_data/patcher_objects.json)",
    )
    p.set_defaults(func=cmd_dump_patcher_meta)

    # check-sfz
    p = sub.add_parser(
        "check-sfz",
        help="Report which .sfz instruments the sampler plays as written",
        description=(
            "Builds the check_sfz tool (Release, build-tools-release/) and runs it on "
            "every .sfz file in the given folders. Prints a Markdown table: dropped "
            "regions, skipped opcodes, memory, and notes that stay silent or clip. "
            "See \"Checking instruments\" in content/README.md."
        ),
    )
    p.add_argument("paths", nargs="+", metavar="PATH", help="An .sfz file or a folder")
    p.add_argument("--json", metavar="FILE", help="Also write everything found to FILE")
    p.set_defaults(func=cmd_check_sfz)

    # render-voice
    p = sub.add_parser(
        "render-voice",
        help="Write WAV files of a synth voice type, to listen to it",
        description=(
            "Builds the render_voice tool (Release, build-tools-release/) and plays a "
            "fixed phrase on each preset of a voice type, without an audio device: a "
            "low, a middle and a high note, one note at four velocities, a chord and a "
            "long note. Writes FOLDER/<type>_<preset>.wav."
        ),
    )
    p.add_argument("type", metavar="TYPE", help="sine, va or fm")
    p.add_argument("folder", metavar="FOLDER", help="Where the files go")
    p.add_argument("--set", metavar="NAME=VALUE", action="append", default=[],
                   help="Set a parameter in every preset, by a number or the label of a "
                        "choice (filter_cutoff=800, osc1_wave=pulse); repeatable")
    p.add_argument("--rate", metavar="HZ", type=int, default=48000,
                   help="Sample rate (default: 48000)")
    p.set_defaults(func=cmd_render_voice)

    # docs
    p = sub.add_parser(
        "docs",
        help="Build the docs exactly as CI does (Doxygen + Sphinx -W)",
        description=(
            "Runs `doxygen Doxyfile` and then `sphinx-build -W --keep-going -b "
            "html source build/html` in documentation/, the same steps as the "
            "Build (Doxygen + Sphinx) CI job.  Any Doxygen or Sphinx warning "
            "fails the command, including the conf.py checks on "
            "documentation/source/_data/patcher_notes/ (unknown, duplicate or "
            "miscategorised objects, or notes that name Max).  Run it after "
            "touching documentation/ or any patcher object's metadata or notes.  "
            "Requires doxygen on PATH (CI pins 1.17.0) and the packages in "
            "documentation/requirements.txt."
        ),
    )
    p.set_defaults(func=cmd_docs)

    # mingw-check
    p = sub.add_parser(
        "mingw-check",
        help="Syntax-check every engine and test TU as mingw-w64 code, as CI does",
        description=(
            "Runs tools/ci-linux/mingw_syntax_check.py, the \"Syntax-check as "
            "mingw-w64\" job of windows-headers.yml: a Linux configure's "
            "compile_commands.json gives every YseEngine/ and Tests/ TU, and each "
            "is compiled with clang++ --target=x86_64-w64-mingw32 -fsyntax-only "
            "against Ubuntu's mingw-w64 headers.  It is the only check that "
            "compiles a source built only on Linux as Windows code (#1452).\n\n"
            "By default it runs in the tools/ci-linux/Dockerfile.mingw image "
            "(podman, else docker), which carries the job's Ubuntu release and "
            "packages; the image is built on first use and the configure goes to "
            "build-mingw-container/.  --native runs the script on the host "
            "instead, for Ubuntu with the job's packages installed.\n\n"
            "Exit status: 0 every TU passes, 1 a TU fails, 2 a setup problem "
            "(no container engine, the image build, the toolchain probe)."
        ),
    )
    p.add_argument(
        "--native", action="store_true",
        help="Run on the host, not in the container (needs the packages "
             "windows-headers.yml installs)",
    )
    p.add_argument(
        "--filter", default=None,
        help="Regex on the repo-relative path: check only matching TUs "
             "(e.g. 'Tests/support')",
    )
    p.add_argument(
        "--jobs", "-j", type=int, default=None,
        help="TUs compiled at a time (default: CMAKE_BUILD_PARALLEL_LEVEL, else "
             "the CPU count)",
    )
    p.add_argument(
        "--rebuild-image", action="store_true",
        help="Rebuild the image from a fresh base with current packages, as CI "
             "installs them on every run",
    )
    p.set_defaults(func=cmd_mingw_check)

    # format
    p = sub.add_parser(
        "format",
        help="Run clang-format -i on YseEngine/ and Tests/",
        description=(
            "Formats all .cpp/.hpp/.h files under YseEngine/ and Tests/ "
            "using the .clang-format file at the repo root.  "
            "Run 'git diff' afterwards to review changes."
        ),
    )
    p.set_defaults(func=cmd_format)

    # package
    p = sub.add_parser(
        "package",
        help="Build a release archive (headers + shared lib) under dist/",
        description=(
            "Stages a release tree under dist/libyse-vX.Y.Z-<platform>-x64/ and "
            "produces a zip (Windows) or tar.gz (Linux) of the same.  The shared "
            "library is read from <build-dir>/bin/ — run `python yse.py build "
            "--release` first to populate it.\n\n"
            "Windows packages bundle every runtime DLL libyse.dll depends on "
            "(walked from objdump -p, filtered to MINGW_PREFIX/bin/) so the zip "
            "is drop-in on any Windows machine.  Linux packages do not bundle "
            "deps — consumers install PortAudio, libsndfile, ALSA and JACK from "
            "their distro package manager (RtMidi is linked statically; the "
            "packages are in docs/release-notes/linux-runtime-deps.md).\n\n"
            "Android packages (multi-ABI, from --android-libs) ship stripped "
            "libraries; next to the archive they write a -symbols archive with the "
            "unstripped ones and the LGPL libsndfile source tarball, each its own "
            "release asset.\n\n"
            "The version is read from YseEngine/system.hpp (`VERSION = \"X.Y.Z\"`)."
        ),
    )
    p.add_argument(
        "--platform", choices=("auto", "linux", "windows", "android"), default="auto",
        help="Target platform (default: derived from the host OS)",
    )
    p.add_argument(
        "--build-dir", default="build",
        help="CMake build directory whose bin/ holds libyse.* (default: build)",
    )
    p.add_argument(
        "--out-dir", default="dist",
        help="Where to stage the package and write the archive (default: dist)",
    )
    # Android is special: each ABI is cross-compiled in its own CI job, then
    # the package step consumes the downloaded artifacts. Each subdir under
    # this directory is treated as one ABI (its name, stripped of an optional
    # `android-libs-` prefix, becomes the ABI name in the bundle's lib/<abi>/
    # layout). Ignored for non-android platforms.
    p.add_argument(
        "--android-libs", default="android-libs",
        help="Directory of per-ABI libyse.so subdirs (android only; default: android-libs)",
    )
    # libsndfile (LGPL-2.1) and Oboe (Apache-2.0) are statically linked into the
    # Android libyse.so, so the archive carries their license texts and the
    # libsndfile source (#892). Without these, the trees are shallow-cloned at
    # the tags pinned in CMakeLists.txt.
    p.add_argument(
        "--sndfile-src", default=None,
        help="libsndfile source tree at the pinned tag (android only; default: clone it)",
    )
    p.add_argument(
        "--oboe-src", default=None,
        help="Oboe source tree at the pinned tag (android only; default: clone it)",
    )
    # The Android archive ships stripped libraries; the unstripped ones go into
    # a separate -symbols archive (#1187).
    p.add_argument(
        "--strip-tool", default=None,
        help="llvm-strip used to strip the Android libyse.so files (android only; "
             "default: from $ANDROID_NDK_HOME/ROOT, else llvm-strip on PATH)",
    )
    p.set_defaults(func=cmd_package)

    # release
    p = sub.add_parser(
        "release",
        help="Bump VERSION in system.hpp (--bump-only), or tag a release commit (--tag)",
        description=(
            "Release flow (two PRs, see .claude/skills/release/SKILL.md):\n"
            "  1. On release/vX.Y.Z-prep (cut from dev): `release <level> --bump-only` "
            "bumps the version string in YseEngine/system.hpp by one component "
            "and commits it as `Release vX.Y.Z` -- no tag, no push.  The bump "
            "reaches dev through the prep PR and master through the dev -> master PR.\n"
            "  2. After the dev -> master PR merges: `release --tag origin/master` "
            "tags that commit vX.Y.Z (the version is read from system.hpp at the "
            "commit) and pushes the tag, which triggers "
            ".github/workflows/release.yml to build and publish the GitHub Release.\n\n"
            "Without --bump-only or --tag (discouraged: it pushes straight to the "
            "branch, which branch protection rejects on master) the command bumps, "
            "commits, tags and pushes in one go from 'master' or 'dev'.\n\n"
            "Pre-flight checks: the branch must be release/vX.Y.Z-prep for the "
            "computed version (--bump-only) or 'master'/'dev' (default), the "
            "working tree must be clean, and the new tag must not already exist."
        ),
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    p.add_argument(
        "level", nargs="?", choices=("patch", "minor", "major"),
        help="Which version component to bump (omit with --tag)",
    )
    p.add_argument(
        "--bump-only", action="store_true",
        help="Commit the bump on release/vX.Y.Z-prep; do not tag or push",
    )
    p.add_argument(
        "--tag", metavar="COMMIT", default=None,
        help="Tag COMMIT (e.g. origin/master) as v<VERSION at COMMIT> and push the tag; no bump",
    )
    p.add_argument(
        "--dry-run", action="store_true",
        help="Print the planned bump without writing, committing, or pushing",
    )
    p.add_argument(
        "--no-push", action="store_true",
        help="Tag (and in the default mode, commit) locally, but do not push to origin",
    )
    p.set_defaults(func=cmd_release)

    return parser


def main():
    parser = build_parser()
    args = parser.parse_args()
    args.func(args)


if __name__ == "__main__":
    main()
