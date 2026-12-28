"""End-to-end verification suite for Stage 8A Native Blood Shared-Library
Extensions (`bext` v1 ABI: `bext_fastjson` + `bext_crypto`).

Run under bpython:
    ./bpython tests/test_bext.py
"""

import _bext
import _imp
import base64
import hashlib
import hmac
import json
import os
import sys
import threading

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
EXT_DIR = os.path.join(REPO_ROOT, "ext")
if EXT_DIR not in sys.path:
    sys.path.insert(0, EXT_DIR)


def test_suffix_and_import_hooks():
    suf = _bext.suffix()
    expected = ".bext.dylib" if sys.platform == "darwin" else ".bext.so"
    assert suf == expected, f"unexpected suffix {suf!r} != {expected!r}"
    assert _bext.ABI_VERSION == 1
    assert _bext.SUFFIX == expected
    assert expected in _imp.extension_suffixes()


def test_dual_simultaneous_import():
    import bext_fastjson
    import bext_crypto

    assert bext_fastjson.__bext_abi__ == 1
    assert bext_fastjson.__bext_version__ == "0.1.0"
    assert bext_fastjson.__file__.endswith(_bext.suffix())
    assert bext_crypto.__bext_abi__ == 1
    assert bext_crypto.__bext_version__ == "0.1.0"
    assert bext_crypto.__file__.endswith(_bext.suffix())

    loaded = _bext.loaded()
    names = {entry["name"] for entry in loaded}
    assert "bext_fastjson" in names, f"missing bext_fastjson in {loaded}"
    assert "bext_crypto" in names, f"missing bext_crypto in {loaded}"

    # Explicit _bext.load with custom module alias reuses cached handle cleanly.
    alias = _bext.load(bext_fastjson.__file__, name="bext_fastjson_alias")
    assert sys.modules["bext_fastjson_alias"] is alias
    assert alias.minify(b' { "a" : 1 } ') == b'{"a":1}'


def test_fastjson_operations_and_large_payload():
    import bext_fastjson

    sample = b'  { "hello" : "world", "nums" : [ 1, 2, -3, 4.5 ], "ok" : true, "nil" : null }  '
    minified = bext_fastjson.minify(sample)
    assert minified == b'{"hello":"world","nums":[1,2,-3,4.5],"ok":true,"nil":null}'

    validated = bext_fastjson.validate(sample)
    assert validated == minified

    rt = bext_fastjson.parse_roundtrip(sample)
    assert json.loads(rt.decode("utf-8")) == json.loads(sample.decode("utf-8"))

    # extract_field returns native Python values
    doc_str = '{"user":"alice","age":42,"active":true,"score":9.5,"tags":["x","y"],"meta":{"k":"v"},"none":null}'
    assert bext_fastjson.extract_field(doc_str, "user") == "alice"
    assert bext_fastjson.extract_field(doc_str, "age") == 42
    assert bext_fastjson.extract_field(doc_str, "active") is True
    assert bext_fastjson.extract_field(doc_str, "score") == 9.5
    assert bext_fastjson.extract_field(doc_str, "tags") == ["x", "y"]
    assert bext_fastjson.extract_field(doc_str, "meta") == {"k": "v"}
    assert bext_fastjson.extract_field(doc_str, "none") is None

    # Invalid JSON raises ValueError
    try:
        bext_fastjson.validate(b'{"broken": [1, 2, }')
        raise AssertionError("expected ValueError on invalid JSON")
    except ValueError:
        pass

    # Missing key raises KeyError
    try:
        bext_fastjson.extract_field('{"a": 1}', "missing")
        raise AssertionError("expected KeyError on missing key")
    except KeyError:
        pass

    # > 64 KB payload exercising host auto-growing output buffer
    records = [
        {"id": i, "name": f"record_{i:05d}", "values": [i, i * 2, i * 3], "ok": (i % 2 == 0)}
        for i in range(1200)
    ]
    pretty_blob = json.dumps({"count": len(records), "items": records}, indent=2).encode("utf-8")
    assert len(pretty_blob) > 100_000, f"expected >100KB blob, got {len(pretty_blob)}"

    compact_blob = bext_fastjson.minify(pretty_blob)
    assert len(compact_blob) > 65_536
    assert len(compact_blob) < len(pretty_blob)
    assert json.loads(compact_blob.decode("utf-8")) == {"count": len(records), "items": records}

    rt_blob = bext_fastjson.parse_roundtrip(pretty_blob)
    assert len(rt_blob) > 65_536
    assert json.loads(rt_blob.decode("utf-8")) == {"count": len(records), "items": records}

    extracted_count = bext_fastjson.extract_field(pretty_blob, "count")
    assert extracted_count == 1200


def test_crypto_fernet_hashes_and_rfc_vectors():
    import bext_crypto

    # Key generation (44-byte URL-safe Base64 -> 32 raw bytes, unique)
    k1 = bext_crypto.generate_key()
    k2 = bext_crypto.generate_key()
    assert isinstance(k1, bytes) and len(k1) == 44
    assert len(base64.urlsafe_b64decode(k1)) == 32
    assert k1 != k2

    # Encrypt / decrypt roundtrip: empty, UTF-8, arbitrary non-UTF-8 binary, >64 KB
    for pt in [b"", b"hello blood native extension!", bytes(range(256)), os.urandom(70_000)]:
        tok = bext_crypto.encrypt(k1, pt)
        assert isinstance(tok, bytes)
        dec = bext_crypto.decrypt(k1, tok)
        assert dec == pt, f"roundtrip mismatch for len={len(pt)}"

    # Wrong key fails cleanly
    tok = bext_crypto.encrypt(k1, b"secret-payload")
    try:
        bext_crypto.decrypt(k2, tok)
        raise AssertionError("expected ValueError for wrong key")
    except ValueError as exc:
        assert "InvalidToken" in str(exc)

    # Tamper detection: corrupt a byte in decoded token and re-encode
    raw_tok = bytearray(base64.urlsafe_b64decode(tok))
    raw_tok[30] ^= 0x01
    tampered = base64.urlsafe_b64encode(bytes(raw_tok))
    try:
        bext_crypto.decrypt(k1, tampered)
        raise AssertionError("expected ValueError for tampered token")
    except ValueError as exc:
        assert "InvalidToken" in str(exc)

    # TTL enforcement via encrypt_at_time / decrypt_at_time
    ts = 1_700_000_000
    tok_t = bext_crypto.encrypt_at_time(k1, b"ttl-check", ts)
    assert bext_crypto.decrypt_at_time(k1, tok_t, 60, ts + 30) == b"ttl-check"
    try:
        bext_crypto.decrypt_at_time(k1, tok_t, 60, ts + 61)
        raise AssertionError("expected ValueError for expired token")
    except ValueError as exc:
        assert "InvalidToken" in str(exc)

    # Official Fernet Spec v0x80 test vector (byte-for-byte compatible with
    # cryptography.fernet.Fernet)
    spec_key = b"cw_0x689RpI-jtRR7oE8h_eQsKImvJapLeSbXpwF4e4="
    spec_ts = 499162800
    spec_iv = bytes(range(16))
    spec_plain = b"hello"
    spec_expected = (
        b"gAAAAAAdwJ6wAAECAwQFBgcICQoLDA0ODy021cpGVWKZ_eEwCGM4BLLF_5CV9dOPmrhuVUPgJobwOz7JcbmrR64jVmpU4IwqDA=="
    )
    spec_got = bext_crypto.encrypt_at_time(spec_key, spec_plain, spec_ts, spec_iv)
    assert spec_got == spec_expected, f"Fernet spec mismatch: {spec_got!r} != {spec_expected!r}"
    assert bext_crypto.decrypt_at_time(spec_key, spec_expected, 60, spec_ts + 1) == spec_plain

    # Cross-check SHA-256 and HMAC-SHA256 against Python stdlib hashlib & hmac
    for msg in [b"", b"abc", b"The quick brown fox jumps over the lazy dog", bytes(range(256))]:
        assert bext_crypto.sha256_hex(msg) == hashlib.sha256(msg).hexdigest()
        assert bext_crypto.sha256_raw(msg) == hashlib.sha256(msg).digest()
        assert bext_crypto.hmac_sha256_hex(b"super-secret-key", msg) == hmac.new(
            b"super-secret-key", msg, "sha256"
        ).hexdigest()

    # RFC 4231 Test Case 2
    assert bext_crypto.hmac_sha256_hex(b"Jefe", b"what do ya want for nothing?") == (
        "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843"
    )


def test_trap_safety_without_crash():
    import bext_fastjson
    import bext_crypto

    for attempt in range(2):
        try:
            bext_fastjson.trigger_trap()
            raise AssertionError("expected RuntimeError on Blood extension trap")
        except RuntimeError as exc:
            msg = str(exc)
            assert "trap" in msg.lower() or "assertion_failed" in msg.lower(), (
                f"unexpected trap error message: {msg!r}"
            )

        # Immediately verify both extensions still work cleanly after trap!
        assert bext_fastjson.minify(b' { "alive" : true } ') == b'{"alive":true}'
        k = bext_crypto.generate_key()
        tok = bext_crypto.encrypt(k, b"still-alive")
        assert bext_crypto.decrypt(k, tok) == b"still-alive"


def test_multithreaded_calls():
    import bext_fastjson
    import bext_crypto

    key = bext_crypto.generate_key()
    errors = []

    def worker(tid):
        try:
            for i in range(40):
                raw = f'  {{ "tid": {tid}, "iter": {i} }}  '.encode("utf-8")
                out = bext_fastjson.minify(raw)
                assert out == f'{{"tid":{tid},"iter":{i}}}'.encode("utf-8")
                pt = f"thread-{tid}-msg-{i}".encode("utf-8")
                tok = bext_crypto.encrypt(key, pt)
                assert bext_crypto.decrypt(key, tok) == pt
        except BaseException as exc:
            errors.append(exc)

    threads = [threading.Thread(target=worker, args=(t,)) for t in range(4)]
    for th in threads:
        th.start()
    for th in threads:
        th.join()
    assert not errors, f"thread errors: {errors}"


def main():
    test_suffix_and_import_hooks()
    test_dual_simultaneous_import()
    test_fastjson_operations_and_large_payload()
    test_crypto_fernet_hashes_and_rfc_vectors()
    test_trap_safety_without_crash()
    test_multithreaded_calls()
    print("test_bext: ALL 6 TEST GROUPS PASSED")


if __name__ == "__main__":
    main()
