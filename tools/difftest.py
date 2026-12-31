#!/usr/bin/env python3
"""Differential tests: run each tests/test_*.py under CPython 3.12 and
under bpython, and compare standard output and exit status.

    python3.12 tools/difftest.py            # run all, enforce the floor
    python3.12 tools/difftest.py NAME...    # run the named tests, verbose
    python3.12 tools/difftest.py --update   # rewrite tests/passing.txt

tests/passing.txt lists the tests that must pass. A listed test that
fails is a regression and makes the run fail; an unlisted test that
passes is reported so the list can be extended with --update.
"""

import argparse
import concurrent.futures
import difflib
import os
import py_compile
import shutil
import signal
import subprocess
import sys
import threading
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TESTS = os.path.join(ROOT, "tests")
FLOOR = os.path.join(TESTS, "passing.txt")
TIMEOUT = 30
PRLIMIT = shutil.which("prlimit")
CPY_AS_LIMIT = 3 << 30      # 3 GiB soft cap prevents 8+ GiB fuzz spikes
BPY_AS_LIMIT = 3 << 30      # 3 GiB soft cap (1 GiB World.mem + runtime)
DEFAULT_MAX_RSS_MB = 2048   # 2 GiB hard RSS watchdog per process group
CRASH_SIGNALS = {
    -signal.SIGSEGV,
    -signal.SIGBUS,
    -signal.SIGILL,
    -signal.SIGABRT,
    -signal.SIGFPE,
}


def _pgid_rss_kb(pgid):
    """Total resident set size in KiB across all processes in process group `pgid`."""
    try:
        out = subprocess.check_output(
            ["ps", "-axo", "pgid=,rss="],
            stderr=subprocess.DEVNULL,
            text=True,
        )
    except Exception:
        return 0
    total = 0
    for line in out.splitlines():
        parts = line.split()
        if len(parts) == 2:
            try:
                if int(parts[0]) == pgid:
                    total += int(parts[1])
            except ValueError:
                pass
    return total


def _drain(stream, sink):
    try:
        sink.append(stream.read())
    except Exception:
        sink.append(b"")


def run(argv, as_limit=None, timeout=TIMEOUT, max_rss_mb=DEFAULT_MAX_RSS_MB):
    """Standard output and exit status of a command, or the reason it
    could not finish. Enforces both a wall-clock timeout and a hard
    process-group RSS ceiling (critical on macOS where prlimit/RLIMIT_AS
    do not bound allocations)."""
    if PRLIMIT and as_limit is not None:
        argv = [PRLIMIT, f"--as={as_limit}:", "--", *argv]
    p = subprocess.Popen(argv, cwd=TESTS, stdout=subprocess.PIPE,
                         stderr=subprocess.PIPE, stdin=subprocess.DEVNULL,
                         start_new_session=True)
    out_buf = []
    err_buf = []
    t_out = threading.Thread(target=_drain, args=(p.stdout, out_buf), daemon=True)
    t_err = threading.Thread(target=_drain, args=(p.stderr, err_buf), daemon=True)
    t_out.start()
    t_err.start()
    deadline = time.monotonic() + timeout
    rss_limit_kb = max_rss_mb * 1024 if max_rss_mb > 0 else 0
    next_rss_check = time.monotonic() + 0.1
    reason = None
    try:
        while True:
            rc = p.poll()
            if rc is not None:
                break
            now = time.monotonic()
            if now >= deadline:
                reason = "timeout"
                break
            if rss_limit_kb and now >= next_rss_check:
                next_rss_check = now + 0.15
                if _pgid_rss_kb(p.pid) > rss_limit_kb:
                    reason = f"rss>{max_rss_mb}MiB"
                    break
            time.sleep(0.02)
        if reason is not None:
            try:
                os.killpg(p.pid, signal.SIGKILL)
            except OSError:
                p.kill()
            p.wait(timeout=5)
            t_out.join(timeout=2)
            t_err.join(timeout=2)
            return b"", reason, b""
        t_out.join(timeout=5)
        t_err.join(timeout=5)
        return (out_buf[0] if out_buf else b""), p.returncode, (err_buf[0] if err_buf else b"")
    finally:
        try:
            os.killpg(p.pid, signal.SIGKILL)
        except OSError:
            pass


def run_case(name, bpython, no_pyc=False, timeout=TIMEOUT, max_rss_mb=DEFAULT_MAX_RSS_MB):
    """Returns (name, passed, report); passed is None for a test that
    cannot be judged."""
    src = os.path.join(TESTS, name + ".py")
    if no_pyc:
        try:
            with open(src, "rb") as f:
                compile(f.read(), src, "exec")
        except SyntaxError as e:
            return name, False, f"does not compile: {e.msg}"
        cpy_argv = [sys.executable, "-B", src]
        bpy_argv = [bpython, "-B", src]
    else:
        try:
            py_compile.compile(src, doraise=True)
        except py_compile.PyCompileError as e:
            return name, False, f"does not compile: {e.msg.strip()}"
        cpy_argv = [sys.executable, src]
        bpy_argv = [bpython, src]
    want_out, want_rc, want_err = run(cpy_argv, CPY_AS_LIMIT, timeout=timeout, max_rss_mb=max_rss_mb)
    if (want_rc != 0 and b"Traceback (most recent call last)" in want_err) \
            or want_rc in CRASH_SIGNALS \
            or isinstance(want_rc, str):
        # Not a usable reference: bpython failing or crashing too would look
        # like agreement.
        return name, None, f"fails under CPython ({want_rc})"
    got_out, got_rc, got_err = run(bpy_argv, BPY_AS_LIMIT, timeout=timeout, max_rss_mb=max_rss_mb)
    if (want_out, want_rc) == (got_out, got_rc):
        return name, True, ""
    report = []
    if want_rc != got_rc:
        report.append(f"exit status: want {want_rc}, got {got_rc}")
    diff = difflib.unified_diff(
        want_out.decode("utf-8", "replace").splitlines(),
        got_out.decode("utf-8", "replace").splitlines(),
        "cpython", "bpython", lineterm="", n=1)
    report.extend(list(diff)[:20])
    tail = got_err.decode("utf-8", "replace").strip().splitlines()[-6:]
    report.extend("stderr: " + line for line in tail)
    return name, False, "\n".join(report)


def compile_helpers():
    """Precompiles helper modules and packages imported by the tests to
    speed up parallel runs. A helper that does not compile is left alone:
    some are broken on purpose."""
    for folder, dirs, files in os.walk(TESTS):
        dirs[:] = [d for d in dirs if d != "__pycache__"]
        for f in files:
            is_test = folder == TESTS and f.startswith("test_")
            if f.endswith(".py") and not is_test:
                try:
                    py_compile.compile(os.path.join(folder, f), doraise=True)
                except (py_compile.PyCompileError, OSError):
                    pass


def all_cases():
    return sorted(f[:-3] for f in os.listdir(TESTS)
                  if f.startswith("test_") and f.endswith(".py"))


def read_floor():
    if not os.path.exists(FLOOR):
        return set()
    with open(FLOOR) as f:
        return {line.strip() for line in f if line.strip()}


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("names", nargs="*", help="tests to run (default: all)")
    ap.add_argument("--bpython", default=os.path.join(ROOT, "bpython"))
    ap.add_argument("--update", action="store_true",
                    help="rewrite tests/passing.txt from this run")
    default_jobs = os.cpu_count() if PRLIMIT else min(4, os.cpu_count() or 1)
    ap.add_argument("-j", "--jobs", type=int, default=default_jobs)
    ap.add_argument("--timeout", type=int, default=TIMEOUT,
                    help="per-process wall timeout in seconds (default 30)")
    ap.add_argument("--max-rss-mb", type=int, default=DEFAULT_MAX_RSS_MB,
                    help="hard process-group RSS cap in MiB (default 2048)")
    ap.add_argument("--progress", action="store_true",
                    help="print periodic progress and slow test notices")
    ap.add_argument("--no-pyc", action="store_true",
                    help="do not precompile tests/helpers; pass -B to run from .py")
    args = ap.parse_args()
    if sys.version_info[:2] != (3, 12):
        sys.exit("difftest: run with python3.12; bpython reads 3.12 bytecode")
    args.bpython = os.path.abspath(args.bpython)
    if not os.path.exists(args.bpython):
        sys.exit(f"difftest: {args.bpython} not found; build it first")

    no_pyc = args.no_pyc or sys.dont_write_bytecode
    if not no_pyc:
        compile_helpers()
    names = [n.removesuffix(".py") for n in args.names] or all_cases()
    results = []
    if args.progress:
        t_start = time.monotonic()
        done = 0
        total = len(names)
        with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
            futs = {}
            for n in names:
                futs[pool.submit(run_case, n, args.bpython, no_pyc,
                                 args.timeout, args.max_rss_mb)] = (n, time.monotonic())
            for fut in concurrent.futures.as_completed(futs):
                n, _ = futs[fut]
                res = fut.result()
                results.append(res)
                done += 1
                if done % 200 == 0 or done == total:
                    print(f"[{done}/{total}] {time.monotonic() - t_start:.1f}s "
                          f"(latest: {n})", flush=True)
        results.sort(key=lambda r: r[0])
    else:
        with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
            results = list(pool.map(
                lambda n: run_case(n, args.bpython, no_pyc,
                                   args.timeout, args.max_rss_mb), names))

    passed = {n for n, ok, _ in results if ok}
    unusable = sorted(n for n, ok, _ in results if ok is None)
    floor = read_floor()
    regressions = sorted(n for n, ok, _ in results if ok is False and n in floor)
    gained = sorted(passed - floor)
    for name, ok, report in results:
        if ok is False and (args.names or name in floor):
            print(f"FAIL {name}\n{report}\n")
    if unusable:
        print("skipped, fail under CPython: " + " ".join(unusable))
    if args.update and not args.names:
        with open(FLOOR, "w") as f:
            f.writelines(n + "\n" for n in sorted(passed))
        print(f"wrote {len(passed)} names to tests/passing.txt")
    elif gained:
        print("passing but not listed: " + " ".join(gained))
    print(f"{len(passed)} of {len(results) - len(unusable)} passed, "
          f"{len(regressions)} regression(s)")
    return 1 if regressions or (args.names and len(passed) != len(names)) \
        else 0


if __name__ == "__main__":
    sys.exit(main())
