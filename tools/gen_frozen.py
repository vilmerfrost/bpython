#!/usr/bin/env python3
"""Generate src/ffi/frozen_stdlib.c with precompiled marshaled bytecode
for hot standard library modules so cold startup needs zero parsing/compiling.

Each entry carries the exact source byte length and full 256-bit SHA-256
digest so `compile(bytes, <stdlib path>, "exec")` and on-disk edits to
bundled stdlib files never serve stale frozen bytecode.

Run with:
    python3 tools/gen_frozen.py [--bpython ./bpython]
    python3 tools/gen_frozen.py --check [--bpython ./bpython]
"""

import argparse
import hashlib
import json
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
STDLIB = ROOT / "stdlib"
OUT = ROOT / "src" / "ffi" / "frozen_stdlib.c"

FROZEN_MODULES = [
    # Core import bootstrap
    "importlib/_bootstrap.py",
    "importlib/_bootstrap_external.py",
    "zipimport.py",
    # Core startup & site
    "abc.py",
    "_collections_abc.py",
    "stat.py",
    "genericpath.py",
    "posixpath.py",
    "os.py",
    "io.py",
    "codecs.py",
    "_sitebuiltins.py",
    "site.py",
    "warnings.py",
    "linecache.py",
    "encodings/__init__.py",
    "encodings/aliases.py",
    "encodings/utf_8.py",
    "encodings/latin_1.py",
    "encodings/ascii.py",
    # Hot stdlib: json, re, collections, functools, enum, threading, traceback, pathlib
    "json/__init__.py",
    "json/decoder.py",
    "json/encoder.py",
    "json/scanner.py",
    "re/__init__.py",
    "re/_compiler.py",
    "re/_constants.py",
    "re/_parser.py",
    "re/_casefix.py",
    "enum.py",
    "functools.py",
    "types.py",
    "operator.py",
    "copyreg.py",
    "reprlib.py",
    "keyword.py",
    "collections/__init__.py",
    "threading.py",
    "traceback.py",
    "contextlib.py",
    "weakref.py",
    "_weakrefset.py",
    "pathlib.py",
    "fnmatch.py",
    # Round 2 frozen expansion: typing, dataclasses, argparse, logging, unittest, asyncio
    "typing.py",
    "dataclasses.py",
    "inspect.py",
    "token.py",
    "tokenize.py",
    "dis.py",
    "opcode.py",
    "ast.py",
    "copy.py",
    "argparse.py",
    "gettext.py",
    "textwrap.py",
    "shutil.py",
    "string.py",
    "logging/__init__.py",
    "unittest/__init__.py",
    "unittest/case.py",
    "unittest/loader.py",
    "unittest/main.py",
    "unittest/result.py",
    "unittest/runner.py",
    "unittest/signals.py",
    "unittest/suite.py",
    "unittest/util.py",
    "unittest/async_case.py",
    "difflib.py",
    "pprint.py",
    "asyncio/__init__.py",
    "asyncio/base_events.py",
    "asyncio/base_futures.py",
    "asyncio/base_subprocess.py",
    "asyncio/base_tasks.py",
    "asyncio/constants.py",
    "asyncio/coroutines.py",
    "asyncio/events.py",
    "asyncio/exceptions.py",
    "asyncio/format_helpers.py",
    "asyncio/futures.py",
    "asyncio/locks.py",
    "asyncio/log.py",
    "asyncio/mixins.py",
    "asyncio/proactor_events.py",
    "asyncio/protocols.py",
    "asyncio/queues.py",
    "asyncio/runners.py",
    "asyncio/selector_events.py",
    "asyncio/sslproto.py",
    "asyncio/staggered.py",
    "asyncio/streams.py",
    "asyncio/subprocess.py",
    "asyncio/taskgroups.py",
    "asyncio/tasks.py",
    "asyncio/threads.py",
    "asyncio/timeouts.py",
    "asyncio/transports.py",
    "asyncio/trsock.py",
    "asyncio/unix_events.py",
    "concurrent/__init__.py",
    "concurrent/futures/__init__.py",
    "concurrent/futures/_base.py",
    "concurrent/futures/thread.py",
    "selectors.py",
    "socket.py",
    "signal.py",
    "subprocess.py",
    "ssl.py",
    "queue.py",
    # Round 6 standalone -I core stdlib expansion:
    # sqlite3, xml, urllib, http, html, email, importlib, logging, collections,
    # unittest.mock, json.tool, compression, crypto, datetime, decimal, pickle, etc.
    "__future__.py",
    "_compat_pickle.py",
    "_compression.py",
    "_markupbase.py",
    "_osx_support.py",
    "_py_abc.py",
    "_pylong.py",
    "_strptime.py",
    "_threading_local.py",
    "base64.py",
    "bdb.py",
    "bisect.py",
    "bz2.py",
    "calendar.py",
    "cmd.py",
    "code.py",
    "codeop.py",
    "collections/abc.py",
    "colorsys.py",
    "compileall.py",
    "concurrent/futures/process.py",
    "configparser.py",
    "contextvars.py",
    "csv.py",
    "datetime.py",
    "decimal.py",
    "doctest.py",
    "filecmp.py",
    "fileinput.py",
    "fractions.py",
    "getopt.py",
    "getpass.py",
    "glob.py",
    "graphlib.py",
    "gzip.py",
    "hashlib.py",
    "heapq.py",
    "hmac.py",
    "ipaddress.py",
    "json/tool.py",
    "locale.py",
    "logging/config.py",
    "logging/handlers.py",
    "lzma.py",
    "mimetypes.py",
    "netrc.py",
    "ntpath.py",
    "numbers.py",
    "optparse.py",
    "pdb.py",
    "pickle.py",
    "pkgutil.py",
    "platform.py",
    "plistlib.py",
    "py_compile.py",
    "quopri.py",
    "random.py",
    "runpy.py",
    "sched.py",
    "secrets.py",
    "shelve.py",
    "shlex.py",
    "socketserver.py",
    "sqlite3/__init__.py",
    "sqlite3/__main__.py",
    "sqlite3/dbapi2.py",
    "sqlite3/dump.py",
    "statistics.py",
    "stringprep.py",
    "struct.py",
    "sysconfig.py",
    "tarfile.py",
    "tempfile.py",
    "timeit.py",
    "trace.py",
    "tracemalloc.py",
    "unittest/__main__.py",
    "unittest/mock.py",
    "uuid.py",
    "zipapp.py",
    # Common encodings
    "encodings/base64_codec.py",
    "encodings/bz2_codec.py",
    "encodings/charmap.py",
    "encodings/cp1252.py",
    "encodings/cp437.py",
    "encodings/hex_codec.py",
    "encodings/idna.py",
    "encodings/iso8859_1.py",
    "encodings/mbcs.py",
    "encodings/oem.py",
    "encodings/punycode.py",
    "encodings/quopri_codec.py",
    "encodings/raw_unicode_escape.py",
    "encodings/rot_13.py",
    "encodings/undefined.py",
    "encodings/unicode_escape.py",
    "encodings/utf_16.py",
    "encodings/utf_16_be.py",
    "encodings/utf_16_le.py",
    "encodings/utf_32.py",
    "encodings/utf_32_be.py",
    "encodings/utf_32_le.py",
    "encodings/utf_8_sig.py",
    "encodings/uu_codec.py",
    "encodings/zlib_codec.py",
]

# Core stdlib package trees embedded recursively (excluding test subtrees).
FROZEN_PACKAGES = [
    "email",
    "html",
    "http",
    "importlib",
    "tomllib",
    "urllib",
    "xml",
    "zipfile",
    "zoneinfo",
]


def collect_frozen_modules() -> list[str]:
    mods = set(FROZEN_MODULES)
    for pkg in FROZEN_PACKAGES:
        pkg_dir = STDLIB / pkg
        if not pkg_dir.is_dir():
            continue
        for p in sorted(pkg_dir.rglob("*.py")):
            rel = p.relative_to(STDLIB).as_posix()
            if "/test/" not in rel:
                mods.add(rel)
    return sorted(mods)


def compile_with_bpython(bpython_exe: Path, rel_paths: list[str]) -> dict[str, tuple[int, bytes, bytes]]:
    script = r"""
import json, marshal, sys, pathlib
root = pathlib.Path(sys.argv[1])
rels = json.loads(sys.argv[2])
out = {}
for rel in rels:
    p = root / rel
    raw = p.read_bytes()
    code = compile(raw, f"<frozen:{rel}>", "exec")
    data = marshal.dumps(code, 4)
    out[rel] = [len(raw), data.hex()]
sys.stdout.write(json.dumps(out))
"""
    env_arg = json.dumps(rel_paths)
    proc = subprocess.run(
        [str(bpython_exe), "-I", "-S", "-X", "frozen_modules=off", "-c", script, str(STDLIB), env_arg],
        capture_output=True,
        text=True,
        check=True,
    )
    parsed = json.loads(proc.stdout)
    res = {}
    for rel, (raw_len, hexdata) in parsed.items():
        raw = (STDLIB / rel).read_bytes()
        assert len(raw) == raw_len, f"size changed during compile for {rel}"
        sha = hashlib.sha256(raw).digest()
        data = bytes.fromhex(hexdata)
        res[rel] = (raw_len, sha, data)
    return res


def render_c(compiled: dict[str, tuple[int, bytes, bytes]]) -> tuple[str, int, int]:
    entries = []
    lines = [
        "/* Generated by tools/gen_frozen.py. Do not edit. */",
        "#include <stddef.h>",
        "#include <stdint.h>",
        "#include <string.h>",
        "",
        "typedef struct {",
        "    const char *rel_path;",
        "    uint32_t path_len;",
        "    uint32_t src_len;",
        "    uint8_t sha256[32];",
        "    const uint8_t *data;",
        "    uint32_t data_len;",
        "} bp_frozen_entry_t;",
        "",
    ]

    # Encode blobs as C string literals (1 AST node per module instead of 1 per byte)
    # so clang/gcc compile 7 MiB of frozen stdlib in < 0.2 s and < 100 MiB RSS.
    esc = [f"\\{b:03o}" for b in range(256)]
    for b in range(32, 127):
        ch = chr(b)
        if ch not in ("\\", '"', "?"):
            esc[b] = ch

    total_bytes = 0
    for idx, rel in enumerate(sorted(compiled.keys())):
        raw_len, sha, data = compiled[rel]
        data_len = len(data)
        total_bytes += data_len
        sym = f"bp_frozen_blob_{idx}"
        lines.append(f"static const uint8_t {sym}[{data_len + 1}] =")
        for off in range(0, data_len, 120):
            chunk = data[off : off + 120]
            lines.append('    "' + "".join(esc[b] for b in chunk) + '"')
        lines.append(";")
        entries.append((rel, len(rel), raw_len, sha, sym, data_len))

    lines.append("")
    lines.append(f"static const bp_frozen_entry_t bp_frozen_table[{len(entries)}] = {{")
    for rel, plen, raw_len, sha, sym, data_len in entries:
        sha_hex = ",".join(f"0x{b:02x}" for b in sha)
        lines.append(f'    {{"{rel}", {plen}u, {raw_len}u, {{{sha_hex}}}, {sym}, {data_len}u}},')
    lines.append("};")
    lines.append(f"static const size_t bp_frozen_count = {len(entries)}u;")
    lines.append("")
    lines.append(r"""/* Minimal standalone SHA-256 for verifying frozen stdlib source bytes. */
static uint32_t bp_fz_rotr(uint32_t x, unsigned n) {
    return (x >> n) | (x << (32u - n));
}

static void bp_fz_sha256_block(uint32_t h[8], const uint8_t b[64]) {
    static const uint32_t k[64] = {
        0x428a2f98u,0x71374491u,0xb5c0fbcfu,0xe9b5dba5u,0x3956c25bu,0x59f111f1u,0x923f82a4u,0xab1c5ed5u,
        0xd807aa98u,0x12835b01u,0x243185beu,0x550c7dc3u,0x72be5d74u,0x80deb1feu,0x9bdc06a7u,0xc19bf174u,
        0xe49b69c1u,0xefbe4786u,0x0fc19dc6u,0x240ca1ccu,0x2de92c6fu,0x4a7484aau,0x5cb0a9dcu,0x76f988dau,
        0x983e5152u,0xa831c66du,0xb00327c8u,0xbf597fc7u,0xc6e00bf3u,0xd5a79147u,0x06ca6351u,0x14292967u,
        0x27b70a85u,0x2e1b2138u,0x4d2c6dfcu,0x53380d13u,0x650a7354u,0x766a0abbu,0x81c2c92eu,0x92722c85u,
        0xa2bfe8a1u,0xa81a664bu,0xc24b8b70u,0xc76c51a3u,0xd192e819u,0xd6990624u,0xf40e3585u,0x106aa070u,
        0x19a4c116u,0x1e376c08u,0x2748774cu,0x34b0bcb5u,0x391c0cb3u,0x4ed8aa4au,0x5b9cca4fu,0x682e6ff3u,
        0x748f82eeu,0x78a5636fu,0x84c87814u,0x8cc70208u,0x90befffaU,0xa4506cebu,0xbef9a3f7u,0xc67178f2u
    };
    uint32_t w[64];
    for (unsigned i = 0; i < 16; i++) {
        w[i] = ((uint32_t)b[i*4] << 24) | ((uint32_t)b[i*4+1] << 16)
             | ((uint32_t)b[i*4+2] << 8) | (uint32_t)b[i*4+3];
    }
    for (unsigned i = 16; i < 64; i++) {
        uint32_t s0 = bp_fz_rotr(w[i-15], 7) ^ bp_fz_rotr(w[i-15], 18) ^ (w[i-15] >> 3);
        uint32_t s1 = bp_fz_rotr(w[i-2], 17) ^ bp_fz_rotr(w[i-2], 19) ^ (w[i-2] >> 10);
        w[i] = w[i-16] + s0 + w[i-7] + s1;
    }
    uint32_t a=h[0], bv=h[1], c=h[2], d=h[3], e=h[4], f=h[5], g=h[6], hv=h[7];
    for (unsigned i = 0; i < 64; i++) {
        uint32_t S1 = bp_fz_rotr(e, 6) ^ bp_fz_rotr(e, 11) ^ bp_fz_rotr(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = hv + S1 + ch + k[i] + w[i];
        uint32_t S0 = bp_fz_rotr(a, 2) ^ bp_fz_rotr(a, 13) ^ bp_fz_rotr(a, 22);
        uint32_t maj = (a & bv) ^ (a & c) ^ (bv & c);
        uint32_t t2 = S0 + maj;
        hv = g; g = f; f = e; e = d + t1;
        d = c; c = bv; bv = a; a = t1 + t2;
    }
    h[0]+=a; h[1]+=bv; h[2]+=c; h[3]+=d; h[4]+=e; h[5]+=f; h[6]+=g; h[7]+=hv;
}

static void bp_fz_sha256(const uint8_t *data, size_t len, uint8_t out[32]) {
    uint32_t h[8] = {
        0x6a09e667u,0xbb67ae85u,0x3c6ef372u,0xa54ff53au,
        0x510e527fu,0x9b05688cu,0x1f83d9abu,0x5be0cd19u
    };
    size_t i = 0;
    while (i + 64 <= len) {
        bp_fz_sha256_block(h, data + i);
        i += 64;
    }
    uint8_t tail[128];
    memset(tail, 0, sizeof(tail));
    size_t rem = len - i;
    if (rem > 0) memcpy(tail, data + i, rem);
    tail[rem] = 0x80u;
    size_t pad_len = (rem + 9 <= 64) ? 64u : 128u;
    uint64_t bits = (uint64_t)len * 8u;
    for (unsigned j = 0; j < 8; j++) {
        tail[pad_len - 1u - j] = (uint8_t)((bits >> (j * 8u)) & 0xFFu);
    }
    bp_fz_sha256_block(h, tail);
    if (pad_len == 128u) bp_fz_sha256_block(h, tail + 64);
    for (unsigned j = 0; j < 8; j++) {
        out[j*4]   = (uint8_t)(h[j] >> 24);
        out[j*4+1] = (uint8_t)(h[j] >> 16);
        out[j*4+2] = (uint8_t)(h[j] >> 8);
        out[j*4+3] = (uint8_t)(h[j]);
    }
}

static const bp_frozen_entry_t *bp_frozen_find(const uint8_t *name, uint64_t len) {
    size_t lo = 0, hi = bp_frozen_count;
    while (lo < hi) {
        size_t mid = lo + ((hi - lo) >> 1);
        const bp_frozen_entry_t *e = &bp_frozen_table[mid];
        size_t min_len = len < e->path_len ? (size_t)len : (size_t)e->path_len;
        int cmp = memcmp(name, e->rel_path, min_len);
        if (cmp == 0) {
            if (len == e->path_len) return e;
            cmp = (len < e->path_len) ? -1 : 1;
        }
        if (cmp < 0) hi = mid;
        else lo = mid + 1;
    }
    return NULL;
}

int64_t bp_frozen_len(const uint8_t *name, uint64_t len, uint64_t expect_src_len) {
    const bp_frozen_entry_t *e = bp_frozen_find(name, len);
    if (!e) return -1;
    if (expect_src_len != 0 && (uint64_t)e->src_len != expect_src_len) return -1;
    return (int64_t)e->data_len;
}

int64_t bp_frozen_len_checked(const uint8_t *name, uint64_t len,
                              const uint8_t *raw, uint64_t raw_len) {
    const bp_frozen_entry_t *e = bp_frozen_find(name, len);
    if (!e) return -1;
    if ((uint64_t)e->src_len != raw_len) return -1;
    uint8_t digest[32];
    bp_fz_sha256(raw, (size_t)raw_len, digest);
    if (memcmp(digest, e->sha256, 32) != 0) return -1;
    return (int64_t)e->data_len;
}

int64_t bp_frozen_copy(const uint8_t *name, uint64_t len, uint8_t *out, uint64_t cap) {
    const bp_frozen_entry_t *e = bp_frozen_find(name, len);
    if (!e || cap < (uint64_t)e->data_len) return -1;
    memcpy(out, e->data, e->data_len);
    return (int64_t)e->data_len;
}
""")
    return "\n".join(lines), len(entries), total_bytes


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bpython", default=str(ROOT / "bpython"))
    ap.add_argument("--check", action="store_true",
                    help="Verify src/ffi/frozen_stdlib.c is up to date without modifying it")
    args = ap.parse_args()
    bpython_exe = Path(args.bpython)
    if not bpython_exe.is_file():
        sys.exit(f"gen_frozen.py: missing bpython binary at {bpython_exe}")

    unique_mods = collect_frozen_modules()
    compiled = compile_with_bpython(bpython_exe, unique_mods)
    rendered, count, total_bytes = render_c(compiled)
    if args.check:
        if not OUT.is_file():
            sys.exit(f"gen_frozen.py --check: {OUT} does not exist")
        existing = OUT.read_text(encoding="utf-8")
        if existing != rendered:
            sys.exit(f"gen_frozen.py --check: {OUT} is out of date; re-run tools/gen_frozen.py")
        print(f"gen_frozen.py --check: OK ({count} modules, {total_bytes / 1024:.1f} KiB)")
        return
    OUT.write_text(rendered, encoding="utf-8")
    print(f"wrote {OUT} ({count} modules, {total_bytes / 1024:.1f} KiB)")


if __name__ == "__main__":
    main()
