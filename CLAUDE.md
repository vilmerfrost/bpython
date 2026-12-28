# CLAUDE.md — `bpython`

1. **Rule #1 (`blood guide` first):** Run `blood guide`, `blood guide std`, `blood guide packages`, `blood guide ffi`, and `blood guide list` BEFORE writing Blood code. Never guess Rust or Zig syntax.
2. **Read repo conventions:** Follow [AGENTS.md](AGENTS.md), [doc/blood-notes.md](doc/blood-notes.md), and `../bloodtools/skills/blood-engineering/SKILL.md`.
3. **Dogfood local `bloodtools` on `PATH`:** Actively use `bbrain`, `bcomp run -- ...` (compresses by default even in non-TTY shells; `--raw`/`--verbatim` for raw), `bsynth scan --repo . --json`, `bdiff-live`, and `bloodtools doctor` during development.
4. **Blood `0.0.25` laws:** Keep new or edited functions `<= 450` lines with minimal `needs` (convention; only `btest`'s torture suite checks it mechanically, at `<= 500` lines for `fn`/`pub fn` in its own top-level files); preserve `linux: Link` and `macos: Link` FFI blocks in `package.blood` and persistent `--btest-worker` JSONL isolation.
5. **Shipping gate:** Run `python3.12 tools/gen.py --check` (regenerate with `python3.12 tools/gen.py` if native tables changed), pass `blood check && blood lint && blood test` (`0` lint findings). Preserve Jeff Garzik's MIT attribution (`jgarzik/bpython`), zero PII/private paths, and never touch `logo/` or `LICENSE`.
