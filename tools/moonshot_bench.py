#!/usr/bin/env python3
"""Moonshot scoreboards: ./bpython against CPython 3.12, kept apart.

A cold process, a running interpreter and a resident worker have different
limits, so one number for all three hides a slow engine behind a fast start.
This tool measures each on its own:

    cold        whole processes, interleaved: wall time, CPU time, peak RSS,
                and on macOS retired instructions and private memory
    in_process  the same bodies and small operations without the start
    idle        in-process rows while one other thread waits on an Event
    worker      one `--btest-worker`: latency, state leaks, memory growth
    c_lines     lines in src/ffi, written by hand or generated

The report starts with a scorecard of these, and has the memory of the cold
rows in a table of its own. Each table shows CPython next to bpython, and with
`--compare` also bpython in the saved result.

Usage:
    python3.12 tools/moonshot_bench.py --write tools/moonshot_baseline.json
    python3.12 tools/moonshot_bench.py --compare tools/moonshot_baseline.json
    python3.12 tools/moonshot_bench.py --bin /path/to/another/bpython

The whole run takes about a minute. `--sections cold,worker` runs a part.
The pytest row needs pytest, either in the CPython that runs this tool or in
a directory given with `--pytest-site`. Times on a busy host are only hints.
Instructions do not depend on the load, so judge small changes by them.
"""

import argparse
import hashlib
import json
import math
import os
import platform
import re
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path

from bench import WORKLOADS, git_head, read_toolchain

ROOT = Path(__file__).resolve().parent.parent
SECTIONS = ("cold", "in_process", "idle", "worker", "c_lines")
GENERATED_C = {"cjk_tables.h", "frozen_stdlib.c", "optlib_syms.h"}

COMPUTE = {
    "int_loop": WORKLOADS["int_loop"][1],
    "float_math": WORKLOADS["float_math"][1],
    "fib26": WORKLOADS["fib_rec"][1],
    "method_calls": WORKLOADS["oop_dispatch"][1],
    "generator": WORKLOADS["gen_itertools"][1],
    "fstrings": WORKLOADS["str_fmt"][1],
    "dict_list": WORKLOADS["dict_list"][1],
    "json": """import json
doc = [{"id": i, "name": f"user-{i}", "tags": ["a", "b"], "x": i * 0.5}
       for i in range(400)]
for _ in range(50):
    back = json.loads(json.dumps(doc))
assert back == doc
""",
    "re": """import re
text = "alpha-12 beta_7 gamma 2024-05-06 x@y.org " * 400
pat = re.compile(r"[a-z]+[-_]\\d+|\\d{4}-\\d\\d-\\d\\d")
for _ in range(50):
    hits = pat.findall(text)
assert len(hits) == 1200
""",
    "sqlite": """import sqlite3
db = sqlite3.connect(":memory:")
db.execute("create table t(a integer, b text)")
db.executemany("insert into t values(?, ?)",
               ((i, "row") for i in range(50_000)))
assert db.execute("select count(*) from t").fetchone() == (50_000,)
db.close()
""",
}

COLD = {
    "pass": "pass\n",
    "imports7": "import json, re, unittest, typing, dataclasses, pathlib, "
                "logging\n",
    "import_pytest": "import pytest\n",
    **COMPUTE,
}

# Small operations. Real programs look like these, not like one tight loop.
SMALL = {
    "int_loop_in_function": """def f():
    s = 0
    for i in range(1_000_000): s += i
    return s
f()
""",
    "attribute_read": """class C: pass
def f(c):
    for _ in range(100_000): c.x
c = C(); c.x = 1
f(c)
""",
    "small_call": """def g(a): return a
def f():
    for i in range(100_000): g(i)
f()
""",
    "list_append": """def f():
    out = []
    for i in range(100_000): out.append(i)
f()
""",
    "dict_get_str": """d = {f"k{i}": i for i in range(64)}
def f(ks):
    for _ in range(2_000):
        for k in ks: d[k]
f(list(d))
""",
    "try_except": """def f():
    for _ in range(10_000):
        try: raise ValueError
        except ValueError: pass
f()
""",
    "sqlite_execute": """import sqlite3
db = sqlite3.connect(":memory:")
db.execute("create table t(a integer, b text)")
for i in range(20_000):
    db.execute("insert into t values(?, ?)", (i, "row"))
db.close()
""",
    "sqlite_select": """import sqlite3
db = sqlite3.connect(":memory:")
db.execute("create table t(a integer primary key, b text)")
db.executemany("insert into t values(?, ?)", ((i, "r") for i in range(5_000)))
for i in range(5_000):
    db.execute("select b from t where a = ?", (i,)).fetchone()
db.close()
""",
}

IDLE = ("int_loop", "method_calls", "float_math", "fib26", "fstrings")

# Runs inside each interpreter. argv: rows file, repeats, "idle" or "alone".
DRIVER = """import json, sys, threading, time
rows = json.load(open(sys.argv[1]))
gate = threading.Event()
if sys.argv[3] == "idle":
    up = threading.Event()
    waiter = threading.Thread(target=lambda: (up.set(), gate.wait()))
    waiter.start()
    up.wait()
    time.sleep(0.02)
out = {}
for name, src in rows.items():
    code = compile(src, name, "exec")
    best = None
    for turn in range(int(sys.argv[2])):
        ns = {"__name__": "bench"}
        t0 = time.perf_counter_ns()
        exec(code, ns)
        dt = time.perf_counter_ns() - t0
        if turn and (best is None or dt < best):
            best = dt
    out[name] = best / 1e6
gate.set()
print(json.dumps(out))
"""

TRIVIAL_TEST = """import unittest
class T(unittest.TestCase):
    def test_one(self): self.assertEqual(1 + 1, 2)
if __name__ == "__main__": unittest.main()
"""

LEAK_SET = """import builtins, json, os, string, sys, unittest
class T(unittest.TestCase):
    def test_leak(self):
        string.moonshot_leak = 1
        json.JSONEncoder.item_separator = ";"
        unittest.TestCase.moonshot_leak = 1
        builtins.moonshot_leak = 1
        os.environ["MOONSHOT_LEAK"] = "1"
        sys.setrecursionlimit(1234)
        os.umask(0o077)
        os.chdir("/")
"""

LEAK_CHECK = """import builtins, json, os, string, sys, unittest
class T(unittest.TestCase):
    def test_module_attribute(self):
        self.assertFalse(hasattr(string, "moonshot_leak"))
    def test_json_class_attribute(self):
        self.assertEqual(json.JSONEncoder.item_separator, ", ")
    def test_base_class_attribute(self):
        self.assertFalse(hasattr(unittest.TestCase, "moonshot_leak"))
    def test_builtins(self):
        self.assertFalse(hasattr(builtins, "moonshot_leak"))
    def test_environ(self):
        self.assertNotIn("MOONSHOT_LEAK", os.environ)
    def test_recursion_limit(self):
        self.assertEqual(sys.getrecursionlimit(), 1000)
    def test_umask(self):
        now = os.umask(0o022)
        os.umask(now)
        self.assertEqual(now, 0o022)
    def test_cwd(self):
        self.assertNotEqual(os.getcwd(), "/")
"""
LEAK_PROBES = LEAK_CHECK.count("def test_")


class Engine:
    """One interpreter with an environment that no user setting reaches."""

    def __init__(self, name, exe, tmp):
        self.name = name
        self.exe = str(exe)
        self.env = {
            "PATH": "/usr/bin:/bin", "HOME": str(tmp), "TMPDIR": str(tmp),
            "LC_ALL": "en_US.UTF-8" if sys.platform == "darwin" else "C.UTF-8",
            "PYTHONHASHSEED": "0",
        }
        if name == "bpython":
            self.env.update(BPYTHON_STDLIB=str(ROOT / "stdlib"),
                            XDG_CACHE_HOME=str(tmp / "cache"))
            if "BPYTHON_OFF" in os.environ:
                self.env["BPYTHON_OFF"] = os.environ["BPYTHON_OFF"]

    def launch(self, *args, quiet=False):
        """Runs one process. Returns wall ms, CPU ms and peak RSS in MiB.

        On Linux the peak starts at the size of this tool, which the child
        shares until it execs. Use that column on macOS.
        """
        null = [(os.POSIX_SPAWN_OPEN, fd, os.devnull, os.O_WRONLY, 0)
                for fd in ((1, 2) if quiet else (1,))]
        argv = [self.exe, *map(str, args)]
        t0 = time.perf_counter_ns()
        pid = os.posix_spawn(self.exe, argv, self.env, file_actions=null)
        _, status, use = os.wait4(pid, 0)
        wall = (time.perf_counter_ns() - t0) / 1e6
        if status != 0:
            raise RuntimeError(f"{self.name} {args} ended with {status}")
        scale = 1 << 20 if sys.platform == "darwin" else 1 << 10
        return wall, (use.ru_utime + use.ru_stime) * 1e3, use.ru_maxrss / scale

    def usage(self, *args):
        """Retired instructions in millions and private memory in MiB.

        The least of three runs. macOS only: `time` prints neither on Linux.
        """
        best = {}
        for _ in range(3):
            err = subprocess.run(
                ["/usr/bin/time", "-l", self.exe, *map(str, args)],
                env=self.env, check=True, capture_output=True, text=True).stderr
            for key, text in (("minstr", "instructions retired"),
                              ("private_mib", "peak memory footprint")):
                if got := re.search(rf"(\d+)\s+{text}", err):
                    best[key] = min(int(got[1]), best.get(key, int(got[1])))
        out = {}
        if "minstr" in best:
            out["minstr"] = round(best["minstr"] / 1e6, 1)
        if "private_mib" in best:
            out["private_mib"] = round(best["private_mib"] / (1 << 20), 2)
        return out

    def output(self, *args):
        return subprocess.run([self.exe, *map(str, args)], env=self.env,
                              check=True, capture_output=True, text=True).stdout


def ratio(row):
    """How many times faster bpython is than CPython."""
    row["speedup"] = round(row["cpython_ms"] / row["bpython_ms"], 2)
    return row


def run_cold(engines, tmp, rounds, pytest_site):
    rows = {}
    paths = {}
    samples = {}
    for name, src in COLD.items():
        path = tmp / f"cold_{name}.py"
        if name == "import_pytest" and pytest_site:
            src = f"import sys\nsys.path.append({str(pytest_site)!r})\n{src}"
        path.write_text(src)
        try:
            for e in engines:  # Also fills both bytecode caches.
                e.launch(path)
        except RuntimeError as err:
            if name != "import_pytest":
                raise
            rows[name] = {"skipped": "pytest cannot be imported"}
            print(f"moonshot_bench: {name} skipped: {err}", file=sys.stderr)
            continue
        paths[name] = path
        samples[name] = {e.name: [] for e in engines}
    for turn in range(rounds + 1):
        for name, path in paths.items():
            # Swap the order each round, so neither engine is always second.
            for e in engines if turn % 2 else engines[::-1]:
                got = e.launch(path)
                if turn:
                    samples[name][e.name].append(got)
    for name, by_engine in samples.items():
        row = rows[name] = {}
        if sys.platform == "darwin":
            for e in engines:
                row.update((f"{e.name}_{key}", value) for key, value
                           in e.usage(paths[name]).items())
        for engine, got in by_engine.items():
            wall, cpu, rss = zip(*got)
            row[f"{engine}_ms"] = round(statistics.median(wall), 2)
            row[f"{engine}_min_ms"] = round(min(wall), 2)
            row[f"{engine}_cpu_ms"] = round(statistics.median(cpu), 2)
            row[f"{engine}_peak_rss_mib"] = round(max(rss), 1)
        ratio(row)
    return {name: rows[name] for name in COLD}


def run_bodies(engines, tmp, bodies, rounds, mode):
    """The fastest run of each body, over `rounds` interleaved processes."""
    driver = tmp / "driver.py"
    driver.write_text(DRIVER)
    table = tmp / f"rows_{mode}.json"
    table.write_text(json.dumps(bodies))
    best = {}
    for turn in range(rounds):
        for e in engines if turn % 2 else engines[::-1]:
            got = json.loads(e.output(driver, table, 7, mode))
            for name, ms in got.items():
                key = (name, e.name)
                best[key] = min(ms, best.get(key, ms))
    return {name: ratio({f"{e.name}_ms": round(best[name, e.name], 3)
                         for e in engines}) for name in bodies}


def run_idle(engines, tmp, rounds):
    bodies = {name: COMPUTE[name] for name in IDLE}
    alone = run_bodies(engines, tmp, bodies, rounds, "alone")
    idle = run_bodies(engines, tmp, bodies, rounds, "idle")
    for name, row in idle.items():
        for e in engines:
            before = alone[name][f"{e.name}_ms"]
            row[f"{e.name}_alone_ms"] = before
            row[f"{e.name}_slowdown"] = round(row[f"{e.name}_ms"] / before, 2)
    return idle


def rss_mib(pid):
    out = subprocess.check_output(["ps", "-o", "rss=", "-p", str(pid)])
    return int(out) / 1024


def run_worker(engines, tmp, requests=300, pairs=25):
    bpython, cpython = engines
    files = {"trivial": TRIVIAL_TEST, "leak_set": LEAK_SET,
             "leak_check": LEAK_CHECK}
    for name, src in files.items():
        files[name] = str(tmp / f"test_{name}.py")
        Path(files[name]).write_text(src)
    old_mask = os.umask(0o022)
    try:
        proc = subprocess.Popen([bpython.exe, "--btest-worker"],
                                env=bpython.env, cwd=tmp, text=True,
                                stdin=subprocess.PIPE, stdout=subprocess.PIPE)
    finally:
        os.umask(old_mask)

    def ask(**req):
        t0 = time.perf_counter_ns()
        proc.stdin.write(json.dumps(req) + "\n")
        proc.stdin.flush()
        line = proc.stdout.readline()
        ms = (time.perf_counter_ns() - t0) / 1e6
        try:
            return ms, json.loads(line)
        except ValueError:
            return ms, None  # A test broke the reply protocol.

    def timed(count, **req):
        out = []
        for _ in range(count):
            ms, reply = ask(**req)
            if not reply or not reply["ok"]:
                raise RuntimeError(f"worker failed {req}: {reply}")
            out.append(ms)
        return out

    with proc:
        ping = timed(requests, cmd="ping")
        timed(50, file=files["trivial"])
        rss_before = rss_mib(proc.pid)
        trivial = timed(requests, file=files["trivial"])
        rss_after = rss_mib(proc.pid)
        leaks = {}
        broken = 0
        for _ in range(pairs):
            _, first = ask(file=files["leak_set"])
            _, second = ask(file=files["leak_check"])
            broken += (first is None) + (second is None)
            if second is None:
                continue
            # A check file that did not run at all proves nothing.
            ran = second["passed"] + second["failed"] + second["errors"]
            if ran != LEAK_PROBES:
                raise RuntimeError(f"leak check ran {ran} tests: {second}")
            for item in second["failures"]:
                name = item["name"].rsplit(".", 1)[-1]
                leaks[name] = leaks.get(name, 0) + 1
        proc.stdin.close()
    fresh = [cpython.launch(files["trivial"], quiet=True)[0]
             for _ in range(6)][1:]
    return {
        "ping_ms": round(statistics.median(ping), 3),
        "trivial_test_ms": round(statistics.median(trivial), 3),
        "trivial_test_min_ms": round(min(trivial), 3),
        "cpython_new_process_ms": round(statistics.median(fresh), 2),
        "rss_mib": round(rss_after, 1),
        "rss_growth_kib_per_request":
            round((rss_after - rss_before) * 1024 / requests, 2),
        "leak_pairs": pairs,
        "leak_probes": LEAK_PROBES,
        "broken_replies": broken,
        "leaks": dict(sorted(leaks.items())),
    }


def count_c_lines():
    hand, generated = {}, {}
    for path in sorted((ROOT / "src/ffi").iterdir()):
        if path.suffix in (".c", ".h"):
            side = generated if path.name in GENERATED_C else hand
            side[path.name] = path.read_bytes().count(b"\n")
    return {"maintained": sum(hand.values()),
            "generated": sum(generated.values()),
            "maintained_files": hand, "generated_files": generated}


def print_table(title, rows, old):
    print(f"\n## {title}\n")
    print("| Row | bpython | CPython | Speedup |" + (" Before | Change |" if old else ""))
    print("|---|---:|---:|---:|" + ("---:|---:|" if old else ""))
    for name, row in rows.items():
        if "skipped" in row:
            print(f"| {name} | {row['skipped']} | | |" + (" | |" if old else ""))
            continue
        line = (f"| {name} | {row['bpython_ms']:.2f} ms | "
                f"{row['cpython_ms']:.2f} ms | {row['speedup']:.2f}x |")
        if old:
            was = old.get(name, {}).get("bpython_ms")
            line += (f" {was:.2f} ms | {was / row['bpython_ms']:.2f}x |"
                     if was else " | |")
        print(line)


def geomean(values):
    return math.exp(sum(map(math.log, values)) / len(values))


def print_scorecard(data, base, titles):
    """One line per scoreboard, so a loss in one cannot hide in another."""
    if not titles.keys() & data.keys():
        return
    print("\n## Scorecard\n")
    print("| Scoreboard | Rows faster than CPython | Against CPython |"
          + (" Against before |" if base else ""))
    print("|---|---:|---:|" + ("---:|" if base else ""))
    for key, title in titles.items():
        rows = {name: row for name, row in data.get(key, {}).items()
                if "skipped" not in row}
        if not rows:
            continue
        # From the times, as a rounded factor can be 0.
        ahead = sum(r["bpython_ms"] < r["cpython_ms"] for r in rows.values())
        line = (f"| {title} | {ahead} of {len(rows)} | "
                f"{geomean([r['cpython_ms'] / r['bpython_ms'] for r in rows.values()]):.2f}x |")
        if base:
            old = base.get(key, {})
            both = [old[name]["bpython_ms"] / row["bpython_ms"]
                    for name, row in rows.items()
                    if "bpython_ms" in old.get(name, {})]
            line += f" {geomean(both):.2f}x |" if both else " |"
        print(line)
    print("\nFactors are geometric means over the rows of a scoreboard.")


def print_memory(rows, old):
    """Peak RSS counts shared pages. Private memory is the cost of one more
    process."""
    for key, title in (("private_mib", "Private memory"),
                       ("peak_rss_mib", "Peak RSS")):
        rows_now = {name: row for name, row in rows.items()
                    if f"bpython_{key}" in row}
        if not rows_now:
            continue
        had = {name: old.get(name, {}).get(f"bpython_{key}")
               for name in rows_now}
        before = any(had.values())
        print(f"\n## {title}, cold process, MiB\n")
        print("| Row | bpython | CPython |" + (" Before |" if before else ""))
        print("|---|---:|---:|" + ("---:|" if before else ""))
        for name, row in rows_now.items():
            line = (f"| {name} | {row[f'bpython_{key}']:.1f} | "
                    f"{row[f'cpython_{key}']:.1f} |")
            if before:
                line += f" {had[name]:.1f} |" if had[name] else " |"
            print(line)


def report(data, base):
    print("# Moonshot scoreboards")
    print("\nSpeedup is CPython time over bpython time. Above 1 is faster.")
    if base:
        print(f"\"Before\" is bpython {base['meta']['commit']} in a saved "
              "result, measured at another time.")
    titles = {"cold": "Cold process, median",
              "in_process": "In process, start excluded, minimum",
              "idle": "One idle thread alive, minimum"}
    print_scorecard(data, base, titles)
    for key, title in titles.items():
        if key in data:
            print_table(title, data[key], base.get(key))
    print_memory(data.get("cold", {}), base.get("cold", {}))
    counts = {name: (row.get("bpython_minstr"),
                     base.get("cold", {}).get(name, {}).get("bpython_minstr"))
              for name, row in data.get("cold", {}).items()}
    if any(new for new, _ in counts.values()):
        print("\nMillion instructions, cold: " + ", ".join(
            f"{n} {new}" + (f" ({(new / old - 1) * 100:+.1f}%)" if old else "")
            for n, (new, old) in counts.items() if new))
    if "idle" in data:
        print("\nSlowdown by the idle thread: " + ", ".join(
            f"{n} {r['bpython_slowdown']}x (CPython {r['cpython_slowdown']}x)"
            for n, r in data["idle"].items()))
    for key, title in (("worker", "Resident worker, many test files in one process"),
                       ("c_lines", "Lines of C in src/ffi")):
        if key not in data:
            continue
        print(f"\n## {title}\n")
        old = base.get(key, {})
        for name, value in data[key].items():
            if name.endswith("_files"):
                continue
            was = f" (before: {old[name]})" if name in old else ""
            print(f"- {name}: {value}{was}")


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--bpython", "--bin", type=Path, default=ROOT / "bpython")
    ap.add_argument("--cpython", default=sys.executable)
    ap.add_argument("--pytest-site", type=Path)
    ap.add_argument("--rounds", type=int, default=15, help="cold launches per row")
    ap.add_argument("--sections", default=",".join(SECTIONS))
    ap.add_argument("--write", type=Path, metavar="FILE", help="save the result as JSON")
    ap.add_argument("--compare", type=Path, metavar="FILE", help="show a saved result beside this one")
    args = ap.parse_args()
    sections = args.sections.split(",")
    if bad := set(sections) - set(SECTIONS):
        ap.error(f"unknown sections {sorted(bad)}, choose from {SECTIONS}")
    if args.rounds < 1:
        ap.error("--rounds must be at least 1")
    bpython = args.bpython.resolve()
    if not bpython.exists():
        ap.error(f"missing {bpython}; run `blood build --release -o bpython`")
    base = json.loads(args.compare.read_text()) if args.compare else {}
    version = subprocess.check_output([args.cpython, "-V"], text=True).strip()
    if not version.startswith("Python 3.12."):
        ap.error(f"--cpython must be 3.12, got {version}")

    data = {"meta": {
        "commit": git_head(),
        "binary_sha256": hashlib.sha256(bpython.read_bytes()).hexdigest(),
        "blood_toolchain": read_toolchain(),
        "cpython": version,
        "platform": f"{platform.system()} {platform.machine()}",
        "cpus": os.cpu_count(),
        "cold_rounds": args.rounds,
        "load_before": round(os.getloadavg()[0], 1),
    }}
    with tempfile.TemporaryDirectory(prefix="moonshot_") as td:
        tmp = Path(td).resolve()
        site = args.pytest_site.resolve() if args.pytest_site else None
        engines = [Engine("bpython", bpython, tmp),
                   Engine("cpython", args.cpython, tmp)]
        runs = {
            "cold": lambda: run_cold(engines, tmp, args.rounds, site),
            "in_process": lambda: run_bodies(
                engines, tmp, {**COMPUTE, **SMALL}, 4, "alone"),
            "idle": lambda: run_idle(engines, tmp, 3),
            "worker": lambda: run_worker(engines, tmp),
            "c_lines": count_c_lines,
        }
        for key in SECTIONS:
            if key in sections:
                t0 = time.monotonic()
                data[key] = runs[key]()
                print(f"moonshot_bench: {key} took "
                      f"{time.monotonic() - t0:.1f}s", file=sys.stderr)
    data["meta"]["load_after"] = round(os.getloadavg()[0], 1)
    report(data, base)
    if args.write:
        args.write.write_text(json.dumps(data, indent=2) + "\n")


if __name__ == "__main__":
    main()
