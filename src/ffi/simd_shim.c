/* Portable C11 SIMD-accelerated JSON tape parser & SRE byte-scanner shim.
 * Uses ARM64 NEON on Apple Silicon / AArch64, SSE2 on x86_64, and libc memchr
 * (NEON/AVX2 assembly on macOS & Linux) with clean scalar fallback.
 * Compiles cleanly under -std=c11 -Wall -Wextra -Wpedantic -Werror.
 */
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#if defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#define BP_SIMD_NEON 1
#elif defined(__SSE2__) || defined(__x86_64__) || defined(_M_X64)
#include <emmintrin.h>
#define BP_SIMD_SSE2 1
#endif

/* ---- NaN-boxing constants (must match src/core/val.blood) ---- */
#define BP_V_F64_OFF  0x0001000000000000ULL
#define BP_V_INT_BIAS 0xFFFC000000000000ULL

/* ---- JSON tape tags (top 4 bits of word 0) ---- */
#define JTAPE_NULL    0ULL
#define JTAPE_TRUE    1ULL
#define JTAPE_FALSE   2ULL
#define JTAPE_IMM_INT 3ULL
#define JTAPE_IMM_FLT 4ULL
#define JTAPE_STR     5ULL
#define JTAPE_ARR     6ULL
#define JTAPE_OBJ     7ULL
#define JTAPE_PACKED_NUM_ARR 8ULL

#define JTAPE_TAG(t, payload) (((uint64_t)(t) << 60) | (uint64_t)(payload))
#define BP_JSON_MAX_DEPTH 1000u

static const double bp_pow10[23] = {
    1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7,
    1e8, 1e9, 1e10, 1e11, 1e12, 1e13, 1e14, 1e15,
    1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22
};

__extension__ typedef unsigned __int128 bp_u128_t;

typedef struct {
    uint64_t hi;
    uint64_t lo;
    int32_t exp2;
} bp_pow5_t;

/* Exact normalized 128-bit representations of 5^q for q in [-30..30]. */
static const bp_pow5_t bp_pow5_tab[61] = {
    { 0xa2425ff75e14fc31ULL, 0xa1258379a94d028eULL, -197 },
    { 0xcad2f7f5359a3b3eULL, 0x096ee45813a04331ULL, -195 },
    { 0xfd87b5f28300ca0dULL, 0x8bca9d6e188853fdULL, -193 },
    { 0x9e74d1b791e07e48ULL, 0x775ea264cf55347eULL, -190 },
    { 0xc612062576589ddaULL, 0x95364afe032a819eULL, -188 },
    { 0xf79687aed3eec551ULL, 0x3a83ddbd83f52205ULL, -186 },
    { 0x9abe14cd44753b52ULL, 0xc4926a9672793543ULL, -183 },
    { 0xc16d9a0095928a27ULL, 0x75b7053c0f178294ULL, -181 },
    { 0xf1c90080baf72cb1ULL, 0x5324c68b12dd6339ULL, -179 },
    { 0x971da05074da7beeULL, 0xd3f6fc16ebca5e04ULL, -176 },
    { 0xbce5086492111aeaULL, 0x88f4bb1ca6bcf585ULL, -174 },
    { 0xec1e4a7db69561a5ULL, 0x2b31e9e3d06c32e6ULL, -172 },
    { 0x9392ee8e921d5d07ULL, 0x3aff322e62439fd0ULL, -169 },
    { 0xb877aa3236a4b449ULL, 0x09befeb9fad487c3ULL, -167 },
    { 0xe69594bec44de15bULL, 0x4c2ebe687989a9b4ULL, -165 },
    { 0x901d7cf73ab0acd9ULL, 0x0f9d37014bf60a11ULL, -162 },
    { 0xb424dc35095cd80fULL, 0x538484c19ef38c95ULL, -160 },
    { 0xe12e13424bb40e13ULL, 0x2865a5f206b06fbaULL, -158 },
    { 0x8cbccc096f5088cbULL, 0xf93f87b7442e45d4ULL, -155 },
    { 0xafebff0bcb24aafeULL, 0xf78f69a51539d749ULL, -153 },
    { 0xdbe6fecebdedd5beULL, 0xb573440e5a884d1cULL, -151 },
    { 0x89705f4136b4a597ULL, 0x31680a88f8953031ULL, -148 },
    { 0xabcc77118461cefcULL, 0xfdc20d2b36ba7c3eULL, -146 },
    { 0xd6bf94d5e57a42bcULL, 0x3d32907604691b4dULL, -144 },
    { 0x8637bd05af6c69b5ULL, 0xa63f9a49c2c1b110ULL, -141 },
    { 0xa7c5ac471b478423ULL, 0x0fcf80dc33721d54ULL, -139 },
    { 0xd1b71758e219652bULL, 0xd3c36113404ea4a9ULL, -137 },
    { 0x83126e978d4fdf3bULL, 0x645a1cac083126eaULL, -134 },
    { 0xa3d70a3d70a3d70aULL, 0x3d70a3d70a3d70a4ULL, -132 },
    { 0xccccccccccccccccULL, 0xcccccccccccccccdULL, -130 },
    { 0x8000000000000000ULL, 0x0000000000000000ULL, -127 },
    { 0xa000000000000000ULL, 0x0000000000000000ULL, -125 },
    { 0xc800000000000000ULL, 0x0000000000000000ULL, -123 },
    { 0xfa00000000000000ULL, 0x0000000000000000ULL, -121 },
    { 0x9c40000000000000ULL, 0x0000000000000000ULL, -118 },
    { 0xc350000000000000ULL, 0x0000000000000000ULL, -116 },
    { 0xf424000000000000ULL, 0x0000000000000000ULL, -114 },
    { 0x9896800000000000ULL, 0x0000000000000000ULL, -111 },
    { 0xbebc200000000000ULL, 0x0000000000000000ULL, -109 },
    { 0xee6b280000000000ULL, 0x0000000000000000ULL, -107 },
    { 0x9502f90000000000ULL, 0x0000000000000000ULL, -104 },
    { 0xba43b74000000000ULL, 0x0000000000000000ULL, -102 },
    { 0xe8d4a51000000000ULL, 0x0000000000000000ULL, -100 },
    { 0x9184e72a00000000ULL, 0x0000000000000000ULL, -97 },
    { 0xb5e620f480000000ULL, 0x0000000000000000ULL, -95 },
    { 0xe35fa931a0000000ULL, 0x0000000000000000ULL, -93 },
    { 0x8e1bc9bf04000000ULL, 0x0000000000000000ULL, -90 },
    { 0xb1a2bc2ec5000000ULL, 0x0000000000000000ULL, -88 },
    { 0xde0b6b3a76400000ULL, 0x0000000000000000ULL, -86 },
    { 0x8ac7230489e80000ULL, 0x0000000000000000ULL, -83 },
    { 0xad78ebc5ac620000ULL, 0x0000000000000000ULL, -81 },
    { 0xd8d726b7177a8000ULL, 0x0000000000000000ULL, -79 },
    { 0x878678326eac9000ULL, 0x0000000000000000ULL, -76 },
    { 0xa968163f0a57b400ULL, 0x0000000000000000ULL, -74 },
    { 0xd3c21bcecceda100ULL, 0x0000000000000000ULL, -72 },
    { 0x84595161401484a0ULL, 0x0000000000000000ULL, -69 },
    { 0xa56fa5b99019a5c8ULL, 0x0000000000000000ULL, -67 },
    { 0xcecb8f27f4200f3aULL, 0x0000000000000000ULL, -65 },
    { 0x813f3978f8940984ULL, 0x4000000000000000ULL, -62 },
    { 0xa18f07d736b90be5ULL, 0x5000000000000000ULL, -60 },
    { 0xc9f2c9cd04674edeULL, 0xa400000000000000ULL, -58 },
};

/* Exact Eisel-Lemire conversion of mant * 10^q -> IEEE-754 double bits.
 * Returns 1 on guaranteed-exact result, 0 when caller must fall back to strtod. */
static inline int bp_eisel_lemire(uint64_t mant, int q, int neg, uint64_t *out_bits) {
    if (mant == 0u) {
        *out_bits = neg ? 0x8000000000000000ULL : 0ULL;
        return 1;
    }
    if (q < -30 || q > 30) return 0;
    const bp_pow5_t row = bp_pow5_tab[q + 30];
    int lz = __builtin_clzll(mant);
    uint64_t m = mant << (unsigned int)lz;
    bp_u128_t p_hi = (bp_u128_t)m * (bp_u128_t)row.hi;
    bp_u128_t p_lo = (bp_u128_t)m * (bp_u128_t)row.lo;
    bp_u128_t prod = p_hi + (p_lo >> 64);
    uint64_t upper = (uint64_t)(prod >> 64);
    uint64_t lower = (uint64_t)prod;
    if ((upper & 0x1FFULL) == 0x1FFULL && (lower + m) < lower) return 0;
    int msb = (int)(upper >> 63);
    int shift = 10 + msb;
    uint64_t mant54 = upper >> (unsigned int)(shift - 1);
    if ((mant54 & 1ULL) != 0ULL
        && (upper & ((1ULL << (unsigned int)(shift - 1)) - 1ULL)) == 0ULL
        && lower == 0ULL) {
        return 0;
    }
    uint64_t sig = (mant54 + 1ULL) >> 1;
    if (sig == (1ULL << 53)) {
        sig >>= 1;
        shift += 1;
    }
    int biased = q + row.exp2 - lz + 128 + shift + 52 + 1023;
    if (biased <= 0 || biased >= 2047) return 0;
    uint64_t bits = ((uint64_t)biased << 52) | (sig & ((1ULL << 52) - 1ULL));
    if (neg) bits |= 0x8000000000000000ULL;
    *out_bits = bits;
    return 1;
}

static inline size_t bp_json_skip_ws(const uint8_t *src, size_t p, size_t len) {
    /* Fast path: 0 or 1 space is the overwhelming case in JSON. */
    if (p < len && src[p] == ' ') {
        p++;
        if (p < len && src[p] > ' ') return p;
    }
    while (p < len) {
        uint8_t b = src[p];
        if (b == ' ' || b == '\n' || b == '\r' || b == '\t') {
            p++;
        } else {
            break;
        }
    }
    return p;
}

/* Scans plain ASCII JSON string starting right after opening '"'.
 * Returns index of closing '"' on success, or SIZE_MAX if escape / control /
 * non-ASCII / EOF is encountered. */
static inline size_t bp_json_scan_str_simd(const uint8_t *src, size_t p, size_t len) {
#if defined(BP_SIMD_NEON)
    const uint8x16_t vq = vdupq_n_u8('"');
    const uint8x16_t vb = vdupq_n_u8('\\');
    const uint8x16_t vc = vdupq_n_u8(0x20u);
    const uint8x16_t vh = vdupq_n_u8(0x80u);
    while (p + 16u <= len) {
        uint8x16_t v = vld1q_u8(src + p);
        uint8x16_t m = vorrq_u8(
            vorrq_u8(vceqq_u8(v, vq), vceqq_u8(v, vb)),
            vorrq_u8(vcltq_u8(v, vc), vcgeq_u8(v, vh)));
        uint8x8_t res = vshrn_n_u16(vreinterpretq_u16_u8(m), 4);
        uint64_t bits = vget_lane_u64(vreinterpret_u64_u8(res), 0)
            & 0x8888888888888888ULL;
        if (bits == 0ULL) {
            p += 16u;
            continue;
        }
        p += (size_t)(__builtin_ctzll(bits) >> 2);
        return (src[p] == '"') ? p : SIZE_MAX;
    }
#elif defined(BP_SIMD_SSE2)
    const __m128i vq = _mm_set1_epi8('"');
    const __m128i vb = _mm_set1_epi8('\\');
    const __m128i vc = _mm_set1_epi8(0x20);
    while (p + 16u <= len) {
        __m128i v = _mm_loadu_si128((const __m128i *)(const void *)(src + p));
        /* Non-ASCII bytes have MSB=1 -> caught by movemask(v).
         * For ASCII bytes (MSB=0), signed < 0x20 catches all control chars. */
        __m128i m = _mm_or_si128(
            _mm_or_si128(_mm_cmpeq_epi8(v, vq), _mm_cmpeq_epi8(v, vb)),
            _mm_or_si128(_mm_cmplt_epi8(v, vc), v));
        int mask = _mm_movemask_epi8(m);
        if (mask == 0) {
            p += 16u;
            continue;
        }
        int lane = __builtin_ctz((unsigned int)mask);
        p += (size_t)lane;
        return (src[p] == '"') ? p : SIZE_MAX;
    }
#endif
    while (p < len) {
        uint8_t b = src[p];
        if (b == '"') return p;
        if (b == '\\' || b < 0x20u || b >= 0x80u) return SIZE_MAX;
        p++;
    }
    return SIZE_MAX;
}

typedef struct {
    const uint8_t *src;
    size_t len;
    uint64_t *tape;
    size_t cap;
    size_t tpos;
    int err; /* 0 = ok, -1 = fallback, -2 = tape full */
} bp_jctx_t;

static size_t bp_json_parse_val(bp_jctx_t *ctx, size_t p, unsigned int depth);

/* Exact SWAR 8-digit & 4-digit decimal scanners (Daniel Lemire). */
static inline int bp_is_8_digits(uint64_t val) {
    return (((val & 0xF0F0F0F0F0F0F0F0ULL)
        | (((val + 0x0606060606060606ULL) & 0xF0F0F0F0F0F0F0F0ULL) >> 4))
        == 0x3333333333333333ULL);
}

static inline uint32_t bp_parse_8_digits_swar(uint64_t val) {
    val -= 0x3030303030303030ULL;
    val = (val & 0x00FF00FF00FF00FFULL) * 10ULL
        + ((val >> 8) & 0x00FF00FF00FF00FFULL);
    val = (val & 0x0000FFFF0000FFFFULL) * 100ULL
        + ((val >> 16) & 0x0000FFFF0000FFFFULL);
    val = (val & 0x00000000FFFFFFFFULL) * 10000ULL + (val >> 32);
    return (uint32_t)val;
}

static inline int bp_is_4_digits(uint32_t val) {
    return (((val & 0xF0F0F0F0U)
        | (((val + 0x06060606U) & 0xF0F0F0F0U) >> 4))
        == 0x33333333U);
}

static inline uint32_t bp_parse_4_digits_swar(uint32_t val) {
    val -= 0x30303030U;
    val = (val & 0x00FF00FFU) * 10U + ((val >> 8) & 0x00FF00FFU);
    val = (val & 0x0000FFFFU) * 100U + (val >> 16);
    return val;
}

/* Parses one JSON number starting at `pos` into NaN-boxed `*out_val` and
 * `*out_is_float`. Sets `ctx->err = -1` on fallback/invalid number. */
static inline size_t bp_json_parse_num_raw(bp_jctx_t *ctx, size_t pos,
    uint64_t *out_val, int *out_is_float) {
    const uint8_t *src = ctx->src;
    size_t len = ctx->len;
    size_t p = pos;
    int neg = 0;
    if (src[p] == '-') {
        neg = 1;
        p++;
        if (p >= len) { ctx->err = -1; return pos; }
    }
    uint8_t d0 = src[p];
    uint64_t mant = 0;
    int ndigits = 0;
    int is_float = 0;
    int exp10 = 0;

    if (d0 == '0') {
        p++;
        ndigits = 1;
    } else if (d0 >= '1' && d0 <= '9') {
        if (p + 8u <= len) {
            uint64_t v8;
            memcpy(&v8, src + p, 8u);
            if (bp_is_8_digits(v8)) {
                mant = (uint64_t)bp_parse_8_digits_swar(v8);
                ndigits = 8;
                p += 8u;
            } else if (bp_is_4_digits((uint32_t)v8)) {
                mant = (uint64_t)bp_parse_4_digits_swar((uint32_t)v8);
                ndigits = 4;
                p += 4u;
            }
        } else if (p + 4u <= len) {
            uint32_t v4;
            memcpy(&v4, src + p, 4u);
            if (bp_is_4_digits(v4)) {
                mant = (uint64_t)bp_parse_4_digits_swar(v4);
                ndigits = 4;
                p += 4u;
            }
        }
        if (ndigits == 0) {
            mant = (uint64_t)(d0 - '0');
            ndigits = 1;
            p++;
        }
        while (p < len) {
            uint8_t b = (uint8_t)(src[p] - '0');
            if (b > 9u) break;
            if (ndigits < 19) {
                mant = mant * 10u + b;
            }
            ndigits++;
            p++;
        }
    } else {
        ctx->err = -1;
        return pos;
    }

    if (p < len && src[p] == '.') {
        if (p + 1u < len && (uint8_t)(src[p + 1u] - '0') <= 9u) {
            is_float = 1;
            p++;
            /* SWAR 8-digit & 4-digit fractional chunking with single load. */
            if (ndigits <= 11 && p + 8u <= len) {
                uint64_t v8;
                memcpy(&v8, src + p, 8u);
                if (bp_is_8_digits(v8)) {
                    uint32_t c8 = bp_parse_8_digits_swar(v8);
                    if (mant == 0u && c8 == 0u) {
                        exp10 -= 8;
                    } else {
                        mant = mant * 100000000ULL + (uint64_t)c8;
                        exp10 -= 8;
                        ndigits += 8;
                    }
                    p += 8u;
                } else if (bp_is_4_digits((uint32_t)v8)) {
                    uint32_t c4 = bp_parse_4_digits_swar((uint32_t)v8);
                    if (mant == 0u && c4 == 0u) {
                        exp10 -= 4;
                    } else {
                        mant = mant * 10000ULL + (uint64_t)c4;
                        exp10 -= 4;
                        ndigits += 4;
                    }
                    p += 4u;
                }
            } else if (ndigits <= 15 && p + 4u <= len) {
                uint32_t v4;
                memcpy(&v4, src + p, 4u);
                if (bp_is_4_digits(v4)) {
                    uint32_t c4 = bp_parse_4_digits_swar(v4);
                    if (mant == 0u && c4 == 0u) {
                        exp10 -= 4;
                    } else {
                        mant = mant * 10000ULL + (uint64_t)c4;
                        exp10 -= 4;
                        ndigits += 4;
                    }
                    p += 4u;
                }
            }
            while (p < len) {
                uint8_t b = (uint8_t)(src[p] - '0');
                if (b > 9u) break;
                if (mant == 0 && b == 0) {
                    exp10--;
                } else {
                    if (ndigits < 19) {
                        mant = mant * 10u + b;
                        exp10--;
                        ndigits++;
                    } else {
                        ndigits = 99;
                    }
                }
                p++;
            }
        }
    }

    if (p < len && (src[p] == 'e' || src[p] == 'E')) {
        size_t ep = p + 1u;
        int eneg = 0;
        if (ep < len && (src[ep] == '+' || src[ep] == '-')) {
            eneg = (src[ep] == '-');
            ep++;
        }
        if (ep < len && (uint8_t)(src[ep] - '0') <= 9u) {
            is_float = 1;
            int eabs = 0;
            while (ep < len) {
                uint8_t b = (uint8_t)(src[ep] - '0');
                if (b > 9u) break;
                if (eabs < 10000) eabs = eabs * 10 + (int)b;
                ep++;
            }
            exp10 += eneg ? -eabs : eabs;
            p = ep;
        }
    }

    *out_is_float = is_float;
    if (!is_float) {
        if (ndigits > 15) {
            ctx->err = -1;
            return pos;
        }
        int64_t sv = neg ? -(int64_t)mant : (int64_t)mant;
        *out_val = (uint64_t)sv + BP_V_INT_BIAS;
        return p;
    }

    uint64_t dbits = 0;
    if (ndigits <= 15 && exp10 >= -22 && exp10 <= 22) {
        double dv = (double)mant;
        if (exp10 > 0) dv *= bp_pow10[exp10];
        else if (exp10 < 0) dv /= bp_pow10[-exp10];
        if (neg) dv = -dv;
        memcpy(&dbits, &dv, sizeof(dbits));
    } else if (ndigits <= 19 && bp_eisel_lemire(mant, exp10, neg, &dbits)) {
        /* Exact 19-digit Eisel-Lemire hit (zero strtod overhead). */
    } else {
        size_t nlen = p - pos;
        if (nlen >= 63u) {
            ctx->err = -1;
            return pos;
        }
        char buf[64];
        memcpy(buf, src + pos, nlen);
        buf[nlen] = '\0';
        char *ep = NULL;
        double dv = strtod(buf, &ep);
        if (ep != buf + nlen || !isfinite(dv)) {
            ctx->err = -1;
            return pos;
        }
        memcpy(&dbits, &dv, sizeof(dbits));
    }
    *out_val = dbits + BP_V_F64_OFF;
    return p;
}

static size_t bp_json_parse_num(bp_jctx_t *ctx, size_t pos) {
    if (ctx->tpos + 2u > ctx->cap) {
        ctx->err = -2;
        return pos;
    }
    uint64_t v = 0;
    int is_flt = 0;
    size_t p = bp_json_parse_num_raw(ctx, pos, &v, &is_flt);
    if (ctx->err != 0) return pos;
    ctx->tape[ctx->tpos++] = JTAPE_TAG(is_flt ? JTAPE_IMM_FLT : JTAPE_IMM_INT, 0);
    ctx->tape[ctx->tpos++] = v;
    return p;
}

static size_t bp_json_parse_val(bp_jctx_t *ctx, size_t p, unsigned int depth) {
    if (depth >= BP_JSON_MAX_DEPTH) { ctx->err = -1; return p; }
    const uint8_t *src = ctx->src;
    size_t len = ctx->len;
    if (p >= len) { ctx->err = -1; return p; }
    uint8_t ch = src[p];

    if (ch == '"') {
        size_t q = bp_json_scan_str_simd(src, p + 1u, len);
        if (q == SIZE_MAX) { ctx->err = -1; return p; }
        size_t slen = q - (p + 1u);
        if (ctx->tpos + 1u > ctx->cap) { ctx->err = -2; return p; }
        if ((p + 1u) >= (1ULL << 32) || slen >= (1ULL << 28)) {
            ctx->err = -1;
            return p;
        }
        ctx->tape[ctx->tpos++] = JTAPE_TAG(JTAPE_STR,
            (((uint64_t)(p + 1u)) << 28) | (uint64_t)slen);
        return q + 1u;
    }

    if (ch == '{') {
        if (ctx->tpos + 1u > ctx->cap) { ctx->err = -2; return p; }
        size_t hdr = ctx->tpos++;
        uint64_t count = 0;
        p = bp_json_skip_ws(src, p + 1u, len);
        if (p < len && src[p] == '}') {
            ctx->tape[hdr] = JTAPE_TAG(JTAPE_OBJ, 0);
            return p + 1u;
        }
        for (;;) {
            if (p >= len || src[p] != '"') { ctx->err = -1; return p; }
            size_t q = bp_json_scan_str_simd(src, p + 1u, len);
            if (q == SIZE_MAX) { ctx->err = -1; return p; }
            size_t klen = q - (p + 1u);
            if (ctx->tpos + 1u > ctx->cap) { ctx->err = -2; return p; }
            if ((p + 1u) >= (1ULL << 32) || klen >= (1ULL << 28)) {
                ctx->err = -1;
                return p;
            }
            ctx->tape[ctx->tpos++] = JTAPE_TAG(JTAPE_STR,
                (((uint64_t)(p + 1u)) << 28) | (uint64_t)klen);
            p = q + 1u;
            if (p < len && src[p] != ':') p = bp_json_skip_ws(src, p, len);
            if (p >= len || src[p] != ':') { ctx->err = -1; return p; }
            p++;
            if (p < len && (src[p] == ' ' || src[p] == '\n'
                || src[p] == '\r' || src[p] == '\t')) {
                p = bp_json_skip_ws(src, p, len);
            }
            p = bp_json_parse_val(ctx, p, depth + 1u);
            if (ctx->err != 0) return p;
            count++;
            if (p < len && src[p] == ',') {
                p++;
                if (p < len && (src[p] == ' ' || src[p] == '\n'
                    || src[p] == '\r' || src[p] == '\t')) {
                    p = bp_json_skip_ws(src, p, len);
                }
                continue;
            }
            if (p < len && src[p] == '}') {
                ctx->tape[hdr] = JTAPE_TAG(JTAPE_OBJ, count);
                return p + 1u;
            }
            p = bp_json_skip_ws(src, p, len);
            if (p < len && src[p] == ',') {
                p = bp_json_skip_ws(src, p + 1u, len);
                continue;
            }
            if (p < len && src[p] == '}') {
                ctx->tape[hdr] = JTAPE_TAG(JTAPE_OBJ, count);
                return p + 1u;
            }
            ctx->err = -1;
            return p;
        }
    }

    if (ch == '[') {
        if (ctx->tpos + 1u > ctx->cap) { ctx->err = -2; return p; }
        size_t hdr = ctx->tpos++;
        uint64_t count = 0;
        p = bp_json_skip_ws(src, p + 1u, len);
        if (p < len && src[p] == ']') {
            ctx->tape[hdr] = JTAPE_TAG(JTAPE_ARR, 0);
            return p + 1u;
        }
        /* Ultra-fast packed numeric array path (1 word per number, zero recursion). */
        if (p < len && (src[p] == '-' || (src[p] >= '0' && src[p] <= '9'))) {
            size_t p_start = p;
            int all_nums = 1;
            for (;;) {
                if (p >= len || !(src[p] == '-' || (src[p] >= '0' && src[p] <= '9'))) {
                    all_nums = 0;
                    break;
                }
                if (ctx->tpos + 1u > ctx->cap) { ctx->err = -2; return p; }
                uint64_t nv = 0;
                int is_f = 0;
                p = bp_json_parse_num_raw(ctx, p, &nv, &is_f);
                if (ctx->err != 0) return p;
                ctx->tape[ctx->tpos++] = nv;
                count++;
                if (p < len && src[p] == ',') {
                    p++;
                    if (p < len && (src[p] == ' ' || src[p] == '\n'
                        || src[p] == '\r' || src[p] == '\t')) {
                        p = bp_json_skip_ws(src, p, len);
                    }
                    continue;
                }
                if (p < len && src[p] == ']') {
                    ctx->tape[hdr] = JTAPE_TAG(JTAPE_PACKED_NUM_ARR, count);
                    return p + 1u;
                }
                p = bp_json_skip_ws(src, p, len);
                if (p < len && src[p] == ',') {
                    p = bp_json_skip_ws(src, p + 1u, len);
                    continue;
                }
                if (p < len && src[p] == ']') {
                    ctx->tape[hdr] = JTAPE_TAG(JTAPE_PACKED_NUM_ARR, count);
                    return p + 1u;
                }
                ctx->err = -1;
                return p;
            }
            if (!all_nums) {
                /* Mixed array: rewind tape and parse via general array loop. */
                ctx->tpos = hdr + 1u;
                count = 0;
                p = p_start;
            }
        }
        for (;;) {
            p = bp_json_parse_val(ctx, p, depth + 1u);
            if (ctx->err != 0) return p;
            count++;
            p = bp_json_skip_ws(src, p, len);
            if (p < len && src[p] == ',') {
                p = bp_json_skip_ws(src, p + 1u, len);
                continue;
            }
            if (p < len && src[p] == ']') {
                ctx->tape[hdr] = JTAPE_TAG(JTAPE_ARR, count);
                return p + 1u;
            }
            ctx->err = -1;
            return p;
        }
    }

    if (ch == '-' || (ch >= '0' && ch <= '9')) {
        return bp_json_parse_num(ctx, p);
    }

    if (ch == 't' && p + 4u <= len && memcmp(src + p, "true", 4u) == 0) {
        if (ctx->tpos + 1u > ctx->cap) { ctx->err = -2; return p; }
        ctx->tape[ctx->tpos++] = JTAPE_TAG(JTAPE_TRUE, 0);
        return p + 4u;
    }
    if (ch == 'f' && p + 5u <= len && memcmp(src + p, "false", 5u) == 0) {
        if (ctx->tpos + 1u > ctx->cap) { ctx->err = -2; return p; }
        ctx->tape[ctx->tpos++] = JTAPE_TAG(JTAPE_FALSE, 0);
        return p + 5u;
    }
    if (ch == 'n' && p + 4u <= len && memcmp(src + p, "null", 4u) == 0) {
        if (ctx->tpos + 1u > ctx->cap) { ctx->err = -2; return p; }
        ctx->tape[ctx->tpos++] = JTAPE_TAG(JTAPE_NULL, 0);
        return p + 4u;
    }

    ctx->err = -1;
    return p;
}

int64_t bp_json_parse_tape(const uint8_t *src, size_t len, uint64_t start_pos,
    uint64_t *tape, size_t tape_cap, uint64_t *out_end_pos, size_t out_n) {
    if (src == NULL || tape == NULL || out_end_pos == NULL || out_n < 1u) {
        return -1;
    }
    if (start_pos >= (uint64_t)len || len >= (1ULL << 28)) {
        return -1;
    }
    bp_jctx_t ctx;
    ctx.src = src;
    ctx.len = len;
    ctx.tape = tape;
    ctx.cap = tape_cap;
    ctx.tpos = 0;
    ctx.err = 0;
    size_t end_p = bp_json_parse_val(&ctx, (size_t)start_pos, 0u);
    if (ctx.err != 0) return (int64_t)ctx.err;
    out_end_pos[0] = (uint64_t)end_p;
    return (int64_t)ctx.tpos;
}

int64_t bp_json_parse_tape_u64(const uint64_t *words, size_t nwords,
    uint64_t byte_off, uint64_t slen, uint64_t *tape, size_t tape_cap,
    uint64_t *out_end_pos, size_t out_n) {
    if (words == NULL || byte_off + slen > (uint64_t)nwords * 8ULL) {
        return -1;
    }
    const uint8_t *src = ((const uint8_t *)words) + (size_t)byte_off;
    return bp_json_parse_tape(src, (size_t)slen, 0u, tape, tape_cap,
        out_end_pos, out_n);
}

/* ---- SIMD Regex batch scanners ---- */

static uint8_t bp_word_lut[256];
static uint8_t bp_digit_lut[256];
static int bp_luts_ready = 0;

static void bp_init_sre_luts(void) {
    if (bp_luts_ready) return;
    for (int i = 0; i < 256; i++) {
        bp_digit_lut[i] = (uint8_t)((i >= '0' && i <= '9') ? 1 : 0);
        bp_word_lut[i] = (uint8_t)(((i >= 'a' && i <= 'z')
            || (i >= 'A' && i <= 'Z')
            || (i >= '0' && i <= '9')
            || i == '_') ? 1 : 0);
    }
    bp_luts_ready = 1;
}

static inline int bp_pfx_match(const uint8_t *src, size_t cand,
    const uint8_t *pfx, size_t plen) {
    if (plen == 1u) return 1;
    if (plen == 2u) return src[cand] == pfx[0] && src[cand + 1u] == pfx[1];
    if (plen == 3u) return src[cand] == pfx[0] && src[cand + 1u] == pfx[1]
        && src[cand + 2u] == pfx[2];
    if (plen == 4u) return src[cand] == pfx[0] && src[cand + 1u] == pfx[1]
        && src[cand + 2u] == pfx[2] && src[cand + 3u] == pfx[3];
    return memcmp(src + cand, pfx, plen) == 0;
}

/* mode: 0 = digits [0-9], 1 = ASCII word [A-Za-z0-9_]. */
int64_t bp_sre_findall_prefix_u8(const uint8_t *src, size_t len,
    uint64_t start, uint64_t end, const uint8_t *pfx, size_t plen,
    uint64_t anchor, int32_t mode, uint64_t minc, uint64_t maxc,
    int32_t ret_group, uint64_t *out_spans, size_t span_cap) {
    if (src == NULL || pfx == NULL || out_spans == NULL || plen == 0u
        || anchor >= (uint64_t)plen || end > (uint64_t)len || start > end) {
        return -1;
    }
    bp_init_sre_luts();
    const uint8_t *lut = (mode == 0) ? bp_digit_lut : bp_word_lut;
    uint8_t anchor_b = pfx[anchor];
    size_t pos = (size_t)start;
    size_t lim = (size_t)end;
    size_t anc = (size_t)anchor;
    size_t tail_after_anc = plen - 1u - anc;
    size_t count = 0;

#if defined(BP_SIMD_NEON)
    if (tail_after_anc <= lim && lim - tail_after_anc >= 16u) {
        const uint8x16_t vanchor = vdupq_n_u8(anchor_b);
        size_t scan = pos + anc;
        size_t simd_end = lim - tail_after_anc - 16u;
        while (scan <= simd_end && plen <= lim && pos <= lim - plen) {
            if (scan < pos + anc) scan = pos + anc;
            if (scan > simd_end) break;
            uint8x16_t v = vld1q_u8(src + scan);
            uint8x16_t eq = vceqq_u8(v, vanchor);
            uint8x8_t res = vshrn_n_u16(vreinterpretq_u16_u8(eq), 4);
            uint64_t bits = vget_lane_u64(vreinterpret_u64_u8(res), 0)
                & 0x8888888888888888ULL;
            while (bits != 0ULL) {
                size_t lane = (size_t)(__builtin_ctzll(bits) >> 2);
                bits &= bits - 1ULL;
                size_t cand = scan + lane - anc;
                if (cand < pos || cand + plen > lim) continue;
                if (bp_pfx_match(src, cand, pfx, plen)) {
                    size_t gs = cand + plen;
                    if (gs > lim) continue;
                    size_t glim = (maxc >= (uint64_t)(lim - gs)) ? lim : (gs + (size_t)maxc);
                    size_t ge = gs;
                    if (mode == 0) {
                        while (ge < glim && (uint8_t)(src[ge] - '0') <= 9u) ge++;
                    } else {
                        while (ge < glim && lut[src[ge]]) ge++;
                    }
                    if ((uint64_t)(ge - gs) >= minc) {
                        if ((count + 1u) * 2u > span_cap) return -2;
                        out_spans[count * 2u] = ret_group ? (uint64_t)gs : (uint64_t)cand;
                        out_spans[count * 2u + 1u] = (uint64_t)ge;
                        count++;
                        pos = ge;
                        if (pos + anc >= scan + 16u) break;
                    }
                }
            }
            scan += 16u;
            if (pos + anc > scan) scan = pos + anc;
        }
    }
#elif defined(BP_SIMD_SSE2)
    if (tail_after_anc <= lim && lim - tail_after_anc >= 16u) {
        const __m128i vanchor = _mm_set1_epi8((char)anchor_b);
        size_t scan = pos + anc;
        size_t simd_end = lim - tail_after_anc - 16u;
        while (scan <= simd_end && plen <= lim && pos <= lim - plen) {
            if (scan < pos + anc) scan = pos + anc;
            if (scan > simd_end) break;
            __m128i v = _mm_loadu_si128((const __m128i *)(const void *)(src + scan));
            unsigned int bits = (unsigned int)_mm_movemask_epi8(_mm_cmpeq_epi8(v, vanchor));
            while (bits != 0U) {
                size_t lane = (size_t)__builtin_ctz(bits);
                bits &= bits - 1U;
                size_t cand = scan + lane - anc;
                if (cand < pos || cand + plen > lim) continue;
                if (bp_pfx_match(src, cand, pfx, plen)) {
                    size_t gs = cand + plen;
                    if (gs > lim) continue;
                    size_t glim = (maxc >= (uint64_t)(lim - gs)) ? lim : (gs + (size_t)maxc);
                    size_t ge = gs;
                    if (mode == 0) {
                        while (ge < glim && (uint8_t)(src[ge] - '0') <= 9u) ge++;
                    } else {
                        while (ge < glim && lut[src[ge]]) ge++;
                    }
                    if ((uint64_t)(ge - gs) >= minc) {
                        if ((count + 1u) * 2u > span_cap) return -2;
                        out_spans[count * 2u] = ret_group ? (uint64_t)gs : (uint64_t)cand;
                        out_spans[count * 2u + 1u] = (uint64_t)ge;
                        count++;
                        pos = ge;
                        if (pos + anc >= scan + 16u) break;
                    }
                }
            }
            scan += 16u;
            if (pos + anc > scan) scan = pos + anc;
        }
    }
#endif

    while (plen <= lim && pos <= lim - plen) {
        size_t search_start = pos + anc;
        size_t search_end = lim - tail_after_anc;
        if (search_start >= search_end) break;
        const uint8_t *hit = (const uint8_t *)memchr(src + search_start,
            (int)anchor_b, search_end - search_start);
        if (hit == NULL) break;
        size_t cand = (size_t)(hit - src) - anc;
        if (cand + plen > lim) break;
        if (bp_pfx_match(src, cand, pfx, plen)) {
            size_t gs = cand + plen;
            if (gs > lim) break;
            size_t glim = (maxc >= (uint64_t)(lim - gs)) ? lim : (gs + (size_t)maxc);
            size_t ge = gs;
            if (mode == 0) {
                while (ge < glim && (uint8_t)(src[ge] - '0') <= 9u) ge++;
            } else {
                while (ge < glim && lut[src[ge]]) ge++;
            }
            if ((uint64_t)(ge - gs) >= minc) {
                if ((count + 1u) * 2u > span_cap) return -2;
                out_spans[count * 2u] = ret_group ? (uint64_t)gs : (uint64_t)cand;
                out_spans[count * 2u + 1u] = (uint64_t)ge;
                count++;
                pos = ge;
                continue;
            }
        }
        pos = cand + 1u;
    }
    return (int64_t)count;
}

int64_t bp_sre_findall_prefix_u64(const uint64_t *words, size_t nwords,
    uint64_t byte_off, uint64_t slen, const uint8_t *pfx, size_t plen,
    uint64_t anchor, int32_t mode, uint64_t minc, uint64_t maxc,
    int32_t ret_group, uint64_t *out_spans, size_t span_cap) {
    if (words == NULL || byte_off + slen > (uint64_t)nwords * 8ULL) {
        return -1;
    }
    const uint8_t *src = ((const uint8_t *)words) + (size_t)byte_off;
    return bp_sre_findall_prefix_u8(src, (size_t)slen, 0u, slen, pfx, plen,
        anchor, mode, minc, maxc, ret_group, out_spans, span_cap);
}

/* Scans ASCII subject for:
 *   [MARK?] (c1_kind){minc1,} [MARK?] LITERAL(pivot) [MARK?] (c2_kind){minc2,} [MARK?] tail[0..tlen]
 * c1_kind / c2_kind: 0 = digits, 1 = ASCII word.
 * groups == 0 -> writes (m_start, m_end) [2 words/match]
 * groups == 2 -> writes (g1_s, g1_e, g2_s, g2_e) [4 words/match] */
int64_t bp_sre_findall_pivot_u8(const uint8_t *src, size_t len,
    uint64_t start, uint64_t end, uint8_t pivot,
    int32_t c1_kind, uint64_t minc1,
    int32_t c2_kind, uint64_t minc2,
    const uint8_t *tail, size_t tlen,
    int32_t groups, uint64_t *out_spans, size_t span_cap) {
    if (src == NULL || out_spans == NULL || end > (uint64_t)len || start > end
        || minc1 == 0u) {
        return -1;
    }
    bp_init_sre_luts();
    const uint8_t *lut1 = (c1_kind == 0) ? bp_digit_lut : bp_word_lut;
    const uint8_t *lut2 = (c2_kind == 0) ? bp_digit_lut : bp_word_lut;
    if (lut1[pivot]) return -1;
    if (tlen > 0u && lut2[tail[0]]) return -1;

    size_t start_bound = (size_t)start;
    size_t lim = (size_t)end;
    size_t scan = start_bound + (size_t)minc1;
    size_t count = 0;
    size_t stride = (groups == 2) ? 4u : 2u;

    while (scan < lim) {
        const uint8_t *hit = (const uint8_t *)memchr(src + scan,
            (int)pivot, lim - scan);
        if (hit == NULL) break;
        size_t ppos = (size_t)(hit - src);
        /* Walk backward over class 1 down to start_bound. */
        size_t r1 = ppos;
        while (r1 > start_bound && lut1[src[r1 - 1u]]) r1--;
        if ((uint64_t)(ppos - r1) >= minc1) {
            size_t r2s = ppos + 1u;
            size_t r2e = r2s;
            while (r2e < lim && lut2[src[r2e]]) r2e++;
            if ((uint64_t)(r2e - r2s) >= minc2 && r2e + tlen <= lim
                && (tlen == 0u || memcmp(src + r2e, tail, tlen) == 0)) {
                size_t mend = r2e + tlen;
                if ((count + 1u) * stride > span_cap) return -2;
                if (groups == 2) {
                    out_spans[count * 4u] = (uint64_t)r1;
                    out_spans[count * 4u + 1u] = (uint64_t)ppos;
                    out_spans[count * 4u + 2u] = (uint64_t)r2s;
                    out_spans[count * 4u + 3u] = (uint64_t)r2e;
                } else {
                    out_spans[count * 2u] = (uint64_t)r1;
                    out_spans[count * 2u + 1u] = (uint64_t)mend;
                }
                count++;
                start_bound = mend;
                scan = mend + (size_t)minc1;
                continue;
            }
        }
        scan = ppos + 1u;
    }
    return (int64_t)count;
}

int64_t bp_sre_findall_pivot_u64(const uint64_t *words, size_t nwords,
    uint64_t byte_off, uint64_t slen, uint8_t pivot,
    int32_t c1_kind, uint64_t minc1,
    int32_t c2_kind, uint64_t minc2,
    const uint8_t *tail, size_t tlen,
    int32_t groups, uint64_t *out_spans, size_t span_cap) {
    if (words == NULL || byte_off + slen > (uint64_t)nwords * 8ULL) {
        return -1;
    }
    const uint8_t *src = ((const uint8_t *)words) + (size_t)byte_off;
    return bp_sre_findall_pivot_u8(src, (size_t)slen, 0u, slen, pivot,
        c1_kind, minc1, c2_kind, minc2, tail, tlen, groups, out_spans, span_cap);
}
