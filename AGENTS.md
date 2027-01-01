# AGENTS.md — `bpython`

Run `blood run tools/check_probe/main.blood -- ./bpython` against a release build.
Keep `probe`, `parity` and `worker` in Blood. Fork warm children before the
signal pump and site initialization. Reap every child and compare raw bytes
before decoding output. Keep the existing `--btest-worker` protocol separate.
Look for `stdlib/os.py` beside the binary and one level up before the installed
prefix. Reject broken `BPYTHON_STDLIB` values except under `-E` or `-I`.
Use `bsynth scan --repo src --subdir-only --json` inside a Git checkout.
Without `--subdir-only`, bsynth also scans the vendored library.

Run `python3.12 tools/check_runtime.py -v` against the release binary for
string and dict ownership, text iteration, codecs, cache pruning, swaps,
venvs, import errors, help, build identity and worker test selection.
Keep `tests` relative to the unittest module. Reject unknown worker modes
before loading the file. Preserve the invoked symlink when finding a venv.
For speed work, show `python3.12 tools/moonshot_bench.py --compare
tools/moonshot_baseline.json` before and after. Keep its cold, in-process
and worker numbers apart. Gate CPython suites with
`tools/run_cpython_tests.py --baseline FILE`, which exits 1 on any loss.
Ask for the thread mode only with `world_shared(w)` or `world_shared_acq(w)`,
and ask again after any call that can run Python: the mode follows the
attached threads. Use `world_has_workers(w)` to ask whether threads exist, and
call `world_share_ahead` before a native call that can take long.
Give each new speed feature its `BPYTHON_OFF` switch and run the tests both
ways. Write laws with `src/vm/prop_harness.blood`. See the seams in
[DESIGN.md](DESIGN.md#seams-for-the-performance-waves).
Refresh the generated build stamp after committing runtime changes.
It identifies the last source commit and excludes the stamp itself.

Keep `BPYTHON_VERSION` in sync with `package.blood` (0.2.0). Preserve
Python 3.12.12 output for `-V` and `--version` and JSONL worker protocol 1.
Run `blood test -k reports` after changing `--diagnose`, its alias
`--check-syntax` or `--capabilities --json`. Keep reports before Python
bootstrap, with no module execution, dynamic codec lookup or bytecode cache.
Use parser locations and the runtime library search order. With `--strict`,
missing modules and unsupported C extensions fail the check. Keep `ctypes`
and CPython extension errors actionable and preserve Blood `bext` support.

## Rule #1 — ALWAYS Run `blood guide` First
Before writing or editing Blood code, run:
- `blood guide` (core syntax, 5 laws, workflow)
- `blood guide std` (typed stdlib signatures)
- `blood guide packages`, `blood guide ffi`, `blood guide list` (all 16 compiler topics)

Never guess Rust, Zig, or Go syntax.

## Engineering Skill
Read `../bloodtools/skills/blood-engineering/SKILL.md` (or [bloodtools.bloodpkgs.org/docs/](https://bloodtools.bloodpkgs.org/docs/)) for the full Blood `0.0.30` engineering laws and shipping gate.

## Blood `0.0.30` Hard Laws
- Pinned toolchain: Blood `0.0.30` (declared in `package.blood`). `std.os.from_raw` needs `std.os.Libc`: functions with `needs { Sys }` have it through `bundle Sys`, and others name it.
- Keep new or edited functions `<= 450` lines with minimal `needs` (convention; only `btest`'s torture suite checks it mechanically, at `<= 500` lines for `fn`/`pub fn` in its own top-level files; prevents cold `--release` OOM).
- Keep `provide { std.sys.Host }` strictly at the binary entrypoint and `test` blocks — never inside exported library functions.
- Run `blood check && blood lint && blood test` (`0` lint findings) after edits.

## Dogfood Local `bloodtools` (Already on `PATH`)
- `bbrain index --db /tmp/bpython.bbrain.db --repo . --json` then `bbrain query --db /tmp/bpython.bbrain.db "<symbol or concept>" --json` for `< 5 ms` navigation (`bbrain` expands `~/` via `$HOME` and auto-creates parent dirs)
- `bcomp run -- blood test` to compress verbose test/build output before reading it (compresses by default even in non-TTY agent shells; `--raw`/`--verbatim` for raw; `--boundary tool-result` still supported)
- `bsynth scan --repo src --subdir-only --json` for runtime hazards and `bsynth pr-check --base HEAD~1 --changed-lines-only` for changes
- `bdiff-live claim-check --files <paths> --repo . --json` when checking parallel worktrees
- `bloodtools doctor` to verify toolchain and installed suite health

## Repo-Specific Notes (`bpython`)
- **Project imports:** Run `python3.12 tools/check_project_site.py -v` after a release build. Preserve `PYTHONPATH` before the script, the bundled stdlib before project packages, and `VIRTUAL_ENV` before local discovery. Skip discovery for `-S`, `-E`, `-I`, executable `._pth` and `BPYTHON_NO_VENV=1`. Never execute project `.pth` lines. Direct runs emit no `btelemetry` events.
- **Upstream attribution:** Fork of Jeff Garzik's [`jgarzik/bpython`](https://github.com/jgarzik/bpython) (MIT License) — always preserve MIT attribution and never touch `LICENSE` or `logo/`.
- **Generated tables (`src/gen/`):** After changing compiler sources, native functions, static types, static names or the toolchain pin, run `python3.12 tools/gen.py` and verify with `python3.12 tools/gen.py --check`.
- **Cross-OS FFI & `--btest-worker`:** Preserve both `linux: Link` and `macos: Link` blocks in `package.blood` (no kill switch). Link only to libraries the OS guarantees: `/usr/lib` on macOS, `libc`/`libm` on Linux. Load anything else through `src/ffi/optlib.h`, and never add `-L`, `-rpath` or a Homebrew library to `package.blood`, `#ifdef __APPLE__` guards in `src/ffi/*.c` (including `proc_pidinfo`/`posix_spawn` subprocess fast paths on Darwin and `close_range`/`/proc/self/fd` on Linux), and the persistent JSONL `--btest-worker` contract.
- **Portability:** Run `python3.12 tools/check_portable.py -v` after a release build. When a shim calls a new library function, add it to `tools/gen_optlib.py` and regenerate. Preserve the search order in `stdlib_dir()` and never search the working directory. Keep `hash_builtin.h` working without libcrypto: `random` and `tempfile` depend on it.
- **Register loop (`src/vm/eval_core.blood`):** Call `core_out` before anything that can run Python code, raise, read the frame or free an object. Put rare instructions in `src/vm/eval_cold.blood`, which both loops use. Every fused word from `code_fuse` (`src/pyo/code.blood`) needs an operand check that falls back to its first instruction. Extend the laws in `src/vm/core_opt_tests.blood`: they run with and without `BPYTHON_OFF=core`.
- **Performance hot paths:** Preserve the typed multi-shape native JIT (`src/vm/jit.blood`, `jit_arm64.blood`, `jit_x64.blood`: `int`/`bool`/`float`, `range`/`while`/`break`/`continue`/nested loops, O(1) cache & rejection bit, mid-loop trace/monitoring bailout, thread-exit cleanup), amortized & atomic-untracking GC (`src/core/gc.blood`, `src/vm/gcmod.blood`), dynamic OS-blocking lock semaphore overflow pool (`src/ffi/fcntl_shim.c`, `src/modules/thread_mod.blood`), SHA-256 verified frozen stdlib (`tools/gen_frozen.py --check`, `BPYTHON_NO_FROZEN=1` / `-X frozen_modules=off`), content-addressed bytecode cache (`src/comp/driver.blood`, `BPYTHON_NO_BYTECODE_CACHE=1`, which also turns off heap images), zero-copy I/O/JSON/string/regex fast paths, 2-word 128-bit big-int & zero-alloc `enumerate`/`zip`, and O(1) `heap_room()`. Run `./bpython tools/check_perf_paths.py -v` for focused regressions and `python3.12 tools/difftest.py --max-rss-mb 2048 --timeout 30` for memory-bounded differential checks.
- **Generator sums (`gen_trace` in `src/vm/eval.blood`):** Keep the recorded path free of side effects, and keep every variable it writes free of objects, because nothing releases the old value. A guard must fail before the pass stores anything. Extend `src/vm/eval_gen_tests.blood`, which proves that native code ran, and `tests/test_gen_sum.py`, which compares with CPython.
- **Special builds:** `tools/gen_lazybind.py` (first-use binding on macOS) and `tools/pgo_train.py` work on copies and are not part of `blood build`. A function that a signal handler calls belongs in `EAGER`, and one that runs between fork and exec belongs in `BEFORE_FORK`. Run `--self-test` after changing a stub.
- **Heap images (`src/vm/image.blood`, `image_host.blood`):** Every start with an image must behave like one with `BPYTHON_OFF=image`, so run changes to startup, imports or module state both ways. State that belongs to one process must be renewed in `image_refresh` or `image_renew`. A new setting that the boot reads belongs in `img_env_counts` or `image_fits`. Change the dict of a stored module only with `imd_put`, or the image takes it for a change by the program. Extend `stored modules: nobody gets one that used a changed module` for each new way to change a module. Raise `IMAGE_VERSION` when the heap layout or the stored data changes without a new build. Never load an image from a project directory or one that others can write. `BPYTHON_IMAGE_CHECK=1` tells why no image was made. Details are in [DESIGN.md](DESIGN.md).
- **Heap reset (`src/vm/image_reset.blood`, `os_audit.blood`, `btest_worker.blood`):** Run worker changes both ways, with and without `BPYTHON_OFF=reset`. Keep no `Val` across `image_reset` unless its object was alive in the saved heap. State outside `World.mem` and `Thread` that a test can change needs a field in `OsState` and a reason in `os_state_diff`. Send the reply before the reset, and never end the process while requests can come: `worker_replace` takes its place. Write replies with `worker_json` only. Without a heap reset, `watch_check` makes the same audit: give a new check to both. Keep descriptors 1 and 2 on `WorkerIo.sink` and `err_sink`, never on the pipes of the parent, let `sys.stdout` and `sys.stderr` of a run write to the same descriptors, and open every private descriptor in `worker_open`, before the first heap is saved. Add each new leak to `RT_LEAK` and `RT_CHECK` in `src/vm/reset_tests.blood`.
- **Darwin & stdlib parity:** Do not offer functions on macOS that CPython lacks there: add them to `POSIX_LINUX_ONLY` in `src/modules/posix_mod.blood`. Preserve Darwin `select.kqueue`/`select.kevent` (`selectors.KqueueSelector`), native `_uuid`, and exact CPython 3.12 `ZoneInfo` error diagnostics.
- Stay 100% public-repo safe: zero personal local paths, private IPs, client names, or secrets.
