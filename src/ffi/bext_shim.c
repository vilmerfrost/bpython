/*
 * Minimal C11 dlopen, raw-buffer, and 9-arg indirect-call host shim for:
 *   - Blood Native Shared-Library Extensions (`bext` v1 ABI)
 *   - Pure-Blood `_ctypes` core seam (`CDLL`, buffers, integer/pointer FFI)
 *
 * Registry, JSON manifest parsing, loaded-module listing, runtime-symbol
 * prefix resolution, and buffer growth live in pure Blood (`bext_mod.blood`,
 * `ctypes_mod.blood`).
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <limits.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static pthread_mutex_t g_seam_slot_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_seam_reg_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_seam_slots[8] = {0, 0, 0, 0, 0, 0, 0, 0};

void bp_seam_lock(void) { pthread_mutex_lock(&g_seam_reg_mu); }
void bp_seam_unlock(void) { pthread_mutex_unlock(&g_seam_reg_mu); }

static void bp_set_err(uint8_t *err_buf, size_t ecap,
    int32_t *err_len_out, const char *msg) {
    if (msg == NULL) { msg = "ffi error"; }
    size_t n = strlen(msg);
    if (n > ecap) { n = ecap; }
    if (err_buf != NULL && n > 0) { memcpy(err_buf, msg, n); }
    if (err_len_out != NULL) { *err_len_out = (int32_t)n; }
}

/* ---- Thread-safe opaque slot storage for std.hot handles --------------- */

uint64_t bp_seam_slot_get(uint32_t idx) {
    if (idx >= 8u) { return 0; }
    pthread_mutex_lock(&g_seam_slot_mu);
    uint64_t v = g_seam_slots[idx];
    pthread_mutex_unlock(&g_seam_slot_mu);
    return v;
}

uint64_t bp_seam_slot_cas(uint32_t idx, uint64_t expected, uint64_t desired) {
    if (idx >= 8u) { return 0; }
    pthread_mutex_lock(&g_seam_slot_mu);
    uint64_t cur = g_seam_slots[idx];
    if (cur == expected) {
        g_seam_slots[idx] = desired;
        cur = desired;
    }
    pthread_mutex_unlock(&g_seam_slot_mu);
    return cur;
}

/* ---- Dynamic library loader (`dlopen`/`dlsym`/`dlclose`) --------------- */

uint64_t bp_dl_open(const uint8_t *path, size_t plen, int32_t flags,
    uint8_t *err_buf, size_t ecap, int32_t *err_len_out) {
    if (err_len_out != NULL) { *err_len_out = 0; }
    int mode = RTLD_LAZY | ((flags & 1) ? RTLD_GLOBAL : RTLD_LOCAL);
    void *so = NULL;
    if (path == NULL || plen == 0) {
        so = dlopen(NULL, mode);
    } else {
        char *cpath = (char *)malloc(plen + 1);
        if (cpath == NULL) {
            bp_set_err(err_buf, ecap, err_len_out, "out of memory");
            return 0;
        }
        memcpy(cpath, path, plen);
        cpath[plen] = '\0';
        so = dlopen(cpath, mode);
        free(cpath);
    }
    if (so == NULL) {
        const char *de = dlerror();
        bp_set_err(err_buf, ecap, err_len_out, de != NULL ? de : "dlopen failed");
        return 0;
    }
    return (uint64_t)(uintptr_t)so;
}

int32_t bp_dl_close(uint64_t handle) {
    if (handle == 0) { return 0; }
    return dlclose((void *)(uintptr_t)handle) == 0 ? 0 : -1;
}

uint64_t bp_dl_sym(uint64_t handle, const uint8_t *name, size_t nlen,
    uint8_t *err_buf, size_t ecap, int32_t *err_len_out) {
    if (err_len_out != NULL) { *err_len_out = 0; }
    if (name == NULL || nlen == 0) {
        bp_set_err(err_buf, ecap, err_len_out, "empty symbol name");
        return 0;
    }
    char *cname = (char *)malloc(nlen + 1);
    if (cname == NULL) {
        bp_set_err(err_buf, ecap, err_len_out, "out of memory");
        return 0;
    }
    memcpy(cname, name, nlen);
    cname[nlen] = '\0';
    (void)dlerror();
    void *sym = dlsym(handle == 0 ? RTLD_DEFAULT : (void *)(uintptr_t)handle,
        cname);
    const char *de = dlerror();
    free(cname);
    if (sym == NULL && de != NULL) {
        bp_set_err(err_buf, ecap, err_len_out, de);
        return 0;
    }
    if (sym == NULL) {
        bp_set_err(err_buf, ecap, err_len_out, "symbol not found");
        return 0;
    }
    return (uint64_t)(uintptr_t)sym;
}

uint64_t bp_dl_realpath(const uint8_t *path, size_t plen,
    uint8_t *dst, size_t cap) {
    if (path == NULL || plen == 0 || dst == NULL || cap == 0) { return 0; }
    char *raw = (char *)malloc(plen + 1);
    if (raw == NULL) { return 0; }
    memcpy(raw, path, plen);
    raw[plen] = '\0';
    char resolved[PATH_MAX];
    const char *res = realpath(raw, resolved);
    const char *out = (res != NULL) ? res : raw;
    size_t n = strlen(out);
    size_t cp = n < cap ? n : cap;
    memcpy(dst, out, cp);
    free(raw);
    return (uint64_t)cp;
}

/* ---- Native memory buffer primitives for `_ctypes` --------------------- */

uint64_t bp_mem_alloc(uint64_t size) {
    size_t n = size == 0 ? 1u : (size_t)size;
    void *p = calloc(1u, n);
    return (uint64_t)(uintptr_t)p;
}

void bp_mem_free(uint64_t addr) {
    if (addr != 0) { free((void *)(uintptr_t)addr); }
}

void bp_mem_read(uint64_t addr, uint8_t *dst, size_t len) {
    if (addr != 0 && dst != NULL && len > 0) {
        memcpy(dst, (const void *)(uintptr_t)addr, len);
    }
}

void bp_mem_write(uint64_t addr, const uint8_t *src, size_t len) {
    if (addr != 0 && src != NULL && len > 0) {
        memcpy((void *)(uintptr_t)addr, src, len);
    }
}

uint64_t bp_mem_cstr_len(uint64_t addr, uint64_t max_len) {
    if (addr == 0 || max_len == 0) { return 0; }
    return (uint64_t)strnlen((const char *)(uintptr_t)addr, (size_t)max_len);
}

/* ---- 9-arg integer/pointer indirect C ABI call ------------------------- */

typedef uint64_t (*bp_fn0)(void);
typedef uint64_t (*bp_fn1)(uint64_t);
typedef uint64_t (*bp_fn2)(uint64_t, uint64_t);
typedef uint64_t (*bp_fn3)(uint64_t, uint64_t, uint64_t);
typedef uint64_t (*bp_fn4)(uint64_t, uint64_t, uint64_t, uint64_t);
typedef uint64_t (*bp_fn5)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
typedef uint64_t (*bp_fn6)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
    uint64_t);
typedef uint64_t (*bp_fn7)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
    uint64_t, uint64_t);
typedef uint64_t (*bp_fn8)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
    uint64_t, uint64_t, uint64_t);
typedef uint64_t (*bp_fn9)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
    uint64_t, uint64_t, uint64_t, uint64_t);

uint64_t bp_ffi_call9(uint64_t fn_addr, uint32_t nargs,
    uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
    uint64_t a5, uint64_t a6, uint64_t a7, uint64_t a8) {
    if (fn_addr == 0) { return 0; }
    switch (nargs) {
        case 0: return ((bp_fn0)(uintptr_t)fn_addr)();
        case 1: return ((bp_fn1)(uintptr_t)fn_addr)(a0);
        case 2: return ((bp_fn2)(uintptr_t)fn_addr)(a0, a1);
        case 3: return ((bp_fn3)(uintptr_t)fn_addr)(a0, a1, a2);
        case 4: return ((bp_fn4)(uintptr_t)fn_addr)(a0, a1, a2, a3);
        case 5: return ((bp_fn5)(uintptr_t)fn_addr)(a0, a1, a2, a3, a4);
        case 6: return ((bp_fn6)(uintptr_t)fn_addr)(a0, a1, a2, a3, a4, a5);
        case 7: return ((bp_fn7)(uintptr_t)fn_addr)(a0, a1, a2, a3, a4, a5, a6);
        case 8: return ((bp_fn8)(uintptr_t)fn_addr)(a0, a1, a2, a3, a4, a5, a6,
            a7);
        case 9: return ((bp_fn9)(uintptr_t)fn_addr)(a0, a1, a2, a3, a4, a5, a6,
            a7, a8);
        default: return 0;
    }
}

/* ---- Minimal `bext` v1 slice-forwarding trampolines -------------------- */

typedef int64_t (*fn_bext_manifest)(uint8_t *, size_t);
typedef int64_t (*fn_bext_call)(
    const uint8_t *, size_t, const uint8_t *, size_t,
    uint8_t *, size_t, uint8_t *, size_t);
typedef int32_t (*fn_bext_trap_code)(void);
typedef const char *(*fn_bext_trap_msg)(void);

int64_t bp_bext_manifest_call(uint64_t fn_addr, uint8_t *out, size_t cap) {
    if (fn_addr == 0) { return -1; }
    fn_bext_manifest p = (fn_bext_manifest)(uintptr_t)fn_addr;
    return p(cap > 0 ? out : NULL, cap);
}

int64_t bp_bext_invoke_once(uint64_t fn_addr,
    const uint8_t *fn_name, size_t fn_len,
    const uint8_t *in_ptr, size_t in_len,
    uint8_t *out_ptr, size_t out_cap,
    uint8_t *err_buf, size_t err_cap) {
    if (fn_addr == 0) { return -1; }
    fn_bext_call p = (fn_bext_call)(uintptr_t)fn_addr;
    return p(
        fn_len > 0 ? fn_name : NULL, fn_len,
        in_len > 0 ? in_ptr : NULL, in_len,
        out_cap > 0 ? out_ptr : NULL, out_cap,
        err_cap > 0 ? err_buf : NULL, err_cap);
}

int32_t bp_bext_trap_check(uint64_t p_code, uint64_t p_cdylib, uint64_t p_msg,
    uint8_t *err_buf, size_t ecap, int32_t *err_len_out) {
    int32_t code = 0;
    if (p_code != 0) { code = ((fn_bext_trap_code)(uintptr_t)p_code)(); }
    if (code == 0 && p_cdylib != 0) {
        code = ((fn_bext_trap_code)(uintptr_t)p_cdylib)();
    }
    if (code == 0) { return 0; }
    const char *tmsg = p_msg != 0
        ? ((fn_bext_trap_msg)(uintptr_t)p_msg)() : NULL;
    char fallback[96];
    if (tmsg == NULL || tmsg[0] == '\0') {
        snprintf(fallback, sizeof(fallback),
            "Blood extension trap (code %d)", (int)code);
        tmsg = fallback;
    }
    bp_set_err(err_buf, ecap, err_len_out, tmsg);
    return 1;
}
