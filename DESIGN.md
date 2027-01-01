# Design

Architecture, invariants, and trade-offs of bpython, a free-threaded Python
3.12 interpreter written in Blood. [doc/roadmap.md](doc/roadmap.md) tracks
remaining work; this document describes what exists today.

## Constraints that shape everything

- **Safe Blood core, isolated C11 FFI shims.** The VM, compiler, allocator,
  garbage collector, and pure-compute modules use safe Blood with no
  `std.Unsafe`. Thin C11 shims in `src/ffi/` cover the rest:
  1. *Compiled in:* POSIX syscalls not yet exposed by `std.sys` (`fcntl`, OS `mmap(2)`, `resource`, `posix`
     `*at`/fork/`posix_spawn*`/xattr/stat/uid/gid/sched/pty/eventfd/sendfile/exec
     ops, async-signal-safe `_posixsubprocess`, `pwd`/`grp`, `termios`,
     `syslog`, `locale`, `signal`, `time`, `_posixshmem`,
     `_multiprocessing` `SemLock`, and `AF_UNIX`/`SCM_RIGHTS` sockets).
  2. *Permissive libraries with build-time headers:* `libssl`/`libcrypto`,
     `libsqlite3`, `libexpat`, `libz`, `libbz2`, `liblzma`, and
     `libncursesw`/`libpanelw`. See
     [Portable binaries](#portable-binaries).
  3. *Optional libraries with no build-time dependency:* `libgdbm`
     (`_gdbm`), `libgdbm_compat` (`_dbm`), and `libreadline`/`libedit`
     (`readline`).
- **A binary must start on a clean host.** It may link only to libraries
  that the operating system guarantees. Any other library loads with
  `dlopen(RTLD_LAZY | RTLD_LOCAL)` when its module is first imported. If it
  is absent, that import raises `ModuleNotFoundError`.
- **Free-threaded.** Several OS threads execute Python bytecode in parallel
  without a GIL. Shared heap storage lives in an atomic word array, and
  mutable objects synchronize with per-object locks.
- **Reference counting plus a cycle collector.** Objects are freed as soon
  as their last reference drops, matching CPython's deterministic finalizer
  semantics. Blood has no destructors, so references are managed explicitly
  with `defer`/`errdefer`.
- **CPython 3.12 is the specification.** Bytecode, `.pyc` format, stdlib
  (`stdlib/`), and observable behavior follow CPython 3.12.

## Word memory

Every Python-visible object lives in `World.mem`, one fixed array of atomic
64-bit words. An address is a word index; address `0` is `NULL`.

```text
  word 0        never used (NULL)
  1 .. 255      global variables (G_* in src/core/layout.blood)
  256 ..        static region: singletons, then built-in types
  HEAP_BASE ..  allocator-managed heap
```

Functions receive `w: World` as a shared borrow and read or write words
through relaxed atomic loads and stores (`ld`/`st`), which compile to plain
moves. Safe Blood allows concurrent mutation across threads only through
atomics and locks, which is why Python objects live in `World.mem` rather
than Blood structs.

Consequences:

- Object layouts are tables of word offsets. Typed accessors (`str_len`,
  `list_len`, `dict_len`) isolate offsets from callers.
- Bytes pack eight to a word. Code needing a `[u8]` copies via `bytes_out`
  or `bv_vec`.
- Built-in types and singletons sit at constant addresses, so exact type
  checks compile to immediate comparisons.

Per-thread state (`Thread`, `src/core/thread.blood`) is a linear Blood
struct owned exclusively by its OS thread: pending exception, recursion
counters, thread-local allocator freelists, held lock stack, deallocation
trash queue, and an owned `WorldOwner` (`Shared<World>`, reaper handle
slot, and signal-pump handle slot) used only on cold thread-spawn,
signal-pump, and `os.fork()` paths. Each OS thread enters
`Shared.with(owner.inner, { w => ... })` once at thread entry so every
hot-path `ld(w, at)` / `st(w, at, x)` operates directly on `w.mem` with
zero `Shared.with` overhead.

## Values

A Python value is one NaN-boxed 64-bit word (`Val`, `src/core/val.blood`):
a heap pointer is stored raw, a non-NaN IEEE 754 `f64` is offset by `2^48`,
and signed integers in `[-2^50, 2^50)` are immediates. A `NaN` carries
object identity and is heap-allocated.

## Objects

Every heap object starts with a three-word header:

| Word | Holds |
|------|-------|
| `OB_REF` | Reference count (`>= IMMORTAL_REF` marks an immortal object) |
| `OB_SHARED` | Per-object lock bit (`OBF_LOCKED`) and object flags (`OBF_*`) |
| `OB_TYPE` | Address of the type object |

Prefix words before the object address hold the allocation header and, when
requested by `TP_PRE`, cyclic-GC doubly linked list pointers (`PRE_GC`) and
the managed `__dict__` slot (`PRE_GC_DICT`). The allocation header sits at
`a - 1`, so `free_words` works without consulting the object's type.

## Reference counting and thread mode

Reference counting uses a single count word in `OB_REF`, switched on the
thread mode. Code asks for the mode with `world_shared(w)`, or with
`world_shared_acq(w)` when it goes on to read what the thread that changed
the mode wrote. Only `src/core/sync.blood` touches the `G_THREADED` word
behind them, so the rule can change in one place:

- **Unshared (`!world_shared(w)`):** at most one thread is attached.
  `incref` and `decref` use plain relaxed loads and stores, and the VM takes
  its lock-free fast paths.
- **Shared (`world_shared(w)`):** `incref` and `decref` use atomic
  `fetch_add` (`AcqRel`), and mutable containers synchronize via
  per-object spin-and-park locks in `OB_SHARED`.

The mode follows the attached threads, not the living ones. A thread that
sleeps, waits for a lock or does I/O is detached (`thread_detach`), so the
one that runs keeps full speed. `G_THREADED` is 0 without workers. With
workers it holds the mode, and it changes only under `G_STW_LOCK`:

- `_thread.start_new_thread` enters shared mode before it spawns the OS
  thread (`G_LIVE_WORKERS += 1`), so threads started together need no stop.
- **One to two:** a thread that attaches next to a running one in an
  unshared world first stops it at a safepoint, as a collection does.
  `stw_leave` then shares the world before both run.
- **Two to one:** the thread that stays behind gets `EB_STOP_WORLD` as a
  request to visit `stw_poll`. That ends shared mode once it has been alone
  for `MODE_SETTLE_NS` (262 us). Threads that take turns faster than that
  stay shared and never pay for a stop.
- A detached thread that holds an object lock pins the world shared, because
  fast paths would not see its lock. `obj_lock` takes the real lock whenever
  workers exist, since a callback inside the critical section can let another
  thread attach.
- Once the last worker has finished its final decrefs, allocator flushes and
  detach, the main thread resets the word at a safepoint (`EB_UNLATCH`).
- `_thread._count()` reads `G_THREAD_COUNT`. An ending worker lowers it
  before it drops the thread's function and before it releases the join
  lock. Both can tell another thread that this one is done, and that thread
  must not find it in the count.

So the mode changes under a thread only at a safepoint or while it is
detached. Code must ask again after any call that can run Python. Before
blocking on something another thread has to finish, ask `world_has_workers`
instead. A long native call reaches no safepoint, so it first calls
`world_share_ahead`, or a thread that wakes up would wait for its end.
`BPYTHON_OFF=latch` keeps the world shared while any worker lives.
`src/core/sync_tests.blood` visits every interleaving of a three-thread model
of these rules, with the decision functions that the real code uses.

A lazily started background reaper thread (`bp-reaper`, blocking all
signals) joins finished linear `Thread<()>` handles promptly via an unbounded
channel, and a zero-fd futex-driven signal-pump thread (`bp-signal`,
also blocking all signals) bridges C signal deliveries into
`G_SIG_PENDING` / `EB_SIGNAL` and interrupts main-thread `Lock`/`RLock`
waits (PEP 475) via a dedicated `MAIN_LOCK_SEM` semaphore. On Linux the pump
sleeps without a timeout, so setting `G_SPAWN_STOP` alone does not end it:
`Thread.release` on the main thread joins the workers, then pokes and joins
the pump (`world_helpers_stop`). On `os.fork()`,
parent reaper and signal-pump handles are detached into `orphaned` vectors
without touching parent channels or dead pthreads, so forked children
(including forks inside nested native callbacks) spawn threads freely.
Refcount underflow traps loudly in shared mode.

Deallocation dispatches through `tp_dealloc`. Past `DEALLOC_DEPTH_MAX`,
freed addresses queue onto `Thread.trash` so deep object graphs unwind
iteratively without overflowing the native stack.

## Allocator and cycle collector

`src/core/alloc.blood` is a size-class allocator with per-thread free
stacks and per-thread bump regions carved from `G_HEAP_TOP`. When
multi-threaded, oversized per-thread free stacks spill back to
`G_GLOBAL_FREE`, and exiting workers flush all cached blocks and unused
bump extents via `alloc_flush_thread`. Block headers carry a live/free
state tag so double frees abort immediately. `heap_room()` returns the
never-used tail in O(1) without locking whenever `G_HEAP_END - G_HEAP_TOP >= G_HEAP_TOP`,
and `str_alloc_raw`/`bytes_alloc_raw` skip full-buffer zeroing (zeroing
only headers and trailing padding words) when callers immediately fill
all data words.

`src/core/gc.blood` and `src/vm/gcmod.blood` implement a three-generation
mark-and-sweep cycle collector modeled on CPython's `gc` module:

- In a shared world, `stw_enter` arms `EB_STOP_WORLD` in
  `G_EVAL_BREAKER` and waits for all attached threads to park at
  safepoints (`stw_poll`); blocking operations (`time.sleep`, lock waits,
  I/O waits, `SimpleQueue.get`) detach with `thread_detach` beforehand.
  Word locks (`_thread.LockType`/`RLock`) park waiters in an `O(1)`
  circular doubly-linked FIFO queue to prevent starvation under heavy
  contention.
- Unreachable cycles run PEP 442 finalizers (`__del__`), clear weakrefs,
  and break cycles via `tp_clear`. Small tuples (lengths `1..=20`, capped
  per size) recycle through a single-threaded free list drained on
  generation-2 GC, matching CPython's GC scheduling behavior.
- Managed `__dict__` slots use a three-state `G_DICT_REASSIGNED` barrier
  (`0` never reassigned -> `1` transitioning -> `2` barrier complete via
  STW) so lock-free `__dict__` reads remain sound under multi-threading.

## Native functions and code generation

Blood function values cannot carry `needs` or `fails` rows, so native
dispatch tables cannot be arrays of function pointers. Instead, every
native function receives a numeric id and `tools/gen.py` generates one
`match` dispatcher per signature class (`call_unary`, `call_binary`,
`call_meth`, ...) from `// @...` annotations in `src/`. Type slots and
built-in function objects store numeric ids.

`tools/gen.py` inspects each native signature and emits `?` only when the
target declares `fails`. The same generator emits `src/gen/types.blood`
from `tools/types.txt` and `src/gen/names.blood` from `tools/names.txt`
plus scanned `S_`/`SD_` name tokens.

## Source compiler (`src/comp/`)

bpython includes a complete Python 3.12 compiler in safe Blood:

- **Lexer (`lex.blood`, `tokenize_mod.blood`):** UTF-8 / PEP 263 encoding
  cookies, indentation stacks, PEP 701 arbitrary f-strings,
  `PyCF_TYPE_COMMENTS`, and native `_tokenize`.
- **Parser and AST (`parse.blood`, `ast.blood`, `pyast.blood`):** arena-
  allocated AST nodes (`u32` ids), bidirectional conversion to Python
  `_ast` objects, and full Python 3.12 grammar (pattern matching,
  `except*`, PEP 695 type parameters).
- **Symtable (`symtable.blood`, `symtable_mod.blood`):** lexical scope
  analysis, cell/free closure classification, PEP 709 comprehension
  inlining, PEP 695 annotation/type-param scopes, and native `_symtable`.
- **Emitter (`compile.blood`, `emit.blood`):** CPython 3.12 bytecode,
  PEP 626 location tables, exception tables, and `CodeType` objects.

`compile()`, `eval()`, `exec()`, direct `.py` execution, and the native
interactive REPL (`src/vm/repl.blood`) all drive this pipeline.

## FFI layer (`src/ffi/`)

System C libraries and POSIX syscalls unavailable in `std.sys` sit behind
isolated C11 shims in `src/ffi/`, declared in `package.blood` (`Ffi` /
`Link`) and exposed to Blood through `extern service` hosts bundled in
`bundle Sys`. The bundle also holds `std.os.Libc`, which `std.os.from_raw`
needs to adopt a descriptor:

| Shim | Service host | Purpose |
|------|--------------|---------|
| `optlib.h`, `optlib_syms.h` | `OptLibHost` | Loads group 2 libraries at run time; one `load` per library |
| `glibc_compat.c` | none | Old `fmod`/`hypot` symbol versions on Linux |
| `fcntl_shim.c` | `FcntlHost` | `fcntl`, `ioctl`, `flock`, `resource` (`prlimit`), POSIX fd/process/affinity ops, `signal` timers, waits, and masks |
| `posix_ext_shim.c` | `PosixExtHost` | `pwd`/`grp`, `termios`, `syslog`, `locale`, `posix` `*at`/fork/`posix_spawn*`/xattr/statvfs/chown/sched/pty/eventfd/sendfile/exec ops, async-signal-safe `_posixsubprocess`, OS `mmap(2)`, `_posixshmem`, `_multiprocessing` POSIX semaphores, `time` POSIX clocks/`tzset`, `AF_UNIX`/`SCM_RIGHTS`/in-place `connect(2)` |
| `zlib_shim.c` | `ZlibHost` | `libz` streaming compression, decompression, and CRC32/Adler-32 |
| `bz2_shim.c` | `Bz2Host` | `libbz2` streaming compression |
| `lzma_shim.c` | `LzmaHost` | `liblzma` streaming compression |
| `hashlib_shim.c` | `HashlibHost` | OpenSSL 3+ `libcrypto` digests (with built-in fallbacks), XOF, HMAC, PBKDF2, scrypt, and constant-time compare |
| `expat_shim.c` | `ExpatHost` | `libexpat` XML parser with pthread callback bridge |
| `sqlite3_shim.c` | `SqlHost` | `libsqlite3` DB-API 2.0, statement cache and callback bridge |
| `ssl_shim.c` | `SslHost` | OpenSSL 3+ `libssl`/`libcrypto` TLS sockets and certs |
| `curses_shim.c` | `CursesHost` | `libncursesw`/`libpanelw` terminal and panel UI (`_curses`, `_curses_panel`) |
| `dlopen_dbm_shim.c` | `DbmHost` | Runtime `dlopen` bridge to `libgdbm` (`_gdbm`) and `libgdbm_compat` (`_dbm`) |
| `dlopen_readline_shim.c` | `ReadlineHost` | Runtime `dlopen` bridge to `libreadline`/`libedit` (`readline` + `input()` PTY hook) |

A shim holds only what Blood cannot do: calls that `std` has no binding for,
structs whose layout only the C headers know, callbacks from a C library, and
code that runs in a forked child. The layer of its host does the rest.
`src/modules/posix_host.blood` is the largest one. It checks arguments, ends
paths with a NUL, packs socket addresses and reads directories. Calls that only
Linux has are declared with `@target(os: "linux")`, and `posix_consts.blood`
has the constants of both systems. Many functions in `posix_ext_shim.c` only
pass their arguments to libc. They are there because `ffi.symbols` in
`package.blood` allows `bp_*` names alone.

`_dbm` and `_gdbm` share one table of `dlopen` symbols and one implementation
in `dbm_mod.blood`. The lock of the Python object guards each database.

### CJK codecs

The 24 CJK codecs have no C. `src/modules/cjk_engine.blood` has the state
machines behind `_multibytecodec` and `_codecs_{cn,hk,iso2022,jp,kr,tw}`. It
reads the tables from `src/modules/cjk_pack.blood`, which
`tools/gen_cjk.py` writes from CPython 3.12. The tables are tries with 32 slots
to a node, kept as text with 3 characters for a slot, and equal nodes are there
once. The header of the engine lists where it differs from CPython.

### Portable binaries

`src/ffi/optlib.h` loads the libraries in group 2. A shim keeps the
library's real headers and normal call syntax. The generated
`optlib_syms.h` declares one pointer per function with `__typeof__`, so the
compiler still checks every call, and a macro sends the call through that
pointer. `tools/gen_optlib.py` holds the symbol lists. A missing name fails
the Linux build with an undefined symbol. The library binds once: all
required symbols resolve, or the module stays unavailable.

macOS ships every library in group 2 except OpenSSL in `/usr/lib`, so those
shims link directly there. OpenSSL paths are absolute on macOS, because a
bare name could load from the working directory. The unversioned system
`libssl.dylib` and `libcrypto.dylib` are never tried, because macOS aborts a
process that loads them. Linux uses bare SONAMEs and the loader's own search.

Types such as `_ssl.MemoryBIO` exist even when their module cannot load.
Every constructor in a shim therefore checks `bp_opt_load()` itself.

`src/ffi/hash_builtin.h` implements MD5, SHA-1, SHA-2, SHA-3 and SHAKE for
hosts without libcrypto. `_md5`, `_sha1`, `_sha2` and `_sha3` use libcrypto
when it is present, because it is faster. `_hashlib` always needs libcrypto.

`src/ffi/glibc_compat.c` binds `fmod` and `hypot` to their original glibc
versions. Otherwise a build on glibc 2.38 would refuse to start on an older
one. The oldest supported glibc is 2.36, because the Blood `0.0.30` linker
packs relative relocations (`DT_RELR`) in every Linux binary.

### SQLite statement cache

Each connection keeps `cached_statements` prepared statements, 128 at most
and by default, and the one not asked for the longest goes first
(`sqlite3_shim.c`). The key is the exact SQL text, up to 8 KiB. An authorizer
is called once for each compilation, so a program can count them. The cache
therefore gives places as the `lru_cache` of CPython does:

- A text gets its place when it is prepared, and has it while a cursor uses
  the statement. A second cursor with the same text gets a statement that is
  not kept.
- `PRAGMA`, DDL and the like take a place too, but are compiled each time,
  because some `PRAGMA`s act while they are prepared. Only `SELECT`,
  `INSERT`, `UPDATE`, `DELETE`, `REPLACE`, `WITH` and `VALUES` are reused.
- `executescript` and the `BEGIN` and `COMMIT` of the module take no place
  (`bp_sql_cache_pause`).

Four rules make a reused statement equal to a new one:

- A cursor takes the statement out of its place, so each has one user.
- It returns reset and with its bindings cleared, also after an error.
- The cursor description is read after the first step. That step recompiles
  a statement whose schema changed, which can add or rename columns.
- `close`, a new limit or config value, `deserialize` and every callback
  registration empty the cache. A connection with callbacks keeps nothing,
  unless the authorizer is the only one: SQLite calls it only while it
  compiles. Without this, `close` would leave the database file open.

`BPYTHON_OFF=stmt` turns the cache off for connections opened after that.

Every C11 shim compiles cleanly under `-std=c11 -Wall -Wextra -Wpedantic
-Werror` (with and without `-funsigned-char`).

## Types, calls, and errors

A type object is a fixed block of words holding identity metadata and
numeric slot ids (`tp_repr`, `nb_add`, `sq_item`, ...). Static types live
at constant addresses in the static region; heap types inherit slots along
their C3 MRO (`src/pyo/typeslots.blood`). Direct subclasses are tracked in
`TP_SUBCLASSES` under `G_SUBCLASS_LOCK`, and live snapshots take references
with `try_incref` so dying classes cannot be resurrected.

Every exception instance shares one fixed layout (`EXC_WORDS`), allowing
arbitrary multiple inheritance among exception classes. Runtime functions
that can raise declare `fails { PyErr }`; `Thread.exc` holds the active
exception object and callers propagate with `?`.

Calls pass `Args` (positional base word address, positional count, and
keyword tuple). Native callbacks into Python build arguments on a
per-thread argument stack. Native recursion is bounded in
`Thread.native_depth` to raise `RecursionError` before exhausting the OS
stack.

## Code, frames, and the eval loop

Code objects store CPython 3.12 bytecode alongside a predecoded word array
(`CODE_INSTR`) with `EXTENDED_ARG` folded in and trailing `OP_CACHE`
padding, preserving CPython instruction offsets for jumps, exception
tables, location tables, and `f_lasti`. After a few runs, `code_fuse`
builds a second array with the same offsets (`CODE_FAST`), in which one
word can stand for several instructions, such as a compare and its
jump or a constant operand and its arithmetic. Only the register loop
reads it. Every fused word checks its operands first, and a failed check
runs only the first instruction. Fused opcodes never appear in
`CODE_INSTR`: bytes in crafted code that fall in their range become
`OP_BAD`.

In an unshared world (`!world_shared(w)`), the VM populates versioned inline
caches directly inside `CODE_INSTR`'s CPython `CACHE` slots for
`LOAD_GLOBAL`, `LOAD_ATTR` (instance dict slots and bound methods), and
`STORE_ATTR`, plus a lazy per-`Code` `CODE_NAME_CACHE` for module-level
`LOAD_NAME` and `STORE_NAME`. Cache entries validate globally unique
monotonic `DICT_VERSION` and `TP_VERSION` tags; structural dict mutations
bump `DICT_VERSION`, type/MRO changes invalidate `TP_VERSION` across
subclasses (`type_modified`), and types with custom metaclass `mro()`
overrides carry `TPF_NO_VERSION` so they never cache. An instance dict slot
cached for one instance also serves others of the same class, so the cache
stores the dict size and compares it: the same word offset in a dict of
another size can be inside an entry. In a shared world
(`world_shared(w)`), inline caches are bypassed and all lookups take
per-object locks.

`eval_frame` (`src/vm/eval.blood`) executes Python-to-Python calls without
native recursion by switching frames inside the loop. Simple positional
calls move ownership of arguments directly into a recycled frame block from
the thread's `frame_pool` (`frame_enter_fast` and `core_enter`, released by
`core_leave` and `frame_release`), avoiding heap churn and redundant `incref`/`decref`
traffic.

There are two loops, and `run` picks one of them:

- `run_core` (`src/vm/eval_core.blood`) runs when `core_ready` holds: one
  thread, no tracing, no monitoring, and `core` not in `BPYTHON_OFF`. It
  keeps the program counter, the stack pointer and the heap view in locals
  (`Core`).
- `run_hooked` (`src/vm/eval.blood`) runs in all other cases.

Both share the rare instructions in `src/vm/eval_cold.blood`. A loop hands
over to the other one at `RESUME` or at a backward jump, so a tracer or a
second thread that starts inside a warm loop takes effect there.

`run_core` must call `core_out` before anything that can run Python code,
raise, or look at the frame. This includes dropping the last reference to
an object. `core_out` writes the locals back and sets `F_LASTI`, so
tracebacks, `sys._getframe` and the collector always see the exact state.
After the call the loop checks the mode again and reloads its locals.

An integer inside an f-string can stay on the stack unformatted when
`fuse_joins` proves that only the `BUILD_STRING` reads it.
`str_build` (`src/pyo/strbuild.blood`) then measures all parts and writes
the result with one allocation.

Cold hooks
(`sys.monitoring`, `sys.settrace`, `_tracemalloc`) and slow paths are
outlined with `@cold` so the hot dispatch loop stays compact, with inline
fast paths for immediate-int/float arithmetic, fused compare-jump,
built-in calls, formatting, and generator `sum()` loops. Native-to-Python
callbacks start an entry frame (capped at `EVAL_NATIVE_MAX` nested native
entries to raise `RecursionError` before exhausting the OS stack);
returning or unwinding past an entry frame returns to native code. On
failure, `eval_frame` consults the frame's exception table, records
traceback entries, and checks `G_EVAL_BREAKER` for signals (`EB_SIGNAL`),
GC (`EB_GC`), STW pauses and the end of shared mode (`EB_STOP_WORLD`), and
the exit of the last worker (`EB_UNLATCH`). Native observability and async modules (`_asyncio`,
`sys.monitoring`, `_lsprof`, `_tracemalloc`, `faulthandler`,
`_collections.OrderedDict`) integrate directly with frames, GC, and
allocation hooks.

Generators, coroutines, and async generators own a suspended heap frame
and swap `Thread.handled` across resume/suspend boundaries.

`sum()` of a generator, also through a step-1 `islice`, runs natively when
the way from a `yield` back to it has only int and bool arithmetic on locals.
After 64 steps `gen_trace` (`src/vm/eval.blood`) records that way with the
values in the frame and compiles it as a range loop for the loop JIT. A
branch becomes a guard for the side it took. The native loop stores the
locals once per pass, so a failed guard, a big int or another type leaves the
frame as it was at the last `yield`, and the interpreter does that step. It
also stops for signals and other threads. `BPYTHON_OFF=loops` turns it off.

## Seams for the performance waves

Each of these files has fixed signatures and a final call place, so a
change stays inside its own file:

| File | Called from | Now |
|------|-------------|-----|
| `src/vm/image.blood` | `interpreter` in `src/main.blood` | Saves and maps the heap, see "Heap images" |
| `src/vm/image_reset.blood` | `worker_reset` in `btest_worker.blood`, after each run | Puts a saved heap back, see "Heap reset" |
| `src/vm/jit_call.blood` | `op_call` and `core_call`, before they enter a frame | Native pure calls with guarded replay |
| `src/vm/jit_host.blood` | `jit_call.blood` and `jit.blood` | Executable JIT bridge |

`interpreter` asks for an image before `runtime_init`. An image replaces
`runtime_init`, the core boot, the `warnings` import and `site`. Both kinds
of start then decode the raw arguments, start the signal pump, insert
`sys.path[0]` and add the project packages. `image_save` runs between
`site` and `sys.path[0]`, so no image holds the path of one script. `image_fits`
lists the options that always need a normal start. `ImageHost` and `JitHost`
are members of `Sys`, so new system calls for them need no change elsewhere.

`BPYTHON_OFF` takes a comma list of features to turn off: `image`, `reset`,
`core`, `calls`, `loops`, `latch` and `stmt` (`src/core/switches.blood`).
These are the heap images, the heap reset of `--btest-worker`, the register
loop, native pure calls, loop JIT extensions, the thread mode that follows
attached threads, and the SQLite statement cache. The list is read once,
when the world is made, also under `-E` and `-I`: turning a feature off is always safe, and child processes must
obey it too. An unknown name prints one line to standard error. The bits
live in `World.off` and not in `World.mem`, because an image or a reset
replaces that memory. Test a feature with `switched_off(w, OFF_X)`, which
is one relaxed load.

## Heap images

The first start saves its heap to a file. Later starts map that file over
the empty heap in place of the boot. Word addresses are indexes, so the heap
works at every base address. `src/vm/image.blood` decides what is saved and
when, `src/vm/image_host.blood` has the file format and its checks.

- **Place.** `$XDG_CACHE_HOME/bpython/images` or
  `$HOME/.cache/bpython/images`, mode `0700`, files `0600`. Another owner,
  another mode or a link in place of the directory gives a normal start. No
  image is ever read from a project. A writer fills a new `.tmp` file,
  syncs it and renames it. The directory keeps the newest 8 images of 15 to
  30 MB each.
- **Key.** Executable, standard library, command line flags, user, the
  `site` directories, `/etc/localtime` and every environment variable that
  the boot reads (`PYTHON*`, `BPYTHON*`, `LC_*`, `LANG`, `TZ`, `HOME`).
- **Checks.** The header has its own checksum, and every field is checked
  against the file and the heap before the map. The heap itself is not read
  at each start, as that would touch every page. `BPYTHON_IMAGE_CHECK=1`
  checks it, and tells on standard error why an image was not made.
- **Map.** Private and copy-on-write. `bp_img_base` finds the heap's address
  by question and answer, because safe Blood cannot give it out. It reads
  only pages that are in memory: reading an untouched page would make it a
  private page.

An image also holds 31 common standard library modules, loaded but hidden:
they are not in `sys.modules` until an import asks for one. The import then
repeats the steps of the real one: the same modules in the same order, with
their exit functions, fork hooks and codecs. Before that, it checks device,
inode, size and change times of each source file, and that no directory
earlier on `sys.path` has the name. Any difference leads to the normal
import.

A stored module ran when the image was made, so it holds what its imports gave
it then. After `math.sqrt = f`, a real `import random` takes `f`. Each node
therefore has a sum over its module's dict (`imd_dict_sum`: which objects under
which keys), made when the image is saved. Before a stored module appears, the
image compares the sum of every public module that it uses, directly or through
others, and also `sys`, `builtins` and the core of importlib. `sys.argv`, the
streams and the like may differ (`IMAGE_SYS_FREE`), and so may submodules that
a normal import added. `DICT_VERSION` cannot do this, as it stays the same when
a key gets another value. The steps of an import change a dict only through
`imd_put`, which keeps the sum right. Changes inside a class or a container are
not seen: the stored module shares those objects, but it keeps what it computed
from them while it was loaded.

`image_renew` sets what belongs to one process: `os.environ`, the
main thread, the `random` seed and the start time of `logging`.

After a normal `import pytest`, a child process makes a second image for the
working directory that holds this pytest too. The first import waits for it
once, for about half a second.

These starts use no image: `-I`, `-R`, `-W`, `-X`, `-v`, `-b`, `-i`, a
virtual environment as prefix, `BEXT_PATH`, `PYTHONWARNINGS`,
`PYTHONHASHSEED=random`, `BPYTHON_NO_BYTECODE_CACHE=1`, and a `site` that
runs `.pth` or customize hooks.

Two effects can be seen. Starts without `PYTHONHASHSEED` share the hash seed
of their image for up to a day. Use `-R` or `PYTHONHASHSEED=random` for a
server that hashes input from strangers. And `object.__subclasses__()` also
lists the classes of hidden modules.

## Heap reset

`--btest-worker` runs many test files in one process. Each of them gets the
heap that the worker had after its own start, so no change to a Python
object can reach the next file: class attributes, module globals, contexts,
registries, counters and caches are all in that heap.

- **Save (`reset_save`).** The worker ends its helper threads, makes every
  object that the collector knows immortal, and writes the heap to an
  unlinked temporary file. Runs then move no count in the saved pages. A
  file costs 15 to 30 MB in the page cache.
- **Reset (`reset_to`).** Maps the file copy-on-write over the heap and zero
  pages over the rest, and puts a new `Thread` in place of the old one. The
  compiled loops go too, as the next run uses the same code numbers again.
  A `Val` from before is void, except one of an object that was alive when
  the heap was saved. The kernel drops only the pages that the run wrote.
- **Runners.** A request can name a runner module. It is imported into the
  clean heap, and that heap is saved under its name, so a worker can hold
  several. A runner that has a `shutdown` function, or starts a thread when it
  is imported, keeps its state between runs. For it the worker goes over to
  the Python code below, and stays there.
- **End of a run (`_end_run`).** A run ends like a process: exit functions
  run, its modules go and the collector runs, all before the reply. Files get
  closed and finalizers print into the reply of their own run. In a heap that
  stays, `_restore_state` calls the exit functions too. `worker_step` keeps
  those of the worker and its runner out of the list meanwhile.

`src/vm/os_audit.blood` looks at what the heap does not hold. It reads the
kernel's state when a heap is saved and after each run, and compares working
directory, umask, open descriptors and the files behind them, signal
handlers and mask, timers, resource limits, priority, child processes and
threads. It puts the environment, the locale and the time zone back itself.
Any other difference is a `Retire` with its reason. Of a signal action only
the handler, the first word of the mask and the flags count
(`oa_signal_rest`): glibc fills the rest of the mask from its stack, and a
worker that compared it would replace itself after every run. The audit does
not see
process groups, user ids, terminal modes, or memory and global state inside
native libraries.

After a `Retire` the reply is sent first. Then the worker replaces itself by
`exec` (`worker_replace`). The new process has the same number and pipes. It
gets the requests that were read already, the counters and the reason in an
unlinked file, named by `--resume=FD`. A plain exit would not do: `btest`
takes an end of file for a crash of the next file, and a client that sends
all its requests at once would lose the rest. The process does end when no
more input can come, or when `exec` fails.

The protocol is in Blood. The worker moves it to private descriptors above
200, which no child inherits, and gives tests `/dev/null` as stdin. They are
open before the first heap is saved, so the audit does not take them for
leaks. `worker_json` writes the replies without calling any Python code.

Descriptors 1 and 2 never lead to the parent, with and without resets. Each
is an unlinked file opened for appending, so `os.write(1, ..)` and child
processes cannot damage a reply line. For each run `_open_streams` puts new
`sys.stdout` and `sys.stderr` objects on the same descriptors. All text thus
keeps the order in which it was written. The buffers are those of `python
file.py > out`, and `pytest` mode has none. After each run `worker_raw_take`
empties the files, and `worker_raw_add` puts their text into the reply: up to
16 MiB each, as UTF-8 with replacement characters. Without a writable
temporary directory, descriptor 1 is `/dev/null` and what Python prints stays
in memory. What is printed between two runs, and what ends the worker, goes
to the standard error of the parent.

A runner module makes its own reply, and may replace `sys.stdout`. The text of
the files comes after the text in that reply. `BTEST_WORKER_DEDICATED_FD=1`
leaves it out, for a parent such as `btest` whose runner makes complete replies.

With `BPYTHON_OFF=reset`, or on a host that cannot map the heap, the heap
stays and `_restore_state` puts back what it knows: modules, classes and
functions of the worker, `logging`, `csv`, the decimal contexts, signal
handlers, the umask and more. `DefaultContext`, `BasicContext` and
`ExtendedContext` outlive the `decimal` module of a run, so
`_restore_decimal` sets their fields back. The same audit runs after each reply
(`watch_check`) and replaces the process for the same reasons. A file in an
object that waits for the collector is no leak, so the audit collects and
looks again before it decides. A runner with a `shutdown` function gets no
audit, because a new process would lose the state that it asked to keep.

`{"cmd": "ping"}` tells how it goes: `reset` holds `on`, `runs`, `last_us`
(the last reset), `replaced` and `why`.

## Imports and strings

The CLI uses raw OS arguments to preserve `sys.orig_argv` and the invoked
symlink for executable `._pth` files on both platforms. An executable
`._pth` replaces normal search paths. Otherwise, after `site` returns,
`src/vm/project_site.blood` positions the script after explicit `PYTHONPATH`
entries and appends one project environment. This leaves the interpreter's
prefixes and bundled standard library intact. A project cannot supply
startup hooks through these newly discovered paths.

Discovery prefers `VIRTUAL_ENV`, then `.venv` or `venv` in the working
directory or nearest Git root. Only the matching 3.12 or highest available
numeric 3.x site directory is used. Process visible regular UTF-8 `.pth`
files up to 1 MiB in filename order, without following file symlinks.
Append existing directories once, resolving relative lines against the
site directory. Ignore comments, blank lines and import statements.

The interpreter has no external Blood package dependency. The current
`btelemetry` writer opens, appends and sometimes rotates a file synchronously.
Direct runs omit it to avoid blocking startup or exit on log I/O.

At startup (`src/vm/import.blood`, `src/main.blood`), bpython executes
CPython's unmodified `importlib._bootstrap`,
`importlib._bootstrap_external`, and `site` (unless `-S` is passed) to
populate `sys.meta_path`, `sys.path_hooks`, and standard `ModuleSpec`
machinery, with PEP 578 `sys.audit` hooks active across startup, imports,
compilation, and runtime events. This waits until a program needs it. Modules
that the interpreter loaded before get their loaders then
(`importlib_adopt_modules`), and reading a loader that is still missing starts
it, with and without a heap image. Both `.py` source files (compiled by
`src/comp/`) and up-to-date `__pycache__/*.cpython-312.pyc` files are
supported. In addition, `compile_bytes()` (`src/comp/driver.blood`)
maintains a transparent, content-addressed native bytecode cache
(`$XDG_CACHE_HOME/bpython/bpyc-v2`, opt-out via `BPYTHON_NO_BYTECODE_CACHE=1`)
keyed by a 128-bit hash of raw source bytes, filename, optimization/debug
flags and a generated digest of `src/comp` (skipping sources that emit
`SyntaxWarning`), avoiding repeated stdlib
re-lexing/re-parsing even under `-B` without touching source directories.
The 48-byte header includes a separate 128-bit checksum of the marshalled
body seeded by the source key. Validate it before decoding. The checksum
detects accidental corruption. Only use a trusted cache directory. If XDG
does not supply an absolute path, use an absolute `HOME` plus `.cache`,
or skip caching when neither is available. Exclusive creation protects
concurrent writers from truncating another writer's temporary file.
A zero low byte of the first key word selects about one store in 256 for
cleanup. It removes regular `.bpyc` files older than 14 days and older
numbered cache directories. Symlinks and newer versions stay in place.

The VM can extend an exact string inside its allocation when the stack and
the next store's local own the only references. It preserves zero padding,
recomputes the ASCII flag and clears the hash. Aliases, tracing, interned
strings, wider data and threaded execution use ordinary concatenation.
A dict item iterator can reuse its pair once the consumer releases it.
The collector visits that pair and tracks it again when its contents change.
Dense dict copies duplicate the key layout and retain each entry. Sparse
copies rebuild it. The compiler replaces a two- or three-item tuple build
and unpack with a stack swap only inside one control-flow path.

The CLI resolves the invoked name on `PATH` without resolving symlinks.
It uses that name for `._pth`, `sys.executable` and `pyvenv.cfg`.

`stdlib_dir()` (`src/vm/sysmod.blood`) accepts a directory only if it holds
`os.py`. `BPYTHON_STDLIB` comes first, but `-E` and `-I` ignore it, as they
ignore `PYTHONHOME` in CPython. An invalid override stops startup. The real
executable selects `stdlib`, `../stdlib` and `../share/bloodtools/bpython/stdlib`
in that order.
The same three are then tried beside each symlink on the way to it, which
covers a prefix whose `bin/bpython` links into a separate store. After that
come `../lib/python3.12` and the `pyvenv.cfg` `home`. If environment lookup
is enabled, try `$HOME/.local/share/bloodtools/bpython/stdlib` last.
The working directory
is never searched, because it can hold untrusted code. The bundled `site` sets the environment
prefix. Compatible module subclasses can replace a module's class, as
required by bundled pip. The same layout checks apply to both classes.
When a package has only a compiled CPython file for a missing submodule,
both `from pkg import _core` and `import pkg._core` say that bpython cannot
load C extensions. The second keeps `ModuleNotFoundError`, so a package's
own fallback still runs.
Import failures hide frozen loader frames for ImportError and runs ending
in `_call_with_frames_removed` for other exceptions. Verbose mode keeps them.

Default UTF-8 conversion copies ASCII directly between string and bytes
storage. Text iteration slices complete lines out of the decoded buffer
for a live built-in reader. Split lines still use the full readline path.

The generated build stamp records the latest source revision, excluding
the stamp itself, and the Blood pin from `package.blood`. Archives retain
the recorded revision. `sys.version` and the capability report share this
stamp. `-VV` also prints the bpython package version. The 0.2.0 stamp identifies source
revision `327ce4878b05`.

The 0.2.0 probe supervisor sets the hash seed before initializing a VM.
Cold runs start the executable again. Warm runs fork after importlib bootstrap
and before the signal pump, site hooks or user code run. The parent stays
single-threaded. Only the child runs site, executes code and shuts down Python.
The JSONL worker takes a fresh fork for every code request. This isolates module
state and globals while retaining the existing test worker protocol separately.

Each child uses unlinked files for stdin, stdout and stderr. This lets a child
write both streams without waiting for a pipe reader. The supervisor uses
`wait4` for exit status and peak RSS and converts Darwin bytes to KiB.
Parity checks the reference interpreter's version, passes the same arguments
and stdin to each process, and compares raw stdout and its SHA-256 digest.
It classifies stderr separately so traceback paths can differ.

The diagnostic commands branch after runtime allocation and before the
Python bootstrap. They decode source with built-in codecs, parse the AST
and discard compiled code. Import checks inspect the statement arena and
filesystem without running Python finders, package initializers or site hooks.

On a module lookup failure, both the early loader and frozen importlib
check for native extension files. A missing `_ctypes` gets the same guidance
from both loaders even when no extension file exists. Both preserve the
exception type and module name so applications can still fall back when
an optional accelerator is absent.

The JSON buffer encoder handles exact lists, tuples and unsorted dictionaries.
It hands off before invoking user callbacks so a later fallback cannot repeat
`default`, `items` or a sequence subclass's iterator. Text stream snapshots
include a pending carriage return and any incomplete encoded character so
`seek(tell())` resumes at the same logical character after a split read.

Strings (`src/pyo/str*.blood`) use canonical 1-, 2-, or 4-byte code-point
arrays so indexing is `O(1)` and lone surrogates require no special
encoding. Interned strings are immortal and compare by address. Hot-path
I/O (`FileIO`, `BufferedReader`, `TextIOWrapper`), UTF-8/newline decoding,
`_json` encoding/scanning, `_sre` searching, and `str` search/`splitlines`
use SWAR word scans, direct `World.mem`-to-`World.mem` ASCII transfers,
and single-buffer encoding to minimize allocations and peak RSS.

For POSIX subprocess creation (`src/ffi/posix_ext_shim.c`), `bp_fork_exec`
uses a direct `posix_spawn()` fast path on macOS (`POSIX_SPAWN_CLOEXEC_DEFAULT`
+ `addchdir`/`addinherit_np`) with fallback to `fork()` + async-signal-safe
`proc_pidinfo(PROC_PIDLISTFDS)` fd closing on Darwin and `close_range(2)` /
`/proc/self/fd` (`SYS_getdents64`) on Linux, avoiding O(`RLIMIT_NOFILE`)
`close()` loops.
