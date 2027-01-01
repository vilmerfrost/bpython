/* The libc calls behind `PosixExtHost` that Blood cannot make by itself: calls
 * std has no binding for, structs whose layout only C knows, and everything that
 * runs in a forked child. posix_ext_mod.blood does the rest. It checks arguments,
 * ends each path with a NUL, packs socket addresses and keeps the constants.
 *
 * Unless noted, a function returns -1 and sets errno when it fails. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <locale.h>
#include <poll.h>
#include <pthread.h>
#include <pwd.h>
#include <sched.h>
#include <semaphore.h>
#include <signal.h>
#include <spawn.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/times.h>
#include <sys/uio.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <syslog.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <libproc.h>
#else
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/random.h>
#include <sys/sendfile.h>
#endif

extern char **environ;
extern void bp_env_lock(void);
extern void bp_env_unlock(void);
extern void bp_env_reinit_child(void);
extern void bp_signal_reset_child(void);

/* Blood passes these as plain integer arrays. */
_Static_assert(sizeof(struct timespec) == 16, "timespec is two int64_t");
_Static_assert(sizeof(struct pollfd) == 8, "pollfd is one uint64_t");
_Static_assert(sizeof(fd_set) == 128, "fd_set is 16 uint64_t");
_Static_assert(sizeof(gid_t) == 4 && sizeof(uid_t) == 4, "ids are uint32_t");

/* Guards the process-wide state of the passwd, group, syslog and locale calls. */
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;

/* For calls that return their error number. */
static int32_t check(int rc) {
    if (rc != 0) { errno = rc; }
    return rc == 0 ? 0 : -1;
}

/* For calls where -1 is an answer unless errno is set. Clear errno first. */
static int32_t put_long(long v, int64_t *out) {
    *out = v;
    return v == -1 && errno != 0 ? -1 : 0;
}

/* ---- pwd and grp ------------------------------------------------------ */

static int pack_str(uint8_t *out, size_t cap, size_t *pos, const char *s) {
    size_t n = s != NULL ? strlen(s) + 1 : 1;
    if (*pos + n > cap) { return -1; }
    memcpy(out + *pos, s != NULL ? s : "", n);
    *pos += n;
    return 0;
}

static int pack_pair(uint8_t *out, size_t cap, size_t *pos, uint32_t a,
    uint32_t b) {
    uint32_t pair[2] = {a, b};
    if (*pos + sizeof(pair) > cap) { return -1; }
    memcpy(out + *pos, pair, sizeof(pair));
    *pos += sizeof(pair);
    return 0;
}

/* A record is the uid, the gid and five strings. */
static int pack_pw(const struct passwd *p, uint8_t *out, size_t cap, size_t *pos) {
    const char *field[] = {p->pw_name, p->pw_passwd, p->pw_gecos, p->pw_dir,
        p->pw_shell};
    int rc = pack_pair(out, cap, pos, p->pw_uid, p->pw_gid);
    for (int i = 0; i < 5; i++) { rc |= pack_str(out, cap, pos, field[i]); }
    return rc;
}

/* A record is the gid, the member count, the name, the password and the members. */
static int pack_gr(const struct group *g, uint8_t *out, size_t cap, size_t *pos) {
    uint32_t n = 0;
    while (g->gr_mem != NULL && g->gr_mem[n] != NULL) { n++; }
    int rc = pack_pair(out, cap, pos, g->gr_gid, n);
    rc |= pack_str(out, cap, pos, g->gr_name);
    rc |= pack_str(out, cap, pos, g->gr_passwd);
    for (uint32_t i = 0; i < n; i++) { rc |= pack_str(out, cap, pos, g->gr_mem[i]); }
    return rc;
}

/* Looks up `name`, or `uid` if `name` is NULL. Returns the length of the record, 0
 * if there is none, and fails with ERANGE if a buffer is too small. */
int32_t bp_getpw(const char *name, uint32_t uid, char *tmp, size_t tcap,
    uint8_t *out, size_t cap) {
    struct passwd pw, *res = NULL;
    size_t pos = 0;
    int rc = name != NULL ? getpwnam_r(name, &pw, tmp, tcap, &res)
                          : getpwuid_r(uid, &pw, tmp, tcap, &res);
    if (rc == 0 && res != NULL && pack_pw(res, out, cap, &pos) != 0) { rc = ERANGE; }
    return rc != 0 ? check(rc) : (int32_t)pos;
}

int32_t bp_getgr(const char *name, uint32_t gid, char *tmp, size_t tcap,
    uint8_t *out, size_t cap) {
    struct group gr, *res = NULL;
    size_t pos = 0;
    int rc = name != NULL ? getgrnam_r(name, &gr, tmp, tcap, &res)
                          : getgrgid_r(gid, &gr, tmp, tcap, &res);
    if (rc == 0 && res != NULL && pack_gr(res, out, cap, &pos) != 0) { rc = ERANGE; }
    return rc != 0 ? check(rc) : (int32_t)pos;
}

/* All records. Returns their length, or -2 if `out` is too small. */
int32_t bp_getpwall(uint8_t *out, size_t cap) {
    size_t pos = 0;
    int rc = 0;
    pthread_mutex_lock(&g_mu);
    setpwent();
    for (struct passwd *p; rc == 0 && (p = getpwent()) != NULL;) {
        rc = pack_pw(p, out, cap, &pos);
    }
    endpwent();
    pthread_mutex_unlock(&g_mu);
    return rc != 0 ? -2 : (int32_t)pos;
}

int32_t bp_getgrall(uint8_t *out, size_t cap) {
    size_t pos = 0;
    int rc = 0;
    pthread_mutex_lock(&g_mu);
    setgrent();
    for (struct group *g; rc == 0 && (g = getgrent()) != NULL;) {
        rc = pack_gr(g, out, cap, &pos);
    }
    endgrent();
    pthread_mutex_unlock(&g_mu);
    return rc != 0 ? -2 : (int32_t)pos;
}

/* ---- syslog ----------------------------------------------------------- */

/* openlog keeps the pointer it gets, so the name has to outlive the call. */
static char *g_ident = NULL;

void bp_openlog(const char *ident, int32_t opt, int32_t facility) {
    char *copy = ident[0] != '\0' ? strdup(ident) : NULL;
    pthread_mutex_lock(&g_mu);
    openlog(copy, opt, facility);
    free(g_ident);
    g_ident = copy;
    pthread_mutex_unlock(&g_mu);
}

void bp_closelog(void) {
    pthread_mutex_lock(&g_mu);
    closelog();
    free(g_ident);
    g_ident = NULL;
    pthread_mutex_unlock(&g_mu);
}

void bp_syslog(int32_t pri, const char *msg) {
    pthread_mutex_lock(&g_mu);
    syslog(pri, "%s", msg);
    pthread_mutex_unlock(&g_mu);
}

int32_t bp_setlogmask(int32_t mask) { return setlogmask(mask); }

/* ---- terminals -------------------------------------------------------- */

/* `flags6` gets the four mode words and the two speeds. Returns NCCS. */
int32_t bp_tcgetattr(int32_t fd, uint64_t *flags6, uint8_t *cc) {
    struct termios m;
    if (tcgetattr(fd, &m) != 0) { return -1; }
    flags6[0] = m.c_iflag;
    flags6[1] = m.c_oflag;
    flags6[2] = m.c_cflag;
    flags6[3] = m.c_lflag;
    flags6[4] = cfgetispeed(&m);
    flags6[5] = cfgetospeed(&m);
    memcpy(cc, m.c_cc, NCCS);
    return NCCS;
}

int32_t bp_tcsetattr(int32_t fd, int32_t when, const uint64_t *flags6,
    const uint8_t *cc, size_t cclen) {
    struct termios m;
    if (cclen < NCCS) { return check(EINVAL); }
    if (tcgetattr(fd, &m) != 0) { return -1; }
    m.c_iflag = (tcflag_t)flags6[0];
    m.c_oflag = (tcflag_t)flags6[1];
    m.c_cflag = (tcflag_t)flags6[2];
    m.c_lflag = (tcflag_t)flags6[3];
    if (cfsetispeed(&m, (speed_t)flags6[4]) != 0
        || cfsetospeed(&m, (speed_t)flags6[5]) != 0) {
        return -1;
    }
    memcpy(m.c_cc, cc, NCCS);
    return tcsetattr(fd, when, &m);
}

int32_t bp_tcdrain(int32_t fd) { return tcdrain(fd); }
int32_t bp_tcflush(int32_t fd, int32_t queue) { return tcflush(fd, queue); }
int32_t bp_tcflow(int32_t fd, int32_t action) { return tcflow(fd, action); }
int32_t bp_tcsendbreak(int32_t fd, int32_t len) { return tcsendbreak(fd, len); }
int32_t bp_tcgetpgrp(int32_t fd) { return tcgetpgrp(fd); }
int32_t bp_tcsetpgrp(int32_t fd, int32_t pgid) { return tcsetpgrp(fd, pgid); }
int32_t bp_isatty(int32_t fd) { return isatty(fd); }
int32_t bp_ttyname(int32_t fd, char *out, size_t cap) {
    return check(ttyname_r(fd, out, cap));
}

/* `ws4` is a struct winsize. */
int32_t bp_winsize(int32_t fd, int32_t set, uint16_t *ws4) {
    return ioctl(fd, set ? TIOCSWINSZ : TIOCGWINSZ, ws4);
}

int32_t bp_openpty(int32_t *out2) {
    char name[256];
    int slave = -1;
    int master = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);
    if (master < 0) { return -1; }
    if (grantpt(master) == 0 && unlockpt(master) == 0
        && ptsname_r(master, name, sizeof(name)) == 0) {
        slave = open(name, O_RDWR | O_NOCTTY | O_CLOEXEC);
    }
    if (slave < 0) {
        int saved = errno;
        close(master);
        return check(saved);
    }
    out2[0] = master;
    out2[1] = slave;
    return 0;
}

/* Makes `fd` the controlling terminal and the three standard descriptors. */
int32_t bp_login_tty(int32_t fd) {
    (void)setsid();
    if (ioctl(fd, TIOCSCTTY, (char *)NULL) == -1) { return -1; }
    for (int to = 0; to < 3; to++) {
        while (dup2(fd, to) == -1 && errno == EINTR) {}
    }
    if (fd > 2) { (void)close(fd); }
    return 0;
}

/* ---- system information ----------------------------------------------- */

/* `out` is a struct utsname. */
int32_t bp_uname(uint8_t *out, size_t cap) {
    return cap < sizeof(struct utsname) ? check(ERANGE) : uname((struct utsname *)out);
}

/* Reads the file system of `path`, or of `fd` if `path` is NULL. */
int32_t bp_statvfs(const char *path, int32_t fd, int64_t *out11) {
    struct statvfs s;
    if ((path != NULL ? statvfs(path, &s) : fstatvfs(fd, &s)) != 0) { return -1; }
    const int64_t v[11] = {(int64_t)s.f_bsize, (int64_t)s.f_frsize,
        (int64_t)s.f_blocks, (int64_t)s.f_bfree, (int64_t)s.f_bavail,
        (int64_t)s.f_files, (int64_t)s.f_ffree, (int64_t)s.f_favail,
        (int64_t)s.f_flag, (int64_t)s.f_namemax, (int64_t)s.f_fsid};
    memcpy(out11, v, sizeof(v));
    return 0;
}

int32_t bp_getloadavg(double *out3) {
    return getloadavg(out3, 3) == 3 ? 0 : check(ENOSYS);
}

/* Clock ticks: user, system, both of the children, elapsed. */
int32_t bp_times(int64_t *out5) {
    struct tms t;
    clock_t now = times(&t);
    if (now == (clock_t)-1) { return -1; }
    const int64_t v[5] = {(int64_t)t.tms_utime, (int64_t)t.tms_stime,
        (int64_t)t.tms_cutime, (int64_t)t.tms_cstime, (int64_t)now};
    memcpy(out5, v, sizeof(v));
    return 0;
}

int32_t bp_sysconf(int32_t name, int64_t *out) {
    errno = 0;
    return put_long(sysconf(name), out);
}
int32_t bp_pathconf(const char *path, int32_t name, int64_t *out) {
    errno = 0;
    return put_long(pathconf(path, name), out);
}
int32_t bp_fpathconf(int32_t fd, int32_t name, int64_t *out) {
    errno = 0;
    return put_long(fpathconf(fd, name), out);
}
int32_t bp_nice(int32_t inc, int64_t *out) {
    errno = 0;
    return put_long(nice(inc), out);
}
/* 0 if `name` has no value. */
int32_t bp_confstr(int32_t name, char *out, size_t cap) {
    errno = 0;
    size_t n = confstr(name, out, cap);
    return n == 0 && errno != 0 ? -1 : (int32_t)n;
}

/* ---- time ------------------------------------------------------------- */

/* A `ts` is a struct timespec: seconds, nanoseconds. */
int32_t bp_clock_gettime(int32_t clk, int64_t *ts) {
    return clock_gettime((clockid_t)clk, (struct timespec *)ts);
}
int32_t bp_clock_getres(int32_t clk, int64_t *ts) {
    return clock_getres((clockid_t)clk, (struct timespec *)ts);
}
int32_t bp_clock_settime(int32_t clk, const int64_t *ts) {
    return clock_settime((clockid_t)clk, (const struct timespec *)ts);
}

static int local_month(int year, int mon, struct tm *out) {
    struct tm tm = {.tm_year = year, .tm_mon = mon, .tm_mday = 1, .tm_isdst = -1};
    time_t t = mktime(&tm);
    return t != (time_t)-1 && localtime_r(&t, out) != NULL;
}

/* Finds time.timezone, time.altzone, time.daylight and the two names of
 * time.tzname the way CPython does, from January 1 and July 1 of this year. */
int32_t bp_tzset_info(int64_t *out3, uint8_t *names, size_t cap) {
    struct tm now, jan, jul;
    size_t pos = 0;
    bp_env_lock();
    tzset();
    time_t t = time(NULL);
    const char *n0 = tzname[0], *n1 = tzname[1] != NULL ? tzname[1] : n0;
    out3[0] = out3[1] = timezone;
    out3[2] = 0;
    if (localtime_r(&t, &now) != NULL && local_month(now.tm_year, 0, &jan)
        && local_month(now.tm_year, 6, &jul)) {
        int north = jan.tm_isdst <= 0 && jul.tm_isdst > 0;
        int south = jul.tm_isdst <= 0 && jan.tm_isdst > 0;
        const struct tm *std = south ? &jul : &jan;
        const struct tm *dst = north ? &jul : &jan;
        out3[0] = -(int64_t)std->tm_gmtoff;
        out3[1] = -(int64_t)dst->tm_gmtoff;
        out3[2] = north || south;
        n0 = std->tm_zone;
        n1 = dst->tm_zone;
    }
    int rc = pack_str(names, cap, &pos, n0) | pack_str(names, cap, &pos, n1);
    bp_env_unlock();
    return rc != 0 ? -1 : (int32_t)pos;
}

/* `out2` gets the offset from UTC and the DST flag. Returns the length of the zone
 * name, which is cut to `cap`. */
int32_t bp_localtime_off(int64_t secs, int64_t *out2, char *zone, size_t cap) {
    time_t t = (time_t)secs;
    struct tm tm;
    size_t n = 0;
    bp_env_lock();
    errno = 0;
    int ok = localtime_r(&t, &tm) != NULL;
    int saved = errno;
    if (ok) {
        out2[0] = tm.tm_gmtoff;
        out2[1] = tm.tm_isdst;
        n = tm.tm_zone != NULL ? strnlen(tm.tm_zone, cap) : 0;
        memcpy(zone, tm.tm_zone != NULL ? tm.tm_zone : "", n);
    }
    bp_env_unlock();
    return ok ? (int32_t)n : check(saved != 0 ? saved : EINVAL);
}

/* ---- locale ----------------------------------------------------------- */

/* Returns the length of the name, -1 if the locale is unknown, -3 if `out` is too
 * small. */
int32_t bp_setlocale(int32_t cat, const char *val, char *out, size_t cap) {
    pthread_mutex_lock(&g_mu);
    const char *res = setlocale(cat, val);
    size_t n = res != NULL ? strlen(res) : 0;
    if (n <= cap) { memcpy(out, res != NULL ? res : "", n); }
    pthread_mutex_unlock(&g_mu);
    return res == NULL ? -1 : n > cap ? -3 : (int32_t)n;
}

int32_t bp_localeconv(uint8_t *strs, size_t cap, int32_t *ints8) {
    size_t pos = 0;
    int rc = 0;
    pthread_mutex_lock(&g_mu);
    const struct lconv *lc = localeconv();
    const char *s[] = {lc->decimal_point, lc->thousands_sep, lc->grouping,
        lc->int_curr_symbol, lc->currency_symbol, lc->mon_decimal_point,
        lc->mon_thousands_sep, lc->mon_grouping, lc->positive_sign,
        lc->negative_sign};
    const char v[] = {lc->int_frac_digits, lc->frac_digits, lc->p_cs_precedes,
        lc->p_sep_by_space, lc->n_cs_precedes, lc->n_sep_by_space,
        lc->p_sign_posn, lc->n_sign_posn};
    for (int i = 0; i < 10; i++) { rc |= pack_str(strs, cap, &pos, s[i]); }
    for (int i = 0; i < 8; i++) { ints8[i] = (unsigned char)v[i]; }
    pthread_mutex_unlock(&g_mu);
    return rc != 0 ? -1 : (int32_t)pos;
}

int32_t bp_strcoll(const char *a, const char *b) {
    pthread_mutex_lock(&g_mu);
    int r = strcoll(a, b);
    pthread_mutex_unlock(&g_mu);
    return r;
}

int64_t bp_strxfrm(const char *s, char *out, size_t cap) {
    pthread_mutex_lock(&g_mu);
    size_t need = strxfrm(out, s, cap);
    pthread_mutex_unlock(&g_mu);
    return (int64_t)need;
}

/* ---- files ------------------------------------------------------------ */

/* Reads `path` at `dirfd`, or `dirfd` itself if `path` is NULL. */
int32_t bp_stat(int32_t dirfd, const char *path, int32_t flags, int64_t *out16) {
    struct stat s;
    if ((path != NULL ? fstatat(dirfd, path, &s, flags) : fstat(dirfd, &s)) != 0) {
        return -1;
    }
#ifdef __APPLE__
    const struct timespec a = s.st_atimespec, m = s.st_mtimespec, c = s.st_ctimespec;
#else
    const struct timespec a = s.st_atim, m = s.st_mtim, c = s.st_ctim;
#endif
    const int64_t v[16] = {s.st_mode, (int64_t)s.st_ino, (int64_t)s.st_dev,
        (int64_t)s.st_nlink, s.st_uid, s.st_gid, s.st_size, a.tv_sec, a.tv_nsec,
        m.tv_sec, m.tv_nsec, c.tv_sec, c.tv_nsec, s.st_blksize, s.st_blocks,
        (int64_t)s.st_rdev};
    memcpy(out16, v, sizeof(v));
    return 0;
}

int32_t bp_openat(int32_t d, const char *path, int32_t flags, uint32_t mode) {
    int fd;
    do { fd = openat(d, path, flags, (mode_t)mode); } while (fd < 0 && errno == EINTR);
    return fd;
}
int32_t bp_unlinkat(int32_t d, const char *path, int32_t flags) {
    return unlinkat(d, path, flags);
}
int32_t bp_mkdirat(int32_t d, const char *path, uint32_t mode) {
    return mkdirat(d, path, (mode_t)mode);
}
int32_t bp_mkfifoat(int32_t d, const char *path, uint32_t mode) {
    return mkfifoat(d, path, (mode_t)mode);
}
int32_t bp_mknodat(int32_t d, const char *path, uint32_t mode, uint64_t dev) {
    return mknodat(d, path, (mode_t)mode, (dev_t)dev);
}
int32_t bp_renameat(int32_t od, const char *from, int32_t nd, const char *to) {
    return renameat(od, from, nd, to);
}
int32_t bp_linkat(int32_t od, const char *from, int32_t nd, const char *to,
    int32_t flags) {
    return linkat(od, from, nd, to, flags);
}
int32_t bp_symlinkat(const char *target, int32_t d, const char *path) {
    return symlinkat(target, d, path);
}
int32_t bp_readlinkat(int32_t d, const char *path, char *out, size_t cap) {
    return (int32_t)readlinkat(d, path, out, cap);
}
int32_t bp_faccessat(int32_t d, const char *path, int32_t mode, int32_t flags) {
    return faccessat(d, path, mode, flags);
}
int32_t bp_fchmodat(int32_t d, const char *path, uint32_t mode, int32_t flags) {
    return fchmodat(d, path, (mode_t)mode, flags);
}
int32_t bp_fchownat(int32_t d, const char *path, uint32_t uid, uint32_t gid,
    int32_t flags) {
    return fchownat(d, path, uid, gid, flags);
}
/* `ts2` is two struct timespec, or NULL for the current time. */
int32_t bp_utimensat(int32_t d, const char *path, const int64_t *ts2, int32_t flags) {
    return utimensat(d, path, (const struct timespec *)ts2, flags);
}
int32_t bp_futimens(int32_t fd, const int64_t *ts2) {
    return futimens(fd, (const struct timespec *)ts2);
}
int32_t bp_chroot(const char *path) { return chroot(path); }
int32_t bp_getcwd(char *out, size_t cap) { return getcwd(out, cap) != NULL ? 0 : -1; }
uint32_t bp_umask(uint32_t mask) { return umask((mode_t)mask); }
void bp_sync(void) { sync(); }
int32_t bp_posix_lockf(int32_t fd, int32_t cmd, int64_t len) { return lockf(fd, cmd, len); }

/* Returns how much it sent. After a partial send it does not fail. */
int64_t bp_sendfile(int32_t out_fd, int32_t in_fd, int64_t *off, uint64_t count) {
#ifdef __APPLE__
    off_t len = (off_t)count;
    int rc = sendfile(in_fd, out_fd, *off, &len, NULL, 0);
    return rc < 0 && len == 0 ? -1 : len;
#else
    return sendfile(out_fd, in_fd, off, count);
#endif
}

/* `how` is 0 to follow links, 1 for the link itself and 2 for `fd`. */
#ifdef __APPLE__
#define XOPT (how != 0 ? XATTR_NOFOLLOW : 0)
int64_t bp_listxattr(int32_t how, int32_t fd, const char *path, char *out, size_t cap) {
    return how == 2 ? flistxattr(fd, out, cap, 0) : listxattr(path, out, cap, XOPT);
}
int64_t bp_getxattr(int32_t how, int32_t fd, const char *path, const char *name,
    void *out, size_t cap) {
    return how == 2 ? fgetxattr(fd, name, out, cap, 0, 0)
                    : getxattr(path, name, out, cap, 0, XOPT);
}
int32_t bp_setxattr(int32_t how, int32_t fd, const char *path, const char *name,
    const void *val, size_t len, int32_t flags) {
    return how == 2 ? fsetxattr(fd, name, val, len, 0, flags)
                    : setxattr(path, name, val, len, 0, flags | XOPT);
}
int32_t bp_removexattr(int32_t how, int32_t fd, const char *path, const char *name) {
    return how == 2 ? fremovexattr(fd, name, 0) : removexattr(path, name, XOPT);
}
#else
int64_t bp_listxattr(int32_t how, int32_t fd, const char *path, char *out, size_t cap) {
    return how == 2 ? flistxattr(fd, out, cap)
        : how == 1 ? llistxattr(path, out, cap) : listxattr(path, out, cap);
}
int64_t bp_getxattr(int32_t how, int32_t fd, const char *path, const char *name,
    void *out, size_t cap) {
    return how == 2 ? fgetxattr(fd, name, out, cap)
        : how == 1 ? lgetxattr(path, name, out, cap) : getxattr(path, name, out, cap);
}
int32_t bp_setxattr(int32_t how, int32_t fd, const char *path, const char *name,
    const void *val, size_t len, int32_t flags) {
    return how == 2 ? fsetxattr(fd, name, val, len, flags)
        : how == 1 ? lsetxattr(path, name, val, len, flags)
                   : setxattr(path, name, val, len, flags);
}
int32_t bp_removexattr(int32_t how, int32_t fd, const char *path, const char *name) {
    return how == 2 ? fremovexattr(fd, name)
        : how == 1 ? lremovexattr(path, name) : removexattr(path, name);
}
#endif

/* ---- identity --------------------------------------------------------- */

int32_t bp_getgroups(uint32_t *out, size_t cap) { return getgroups((int)cap, out); }
int32_t bp_setgroups(const uint32_t *ids, size_t n) { return setgroups(n, ids); }
int32_t bp_initgroups(const char *user, uint32_t gid) { return initgroups(user, gid); }
/* `n` holds the room in `out` and gets the number of groups. */
int32_t bp_getgrouplist(const char *user, uint32_t gid, uint32_t *out, int32_t *n) {
    return getgrouplist(user, gid, (void *)out, n);
}
int32_t bp_getlogin(char *out, size_t cap) { return check(getlogin_r(out, cap)); }
int32_t bp_setuid(uint32_t uid) { return setuid(uid); }
int32_t bp_setgid(uint32_t gid) { return setgid(gid); }
int32_t bp_seteuid(uint32_t uid) { return seteuid(uid); }
int32_t bp_setegid(uint32_t gid) { return setegid(gid); }
int32_t bp_setreuid(uint32_t r, uint32_t e) { return setreuid(r, e); }
int32_t bp_setregid(uint32_t r, uint32_t e) { return setregid(r, e); }
int32_t bp_setpgid(int32_t pid, int32_t pgid) { return setpgid(pid, pgid); }
int32_t bp_killpg(int32_t pgid, int32_t sig) { return killpg(pgid, sig); }
int32_t bp_setsid(void) { return setsid(); }
int32_t bp_getsid(int32_t pid) { return getsid(pid); }
int32_t bp_sched_prio_min(int32_t policy) { return sched_get_priority_min(policy); }
int32_t bp_sched_prio_max(int32_t policy) { return sched_get_priority_max(policy); }
int32_t bp_sched_yield(void) { return sched_yield(); }

/* ---- calls only Linux has --------------------------------------------- */

#ifndef __APPLE__
int32_t bp_unshare(int32_t flags) { return unshare(flags); }
int32_t bp_setns(int32_t fd, int32_t type) { return setns(fd, type); }
int32_t bp_getresuid(uint32_t *o) { return getresuid(&o[0], &o[1], &o[2]); }
int32_t bp_getresgid(uint32_t *o) { return getresgid(&o[0], &o[1], &o[2]); }
int32_t bp_setresuid(uint32_t r, uint32_t e, uint32_t s) { return setresuid(r, e, s); }
int32_t bp_setresgid(uint32_t r, uint32_t e, uint32_t s) { return setresgid(r, e, s); }
int32_t bp_memfd_create(const char *name, uint32_t flags) {
    return memfd_create(name, flags);
}
int64_t bp_getrandom(uint8_t *out, size_t cap, uint32_t flags) {
    return getrandom(out, cap, flags);
}
int32_t bp_posix_fadvise(int32_t fd, int64_t off, int64_t len, int32_t advice) {
    return check(posix_fadvise(fd, off, len, advice));
}
int32_t bp_posix_fallocate(int32_t fd, int64_t off, int64_t len) {
    return check(posix_fallocate(fd, off, len));
}
int64_t bp_preadv2(int32_t fd, uint8_t *buf, size_t len, int64_t off, int32_t flags) {
    struct iovec iov = {buf, len};
    return preadv2(fd, &iov, 1, off, flags);
}
int64_t bp_pwritev2(int32_t fd, uint8_t *buf, size_t len, int64_t off, int32_t flags) {
    struct iovec iov = {buf, len};
    return pwritev2(fd, &iov, 1, off, flags);
}
/* A NULL offset means the position of the descriptor. */
int64_t bp_copy_file_range(int32_t in, const int64_t *in_off, int32_t out,
    const int64_t *out_off, uint64_t n) {
    off_t a = in_off != NULL ? *in_off : 0, b = out_off != NULL ? *out_off : 0;
    return copy_file_range(in, in_off != NULL ? &a : NULL, out,
        out_off != NULL ? &b : NULL, n, 0);
}
int64_t bp_splice(int32_t in, const int64_t *in_off, int32_t out,
    const int64_t *out_off, uint64_t n, uint32_t flags) {
    off_t a = in_off != NULL ? *in_off : 0, b = out_off != NULL ? *out_off : 0;
    return splice(in, in_off != NULL ? &a : NULL, out,
        out_off != NULL ? &b : NULL, n, flags);
}
int32_t bp_sched_getscheduler(int32_t pid) { return sched_getscheduler(pid); }
int32_t bp_sched_setscheduler(int32_t pid, int32_t policy, int32_t prio) {
    struct sched_param sp = {.sched_priority = prio};
    return sched_setscheduler(pid, policy, &sp);
}
int32_t bp_sem_getvalue(uint64_t h, int32_t *out) { return sem_getvalue((sem_t *)h, out); }
int32_t bp_sem_timedwait(uint64_t h, const int64_t *ts) {
    return sem_timedwait((sem_t *)h, (const struct timespec *)ts);
}
int64_t bp_os_mremap(uint64_t addr, uint64_t old_len, uint64_t new_len) {
    return (int64_t)mremap((void *)addr, old_len, new_len, MREMAP_MAYMOVE);
}
int32_t bp_eventfd(uint32_t value, int32_t flags) { return eventfd(value, flags); }
int32_t bp_epoll_create1(int32_t flags) { return epoll_create1(flags | EPOLL_CLOEXEC); }
int32_t bp_epoll_ctl(int32_t ep, int32_t op, int32_t fd, uint32_t events) {
    struct epoll_event ev = {.events = events, .data.fd = fd};
    return epoll_ctl(ep, op, fd, &ev);
}
int32_t bp_epoll_wait(int32_t ep, int32_t *fds, uint32_t *events, int32_t n,
    int32_t timeout_ms) {
    struct epoll_event *ev = malloc((size_t)n * sizeof(*ev));
    if (ev == NULL) { return -1; }
    int rc = epoll_wait(ep, ev, n, timeout_ms);
    int saved = errno;
    for (int i = 0; i < rc; i++) {
        fds[i] = ev[i].data.fd;
        events[i] = ev[i].events;
    }
    free(ev);
    errno = saved;
    return rc;
}
#endif

int32_t bp_pipe2(int32_t *out2, int32_t flags) {
#ifdef __APPLE__
    (void)flags; /* The caller sets them. */
    return pipe(out2);
#else
    return pipe2(out2, flags);
#endif
}

/* ---- sockets ---------------------------------------------------------- */

/* An address is the bytes of a sockaddr. */
int32_t bp_inet_pton(int32_t fam, const char *s, uint8_t *out) {
    return inet_pton(fam, s, out);
}
int32_t bp_inet_ntop(int32_t fam, const uint8_t *in, char *out, size_t cap) {
    return inet_ntop(fam, in, out, (socklen_t)cap) != NULL ? 0 : -1;
}
int32_t bp_bind(int32_t fd, const uint8_t *sa, uint32_t len) {
    return bind(fd, (const struct sockaddr *)sa, len);
}
int32_t bp_connect(int32_t fd, const uint8_t *sa, uint32_t len) {
    return connect(fd, (const struct sockaddr *)sa, len);
}
/* Returns the length of the address, which can be more than `cap`. */
int32_t bp_sockname(int32_t fd, int32_t peer, uint8_t *sa, size_t cap) {
    socklen_t n = (socklen_t)cap;
    int rc = peer ? getpeername(fd, (struct sockaddr *)sa, &n)
                  : getsockname(fd, (struct sockaddr *)sa, &n);
    return rc != 0 ? -1 : (int32_t)n;
}
int32_t bp_setsockopt(int32_t fd, int32_t level, int32_t name, const uint8_t *val,
    uint32_t len) {
    return setsockopt(fd, level, name, val, len);
}
int32_t bp_getsockopt(int32_t fd, int32_t level, int32_t name, uint8_t *val, size_t cap) {
    socklen_t n = (socklen_t)cap;
    return getsockopt(fd, level, name, val, &n) != 0 ? -1 : (int32_t)n;
}
int64_t bp_sendto(int32_t fd, const uint8_t *buf, size_t len, int32_t flags,
    const uint8_t *sa, uint32_t salen) {
    return sendto(fd, buf, len, flags,
        salen != 0 ? (const struct sockaddr *)sa : NULL, salen);
}
int64_t bp_recv(int32_t fd, uint8_t *buf, size_t len, int32_t flags) {
    return recv(fd, buf, len, flags);
}
int64_t bp_recvfrom(int32_t fd, uint8_t *buf, size_t len, int32_t flags, uint8_t *sa,
    size_t cap, int32_t *salen) {
    socklen_t n = (socklen_t)cap;
    ssize_t rc = recvfrom(fd, buf, len, flags, (struct sockaddr *)sa, &n);
    *salen = (int32_t)n;
    return rc;
}

/* `hdr` has a level, a type and a length for each message in `anc`. */
int64_t bp_sendmsg(int32_t fd, const uint8_t *data, size_t len, const int32_t *hdr,
    size_t hdr_len, const uint8_t *anc, size_t anc_len, int32_t flags,
    const uint8_t *sa, uint32_t salen) {
    struct iovec iov = {(void *)(uintptr_t)data, len};
    struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = len > 0,
        .msg_name = salen != 0 ? (void *)(uintptr_t)sa : NULL, .msg_namelen = salen};
    size_t n = hdr_len / 3, total = 0, used = 0;
    for (size_t i = 0; i < n; i++) {
        if (hdr[i * 3 + 2] < 0) { return check(EINVAL); }
        total += CMSG_SPACE((size_t)hdr[i * 3 + 2]);
        used += (size_t)hdr[i * 3 + 2];
    }
    if (used > anc_len) { return check(EINVAL); }
    if (n > 0) {
        msg.msg_control = calloc(1, total);
        if (msg.msg_control == NULL) { return -1; }
        msg.msg_controllen = total;
    }
    struct cmsghdr *cm = n > 0 ? CMSG_FIRSTHDR(&msg) : NULL;
    for (; cm != NULL && n > 0; n--, hdr += 3) {
        cm->cmsg_level = hdr[0];
        cm->cmsg_type = hdr[1];
        cm->cmsg_len = CMSG_LEN((size_t)hdr[2]);
        memcpy(CMSG_DATA(cm), anc, (size_t)hdr[2]);
        anc += hdr[2];
        cm = CMSG_NXTHDR(&msg, cm);
    }
    ssize_t rc = sendmsg(fd, &msg, flags);
    int saved = errno;
    free(msg.msg_control);
    errno = saved;
    return rc;
}

/* `counts4` gets the number of control messages, the bytes in `anc`, the length of
 * the address and the message flags. */
int64_t bp_recvmsg(int32_t fd, uint8_t *data, size_t len, int32_t anc_size,
    int32_t flags, int32_t *hdr, size_t hdr_cap, uint8_t *anc, size_t anc_cap,
    uint8_t *sa, size_t sa_cap, int32_t *counts4) {
    struct iovec iov = {data, len};
    struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = len > 0, .msg_name = sa,
        .msg_namelen = (socklen_t)sa_cap};
    uint8_t *ctl = NULL;
    size_t n = 0, pos = 0;
    if (anc_size > 0) {
        ctl = calloc(1, (size_t)anc_size);
        if (ctl == NULL) { return -1; }
        msg.msg_control = ctl;
        msg.msg_controllen = (size_t)anc_size;
    }
    ssize_t rc = recvmsg(fd, &msg, flags);
    int saved = errno;
    const uint8_t *end = ctl + msg.msg_controllen;
    struct cmsghdr *cm = rc >= 0 && ctl != NULL ? CMSG_FIRSTHDR(&msg) : NULL;
    for (; cm != NULL && cm->cmsg_len >= CMSG_LEN(0); cm = CMSG_NXTHDR(&msg, cm)) {
        const uint8_t *p = CMSG_DATA(cm);
        if (p > end) { break; }
        size_t left = (size_t)(end - p), size = cm->cmsg_len - CMSG_LEN(0);
        if (size > left) { size = left; }
        if (n * 3 + 3 <= hdr_cap && pos + size <= anc_cap) {
            hdr[n * 3] = cm->cmsg_level;
            hdr[n * 3 + 1] = cm->cmsg_type;
            hdr[n * 3 + 2] = (int32_t)size;
            memcpy(anc + pos, p, size);
            pos += size;
            n++;
        } else if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
            /* No room to hand these descriptors over, so do not leak them. */
            for (size_t i = 0; i + sizeof(int) <= size; i += sizeof(int)) {
                int got;
                memcpy(&got, p + i, sizeof(int));
                (void)close(got);
            }
        }
    }
    counts4[0] = (int32_t)n;
    counts4[1] = (int32_t)pos;
    counts4[2] = (int32_t)msg.msg_namelen;
    counts4[3] = msg.msg_flags;
    free(ctl);
    errno = saved;
    return rc;
}

/* `sets48` is the read, the write and the error fd_set. No limit if `us` < 0. */
int32_t bp_select(int32_t nfds, uint64_t *sets48, int64_t us) {
    fd_set *s = (fd_set *)sets48;
    struct timeval tv = {.tv_sec = (time_t)(us / 1000000),
        .tv_usec = (suseconds_t)(us % 1000000)};
    return select(nfds, &s[0], &s[1], &s[2], us >= 0 ? &tv : NULL);
}

/* Each entry of `p` is a struct pollfd. */
int32_t bp_poll(uint64_t *p, size_t n, int32_t timeout_ms) {
    return poll((struct pollfd *)p, (nfds_t)n, timeout_ms);
}

/* ---- shared memory and semaphores ------------------------------------- */

int32_t bp_shm_open(const char *name, int32_t flags, uint32_t mode) {
    return shm_open(name, flags, (mode_t)mode);
}
int32_t bp_shm_unlink(const char *name) { return shm_unlink(name); }
/* Opens an existing semaphore if `value` < 0, else makes a new one. */
int32_t bp_sem_open(const char *name, int64_t value, uint64_t *out) {
    sem_t *s = value < 0 ? sem_open(name, 0)
        : sem_open(name, O_CREAT | O_EXCL, (mode_t)0600, (unsigned)value);
    *out = (uint64_t)s;
    return s == SEM_FAILED ? -1 : 0;
}
int32_t bp_sem_unlink(const char *name) { return sem_unlink(name); }
int32_t bp_sem_close(uint64_t h) { return sem_close((sem_t *)h); }
int32_t bp_sem_wait(uint64_t h) { return sem_wait((sem_t *)h); }
int32_t bp_sem_trywait(uint64_t h) { return sem_trywait((sem_t *)h); }
int32_t bp_sem_post(uint64_t h) { return sem_post((sem_t *)h); }

/* ---- memory ----------------------------------------------------------- */

/* Returns the address. MAP_FAILED is -1. */
int64_t bp_os_mmap(uint64_t len, int32_t prot, int32_t flags, int32_t fd, int64_t off) {
    return (int64_t)mmap(NULL, len, prot, fd < 0 ? flags | MAP_ANONYMOUS : flags, fd, off);
}
int32_t bp_os_munmap(uint64_t addr, uint64_t len) { return munmap((void *)addr, len); }
int32_t bp_os_msync(uint64_t addr, uint64_t len) {
    return msync((void *)addr, len, MS_SYNC);
}
int32_t bp_os_madvise(uint64_t addr, uint64_t len, int32_t advice) {
    return madvise((void *)addr, len, advice);
}
uint8_t bp_mmap_get_byte(uint64_t addr, uint64_t i) { return ((uint8_t *)addr)[i]; }
void bp_mmap_set_byte(uint64_t addr, uint64_t i, uint8_t v) { ((uint8_t *)addr)[i] = v; }
uint64_t bp_raw_ld_u64(uint64_t addr) {
    uint64_t v;
    memcpy(&v, (const void *)addr, sizeof(v));
    return v;
}
void bp_raw_st_u64(uint64_t addr, uint64_t v) { memcpy((void *)addr, &v, sizeof(v)); }
void bp_mmap_read(uint64_t addr, uint8_t *dst, size_t len) {
    memcpy(dst, (const void *)addr, len);
}
void bp_mmap_write(uint64_t addr, const uint8_t *src, size_t len) {
    memcpy((void *)addr, src, len);
}
void bp_mmap_move(uint64_t dst, uint64_t src, uint64_t len) {
    memmove((void *)dst, (const void *)src, len);
}
/* The offset of `needle` in the `len` bytes at `addr`, or -1. It is not empty. */
int64_t bp_mmap_find(uint64_t addr, uint64_t len, const uint8_t *needle, size_t n,
    int32_t last) {
    const uint8_t *base = (const uint8_t *)addr;
    if (!last) {
        const uint8_t *hit = n == 1 ? memchr(base, needle[0], len)
                                    : memmem(base, len, needle, n);
        return hit != NULL ? hit - base : -1;
    }
    for (int64_t i = (int64_t)(len - n); len >= n && i >= 0; i--) {
        if (base[i] == needle[0] && memcmp(base + i, needle, n) == 0) { return i; }
    }
    return -1;
}

/* ---- processes -------------------------------------------------------- */

/* Points into `buf`, which holds `count` strings, each with its NUL. */
static char **str_vec(const uint8_t *buf, size_t len, int32_t count) {
    if (count < 0) { errno = EINVAL; return NULL; }
    char **vec = calloc((size_t)count + 1, sizeof(char *));
    const uint8_t *p = buf, *end = buf + len;
    for (int32_t i = 0; vec != NULL && i < count; i++) {
        const uint8_t *nul = p < end ? memchr(p, 0, (size_t)(end - p)) : NULL;
        if (nul == NULL) {
            free(vec);
            errno = EINVAL;
            return NULL;
        }
        vec[i] = (char *)(uintptr_t)p;
        p = nul + 1;
    }
    return vec;
}

/* The same for an environment, where a negative count means our own. */
static char **env_vec(const uint8_t *buf, size_t len, int32_t count) {
    return count < 0 ? environ : str_vec(buf, len, count);
}

static void free_env(char **envp, int32_t count) {
    if (count >= 0) { free(envp); }
}

/* Runs the file open as `fd` if `path` is NULL. Returns only on failure. */
int32_t bp_execve(int32_t fd, const char *path, const uint8_t *args, size_t alen,
    int32_t argc, const uint8_t *envs, size_t elen, int32_t envc) {
    char **argv = str_vec(args, alen, argc);
    char **envp = argv != NULL ? env_vec(envs, elen, envc) : NULL;
    if (envp != NULL) {
        if (path != NULL) {
            execve(path, argv, envp);
        } else {
#ifdef __APPLE__
            (void)fd;
            errno = ENOSYS;
#else
            fexecve(fd, argv, envp);
#endif
        }
    }
    int saved = errno;
    free(argv);
    free_env(envp, envc);
    return check(saved);
}

static sigset_t sig_set(uint64_t mask) {
    sigset_t s;
    sigemptyset(&s);
    for (int i = 0; i < 64; i++) {
        if (mask >> i & 1) { sigaddset(&s, i + 1); }
    }
    return s;
}

static int spawn_actions(posix_spawn_file_actions_t *fa, const int64_t *ops, size_t n,
    const uint8_t *paths, size_t plen) {
    int rc = 0;
    for (; rc == 0 && n >= 5; n -= 5, ops += 5) {
        int fd = (int)ops[1];
        if (ops[0] == 0 && (uint64_t)ops[2] < plen) {
            rc = posix_spawn_file_actions_addopen(fa, fd, (const char *)paths + ops[2],
                (int)ops[3], (mode_t)ops[4]);
        } else if (ops[0] == 1) {
            rc = posix_spawn_file_actions_addclose(fa, fd);
        } else if (ops[0] == 2) {
            rc = posix_spawn_file_actions_adddup2(fa, fd, (int)ops[2]);
        } else {
            rc = EINVAL;
        }
    }
    return rc;
}

static int spawn_attrs(posix_spawnattr_t *at, const int64_t *opts) {
    short flags = 0;
    int rc = 0;
    if (opts[1]) {
        flags |= POSIX_SPAWN_SETPGROUP;
        rc = posix_spawnattr_setpgroup(at, (pid_t)opts[2]);
    }
    if (opts[3]) { flags |= POSIX_SPAWN_RESETIDS; }
#ifdef POSIX_SPAWN_SETSID
    if (opts[4]) { flags |= POSIX_SPAWN_SETSID; }
#endif
    if (rc == 0 && opts[5]) {
        sigset_t s = sig_set((uint64_t)opts[6]);
        flags |= POSIX_SPAWN_SETSIGMASK;
        rc = posix_spawnattr_setsigmask(at, &s);
    }
    if (rc == 0 && opts[7]) {
        sigset_t s = sig_set((uint64_t)opts[8]);
        flags |= POSIX_SPAWN_SETSIGDEF;
        rc = posix_spawnattr_setsigdefault(at, &s);
    }
#ifdef POSIX_SPAWN_SETSCHEDULER
    if (rc == 0 && opts[9]) {
        struct sched_param sp = {.sched_priority = (int)opts[12]};
        flags |= opts[10] ? POSIX_SPAWN_SETSCHEDULER : POSIX_SPAWN_SETSCHEDPARAM;
        if (opts[10]) { rc = posix_spawnattr_setschedpolicy(at, (int)opts[11]); }
        if (rc == 0) { rc = posix_spawnattr_setschedparam(at, &sp); }
    }
#endif
    return rc != 0 ? rc : posix_spawnattr_setflags(at, flags);
}

/* Returns the pid. `ops` has five numbers for each file action:
 *   0, fd, offset of the path in `paths`, flags, mode     open
 *   1, fd, 0, 0, 0                                        close
 *   2, fd, new fd, 0, 0                                   dup2
 * `opts` is search PATH, set pgroup, pgroup, reset ids, setsid, set mask, mask, set
 * defaults, defaults, set scheduler, has policy, policy, priority. */
int32_t bp_posix_spawn(const char *path, const uint8_t *args, size_t alen,
    int32_t argc, const uint8_t *envs, size_t elen, int32_t envc, const int64_t *ops,
    size_t nops, const uint8_t *paths, size_t plen, const int64_t *opts) {
    posix_spawn_file_actions_t fa;
    posix_spawnattr_t at;
    pid_t pid = 0;
    char **argv = str_vec(args, alen, argc);
    char **envp = argv != NULL ? env_vec(envs, elen, envc) : NULL;
    int rc = envp == NULL ? errno : posix_spawn_file_actions_init(&fa);
    if (rc != 0) { goto free_vecs; }
    rc = posix_spawnattr_init(&at);
    if (rc != 0) { goto free_actions; }
    rc = spawn_actions(&fa, ops, nops, paths, plen);
    if (rc == 0) { rc = spawn_attrs(&at, opts); }
    if (rc == 0) {
        int reads_env = opts[0] || envc < 0;
        if (reads_env) { bp_env_lock(); }
        rc = opts[0] ? posix_spawnp(&pid, path, &fa, &at, argv, envp)
                     : posix_spawn(&pid, path, &fa, &at, argv, envp);
        if (reads_env) { bp_env_unlock(); }
    }
    posix_spawnattr_destroy(&at);
free_actions:
    posix_spawn_file_actions_destroy(&fa);
free_vecs:
    free(argv);
    free_env(envp, envc);
    return rc != 0 ? check(rc) : pid;
}

/* Forks with every shim lock held, so that the child finds them usable. */
int32_t bp_fork(void) {
    bp_env_lock();
    pthread_mutex_lock(&g_mu);
    pid_t pid = fork();
    if (pid == 0) {
        bp_env_reinit_child();
        pthread_mutex_init(&g_mu, NULL);
        bp_signal_reset_child();
        return 0;
    }
    int saved = errno;
    pthread_mutex_unlock(&g_mu);
    bp_env_unlock();
    errno = saved;
    return pid;
}

int32_t bp_waitpid(int32_t pid, int32_t opts, int32_t *status) {
    return waitpid(pid, status, opts);
}

/* `out18` gets the struct rusage, its two times as seconds and microseconds. */
int32_t bp_wait4(int32_t pid, int32_t opts, int32_t *status, int64_t *out18) {
    struct rusage ru;
    memset(&ru, 0, sizeof(ru));
    pid_t rc = wait4(pid, status, opts, &ru);
    _Static_assert(sizeof(ru) - offsetof(struct rusage, ru_maxrss) == 14 * 8, "14 longs");
    out18[0] = ru.ru_utime.tv_sec;
    out18[1] = ru.ru_utime.tv_usec;
    out18[2] = ru.ru_stime.tv_sec;
    out18[3] = ru.ru_stime.tv_usec;
    memcpy(&out18[4], &ru.ru_maxrss, 14 * 8);
    return rc;
}

/* Returns 1 if WNOHANG found no child. */
int32_t bp_waitid(int32_t type, int32_t id, int32_t opts, int64_t *out5) {
    siginfo_t si;
    memset(&si, 0, sizeof(si));
    if (waitid((idtype_t)type, (id_t)id, &si, opts) != 0) { return -1; }
    out5[0] = si.si_pid;
    out5[1] = si.si_uid;
    out5[2] = si.si_signo;
    out5[3] = si.si_status;
    out5[4] = si.si_code;
    return si.si_pid == 0;
}

int32_t bp_system(const char *cmd) { return system(cmd); }
void bp_exit_raw(int32_t code) { _exit(code); }
void bp_abort(void) { abort(); }

/* ---- _posixsubprocess: only async-signal-safe calls after the fork ---- */

/* Closes `lo` up to `hi`, or every one from `lo` if `hi` is INT_MAX, in one call. */
static int close_range_once(int lo, int hi) {
#ifdef __NR_close_range
    return (int)syscall(__NR_close_range, (unsigned)lo,
        hi == INT_MAX ? ~0U : (unsigned)hi - 1, 0U);
#else
    (void)lo;
    (void)hi;
    return -1;
#endif
}

/* The same, one by one. Goes by RLIMIT_NOFILE and not by sysconf: the soft limit can
 * be below a descriptor that is open already (issue 21618). */
static int close_range_each(int lo, int hi) {
    const long most = 1048576;
    long end = sysconf(_SC_OPEN_MAX);
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0) {
        if (rl.rlim_max == RLIM_INFINITY || rl.rlim_max > (rlim_t)most) {
            end = most;
        } else if ((long)rl.rlim_max > end) {
            end = (long)rl.rlim_max;
        }
    }
    if (end < 0 || end > most) { end = most; }
    for (int fd = lo; fd < hi && fd < end; fd++) { (void)close(fd); }
    return 0;
}

void bp_closerange(int32_t lo, int32_t hi) {
    if (lo < 0) { lo = 0; }
    if (lo >= hi || close_range_once(lo, hi) == 0) { return; }
    for (int fd = lo; fd < hi; fd++) { (void)close(fd); }
}

static int is_kept(int fd, const int32_t *keep, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (keep[i] == fd) { return 1; }
    }
    return 0;
}

/* Calls `shut` on each gap between the descriptors to keep, from 3 up. `keep` is
 * sorted. */
static int close_gaps(const int32_t *keep, size_t n, int errfd, int (*shut)(int, int)) {
    size_t i = 0;
    for (int lo = 3;;) {
        while (i < n && keep[i] < lo) { i++; }
        int next = i < n ? keep[i] : INT_MAX;
        if (errfd >= lo && errfd < next) { next = errfd; }
        if (next > lo && shut(lo, next) != 0) { return -1; }
        if (next == INT_MAX) { return 0; }
        lo = next + 1;
    }
}

/* Closes what the system lists as open. Returns 0 if it cannot tell. */
static int close_listed(const int32_t *keep, size_t n, int errfd) {
#ifdef __APPLE__
    /* No close_range here, and RLIMIT_NOFILE is often infinite. */
    struct proc_fdinfo fds[512];
    int size = proc_pidinfo(getpid(), PROC_PIDLISTFDS, 0, fds, (int)sizeof(fds));
    if (size <= 0 || (size_t)size >= sizeof(fds)) { return 0; }
    for (size_t i = 0; i < (size_t)size / sizeof(fds[0]); i++) {
        int fd = fds[i].proc_fd;
        if (fd >= 3 && fd != errfd && !is_kept(fd, keep, n)) { (void)close(fd); }
    }
    return 1;
#else
    /* A linux_dirent64 is d_ino, d_off, a 16-bit d_reclen at 16, d_type, and d_name
     * at 19. */
    _Alignas(8) char buf[4096];
    int dfd = open("/proc/self/fd", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd < 0) { return 0; }
    long size;
    while ((size = syscall(SYS_getdents64, dfd, buf, sizeof(buf))) > 0) {
        for (long pos = 0; pos < size;) {
            unsigned short reclen;
            memcpy(&reclen, buf + pos + 16, sizeof(reclen));
            const char *p = buf + pos + 19;
            int fd = 0;
            while (*p >= '0' && *p <= '9' && fd <= (INT_MAX - 9) / 10) {
                fd = fd * 10 + (*p++ - '0');
            }
            if (*p == '\0' && fd >= 3 && fd != dfd && fd != errfd
                && !is_kept(fd, keep, n)) {
                (void)close(fd);
            }
            if (reclen == 0) { break; }
            pos += reclen;
        }
    }
    (void)close(dfd);
    return size == 0;
#endif
}

static int make_inheritable(int fd) {
    int flags = fcntl(fd, F_GETFD, 0);
    if (flags < 0) { return -1; }
    return (flags & FD_CLOEXEC) != 0 ? fcntl(fd, F_SETFD, flags & ~FD_CLOEXEC) : 0;
}

void bp_child_close_fds(int32_t close_fds, int32_t errfd, const int32_t *keep,
    size_t n) {
    if (close_fds && close_gaps(keep, n, errfd, close_range_once) != 0
        && !close_listed(keep, n, errfd)) {
        (void)close_gaps(keep, n, errfd, close_range_each);
    }
    for (size_t i = 0; i < n; i++) {
        if (keep[i] >= 0 && keep[i] != errfd) { (void)make_inheritable(keep[i]); }
    }
}

/* Tells the parent "OSError:<errno in hex>:<what>". */
static void report_errno(int errfd, int err, const char *what) {
    char msg[64] = "OSError:";
    size_t n = 8, off = 0;
    int shift = 28;
    while (shift > 0 && (err >> shift & 15) == 0) { shift -= 4; }
    for (; shift >= 0; shift -= 4) { msg[n++] = "0123456789abcdef"[err >> shift & 15]; }
    msg[n++] = ':';
    while (*what != '\0') { msg[n++] = *what++; }
    while (off < n) {
        ssize_t w = write(errfd, msg + off, n - off);
        if (w > 0) { off += (size_t)w; } else if (w == 0 || errno != EINTR) { break; }
    }
}

static int child_dup_onto(int fd, int to) {
    return fd == -1 || (fd == to ? make_inheritable(fd) : dup2(fd, to)) >= 0;
}

/* Sets up the child. `fds10` is p2cread, p2cwrite, c2pread, c2pwrite, errread,
 * errwrite, errpipe_read, errpipe_write, close_fds, restore_signals. `opts8` is setsid,
 * pgid or -1, set gid, gid, set uid, uid, set groups, umask or -1. Returns the error
 * pipe, which can move, or -2 once it has reported an error. */
int32_t bp_child_setup(const char *cwd, const int64_t *fds10, const int64_t *opts8,
    const int32_t *keep, size_t n, const uint32_t *groups, size_t ngroups) {
#define TRY(ok, what) \
    do { if (!(ok)) { report_errno(ep, errno, what); return -2; } } while (0)
    int in = (int)fds10[0], out = (int)fds10[3], err = (int)fds10[5];
    int ep = (int)fds10[7];
    const int unused[] = {(int)fds10[1], (int)fds10[2], (int)fds10[4], (int)fds10[6]};
    if (ep >= 0 && ep <= 2) {
        int moved = fcntl(ep, F_DUPFD_CLOEXEC, 3);
        TRY(moved >= 0, "noexec");
        (void)close(ep);
        ep = moved;
    } else if (ep > 2) {
        (void)fcntl(ep, F_SETFD, FD_CLOEXEC);
    }
    for (int i = 0; i < 4; i++) { TRY(unused[i] == -1 || close(unused[i]) == 0, "noexec"); }
    /* Move what a dup2 below would overwrite. */
    if (out == 0) { TRY((out = fcntl(out, F_DUPFD_CLOEXEC, 3)) >= 0, "noexec"); }
    if (err == 0 || err == 1) {
        TRY((err = fcntl(err, F_DUPFD_CLOEXEC, 3)) >= 0, "noexec");
    }
    TRY(child_dup_onto(in, 0), "noexec");
    TRY(child_dup_onto(out, 1), "noexec");
    TRY(child_dup_onto(err, 2), "noexec");
    if (in > 2 && !is_kept(in, keep, n)) { (void)close(in); }
    if (out > 2 && out != in && !is_kept(out, keep, n)) { (void)close(out); }
    if (err > 2 && err != in && err != out && !is_kept(err, keep, n)) { (void)close(err); }

    TRY(cwd == NULL || chdir(cwd) == 0, "noexec:chdir");
    if (opts8[7] != -1) { (void)umask((mode_t)opts8[7]); }
    if (fds10[9]) {
        (void)signal(SIGPIPE, SIG_DFL);
        (void)signal(SIGXFSZ, SIG_DFL);
    }
    TRY(!opts8[0] || setsid() >= 0, "noexec");
    TRY(opts8[1] == -1 || setpgid(0, (pid_t)opts8[1]) == 0, "noexec");
    TRY(!opts8[6] || setgroups(ngroups, groups) == 0, "noexec");
    TRY(!opts8[2] || setregid((gid_t)opts8[3], (gid_t)opts8[3]) == 0, "noexec");
    TRY(!opts8[4] || setreuid((uid_t)opts8[5], (uid_t)opts8[5]) == 0, "noexec");
    return ep;
#undef TRY
}

static int not_found(int err) { return err == ENOENT || err == ENOTDIR; }

/* Tries each path in `execs`. Reports the first error, but prefers one that is not
 * "not found". */
static void child_exec(char **execs, char **argv, char **envp, int errfd) {
    int err = 0;
    for (; *execs != NULL; execs++) {
        execve(*execs, argv, envp);
        if (err == 0 || (not_found(err) && !not_found(errno))) { err = errno; }
    }
    report_errno(errfd, err != 0 ? err : ENOENT, "");
    _exit(255);
}

void bp_child_exec(const uint8_t *exe, size_t xlen, int32_t nexe, const uint8_t *args,
    size_t alen, int32_t argc, const uint8_t *envs, size_t elen, int32_t envc,
    int32_t errfd) {
    char **execs = str_vec(exe, xlen, nexe), **argv = str_vec(args, alen, argc);
    char **envp = env_vec(envs, elen, envc);
    if (execs != NULL && argv != NULL && envp != NULL) {
        child_exec(execs, argv, envp, errfd);
    }
    report_errno(errfd, ENOMEM, "");
    _exit(255);
}

#ifdef __APPLE__
/* A fork copies the page tables of World.mem, so let posix_spawn start the common
 * child: close_fds on, nothing of `opts8`, and no pipe on a standard descriptor.
 * Returns -1 for bp_fork_exec to fork, which also reports any error exactly. */
static pid_t spawn_child(char **execs, char **argv, char **envp, const char *cwd,
    const int64_t *fds10, const int64_t *opts8, const int32_t *keep, size_t n) {
    const int source[3] = {(int)fds10[0], (int)fds10[3], (int)fds10[5]};
    if (!fds10[8] || opts8[0] || opts8[1] != -1 || opts8[2] || opts8[4] || opts8[6]
        || opts8[7] != -1) {
        return -1;
    }
    for (int i = 0; i < 3; i++) {
        if (source[i] != -1 && source[i] <= 2) { return -1; }
    }
    /* A relative path counts from `cwd`, so only the fork can look it up. */
    for (char **x = execs; cwd != NULL && *x != NULL; x++) {
        if (**x != '/') { return -1; }
    }
    posix_spawn_file_actions_t fa;
    posix_spawnattr_t at;
    if (posix_spawn_file_actions_init(&fa) != 0) { return -1; }
    if (posix_spawnattr_init(&at) != 0) {
        posix_spawn_file_actions_destroy(&fa);
        return -1;
    }
    sigset_t dfl = sig_set(fds10[9] ? 1ULL << (SIGPIPE - 1) | 1ULL << (SIGXFSZ - 1) : 0);
    int rc = posix_spawnattr_setsigdefault(&at, &dfl);
    if (rc == 0) {
        rc = posix_spawnattr_setflags(&at,
            POSIX_SPAWN_CLOEXEC_DEFAULT | POSIX_SPAWN_SETSIGDEF);
    }
    if (rc == 0 && cwd != NULL) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        rc = posix_spawn_file_actions_addchdir_np(&fa, cwd);
#pragma clang diagnostic pop
    }
    /* addinherit_np overrides FD_CLOEXEC. As fork and exec do, respect it on a
     * standard descriptor nobody asked for. */
    for (int fd = 0; rc == 0 && fd < 3; fd++) {
        if (source[fd] != -1) {
            rc = posix_spawn_file_actions_adddup2(&fa, source[fd], fd);
            continue;
        }
        int flags = fcntl(fd, F_GETFD);
        if (flags >= 0 && (!(flags & FD_CLOEXEC) || is_kept(fd, keep, n))) {
            rc = posix_spawn_file_actions_addinherit_np(&fa, fd);
        } else if (flags < 0 && errno != EBADF) {
            rc = errno;
        }
    }
    for (size_t i = 0; rc == 0 && i < n; i++) {
        if (keep[i] > 2 && keep[i] != fds10[7]) {
            rc = posix_spawn_file_actions_addinherit_np(&fa, keep[i]);
        }
    }
    pid_t pid = -1;
    if (rc == 0) {
        int reads_env = envp == environ;
        if (reads_env) { bp_env_lock(); }
        rc = ENOENT;
        for (; *execs != NULL && not_found(rc); execs++) {
            rc = posix_spawn(&pid, *execs, &fa, &at, argv, envp);
        }
        if (reads_env) { bp_env_unlock(); }
    }
    posix_spawnattr_destroy(&at);
    posix_spawn_file_actions_destroy(&fa);
    return rc == 0 ? pid : -1;
}
#endif

/* Returns the pid. See bp_child_setup for `fds10` and `opts8`. */
int32_t bp_fork_exec(const uint8_t *exe, size_t xlen, int32_t nexe, const uint8_t *args,
    size_t alen, int32_t argc, const uint8_t *envs, size_t elen, int32_t envc,
    const char *cwd, const int64_t *fds10, const int64_t *opts8, const int32_t *keep,
    size_t n, const uint32_t *groups, size_t ngroups) {
    pid_t pid = -1;
    char **execs = str_vec(exe, xlen, nexe);
    char **argv = execs != NULL ? str_vec(args, alen, argc) : NULL;
    char **envp = argv != NULL ? env_vec(envs, elen, envc) : NULL;
    if (envp != NULL) {
#ifdef __APPLE__
        pid = spawn_child(execs, argv, envp, cwd, fds10, opts8, keep, n);
#endif
        if (pid < 0) {
            bp_env_lock();
            pid = fork();
            if (pid == 0) {
                int errfd = bp_child_setup(cwd, fds10, opts8, keep, n, groups, ngroups);
                if (errfd == -2) { _exit(255); }
                bp_child_close_fds((int32_t)fds10[8], errfd, keep, n);
                child_exec(execs, argv, envp, errfd);
            }
            int saved = errno;
            bp_env_unlock();
            errno = saved;
        }
    }
    int saved = errno;
    free(execs);
    free(argv);
    free_env(envp, envc);
    errno = saved;
    return pid;
}
