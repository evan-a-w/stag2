#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#define _POSIX_C_SOURCE 200809L
#include <time.h>
#endif
#include "stag_rt_internal.h"
#include "../jit/host.h"
#include <errno.h>
#include <inttypes.h>

/* Temporary roots may point into a caller's data stack. */
static uint64_t *push_pair(stag_rt_t *rt, uint64_t x, uint64_t y) {
    static const struct { uint64_t size, ptrdata, bitmap[1]; } desc = {2, 2, {3}};
    uint64_t *slots = stag_rt_shadow_push(rt, (const stag_shadow_frame_desc_t *)&desc);
    slots[0] = x;
    slots[1] = y;
    return slots;
}

static _Noreturn void fail(stag_rt_t *rt, unsigned tag, stag_str_t text) {
    push_pair(rt, text, 0);
    uint64_t *p = stag_rt_gc_alloc(rt, stag_header_inline(2, 2));
    p[0] = tag;
    p[1] = text;
    stag_rt_shadow_pop(rt);
    stag_rt_raise(rt, p);
}
static stag_str_t str(stag_rt_t *rt, const char *s) {
    return stag_rt_str_new(rt, (const uint8_t *)s, strlen(s));
}
_Noreturn void stag_rt_invalid(stag_rt_t *rt, stag_str_t x) { fail(rt, STAG_INVALID_ARGUMENT, x); }
static void io(stag_rt_t *rt, int err) {
    if (err) fail(rt, STAG_SYS_ERROR, str(rt, strerror(err)));
}
static void print(stag_rt_t *rt, stag_str_t s, int fd, int newline) {
    io(rt, stag_output(fd, stag_str_data(s), stag_str_len(s), newline));
}
void stag_rt_print_string(stag_rt_t *rt, stag_str_t x) { print(rt, x, 1, 0); }
void stag_rt_print_endline(stag_rt_t *rt, stag_str_t x) { print(rt, x, 1, 1); }
void stag_rt_prerr_endline(stag_rt_t *rt, stag_str_t x) { print(rt, x, 2, 1); }
void stag_rt_flush(stag_rt_t *rt) { (void)rt; /* unbuffered */ }
void stag_rt_print_char(stag_rt_t *rt, uint8_t x) { io(rt, stag_output(1, &x, 1, 0)); }
void stag_rt_print_int(stag_rt_t *rt, int64_t x) {
    char buf[32];
    int n = snprintf(buf, sizeof buf, "%" PRId64, x);
    io(rt, stag_output(1, (const uint8_t *)buf, (size_t)n, 0));
}
_Noreturn void stag_rt_exit(stag_rt_t *rt, int64_t x) {
    stag_rt_shutdown_live(rt);
    if ((uint64_t)x > 255) {
        char message[96];
        snprintf(message, sizeof message, "Error: exit %" PRId64 ": the exit code must be in 0..255\n", x);
        (void)stag_output(2, (const uint8_t *)message, strlen(message), 0);
        exit(1);
    }
    exit((int)x);
}
static char *terminated(stag_rt_t *rt, stag_str_t x) {
    size_t n = stag_str_len(x);
    const uint8_t *p = stag_str_data(x);
    if (n && memchr(p, 0, n)) io(rt, EINVAL);
    char *copy = resize(NULL, n + 1, 1);
    if (n) memcpy(copy, p, n);
    copy[n] = 0;
    return copy;
}
/* The POSIX adapter prefixes its output with a length. Keep that
   transient representation outside the traced heap. */
static uint64_t scratch(uint64_t n) { return (uintptr_t)malloc(n); }
/* Consume the C path before raising through the Stag exception frame. */
static void finish_io(stag_rt_t *rt, char *path, int err) {
    if (!path) {
        io(rt, err);
        return;
    }
    if (!err) {
        free(path);
        return;
    }
    const char *reason = strerror(err);
    size_t n = strlen(path), m = strlen(reason);
    if (m > PTRDIFF_MAX - 2 || n > PTRDIFF_MAX - 2 - m) abort();
    path = resize(path, n + 2 + m, 1);
    memcpy(path + n, ": ", 2);
    if (m) memcpy(path + n + 2, reason, m);
    stag_str_t message = stag_rt_str_new(rt, (const uint8_t *)path, n + 2 + m);
    free(path);
    fail(rt, STAG_SYS_ERROR, message);
}

static stag_str_t input(stag_rt_t *rt, char *path) {
    uint64_t result = 0;
    int err = stag_input(path, scratch, &result);
    finish_io(rt, path, err);
    if (!result) return 0;
    uint64_t *buf = (void *)(uintptr_t)result;
    stag_str_t s = stag_rt_str_new(rt, (const uint8_t *)(buf + 1), *buf);
    free(buf);
    return s;
}
stag_str_t stag_rt_read_line(stag_rt_t *rt) { return input(rt, NULL); }
stag_str_t stag_rt_read_file(stag_rt_t *rt, stag_str_t x) { return input(rt, terminated(rt, x)); }
void stag_rt_write_file(stag_rt_t *rt, stag_str_t x, stag_str_t y) {
    char *path = terminated(rt, x);
    int err = stag_write_file(path, stag_str_data(y), stag_str_len(y));
    finish_io(rt, path, err);
}
stag_str_t stag_rt_argv(stag_rt_t *rt) {
    uint64_t *pair = push_pair(rt, 0, 0);
    for (int i = rt->argc; i > 1;) {
        pair[0] = str(rt, rt->argv[--i]);
        void *node = stag_rt_gc_alloc(rt, stag_header_ptr_only(2));
        memcpy(node, pair, 2 * sizeof *pair);
        pair[1] = (uintptr_t)node;
    }
    stag_str_t list = pair[1];
    stag_rt_shadow_pop(rt);
    return list;
}
int64_t stag_rt_string_compare(stag_rt_t *rt, stag_str_t x, stag_str_t y) {
    (void)rt;
    size_t a = stag_str_len(x), b = stag_str_len(y), n = a < b ? a : b;
    int c = n ? memcmp(stag_str_data(x), stag_str_data(y), n) : 0;
    return c ? (c > 0) - (c < 0) : (a > b) - (a < b);
}
uint8_t stag_rt_string_equal(stag_rt_t *rt, stag_str_t x, stag_str_t y) {
    return stag_rt_string_compare(rt, x, y) == 0;
}
static size_t plus(stag_rt_t *rt, size_t n, size_t k) {
    if (k > STAG_MAX_PAYLOAD - n) stag_rt_invalid(rt, str(rt, "string too long"));
    return n + k;
}
static uint8_t *copy(uint8_t *p, stag_str_t s) {
    size_t n = stag_str_len(s);
    if (n) memcpy(p, stag_str_data(s), n);
    return p + n;
}
static uint8_t *buffer(stag_rt_t *rt, size_t n, uint64_t a, uint64_t b) {
    push_pair(rt, a, b);
    uint8_t *p = stag_rt_gc_alloc(rt, stag_header_bytes(n));
    stag_rt_shadow_pop(rt);
    return p;
}
stag_str_t stag_rt_string_append(stag_rt_t *rt, stag_str_t x, stag_str_t y) {
    uint8_t *p = buffer(rt, plus(rt, stag_str_len(x), stag_str_len(y)), x, y);
    copy(copy(p, x), y);
    return (uintptr_t)p;
}
stag_str_t stag_rt_string_concat(stag_rt_t *rt, stag_str_t x, stag_str_t y) {
    size_t n = 0;
    const uint64_t *list = (const void *)(uintptr_t)y;
    for (const uint64_t *p = list; p; p = (const void *)(uintptr_t)p[1]) {
        n = plus(rt, n, stag_str_len(p[0]));
        if (p[1]) n = plus(rt, n, stag_str_len(x));
    }
    uint8_t *out = buffer(rt, n, x, y), *next = out;
    for (const uint64_t *p = list; p; p = (const void *)(uintptr_t)p[1]) {
        next = copy(next, p[0]);
        if (p[1]) next = copy(next, x);
    }
    return (uintptr_t)out;
}
stag_str_t stag_rt_string_sub(stag_rt_t *rt, stag_str_t x, int64_t y, int64_t z) {
    size_t n = stag_str_len(x);
    if ((uint64_t)y > n || (uint64_t)z > n - (size_t)y) {
        char msg[160];
        snprintf(msg, sizeof msg, "String.sub: invalid substring (position %" PRId64
                 ", length %" PRId64 ") of a string of length %zu", y, z, n);
        stag_rt_invalid(rt, str(rt, msg));
    }
    uint8_t *out = buffer(rt, (size_t)z, x, 0);
    if (z) memcpy(out, stag_str_data(x) + y, (size_t)z);
    return (uintptr_t)out;
}
stag_str_t stag_rt_string_of_char_array(stag_rt_t *rt, uint64_t arr, int64_t pos, int64_t len) {
    const uint64_t *header = (const uint64_t *)(uintptr_t)arr;
    uint64_t arr_len = header[0];
    if (pos < 0 || len < 0 || (uint64_t)pos > arr_len || (uint64_t)len > arr_len - (uint64_t)pos)
        stag_rt_invalid(rt, str(rt, "String.of_char_array"));
    uint64_t *slots = push_pair(rt, arr, 0);
    uint8_t *out = stag_rt_gc_alloc(rt, stag_header_bytes((size_t)len));
    const uint64_t *cur = (const uint64_t *)(uintptr_t)slots[0];
    const uint8_t *data = (const uint8_t *)(uintptr_t)cur[2];
    if (len) memcpy(out, data + (size_t)pos, (size_t)len);
    stag_rt_shadow_pop(rt);
    return (uintptr_t)out;
}
uint64_t stag_rt_string_to_char_array(stag_rt_t *rt, stag_str_t s) {
    size_t n = stag_str_len(s);
    if (n > UINT32_MAX) stag_rt_invalid(rt, str(rt, "String.to_char_array"));
    uint64_t *slots = push_pair(rt, s, 0);
    uint8_t *buf = stag_rt_gc_alloc(rt, stag_header_bytes(n));
    if (n) memcpy(buf, stag_str_data(slots[0]), n);
    slots[1] = (uintptr_t)buf;
    uint64_t *arr = stag_rt_gc_alloc(rt, stag_header_inline(3, 4));
    arr[0] = (uint64_t)n;
    arr[1] = (uint64_t)n;
    arr[2] = slots[1];
    stag_rt_shadow_pop(rt);
    return (uintptr_t)arr;
}
stag_str_t stag_rt_int_to_string(stag_rt_t *rt, int64_t x) {
    char buf[32];
    snprintf(buf, sizeof buf, "%" PRId64, x);
    return str(rt, buf);
}
stag_str_t stag_rt_char_to_string(stag_rt_t *rt, uint8_t x) {
    return stag_rt_str_new(rt, &x, 1);
}
uint8_t stag_rt_char_of_code(stag_rt_t *rt, int64_t x) {
    if ((uint64_t)x > 255) {
        char msg[80];
        snprintf(msg, sizeof msg, "Char.of_code: invalid character code %" PRId64, x);
        stag_rt_invalid(rt, str(rt, msg));
    }
    return (uint8_t)x;
}
int64_t stag_rt_int_div(stag_rt_t *rt, int64_t x, int64_t y) {
    if (!y) fail(rt, STAG_DIVISION_BY_ZERO, 0);
    return x == INT64_MIN && y == -1 ? INT64_MIN : x / y;
}
int64_t stag_rt_int_rem(stag_rt_t *rt, int64_t x, int64_t y) {
    if (!y) fail(rt, STAG_DIVISION_BY_ZERO, 0);
    return y == -1 ? 0 : x % y;
}

uint64_t stag_rt_monotonic_ns(stag_rt_t *rt) {
    (void)rt;
#ifdef _WIN32
    static int64_t cached_freq = 0;
    int64_t f = __atomic_load_n(&cached_freq, __ATOMIC_RELAXED);
    if (!f) {
        LARGE_INTEGER freq;
        if (!QueryPerformanceFrequency(&freq) || freq.QuadPart <= 0) abort();
        f = freq.QuadPart;
        __atomic_store_n(&cached_freq, f, __ATOMIC_RELAXED);
    }
    LARGE_INTEGER now;
    if (!QueryPerformanceCounter(&now) || now.QuadPart < 0) abort();
    uint64_t ticks = (uint64_t)now.QuadPart;
    uint64_t hz = (uint64_t)f;
    uint64_t sec = ticks / hz;
    uint64_t rem = ticks % hz;
#ifdef __SIZEOF_INT128__
    return sec * UINT64_C(1000000000) +
           (uint64_t)(((unsigned __int128)rem * UINT64_C(1000000000)) / hz);
#else
    return sec * UINT64_C(1000000000) + (rem * UINT64_C(1000000000)) / hz;
#endif
#else
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now)) abort();
    return (uint64_t)now.tv_sec * UINT64_C(1000000000) + (uint64_t)now.tv_nsec;
#endif
}

static void write_diagnostic(void *context, const void *bytes, size_t n) {
    io(context, stag_output(1, bytes, n, 0));
}
void stag_rt_suite_diagnostic(stag_rt_t *rt, const void *exn) {
    stag_rt_format_exn(rt, exn, write_diagnostic, rt);
}
