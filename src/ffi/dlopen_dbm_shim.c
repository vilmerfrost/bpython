/*
 * dlopen table for `_gdbm` (libgdbm) and `_dbm` (libgdbm_compat, or the ndbm
 * of macOS).
 *
 * The libraries load at import time, so bpython has no build-time or
 * link-time dependency on GPL code. Everything else is in
 * `src/modules/dbm_mod.blood`, which also keeps two threads from using one
 * database at the same time.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* gdbm counts bytes in an `int`, the ndbm of macOS in a `size_t`. With `pad`
 * at 0, both read the same number on a 64-bit little-endian host. */
typedef struct { void *p; int32_t n; int32_t pad; } bp_datum;

enum { OPEN, CLOSE, FETCH, STORE, DELETE, FIRST, NEXT, ERROR, EXISTS, SYNC, REORGANIZE,
       STRERROR, N_SYMS };
enum { GDBM, NDBM };
#define CLEARERR EXISTS /* The last entry of ndbm. */

static const char *const g_names[2][N_SYMS] = {
    { "gdbm_open", "gdbm_close", "gdbm_fetch", "gdbm_store", "gdbm_delete", "gdbm_firstkey",
      "gdbm_nextkey", "gdbm_errno_location", "gdbm_exists", "gdbm_sync", "gdbm_reorganize",
      "gdbm_strerror" },
    { "dbm_open", "dbm_close", "dbm_fetch", "dbm_store", "dbm_delete", "dbm_firstkey",
      "dbm_nextkey", "dbm_error", "dbm_clearerr" },
};

/* A NULL path means the libraries that are already loaded. */
static const char *const g_paths[2][5] = {
#ifdef __APPLE__
    { "libgdbm.dylib", "/opt/homebrew/lib/libgdbm.dylib", "/usr/local/lib/libgdbm.dylib", "" },
    { "libgdbm_compat.dylib", "/opt/homebrew/lib/libgdbm_compat.dylib",
      "/usr/local/lib/libgdbm_compat.dylib", NULL, "" },
#else
    { "libgdbm.so.6", "libgdbm.so", "libgdbm.so.5", "libgdbm.so.4", "" },
    { "libgdbm_compat.so.4", "libgdbm_compat.so", "libgdbm_compat.so.3", "" },
#endif
};

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_state[2]; /* 0 = not tried, 1 = loaded, -1 = not there */
static void (*g_sym[2][N_SYMS])(void);
static const int *g_gdbm_version = NULL;

#define CALL(kind, i, ret, ...) ((ret (*)(__VA_ARGS__))g_sym[kind][i])

static int load(int kind) {
    void *so = NULL;
    for (int i = 0; so == NULL; i++) {
        const char *path = g_paths[kind][i];
        if (path != NULL && path[0] == '\0') { return -1; }
        so = dlopen(path, RTLD_LAZY | RTLD_LOCAL);
    }
    for (int i = 0; i < N_SYMS && g_names[kind][i] != NULL; i++) {
        void *s = dlsym(so, g_names[kind][i]);
        if (s == NULL) { return -1; }
        memcpy(&g_sym[kind][i], &s, sizeof(s));
    }
    if (kind == GDBM) { g_gdbm_version = dlsym(so, "gdbm_version_number"); }
    return 1;
}

/* Returns 1 when the library is there. */
int32_t bp_dbm_load(int32_t kind, int32_t *ver3) {
    pthread_mutex_lock(&g_mu);
    if (g_state[kind] == 0) { g_state[kind] = load(kind); }
    int ok = g_state[kind] == 1;
    pthread_mutex_unlock(&g_mu);
    if (ok && kind == GDBM && g_gdbm_version != NULL) {
        memcpy(ver3, g_gdbm_version, 3 * sizeof(int));
    }
    return ok;
}

/* Stores the error of the library and `errno`, and clears the first one. */
static int32_t failed(int kind, void *db, int32_t *err2) {
    err2[1] = errno;
    if (kind == GDBM) {
        err2[0] = *CALL(GDBM, ERROR, int *, void)();
    } else {
        err2[0] = CALL(NDBM, ERROR, int, void *)(db);
        (void)CALL(NDBM, CLEARERR, int, void *)(db);
    }
    return -1;
}

uint64_t bp_dbm_open(int32_t kind, const char *path, int32_t flags, int32_t mode, int32_t *err2) {
    void *db;
    errno = 0;
    if (kind == GDBM) {
        *CALL(GDBM, ERROR, int *, void)() = 0;
        db = CALL(GDBM, OPEN, void *, const char *, int, int, int, void (*)(const char *))(
            path, 0, flags, mode, NULL);
        if (db == NULL) { (void)failed(GDBM, NULL, err2); }
    } else {
        db = CALL(NDBM, OPEN, void *, const char *, int, int)(path, flags, mode);
        if (db == NULL) { err2[1] = errno; }
    }
    return (uint64_t)(uintptr_t)db;
}

void bp_dbm_close(int32_t kind, void *db) { CALL(kind, CLOSE, void, void *)(db); }

static bp_datum datum(const uint8_t *p, size_t n) {
    return (bp_datum){ n > 0 ? (void *)(uintptr_t)p : (void *)"", (int32_t)n, 0 };
}

/* Returns 1 with the address and length in `out2`, or 0. */
static int32_t found(bp_datum d, uint64_t *out2) {
    out2[0] = (uint64_t)(uintptr_t)d.p;
    out2[1] = d.p != NULL && d.n > 0 ? (uint64_t)d.n : 0;
    return d.p != NULL;
}

/* Returns 1 when found, 0 when missing and -1 with `err2`. */
int32_t bp_dbm_fetch(int32_t kind, void *db, const uint8_t *key, size_t n, uint64_t *out2,
                     int32_t *err2) {
    errno = 0;
    if (found(CALL(kind, FETCH, bp_datum, void *, bp_datum)(db, datum(key, n)), out2)) { return 1; }
    return kind == GDBM ? failed(GDBM, db, err2) : 0;
}

int32_t bp_dbm_first(int32_t kind, void *db, uint64_t *out2) {
    return found(CALL(kind, FIRST, bp_datum, void *)(db), out2);
}

/* ndbm keeps its own place and ignores the previous key. */
int32_t bp_dbm_next(int32_t kind, void *db, const uint8_t *prev, size_t n, uint64_t *out2) {
    return found(kind == GDBM ? CALL(GDBM, NEXT, bp_datum, void *, bp_datum)(db, datum(prev, n))
                              : CALL(NDBM, NEXT, bp_datum, void *)(db), out2);
}

/* Copies what the last call found. The caller of gdbm owns that memory. */
void bp_dbm_take(int32_t kind, void *src, uint8_t *dst, size_t n) {
    if (n > 0) { memcpy(dst, src, n); }
    if (kind == GDBM) { free(src); }
}

/* Returns 0, 1 when the key exists and may not change, or -1 with `err2`. */
int32_t bp_dbm_store(int32_t kind, void *db, const uint8_t *key, size_t n, const uint8_t *val,
                     size_t vn, int32_t replace, int32_t *err2) {
    errno = 0;
    int rc = CALL(kind, STORE, int, void *, bp_datum, bp_datum, int)(
        db, datum(key, n), datum(val, vn), replace);
    return rc < 0 ? failed(kind, db, err2) : rc;
}

int32_t bp_dbm_delete(int32_t kind, void *db, const uint8_t *key, size_t n, int32_t *err2) {
    errno = 0;
    int rc = CALL(kind, DELETE, int, void *, bp_datum)(db, datum(key, n));
    return rc < 0 ? failed(kind, db, err2) : 0;
}

int32_t bp_gdbm_exists(void *db, const uint8_t *key, size_t n) {
    return CALL(GDBM, EXISTS, int, void *, bp_datum)(db, datum(key, n)) != 0;
}

void bp_gdbm_sync(void *db) { (void)CALL(GDBM, SYNC, int, void *)(db); }

int32_t bp_gdbm_reorganize(void *db, int32_t *err2) {
    errno = 0;
    return CALL(GDBM, REORGANIZE, int, void *)(db) < 0 ? failed(GDBM, db, err2) : 0;
}

/* Returns the length of the message in `out`. */
size_t bp_gdbm_strerror(int32_t code, uint8_t *out, size_t cap) {
    const char *s = CALL(GDBM, STRERROR, const char *, int)(code);
    size_t n = s != NULL ? strlen(s) : 0;
    if (n > cap) { n = cap; }
    if (n > 0) { memcpy(out, s, n); }
    return n;
}
