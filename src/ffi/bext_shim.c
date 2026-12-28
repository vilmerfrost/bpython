/*
 * Pure C11 dlopen host shim for Blood Native Shared-Library Extensions
 * (`bext` v1 ABI: `.bext.dylib` on macOS, `.bext.so` on Linux).
 *
 * Zero CPython C API dependency.  Each extension exports:
 *   uint32_t bext_abi_version(void);
 *   int64_t  bext_manifest(uint8_t *out, size_t out_len);
 *   int64_t  bext_call(const uint8_t *fn, size_t fn_len,
 *                      const uint8_t *args_json, size_t args_len,
 *                      uint8_t *out, size_t out_len,
 *                      uint8_t *err, size_t err_len);
 *   int64_t  bext_call_bytes(const uint8_t *fn, size_t fn_len,
 *                            const uint8_t *in_bytes, size_t in_len,
 *                            uint8_t *out, size_t out_len,
 *                            uint8_t *err, size_t err_len); // optional
 *
 * Trap safety: Blood cdylib entries return 0 on a Blood trap and record
 * the trap in `<rt_prefix>_last_trap_code()` / `<rt_prefix>_last_trap_msg()`.
 * We resolve those symbols dynamically via dlsym() and report traps cleanly
 * without crashing the host interpreter.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <limits.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __APPLE__
#define BP_BEXT_SUFFIX ".bext.dylib"
#else
#define BP_BEXT_SUFFIX ".bext.so"
#endif

#define BP_BEXT_ABI_VERSION 1u
#define BP_BEXT_MAX_BUF (256u * 1024u * 1024u)

#define BP_BEXT_LOAD_SYM(handle, dst, sym_name) do { \
    void *_bp_s = dlsym((handle), (sym_name)); \
    if (_bp_s != NULL) { \
        memcpy(&(dst), &_bp_s, sizeof(dst)); \
    } else { \
        (dst) = NULL; \
    } \
} while (0)

typedef uint32_t (*fn_bext_abi_version)(void);
typedef int64_t  (*fn_bext_manifest)(uint8_t *, size_t);
typedef int64_t  (*fn_bext_call)(
    const uint8_t *, size_t,
    const uint8_t *, size_t,
    uint8_t *, size_t,
    uint8_t *, size_t);
typedef int64_t  (*fn_bext_call_bytes)(
    const uint8_t *, size_t,
    const uint8_t *, size_t,
    uint8_t *, size_t,
    uint8_t *, size_t);
typedef int32_t     (*fn_bext_trap_code)(void);
typedef const char *(*fn_bext_trap_msg)(void);
typedef int32_t     (*fn_bext_thread_enter)(void);
typedef void        (*fn_bext_thread_leave)(void);

/* ---- Detached output buffer for responses exceeding caller small buf --- */

typedef struct {
    uint8_t *data;
    size_t len;
} bp_bext_buf;

static uint64_t bp_bext_buf_wrap(uint8_t *owned_data, size_t len) {
    bp_bext_buf *b = (bp_bext_buf *)malloc(sizeof(bp_bext_buf));
    if (b == NULL) {
        free(owned_data);
        return 0;
    }
    b->data = owned_data;
    b->len = len;
    return (uint64_t)(uintptr_t)b;
}

void bp_bext_buf_take(uint64_t bid, uint8_t *dst, size_t cap) {
    if (bid == 0) { return; }
    bp_bext_buf *b = (bp_bext_buf *)(uintptr_t)bid;
    size_t n = b->len < cap ? b->len : cap;
    if (dst != NULL && n > 0 && b->data != NULL) {
        memcpy(dst, b->data, n);
    }
    free(b->data);
    free(b);
}

void bp_bext_buf_drop(uint64_t bid) {
    if (bid == 0) { return; }
    bp_bext_buf *b = (bp_bext_buf *)(uintptr_t)bid;
    free(b->data);
    free(b);
}

/* ---- Loaded extension handle & registry -------------------------------- */

typedef struct bp_bext_handle {
    void *so;
    char *path;
    char *name;
    char *version;
    uint8_t *manifest;
    size_t manifest_len;
    fn_bext_call p_call;
    fn_bext_call_bytes p_call_bytes;
    fn_bext_trap_code p_trap_code;
    fn_bext_trap_code p_cdylib_trap;
    fn_bext_trap_msg p_trap_msg;
    fn_bext_thread_enter p_thread_enter;
    fn_bext_thread_leave p_thread_leave;
    int closed;
    struct bp_bext_handle *next;
} bp_bext_handle;

static pthread_mutex_t g_bext_mu = PTHREAD_MUTEX_INITIALIZER;
static bp_bext_handle *g_bext_head = NULL;

static void bp_bext_set_err(uint8_t *err_buf, size_t ecap,
    int32_t *err_len_out, const char *msg) {
    if (msg == NULL) { msg = "bext error"; }
    size_t n = strlen(msg);
    if (n > ecap) { n = ecap; }
    if (err_buf != NULL && n > 0) { memcpy(err_buf, msg, n); }
    if (err_len_out != NULL) { *err_len_out = (int32_t)n; }
}

static int bp_bext_check_trap(bp_bext_handle *h, uint8_t *err_buf,
    size_t ecap, int32_t *err_len_out, int32_t *is_trap_out) {
    int32_t code = 0;
    if (h->p_trap_code != NULL) {
        code = h->p_trap_code();
    }
    if (code == 0 && h->p_cdylib_trap != NULL) {
        code = h->p_cdylib_trap();
    }
    if (code == 0) {
        return 0;
    }
    if (is_trap_out != NULL) { *is_trap_out = 1; }
    const char *tmsg = NULL;
    if (h->p_trap_msg != NULL) {
        tmsg = h->p_trap_msg();
    }
    char fallback[128];
    if (tmsg == NULL || tmsg[0] == '\0') {
        snprintf(fallback, sizeof(fallback),
            "Blood extension trap (code %d)", (int)code);
        tmsg = fallback;
    }
    bp_bext_set_err(err_buf, ecap, err_len_out, tmsg);
    return 1;
}

/* Extract a simple top-level JSON string value for key `"key":"value"`. */
static char *bp_bext_json_field(const uint8_t *buf, size_t len,
    const char *key) {
    if (buf == NULL || key == NULL) { return NULL; }
    size_t klen = strlen(key);
    if (len < klen + 4) { return NULL; }
    for (size_t i = 0; i + klen + 2 < len; i++) {
        if (buf[i] != '"') { continue; }
        if (memcmp(buf + i + 1, key, klen) != 0) { continue; }
        if (buf[i + 1 + klen] != '"') { continue; }
        size_t j = i + 2 + klen;
        while (j < len && (buf[j] == ' ' || buf[j] == '\t' || buf[j] == '\n'
            || buf[j] == '\r')) { j++; }
        if (j >= len || buf[j] != ':') { continue; }
        j++;
        while (j < len && (buf[j] == ' ' || buf[j] == '\t' || buf[j] == '\n'
            || buf[j] == '\r')) { j++; }
        if (j >= len || buf[j] != '"') { continue; }
        j++;
        size_t start = j;
        while (j < len && buf[j] != '"') {
            if (buf[j] == '\\' && j + 1 < len) { j += 2; } else { j++; }
        }
        size_t vlen = j - start;
        char *out = (char *)malloc(vlen + 1);
        if (out == NULL) { return NULL; }
        if (vlen > 0) { memcpy(out, buf + start, vlen); }
        out[vlen] = '\0';
        return out;
    }
    return NULL;
}

static int bp_bext_try_rt_prefix(void *so, bp_bext_handle *h,
    const char *prefix) {
    if (prefix == NULL || prefix[0] == '\0') { return 0; }
    size_t plen = strlen(prefix);
    if (plen > 96) { return 0; }
    char sym[160];

    snprintf(sym, sizeof(sym), "%s_last_trap_code", prefix);
    BP_BEXT_LOAD_SYM(so, h->p_trap_code, sym);
    if (h->p_trap_code == NULL) {
        return 0;
    }
    snprintf(sym, sizeof(sym), "%s_last_trap_msg", prefix);
    BP_BEXT_LOAD_SYM(so, h->p_trap_msg, sym);
    snprintf(sym, sizeof(sym), "%s_cdylib_last_trap", prefix);
    BP_BEXT_LOAD_SYM(so, h->p_cdylib_trap, sym);
    snprintf(sym, sizeof(sym), "%s_thread_enter", prefix);
    BP_BEXT_LOAD_SYM(so, h->p_thread_enter, sym);
    snprintf(sym, sizeof(sym), "%s_thread_leave", prefix);
    BP_BEXT_LOAD_SYM(so, h->p_thread_leave, sym);
    return 1;
}

static void bp_bext_resolve_runtime_syms(void *so, bp_bext_handle *h,
    const char *cpath, const char *rt_prefix) {
    if (bp_bext_try_rt_prefix(so, h, rt_prefix)) { return; }
    if (bp_bext_try_rt_prefix(so, h, h->name)) { return; }
    if (h->name != NULL && strncmp(h->name, "bext_", 5) != 0) {
        char prefixed[128];
        snprintf(prefixed, sizeof(prefixed), "bext_%s", h->name);
        if (bp_bext_try_rt_prefix(so, h, prefixed)) { return; }
    }
    /* Derive stem from filename: /dir/foo.bext.dylib -> foo */
    const char *slash = strrchr(cpath, '/');
    const char *base = slash != NULL ? slash + 1 : cpath;
    size_t blen = strlen(base);
    size_t slen = strlen(BP_BEXT_SUFFIX);
    if (blen > slen && strcmp(base + blen - slen, BP_BEXT_SUFFIX) == 0) {
        size_t stem_len = blen - slen;
        if (stem_len < 96) {
            char stem[100];
            memcpy(stem, base, stem_len);
            stem[stem_len] = '\0';
            if (bp_bext_try_rt_prefix(so, h, stem)) { return; }
        }
    }
    (void)bp_bext_try_rt_prefix(so, h, "blood");
}

static char *bp_bext_strdup(const char *s) {
    if (s == NULL) { return NULL; }
    size_t n = strlen(s);
    char *p = (char *)malloc(n + 1);
    if (p == NULL) { return NULL; }
    memcpy(p, s, n + 1);
    return p;
}

/* ---- Public FFI functions ---------------------------------------------- */

uint64_t bp_bext_suffix(uint8_t *dst, size_t cap) {
    const char *s = BP_BEXT_SUFFIX;
    size_t n = strlen(s);
    if (dst != NULL && cap > 0) {
        size_t cp = n < cap ? n : cap;
        memcpy(dst, s, cp);
    }
    return (uint64_t)n;
}

uint64_t bp_bext_open(const uint8_t *path, size_t plen, uint8_t *err_buf,
    size_t ecap, int32_t *err_len_out) {
    if (err_len_out != NULL) { *err_len_out = 0; }
    if (path == NULL || plen == 0) {
        bp_bext_set_err(err_buf, ecap, err_len_out, "empty extension path");
        return 0;
    }
    char *raw_path = (char *)malloc(plen + 1);
    if (raw_path == NULL) {
        bp_bext_set_err(err_buf, ecap, err_len_out, "out of memory");
        return 0;
    }
    memcpy(raw_path, path, plen);
    raw_path[plen] = '\0';

    char resolved_buf[PATH_MAX];
    const char *key_path = raw_path;
    if (realpath(raw_path, resolved_buf) != NULL) {
        key_path = resolved_buf;
    }

    pthread_mutex_lock(&g_bext_mu);
    for (bp_bext_handle *cur = g_bext_head; cur != NULL; cur = cur->next) {
        if (!cur->closed && cur->path != NULL
            && strcmp(cur->path, key_path) == 0) {
            pthread_mutex_unlock(&g_bext_mu);
            free(raw_path);
            return (uint64_t)(uintptr_t)cur;
        }
    }
    pthread_mutex_unlock(&g_bext_mu);

    void *so = dlopen(key_path, RTLD_LAZY | RTLD_LOCAL);
    if (so == NULL) {
        const char *de = dlerror();
        bp_bext_set_err(err_buf, ecap, err_len_out,
            de != NULL ? de : "dlopen failed");
        free(raw_path);
        return 0;
    }

    fn_bext_abi_version p_ver = NULL;
    fn_bext_manifest p_man = NULL;
    fn_bext_call p_call = NULL;
    fn_bext_call_bytes p_call_bytes = NULL;

    BP_BEXT_LOAD_SYM(so, p_ver, "bext_abi_version");
    BP_BEXT_LOAD_SYM(so, p_man, "bext_manifest");
    BP_BEXT_LOAD_SYM(so, p_call, "bext_call");
    BP_BEXT_LOAD_SYM(so, p_call_bytes, "bext_call_bytes");

    if (p_ver == NULL || p_man == NULL || p_call == NULL) {
        dlclose(so);
        free(raw_path);
        bp_bext_set_err(err_buf, ecap, err_len_out,
            "missing required bext v1 ABI symbols");
        return 0;
    }

    uint32_t abi = p_ver();
    if (abi != BP_BEXT_ABI_VERSION) {
        char msg[96];
        snprintf(msg, sizeof(msg),
            "unsupported bext ABI version %u (expected %u)",
            (unsigned)abi, (unsigned)BP_BEXT_ABI_VERSION);
        dlclose(so);
        free(raw_path);
        bp_bext_set_err(err_buf, ecap, err_len_out, msg);
        return 0;
    }

    size_t mcap = 4096;
    uint8_t *mbuf = (uint8_t *)malloc(mcap);
    if (mbuf == NULL) {
        dlclose(so);
        free(raw_path);
        bp_bext_set_err(err_buf, ecap, err_len_out, "out of memory");
        return 0;
    }
    int64_t mlen = p_man(mbuf, mcap);
    if (mlen > (int64_t)mcap) {
        if ((uint64_t)mlen > (uint64_t)BP_BEXT_MAX_BUF) {
            free(mbuf);
            dlclose(so);
            free(raw_path);
            bp_bext_set_err(err_buf, ecap, err_len_out,
                "bext manifest exceeds maximum size");
            return 0;
        }
        mcap = (size_t)mlen;
        uint8_t *grown = (uint8_t *)realloc(mbuf, mcap);
        if (grown == NULL) {
            free(mbuf);
            dlclose(so);
            free(raw_path);
            bp_bext_set_err(err_buf, ecap, err_len_out, "out of memory");
            return 0;
        }
        mbuf = grown;
        mlen = p_man(mbuf, mcap);
    }
    if (mlen <= 0 || mlen > (int64_t)mcap) {
        free(mbuf);
        dlclose(so);
        free(raw_path);
        bp_bext_set_err(err_buf, ecap, err_len_out,
            "bext_manifest() failed");
        return 0;
    }

    bp_bext_handle *h = (bp_bext_handle *)calloc(1, sizeof(bp_bext_handle));
    if (h == NULL) {
        free(mbuf);
        dlclose(so);
        free(raw_path);
        bp_bext_set_err(err_buf, ecap, err_len_out, "out of memory");
        return 0;
    }
    h->so = so;
    h->path = bp_bext_strdup(key_path);
    h->name = bp_bext_json_field(mbuf, (size_t)mlen, "name");
    h->version = bp_bext_json_field(mbuf, (size_t)mlen, "version");
    char *rt_prefix = bp_bext_json_field(mbuf, (size_t)mlen, "rt_prefix");
    h->manifest = mbuf;
    h->manifest_len = (size_t)mlen;
    h->p_call = p_call;
    h->p_call_bytes = p_call_bytes;
    bp_bext_resolve_runtime_syms(so, h, key_path, rt_prefix);
    free(rt_prefix);
    free(raw_path);

    if (h->p_thread_enter != NULL) {
        (void)h->p_thread_enter();
    }

    pthread_mutex_lock(&g_bext_mu);
    /* Double-check cache in case another thread raced open() on same path. */
    for (bp_bext_handle *cur = g_bext_head; cur != NULL; cur = cur->next) {
        if (!cur->closed && cur->path != NULL && h->path != NULL
            && strcmp(cur->path, h->path) == 0) {
            pthread_mutex_unlock(&g_bext_mu);
            dlclose(h->so);
            free(h->path);
            free(h->name);
            free(h->version);
            free(h->manifest);
            free(h);
            return (uint64_t)(uintptr_t)cur;
        }
    }
    h->next = g_bext_head;
    g_bext_head = h;
    pthread_mutex_unlock(&g_bext_mu);

    return (uint64_t)(uintptr_t)h;
}

uint64_t bp_bext_manifest_len(uint64_t hid) {
    if (hid == 0) { return 0; }
    bp_bext_handle *h = (bp_bext_handle *)(uintptr_t)hid;
    return (uint64_t)h->manifest_len;
}

void bp_bext_manifest_copy(uint64_t hid, uint8_t *dst, size_t cap) {
    if (hid == 0 || dst == NULL || cap == 0) { return; }
    bp_bext_handle *h = (bp_bext_handle *)(uintptr_t)hid;
    size_t n = h->manifest_len < cap ? h->manifest_len : cap;
    if (n > 0 && h->manifest != NULL) {
        memcpy(dst, h->manifest, n);
    }
}

int32_t bp_bext_has_bytes(uint64_t hid) {
    if (hid == 0) { return 0; }
    bp_bext_handle *h = (bp_bext_handle *)(uintptr_t)hid;
    return h->p_call_bytes != NULL ? 1 : 0;
}

static int64_t bp_bext_invoke_common(
    bp_bext_handle *h,
    int is_bytes,
    const uint8_t *fn_name, size_t fn_len,
    const uint8_t *in_ptr, size_t in_len,
    uint8_t *small_out, size_t small_cap,
    uint64_t *big_out_id,
    uint8_t *err_buf, size_t err_cap,
    int32_t *err_len_out,
    int32_t *is_trap_out) {
    if (big_out_id != NULL) { *big_out_id = 0; }
    if (err_len_out != NULL) { *err_len_out = 0; }
    if (is_trap_out != NULL) { *is_trap_out = 0; }

    if (h == NULL || h->closed) {
        bp_bext_set_err(err_buf, err_cap, err_len_out,
            "bext handle is closed");
        return -1;
    }
    fn_bext_call fn_ptr = is_bytes ? h->p_call_bytes : h->p_call;
    if (fn_ptr == NULL) {
        bp_bext_set_err(err_buf, err_cap, err_len_out,
            is_bytes ? "extension does not export bext_call_bytes"
                     : "extension does not export bext_call");
        return -1;
    }

    const uint8_t *safe_fn = fn_len > 0 ? fn_name : NULL;
    const uint8_t *safe_in = in_len > 0 ? in_ptr : NULL;
    uint8_t *safe_err = err_cap > 0 ? err_buf : NULL;
    uint8_t *safe_out = small_cap > 0 ? small_out : NULL;

    int64_t rc = fn_ptr(safe_fn, fn_len, safe_in, in_len,
        safe_out, small_cap, safe_err, err_cap);

    if (rc == 0) {
        if (bp_bext_check_trap(h, err_buf, err_cap, err_len_out, is_trap_out)) {
            return -1;
        }
        return 0;
    }
    if (rc < 0) {
        int64_t elen = -rc;
        if (elen > (int64_t)err_cap) { elen = (int64_t)err_cap; }
        if (err_len_out != NULL) { *err_len_out = (int32_t)elen; }
        return -1;
    }
    if ((uint64_t)rc <= (uint64_t)small_cap) {
        return rc;
    }

    /* Output exceeded small_out: auto-grow heap buffer and retry. */
    size_t cap = (size_t)rc;
    for (int attempt = 0; attempt < 4; attempt++) {
        if (cap > BP_BEXT_MAX_BUF) {
            bp_bext_set_err(err_buf, err_cap, err_len_out,
                "bext output exceeds maximum buffer limit");
            return -1;
        }
        uint8_t *heap = (uint8_t *)malloc(cap > 0 ? cap : 1);
        if (heap == NULL) {
            bp_bext_set_err(err_buf, err_cap, err_len_out,
                "out of memory allocating bext output buffer");
            return -1;
        }
        rc = fn_ptr(safe_fn, fn_len, safe_in, in_len,
            heap, cap, safe_err, err_cap);
        if (rc == 0) {
            free(heap);
            if (bp_bext_check_trap(h, err_buf, err_cap, err_len_out,
                is_trap_out)) {
                return -1;
            }
            return 0;
        }
        if (rc < 0) {
            free(heap);
            int64_t elen = -rc;
            if (elen > (int64_t)err_cap) { elen = (int64_t)err_cap; }
            if (err_len_out != NULL) { *err_len_out = (int32_t)elen; }
            return -1;
        }
        if ((uint64_t)rc <= (uint64_t)cap) {
            uint64_t bid = bp_bext_buf_wrap(heap, (size_t)rc);
            if (bid == 0) {
                bp_bext_set_err(err_buf, err_cap, err_len_out,
                    "out of memory wrapping bext output buffer");
                return -1;
            }
            if (big_out_id != NULL) { *big_out_id = bid; }
            return rc;
        }
        free(heap);
        cap = (size_t)rc;
    }
    bp_bext_set_err(err_buf, err_cap, err_len_out,
        "bext output buffer growth did not converge");
    return -1;
}

int64_t bp_bext_call_json(
    uint64_t hid,
    const uint8_t *fn_name, size_t fn_len,
    const uint8_t *args_json, size_t args_len,
    uint8_t *small_out, size_t small_cap,
    uint64_t *big_out_id,
    uint8_t *err_buf, size_t err_cap,
    int32_t *err_len_out,
    int32_t *is_trap_out) {
    if (hid == 0) {
        bp_bext_set_err(err_buf, err_cap, err_len_out, "null bext handle");
        return -1;
    }
    bp_bext_handle *h = (bp_bext_handle *)(uintptr_t)hid;
    return bp_bext_invoke_common(h, 0, fn_name, fn_len, args_json, args_len,
        small_out, small_cap, big_out_id, err_buf, err_cap, err_len_out,
        is_trap_out);
}

int64_t bp_bext_call_bytes(
    uint64_t hid,
    const uint8_t *fn_name, size_t fn_len,
    const uint8_t *in_bytes, size_t in_len,
    uint8_t *small_out, size_t small_cap,
    uint64_t *big_out_id,
    uint8_t *err_buf, size_t err_cap,
    int32_t *err_len_out,
    int32_t *is_trap_out) {
    if (hid == 0) {
        bp_bext_set_err(err_buf, err_cap, err_len_out, "null bext handle");
        return -1;
    }
    bp_bext_handle *h = (bp_bext_handle *)(uintptr_t)hid;
    return bp_bext_invoke_common(h, 1, fn_name, fn_len, in_bytes, in_len,
        small_out, small_cap, big_out_id, err_buf, err_cap, err_len_out,
        is_trap_out);
}

int32_t bp_bext_close(uint64_t hid) {
    if (hid == 0) { return 0; }
    bp_bext_handle *target = (bp_bext_handle *)(uintptr_t)hid;
    pthread_mutex_lock(&g_bext_mu);
    bp_bext_handle **pp = &g_bext_head;
    while (*pp != NULL) {
        if (*pp == target) {
            *pp = target->next;
            target->closed = 1;
            pthread_mutex_unlock(&g_bext_mu);
            if (target->so != NULL) { dlclose(target->so); }
            free(target->path);
            free(target->name);
            free(target->version);
            free(target->manifest);
            free(target);
            return 1;
        }
        pp = &(*pp)->next;
    }
    pthread_mutex_unlock(&g_bext_mu);
    return 0;
}

static int bp_json_append_byte(uint8_t **buf, size_t *len, size_t *cap,
    uint8_t c) {
    if (*len + 1 > *cap) {
        size_t ncap = (*cap == 0) ? 256 : (*cap * 2);
        uint8_t *nb = (uint8_t *)realloc(*buf, ncap);
        if (nb == NULL) { return 0; }
        *buf = nb;
        *cap = ncap;
    }
    (*buf)[(*len)++] = c;
    return 1;
}

static int bp_json_append_raw(uint8_t **buf, size_t *len, size_t *cap,
    const char *s) {
    while (*s != '\0') {
        if (!bp_json_append_byte(buf, len, cap, (uint8_t)*s++)) { return 0; }
    }
    return 1;
}

static int bp_json_append_str(uint8_t **buf, size_t *len, size_t *cap,
    const char *s) {
    if (!bp_json_append_byte(buf, len, cap, '"')) { return 0; }
    if (s != NULL) {
        for (const unsigned char *p = (const unsigned char *)s; *p != 0; p++) {
            unsigned char c = *p;
            if (c == '"' || c == '\\') {
                if (!bp_json_append_byte(buf, len, cap, '\\')) { return 0; }
                if (!bp_json_append_byte(buf, len, cap, c)) { return 0; }
            } else if (c == '\n') {
                if (!bp_json_append_raw(buf, len, cap, "\\n")) { return 0; }
            } else if (c == '\r') {
                if (!bp_json_append_raw(buf, len, cap, "\\r")) { return 0; }
            } else if (c == '\t') {
                if (!bp_json_append_raw(buf, len, cap, "\\t")) { return 0; }
            } else if (c < 0x20) {
                char esc[8];
                snprintf(esc, sizeof(esc), "\\u%04x", (unsigned)c);
                if (!bp_json_append_raw(buf, len, cap, esc)) { return 0; }
            } else {
                if (!bp_json_append_byte(buf, len, cap, c)) { return 0; }
            }
        }
    }
    return bp_json_append_byte(buf, len, cap, '"');
}

uint64_t bp_bext_loaded_json(uint8_t *small_out, size_t small_cap,
    uint64_t *big_out_id) {
    if (big_out_id != NULL) { *big_out_id = 0; }
    uint8_t *buf = NULL;
    size_t len = 0;
    size_t cap = 0;
    if (!bp_json_append_byte(&buf, &len, &cap, '[')) { return 0; }

    pthread_mutex_lock(&g_bext_mu);
    int first = 1;
    for (bp_bext_handle *cur = g_bext_head; cur != NULL; cur = cur->next) {
        if (cur->closed) { continue; }
        if (!first) {
            if (!bp_json_append_byte(&buf, &len, &cap, ',')) { break; }
        }
        first = 0;
        if (!bp_json_append_raw(&buf, &len, &cap, "{\"name\":")) { break; }
        if (!bp_json_append_str(&buf, &len, &cap,
            cur->name != NULL ? cur->name : "")) { break; }
        if (!bp_json_append_raw(&buf, &len, &cap, ",\"version\":")) { break; }
        if (!bp_json_append_str(&buf, &len, &cap,
            cur->version != NULL ? cur->version : "")) { break; }
        if (!bp_json_append_raw(&buf, &len, &cap, ",\"path\":")) { break; }
        if (!bp_json_append_str(&buf, &len, &cap,
            cur->path != NULL ? cur->path : "")) { break; }
        if (!bp_json_append_byte(&buf, &len, &cap, '}')) { break; }
    }
    pthread_mutex_unlock(&g_bext_mu);

    if (!bp_json_append_byte(&buf, &len, &cap, ']')) {
        free(buf);
        return 0;
    }

    if (len <= small_cap && small_out != NULL) {
        memcpy(small_out, buf, len);
        free(buf);
        return (uint64_t)len;
    }
    uint64_t bid = bp_bext_buf_wrap(buf, len);
    if (bid == 0) { return 0; }
    if (big_out_id != NULL) { *big_out_id = bid; }
    return (uint64_t)len;
}
