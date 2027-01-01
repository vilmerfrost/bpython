#!/usr/bin/env python3
"""Generate src/modules/cjk_pack.blood from CPython 3.12's CJK codecs.

    python3.12 tools/gen_cjk.py           # write the pack
    python3.12 tools/gen_cjk.py --check   # exit 1 if out of date

The pack is one trie for all codecs. A node is a line of 32 entries with three
characters each, 6 bits a character from "0". A key takes four steps of 5 bits.
Equal nodes are stored once, and node 0 is empty, so a missing key gives 0.
"""

import os
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "src", "modules", "cjk_pack.blood")


def extract_2byte_codec(name, b1_range, b2_ranges):
    """Return (dec_pairs, enc_pairs) for a 2-byte multibyte codec.
    dec_pairs: sorted [(code_u16, uni_u32)]
    enc_pairs: sorted [(uni_u32, code_u16)] (round-trip canonical encode)
    """
    dec = {}
    for b1 in b1_range:
        for lo, hi in b2_ranges:
            for b2 in range(lo, hi + 1):
                try:
                    s = bytes([b1, b2]).decode(name)
                except UnicodeDecodeError:
                    continue
                if len(s) == 1:
                    dec[(b1 << 8) | b2] = ord(s)
    # Canonical encode map directly from codec.encode
    enc = {}
    for u in range(0x80, 0x110000):
        if 0xD800 <= u <= 0xDFFF:
            continue
        try:
            raw = chr(u).encode(name)
        except UnicodeEncodeError:
            continue
        if len(raw) == 2:
            enc[u] = (raw[0] << 8) | raw[1]
    return sorted(dec.items()), sorted(enc.items())


def extract_euc_plane(name, prefix_bytes):
    """Extract 94x94 plane (0xA1..0xFE x 0xA1..0xFE) keyed by 7-bit ku/ten
    `(b1 & 0x7F) << 8 | (b2 & 0x7F)`. Returns (dec1, dec2_pairs, enc1)."""
    dec1 = {}
    dec2 = []
    for b1 in range(0xA1, 0xFF):
        for b2 in range(0xA1, 0xFF):
            raw = prefix_bytes + bytes([b1, b2])
            try:
                s = raw.decode(name)
            except UnicodeDecodeError:
                continue
            key = ((b1 & 0x7F) << 8) | (b2 & 0x7F)
            if len(s) == 1:
                dec1[key] = ord(s)
            elif len(s) == 2:
                dec2.append((key, ord(s[0]), ord(s[1])))
    return sorted(dec1.items()), sorted(dec2)


def extract_gb18030_ranges():
    """Extract BMP 4-byte linear ranges (u_start, u_end, lin_start)."""
    def lin(b):
        return (((b[0] - 0x81) * 10 + (b[1] - 0x30)) * 126 + (b[2] - 0x81)) * 10 + (b[3] - 0x30)

    ranges = []
    prev_u = None
    prev_l = None
    for u in range(0x80, 0x10000):
        if 0xD800 <= u <= 0xDFFF:
            continue
        b = chr(u).encode("gb18030")
        if len(b) == 4:
            lv = lin(b)
            if prev_u is not None and u == prev_u + 1 and lv == prev_l + 1:
                ranges[-1] = (ranges[-1][0], u, ranges[-1][2])
            else:
                ranges.append((u, u, lv))
            prev_u, prev_l = u, lv
    return ranges


class Trie:
    """The node pool that every table shares."""

    def __init__(self):
        self.nodes = {(0,) * 32: 0}

    def add(self, pairs):
        """Store `pairs` (key, value) and return the number of the root."""
        level = dict(pairs)
        for key, value in level.items():
            assert 0 <= key < 1 << 20 and 0 < value < 1 << 18, (key, value)
        for _ in range(4):
            groups = {}
            for key, value in level.items():
                groups.setdefault(key >> 5, [0] * 32)[key & 31] = value
            level = {key: self.nodes.setdefault(tuple(node), len(self.nodes))
                     for key, node in groups.items()}
        assert list(level) == [0] and len(self.nodes) < 1 << 18
        return level[0]

    def text(self):
        return "\n".join(
            "".join(chr(48 + (v >> 12)) + chr(48 + (v >> 6 & 63)) + chr(48 + (v & 63))
                    for v in node)
            for node in self.nodes)


def extract_enc(name, prefix, lead_skip=None):
    """Encodings of `name` that are `prefix` and two bytes, by code point."""
    out = []
    for u in range(0x80, 0x30000):
        if 0xD800 <= u <= 0xDFFF:
            continue
        try:
            r = chr(u).encode(name)
        except UnicodeEncodeError:
            continue
        if len(r) == len(prefix) + 2 and r.startswith(prefix) and r[0] != lead_skip:
            out.append((u, (r[-2] << 8) | r[-1]))
    return out


def high(pairs):
    """Move 7-bit row and cell keys to 0x8080, where the EUC codecs have them."""
    return [(key | 0x8080, value) for key, value in pairs]


def collect():
    """Return (tables, gb18030 ranges, JIS X 0213 pairs, ISO-8859-7 half)."""
    tables = []

    def both(tag, dec, enc):
        tables.append((tag + "_DEC", dec))
        tables.append((tag + "_ENC", enc))

    def euc(tag, name, prefix=b"", lead_skip=None):
        dec, pairs = extract_euc_plane(name, prefix)
        both(tag, high(dec), extract_enc(name, prefix, lead_skip))
        return pairs

    low = (0x40, 0x7E)
    euc("GB2312", "gb2312")
    gbk = extract_2byte_codec("gbk", range(0x81, 0xFF), [low, (0x80, 0xFE)])
    both("GBK", *gbk)
    # GB18030 answers with its own two-byte code, then with the GBK one.
    gb18 = extract_2byte_codec("gb18030", range(0x81, 0xFF), [low, (0x80, 0xFE)])
    both("GB18030", *[sorted({**dict(a), **dict(b)}.items()) for a, b in zip(gbk, gb18)])
    euc("JIS0208", "euc_jp", lead_skip=0x8E)
    euc("JIS0212", "euc_jp", b"\x8f")
    both("CP932", *extract_2byte_codec(
        "cp932", list(range(0x81, 0xA0)) + list(range(0xE0, 0xFD)), [low, (0x80, 0xFC)]))
    pairs = euc("JIS2004_1", "euc_jis_2004", lead_skip=0x8E)
    euc("JIS2004_2", "euc_jis_2004", b"\x8f")
    euc("JIS2000_1", "euc_jisx0213", lead_skip=0x8E)
    euc("JIS2000_2", "euc_jisx0213", b"\x8f")
    euc("KSX1001", "euc_kr")
    both("CP949", *extract_2byte_codec(
        "cp949", range(0x81, 0xFF), [(0x41, 0x5A), (0x61, 0x7A), (0x81, 0xFE)]))
    both("JOHAB", *extract_2byte_codec(
        "johab", range(0x84, 0xFA), [(0x31, 0x7E), (0x81, 0xFE)]))
    both("BIG5", *extract_2byte_codec("big5", range(0xA1, 0xFA), [low, (0xA1, 0xFE)]))
    both("CP950", *extract_2byte_codec("cp950", range(0x81, 0xFF), [low, (0xA1, 0xFE)]))
    both("HKSCS", *extract_2byte_codec("big5hkscs", range(0x81, 0xFF), [low, (0xA1, 0xFE)]))

    greek = []
    for b in range(0xA0, 0x100):
        try:
            greek.append(ord(bytes([b]).decode("iso8859_7")))
        except UnicodeDecodeError:
            greek.append(0)
    return tables, extract_gb18030_ranges(), pairs, greek


def array(name, values):
    out = [f"pub const {name}: [u32; {len(values)}] = ["]
    out += ["    " + ", ".join(map(str, values[i:i + 9])) + ","
            for i in range(0, len(values), 9)]
    return out + ["]", ""]


def build_pack():
    tables, ranges, pairs, greek = collect()
    trie = Trie()
    lines = [
        "// Generated by tools/gen_cjk.py from CPython 3.12. Do not edit.",
        "namespace bpython",
        "",
        "// Trie roots. DEC maps a two-byte code to a code point, ENC back. Codes of",
        "// the 94x94 sets have both high bits set.",
    ]
    lines += [f"pub const CJK_{tag}: u64 = {trie.add(table)}" for tag, table in tables]
    lines += ["", "/// GB18030 four-byte ranges: first and last code point, first linear code."]
    lines += array("CJK_GB18030_RANGES", [x for row in ranges for x in row])
    lines += ["/// JIS X 0213 codes that stand for two code points: code, first, second."]
    lines += array("CJK_JIS0213_PAIRS",
                   [x for k, u1, u2 in pairs for x in (k | 0x8080, u1, u2)])
    lines += ["/// ISO-8859-7 from 0xA0, 0 where nothing is assigned."]
    lines += array("CJK_ISO8859_7", greek)
    lines += ["/// The trie nodes, 97 bytes each with the line end."]
    lines += ['pub const CJK_TRIE: str = r#"' + trie.text() + '"#', ""]
    return "\n".join(lines)


def main():
    check = "--check" in sys.argv[1:]
    content = build_pack()
    if check:
        if not os.path.exists(OUT):
            print(f"gen_cjk.py: missing {OUT}", file=sys.stderr)
            sys.exit(1)
        with open(OUT, "r", encoding="utf-8") as f:
            cur = f.read()
        if cur != content:
            print(f"gen_cjk.py: {OUT} is out of date", file=sys.stderr)
            sys.exit(1)
        print("gen_cjk.py: ok")
        return
    with open(OUT, "w", encoding="utf-8") as f:
        f.write(content)
    print(f"gen_cjk.py: wrote {OUT} ({len(content)} bytes)")


if __name__ == "__main__":
    main()
