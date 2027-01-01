#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#ifdef __linux__
#include <linux/futex.h>
#endif
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#ifdef __APPLE__
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/mach_vm.h>
#include <mach/shared_region.h>
#include <sys/event.h>
#include <uuid/uuid.h>
#endif
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

_Static_assert(sizeof(pthread_t) <= sizeof(uintptr_t),
    "pthread_t must fit in uintptr_t");

static _Atomic int32_t g_main_os_tid = 0;
#ifdef __APPLE__
static _Atomic uintptr_t g_main_pthread = 0;
#endif
static _Atomic int g_main_tid_set = 0;
static _Atomic int g_wake_sig_num = 0;
static _Atomic uint64_t g_shim_sig_pending = 0;
static _Atomic uint64_t g_shim_sig_seq = 0;
static _Atomic uint64_t g_main_wake_seq = 0;
static _Atomic uint32_t g_sig_futex = 0;
static _Atomic int g_sig_wakeup_fd = -1;
static _Atomic int g_sig_wakeup_warn = 1;
static _Atomic int g_sig_wakeup_err = 0;
static pthread_mutex_t g_env_mu = PTHREAD_MUTEX_INITIALIZER;
#if !(defined(__linux__) && defined(SYS_futex))
static pthread_mutex_t g_sig_wait_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_sig_wait_cv = PTHREAD_COND_INITIALIZER;
#endif

void bp_env_lock(void) { pthread_mutex_lock(&g_env_mu); }
void bp_env_unlock(void) { pthread_mutex_unlock(&g_env_mu); }
void bp_env_reinit_child(void) {
    pthread_mutex_init(&g_env_mu, NULL);
#if !(defined(__linux__) && defined(SYS_futex))
    pthread_mutex_init(&g_sig_wait_mu, NULL);
    pthread_cond_init(&g_sig_wait_cv, NULL);
#endif
}

static int bp_wake_sig(void) {
#ifdef SIGRTMIN
    return SIGRTMIN + 2;
#else
    return SIGURG;
#endif
}

static int32_t bp_cur_os_tid(void) {
#if defined(__APPLE__)
    uint64_t tid = 0;
    pthread_threadid_np(NULL, &tid);
    return (int32_t)tid;
#elif defined(SYS_gettid)
    return (int32_t)syscall(SYS_gettid);
#else
    return (int32_t)getpid();
#endif
}

static void bp_wake_handler(int sig) {
    (void)sig;
}

static void bp_alrm_handler(int sig) {
    int saved_errno = errno;
    if (sig < 1 || sig >= 65) {
        errno = saved_errno;
        return;
    }
    atomic_fetch_or_explicit(&g_shim_sig_pending,
        1ULL << (unsigned)(sig - 1), memory_order_release);
    atomic_fetch_add_explicit(&g_shim_sig_seq, 1, memory_order_release);
    int wfd = atomic_load_explicit(&g_sig_wakeup_fd, memory_order_acquire);
    if (wfd >= 0) {
        uint8_t byte = (uint8_t)(sig & 0xFF);
        ssize_t wr = write(wfd, &byte, 1);
        if (wr < 0) {
            int e = errno;
            int warn = atomic_load_explicit(&g_sig_wakeup_warn,
                memory_order_acquire);
            if (warn || (e != EAGAIN && e != EWOULDBLOCK)) {
                atomic_store_explicit(&g_sig_wakeup_err, e,
                    memory_order_release);
            }
        }
    }
    atomic_store_explicit(&g_sig_futex, 1u, memory_order_release);
#if defined(__linux__) && defined(SYS_futex)
    (void)syscall(SYS_futex, (uint32_t *)&g_sig_futex, FUTEX_WAKE_PRIVATE,
        1, NULL, NULL, 0);
#endif
    if (atomic_load_explicit(&g_main_tid_set, memory_order_acquire)) {
        int32_t main_t = atomic_load_explicit(&g_main_os_tid,
            memory_order_acquire);
        int wsig = atomic_load_explicit(&g_wake_sig_num, memory_order_acquire);
        if (main_t > 0 && wsig > 0 && bp_cur_os_tid() != main_t) {
#if defined(__APPLE__)
            uintptr_t main_pt = atomic_load_explicit(&g_main_pthread,
                memory_order_acquire);
            if (main_pt != 0) {
                (void)pthread_kill((pthread_t)main_pt, wsig);
            }
#elif defined(SYS_tgkill)
            (void)syscall(SYS_tgkill, (int)getpid(), (int)main_t, wsig);
#endif
        }
    }
    errno = saved_errno;
}

int32_t bp_signal_install(int32_t sig, int32_t mode) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    if (mode == 0) {
        sa.sa_handler = SIG_DFL;
    } else if (mode == 1) {
        sa.sa_handler = SIG_IGN;
    } else {
        sa.sa_handler = bp_alrm_handler;
    }
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    if (sigaction((int)sig, &sa, NULL) != 0) {
        return -1;
    }
    return 0;
}

uint64_t bp_take_shim_signals(void) {
    return atomic_exchange_explicit(&g_shim_sig_pending, 0,
        memory_order_acq_rel);
}

uint64_t bp_peek_shim_signals(void) {
    return atomic_load_explicit(&g_shim_sig_pending, memory_order_acquire);
}

uint64_t bp_shim_signal_seq(void) {
    return atomic_load_explicit(&g_shim_sig_seq, memory_order_acquire);
}

void bp_signal_init_main(void) {
    struct sigaction ign;
    memset(&ign, 0, sizeof(ign));
    ign.sa_handler = SIG_IGN;
    sigemptyset(&ign.sa_mask);
    ign.sa_flags = 0;
#ifdef SIGPIPE
    sigaction(SIGPIPE, &ign, NULL);
#endif
#ifdef SIGXFSZ
    sigaction(SIGXFSZ, &ign, NULL);
#endif
    /* Install default Python SIGINT handler unless inherited as SIG_IGN. */
    struct sigaction prev_int;
    if (sigaction(SIGINT, NULL, &prev_int) == 0 && prev_int.sa_handler != SIG_IGN) {
        struct sigaction si;
        memset(&si, 0, sizeof(si));
        si.sa_handler = bp_alrm_handler;
        sigemptyset(&si.sa_mask);
        si.sa_flags = 0;
        sigaction(SIGINT, &si, NULL);
    }
    int wsig = bp_wake_sig();
    atomic_store_explicit(&g_wake_sig_num, wsig, memory_order_release);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = bp_wake_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0; /* No SA_RESTART so blocking syscalls return EINTR. */
    sigaction(wsig, &sa, NULL);
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, wsig);
    pthread_sigmask(SIG_UNBLOCK, &set, NULL);
    atomic_store_explicit(&g_main_os_tid, bp_cur_os_tid(),
        memory_order_release);
#ifdef __APPLE__
    atomic_store_explicit(&g_main_pthread, (uintptr_t)pthread_self(),
        memory_order_release);
#endif
    atomic_store_explicit(&g_main_tid_set, 1, memory_order_release);
}

void bp_signal_update_main_tid(void) {
    atomic_store_explicit(&g_main_os_tid, bp_cur_os_tid(),
        memory_order_release);
#ifdef __APPLE__
    atomic_store_explicit(&g_main_pthread, (uintptr_t)pthread_self(),
        memory_order_release);
#endif
    atomic_store_explicit(&g_main_tid_set, 1, memory_order_release);
}

void bp_signal_poke_event(void) {
    atomic_store_explicit(&g_sig_futex, 1u, memory_order_release);
#if defined(__linux__) && defined(SYS_futex)
    (void)syscall(SYS_futex, (uint32_t *)&g_sig_futex, FUTEX_WAKE_PRIVATE,
        1, NULL, NULL, 0);
#else
    pthread_mutex_lock(&g_sig_wait_mu);
    pthread_cond_signal(&g_sig_wait_cv);
    pthread_mutex_unlock(&g_sig_wait_mu);
#endif
}

void bp_signal_wait_event(int32_t timeout_ms) {
    if (atomic_exchange_explicit(&g_sig_futex, 0u, memory_order_acq_rel) != 0u) {
        return;
    }
#if defined(__linux__) && defined(SYS_futex)
    if (timeout_ms < 0) {
        (void)syscall(SYS_futex, (uint32_t *)&g_sig_futex, FUTEX_WAIT_PRIVATE,
            0u, NULL, NULL, 0);
    } else {
        struct timespec ts;
        ts.tv_sec = timeout_ms / 1000;
        ts.tv_nsec = (long)(timeout_ms % 1000) * 1000000L;
        (void)syscall(SYS_futex, (uint32_t *)&g_sig_futex, FUTEX_WAIT_PRIVATE,
            0u, &ts, NULL, 0);
    }
#else
    int32_t ms = (timeout_ms < 0 || timeout_ms > 5) ? 5 : timeout_ms;
    struct timespec now, abs_ts;
    clock_gettime(CLOCK_REALTIME, &now);
    long add_ns = (long)(ms % 1000) * 1000000L;
    abs_ts.tv_sec = now.tv_sec + (ms / 1000) + ((now.tv_nsec + add_ns) / 1000000000L);
    abs_ts.tv_nsec = (now.tv_nsec + add_ns) % 1000000000L;
    pthread_mutex_lock(&g_sig_wait_mu);
    if (atomic_exchange_explicit(&g_sig_futex, 0u, memory_order_acq_rel) == 0u) {
        (void)pthread_cond_timedwait(&g_sig_wait_cv, &g_sig_wait_mu, &abs_ts);
    }
    pthread_mutex_unlock(&g_sig_wait_mu);
#endif
}

void bp_signal_set_wakeup_fd(int32_t fd, int32_t warn) {
    atomic_store_explicit(&g_sig_wakeup_warn, warn ? 1 : 0,
        memory_order_release);
    atomic_store_explicit(&g_sig_wakeup_fd, (int)fd, memory_order_release);
}

int32_t bp_take_sig_wakeup_err(void) {
    return (int32_t)atomic_exchange_explicit(&g_sig_wakeup_err, 0,
        memory_order_acq_rel);
}

int64_t bp_gettid(void) {
#if defined(__APPLE__)
    uint64_t tid = 0;
    pthread_threadid_np(NULL, &tid);
    return (int64_t)tid;
#elif defined(SYS_gettid)
    return (int64_t)syscall(SYS_gettid);
#else
    return (int64_t)(uintptr_t)pthread_self();
#endif
}

void bp_block_all_signals(void) {
    sigset_t set;
    sigfillset(&set);
    pthread_sigmask(SIG_SETMASK, &set, NULL);
}

uint64_t bp_signal_wake_seq(void) {
    return atomic_load_explicit(&g_main_wake_seq, memory_order_acquire);
}

int32_t bp_signal_pause(int32_t check_pending, uint64_t seen_wake_seq) {
    if (!check_pending) {
        return (int32_t)pause();
    }
    sigset_t all, old;
    sigfillset(&all);
    sigdelset(&all, SIGSEGV);
    sigdelset(&all, SIGBUS);
    sigdelset(&all, SIGFPE);
    sigdelset(&all, SIGILL);
    if (pthread_sigmask(SIG_BLOCK, &all, &old) != 0) {
        return (int32_t)pause();
    }
    if (atomic_load_explicit(&g_shim_sig_pending, memory_order_acquire) != 0
        || atomic_load_explicit(&g_main_wake_seq, memory_order_acquire)
            != seen_wake_seq) {
        pthread_sigmask(SIG_SETMASK, &old, NULL);
        errno = EINTR;
        return -1;
    }
    int r = sigsuspend(&old);
    int saved = errno;
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    errno = saved;
    return (int32_t)r;
}

int32_t bp_signal_raise(int32_t sig) {
    if (raise((int)sig) != 0) {
        return -1;
    }
    return 0;
}

int32_t bp_kill(int32_t pid, int32_t sig) {
    return (int32_t)kill((pid_t)pid, (int)sig);
}

int64_t bp_pthread_version(uint8_t *buf, size_t len) {
#ifdef _CS_GNU_LIBPTHREAD_VERSION
    if (buf == NULL || len == 0) {
        return 0;
    }
    size_t n = confstr(_CS_GNU_LIBPTHREAD_VERSION, (char *)buf, len);
    if (n == 0) {
        return 0;
    }
    if (n > len) {
        n = len;
    }
    while (n > 0 && buf[n - 1] == 0) {
        n -= 1;
    }
    return (int64_t)n;
#else
    (void)buf; (void)len;
    return 0;
#endif
}

void bp_signal_reset_child(void) {
    atomic_store_explicit(&g_shim_sig_pending, 0, memory_order_release);
    atomic_store_explicit(&g_main_wake_seq, 0, memory_order_release);
    atomic_store_explicit(&g_sig_wakeup_err, 0, memory_order_release);
    atomic_store_explicit(&g_sig_futex, 0u, memory_order_release);
    bp_signal_update_main_tid();
}

void bp_signal_wake_main(void) {
    atomic_fetch_add_explicit(&g_main_wake_seq, 1, memory_order_release);
    if (atomic_load_explicit(&g_main_tid_set, memory_order_acquire)) {
        int32_t main_t = atomic_load_explicit(&g_main_os_tid,
            memory_order_acquire);
        int wsig = atomic_load_explicit(&g_wake_sig_num, memory_order_acquire);
        if (main_t > 0 && wsig > 0) {
#if defined(__APPLE__)
            uintptr_t main_pt = atomic_load_explicit(&g_main_pthread,
                memory_order_acquire);
            if (main_pt != 0) {
                (void)pthread_kill((pthread_t)main_pt, wsig);
            }
#elif defined(SYS_tgkill)
            (void)syscall(SYS_tgkill, (int)getpid(), (int)main_t, wsig);
#endif
        }
    }
}

void bp_raise_default_signal(int32_t sig) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = SIG_DFL;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction((int)sig, &sa, NULL);
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, (int)sig);
    pthread_sigmask(SIG_UNBLOCK, &set, NULL);
    raise((int)sig);
}

int64_t bp_pagesize(void) {
    long ps = sysconf(_SC_PAGESIZE);
    return (ps > 0) ? (int64_t)ps : 4096LL;
}

int32_t bp_is_arm64(void) {
#if defined(__aarch64__) || defined(_M_ARM64)
    return 1;
#else
    return 0;
#endif
}

int32_t bp_is_darwin(void) {
#ifdef __APPLE__
    return 1;
#else
    return 0;
#endif
}

typedef struct {
    const char *name;
    int32_t code;
} bp_errno_kv;

static const bp_errno_kv g_bp_errnos[] = {
    {"EPERM", EPERM}, {"ENOENT", ENOENT}, {"ESRCH", ESRCH}, {"EINTR", EINTR},
    {"EIO", EIO}, {"ENXIO", ENXIO}, {"E2BIG", E2BIG}, {"ENOEXEC", ENOEXEC},
    {"EBADF", EBADF}, {"ECHILD", ECHILD}, {"EDEADLK", EDEADLK},
    {"ENOMEM", ENOMEM}, {"EACCES", EACCES}, {"EFAULT", EFAULT},
#ifdef ENOTBLK
    {"ENOTBLK", ENOTBLK},
#endif
    {"EBUSY", EBUSY}, {"EEXIST", EEXIST}, {"EXDEV", EXDEV}, {"ENODEV", ENODEV},
    {"ENOTDIR", ENOTDIR}, {"EISDIR", EISDIR}, {"EINVAL", EINVAL},
    {"ENFILE", ENFILE}, {"EMFILE", EMFILE}, {"ENOTTY", ENOTTY},
    {"ETXTBSY", ETXTBSY}, {"EFBIG", EFBIG}, {"ENOSPC", ENOSPC},
    {"ESPIPE", ESPIPE}, {"EROFS", EROFS}, {"EMLINK", EMLINK}, {"EPIPE", EPIPE},
    {"EDOM", EDOM}, {"ERANGE", ERANGE},
    {"EAGAIN", EAGAIN}, {"EWOULDBLOCK", EWOULDBLOCK},
    {"EINPROGRESS", EINPROGRESS}, {"EALREADY", EALREADY},
    {"ENOTSOCK", ENOTSOCK}, {"EDESTADDRREQ", EDESTADDRREQ},
    {"EMSGSIZE", EMSGSIZE}, {"EPROTOTYPE", EPROTOTYPE},
    {"ENOPROTOOPT", ENOPROTOOPT}, {"EPROTONOSUPPORT", EPROTONOSUPPORT},
#ifdef ESOCKTNOSUPPORT
    {"ESOCKTNOSUPPORT", ESOCKTNOSUPPORT},
#endif
    {"ENOTSUP", ENOTSUP},
#ifdef EOPNOTSUPP
    {"EOPNOTSUPP", EOPNOTSUPP},
#endif
#ifdef EPFNOSUPPORT
    {"EPFNOSUPPORT", EPFNOSUPPORT},
#endif
    {"EAFNOSUPPORT", EAFNOSUPPORT}, {"EADDRINUSE", EADDRINUSE},
    {"EADDRNOTAVAIL", EADDRNOTAVAIL}, {"ENETDOWN", ENETDOWN},
    {"ENETUNREACH", ENETUNREACH}, {"ENETRESET", ENETRESET},
    {"ECONNABORTED", ECONNABORTED}, {"ECONNRESET", ECONNRESET},
    {"ENOBUFS", ENOBUFS}, {"EISCONN", EISCONN}, {"ENOTCONN", ENOTCONN},
#ifdef ESHUTDOWN
    {"ESHUTDOWN", ESHUTDOWN},
#endif
#ifdef ETOOMANYREFS
    {"ETOOMANYREFS", ETOOMANYREFS},
#endif
    {"ETIMEDOUT", ETIMEDOUT}, {"ECONNREFUSED", ECONNREFUSED},
    {"ELOOP", ELOOP}, {"ENAMETOOLONG", ENAMETOOLONG},
#ifdef EHOSTDOWN
    {"EHOSTDOWN", EHOSTDOWN},
#endif
    {"EHOSTUNREACH", EHOSTUNREACH}, {"ENOTEMPTY", ENOTEMPTY},
#ifdef EUSERS
    {"EUSERS", EUSERS},
#endif
    {"EDQUOT", EDQUOT}, {"ESTALE", ESTALE},
#ifdef EREMOTE
    {"EREMOTE", EREMOTE},
#endif
    {"ENOLCK", ENOLCK}, {"ENOSYS", ENOSYS}, {"EOVERFLOW", EOVERFLOW},
    {"ECANCELED", ECANCELED}, {"EIDRM", EIDRM}, {"ENOMSG", ENOMSG},
    {"EILSEQ", EILSEQ}, {"EBADMSG", EBADMSG}, {"EMULTIHOP", EMULTIHOP},
#ifdef ENODATA
    {"ENODATA", ENODATA},
#endif
    {"ENOLINK", ENOLINK},
#ifdef ENOSR
    {"ENOSR", ENOSR},
#endif
#ifdef ENOSTR
    {"ENOSTR", ENOSTR},
#endif
    {"EPROTO", EPROTO},
#ifdef ETIME
    {"ETIME", ETIME},
#endif
    {"ENOTRECOVERABLE", ENOTRECOVERABLE}, {"EOWNERDEAD", EOWNERDEAD},
#ifdef EAUTH
    {"EAUTH", EAUTH},
#endif
#ifdef EBADARCH
    {"EBADARCH", EBADARCH},
#endif
#ifdef EBADEXEC
    {"EBADEXEC", EBADEXEC},
#endif
#ifdef EBADMACHO
    {"EBADMACHO", EBADMACHO},
#endif
#ifdef EBADRPC
    {"EBADRPC", EBADRPC},
#endif
#ifdef EDEVERR
    {"EDEVERR", EDEVERR},
#endif
#ifdef EFTYPE
    {"EFTYPE", EFTYPE},
#endif
#ifdef ENEEDAUTH
    {"ENEEDAUTH", ENEEDAUTH},
#endif
#ifdef ENOATTR
    {"ENOATTR", ENOATTR},
#endif
#ifdef ENOPOLICY
    {"ENOPOLICY", ENOPOLICY},
#endif
#ifdef ENOTCAPABLE
    {"ENOTCAPABLE", ENOTCAPABLE},
#endif
#ifdef EPROCLIM
    {"EPROCLIM", EPROCLIM},
#endif
#ifdef EPROCUNAVAIL
    {"EPROCUNAVAIL", EPROCUNAVAIL},
#endif
#ifdef EPROGMISMATCH
    {"EPROGMISMATCH", EPROGMISMATCH},
#endif
#ifdef EPROGUNAVAIL
    {"EPROGUNAVAIL", EPROGUNAVAIL},
#endif
#ifdef EPWROFF
    {"EPWROFF", EPWROFF},
#endif
#ifdef EQFULL
    {"EQFULL", EQFULL},
#endif
#ifdef ERPCMISMATCH
    {"ERPCMISMATCH", ERPCMISMATCH},
#endif
#ifdef ESHLIBVERS
    {"ESHLIBVERS", ESHLIBVERS},
#endif
};

int32_t bp_errno_const_count(void) {
    return (int32_t)(sizeof(g_bp_errnos) / sizeof(g_bp_errnos[0]));
}

int32_t bp_errno_const_get(int32_t idx, uint8_t *nbuf, size_t ncap,
    int32_t *out_code, size_t ocap) {
    int32_t n = bp_errno_const_count();
    if (idx < 0 || idx >= n) { return -1; }
    const char *nm = g_bp_errnos[idx].name;
    size_t len = strlen(nm);
    if (len > ncap) { len = ncap; }
    if (nbuf != NULL && len > 0) { memcpy(nbuf, nm, len); }
    if (out_code != NULL && ocap >= 1) { out_code[0] = g_bp_errnos[idx].code; }
    return (int32_t)len;
}

int64_t bp_read(int32_t fd, uint8_t *buf, size_t len) {
    return (int64_t)read((int)fd, buf, len);
}

int64_t bp_write(int32_t fd, const uint8_t *buf, size_t len) {
    return (int64_t)write((int)fd, buf, len);
}

int32_t bp_nanosleep(int64_t ns) {
    if (ns <= 0) {
        return 0;
    }
    struct timespec ts;
    ts.tv_sec = (time_t)(ns / 1000000000LL);
    ts.tv_nsec = (long)(ns % 1000000000LL);
    return (int32_t)nanosleep(&ts, NULL);
}

int64_t bp_lseek(int32_t fd, int64_t offset, int32_t whence) {
    return (int64_t)lseek((int)fd, (off_t)offset, (int)whence);
}

static uint64_t bp_read_vmsize_bytes(void) {
    int fd = open("/proc/self/statm", O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return 0;
    }
    char buf[128];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) {
        return 0;
    }
    buf[n] = '\0';
    uint64_t pages = 0;
    for (ssize_t i = 0; i < n && buf[i] >= '0' && buf[i] <= '9'; i++) {
        pages = pages * 10ULL + (uint64_t)(buf[i] - '0');
    }
    long ps = sysconf(_SC_PAGESIZE);
    return pages * (uint64_t)(ps > 0 ? ps : 4096L);
}

int32_t bp_has_rlimit_as(void) {
    struct rlimit rl;
    if (getrlimit(RLIMIT_AS, &rl) != 0 || rl.rlim_cur == RLIM_INFINITY) {
        return 0;
    }
    return 1;
}

int32_t bp_has_thread_as_headroom(uint64_t next_live_threads,
                                  uint64_t stack_bytes) {
    struct rlimit rl;
    if (getrlimit(RLIMIT_AS, &rl) != 0 || rl.rlim_cur == RLIM_INFINITY) {
        return 1;
    }
    uint64_t lim = (uint64_t)rl.rlim_cur;
    uint64_t eff_stack = (stack_bytes > 0)
        ? stack_bytes : (8ULL * 1024ULL * 1024ULL);
    /* Measured on Blood v0.0.25: ~1,120 MiB baseline (1 GiB World.mem +
     * main + bp-signal + bp-reaper) and ~66 MiB per Blood OS thread
     * (64 MiB per-thread arena + guard/overhead) plus stack_bytes. */
    const uint64_t per_arena = 66ULL * 1024ULL * 1024ULL;
    if (eff_stack > UINT64_MAX - per_arena) {
        return 0;
    }
    uint64_t per_thread = per_arena + eff_stack;
    const uint64_t base_and_margin = 1372ULL * 1024ULL * 1024ULL;
    if (lim <= base_and_margin) {
        return 0;
    }
    if (next_live_threads > (lim - base_and_margin) / per_thread) {
        return 0;
    }
    uint64_t vm = bp_read_vmsize_bytes();
    const uint64_t live_margin = 128ULL * 1024ULL * 1024ULL;
    if (vm > 0) {
        if (per_thread > UINT64_MAX - live_margin
            || vm > lim
            || (lim - vm) < per_thread + live_margin) {
            return 0;
        }
    }
    return 1;
}

int32_t bp_fcntl_int(int32_t fd, int32_t cmd, int64_t arg) {
    return (int32_t)fcntl((int)fd, (int)cmd, (long)arg);
}

int32_t bp_fcntl_buf(int32_t fd, int32_t cmd, uint8_t *buf, size_t len) {
    _Alignas(8) uint8_t tmp[1024];
    if (len > sizeof(tmp)) {
        errno = EINVAL;
        return -1;
    }
    memset(tmp, 0, sizeof(tmp));
    if (len > 0 && buf != NULL) {
        memcpy(tmp, buf, len);
    }
    int r = fcntl((int)fd, (int)cmd, tmp);
    if (r >= 0 && len > 0 && buf != NULL) {
        memcpy(buf, tmp, len);
    }
    return (int32_t)r;
}

int32_t bp_ioctl_int(int32_t fd, uint64_t req, int32_t arg) {
    return (int32_t)ioctl((int)fd, (unsigned long)req, (int)arg);
}

int32_t bp_ioctl_buf(int32_t fd, uint64_t req, uint8_t *buf, size_t len) {
    _Alignas(8) uint8_t tmp[1024];
    if (len <= sizeof(tmp)) {
        memset(tmp, 0, sizeof(tmp));
        if (len > 0 && buf != NULL) {
            memcpy(tmp, buf, len);
        }
        int r = ioctl((int)fd, (unsigned long)req, tmp);
        if (r >= 0 && len > 0 && buf != NULL) {
            memcpy(buf, tmp, len);
        }
        return (int32_t)r;
    }
    return (int32_t)ioctl((int)fd, (unsigned long)req, (void *)buf);
}

int32_t bp_flock(int32_t fd, int32_t op) {
    return (int32_t)flock((int)fd, (int)op);
}

int32_t bp_lockf(int32_t fd, int32_t fcmd, int32_t ltype, int32_t whence,
                 int64_t start, int64_t len) {
    struct flock fl;
    memset(&fl, 0, sizeof(fl));
    fl.l_type = (short)ltype;
    fl.l_whence = (short)whence;
    fl.l_start = (off_t)start;
    fl.l_len = (off_t)len;
    return (int32_t)fcntl((int)fd, (int)fcmd, &fl);
}

int32_t bp_chdir(const uint8_t *path, size_t len) {
    char buf[4096];
    if (len >= sizeof(buf)) { errno = ENAMETOOLONG; return -1; }
    if (len > 0 && path != NULL) {
        memcpy(buf, path, len);
    }
    buf[len] = '\0';
    return (int32_t)chdir(buf);
}

int32_t bp_fchdir(int32_t fd) {
    return (int32_t)fchdir((int)fd);
}

int32_t bp_setenv(const uint8_t *k, size_t klen, const uint8_t *v, size_t vlen) {
    char *kb = (char *)malloc(klen + 1);
    char *vb = (char *)malloc(vlen + 1);
    if (!kb || !vb) { free(kb); free(vb); errno = ENOMEM; return -1; }
    if (klen > 0 && k != NULL) { memcpy(kb, k, klen); }
    kb[klen] = '\0';
    if (vlen > 0 && v != NULL) { memcpy(vb, v, vlen); }
    vb[vlen] = '\0';
    pthread_mutex_lock(&g_env_mu);
    int r = setenv(kb, vb, 1);
    int saved = errno;
    pthread_mutex_unlock(&g_env_mu);
    free(kb); free(vb);
    errno = saved;
    return (int32_t)r;
}

int32_t bp_unsetenv(const uint8_t *k, size_t klen) {
    char *kb = (char *)malloc(klen + 1);
    if (!kb) { errno = ENOMEM; return -1; }
    if (klen > 0 && k != NULL) { memcpy(kb, k, klen); }
    kb[klen] = '\0';
    pthread_mutex_lock(&g_env_mu);
    int r = unsetenv(kb);
    int saved = errno;
    pthread_mutex_unlock(&g_env_mu);
    free(kb);
    errno = saved;
    return (int32_t)r;
}

static int bp_double_to_tv(double d, struct timeval *tv) {
    if (!isfinite(d) || d < 0.0 || d > 1e15) {
        errno = EINVAL;
        return -1;
    }
    if (d == 0.0) {
        tv->tv_sec = 0;
        tv->tv_usec = 0;
        return 0;
    }
    time_t sec = (time_t)d;
    long usec = (long)((d - (double)sec) * 1000000.0 + 0.5);
    if (usec >= 1000000L) { sec += 1; usec -= 1000000L; }
    if (sec == 0 && usec == 0) { usec = 1; }
    tv->tv_sec = sec;
    tv->tv_usec = usec;
    return 0;
}

int32_t bp_setitimer(int32_t which, double val, double interval,
                     double *out_old, size_t out_len) {
    struct itimerval nv, ov;
    memset(&nv, 0, sizeof(nv));
    memset(&ov, 0, sizeof(ov));
    if (bp_double_to_tv(val, &nv.it_value) != 0
        || bp_double_to_tv(interval, &nv.it_interval) != 0) {
        return -1;
    }
    int r = setitimer((int)which, &nv, &ov);
    if (r == 0 && out_old != NULL && out_len >= 2) {
        out_old[0] = (double)ov.it_value.tv_sec + (double)ov.it_value.tv_usec * 1e-6;
        out_old[1] = (double)ov.it_interval.tv_sec + (double)ov.it_interval.tv_usec * 1e-6;
    }
    return (int32_t)r;
}

int32_t bp_getitimer(int32_t which, double *out_cur, size_t out_len) {
    struct itimerval ov;
    memset(&ov, 0, sizeof(ov));
    int r = getitimer((int)which, &ov);
    if (r == 0 && out_cur != NULL && out_len >= 2) {
        out_cur[0] = (double)ov.it_value.tv_sec + (double)ov.it_value.tv_usec * 1e-6;
        out_cur[1] = (double)ov.it_interval.tv_sec + (double)ov.it_interval.tv_usec * 1e-6;
    }
    return (int32_t)r;
}

uint32_t bp_alarm(uint32_t secs) {
    return (uint32_t)alarm((unsigned int)secs);
}

int32_t bp_siginterrupt(int32_t sig, int32_t flag) {
    struct sigaction sa;
    if (sigaction((int)sig, NULL, &sa) != 0) {
        return -1;
    }
    if (flag) {
        sa.sa_flags &= ~SA_RESTART;
    } else {
        sa.sa_flags |= SA_RESTART;
    }
    return (int32_t)sigaction((int)sig, &sa, NULL);
}

int32_t bp_getrlimit(int32_t res, int64_t *out, size_t out_len) {
    struct rlimit rl;
    if (getrlimit((int)res, &rl) != 0) { return -1; }
    if (out != NULL && out_len >= 2) {
        out[0] = (rl.rlim_cur == RLIM_INFINITY) ? -1LL : (int64_t)rl.rlim_cur;
        out[1] = (rl.rlim_max == RLIM_INFINITY) ? -1LL : (int64_t)rl.rlim_max;
    }
    return 0;
}

int32_t bp_setrlimit(int32_t res, int64_t soft, int64_t hard) {
    if (soft < -1 || hard < -1) {
        errno = EINVAL;
        return -1;
    }
    struct rlimit rl;
    rl.rlim_cur = (soft == -1) ? RLIM_INFINITY : (rlim_t)soft;
    rl.rlim_max = (hard == -1) ? RLIM_INFINITY : (rlim_t)hard;
    return (int32_t)setrlimit((int)res, &rl);
}

int32_t bp_prlimit(int32_t pid, int32_t res, int32_t has_new,
                   int64_t soft, int64_t hard,
                   int64_t *out, size_t out_len) {
#ifdef __APPLE__
    if (pid != 0 && pid != (int32_t)getpid()) {
        errno = ENOSYS;
        return -1;
    }
    struct rlimit old_rl;
    if (getrlimit((int)res, &old_rl) != 0) {
        return -1;
    }
    if (has_new) {
        struct rlimit new_rl;
        new_rl.rlim_cur = (soft == -1) ? RLIM_INFINITY : (rlim_t)soft;
        new_rl.rlim_max = (hard == -1) ? RLIM_INFINITY : (rlim_t)hard;
        if (setrlimit((int)res, &new_rl) != 0) {
            return -1;
        }
    }
    if (out != NULL && out_len >= 2) {
        out[0] = (old_rl.rlim_cur == RLIM_INFINITY) ? -1LL : (int64_t)old_rl.rlim_cur;
        out[1] = (old_rl.rlim_max == RLIM_INFINITY) ? -1LL : (int64_t)old_rl.rlim_max;
    }
    return 0;
#else
    struct rlimit new_rl;
    struct rlimit old_rl;
    const struct rlimit *new_p = NULL;
    if (has_new) {
        new_rl.rlim_cur = (soft == -1) ? RLIM_INFINITY : (rlim_t)soft;
        new_rl.rlim_max = (hard == -1) ? RLIM_INFINITY : (rlim_t)hard;
        new_p = &new_rl;
    }
    if (prlimit((pid_t)pid, (int)res, new_p, &old_rl) != 0) {
        return -1;
    }
    if (out != NULL && out_len >= 2) {
        out[0] = (old_rl.rlim_cur == RLIM_INFINITY) ? -1LL : (int64_t)old_rl.rlim_cur;
        out[1] = (old_rl.rlim_max == RLIM_INFINITY) ? -1LL : (int64_t)old_rl.rlim_max;
    }
    return 0;
#endif
}

int32_t bp_getrusage(int32_t who, int64_t *out, size_t out_len) {
    struct rusage ru;
    if (getrusage((int)who, &ru) != 0) { return -1; }
    if (out != NULL && out_len >= 18) {
        out[0] = (int64_t)ru.ru_utime.tv_sec;
        out[1] = (int64_t)ru.ru_utime.tv_usec;
        out[2] = (int64_t)ru.ru_stime.tv_sec;
        out[3] = (int64_t)ru.ru_stime.tv_usec;
        out[4] = (int64_t)ru.ru_maxrss;
        out[5] = (int64_t)ru.ru_ixrss;
        out[6] = (int64_t)ru.ru_idrss;
        out[7] = (int64_t)ru.ru_isrss;
        out[8] = (int64_t)ru.ru_minflt;
        out[9] = (int64_t)ru.ru_majflt;
        out[10] = (int64_t)ru.ru_nswap;
        out[11] = (int64_t)ru.ru_inblock;
        out[12] = (int64_t)ru.ru_oublock;
        out[13] = (int64_t)ru.ru_msgsnd;
        out[14] = (int64_t)ru.ru_msgrcv;
        out[15] = (int64_t)ru.ru_nsignals;
        out[16] = (int64_t)ru.ru_nvcsw;
        out[17] = (int64_t)ru.ru_nivcsw;
    }
    return 0;
}

int32_t bp_dup_cloexec(int32_t fd) {
    int r = fcntl((int)fd, F_DUPFD_CLOEXEC, 0);
    return (int32_t)r;
}

int32_t bp_dup2_inh(int32_t fd, int32_t fd2, int32_t inheritable) {
    int r;
#ifdef __APPLE__
    do {
        r = dup2((int)fd, (int)fd2);
    } while (r < 0 && errno == EINTR);
    if (r >= 0 && !inheritable) {
        int fl = fcntl(r, F_GETFD, 0);
        if (fl >= 0) {
            (void)fcntl(r, F_SETFD, fl | FD_CLOEXEC);
        }
    }
#else
    do {
        if (inheritable) {
            r = dup2((int)fd, (int)fd2);
        } else {
            r = dup3((int)fd, (int)fd2, O_CLOEXEC);
        }
    } while (r < 0 && errno == EINTR);
#endif
    return (int32_t)r;
}

int32_t bp_mkfifo(const uint8_t *path, size_t len, uint32_t mode) {
    if (len == 0 || len >= 4096) {
        errno = (len == 0) ? ENOENT : ENAMETOOLONG;
        return -1;
    }
    char buf[4096];
    memcpy(buf, path, len);
    buf[len] = '\0';
    return (int32_t)mkfifo(buf, (mode_t)mode);
}

int32_t bp_fchown(int32_t fd, int64_t uid, int64_t gid) {
    if (uid < -1 || uid > 0xFFFFFFFFLL || gid < -1 || gid > 0xFFFFFFFFLL) {
        errno = EINVAL;
        return -1;
    }
    return (int32_t)fchown((int)fd, (uid_t)uid, (gid_t)gid);
}

int32_t bp_getpriority(int32_t which, int64_t who, int32_t *out, size_t out_len) {
    errno = 0;
    int r = getpriority((int)which, (id_t)who);
    if (r == -1 && errno != 0) { return -1; }
    if (out != NULL && out_len >= 1) { out[0] = (int32_t)r; }
    return 0;
}

int32_t bp_setpriority(int32_t which, int64_t who, int32_t prio) {
    return (int32_t)setpriority((int)which, (id_t)who, (int)prio);
}

int32_t bp_getpgid(int32_t pid) {
    return (int32_t)getpgid((pid_t)pid);
}

int32_t bp_getpgrp(void) {
    return (int32_t)getpgrp();
}

int32_t bp_sched_getaffinity(int32_t pid, int32_t *out, size_t cap) {
#ifdef __APPLE__
    (void)pid; (void)out; (void)cap;
    errno = ENOSYS;
    return -1;
#else
    cpu_set_t set;
    CPU_ZERO(&set);
    if (sched_getaffinity((pid_t)pid, sizeof(set), &set) != 0) { return -1; }
    size_t n = 0;
    for (int cpu = 0; cpu < CPU_SETSIZE; cpu++) {
        if (CPU_ISSET(cpu, &set)) {
            if (out != NULL && n < cap) { out[n] = (int32_t)cpu; }
            n++;
        }
    }
    return (int32_t)n;
#endif
}

int32_t bp_sched_setaffinity(int32_t pid, const int32_t *cpus, size_t n) {
#ifdef __APPLE__
    (void)pid; (void)cpus; (void)n;
    errno = ENOSYS;
    return -1;
#else
    cpu_set_t set;
    CPU_ZERO(&set);
    for (size_t i = 0; i < n; i++) {
        int c = (int)cpus[i];
        if (c < 0 || c >= CPU_SETSIZE) {
            errno = EINVAL;
            return -1;
        }
        CPU_SET(c, &set);
    }
    return (int32_t)sched_setaffinity((pid_t)pid, sizeof(set), &set);
#endif
}

int32_t bp_sched_setparam(int32_t pid, int32_t prio) {
#ifdef __APPLE__
    (void)pid; (void)prio;
    errno = ENOSYS;
    return -1;
#else
    struct sched_param sp;
    memset(&sp, 0, sizeof(sp));
    sp.sched_priority = (int)prio;
    return (int32_t)sched_setparam((pid_t)pid, &sp);
#endif
}

int32_t bp_sched_getparam(int32_t pid, int32_t *out, size_t cap) {
#ifdef __APPLE__
    (void)pid; (void)out; (void)cap;
    errno = ENOSYS;
    return -1;
#else
    struct sched_param sp;
    memset(&sp, 0, sizeof(sp));
    if (sched_getparam((pid_t)pid, &sp) != 0) { return -1; }
    if (out != NULL && cap >= 1) { out[0] = (int32_t)sp.sched_priority; }
    return 0;
#endif
}

int32_t bp_pthread_sigmask(int32_t how, uint64_t in_mask, uint64_t *out,
    size_t out_len) {
    sigset_t set, old;
    sigemptyset(&set);
    sigemptyset(&old);
    for (int s = 1; s < 65; s++) {
        if ((in_mask & (1ULL << (unsigned)(s - 1))) != 0) {
            sigaddset(&set, s);
        }
    }
    int rc = pthread_sigmask((int)how, &set, &old);
    if (rc != 0) {
        errno = rc;
        return -1;
    }
    uint64_t om = 0;
    for (int s = 1; s < 65; s++) {
        if (sigismember(&old, s) == 1) {
            om |= (1ULL << (unsigned)(s - 1));
        }
    }
    if (out != NULL && out_len >= 1) { out[0] = om; }
    return 0;
}

int32_t bp_sigpending(uint64_t *out, size_t out_len) {
    sigset_t set;
    sigemptyset(&set);
    if (sigpending(&set) != 0) { return -1; }
    uint64_t m = 0;
    for (int s = 1; s < 65; s++) {
        if (sigismember(&set, s) == 1) {
            m |= (1ULL << (unsigned)(s - 1));
        }
    }
    if (out != NULL && out_len >= 1) { out[0] = m; }
    return 0;
}

uint64_t bp_pthread_self(void) {
    return (uint64_t)(uintptr_t)pthread_self();
}

int32_t bp_pthread_kill(uint64_t tid, int32_t sig) {
    int rc = pthread_kill((pthread_t)(uintptr_t)tid, (int)sig);
    if (rc != 0) {
        errno = rc;
        return -1;
    }
    return 0;
}

static void bp_mask_to_sigset(uint64_t mask, sigset_t *set) {
    sigemptyset(set);
    for (int s = 1; s < 65; s++) {
        if ((mask & (1ULL << (unsigned)(s - 1))) != 0) {
            sigaddset(set, s);
        }
    }
}

#ifndef __APPLE__
static void bp_fill_siginfo(const siginfo_t *si, int64_t *out7, size_t len) {
    if (out7 == NULL || len < 7) { return; }
    out7[0] = (int64_t)si->si_signo;
    out7[1] = (int64_t)si->si_code;
    out7[2] = (int64_t)si->si_errno;
    out7[3] = (int64_t)si->si_pid;
    out7[4] = (int64_t)si->si_uid;
    out7[5] = (int64_t)si->si_status;
    out7[6] = (int64_t)si->si_band;
}
#endif

int32_t bp_sigwait(uint64_t mask, int32_t *out_sig, size_t out_len) {
    sigset_t set;
    bp_mask_to_sigset(mask, &set);
    int sig = 0;
    int rc = sigwait(&set, &sig);
    if (rc != 0) {
        errno = rc;
        return -1;
    }
    if (out_sig != NULL && out_len >= 1) { out_sig[0] = (int32_t)sig; }
    return 0;
}

int32_t bp_sigwaitinfo(uint64_t mask, int64_t *out7, size_t out_len) {
#ifdef __APPLE__
    (void)mask; (void)out7; (void)out_len;
    errno = ENOSYS;
    return -1;
#else
    sigset_t set;
    bp_mask_to_sigset(mask, &set);
    siginfo_t si;
    memset(&si, 0, sizeof(si));
    int rc = sigwaitinfo(&set, &si);
    if (rc < 0) { return -1; }
    bp_fill_siginfo(&si, out7, out_len);
    return 0;
#endif
}

int32_t bp_sigtimedwait(uint64_t mask, int64_t sec, int64_t nsec,
    int64_t *out7, size_t out_len) {
#ifdef __APPLE__
    (void)mask; (void)sec; (void)nsec; (void)out7; (void)out_len;
    errno = ENOSYS;
    return -1;
#else
    sigset_t set;
    bp_mask_to_sigset(mask, &set);
    struct timespec ts;
    ts.tv_sec = (time_t)sec;
    ts.tv_nsec = (long)nsec;
    siginfo_t si;
    memset(&si, 0, sizeof(si));
    int rc = sigtimedwait(&set, &si, &ts);
    if (rc < 0) {
        if (errno == EAGAIN) { return 1; }
        return -1;
    }
    bp_fill_siginfo(&si, out7, out_len);
    return 0;
#endif
}

int32_t bp_pidfd_send_signal(int32_t pidfd, int32_t sig, uint32_t flags) {
#ifdef SYS_pidfd_send_signal
    long r = syscall(SYS_pidfd_send_signal, (int)pidfd, (int)sig, NULL,
        (unsigned int)flags);
    return (int32_t)r;
#else
    (void)pidfd; (void)sig; (void)flags;
    errno = ENOSYS;
    return -1;
#endif
}

int32_t bp_pidfd_open(int32_t pid, uint32_t flags) {
#ifdef SYS_pidfd_open
    long r = syscall(SYS_pidfd_open, (pid_t)pid, (unsigned int)flags);
    return (int32_t)r;
#else
    (void)pid; (void)flags;
    errno = ENOSYS;
    return -1;
#endif
}

uint32_t bp_getuid(void) { return (uint32_t)getuid(); }
uint32_t bp_geteuid(void) { return (uint32_t)geteuid(); }
uint32_t bp_getgid(void) { return (uint32_t)getgid(); }
uint32_t bp_getegid(void) { return (uint32_t)getegid(); }
int32_t bp_getppid(void) { return (int32_t)getppid(); }

/* Dynamically growing OS-blocking overflow semaphore pool for >64 concurrent
 * Python lock waiters. Starts with 0 bytes allocated; grows in 64-entry slabs
 * up to 65,536 waiters so 400+ blocked threads sleep in the OS kernel at ~0%
 * CPU while idle processes pay zero RAM overhead. */
#define BP_PSEM_CHUNK_SHIFT 6u
#define BP_PSEM_CHUNK_SIZE (1u << BP_PSEM_CHUNK_SHIFT)
#define BP_PSEM_MAX_CHUNKS 1024u

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    uint64_t permits;
    uint64_t next_free;
} bp_psem_t;

static pthread_mutex_t g_psem_mu = PTHREAD_MUTEX_INITIALIZER;
static bp_psem_t *g_psem_chunks[BP_PSEM_MAX_CHUNKS];
static uint32_t g_psem_nchunks = 0;
static uint64_t g_psem_free_head = 0; /* 1-based slot index; 0 = empty */

static bp_psem_t *bp_psem_get(uint64_t id) {
    uint64_t ci = id >> BP_PSEM_CHUNK_SHIFT;
    if (ci >= BP_PSEM_MAX_CHUNKS) { return NULL; }
    bp_psem_t *chunk = g_psem_chunks[ci];
    if (chunk == NULL) { return NULL; }
    return &chunk[id & (BP_PSEM_CHUNK_SIZE - 1u)];
}

void bp_psem_fork_reset(void) {
    pthread_mutex_init(&g_psem_mu, NULL);
    memset(g_psem_chunks, 0, sizeof(g_psem_chunks));
    g_psem_nchunks = 0;
    g_psem_free_head = 0;
}

int64_t bp_psem_alloc(void) {
    pthread_mutex_lock(&g_psem_mu);
    if (g_psem_free_head == 0) {
        if (g_psem_nchunks >= BP_PSEM_MAX_CHUNKS) {
            pthread_mutex_unlock(&g_psem_mu);
            return -1;
        }
        bp_psem_t *chunk = (bp_psem_t *)calloc(BP_PSEM_CHUNK_SIZE, sizeof(bp_psem_t));
        if (chunk == NULL) {
            pthread_mutex_unlock(&g_psem_mu);
            return -1;
        }
        uint32_t ci = g_psem_nchunks;
        uint64_t base = ((uint64_t)ci) << BP_PSEM_CHUNK_SHIFT;
#if defined(__linux__)
        pthread_condattr_t attr;
        pthread_condattr_init(&attr);
        (void)pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
#endif
        for (uint32_t i = 0; i < BP_PSEM_CHUNK_SIZE; i++) {
            pthread_mutex_init(&chunk[i].mu, NULL);
#if defined(__linux__)
            pthread_cond_init(&chunk[i].cv, &attr);
#else
            pthread_cond_init(&chunk[i].cv, NULL);
#endif
            chunk[i].permits = 1u;
            chunk[i].next_free = (i + 1u < BP_PSEM_CHUNK_SIZE)
                ? (base + (uint64_t)(i + 1u) + 1u) : 0u;
        }
#if defined(__linux__)
        pthread_condattr_destroy(&attr);
#endif
        g_psem_chunks[ci] = chunk;
        g_psem_nchunks = ci + 1u;
        g_psem_free_head = base + 1u;
    }
    uint64_t id = g_psem_free_head - 1u;
    bp_psem_t *s = &g_psem_chunks[id >> BP_PSEM_CHUNK_SHIFT][id & (BP_PSEM_CHUNK_SIZE - 1u)];
    g_psem_free_head = s->next_free;
    s->next_free = 0u;
    pthread_mutex_unlock(&g_psem_mu);
    return (int64_t)id;
}

void bp_psem_free(uint64_t id) {
    bp_psem_t *s = bp_psem_get(id);
    if (s == NULL) { return; }
    pthread_mutex_lock(&s->mu);
    s->permits = 1u;
    pthread_mutex_unlock(&s->mu);
    pthread_mutex_lock(&g_psem_mu);
    s->next_free = g_psem_free_head;
    g_psem_free_head = id + 1u;
    pthread_mutex_unlock(&g_psem_mu);
}

void bp_psem_drain(uint64_t id) {
    bp_psem_t *s = bp_psem_get(id);
    if (s == NULL) { return; }
    pthread_mutex_lock(&s->mu);
    s->permits = 0u;
    pthread_mutex_unlock(&s->mu);
}

void bp_psem_acquire(uint64_t id) {
    bp_psem_t *s = bp_psem_get(id);
    if (s == NULL) { return; }
    pthread_mutex_lock(&s->mu);
    while (s->permits == 0u) {
        pthread_cond_wait(&s->cv, &s->mu);
    }
    s->permits -= 1u;
    pthread_mutex_unlock(&s->mu);
}

int32_t bp_psem_acquire_timeout(uint64_t id, int64_t ns) {
    bp_psem_t *s = bp_psem_get(id);
    if (s == NULL) { return 0; }
    pthread_mutex_lock(&s->mu);
    if (s->permits > 0u) {
        s->permits -= 1u;
        pthread_mutex_unlock(&s->mu);
        return 1;
    }
    if (ns <= 0) {
        pthread_mutex_unlock(&s->mu);
        return 0;
    }
    struct timespec ts;
#if defined(__linux__)
    clock_gettime(CLOCK_MONOTONIC, &ts);
#else
    clock_gettime(CLOCK_REALTIME, &ts);
#endif
    int64_t add_sec = ns / 1000000000LL;
    int64_t add_nsec = ns % 1000000000LL;
    if (add_sec > 3600LL * 24LL * 365LL) {
        add_sec = 3600LL * 24LL * 365LL;
    }
    ts.tv_sec += (time_t)add_sec;
    ts.tv_nsec += (long)add_nsec;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec += 1;
        ts.tv_nsec -= 1000000000L;
    }
    int got = 0;
    while (s->permits == 0u) {
        int rc = pthread_cond_timedwait(&s->cv, &s->mu, &ts);
        if (s->permits > 0u) {
            break;
        }
        if (rc == ETIMEDOUT) {
            pthread_mutex_unlock(&s->mu);
            return 0;
        }
    }
    if (s->permits > 0u) {
        s->permits -= 1u;
        got = 1;
    }
    pthread_mutex_unlock(&s->mu);
    return got;
}

void bp_psem_release(uint64_t id) {
    bp_psem_t *s = bp_psem_get(id);
    if (s == NULL) { return; }
    pthread_mutex_lock(&s->mu);
    s->permits += 1u;
    pthread_cond_signal(&s->cv);
    pthread_mutex_unlock(&s->mu);
}

int32_t bp_pthread_getcpuclockid(uint64_t tid, int64_t *out_cid, size_t len) {
#ifdef __APPLE__
    (void)tid; (void)out_cid; (void)len;
    errno = ENOSYS;
    return -1;
#else
    clockid_t cid = 0;
    int rc = pthread_getcpuclockid((pthread_t)(uintptr_t)tid, &cid);
    if (rc != 0) {
        errno = rc;
        return -1;
    }
    if (out_cid != NULL && len >= 1) {
        out_cid[0] = (int64_t)cid;
    }
    return 0;
#endif
}

double bp_cos(double x) { return cos(x); }
double bp_sin(double x) { return sin(x); }
double bp_exp2(double x) { return exp2(x); }
double bp_atanh(double x) { return atanh(x); }
double bp_cbrt(double x) { return cbrt(x); }
double bp_erf(double x) { return erf(x); }
double bp_pow(double x, double y) { return pow(x, y); }
double bp_log(double x) { return log(x); }
double bp_log1p(double x) { return log1p(x); }
double bp_atan2(double y, double x) { return atan2(y, x); }
double bp_asinh(double x) { return asinh(x); }
double bp_exp(double x) { return exp(x); }
double bp_cosh(double x) { return cosh(x); }
double bp_sinh(double x) { return sinh(x); }
double bp_tan(double x) { return tan(x); }
double bp_tanh(double x) { return tanh(x); }
double bp_hypot(double x, double y) { return hypot(x, y); }
double bp_asin(double x) { return asin(x); }
double bp_acos(double x) { return acos(x); }
double bp_atan(double x) { return atan(x); }
double bp_fma(double a, double b, double c) { return fma(a, b, c); }

/* Thread-safe OS strerror(code) into caller buffer; returns byte length or -1. */
int32_t bp_strerror(int32_t code, uint8_t *buf, size_t cap) {
    if (buf == NULL || cap == 0) { return -1; }
    char tmp[256];
    tmp[0] = '\0';
#if defined(__GLIBC__) && defined(_GNU_SOURCE)
    const char *msg = strerror_r((int)code, tmp, sizeof(tmp));
    if (msg == NULL) { return -1; }
#else
    if (strerror_r((int)code, tmp, sizeof(tmp)) != 0 && tmp[0] == '\0') {
        return -1;
    }
    const char *msg = tmp;
#endif
    size_t n = strlen(msg);
    if (n > cap) { n = cap; }
    if (n > 0) { memcpy(buf, msg, n); }
    return (int32_t)n;
}

/* OS strsignal(sig) into caller buffer; returns byte length or -1 if NULL. */
int32_t bp_strsignal(int32_t sig, uint8_t *buf, size_t cap) {
    if (buf == NULL || cap == 0) { return -1; }
    const char *msg = strsignal((int)sig);
    if (msg == NULL) { return -1; }
    size_t n = strlen(msg);
    if (n > cap) { n = cap; }
    if (n > 0) { memcpy(buf, msg, n); }
    return (int32_t)n;
}

/* Platform clock resolution for time.get_clock_info():
 * kind 0=time, 1=monotonic/perf_counter, 2=process_time, 3=thread_time. */
double bp_clock_res(int32_t kind) {
#ifdef __APPLE__
    if (kind == 1) {
        mach_timebase_info_data_t tb;
        if (mach_timebase_info(&tb) == KERN_SUCCESS && tb.denom != 0) {
            return (double)tb.numer / (double)tb.denom * 1e-9;
        }
        return 1e-9;
    }
#endif
    clockid_t cid = CLOCK_REALTIME;
    if (kind == 1) { cid = CLOCK_MONOTONIC; }
    else if (kind == 2) { cid = CLOCK_PROCESS_CPUTIME_ID; }
    else if (kind == 3) { cid = CLOCK_THREAD_CPUTIME_ID; }
    struct timespec ts;
    if (clock_getres(cid, &ts) == 0) {
        return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
    }
    return 1e-9;
}

/* Native Darwin kqueue/kevent bridge (ENOSYS on Linux). */
int32_t bp_kqueue(void) {
#ifdef __APPLE__
    int fd = kqueue();
    if (fd < 0) { return -1; }
    int fl = fcntl(fd, F_GETFD);
    if (fl >= 0) { (void)fcntl(fd, F_SETFD, fl | FD_CLOEXEC); }
    return (int32_t)fd;
#else
    errno = ENOSYS;
    return -1;
#endif
}

int32_t bp_kevent(int32_t kq, const int64_t *ch_words, size_t ch_len,
                  int64_t *out_words, size_t out_len, int64_t timeout_ns) {
#ifdef __APPLE__
    size_t nch = ch_len / 6u;
    size_t max_ev = out_len / 6u;
    struct kevent *ch = NULL;
    struct kevent *ev = NULL;
    if (nch > 0) {
        ch = (struct kevent *)calloc(nch, sizeof(struct kevent));
        if (ch == NULL) { errno = ENOMEM; return -1; }
        for (size_t i = 0; i < nch; i++) {
            ch[i].ident = (uintptr_t)(uint64_t)ch_words[i * 6u + 0u];
            ch[i].filter = (int16_t)ch_words[i * 6u + 1u];
            ch[i].flags = (uint16_t)(uint64_t)ch_words[i * 6u + 2u];
            ch[i].fflags = (uint32_t)(uint64_t)ch_words[i * 6u + 3u];
            ch[i].data = (intptr_t)ch_words[i * 6u + 4u];
            ch[i].udata = (void *)(uintptr_t)(uint64_t)ch_words[i * 6u + 5u];
        }
    }
    if (max_ev > 0) {
        ev = (struct kevent *)calloc(max_ev, sizeof(struct kevent));
        if (ev == NULL) { free(ch); errno = ENOMEM; return -1; }
    }
    struct timespec ts;
    struct timespec *tsp = NULL;
    if (timeout_ns >= 0) {
        ts.tv_sec = (time_t)(timeout_ns / 1000000000LL);
        ts.tv_nsec = (long)(timeout_ns % 1000000000LL);
        tsp = &ts;
    }
    int rc = kevent((int)kq, ch, (int)nch, ev, (int)max_ev, tsp);
    int saved_err = errno;
    if (rc > 0 && ev != NULL) {
        size_t cnt = (size_t)rc;
        if (cnt > max_ev) { cnt = max_ev; }
        for (size_t i = 0; i < cnt; i++) {
            out_words[i * 6u + 0u] = (int64_t)(uint64_t)(uintptr_t)ev[i].ident;
            out_words[i * 6u + 1u] = (int64_t)ev[i].filter;
            out_words[i * 6u + 2u] = (int64_t)(uint64_t)ev[i].flags;
            out_words[i * 6u + 3u] = (int64_t)(uint64_t)ev[i].fflags;
            out_words[i * 6u + 4u] = (int64_t)ev[i].data;
            out_words[i * 6u + 5u] = (int64_t)(uint64_t)(uintptr_t)ev[i].udata;
        }
    }
    free(ch);
    free(ev);
    errno = saved_err;
    return (int32_t)rc;
#else
    (void)kq; (void)ch_words; (void)ch_len;
    (void)out_words; (void)out_len; (void)timeout_ns;
    errno = ENOSYS;
    return -1;
#endif
}

/* Native RFC 4122 time-based UUID generator for `_uuid.generate_time_safe`.
 * Returns -1 when safe-generation status is unknown (matching macOS CPython). */
int32_t bp_uuid_generate_time(uint8_t *out16, size_t len) {
    if (out16 == NULL || len < 16u) { return -2; }
#ifdef __APPLE__
    uuid_t u;
    uuid_generate_time(u);
    memcpy(out16, u, 16u);
    return -1;
#else
    static _Atomic uint64_t g_last_ts = 0;
    static _Atomic uint32_t g_clock_seq = 0;
    static uint8_t g_node[6];
    static _Atomic int g_node_init = 0;
    if (atomic_load_explicit(&g_node_init, memory_order_acquire) == 0) {
        int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
        uint8_t rnd[8];
        memset(rnd, 0, sizeof(rnd));
        if (fd >= 0) {
            (void)read(fd, rnd, sizeof(rnd));
            close(fd);
        }
        rnd[0] |= 0x01u; /* RFC 4122 multicast bit for random node */
        memcpy(g_node, rnd, 6u);
        uint32_t cs = (((uint32_t)rnd[6] << 8) | (uint32_t)rnd[7]) & 0x3FFFu;
        atomic_store_explicit(&g_clock_seq, cs, memory_order_relaxed);
        atomic_store_explicit(&g_node_init, 1, memory_order_release);
    }
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    /* 100-ns intervals between 1582-10-15 and 1970-01-01 */
    uint64_t t100 = (uint64_t)ts.tv_sec * 10000000ULL
        + (uint64_t)ts.tv_nsec / 100ULL + 0x01B21DD213814000ULL;
    uint64_t prev = atomic_load_explicit(&g_last_ts, memory_order_relaxed);
    while (t100 <= prev) { t100 = prev + 1ULL; }
    atomic_store_explicit(&g_last_ts, t100, memory_order_relaxed);
    uint32_t cs = atomic_load_explicit(&g_clock_seq, memory_order_relaxed) & 0x3FFFu;
    out16[0] = (uint8_t)((t100 >> 24) & 0xFFu);
    out16[1] = (uint8_t)((t100 >> 16) & 0xFFu);
    out16[2] = (uint8_t)((t100 >> 8) & 0xFFu);
    out16[3] = (uint8_t)(t100 & 0xFFu);
    out16[4] = (uint8_t)((t100 >> 40) & 0xFFu);
    out16[5] = (uint8_t)((t100 >> 32) & 0xFFu);
    out16[6] = (uint8_t)(((t100 >> 56) & 0x0Fu) | 0x10u); /* version 1 */
    out16[7] = (uint8_t)((t100 >> 48) & 0xFFu);
    out16[8] = (uint8_t)(((cs >> 8) & 0x3Fu) | 0x80u);     /* RFC 4122 variant */
    out16[9] = (uint8_t)(cs & 0xFFu);
    memcpy(out16 + 10, g_node, 6u);
    return -1;
#endif
}

/* ---- heap images (src/vm/image_host.blood) ----------------------------- */

/* Blood cannot give out the address of its heap. It writes two random words
 * into the unused heap words 6 and 7 instead. The run that holds both is the
 * heap. The answer in word 16 proves it to the caller, who clears all three.
 * Only pages in memory are read, as the page with the words is: reading an
 * untouched page would make it one more private page of this process. */
static uint64_t bp_img_ask(uint64_t at, uint64_t len, uint64_t bytes,
    uint64_t n0, uint64_t n1) {
    uint64_t pg = (uint64_t)sysconf(_SC_PAGESIZE);
    if (len < bytes || len - bytes > (64u << 20)) { return 0; }
    uint64_t pages = (len - bytes) / pg + 1u;
#ifdef __APPLE__
    static char here[1024];
#else
    static unsigned char here[1024];
#endif
    for (uint64_t p = 0; p < pages; p++) {
        if (p % sizeof here == 0) {
            uint64_t n = pages - p < sizeof here ? pages - p : sizeof here;
            if (mincore((void *)(uintptr_t)(at + p * pg), (size_t)(n * pg), here)
                != 0) { return 0; }
        }
        if ((here[p % sizeof here] & 1) == 0) { continue; }
        for (uint64_t k = 0; k <= 64u && p * pg + k + bytes <= len; k += 8u) {
            uint64_t base = at + p * pg + k;
            volatile uint64_t *w = (volatile uint64_t *)(uintptr_t)base;
            if (w[6] == n0 && w[7] == n1) {
                w[16] = n0 ^ ~n1;
                return base;
            }
        }
    }
    return 0;
}

/* The address of the heap of `bytes` bytes, or 0. Neighbouring maps with
 * read and write access count as one run, as the kernel may split them. */
static uint64_t bp_img_find(uint64_t n0, uint64_t n1, uint64_t bytes, int skip) {
    uint64_t run = 0, end = 0, base = 0;
#ifdef __APPLE__
    mach_vm_address_t at = 0;
    while (base == 0) {
        /* The place of the system libraries: hundreds of maps, and no heap. */
        if (skip && at >= SHARED_REGION_BASE
            && at - SHARED_REGION_BASE < SHARED_REGION_SIZE) {
            at = SHARED_REGION_BASE + SHARED_REGION_SIZE;
        }
        mach_vm_size_t size = 0;
        vm_region_basic_info_data_64_t info;
        mach_msg_type_number_t n = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t obj = MACH_PORT_NULL;
        if (mach_vm_region(mach_task_self(), &at, &size, VM_REGION_BASIC_INFO_64,
                (vm_region_info_t)&info, &n, &obj) != KERN_SUCCESS) { break; }
        int rw = (info.protection & (VM_PROT_READ | VM_PROT_WRITE))
            == (VM_PROT_READ | VM_PROT_WRITE);
        if (!rw || at != end) {
            base = bp_img_ask(run, end - run, bytes, n0, n1);
            run = at;
        }
        end = rw ? at + size : at;
        at += size;
    }
#else
    if (!skip) { return 0; }
    FILE *f = fopen("/proc/self/maps", "re");
    if (f == NULL) { return 0; }
    char line[512];
    while (base == 0 && fgets(line, sizeof line, f) != NULL) {
        unsigned long long lo = 0, hi = 0;
        char perm[5] = {0};
        if (sscanf(line, "%llx-%llx %4s", &lo, &hi, perm) != 3) { continue; }
        int rw = perm[0] == 'r' && perm[1] == 'w';
        if (!rw || lo != end) {
            base = bp_img_ask(run, end - run, bytes, n0, n1);
            run = lo;
        }
        end = rw ? hi : lo;
    }
    (void)fclose(f);
#endif
    return base != 0 ? base : bp_img_ask(run, end - run, bytes, n0, n1);
}

uint64_t bp_img_base(uint64_t n0, uint64_t n1, uint64_t bytes) {
    if (bytes < 17u * 8u) { return 0; }
    uint64_t base = bp_img_find(n0, n1, bytes, 1);
    return base != 0 ? base : bp_img_find(n0, n1, bytes, 0);
}

/* Makes `bytes` bytes of the heap zero again and gives their pages back. */
int32_t bp_img_clear(uint64_t base, uint64_t bytes) {
    uint64_t pg = (uint64_t)sysconf(_SC_PAGESIZE);
    uint64_t end = base + bytes;
    uint64_t lo = (base + pg - 1u) / pg * pg, hi = end / pg * pg;
    if (lo >= hi) {
        memset((void *)(uintptr_t)base, 0, (size_t)bytes);
        return 0;
    }
    memset((void *)(uintptr_t)base, 0, (size_t)(lo - base));
    memset((void *)(uintptr_t)hi, 0, (size_t)(end - hi));
    void *p = mmap((void *)(uintptr_t)lo, (size_t)(hi - lo), PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_FIXED | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? -1 : 0;
}

/* Maps file bytes `off ..` copy-on-write over the heap. A heap that does not
 * start on a page reads its first bytes instead. `off` and `base` must agree
 * modulo the page size. On failure the heap is zero again. */
int32_t bp_img_map(int32_t fd, uint64_t base, uint64_t off, uint64_t bytes) {
    uint64_t pg = (uint64_t)sysconf(_SC_PAGESIZE);
    if (off % pg != base % pg) { errno = EINVAL; return -1; }
    uint64_t head = (pg - base % pg) % pg;
    if (head > bytes) { head = bytes; }
    if (head != 0 && pread((int)fd, (void *)(uintptr_t)base, (size_t)head,
            (off_t)off) != (ssize_t)head) {
        (void)bp_img_clear(base, bytes);
        return -1;
    }
    if (bytes > head) {
        void *want = (void *)(uintptr_t)(base + head);
        if (mmap(want, (size_t)(bytes - head), PROT_READ | PROT_WRITE,
                MAP_PRIVATE | MAP_FIXED, (int)fd, (off_t)(off + head)) != want) {
            int saved = errno;
            if (bp_img_clear(base, bytes) != 0) { abort(); }
            errno = saved;
            return -1;
        }
    }
    return 0;
}

/* Writes the heap to the file at `off`. Blocks of zeros stay holes. */
int32_t bp_img_write(int32_t fd, uint64_t base, uint64_t off, uint64_t bytes) {
    static const uint8_t zero[65536];
    if (ftruncate((int)fd, (off_t)(off + bytes)) != 0) { return -1; }
    const uint8_t *src = (const uint8_t *)(uintptr_t)base;
    for (uint64_t at = 0; at < bytes;) {
        uint64_t n = bytes - at < sizeof zero ? bytes - at : sizeof zero;
        if (memcmp(src + at, zero, (size_t)n) == 0) { at += n; continue; }
        ssize_t k = pwrite((int)fd, src + at, (size_t)n, (off_t)(off + at));
        if (k < 0 && errno == EINTR) { continue; }
        if (k <= 0) { return -1; }
        at += (uint64_t)k;
    }
    return 0;
}

int32_t bp_img_close(int32_t fd) { return close((int)fd); }
int32_t bp_img_sync(int32_t fd) { return fsync((int)fd); }
