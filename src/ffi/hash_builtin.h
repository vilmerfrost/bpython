/*
 * Built-in MD5, SHA-1, SHA-2, SHA-3 and SHAKE for hosts without libcrypto.
 *
 * `random`, `tempfile` and `uuid` need these digests, so they must work on a
 * clean machine. CPython bundles its own copies for the same reason. When
 * libcrypto is present, hashlib_shim.c uses it instead: it is faster.
 *
 * Algorithm ids match HALGO_* in src/modules/hashlib_core.blood.
 */
#ifndef BP_HASH_BUILTIN_H
#define BP_HASH_BUILTIN_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define BP_HB_SHAKE_256 11 /* the last id handled here; MD5 is 0 */

typedef struct {
    int32_t algo;
    uint32_t block;  /* bytes per block, or the sponge rate */
    uint32_t digest; /* digest size, 0 for SHAKE */
    uint32_t fill;   /* bytes waiting in buf */
    uint64_t total;  /* message bytes so far */
    union {
        uint32_t w32[8];
        uint64_t w64[25];
    } s;
    uint8_t buf[168];
} bp_hb_ctx;

static uint32_t hb_rol32(uint32_t x, unsigned n) { return (x << n) | (x >> (32 - n)); }
static uint32_t hb_ror32(uint32_t x, unsigned n) { return (x >> n) | (x << (32 - n)); }
static uint64_t hb_ror64(uint64_t x, unsigned n) { return (x >> n) | (x << (64 - n)); }

static uint32_t hb_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint32_t hb_le32(const uint8_t *p) {
    return ((uint32_t)p[3] << 24) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[1] << 8) | (uint32_t)p[0];
}

static void hb_md5(uint32_t *h, const uint8_t *p) {
    static const uint32_t k[64] = {
        0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a,
        0xa8304613, 0xfd469501, 0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be,
        0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821, 0xf61e2562, 0xc040b340,
        0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
        0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8,
        0x676f02d9, 0x8d2a4c8a, 0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c,
        0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70, 0x289b7ec6, 0xeaa127fa,
        0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
        0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92,
        0xffeff47d, 0x85845dd1, 0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1,
        0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391};
    static const uint8_t r[4][4] = {
        {7, 12, 17, 22}, {5, 9, 14, 20}, {4, 11, 16, 23}, {6, 10, 15, 21}};
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
    for (unsigned i = 0; i < 64; i++) {
        uint32_t f;
        unsigned g;
        if (i < 16)      { f = (b & c) | (~b & d); g = i; }
        else if (i < 32) { f = (d & b) | (~d & c); g = (5 * i + 1) & 15; }
        else if (i < 48) { f = b ^ c ^ d;          g = (3 * i + 5) & 15; }
        else             { f = c ^ (b | ~d);       g = (7 * i) & 15; }
        f += a + k[i] + hb_le32(p + 4 * g);
        a = d; d = c; c = b;
        b += hb_rol32(f, r[i / 16][i & 3]);
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d;
}

static void hb_sha1(uint32_t *h, const uint8_t *p) {
    uint32_t w[80];
    for (unsigned i = 0; i < 16; i++) w[i] = hb_be32(p + 4 * i);
    for (unsigned i = 16; i < 80; i++)
        w[i] = hb_rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    for (unsigned i = 0; i < 80; i++) {
        uint32_t f, k;
        if (i < 20)      { f = (b & c) | (~b & d);          k = 0x5a827999; }
        else if (i < 40) { f = b ^ c ^ d;                   k = 0x6ed9eba1; }
        else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8f1bbcdc; }
        else             { f = b ^ c ^ d;                   k = 0xca62c1d6; }
        uint32_t t = hb_rol32(a, 5) + f + e + k + w[i];
        e = d; d = c; c = hb_rol32(b, 30); b = a; a = t;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
}

/* SHA-256 uses the high 32 bits of the first 64 SHA-512 constants. */
static const uint64_t hb_k512[80] = {
    0x428a2f98d728ae22, 0x7137449123ef65cd, 0xb5c0fbcfec4d3b2f, 0xe9b5dba58189dbbc,
    0x3956c25bf348b538, 0x59f111f1b605d019, 0x923f82a4af194f9b, 0xab1c5ed5da6d8118,
    0xd807aa98a3030242, 0x12835b0145706fbe, 0x243185be4ee4b28c, 0x550c7dc3d5ffb4e2,
    0x72be5d74f27b896f, 0x80deb1fe3b1696b1, 0x9bdc06a725c71235, 0xc19bf174cf692694,
    0xe49b69c19ef14ad2, 0xefbe4786384f25e3, 0x0fc19dc68b8cd5b5, 0x240ca1cc77ac9c65,
    0x2de92c6f592b0275, 0x4a7484aa6ea6e483, 0x5cb0a9dcbd41fbd4, 0x76f988da831153b5,
    0x983e5152ee66dfab, 0xa831c66d2db43210, 0xb00327c898fb213f, 0xbf597fc7beef0ee4,
    0xc6e00bf33da88fc2, 0xd5a79147930aa725, 0x06ca6351e003826f, 0x142929670a0e6e70,
    0x27b70a8546d22ffc, 0x2e1b21385c26c926, 0x4d2c6dfc5ac42aed, 0x53380d139d95b3df,
    0x650a73548baf63de, 0x766a0abb3c77b2a8, 0x81c2c92e47edaee6, 0x92722c851482353b,
    0xa2bfe8a14cf10364, 0xa81a664bbc423001, 0xc24b8b70d0f89791, 0xc76c51a30654be30,
    0xd192e819d6ef5218, 0xd69906245565a910, 0xf40e35855771202a, 0x106aa07032bbd1b8,
    0x19a4c116b8d2d0c8, 0x1e376c085141ab53, 0x2748774cdf8eeb99, 0x34b0bcb5e19b48a8,
    0x391c0cb3c5c95a63, 0x4ed8aa4ae3418acb, 0x5b9cca4f7763e373, 0x682e6ff3d6b2b8a3,
    0x748f82ee5defb2fc, 0x78a5636f43172f60, 0x84c87814a1f0ab72, 0x8cc702081a6439ec,
    0x90befffa23631e28, 0xa4506cebde82bde9, 0xbef9a3f7b2c67915, 0xc67178f2e372532b,
    0xca273eceea26619c, 0xd186b8c721c0c207, 0xeada7dd6cde0eb1e, 0xf57d4f7fee6ed178,
    0x06f067aa72176fba, 0x0a637dc5a2c898a6, 0x113f9804bef90dae, 0x1b710b35131c471b,
    0x28db77f523047d84, 0x32caab7b40c72493, 0x3c9ebe0a15c9bebc, 0x431d67c49c100d4c,
    0x4cc5d4becb3e42b6, 0x597f299cfc657e2a, 0x5fcb6fab3ad6faec, 0x6c44198c4a475817};

static void hb_sha256(uint32_t *h, const uint8_t *p) {
    uint32_t w[64], v[8];
    for (unsigned i = 0; i < 16; i++) w[i] = hb_be32(p + 4 * i);
    for (unsigned i = 16; i < 64; i++) {
        uint32_t x = w[i - 15], y = w[i - 2];
        w[i] = w[i - 16] + w[i - 7] +
               (hb_ror32(x, 7) ^ hb_ror32(x, 18) ^ (x >> 3)) +
               (hb_ror32(y, 17) ^ hb_ror32(y, 19) ^ (y >> 10));
    }
    memcpy(v, h, sizeof(v));
    for (unsigned i = 0; i < 64; i++) {
        uint32_t a = v[0], e = v[4];
        uint32_t t1 = v[7] + (hb_ror32(e, 6) ^ hb_ror32(e, 11) ^ hb_ror32(e, 25)) +
                      ((e & v[5]) ^ (~e & v[6])) + (uint32_t)(hb_k512[i] >> 32) + w[i];
        uint32_t t2 = (hb_ror32(a, 2) ^ hb_ror32(a, 13) ^ hb_ror32(a, 22)) +
                      ((a & v[1]) ^ (a & v[2]) ^ (v[1] & v[2]));
        memmove(v + 1, v, 7 * sizeof(v[0]));
        v[4] += t1;
        v[0] = t1 + t2;
    }
    for (unsigned i = 0; i < 8; i++) h[i] += v[i];
}

static void hb_sha512(uint64_t *h, const uint8_t *p) {
    uint64_t w[80], v[8];
    for (unsigned i = 0; i < 16; i++)
        w[i] = ((uint64_t)hb_be32(p + 8 * i) << 32) | hb_be32(p + 8 * i + 4);
    for (unsigned i = 16; i < 80; i++) {
        uint64_t x = w[i - 15], y = w[i - 2];
        w[i] = w[i - 16] + w[i - 7] +
               (hb_ror64(x, 1) ^ hb_ror64(x, 8) ^ (x >> 7)) +
               (hb_ror64(y, 19) ^ hb_ror64(y, 61) ^ (y >> 6));
    }
    memcpy(v, h, sizeof(v));
    for (unsigned i = 0; i < 80; i++) {
        uint64_t a = v[0], e = v[4];
        uint64_t t1 = v[7] + (hb_ror64(e, 14) ^ hb_ror64(e, 18) ^ hb_ror64(e, 41)) +
                      ((e & v[5]) ^ (~e & v[6])) + hb_k512[i] + w[i];
        uint64_t t2 = (hb_ror64(a, 28) ^ hb_ror64(a, 34) ^ hb_ror64(a, 39)) +
                      ((a & v[1]) ^ (a & v[2]) ^ (v[1] & v[2]));
        memmove(v + 1, v, 7 * sizeof(v[0]));
        v[4] += t1;
        v[0] = t1 + t2;
    }
    for (unsigned i = 0; i < 8; i++) h[i] += v[i];
}

static void hb_keccak(uint64_t *s) {
    static const uint64_t rc[24] = {
        0x0000000000000001, 0x0000000000008082, 0x800000000000808a,
        0x8000000080008000, 0x000000000000808b, 0x0000000080000001,
        0x8000000080008081, 0x8000000000008009, 0x000000000000008a,
        0x0000000000000088, 0x0000000080008009, 0x000000008000000a,
        0x000000008000808b, 0x800000000000008b, 0x8000000000008089,
        0x8000000000008003, 0x8000000000008002, 0x8000000000000080,
        0x000000000000800a, 0x800000008000000a, 0x8000000080008081,
        0x8000000000008080, 0x0000000080000001, 0x8000000080008008};
    static const uint8_t rot[24] = {1,  3,  6,  10, 15, 21, 28, 36, 45, 55, 2,  14,
                                    27, 41, 56, 8,  25, 43, 62, 18, 39, 61, 20, 44};
    static const uint8_t lane[24] = {10, 7,  11, 17, 18, 3, 5,  16, 8,  21, 24, 4,
                                     15, 23, 19, 13, 12, 2, 20, 14, 22, 9,  6,  1};
    for (unsigned n = 0; n < 24; n++) {
        uint64_t c[5];
        for (unsigned x = 0; x < 5; x++)
            c[x] = s[x] ^ s[x + 5] ^ s[x + 10] ^ s[x + 15] ^ s[x + 20];
        for (unsigned x = 0; x < 5; x++) {
            uint64_t d = c[(x + 4) % 5] ^ hb_ror64(c[(x + 1) % 5], 63);
            for (unsigned y = 0; y < 25; y += 5) s[x + y] ^= d;
        }
        uint64_t t = s[1];
        for (unsigned i = 0; i < 24; i++) {
            uint64_t next = s[lane[i]];
            s[lane[i]] = hb_ror64(t, 64u - rot[i]);
            t = next;
        }
        for (unsigned y = 0; y < 25; y += 5) {
            memcpy(c, s + y, sizeof(c));
            for (unsigned x = 0; x < 5; x++)
                s[x + y] = c[x] ^ (~c[(x + 1) % 5] & c[(x + 2) % 5]);
        }
        s[0] ^= rc[n];
    }
}

static void hb_block(bp_hb_ctx *c, const uint8_t *p) {
    if (c->algo == 0) hb_md5(c->s.w32, p);
    else if (c->algo == 1) hb_sha1(c->s.w32, p);
    else if (c->algo <= 3) hb_sha256(c->s.w32, p);
    else if (c->algo <= 5) hb_sha512(c->s.w64, p);
    else {
        for (uint32_t i = 0; i < c->block; i++)
            c->s.w64[i / 8] ^= (uint64_t)p[i] << (8 * (i % 8));
        hb_keccak(c->s.w64);
    }
}

/* 1 when this file implements `algo`, 0 otherwise. */
static int bp_hb_init(bp_hb_ctx *c, int32_t algo) {
    static const uint32_t iv1[5] = {
        0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476, 0xc3d2e1f0};
    static const uint32_t iv224[8] = {
        0xc1059ed8, 0x367cd507, 0x3070dd17, 0xf70e5939,
        0xffc00b31, 0x68581511, 0x64f98fa7, 0xbefa4fa4};
    static const uint32_t iv256[8] = {
        0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
        0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    static const uint64_t iv384[8] = {
        0xcbbb9d5dc1059ed8, 0x629a292a367cd507, 0x9159015a3070dd17, 0x152fecd8f70e5939,
        0x67332667ffc00b31, 0x8eb44a8768581511, 0xdb0c2e0d64f98fa7, 0x47b5481dbefa4fa4};
    static const uint64_t iv512[8] = {
        0x6a09e667f3bcc908, 0xbb67ae8584caa73b, 0x3c6ef372fe94f82b, 0xa54ff53a5f1d36f1,
        0x510e527fade682d1, 0x9b05688c2b3e6c1f, 0x1f83d9abfb41bd6b, 0x5be0cd19137e2179};
    static const uint8_t block[12] = {64, 64, 64, 64, 128, 128,
                                      144, 136, 104, 72, 168, 136};
    static const uint8_t digest[12] = {16, 20, 28, 32, 48, 64, 28, 32, 48, 64, 0, 0};
    if (algo < 0 || algo > BP_HB_SHAKE_256) return 0;
    memset(c, 0, sizeof(*c));
    c->algo = algo;
    c->block = block[algo];
    c->digest = digest[algo];
    if (algo <= 1) memcpy(c->s.w32, iv1, sizeof(iv1));
    else if (algo == 2) memcpy(c->s.w32, iv224, sizeof(iv224));
    else if (algo == 3) memcpy(c->s.w32, iv256, sizeof(iv256));
    else if (algo == 4) memcpy(c->s.w64, iv384, sizeof(iv384));
    else if (algo == 5) memcpy(c->s.w64, iv512, sizeof(iv512));
    return 1;
}

static void bp_hb_update(bp_hb_ctx *c, const uint8_t *p, size_t n) {
    c->total += n;
    if (c->fill > 0) {
        size_t take = c->block - c->fill;
        if (take > n) take = n;
        memcpy(c->buf + c->fill, p, take);
        c->fill += (uint32_t)take;
        p += take;
        n -= take;
        if (c->fill < c->block) return;
        hb_block(c, c->buf);
        c->fill = 0;
    }
    for (; n >= c->block; p += c->block, n -= c->block) hb_block(c, p);
    if (n > 0) memcpy(c->buf, p, n);
    c->fill = (uint32_t)n;
}

/* Writes `n` digest bytes. Takes a copy, so the caller can keep hashing. */
static void bp_hb_final(bp_hb_ctx c, uint8_t *dst, size_t n) {
    memset(c.buf + c.fill, 0, sizeof(c.buf) - c.fill);
    if (c.algo >= 6) {
        c.buf[c.fill] = c.digest ? 0x06 : 0x1f;
        c.buf[c.block - 1] |= 0x80;
        hb_block(&c, c.buf);
        for (size_t i = 0; i < n; i++) {
            size_t at = i % c.block;
            if (i > 0 && at == 0) hb_keccak(c.s.w64);
            dst[i] = (uint8_t)(c.s.w64[at / 8] >> (8 * (at % 8)));
        }
        return;
    }
    uint32_t len_bytes = c.block / 8;
    c.buf[c.fill] = 0x80;
    if (c.fill + 1 + len_bytes > c.block) {
        hb_block(&c, c.buf);
        memset(c.buf, 0, sizeof(c.buf));
    }
    for (unsigned i = 0; i < 8; i++) {
        uint8_t b = (uint8_t)((c.total << 3) >> (8 * i));
        c.buf[c.algo == 0 ? c.block - 8 + i : c.block - 1 - i] = b;
    }
    if (c.block == 128) c.buf[c.block - 9] = (uint8_t)(c.total >> 61);
    hb_block(&c, c.buf);
    for (size_t i = 0; i < n; i++) {
        if (c.algo == 0) dst[i] = (uint8_t)(c.s.w32[i / 4] >> (8 * (i % 4)));
        else if (c.block == 64) dst[i] = (uint8_t)(c.s.w32[i / 4] >> (24 - 8 * (i % 4)));
        else dst[i] = (uint8_t)(c.s.w64[i / 8] >> (56 - 8 * (i % 8)));
    }
}

#endif
