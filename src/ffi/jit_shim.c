/* Minimal W^X executable code buffer + call shim for bpython's hot-loop JIT.
 * Zero external library dependencies; compiles cleanly under
 * -std=c11 -Wall -Wextra -Wpedantic -Werror on macOS arm64 and Linux x86_64.
 */
#define _GNU_SOURCE
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#endif

#ifndef MAP_ANONYMOUS
#define MAP_ANONYMOUS MAP_ANON
#endif

#define BP_JIT_MAX_CODE_BYTES (65536u)

static _Atomic int64_t g_jit_live_allocs = 0;
static _Atomic int64_t g_jit_live_bytes = 0;

int64_t bp_jit_live_allocs(void) {
    return atomic_load_explicit(&g_jit_live_allocs, memory_order_relaxed);
}

int64_t bp_jit_live_bytes(void) {
    return atomic_load_explicit(&g_jit_live_bytes, memory_order_relaxed);
}

int32_t bp_jit_arch(void) {
#if defined(__aarch64__) || defined(_M_ARM64)
    return 1;
#elif defined(__x86_64__) || defined(_M_X64)
    return 2;
#else
    return 0;
#endif
}

static size_t bp_jit_round_page(uint64_t len) {
    long ps = sysconf(_SC_PAGESIZE);
    size_t page = (ps > 0) ? (size_t)ps : 4096u;
    size_t sz = (size_t)len;
    if (sz == 0u) sz = 1u;
    return (sz + page - 1u) & ~(page - 1u);
}

uint64_t bp_jit_alloc(const uint8_t *code, uint64_t len) {
    if (code == NULL || len == 0u || len > BP_JIT_MAX_CODE_BYTES) {
        return 0u;
    }
    size_t sz = bp_jit_round_page(len);
#if defined(__APPLE__) && defined(MAP_JIT)
    void *p = mmap(NULL, sz, PROT_READ | PROT_WRITE | PROT_EXEC,
        MAP_PRIVATE | MAP_ANONYMOUS | MAP_JIT, -1, 0);
    if (p == MAP_FAILED) {
        return 0u;
    }
#if defined(__aarch64__)
    pthread_jit_write_protect_np(0);
#endif
    memcpy(p, code, (size_t)len);
#if defined(__aarch64__)
    pthread_jit_write_protect_np(1);
#endif
    sys_icache_invalidate(p, (size_t)len);
    atomic_fetch_add_explicit(&g_jit_live_allocs, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_jit_live_bytes, (int64_t)sz, memory_order_relaxed);
    return (uint64_t)(uintptr_t)p;
#else
    void *p = mmap(NULL, sz, PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) {
        return 0u;
    }
    memcpy(p, code, (size_t)len);
    if (mprotect(p, sz, PROT_READ | PROT_EXEC) != 0) {
        munmap(p, sz);
        return 0u;
    }
#if defined(__GNUC__) || defined(__clang__)
    __builtin___clear_cache((char *)p, (char *)p + (size_t)len);
#endif
    atomic_fetch_add_explicit(&g_jit_live_allocs, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_jit_live_bytes, (int64_t)sz, memory_order_relaxed);
    return (uint64_t)(uintptr_t)p;
#endif
}

void bp_jit_free(uint64_t addr, uint64_t len) {
    if (addr == 0u || len == 0u || len > BP_JIT_MAX_CODE_BYTES) {
        return;
    }
    size_t sz = bp_jit_round_page(len);
    (void)munmap((void *)(uintptr_t)addr, sz);
    atomic_fetch_sub_explicit(&g_jit_live_allocs, 1, memory_order_relaxed);
    atomic_fetch_sub_explicit(&g_jit_live_bytes, (int64_t)sz, memory_order_relaxed);
}

typedef int64_t (*bp_jit_fn_t)(int64_t *regs, int64_t *aux);

int64_t bp_jit_call(uint64_t fn_addr, int64_t *regs, uint64_t nregs,
    int64_t *aux, uint64_t naux) {
    (void)nregs;
    (void)naux;
    if (fn_addr == 0u) {
        return 1;
    }
    bp_jit_fn_t fn;
    uintptr_t raw = (uintptr_t)fn_addr;
    memcpy(&fn, &raw, sizeof(fn));
    return fn(regs, aux);
}

int64_t bp_jit_call_buf(uint64_t fn_addr, int64_t *regs, uint64_t nregs,
    int64_t *aux, uint64_t naux, const uint64_t *buf1, uint64_t n1,
    const uint64_t *buf2, uint64_t n2) {
    (void)nregs;
    (void)n1;
    (void)n2;
    if (fn_addr == 0u || naux < 6u) {
        return 1;
    }
    aux[4] = (int64_t)(uintptr_t)buf1;
    if (n2 > 0u) {
        aux[5] = (int64_t)(uintptr_t)buf2;
    }
    bp_jit_fn_t fn;
    uintptr_t raw = (uintptr_t)fn_addr;
    memcpy(&fn, &raw, sizeof(fn));
    return fn(regs, aux);
}
