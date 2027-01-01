<p align="left">
  <img src="logo/mark.svg" alt="bpython" height="56">
</p>

# bpython

[![CI](https://github.com/jgarzik/bpython/actions/workflows/ci.yml/badge.svg)](https://github.com/jgarzik/bpython/actions/workflows/ci.yml)
[![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)

> Fork of [**jgarzik/bpython**](https://github.com/jgarzik/bpython) originally created by **Jeff Garzik** (MIT License), extended with macOS `arm64` support, persistent `--btest-worker` mode, and native Blood shared-library extensions (`bext` v1 ABI) for [bloodtools](https://bloodtools.bloodpkgs.org/).

A free-threaded Python 3.12 interpreter written in safe
[Blood](https://blood-lang.org) (with isolated C11 FFI shims in `src/ffi/`
for permissive system libraries — OpenSSL, SQLite, Expat, libz, libbz2,
liblzma, ncursesw/panelw — and for optional `libgdbm`, `libgdbm_compat`, and
`libreadline`/`libedit`; it [starts without any of them](#portable-binaries)), ported
from [apython](https://github.com/jgarzik/apython).

bpython compiles and executes `.py` source files and CPython 3.12 `.pyc`
bytecode directly, provides a native interactive REPL, runs CPython's
`stdlib/` modules (with minimal startup and lazy-import adaptations in
bundled `json/decoder.py`, `json/encoder.py`, `json/scanner.py`, `enum.py`,
and `re/__init__.py` that preserve CPython public behavior) across multiple
OS threads with no GIL,
bootstraps CPython's own `importlib._bootstrap` and `site`, and passes
**1,316 / 1,407** usable differential tests on Linux `x86_64` (**93.5%**
against Ubuntu CPython 3.12.3) and **1,264 / 1,340** on macOS `arm64`
(**94.3%** against Homebrew CPython 3.12.15; `tests/passing.txt` floor is
**1,322** entries, and exact differential counts vary slightly by host
platform and CPython 3.12 patch level; **755 / 755** non-test stdlib `.py`
modules compile under bpython's own compiler; **610 / 610** Blood unit tests
pass with `0` lint findings; **22,670** passing cases across **313**
unmodified CPython `Lib/test/` suites via `tools/run_cpython_tests.py`,
with **311 / 313** suites at 100% OK and 0 crashes/timeouts, including
`test_argparse`, `test_asyncgen`, `test_c_locale_coercion`,
`test_cmd_line_script`, `test_codecs`, `test_collections`,
`test_concurrent_futures`, `test_contextlib`, `test_cprofile`,
`test_dataclasses`, `test_dbm`, `test_dbm_gnu`, `test_dbm_ndbm`,
`test_email`, `test_enum`, `test_epoll`, `test_fcntl`, `test_fork1`,
`test_ftplib`, `test_functools`, `test_future_stmt`, `test_gc`,
`test_generators`, `test_httplib`, `test_imaplib`, `test_itertools`,
`test_json`, `test_mailbox`, `test_mmap`, `test_multiprocessing_fork`,
`test_multiprocessing_forkserver`, `test_multiprocessing_spawn`,
`test_opcodes`, `test_pathlib`, `test_patma`, `test_poll`, `test_profile`,
`test_pyexpat`, `test_queue`, `test_re`, `test_readline`, `test_repl`,
`test_sax`, `test_sched`, `test_select`, `test_selectors`, `test_shelve`,
`test_signal`, `test_site`, `test_source_encoding`, `test_statistics`,
`test_struct`, `test_super`, `test_tempfile`, `test_termios`,
`test_thread`, `test_threading_local`, `test_threadsignals`, `test_trace`,
`test_tracemalloc`, `test_typing`, `test_unicodedata`, `test_unittest`,
`test_urllib`, `test_utf8_mode`, `test_warnings`, `test_xml_etree`,
`test_xml_etree_c`, `test_zipfile`, `test_zlib`, and `test_zoneinfo`).
See [doc/roadmap.md](doc/roadmap.md) for remaining work and platform limits.

## Performance & low-memory optimizations (Historical baseline — Blood `0.0.26`)

Historical measurements on Apple Silicon (`Darwin arm64`, 10 CPUs, Blood
`0.0.26` pinned at baseline commit `73bee21`, release build, compared
against baseline `bpython` and CPython):

| Workload | Before | After | Speedup | Notes / Peak RSS |
|----------|--------|-------|---------|------------------|
| Combined I/O + subprocess + regex + JSON + str microbench (wall) | 1,778.7 ms | **106.6 ms** | **16.7x** | CPython: 84.0 ms |
| `subprocess.run` (`15x`, `cwd` + `capture_output=True`) | 1,543.8 ms | **11.7 ms** | **131.9x** | **1.85x faster than CPython** (21.6 ms) |
| `Path.read_text()` (`200x` 12 KB UTF-8 file) | 19.6 ms | **3.6 ms** | **5.4x** | Zero-copy `TextIOWrapper` + `World.mem` ASCII decode |
| `json.dumps` (`50x` 400-item nested object) | 29.4 ms | **7.1 ms** | **4.1x** | Ties CPython C `_json` (6.9 ms) |
| `json` round-trip (`30x` dumps + loads) | 29.1 ms | **12.2 ms** | **2.4x** | Direct buffer encoder + immediate int/float scanner |
| `str` ops (`400x` `.count()` + `.splitlines()`) | 51.5 ms | **34.2 ms** | **1.51x** | Specialized `u8`/`u16` search + SWAR `splitlines` |
| Stdlib boot (`import unittest, re, json, pathlib, subprocess, tempfile, sqlite3`) | 174.6 ms (35.8 MB RSS) | **50.2 ms** (**27.4 MB RSS**) | **3.5x** | **-23% max RSS**, **-30% peak footprint**, 4.6x fewer instructions |
| `import json, re, unittest, typing, dataclasses, pathlib, logging`, with a heap image | 37.4 ms | **4.2 ms** | **9.0x** | CPython: 31.9 ms; private memory 18 → 2.2 MB |
| `import pytest`, with a heap image | 86.6 ms | **6.2 ms** | **14.0x** | CPython: 89.0 ms; private memory 32 → 3.0 MB |
| `--btest-worker` (20 sequential unittest modules, end-to-end) | 207.7 ms | **92.6 ms** | **2.24x** | `0.41 ms/module`, before heap resets |
| `--btest-worker`, one trivial unittest file with a [new heap](#what-a-run-can-leave-behind) each | 2.10 ms | **0.67 ms** | **3.1x** | CPython process: 29 ms; the reset itself takes 0.06 ms; RSS 43 → 21 MB |
| Subprocess-heavy `git`/CLI unittest suite (23–27 tests) | 51.50 s | **3.39 s** | **15.2x** | CPython: 3.04 s; max RSS 109.3 → 99.8 MB (-9%) |
| Multi-process CLI fixture unittest suite (48 tests) | 19.99 s | **6.20 s** | **3.22x** | User CPU 27.85 → 6.34 s (4.4x); max RSS 71.8 → 57.0 MB (-21%) |
| Multi-file UTF-8/UCS-2 scan & regex unittest suite | 11.24 s | **3.74 s** | **3.01x** | User CPU 9.59 → 2.86 s (3.35x) |
| Small unittest suite (8 tests, stdlib boot dominated) | 0.29 s | **0.07 s** | **4.14x** | Ties CPython (0.07 s); max RSS 40.7 → 35.0 MB (-14%) |

Key pure-Blood `0.0.26` and C11 FFI optimizations behind these gains:

- **Subprocess fast path (`src/ffi/posix_ext_shim.c`):** Replaced the 1,048,576-iteration `close(fd)` fallback loop on macOS (`RLIM_INFINITY`) with async-signal-safe `proc_pidinfo(PROC_PIDLISTFDS)` (macOS) and `/proc/self/fd` `SYS_getdents64` fallback (Linux when `close_range(2)` is unavailable), plus a macOS `posix_spawn()` fast path (`POSIX_SPAWN_CLOEXEC_DEFAULT` + `addchdir`/`addinherit_np`) that avoids `fork()` page-table duplication on common spawns.
- **Native bytecode cache (`src/comp/driver.blood`)** — For `.py` files of at least 1 KiB compiled in exec mode without warnings or extra flags, the key covers source bytes, filename, optimization level, debug ranges and a digest of the compiler sources. About one in 256 writes removes entries older than 14 days and older numbered cache directories. The interpreter checks the payload before unmarshalling and recompiles on corruption. It creates a new temporary file and renames it atomically without fsync. The directory is `$XDG_CACHE_HOME/bpython/bpyc-v2` or `$HOME/.cache/bpython/bpyc-v2`. Set `BPYTHON_NO_BYTECODE_CACHE=1` to disable it and the heap images.
- **Heap images (`src/vm/image.blood`, `image_host.blood`)** — The first start saves its heap to a private file in `$XDG_CACHE_HOME/bpython/images` or `$HOME/.cache/bpython/images`. Later starts map it instead of booting, with common standard library modules already loaded. After the first `import pytest` in a directory, pytest is stored too. Changed source files, a damaged header, a file of the wrong size or another environment give a normal start. The start does not read the stored heap itself: only `BPYTHON_IMAGE_CHECK=1` verifies the checksum of the whole body, at each start, and tells why an image was not made. If the program changes a loaded module, such as `math.sqrt = f`, later imports that use it run in the normal way. Images are renewed daily and take up to about 240 MB. Starts without `PYTHONHASHSEED` share one hash seed until then, so use `-R` (which wins over `PYTHONHASHSEED`) or `PYTHONHASHSEED=random` for a server that hashes input from strangers. `BPYTHON_OFF=image` turns images off. See [DESIGN.md](DESIGN.md).
- **Zero-copy file I/O & UTF-8/newline decoding (`src/pyo/io_file.blood`, `io_buf.blood`, `io_text.blood`, `strcore.blood`, `bytescore.blood`):** `Vec.filled` + reusable scratch buffers in `FileIO`, zero-copy `BufferedReader.read(-1)`, single-shot `TextIOWrapper.read(-1)` and chunked `readline()` without `Vec<u32>` round-trips, direct `World.mem`-to-`World.mem` ASCII byte-to-str decoding, SWAR `nld_scan_u8`/`nld_scan_u16` newline detection, `str_alloc_raw`/`bytes_alloc_raw`, SWAR-resuming `utf8_measure`, and word-packed `str_from_utf8`/`str_from_chars`.
- **Single-buffer `_json` & faster `re`/`str`/allocator (`src/modules/json_mod.blood`, `sre_vm.blood`, `src/pyo/strsearch.blood`, `strsplit.blood`, `src/core/alloc.blood`, `src/vm/btest_worker.blood`):** Direct `std.bytes.Bytes` JSON encoder, unescaped `str_slice` string scanning + direct immediate int/`f64` JSON parsing, cached `SreInput` kind/data + SWAR `str_find_byte`/UCS-2 fast paths, specialized `u8`/`u16` substring search & SWAR ASCII `splitlines`, a lock-free early return in `heap_room()` when the unused tail dominates.
- **Heap reset (`src/vm/image_reset.blood`, `os_audit.blood`):** `--btest-worker` maps its saved heap copy-on-write over the live one after each run, so the kernel drops only the pages that the run wrote. `BPYTHON_OFF=reset` turns it off. See [DESIGN.md](DESIGN.md#heap-reset).
- **Register loop (`src/vm/eval_core.blood`, `src/pyo/code.blood`, `src/pyo/strbuild.blood`):** Single-threaded code without a tracer runs in a loop that keeps its program counter and stack pointer in locals, runs common instruction pairs as one, enters and leaves Python functions in place, and builds an f-string with one allocation. `fib(26)`, method calls and `dict.get` take about half the time or less. Set `BPYTHON_OFF=core` to use the old loop. Numbers are in [doc/experiments.md](doc/experiments.md).
- **Native generator sums (`src/vm/eval.blood`):** `sum()` of a generator that only does int arithmetic on its locals, also through `itertools.islice`, compiles the way from one `yield` to the next. 200,000 steps take 0.24 ms (CPython: 6.8 ms). Any other value, branch or error goes back to the interpreter at the same step. `BPYTHON_OFF=loops` turns it off.
- **Optional builds:** `tools/gen_lazybind.py --build` makes a macOS release that binds library functions at their first call, which saves about 0.7 ms per start. `tools/pgo_train.py` makes a profile-guided release. See [CONTRIBUTING.md](CONTRIBUTING.md).

Run `./bpython tools/check_perf_paths.py -v` after building. It checks descriptor inheritance (including close-on-exec on standard streams), cache recovery, nonblocking I/O, text positions across split characters and newlines, JSON callback counts, threaded searches and worker output.

## Conformance and benchmarks

The lint, unit test, stdlib compile and macOS differential results below are
measured on Blood `0.0.30` (`package.blood`), the Linux differential and CPython
`Lib/test/` results on Blood `0.0.28`. The Linux `x86_64` benchmark table below
is a historical baseline measured on Blood `0.0.25` (24 CPUs, release build,
Python 3.12.3, median of 7 interleaved runs via
`python3.12 tools/bench.py --rounds 7`; `>1.0x` means bpython is faster).
See [doc/experiments.md](doc/experiments.md) for full methodology and history.

### Conformance summary

| Suite | Result |
|-------|--------|
| Blood lint (`blood lint`) | **0 findings** (gated in CI) |
| Blood unit tests (`BLOOD_NO_VERDICT_CACHE=1 blood test`) | **610 / 610** passed on macOS `arm64` and Linux `x86_64` |
| Stdlib source compile (`tools/check_stdlib_compile.py`) | **755 / 755** `.py` files |
| Differential suite (`tools/difftest.py`) | **1,316 / 1,407** usable on Linux `x86_64` (93.5% vs CPython 3.12.3) · **1,264 / 1,340** usable on macOS `arm64` (94.3% vs Homebrew CPython 3.12.15); `tests/passing.txt` floor: **1,322** entries (varies slightly by host platform/CPython patch level) |
| CPython `Lib/test/` (`tools/run_cpython_tests.py`) | **22,670** passing cases across **313** suites (**311 / 313** 100% OK; verified 2,497/2,497 on Linux `x86_64` & 2,490/2,490 on macOS `arm64` across `test_json`, `test_re`, `test_pathlib`, `test_unittest`, `test_tempfile`, `test_codecs`, `test_subprocess`) |

### Performance vs CPython 3.12 (Historical baseline — Blood `0.0.25`, Linux `x86_64`)

End-to-end subprocess timings including full `import site` startup on both
interpreters:

| Workload | bpython | CPython 3.12 | Speedup |
|----------|---------|--------------|---------|
| `startup_py` (direct `.py`, full `importlib` + `site` + `TextIOWrapper`) | 7.99 ms | 10.46 ms | **1.31x** |
| `startup_pyc` (`.pyc`) | 8.04 ms | 10.11 ms | **1.26x** |
| `compile_100fn` (compile + run 100 funcs) | 9.02 ms | 11.25 ms | **1.25x** |
| `mt_4threads` (4 pure-Python OS threads, 300k iters/thread) | 22.01 ms | 32.46 ms | **1.48x** |
| `dict_list` (50k dict/list comprehension) | 15.01 ms | 15.95 ms | **1.06x** |
| `str_fmt` (25k f-string formatting) | 14.30 ms | 14.69 ms | **1.03x** |
| `gen_itertools` (200k generator + `islice`) | 15.83 ms | 15.65 ms | 0.99x |
| `int_loop` (1M integer loop) | 29.79 ms | 42.37 ms | **1.42x** |
| `oop_dispatch` (150k method calls) | 17.42 ms | 14.38 ms | 0.83x |
| `float_math` (150k `sin` + `sqrt`) | 17.88 ms | 20.94 ms | **1.17x** |
| `fib_rec` (`fib(26)` recursive) | 23.50 ms | 16.89 ms | 0.72x |
| **7-workload single-threaded compute geomean** | — | — | **1.01x** |

## Goals

- Conformance with CPython 3.12.x, judged by CPython's own test suite.
- Core VM, compiler, allocator, and GC written in safe Blood with no
  `std.Unsafe`; thin isolated C11 FFI shims under `src/ffi/` split into
  permissive libraries (`libssl`/`libcrypto`, `libsqlite3`, `libexpat`,
  `libz`, `libbz2`, `liblzma`, `libncursesw`/`libpanelw`) that load on
  first use unless macOS guarantees them, runtime-`dlopen` optional libraries
  (`libgdbm`, `libgdbm_compat`, `libreadline`/`libedit` with zero
  link-time GPL dependency), and OS syscalls (`fcntl`, `mmap`, `resource`,
  `posix`, `_posixsubprocess`, `pwd`/`grp`, `termios`, `syslog`, `locale`,
  `signal`, `time`, `_posixshmem`, `_multiprocessing`, `AF_UNIX`/`SCM_RIGHTS`
  sockets).
- Free-threaded: bytecode runs in parallel on several cores, with no GIL.
- Fast on Linux x86-64 and correct on Linux AArch64.
- Run CPython's standard library with full public-behavior compatibility
  (using only minimal startup/lazy-import adaptations in bundled
  `json/decoder.py` and a few boot modules).

## Non-goals

- The CPython C API and arbitrary third-party CPython C extension modules.
- `ctypes`. Both `import _ctypes` and `importlib.import_module('_ctypes')`
  raise `ModuleNotFoundError` with guidance to use CPython or `btest --engine embed`.
  Two native modules are there on request, see [Native modules on
  request](#native-modules-on-request).
- Matching CPython's object layout or internal bytecode offsets.

## Quick start

Install the Blood toolchain pinned in `package.blood` (`blood toolchain
install 0.0.30`), then:

```sh
blood build --release -o bpython          # build ./bpython
./bpython script.py                       # compile and run .py directly
./bpython -c "import re; print(re.findall(r'\w+', 'hello bpython'))"
./bpython -m unittest ...                 # run stdlib modules with -m
python3.12 tools/bench.py --rounds 5      # reproduce benchmark table
```

Run `./bpython -h` for options and environment variables. Use `-VV` for
the bpython version, source revision and pinned Blood version. `-V` and
`--version` report the Python version.

### Run a repeatable probe

```sh
./bpython probe --seed 42 --repeat 3 --assert-stdout 4950 --json -c 'print(sum(range(100)))'
printf 'print(42)\n' | ./bpython probe --warm-workers 2 --repeat 6 --json -
./bpython parity --python python3 --seed 42 --json app.py
printf '%s\n' '{"code":"print(42)"}' '{"code":"print(43)"}' | ./bpython worker
```

Put flags before `-c CODE`, a filename or `-`. Omit the target to read stdin.
The runner reads stdin source once and replays its bytes. Each run gets a
fresh process and the same `PYTHONHASHSEED` (0 by default, up to 4294967295).
The seed controls hashing. Time, randomness and filesystem effects can still
vary. Run trusted code only. Children share the caller's filesystem and network.

`probe` expects exit 0. Use `--assert-exit N` (0–255) to change it and
`--assert-stdout TEXT` to require a substring on every run. `--repeat K`
defaults to one. `--warm-workers N` runs up to N children at once (1–256)
from one initialized interpreter. `worker` accepts a stream of JSON objects
with a `code` string and writes a JSON receipt per line until EOF.

With `--json`, the receipt includes `ok`, `backend`, `version`, `seed`,
`iterations`, `assertions_passed`, total `elapsed_ms`, `startup_ms`,
`mean_iteration_ms`, `warm_workers` and the largest child `peak_rss_kb`.
The first failed run, or the last successful run if all pass, supplies
`exit_code`, `stdout_bytes`, `stderr_bytes` and `stdout_sha256`.

`parity` runs bpython and CPython (default `python3`) with the same input
and seed. It compares exit status, exact stdout bytes and SHA-256, and
stderr presence or exception class. Its JSON includes `match`, `diff_reason`,
both timings and hashes, and `speedup` (CPython time divided by bpython time).
Matching exceptions can pass parity. A probe requires its expected exit.
Success exits 0, failed probes or differences exit 1, and invalid flags exit 2.

Run `blood run tools/check_probe/main.blood -- ./bpython` to test the release binary.

### Check source without running it

```sh
./bpython --diagnose app.py helpers.py --json
./bpython --check-syntax app.py --strict
./bpython --capabilities --json
```

In bpython 0.2.0, `--diagnose` and `--check-syntax` are aliases. They
decode, parse and compile each file without running it, importing its
dependencies, loading Python codecs or starting `site`. JSON output is an
array in command-line order. Each entry has `file`, `syntax_ok`, `line`,
`col`, `message`, `imports` and `extension_limits`. Syntax errors use the
parser's line and character offset. Unavailable details are null.

Each distinct import has a `name` and a `kind`. The checker reads import statements
even inside functions and conditional branches. It checks the built-in
table (`builtin`), library files (`stdlib`) and other search directories
(`local`). It reports `missing` for unresolved names. It flags `ctypes`,
native `.so` and `.pyd` modules and known native dependencies such as
`numpy`, `cffi` and `psycopg2` as `unsupported_c_extension` and explains
why. Use CPython or `btest --engine embed` for these. Blood `bext` modules
use a separate ABI.

These are static findings. Dynamic imports, code in dependencies, archive
contents, optional system libraries and changes to paths at runtime can
affect actual imports. The checker uses built-in source decoders only.
Exit status is 0 for valid source, 1 for unreadable files or syntax errors,
and 2 for invalid arguments. With `--strict`, missing and unsupported imports
also cause exit 1. Use `--` before filenames that start with a dash.

`--capabilities --json` returns one object with `bpython_version`,
`python_version`, `blood_build_stamp`, `stdlib_path`, `stdlib_ok`,
`supports_ctypes`, `supports_c_extensions`, `supports_probe`, `supports_parity`,
`supports_warm_workers`, `worker_protocol_version`
and `free_threaded`. The library check looks for a directory with an
`os.py` file. Protocol 1 is the existing JSONL worker format.

### Native modules on request

```python
import _bext

c = _bext.register_ctypes()   # adds `_ctypes` to sys.modules and returns it
print(c.CDLL(None).getpid())
pq = _bext.register_pq()      # adds `psycopg.pq`, a PostgreSQL client in Blood
print(pq.escape_literal)
```

Nothing loads these by itself. Before the call, `import _ctypes` fails with the
guidance above, so that packages with a fallback take it. `register_ctypes()`
gives a subset of `ctypes` with `CDLL`, the simple C types, `Structure`,
`Union`, callbacks and buffers. Use the returned module or `import _ctypes`:
the package `ctypes` itself still cannot be imported. `register_pq()` also adds
`_pq`, and an empty `psycopg` package when none is loaded.

### Virtual environments

```sh
./bpython -m venv v1
v1/bin/python -c 'import sys, sysconfig; print(sys.prefix, sysconfig.get_path("purelib"))'
```

The interpreter keeps the invoked path in `sys.executable`, including
symlinks found on `PATH`. The standard library comes from the base install.
The environment's `pyvenv.cfg` tells `site` where to load installed packages.
A missing import backed by a sibling CPython extension needs a pure-Python
build or CPython. Import errors omit frozen loader frames by default.
Use `-v` to see them.

### Project packages

Run from a project with an existing virtual environment, or select one explicitly.

```sh
./bpython -c 'import yaml; print(yaml.safe_load("answer: 42"))'
VIRTUAL_ENV=./env ./bpython script.py
PYTHONPATH=./src ./bpython script.py
```

A nonempty `VIRTUAL_ENV` wins, even if it is stale. Otherwise bpython checks
`.venv` then `venv` in the working directory, then at the nearest Git root.
It prefers `<env>/lib/python3.12/site-packages`, falling back to the highest
numeric Python 3 minor with that directory. Import order is `PYTHONPATH`,
script directory, standard library, then project packages. Repeating the
bundled standard library in `PYTHONPATH` gives it no priority over scripts.
With `-m`, the working directory still comes first unless safe-path mode is on.
If `sitecustomize` replaces `sys.path`, bpython prepends the script or command
entry to the replacement list unless safe-path mode is on.
Directory lines in `.pth` files support path-based editable installs. Executable lines are
ignored. Packages must work without CPython C extensions.

Use `BPYTHON_NO_VENV=1`, `-S`, `-E` or `-I` to skip discovery. Only `-E`
and `-I` also ignore `PYTHONPATH`. Safe-path mode (`-P`) skips local
discovery but allows an explicit `VIRTUAL_ENV`.

bpython has no Blood package dependencies and writes no `btelemetry`
events. Direct runs do not appear in `bloodtools stats`.

### macOS `arm64` (Darwin) support

This fork adds native macOS Apple Silicon (`arm64`) Darwin support while
keeping Linux `x86_64` and `aarch64` builds intact (target-scoped
`Ffi.linux` / `Ffi.macos` link blocks in `package.blood` and
`#ifdef __APPLE__` guards in `src/ffi/*.c`).

To build on macOS, install the OpenSSL and liblzma headers with Homebrew
(`brew install openssl xz`). The binary links only to libraries in
`/usr/lib`. Then build and test with the same commands:

```sh
blood check && blood lint && blood test
blood build --release -o ./bpython
```

### Portable binaries

A release binary starts on a clean host. You do not need Homebrew on macOS
or any extra package on Linux. It needs macOS 15 or later, or glibc 2.36 or
later (Debian 12, Ubuntu 24.04).

| Host | Linked at build time | Loaded on first use |
|------|----------------------|---------------------|
| macOS `arm64` | `/usr/lib` only: libz, libbz2, liblzma, libexpat, libsqlite3, ncurses, panel | OpenSSL 3 or 4 |
| Linux (glibc) | `libc`, `libm` only | libz, libbz2, liblzma, libexpat, libsqlite3, ncursesw 6, OpenSSL 3 or 4 |

If a library is missing, only its module is unavailable. The import raises
`ModuleNotFoundError` and names the library. `hashlib`, `random`, `uuid` and
`tempfile` always work, because MD5, SHA-1, SHA-2, SHA-3, SHAKE and BLAKE2
are built in. `ssl`, `hashlib.scrypt` and `hashlib.pbkdf2_hmac` need OpenSSL.
On macOS bpython looks for OpenSSL in the Homebrew and MacPorts directories.

Ship the binary with the `stdlib/` directory. You can leave out
`stdlib/test/`. bpython uses the first of these that contains `os.py`:

1. `BPYTHON_STDLIB`. An empty or invalid override stops startup with an error.
2. `stdlib` beside the executable.
3. `../stdlib`, relative to the executable's directory.
4. `../share/bloodtools/bpython/stdlib`, relative to the executable's directory.

It tries steps 2 to 4 for the real executable, then for each symlink that led
to it. It also checks `../lib/python3.12` and the `home` in `pyvenv.cfg`.
The last fallback is `$HOME/.local/share/bloodtools/bpython/stdlib`.
Both `-E` and `-I` skip the override and the home directory fallback.
The working directory alone never qualifies as a library location.

Run `python3.12 tools/check_portable.py -v` after a release build. It checks
the link table, each layout, and a run with every optional library hidden.

### Persistent `--btest-worker` No-GIL worker mode

`./bpython --btest-worker` starts a persistent line-delimited JSON
(JSONL) worker over stdin/stdout that bootstraps the CPython 3.12 stdlib
once and executes test modules one after the other. Each file gets the heap
that the worker had after its own start, so nothing that a test changes in
Python reaches the next one. Exit functions and finalizers run at the end of
each file, and their output is part of its response. Responses are written
outside Python and to a private descriptor, so each stdout line remains a JSON
response. `print`, `os.write(1, b"raw")` and child processes all write to one
file, so their text is in `stdout` in the order in which they wrote it.
Descriptor 2 and `stderr` work the same way. As with `python file.py > out`,
`print` has a buffer: use `flush=True` when the order counts. Only `pytest`
mode writes at once. When a test kills the worker, the text that it wrote to
descriptor 2 is lost with the response.

A runner module of your own can hold its text itself. Text that is still
written to the descriptors follows it in `stdout` and `stderr`. Set
`BTEST_WORKER_DEDICATED_FD=1` to keep it out of the responses of such runners.

Request (one JSON object per line on stdin):

```json
{"id": 1, "mode": "unittest", "file": "/abs/path/test_foo.py", "repo": "/abs/repo", "sys_path": ["/abs/repo"], "env": {"K": "V"}, "cwd": "/abs/dir"}
```

The worker accepts `unittest` (default), `pytest` and `exec`. An unknown mode
returns a request error without running the file. To rerun selected unittest
methods, send names relative to the loaded module.

```json
{"id": 2, "file": "test_foo.py", "tests": ["T.test_a"]}
```

Omit `tests` to run the whole module. Only unittest accepts this field.
Send `{"cmd": "quit"}` or close stdin (EOF) for a clean exit (`0`).

In `pytest` mode, the worker supports `unittest.TestCase` subclasses, plain
`Test*` classes, `test*` functions and methods, xunit setup/teardown hooks,
and skips raised via `unittest.SkipTest` or `_pytest.outcomes.Skipped`
(`pytest.skip`, including module-level `allow_module_level=True`). Unhandled
`pytestmark` decorators (such as `parametrize` or `xfail`) and `async def`
test functions fail loudly as errors instead of passing silently. Like
pytest 9, it calls `setup_method`, `teardown_method`, `setup_class` and
`teardown_class` also on `unittest.TestCase` subclasses, and refuses a file
with `yield` tests.

Response (one JSON object per line on stdout):

```json
{"id": 1, "ok": true, "passed": 4, "failed": 0, "errors": 0, "skipped": 0, "duration_ms": 0.45, "stdout": "", "stderr": "", "failures": []}
```

To run the real pytest in place of this mode, with its plugins, marks and
`conftest.py` files, name it as the runner:

```json
{"id": 3, "runner": "real_pytest", "file": "/abs/path/test_foo.py", "repo": "/abs/repo", "sys_path": ["/abs/venv/lib/python3.12/site-packages"], "tests": ["TestA::test_b"], "args": ["-q"]}
```

The worker takes the first directory with pytest and pluggy from
`runner_path`, `sys_path` and its own `sys.path`. It loads pytest once. Only
`file` is required. `tests` holds node ids inside the file, and `args` more
pytest options. The response also has `exit_status`, `xfailed` and
`xpassed`, and `ok` is true only for exit status 0.

#### What a run can leave behind

Some state belongs to the process and not to Python: the umask, the working
directory, open files, signal handlers, timers, limits, child processes and
running threads. The worker compares it after each file. When a test changed
it for good, the worker sends the response and then replaces itself by a new
process with the same process number and pipes. The client sees no
difference, and the next file starts clean. The environment, the locale and
the time zone are put back in place.

`{"cmd": "ping"}` tells under `reset` how many files ran, how long the last
reset took in microseconds, and how often and why the process was replaced.
`BPYTHON_OFF=reset` goes back to one heap that Python code cleans up. It is
slower. The worker makes the same comparison then, and replaces itself too.
Only a runner with a `shutdown` function is left out, because a new process
would lose what it keeps between files.

### Native Blood Shared-Library Extensions (`bext` v1 ABI)

`bpython` can dynamically load standalone pure-Blood shared libraries
(`.bext.dylib` on macOS, `.bext.so` on Linux) with **zero CPython C API**
via `src/ffi/bext_shim.c` and the built-in `_bext` module, seamlessly wired
into `import <name>` (`sys.path`, `BEXT_PATH`, and `_imp.extension_suffixes()` /
`_imp.create_dynamic()`).

Each extension package is compiled with `blood build <pkg> --release --emit cdylib --rt-prefix <name>` and exports:

- `bext_abi_version() -> u32` — returns `1`.
- `bext_manifest(mut out: [u8]) -> i64` — returns a UTF-8 JSON manifest (`name`, `version`, `rt_prefix`, `doc`, and `functions` with `"mode": "json" | "bytes"`).
- `bext_call(fn_name: [u8], args_json: [u8], mut out: [u8], mut err: [u8]) -> i64` — positional JSON args -> JSON result (with lossless binary `bytes` bridging and auto-growing output buffers).
- `bext_call_bytes(fn_name: [u8], in_bytes: [u8], mut out: [u8], mut err: [u8]) -> i64` *(optional fast path)* — direct zero-serialization `(ptr, len)` bytes in -> `(ptr, len)` bytes out (~200–250 ns per call).

Blood `cdylib` runtime traps are checked dynamically via `<rt_prefix>_last_trap_code()` / `<rt_prefix>_last_trap_msg()` and converted cleanly into Python `RuntimeError` without crashing the interpreter. Distinct `--rt-prefix` symbols allow loading multiple extensions simultaneously in one process with zero symbol collisions and full free-threaded concurrency.

Build and test the two included reference extensions (`ext/bext_fastjson` and `ext/bext_crypto`):

```sh
./ext/build_exts.sh                        # builds ext/bext_fastjson.bext.{dylib,so} & ext/bext_crypto.bext.{dylib,so}
./bpython tests/test_bext.py               # E2E tests (dual load, >64 KB growth, RFC Fernet, trap safety, threads)
BEXT_PATH=./ext ./bpython -c "import bext_fastjson, bext_crypto; print(bext_fastjson.minify(b' { \"ok\": true } '))"
```

### Upstream attribution & license

Originally created by Jeff Garzik as
[jgarzik/bpython](https://github.com/jgarzik/bpython) (ported from
[apython](https://github.com/jgarzik/apython)) and distributed under the
[MIT License](LICENSE).

Regenerate and verify tables under `src/gen/` and `src/ffi/frozen_stdlib.c`
after adding a native function, static type, static name, or updating frozen
stdlib modules (`tools/gen_frozen.py --check` runs after
`blood build --release` because it requires the built `./bpython` binary):

```sh
python3.12 tools/gen.py                   # rewrite src/gen/
python3.12 tools/gen.py --check           # fail if src/gen/ is stale
blood build --release -o bpython          # build ./bpython before frozen check
python3.12 tools/gen_frozen.py            # rebuild SHA-256 verified frozen stdlib (315 modules)
python3.12 tools/gen_frozen.py --check    # fail if frozen_stdlib.c drifted (uses ./bpython)
blood check && blood lint && blood test   # check, lint, and unit-test
```

### Engine architecture highlights (Round 2)

- **Typed multi-shape native loop JIT (`src/vm/jit.blood`, `jit_arm64.blood`, `jit_x64.blood`):** Unboxes `int`, `bool`, and `float` (preserving exact `bool` identity and IEEE-754 `NaN` semantics) across `for ... in range(...)`, `while`, `break`, `continue`, ternaries, and nested loops on both macOS `arm64` and Linux `x86_64`. Uses an O(1) indexed cache (up to 1,024 loops), O(1) rejection memoization, exponential deopt backoff, mid-loop `sys.settrace`/`sys.monitoring` bailout, and full thread-exit code-buffer cleanup.
- **Amortized low-overhead GC & compact layouts (`src/core/gc.blood`, `src/vm/gcmod.blood`):** Skips GC tracking for non-empty atomic lists and multi-group regex tuples, pauses GC triggers during bulk single-threaded `json.loads`, uses O(1) ring detach/splice and inline heap-type traversal, and retains CPython-compatible amortized Gen-2 collection.
- **Thread-safe lazy bootstrap & dynamic OS-blocking lock pool (`src/vm/import.blood`, `src/ffi/fcntl_shim.c`, `src/modules/thread_mod.blood`):** CAS-locked reentrant `importlib` bootstrap with release-ordered readiness publication, full `sys.meta_path` / `sys.path_hooks` / `vars(sys)` invalidation, and a 64-slot inline semaphore pool backed by dynamically grown `pthread_cond` overflow chunks so hundreds of blocked waiters sleep at ~1% CPU with minimal idle RAM.
- **Fast startup, SHA-256 frozen stdlib & platform parity (`src/main.blood`, `src/modules/select_mod.blood`, `src/modules/uuid_mod.blood`, `src/modules/zoneinfo_mod.blood`):** Lazy site builtins (`help`, `copyright`, `credits`, `license`, `quit`, `exit`) with `PYTHONUSERBASE` parity, 315 SHA-256 content-verified frozen stdlib modules (`typing`, `dataclasses`, `argparse`, `logging`, `unittest`, `asyncio`, etc.; opt out via `BPYTHON_NO_FROZEN=1` or `-X frozen_modules=off`), Darwin `select.kqueue`/`select.kevent` (`selectors.KqueueSelector`), native `_uuid`, and exact CPython 3.12 `ZoneInfo` diagnostics.
- **Hot-path specializations (`src/vm/ops_call.blood`, `src/pyo/intobj.blood`, `src/pyo/bltin_iter.blood`, `src/modules/sre_vm.blood`):** Inline `list.append`/`len`/`isinstance`, non-recursive `cls(*args)` `__init__` entry with 64-frame pooling, 128-bit in-place big-int arithmetic, refcount-1 tuple reuse & fused `FOR_ITER + UNPACK_SEQUENCE` for `enumerate`/`zip`/tuples, and SWAR pivot search for prefix-less multi-group regexes.

## Documentation

| Document | Contents |
|----------|----------|
| [DESIGN.md](DESIGN.md) | Architecture, invariants, and trade-offs |
| [CONTRIBUTING.md](CONTRIBUTING.md) | Build, test, code style, and PR guide |
| [CODE_OF_CONDUCT.md](CODE_OF_CONDUCT.md) | Community standards |
| [.github/SECURITY.md](.github/SECURITY.md) | Security reporting policy |
| [doc/blood-notes.md](doc/blood-notes.md) | Blood idioms, tooling, and limits |
| [doc/roadmap.md](doc/roadmap.md) | Remaining work and platform limits |
| [doc/experiments.md](doc/experiments.md) | Measurements behind design choices |
