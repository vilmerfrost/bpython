/*
 * Runtime loading for libraries that a clean host may not have.
 *
 * A shim defines one BP_OPT_<LIB> name after the library's own headers and
 * then includes this file. Calls keep their usual spelling and types: the
 * generated macros in optlib_syms.h send them through dlsym pointers. So the
 * binary has no load command for the library, starts without it, and the
 * Python module raises ModuleNotFoundError when bp_opt_load() returns 0.
 *
 * macOS ships every library except OpenSSL in /usr/lib, so only OpenSSL is
 * loaded at run time there. The other shims link directly.
 *
 * Paths are bare SONAMEs on Linux (the loader's trusted search) and absolute
 * on macOS, where a bare name could load from the working directory. Never
 * list /usr/lib/libssl.dylib or libcrypto.dylib: macOS aborts the process.
 */
#ifndef BP_OPTLIB_H
#define BP_OPTLIB_H

#include <dlfcn.h>
#include <pthread.h>
#include <stddef.h>
#include <string.h>

typedef struct {
    const char *name;
    void *slot; /* address of the function or data pointer to fill */
    int optional;
} bp_opt_sym_t;

#define BP_OPT_DECL(n) static __typeof__(n) *bp_opt_p_##n;
#define BP_OPT_ROW(n) { #n, &bp_opt_p_##n, 0 },
#define BP_OPT_ROW_OPTIONAL(n) { #n, &bp_opt_p_##n, 1 },

#include "optlib_syms.h"

#ifdef __APPLE__
#define BP_OPT_OSSL(lib, major) \
    "/opt/homebrew/lib/" lib "." major ".dylib", \
    "/opt/homebrew/opt/openssl@" major "/lib/" lib "." major ".dylib", \
    "/usr/local/lib/" lib "." major ".dylib", \
    "/usr/local/opt/openssl@" major "/lib/" lib "." major ".dylib", \
    "/opt/local/lib/" lib "." major ".dylib", \
    "/opt/local/libexec/openssl" major "/lib/" lib "." major ".dylib"
#else
#define BP_OPT_OSSL(lib, major) lib ".so." major
#endif

static const char *const bp_opt_paths[] = {
#if defined(BP_OPT_ZLIB)
#ifdef __APPLE__
    "/usr/lib/libz.1.dylib", "/usr/lib/libz.dylib",
#else
    "libz.so.1",
#endif
#elif defined(BP_OPT_BZ2)
#ifdef __APPLE__
    "/usr/lib/libbz2.1.0.dylib", "/usr/lib/libbz2.dylib",
#else
    "libbz2.so.1.0", "libbz2.so.1",
#endif
#elif defined(BP_OPT_LZMA)
#ifdef __APPLE__
    "/usr/lib/liblzma.5.dylib", "/usr/lib/liblzma.dylib",
#else
    "liblzma.so.5",
#endif
#elif defined(BP_OPT_EXPAT)
#ifdef __APPLE__
    "/usr/lib/libexpat.1.dylib", "/usr/lib/libexpat.dylib",
#else
    "libexpat.so.1",
#endif
#elif defined(BP_OPT_SQLITE3)
#ifdef __APPLE__
    "/usr/lib/libsqlite3.dylib",
#else
    "libsqlite3.so.0",
#endif
#elif defined(BP_OPT_CURSES)
#ifdef __APPLE__
    "/usr/lib/libpanel.5.4.dylib", "/usr/lib/libpanel.dylib",
#else
    "libpanelw.so.6", /* depends on libncursesw and libtinfo */
#endif
#elif defined(BP_OPT_SSL)
    BP_OPT_OSSL("libssl", "4"), BP_OPT_OSSL("libssl", "3"),
#elif defined(BP_OPT_CRYPTO)
    BP_OPT_OSSL("libcrypto", "4"), BP_OPT_OSSL("libcrypto", "3"),
#endif
};

static pthread_once_t bp_opt_once = PTHREAD_ONCE_INIT;
static int bp_opt_ready;

/* dlsym on a handle also searches the library's own dependencies. */
static int bp_opt_bind(void *so) {
    for (size_t i = 0; i < sizeof(bp_opt_syms) / sizeof(bp_opt_syms[0]); i++) {
        void *p = dlsym(so, bp_opt_syms[i].name);
        if (p == NULL && !bp_opt_syms[i].optional) return 0;
        memcpy(bp_opt_syms[i].slot, &p, sizeof(p));
    }
    return 1;
}

static void bp_opt_init(void) {
    for (size_t i = 0; i < sizeof(bp_opt_paths) / sizeof(bp_opt_paths[0]); i++) {
        void *so = dlopen(bp_opt_paths[i], RTLD_LAZY | RTLD_LOCAL);
        if (so == NULL) continue;
        if (bp_opt_bind(so)) {
            bp_opt_ready = 1;
            return;
        }
        dlclose(so);
    }
}

/* 1 when the library and all required symbols are present. Loads once. */
static int bp_opt_load(void) {
    pthread_once(&bp_opt_once, bp_opt_init);
    return bp_opt_ready;
}

#endif
