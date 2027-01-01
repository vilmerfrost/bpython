# CLAUDE.md — `bpython`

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
For speed work, follow the benchmark, baseline gate, `world_shared` and
`BPYTHON_OFF` rules in [AGENTS.md](AGENTS.md).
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

For startup changes, run `python3.12 tools/check_project_site.py -v` against
the release binary. Preserve the discovery order and isolation rules in
[AGENTS.md](AGENTS.md). Project `.pth` files contribute directories only.
Keep synchronous telemetry off the interpreter startup and exit paths.

1. **Rule #1 (`blood guide` first):** Run `blood guide`, `blood guide std`, `blood guide packages`, `blood guide ffi`, and `blood guide list` BEFORE writing Blood code. Never guess Rust or Zig syntax.
2. **Read repo conventions:** Follow [AGENTS.md](AGENTS.md), [doc/blood-notes.md](doc/blood-notes.md), and `../bloodtools/skills/blood-engineering/SKILL.md`.
3. **Dogfood local `bloodtools` on `PATH`:** Actively use `bbrain`, `bcomp run -- ...` (compresses by default even in non-TTY shells; `--raw`/`--verbatim` for raw), `bsynth scan --repo src --subdir-only --json`, `bdiff-live`, and `bloodtools doctor` during development.
4. **Blood `0.0.28` laws:** Keep new or edited functions `<= 450` lines with minimal `needs` (convention; only `btest`'s torture suite checks it mechanically, at `<= 500` lines for `fn`/`pub fn` in its own top-level files); preserve `linux: Link` and `macos: Link` FFI blocks in `package.blood`, Darwin/Linux subprocess fast paths (`posix_spawn`/`proc_pidinfo`/`close_range`), typed `arm64`/`x86_64` loop JIT, dynamic OS-blocking lock semaphore overflow pool, SHA-256 verified frozen stdlib (`BPYTHON_NO_FROZEN=1`), content-addressed bytecode caching (`BPYTHON_NO_BYTECODE_CACHE=1`), heap images that behave like a normal start (`BPYTHON_OFF=image`), zero-copy I/O/JSON/string/regex fast paths, Darwin `select.kqueue`/`_uuid`, and persistent `--btest-worker` JSONL isolation by heap reset and kernel state audit, with and without the heap reset, with descriptors 1 and 2 never on the pipes of the parent (`BPYTHON_OFF=reset`, rules in [AGENTS.md](AGENTS.md)).
5. **Shipping gate:** Run `python3.12 tools/check_portable.py -v` on the release binary (no library outside the OS may be linked), `python3.12 tools/gen_optlib.py --check`, `python3.12 tools/gen.py --check`, and `python3.12 tools/gen_frozen.py --check` (regenerate with `tools/gen.py` / `tools/gen_frozen.py` after compiler, native table, stdlib or toolchain changes), pass `blood check && blood lint && blood test` (`0` lint findings). Preserve Jeff Garzik's MIT attribution (`jgarzik/bpython`), zero PII/private paths, and never touch `logo/` or `LICENSE`.
