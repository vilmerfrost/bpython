/*
 * dlopen table and callbacks for Python's `readline` module (`libreadline` /
 * `libedit`).
 *
 * Uses `dlopen(..., RTLD_LAZY | RTLD_LOCAL)` at runtime so bpython has
 * zero compile-time or link-time dependency on GPL libraries.  If neither
 * libreadline nor libedit is present on the host, `import readline` raises
 * ModuleNotFoundError cleanly.
 *
 * `readline()` runs on its own thread. Its callbacks hand an event to the
 * Python thread and wait for the reply, so Python code never runs on the
 * readline thread. `src/modules/readline_mod.blood` has the Python side.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

extern uint64_t bp_peek_shim_signals(void);
extern uint64_t bp_shim_signal_seq(void);

typedef struct { char *line; char *timestamp; void *data; } bp_hist_entry;
typedef int rl_hook_fn(void);
typedef int rl_getc_fn(FILE *);
typedef char *rl_compentry_fn(const char *, int);
typedef char **rl_completion_fn(const char *, int, int);
typedef void rl_compdisp_fn(char **, int, int);

/* F(result, name, arguments, needed) for a function. V(type, name, needed) for
 * a variable. */
#define RL_SYMBOLS(F, V) \
    F(void, using_history, (void), 1) \
    F(void, clear_history, (void), 1) \
    F(void, add_history, (const char *), 1) \
    F(bp_hist_entry *, history_get, (int), 1) \
    F(bp_hist_entry *, replace_history_entry, (int, const char *, void *), 1) \
    F(bp_hist_entry *, remove_history, (int), 1) \
    F(void *, free_history_entry, (bp_hist_entry *), 0) \
    F(int, read_history, (const char *), 1) \
    F(int, write_history, (const char *), 1) \
    F(int, append_history, (int, const char *), 0) \
    F(int, history_truncate_file, (const char *, int), 0) \
    F(int, rl_initialize, (void), 1) \
    F(int, rl_parse_and_bind, (char *), 1) \
    F(int, rl_read_init_file, (const char *), 1) \
    F(int, rl_insert_text, (const char *), 1) \
    F(void, rl_redisplay, (void), 1) \
    F(int, rl_variable_bind, (const char *, const char *), 0) \
    F(char *, readline, (const char *), 1) \
    F(char **, rl_completion_matches, (const char *, rl_compentry_fn *), 0) \
    V(int, history_length, 1) \
    V(int, history_base, 0) \
    V(int, rl_readline_version, 0) \
    V(const char *, rl_library_version, 0) \
    V(const char *, rl_readline_name, 0) \
    V(char *, rl_line_buffer, 0) \
    V(int, rl_completion_type, 0) \
    V(int, rl_completion_append_character, 0) \
    V(const char *, rl_completer_word_break_characters, 0) \
    V(int, rl_catch_signals, 0) \
    V(FILE *, rl_instream, 0) \
    V(FILE *, rl_outstream, 0) \
    V(rl_hook_fn *, rl_startup_hook, 0) \
    V(rl_hook_fn *, rl_pre_input_hook, 0) \
    V(rl_getc_fn *, rl_getc_function, 0) \
    V(int, rl_done, 0) \
    V(rl_completion_fn *, rl_attempted_completion_function, 0) \
    V(rl_compdisp_fn *, rl_completion_display_matches_hook, 0)

#define DECLARE_F(ret, name, args, need) static ret (*p_##name) args;
#define DECLARE_V(type, name, need) static type *p_##name;
RL_SYMBOLS(DECLARE_F, DECLARE_V)

#define ROW_F(ret, name, args, need) { #name, &p_##name, need },
#define ROW_V(type, name, need) { #name, &p_##name, need },
static const struct { const char *name; void *slot; int need; } g_symbols[] = {
    RL_SYMBOLS(ROW_F, ROW_V)
};

/* Sets a variable that this library may not have. */
#define SET(name, value) do { if (p_##name != NULL) { *p_##name = (value); } } while (0)

static pthread_mutex_t g_rl_load_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_rl_state = 0; /* 0=unloaded, 1=ok, -1=failed */

/* Python-visible readline state. */
static int g_py_history_length = -1;
static int g_auto_history = 1;
static int g_begidx = 0;
static int g_endidx = 0;
static int g_hooks_mask = 0; /* 1=startup, 2=pre_input, 4=completer, 8=display */
static char *g_owned_delims = NULL;

/* Events of `readline(prompt)` for the Python thread. */
enum { REV_NONE, REV_DONE, REV_STARTUP, REV_PRE_INPUT, REV_COMPLETE, REV_DISPLAY, REV_SIGNAL };

static pthread_mutex_t g_rl_call_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_rl_ev_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_rl_ev_cv = PTHREAD_COND_INITIALIZER;
static pthread_t g_rl_worker;
static int g_rl_worker_active = 0;
static int g_rl_ev_kind = REV_NONE;
static int g_rl_reply_ready = 0;

static char *g_rl_prompt = NULL;
static char *g_rl_result = NULL;
static int g_rl_eof = 0; /* 0=ok, 1=eof, 2=interrupted */
static int g_rl_cancel = 0;
static int g_rl_interrupted = 0;
static uint64_t g_rl_start_sig_seq = 0;
static uint64_t g_rl_ev_sig_seq = 0;

static char *g_ev_text = NULL;
static int g_ev_state = 0;
static char **g_ev_matches = NULL;
static int g_ev_nmatches = 0;
static int g_ev_max_len = 0;

static int g_reply_has_str = 0;
static char *g_reply_str = NULL;

#define LOAD(v) __atomic_load_n(&(v), __ATOMIC_ACQUIRE)
#define STORE(v, x) __atomic_store_n(&(v), (x), __ATOMIC_RELEASE)

/* ---- Callbacks, on the readline thread -------------------------------- */

static int utf8_byte_to_char(const char *s, int byte_off) {
    int ch = 0;
    for (int i = 0; s != NULL && i < byte_off && s[i] != '\0'; i++) {
        if (((unsigned char)s[i] & 0xC0u) != 0x80u) { ch++; }
    }
    return ch;
}

static void pump_event(int kind) {
    pthread_mutex_lock(&g_rl_ev_mu);
    g_rl_ev_kind = kind;
    g_rl_reply_ready = 0;
    pthread_cond_broadcast(&g_rl_ev_cv);
    while (!g_rl_reply_ready) { pthread_cond_wait(&g_rl_ev_cv, &g_rl_ev_mu); }
    pthread_mutex_unlock(&g_rl_ev_mu);
}

static int on_startup(void) {
    if ((g_hooks_mask & 1) != 0) { pump_event(REV_STARTUP); }
    return 0;
}

static int on_pre_input(void) {
    if ((g_hooks_mask & 2) != 0) { pump_event(REV_PRE_INPUT); }
    return 0;
}

static char *on_compentry(const char *text, int state) {
    if ((g_hooks_mask & 4) == 0) { return NULL; }
    free(g_ev_text);
    g_ev_text = strdup(text != NULL ? text : "");
    g_ev_state = state;
    pump_event(REV_COMPLETE);
    return g_reply_has_str && g_reply_str != NULL ? strdup(g_reply_str) : NULL;
}

static char **on_completion(const char *text, int start, int end) {
    if ((g_hooks_mask & 4) == 0 || p_rl_completion_matches == NULL) { return NULL; }
    const char *lb = p_rl_line_buffer != NULL ? *p_rl_line_buffer : NULL;
    g_begidx = utf8_byte_to_char(lb, start);
    g_endidx = utf8_byte_to_char(lb, end);
    SET(rl_completion_append_character, '\0');
    return p_rl_completion_matches(text, on_compentry);
}

static void on_display(char **matches, int num_matches, int max_len) {
    if ((g_hooks_mask & 8) == 0) { return; }
    g_ev_matches = matches;
    g_ev_nmatches = num_matches;
    g_ev_max_len = max_len;
    pump_event(REV_DISPLAY);
    g_ev_matches = NULL;
    g_ev_nmatches = 0;
}

static int signal_arrived(void) {
    return LOAD(g_rl_cancel) != 0 || bp_peek_shim_signals() != 0
        || bp_shim_signal_seq() != LOAD(g_rl_start_sig_seq);
}

static int on_getc(FILE *stream) {
    int fd = stream != NULL ? fileno(stream) : STDIN_FILENO;
    for (;;) {
        if (signal_arrived()) {
            STORE(g_rl_ev_sig_seq, bp_shim_signal_seq());
            pump_event(REV_SIGNAL);
            if (g_reply_has_str) {
                STORE(g_rl_interrupted, 1);
                SET(rl_done, 1);
                return EOF;
            }
            continue;
        }
        struct pollfd pfd = { fd, POLLIN, 0 };
        int pr = poll(&pfd, 1, 25);
        if (pr == 0 || (pr < 0 && errno == EINTR)) { continue; }
        if (pr < 0) { return EOF; }
        unsigned char c = 0;
        ssize_t nr = read(fd, &c, 1);
        if (nr == 1) { return (int)c; }
        if (nr == 0 || errno != EINTR) { return EOF; }
    }
}

/* ---- Loading ---------------------------------------------------------- */

static int load_locked(void) {
    static const char *const candidates[] = {
#ifdef __APPLE__
        "/opt/homebrew/opt/readline/lib/libreadline.dylib",
        "/opt/homebrew/lib/libreadline.dylib",
        "/usr/local/opt/readline/lib/libreadline.dylib",
        "libreadline.dylib",
        "/usr/lib/libedit.dylib",
        "libedit.dylib",
#else
        "libreadline.so.8",
        "libreadline.so",
        "libreadline.so.7",
        "libedit.so.2",
#endif
    };
    void *h = NULL;
    for (size_t i = 0; h == NULL && i < sizeof(candidates) / sizeof(candidates[0]); i++) {
        h = dlopen(candidates[i], RTLD_LAZY | RTLD_LOCAL);
    }
    if (h == NULL) { return 0; }
    for (size_t i = 0; i < sizeof(g_symbols) / sizeof(g_symbols[0]); i++) {
        void *s = dlsym(h, g_symbols[i].name);
        if (s == NULL && g_symbols[i].need) { return 0; }
        memcpy(g_symbols[i].slot, &s, sizeof(s));
    }

    p_using_history();
    SET(rl_readline_name, "python");
    SET(rl_catch_signals, 0);
    SET(rl_getc_function, on_getc);
    if (!isatty(STDOUT_FILENO)) { SET(rl_outstream, stderr); }
    if (p_rl_variable_bind != NULL) { (void)p_rl_variable_bind("enable-meta-key", "off"); }
    SET(rl_startup_hook, on_startup);
    SET(rl_pre_input_hook, on_pre_input);
    SET(rl_attempted_completion_function, on_completion);
    (void)p_rl_initialize();
    g_owned_delims = strdup(" \t\n`~!@#$%^&*()-=+[{]}\\|;:'\",<>/?");
    if (g_owned_delims != NULL) { SET(rl_completer_word_break_characters, g_owned_delims); }
    return 1;
}

static int32_t copy_full(const char *s, uint8_t *dst, size_t cap) {
    size_t n = strlen(s);
    if (n > 0 && cap > 0) { memcpy(dst, s, n < cap ? n : cap); }
    return n > INT32_MAX ? INT32_MAX : (int32_t)n;
}

/* Returns the length of the library version, or -1 without a library. */
int32_t bp_rl_init(int32_t *ver, uint8_t *lv_buf, size_t lv_cap) {
    pthread_mutex_lock(&g_rl_load_mu);
    if (g_rl_state == 0) { g_rl_state = load_locked() ? 1 : -1; }
    int ok = g_rl_state == 1;
    pthread_mutex_unlock(&g_rl_load_mu);
    if (!ok) { return -1; }
    *ver = p_rl_readline_version != NULL ? *p_rl_readline_version : 0x0800;
    const char *lv = p_rl_library_version != NULL ? *p_rl_library_version : NULL;
    return copy_full(lv != NULL ? lv : "unknown", lv_buf, lv_cap);
}

/* ---- Python functions. The module loaded, so the library is there. ----- */

int32_t bp_rl_get_int(int32_t what) {
    switch (what) {
    case 0: return *p_history_length;
    case 1: return g_py_history_length;
    case 2: return g_begidx;
    case 3: return g_endidx;
    case 4: return p_rl_completion_type != NULL ? *p_rl_completion_type : 0;
    case 5: return g_ev_state;
    case 6: return g_ev_nmatches;
    default: return g_ev_max_len;
    }
}

void bp_rl_set_int(int32_t what, int32_t v) {
    switch (what) {
    case 0: g_py_history_length = v; break;
    case 1: g_auto_history = v; break;
    default:
        g_hooks_mask = v;
        SET(rl_completion_display_matches_hook, (v & 8) != 0 ? on_display : NULL);
    }
}

/* Returns the full length of a text and copies what fits, or -1. */
int32_t bp_rl_get_text(int32_t what, int32_t idx, uint8_t *dst, size_t cap) {
    const char *s = NULL;
    if (what == 0 && idx > 0) {
        bp_hist_entry *e = p_history_get(idx);
        s = e != NULL ? e->line : NULL;
    } else if (what == 1 && p_rl_line_buffer != NULL) {
        s = *p_rl_line_buffer;
    } else if (what == 2 && p_rl_completer_word_break_characters != NULL) {
        s = *p_rl_completer_word_break_characters;
    } else if (what == 3) {
        s = g_ev_text;
    } else if (what == 4 && g_ev_matches != NULL && idx >= 0 && idx <= g_ev_nmatches) {
        s = g_ev_matches[idx];
    }
    return s != NULL ? copy_full(s, dst, cap) : -1;
}

void bp_rl_put_text(int32_t what, char *s) {
    if (what == 0) {
        p_add_history(s);
    } else if (what == 1) {
        (void)p_rl_parse_and_bind(s);
    } else if (what == 2) {
        (void)p_rl_insert_text(s);
    } else if (p_rl_completer_word_break_characters != NULL) {
        char *copy = strdup(s);
        if (copy == NULL) { return; }
        *p_rl_completer_word_break_characters = copy;
        free(g_owned_delims);
        g_owned_delims = copy;
    }
}

void bp_rl_clear_history(void) { p_clear_history(); }
void bp_rl_redisplay(void) { p_rl_redisplay(); }

/* Replaces the history line at `pos`, or removes it when `line` is NULL. */
int32_t bp_rl_edit_history(int32_t pos, const char *line) {
    if (pos < 0 || pos >= *p_history_length) { return -1; }
    bp_hist_entry *old = line != NULL ? p_replace_history_entry(pos, line, NULL)
                                      : p_remove_history(pos);
    if (old == NULL) { return -1; }
    if (p_free_history_entry != NULL) {
        (void)p_free_history_entry(old);
    } else {
        free(old->line);
        free(old);
    }
    return 0;
}

/* Returns an error number. A NULL path is the default file. */
int32_t bp_rl_file(int32_t what, int32_t nelem, const char *path) {
    if (what == 0) { return p_read_history(path); }
    if (what == 1) { return p_rl_read_init_file(path); }
    if (what == 3 && p_append_history == NULL) { return ENOSYS; }
    int rc = what == 2 ? p_write_history(path) : p_append_history(nelem, path);
    if (rc == 0 && g_py_history_length >= 0 && p_history_truncate_file != NULL) {
        rc = p_history_truncate_file(path, g_py_history_length);
    }
    return rc;
}

/* ---- Interactive readline() worker & event pump ----------------------- */

static int wait_event_locked(void) {
    while (g_rl_ev_kind == REV_NONE) {
        if (signal_arrived()) { STORE(g_rl_cancel, 1); }
        struct timespec ts;
        (void)clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 25000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec += 1;
            ts.tv_nsec -= 1000000000L;
        }
        (void)pthread_cond_timedwait(&g_rl_ev_cv, &g_rl_ev_mu, &ts);
    }
    return g_rl_ev_kind;
}

static int is_last_history_line(const char *line) {
    if (*p_history_length <= 0) { return 0; }
    bp_hist_entry *prev =
        p_history_get(*p_history_length + (p_history_base != NULL ? *p_history_base - 1 : 0));
    return prev != NULL && prev->line != NULL && strcmp(prev->line, line) == 0;
}

static void *worker_main(void *arg) {
    (void)arg;
    SET(rl_instream, stdin);
    SET(rl_outstream, stdout);
    SET(rl_done, 0);
    char *line = p_readline(g_rl_prompt != NULL ? g_rl_prompt : "");
    int interrupted = LOAD(g_rl_interrupted);
    if (interrupted) {
        free(line);
        line = NULL;
    } else if (line != NULL && g_auto_history && line[0] != '\0' && !is_last_history_line(line)) {
        p_add_history(line);
    }
    pthread_mutex_lock(&g_rl_ev_mu);
    g_rl_result = line;
    g_rl_eof = interrupted ? 2 : line == NULL;
    g_rl_ev_kind = REV_DONE;
    pthread_cond_broadcast(&g_rl_ev_cv);
    pthread_mutex_unlock(&g_rl_ev_mu);
    return NULL;
}

/* Holds `g_rl_call_mu` until bp_rl_readline_finish(). Returns an event. */
int32_t bp_rl_readline_start(const char *prompt) {
    pthread_mutex_lock(&g_rl_call_mu);
    free(g_rl_prompt);
    g_rl_prompt = strdup(prompt);
    g_rl_result = NULL;
    g_rl_eof = 0;
    STORE(g_rl_start_sig_seq, bp_shim_signal_seq());
    STORE(g_rl_cancel, 0);
    STORE(g_rl_interrupted, 0);
    pthread_mutex_lock(&g_rl_ev_mu);
    g_rl_ev_kind = REV_NONE;
    g_rl_reply_ready = 0;
    int ev = REV_DONE;
    if (pthread_create(&g_rl_worker, NULL, worker_main, NULL) != 0) {
        g_rl_eof = 1;
    } else {
        g_rl_worker_active = 1;
        ev = wait_event_locked();
    }
    pthread_mutex_unlock(&g_rl_ev_mu);
    return ev;
}

/* Replies to the last event with `s`, which may be NULL, and waits for the
 * next one. Any text as the reply to REV_SIGNAL stops readline(). */
int32_t bp_rl_readline_continue(const char *s) {
    free(g_reply_str);
    g_reply_str = s != NULL ? strdup(s) : NULL;
    g_reply_has_str = s != NULL;
    pthread_mutex_lock(&g_rl_ev_mu);
    if (g_rl_ev_kind == REV_SIGNAL && s == NULL) {
        STORE(g_rl_start_sig_seq, LOAD(g_rl_ev_sig_seq));
        STORE(g_rl_cancel, 0);
    }
    g_rl_ev_kind = REV_NONE;
    g_rl_reply_ready = 1;
    pthread_cond_broadcast(&g_rl_ev_cv);
    int ev = wait_event_locked();
    pthread_mutex_unlock(&g_rl_ev_mu);
    return ev;
}

/* Joins the worker and returns the full length of the line, -1 on EOF, or -2
 * on a signal. Caller must follow with bp_rl_readline_finish(). */
int32_t bp_rl_readline_result_len(void) {
    if (g_rl_worker_active) {
        (void)pthread_join(g_rl_worker, NULL);
        g_rl_worker_active = 0;
    }
    if (g_rl_eof == 2) { return -2; }
    return g_rl_result != NULL ? copy_full(g_rl_result, NULL, 0) : -1;
}

/* Copies the line and ends the call. */
void bp_rl_readline_finish(uint8_t *dst, size_t cap) {
    if (g_rl_result != NULL) { (void)copy_full(g_rl_result, dst, cap); }
    char **owned[] = { &g_rl_result, &g_rl_prompt, &g_ev_text, &g_reply_str };
    for (size_t i = 0; i < sizeof(owned) / sizeof(owned[0]); i++) {
        free(*owned[i]);
        *owned[i] = NULL;
    }
    pthread_mutex_unlock(&g_rl_call_mu);
}
