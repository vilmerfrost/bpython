#!/usr/bin/env python3
"""Build a profile-guided release of bpython.

    python3.12 tools/pgo_train.py -o bpython-pgo
    python3.12 tools/pgo_train.py --keep-profile bpython.profdata

Three steps: an instrumented build, a training run of each workload below, and
a second build with the merged profile. The profile belongs to these sources
and this toolchain, so make a new one after every change.

bpython leaves through `_exit`, which skips the code that writes a profile.
Training therefore sets `LLVM_PROFILE_FILE` with `%c`: the counters live in the
mapped file itself and are complete whenever the process ends. `%p` gives each
process, also each child, its own file.
"""

import argparse
import os
import shutil
import subprocess
import sys
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

from moonshot_bench import COLD, SMALL

ROOT = Path(__file__).resolve().parent.parent

# What the benchmarks miss: starts without an image, errors, classes, text.
EXTRA = {
    "unittest": """import unittest
class T(unittest.TestCase):
    def test_ok(self): self.assertEqual([1, 2], [1, 2])
    def test_raises(self):
        with self.assertRaises(KeyError): {}[1]
unittest.main(argv=["train"], exit=False)
""",
    "compile": """import ast, inspect, textwrap
src = inspect.getsource(textwrap)
for _ in range(5): compile(ast.parse(src), "t", "exec")
""",
    "containers": """from collections import Counter, OrderedDict, defaultdict
words = ("the quick brown fox jumps over the lazy dog " * 50).split()
for _ in range(20):
    Counter(words).most_common(3)
    groups = defaultdict(list)
    for word in words: groups[len(word)].append(word.upper())
    sorted(words, key=str.lower); set(words) | {"x"}; OrderedDict.fromkeys(words)
""",
    "threads": """import threading, queue
q = queue.Queue()
def work():
    while (n := q.get()) is not None: sum(range(n))
ts = [threading.Thread(target=work) for _ in range(4)]
for t in ts: t.start()
for n in range(200): q.put(n)
for t in ts: q.put(None)
for t in ts: t.join()
""",
}


def run(*cmd, **kw):
    print("pgo_train:", " ".join(map(str, cmd)), file=sys.stderr, flush=True)
    t0 = time.monotonic()
    subprocess.run(list(map(str, cmd)), check=True, **kw)
    print(f"pgo_train: took {time.monotonic() - t0:.1f}s", file=sys.stderr)


def profdata_tool():
    """An `llvm-profdata` that fits the compiler Blood uses."""
    if llvm := os.environ.get("BLOOD_LLVM_BIN"):
        return [str(Path(llvm) / "llvm-profdata")]
    if sys.platform == "darwin":
        return ["xcrun", "llvm-profdata"]
    if found := shutil.which("llvm-profdata"):
        return [found]
    raise SystemExit("pgo_train: no llvm-profdata. Set BLOOD_LLVM_BIN.")


def train(binary, profiles, tmp, jobs):
    """Runs every workload, with and without a heap image."""
    env = {
        "PATH": "/usr/bin:/bin", "HOME": str(tmp), "TMPDIR": str(tmp),
        "PYTHONHASHSEED": "0", "BPYTHON_STDLIB": str(ROOT / "stdlib"),
        "XDG_CACHE_HOME": str(tmp / "cache"),
        "LC_ALL": "en_US.UTF-8" if sys.platform == "darwin" else "C.UTF-8",
        "LLVM_PROFILE_FILE": str(profiles / "bpython-%p%c.profraw"),
    }
    work = []
    for name, src in {**COLD, **SMALL, **EXTRA}.items():
        if name == "import_pytest":
            continue  # Not every machine has it.
        path = tmp / f"train_{name}.py"
        path.write_text(src)
        work += [(path, env), (path, {**env, "BPYTHON_OFF": "image"})]

    def one(item):
        path, its_env = item
        got = subprocess.run([str(binary), str(path)], env=its_env, cwd=tmp,
                             capture_output=True, text=True, timeout=300)
        if got.returncode:
            raise SystemExit(f"pgo_train: {path.name} ended with "
                             f"{got.returncode}:\n{got.stderr[-2000:]}")

    one(work[0])  # Makes the heap image that the other runs map.
    with ThreadPoolExecutor(jobs) as pool:
        list(pool.map(one, work[1:]))
    return len(work)


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("-o", "--out", type=Path, help="the release to write")
    ap.add_argument("--keep-profile", type=Path, metavar="FILE",
                    help="save the merged profile")
    ap.add_argument("--jobs", type=int, default=4, help="training runs at once")
    args = ap.parse_args()
    if not args.out and not args.keep_profile:
        ap.error("name --out, --keep-profile or both")
    if args.jobs < 1:
        ap.error("--jobs must be at least 1")
    merge = profdata_tool()
    with tempfile.TemporaryDirectory(prefix="pgo_train_") as td:
        tmp = Path(td).resolve()
        profiles = tmp / "profiles"
        profiles.mkdir()
        probe = tmp / "bpython-instrumented"
        run("blood", "build", "--release", f"--pgo=generate={profiles}",
            "-o", probe, cwd=ROOT)
        t0 = time.monotonic()
        runs = train(probe, profiles, tmp, args.jobs)
        # An empty file means that the counters never reached the disk.
        raw = [p for p in profiles.glob("bpython-*.profraw")
               if p.stat().st_size]
        print(f"pgo_train: {runs} runs in {time.monotonic() - t0:.1f}s left "
              f"{len(raw)} profiles", file=sys.stderr)
        if len(raw) < runs:
            raise SystemExit("pgo_train: some runs left no profile")
        merged = tmp / "bpython.profdata"
        run(*merge, "merge", "-o", merged, *raw)
        if args.keep_profile:
            shutil.copy2(merged, args.keep_profile)
        if args.out:
            made = tmp / "bpython-pgo"
            run("blood", "build", "--release", f"--pgo=use={merged}", "-o",
                made, cwd=ROOT)
            shutil.copy2(made, args.out)


if __name__ == "__main__":
    main()
