#ifndef _WIN32
#define _XOPEN_SOURCE 700
#endif
#include "stag_orc.h"
#include "stag_rt_internal.h"
#include "stag_rt_symbols.h"
#include "stag_sync.h"
#include <assert.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <signal.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

typedef void (*mod_init_fn)(stag_rt_t *);
typedef void (*mod_entry_void_fn)(stag_rt_t *);
typedef int32_t (*mod_entry_i32_fn)(stag_rt_t *);

static char *read_entire_file(const char *path, size_t *len_out) {
    FILE *f = fopen(path, "rb");
    assert(f != NULL);
#ifdef _WIN32
    assert(_fseeki64(f, 0, SEEK_END) == 0);
    int64_t sz = _ftelli64(f);
#else
    assert(fseek(f, 0, SEEK_END) == 0);
    long sz = ftell(f);
#endif
    assert(sz >= 0);
    rewind(f);
    char *buf = malloc((size_t)sz + 1);
    assert(buf != NULL);
    size_t got = fread(buf, 1, (size_t)sz, f);
    assert(got == (size_t)sz);
    buf[got] = '\0';
    fclose(f);
    *len_out = got;
    return buf;
}

struct text_buf {
    char data[256];
    size_t len;
};

static void write_buf(void *ctx, const void *bytes, size_t n) {
    struct text_buf *b = ctx;
    assert(n < sizeof b->data - b->len);
    memcpy(b->data + b->len, bytes, n);
    b->len += n;
    b->data[b->len] = '\0';
}

static void format_exn_string(const stag_rt_t *rt, const void *exn, struct text_buf *out) {
    out->len = 0;
    out->data[0] = '\0';
    stag_rt_format_exn(rt, exn, write_buf, out);
}

static void *run_expecting_exn(stag_rt_t *rt, mod_entry_void_fn entry) {
    stag_exn_frame_t frame;
    stag_rt_exn_push(rt, &frame);
    if (!STAG_SETJMP(frame.state.env)) {
        entry(rt);
        stag_rt_exn_pop(rt, &frame);
        fprintf(stderr, "expected module entry to raise an exception\n");
        abort();
    }
    void *exn = stag_rt_take_exn(rt);
    assert(exn != NULL);
    return exn;
}

static void assert_second_init_traps(stag_rt_t *rt, mod_init_fn init_fn) {
#ifdef _WIN32
    (void)rt;
    (void)init_fn;
#else
    fflush(NULL);
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        struct rlimit core = {0, 0};
        if (setrlimit(RLIMIT_CORE, &core)) _exit(2);
        init_fn(rt);
        _exit(0);
    }
    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFSIGNALED(status));
    int sig = WTERMSIG(status);
    assert(sig == SIGILL || sig == SIGTRAP);
#endif
}

struct conc_shared {
    stag_orc_t *orc;
    const char *ir_a;
    size_t len_a;
    const char *ir_b;
    size_t len_b;
    stag_mutex_t gate_mu;
    stag_cond_t gate_cv;
    int ready;
    int total;
    atomic_int shared_ok;
    atomic_int shared_fail;
};

struct conc_worker {
    struct conc_shared *shared;
    int index;
};

static void *conc_worker_main(void *arg) {
    struct conc_worker *w = arg;
    struct conc_shared *s = w->shared;

    /* Release all threads simultaneously to maximise contention. */
    stag_mutex_lock(&s->gate_mu);
    ++s->ready;
    if (s->ready == s->total) stag_cond_broadcast(&s->gate_cv);
    else while (s->ready < s->total) stag_cond_wait(&s->gate_cv, &s->gate_mu);
    stag_mutex_unlock(&s->gate_mu);

    /* Load a thread-unique module at -O2 and look up its exported entry. */
    char mod_name[32];
    snprintf(mod_name, sizeof mod_name, "conc_%d", w->index);
    const bool use_a = (w->index % 2) == 0;
    const char *ir = use_a ? s->ir_a : s->ir_b;
    size_t ir_len = use_a ? s->len_a : s->len_b;
    const char *entry_sym = use_a ? "mod_a_entry" : "mod_b_entry";

    char *err = NULL;
    assert(stag_orc_load_ir(s->orc, mod_name, ir, ir_len, &err) == 0 && err == NULL);
    void *fn = stag_orc_lookup(s->orc, mod_name, entry_sym, &err);
    assert(fn != NULL && err == NULL);

    /* Race on a colliding module name: exactly one thread must win. */
    err = NULL;
    if (stag_orc_load_ir(s->orc, "conc_shared", s->ir_a, s->len_a, &err) == 0) {
        assert(err == NULL);
        atomic_fetch_add(&s->shared_ok, 1);
    } else {
        assert(err != NULL);
        free(err);
        atomic_fetch_add(&s->shared_fail, 1);
    }

    /* Concurrent lookup against the already-loaded shared module. */
    err = NULL;
    void *shared_fn = stag_orc_lookup(s->orc, "conc_shared", "mod_a_entry", &err);
    assert(shared_fn != NULL && err == NULL);
    return NULL;
}

static void test_concurrency(const char *ir_a, size_t len_a,
                             const char *ir_b, size_t len_b) {
    enum { NTHREADS = 6 };
    char *err = NULL;
    stag_orc_t *orc = stag_orc_create(2, &err);
    assert(orc != NULL && err == NULL);

    struct conc_shared shared = {
        .orc = orc,
        .ir_a = ir_a,
        .len_a = len_a,
        .ir_b = ir_b,
        .len_b = len_b,
        .ready = 0,
        .total = NTHREADS,
    };
    atomic_init(&shared.shared_ok, 0);
    atomic_init(&shared.shared_fail, 0);
    assert(stag_mutex_init(&shared.gate_mu) == 0);
    assert(stag_cond_init(&shared.gate_cv) == 0);

    stag_thread_t threads[NTHREADS];
    struct conc_worker workers[NTHREADS];
    for (int i = 0; i < NTHREADS; ++i) {
        workers[i] = (struct conc_worker){.shared = &shared, .index = i};
        assert(stag_thread_create(&threads[i], conc_worker_main, &workers[i]) == 0);
    }
    for (int i = 0; i < NTHREADS; ++i)
        assert(stag_thread_join(threads[i]) == 0);

    assert(atomic_load(&shared.shared_ok) == 1);
    assert(atomic_load(&shared.shared_fail) == NTHREADS - 1);
    assert(stag_orc_lookup(orc, "conc_shared", "mod_a_entry", &err) != NULL && err == NULL);
    for (int i = 0; i < NTHREADS; ++i) {
        char mod_name[32];
        snprintf(mod_name, sizeof mod_name, "conc_%d", i);
        const char *sym = (i % 2) == 0 ? "mod_a_entry" : "mod_b_entry";
        assert(stag_orc_lookup(orc, mod_name, sym, &err) != NULL && err == NULL);
    }

    stag_cond_destroy(&shared.gate_cv);
    stag_mutex_destroy(&shared.gate_mu);
    stag_orc_destroy(orc);
}

static void test_edge_and_error_paths(const char *ir_a, size_t len_a) {
    char *err = NULL;
    /* Invalid opt_level with and without err_out. */
    assert(stag_orc_create(-1, &err) == NULL && err != NULL);
    free(err);
    assert(stag_orc_create(4, &err) == NULL && err != NULL);
    free(err);
    assert(stag_orc_create(-1, NULL) == NULL);

    /* Conflicting duplicate symbols rejected cleanly; identical duplicates accepted. */
    const stag_rt_symbol_t dup_conflict_same[2] = {
        {"dup_sym", (void (*)(void))stag_rt_init},
        {"dup_sym", (void (*)(void))stag_rt_destroy},
    };
    assert(stag_orc_create_with_symbols(0, dup_conflict_same, 2, NULL, 0, &err) == NULL &&
           err != NULL);
    free(err);
    const stag_rt_symbol_t dup_a[1] = {{"dup_cross", (void (*)(void))stag_rt_init}};
    const stag_rt_symbol_t dup_b[1] = {{"dup_cross", (void (*)(void))stag_rt_destroy}};
    assert(stag_orc_create_with_symbols(0, dup_a, 1, dup_b, 1, &err) == NULL &&
           err != NULL);
    free(err);
    stag_orc_t *dup_ok = stag_orc_create_with_symbols(0, dup_a, 1, dup_a, 1, &err);
    assert(dup_ok != NULL && err == NULL);
    stag_orc_destroy(dup_ok);

    stag_orc_t *orc = stag_orc_create(0, NULL);
    assert(orc != NULL);

    /* Lookup before any module is loaded (with and without err_out). */
    assert(stag_orc_lookup(orc, "mod_a", "mod_a_entry", &err) == NULL && err != NULL);
    free(err);
    assert(stag_orc_lookup(orc, "mod_a", "mod_a_entry", NULL) == NULL);

    /* NULL ir_text with ir_len > 0 rejected; NULL ir_text with ir_len == 0 loads empty module. */
    assert(stag_orc_load_ir(orc, "null_nonzero", NULL, 5, &err) != 0 && err != NULL);
    free(err);
    assert(stag_orc_load_ir(orc, "null_nonzero", NULL, 5, NULL) != 0);
    assert(stag_orc_load_ir(orc, "null_empty", NULL, 0, &err) == 0 && err == NULL);

    /* ir_len == 0 on non-empty invalid text must NOT read ir_text[0]. */
    const char *garbage = "%%% NOT VALID LLVM IR %%%";
    assert(stag_orc_load_ir(orc, "slice_empty", garbage, 0, &err) == 0 && err == NULL);

    /* Non-NUL-terminated exact-size heap buffer (ASan catches any 1-byte OOB read). */
    char *tight = malloc(len_a);
    assert(tight != NULL);
    memcpy(tight, ir_a, len_a);
    assert(stag_orc_load_ir(orc, "mod_tight", tight, len_a, &err) == 0 && err == NULL);
    free(tight);

    /* Non-NUL-terminated buffer with trailing garbage byte 'X' right after ir_len. */
    char *trailing = malloc(len_a + 1);
    assert(trailing != NULL);
    memcpy(trailing, ir_a, len_a);
    trailing[len_a] = 'X';
    assert(stag_orc_load_ir(orc, "mod_trailing", trailing, len_a, &err) == 0 && err == NULL);
    free(trailing);

    /* Invalid IR rejected cleanly (with and without err_out). */
    const char *bad_ir = "define void @broken( { ret void }";
    assert(stag_orc_load_ir(orc, "bad", bad_ir, strlen(bad_ir), &err) != 0 && err != NULL);
    free(err);
    assert(stag_orc_load_ir(orc, "bad", bad_ir, strlen(bad_ir), NULL) != 0);

    /* Duplicate module name rejected cleanly. */
    assert(stag_orc_load_ir(orc, "mod_a", ir_a, len_a, &err) == 0 && err == NULL);
    assert(stag_orc_load_ir(orc, "mod_a", ir_a, len_a, &err) != 0 && err != NULL);
    free(err);
    assert(stag_orc_load_ir(orc, "mod_a", ir_a, len_a, NULL) != 0);

    /* Explicit per-module opt_level via stag_orc_load_ir_opt (valid 0..3 & invalid). */
    assert(stag_orc_load_ir_opt(orc, "mod_opt_bad1", ir_a, len_a, -1, &err) != 0 && err != NULL);
    free(err);
    assert(stag_orc_load_ir_opt(orc, "mod_opt_bad2", ir_a, len_a, 4, &err) != 0 && err != NULL);
    free(err);
    assert(stag_orc_load_ir_opt(orc, "mod_opt_o0", ir_a, len_a, 0, &err) == 0 && err == NULL);
    assert(stag_orc_load_ir_opt(orc, "mod_opt_o2", ir_a, len_a, 2, &err) == 0 && err == NULL);
    assert(stag_orc_load_ir_opt(orc, "mod_opt_o3", ir_a, len_a, 3, &err) == 0 && err == NULL);
    assert(stag_orc_lookup(orc, "mod_opt_o0", "mod_a_entry", &err) != NULL && err == NULL);
    assert(stag_orc_lookup(orc, "mod_opt_o2", "mod_a_entry", &err) != NULL && err == NULL);
    assert(stag_orc_lookup(orc, "mod_opt_o3", "mod_a_entry", &err) != NULL && err == NULL);

    /* Unknown module / missing symbol / runtime symbol / internal & private symbol isolation. */
    assert(stag_orc_lookup(orc, "no_such_mod", "mod_a_entry", &err) == NULL && err != NULL);
    free(err);
    assert(stag_orc_lookup(orc, "mod_a", "no_such_sym", &err) == NULL && err != NULL);
    free(err);
    assert(stag_orc_lookup(orc, "mod_a", "stag_rt_init", &err) == NULL && err != NULL);
    free(err);
    assert(stag_orc_lookup(orc, "mod_a", "stag.fn.0", &err) == NULL && err != NULL);
    free(err);
    assert(stag_orc_lookup(orc, "mod_a", "stag.blocks", &err) == NULL && err != NULL);
    free(err);
    assert(stag_orc_lookup(orc, "mod_a", "stag.exn.4", &err) == NULL && err != NULL);
    free(err);

    /* Valid lookup with err_out == NULL succeeds. */
    assert(stag_orc_lookup(orc, "mod_a", "mod_a_entry", NULL) != NULL);

    /* i32-returning module entry (ccc) calling internal tailcc function and runtime. */
    const char *i32_ir =
        "declare i64 @stag_rt_fresh_tag(ptr)\n"
        "define internal tailcc i32 @stag.fn.0(ptr %rt) {\n"
        "  %t = call i64 @stag_rt_fresh_tag(ptr %rt)\n"
        "  %v = add i64 %t, 41\n"
        "  %r = trunc i64 %v to i32\n"
        "  ret i32 %r\n"
        "}\n"
        "define void @mod_i32_init(ptr %rt) {\n"
        "  ret void\n"
        "}\n"
        "define i32 @mod_i32_entry(ptr %rt) {\n"
        "  %result = call tailcc i32 @stag.fn.0(ptr %rt)\n"
        "  ret i32 %result\n"
        "}\n";
    assert(stag_orc_load_ir(orc, "mod_i32", i32_ir, strlen(i32_ir), &err) == 0 && err == NULL);
    mod_init_fn init_i32 = (mod_init_fn)stag_orc_lookup(orc, "mod_i32", "mod_i32_init", &err);
    assert(init_i32 != NULL && err == NULL);
    mod_entry_i32_fn entry_i32 = (mod_entry_i32_fn)stag_orc_lookup(orc, "mod_i32", "mod_i32_entry", &err);
    assert(entry_i32 != NULL && err == NULL);
    stag_rt_t *rt = stag_rt_init();
    init_i32(rt);
    assert(entry_i32(rt) == 42);
    assert(entry_i32(rt) == 43);
    /* Lifetime ordering: stag_rt_destroy(rt) MUST precede stag_orc_destroy(orc). */
    stag_rt_destroy(rt);
    assert(stag_rt_current() == NULL);

    stag_orc_destroy(orc);
    stag_orc_destroy(NULL);
}

static void run_session(int opt_level, const char *ir_a, size_t len_a,
                        const char *ir_b, size_t len_b,
                        const char *ir_c, size_t len_c) {
    assert(stag_rt_current() == NULL);
    stag_rt_t *rt = stag_rt_init();
    assert(rt != NULL && stag_rt_current() == rt);

    char *err = NULL;
    stag_orc_t *orc = stag_orc_create(opt_level, &err);
    if (!orc) {
        fprintf(stderr, "stag_orc_create failed: %s\n", err ? err : "(null)");
        abort();
    }

    if (stag_orc_load_ir(orc, "mod_a", ir_a, len_a, &err) != 0) {
        fprintf(stderr, "load mod_a failed: %s\n", err ? err : "(null)");
        abort();
    }
    if (stag_orc_load_ir(orc, "mod_b", ir_b, len_b, &err) != 0) {
        fprintf(stderr, "load mod_b failed: %s\n", err ? err : "(null)");
        abort();
    }
    if (stag_orc_load_ir(orc, "mod_c", ir_c, len_c, &err) != 0) {
        fprintf(stderr, "load mod_c failed: %s\n", err ? err : "(null)");
        abort();
    }

    mod_init_fn init_a = (mod_init_fn)stag_orc_lookup(orc, "mod_a", "mod_a_init", &err);
    assert(init_a != NULL && err == NULL);
    mod_entry_void_fn entry_a = (mod_entry_void_fn)stag_orc_lookup(orc, "mod_a", "mod_a_entry", &err);
    assert(entry_a != NULL && err == NULL);

    mod_init_fn init_b = (mod_init_fn)stag_orc_lookup(orc, "mod_b", "mod_b_init", &err);
    assert(init_b != NULL && err == NULL);
    mod_entry_void_fn entry_b = (mod_entry_void_fn)stag_orc_lookup(orc, "mod_b", "mod_b_entry", &err);
    assert(entry_b != NULL && err == NULL);

    mod_init_fn init_c = (mod_init_fn)stag_orc_lookup(orc, "mod_c", "mod_c_init", &err);
    assert(init_c != NULL && err == NULL);
    mod_entry_void_fn entry_c = (mod_entry_void_fn)stag_orc_lookup(orc, "mod_c", "mod_c_entry", &err);
    assert(entry_c != NULL && err == NULL);

    /* Initialise all modules against the SAME runtime instance. */
    init_a(rt);
    init_b(rt);
    init_c(rt);
    assert(stag_rt_current() == rt);
    assert(stag_rt_gc_check_invariants(rt));

    /* Calling <prefix>_init a second time must trap cleanly. */
    assert_second_init_traps(rt, init_a);

    void *roots[2] = {NULL, NULL};
    stag_rt_register_roots(rt, roots, 2);

    /* Each module exercises globals, closures, static & dynamic exceptions,
       and raises its static user exception wrapping a Fresh_tag dynamic
       exception: Alpha(DynA 101) in mod_a, Beta(DynB 202) in mod_b. */
    roots[0] = run_expecting_exn(rt, entry_a);
    roots[1] = run_expecting_exn(rt, entry_b);
    stag_rt_collect(rt);
    assert(stag_rt_gc_check_invariants(rt));

    uint64_t tag_a = stag_load_word(roots[0]);
    uint64_t tag_b = stag_load_word(roots[1]);
    assert(tag_a >= 4 && tag_b >= 4 && tag_a != tag_b);

    struct text_buf name_a, name_b;
    format_exn_string(rt, roots[0], &name_a);
    format_exn_string(rt, roots[1], &name_b);
    assert(!strcmp(name_a.data, "Uncaught exception Main.Alpha"));
    assert(!strcmp(name_b.data, "Uncaught exception Main.Beta"));

    const void *dyn_a = (const void *)(uintptr_t)stag_load_word((const unsigned char *)roots[0] + 8);
    const void *dyn_b = (const void *)(uintptr_t)stag_load_word((const unsigned char *)roots[1] + 8);
    assert(stag_known_block(rt, dyn_a) && stag_known_block(rt, dyn_b));

    uint64_t dyn_tag_a = stag_load_word(dyn_a);
    uint64_t dyn_tag_b = stag_load_word(dyn_b);
    uint64_t gen_a = stag_load_word((const unsigned char *)dyn_a + 8);
    uint64_t gen_b = stag_load_word((const unsigned char *)dyn_b + 8);
    assert(dyn_tag_a >= 4 && dyn_tag_b >= 4 && dyn_tag_a != dyn_tag_b);
    assert(dyn_tag_a != tag_a && dyn_tag_a != tag_b);
    assert(dyn_tag_b != tag_a && dyn_tag_b != tag_b);
    assert(gen_a > 0 && gen_b > gen_a);

    struct text_buf dyn_name_a, dyn_name_b;
    format_exn_string(rt, dyn_a, &dyn_name_a);
    format_exn_string(rt, dyn_b, &dyn_name_b);
    assert(strstr(dyn_name_a.data, "DynA") != NULL);
    assert(strstr(dyn_name_b.data, "DynB") != NULL);
    assert(strcmp(dyn_name_a.data, dyn_name_b.data) != 0);

    /* Run a normally-returning module on the same runtime after mod_a and mod_b,
       verifying Fresh_tag keeps advancing and GC invariants remain clean. */
    entry_c(rt);
    assert(stag_rt_fresh_tag(rt) > (int64_t)gen_b);
    assert(stag_rt_gc_check_invariants(rt));

    stag_rt_unregister_roots(rt, roots);
    stag_rt_collect(rt);
    assert(stag_rt_gc_check_invariants(rt));

    /* Lifetime ordering: stag_rt_destroy(rt) MUST precede stag_orc_destroy(orc). */
    stag_rt_destroy(rt);
    assert(stag_rt_current() == NULL);
    stag_orc_destroy(orc);
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--list-rt-symbols")) {
        size_t count = 0;
        const stag_rt_symbol_t *syms = stag_rt_exported_symbols(&count);
        for (size_t i = 0; i < count; ++i) puts(syms[i].name);
        return 0;
    }
    if (argc != 4) {
        fprintf(stderr, "usage: %s MOD_A.ll MOD_B.ll MOD_C.ll\n", argv[0]);
        return 2;
    }
    size_t len_a = 0, len_b = 0, len_c = 0;
    char *ir_a = read_entire_file(argv[1], &len_a);
    char *ir_b = read_entire_file(argv[2], &len_b);
    char *ir_c = read_entire_file(argv[3], &len_c);

    test_edge_and_error_paths(ir_a, len_a);
    test_concurrency(ir_a, len_a, ir_b, len_b);
    run_session(0, ir_a, len_a, ir_b, len_b, ir_c, len_c);
    run_session(2, ir_a, len_a, ir_b, len_b, ir_c, len_c);

    free(ir_a);
    free(ir_b);
    free(ir_c);
    puts("Multi-module ORC session tests passed");
    return 0;
}
