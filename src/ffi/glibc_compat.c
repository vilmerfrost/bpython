/*
 * Keeps the binary usable on glibc older than the build host's.
 *
 * glibc 2.35 and 2.38 gave hypot and fmod new symbol versions that differ
 * only in the obsolete SVID error hook. A build on a newer host would bind to
 * them and refuse to start on an older one. These definitions take over every
 * call in the binary and forward to the original versions in libm.
 *
 * A .symver alias does not work here: the linker resolves fmod@GLIBC_2.2.5 to
 * the definition in this file, and the call never returns.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdlib.h>
#include <string.h>

#if defined(__GLIBC__) && defined(__x86_64__)
#define BP_GLIBC_BASE "GLIBC_2.2.5"
#elif defined(__GLIBC__) && defined(__aarch64__)
#define BP_GLIBC_BASE "GLIBC_2.17"
#endif

#ifdef BP_GLIBC_BASE
typedef double (*bp_math2_fn)(double, double);
static bp_math2_fn bp_base_fmod;
static bp_math2_fn bp_base_hypot;

/* Runs before main, so no thread can see an unset pointer. */
__attribute__((constructor)) static void bp_bind_math(void) {
    void *f = dlvsym(RTLD_NEXT, "fmod", BP_GLIBC_BASE);
    void *h = dlvsym(RTLD_NEXT, "hypot", BP_GLIBC_BASE);
    if (f == NULL || h == NULL) abort();
    memcpy(&bp_base_fmod, &f, sizeof(f));
    memcpy(&bp_base_hypot, &h, sizeof(h));
}

double fmod(double x, double y);
double hypot(double x, double y);
double fmod(double x, double y) { return bp_base_fmod(x, y); }
double hypot(double x, double y) { return bp_base_hypot(x, y); }
#else
typedef int bp_glibc_compat_unused;
#endif
