#define _GNU_SOURCE
#include "stag_bg_jit.h"
#include "stag_interop_internal.h"
#include "stag_rt_internal.h"

#include <assert.h>
#include <inttypes.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ============================================================================
 * Minimal STAGVM01 bytecode builder helpers (matching stag_vm_format.h)
 * ============================================================================ */

typedef struct {
    uint8_t *data;
    size_t len;
    size_t cap;
} buf_t;

static void buf_grow(buf_t *b, size_t n) {
    if (b->len + n > b->cap) {
        size_t nc = b->cap ? b->cap * 2u : 256u;
        while (nc < b->len + n) nc *= 2u;
        b->data = realloc(b->data, nc);
        assert(b->data != NULL);
        b->cap = nc;
    }
}
static void put_u8(buf_t *b, uint8_t v) { buf_grow(b, 1); b->data[b->len++] = v; }
static void put_u16(buf_t *b, uint16_t v) {
    put_u8(b, (uint8_t)(v & 0xffu));
    put_u8(b, (uint8_t)((v >> 8) & 0xffu));
}
static void put_u32(buf_t *b, uint32_t v) {
    put_u8(b, (uint8_t)(v & 0xffu));
    put_u8(b, (uint8_t)((v >> 8) & 0xffu));
    put_u8(b, (uint8_t)((v >> 16) & 0xffu));
    put_u8(b, (uint8_t)((v >> 24) & 0xffu));
}
static void put_u64(buf_t *b, uint64_t v) {
    put_u32(b, (uint32_t)(v & 0xffffffffu));
    put_u32(b, (uint32_t)(v >> 32));
}
static void put_bytes(buf_t *b, const void *p, size_t n) {
    buf_grow(b, n);
    memcpy(b->data + b->len, p, n);
    b->len += n;
}
static void put_instr(buf_t *b, uint8_t op, uint8_t sub, uint16_t aux,
                      uint32_t dst, uint32_t a, uint32_t b_arg) {
    put_u8(b, op);
    put_u8(b, sub);
    put_u16(b, aux);
    put_u32(b, dst);
    put_u32(b, a);
    put_u32(b, b_arg);
}
static void put_header(buf_t *b, uint32_t entry_fn, uint8_t entry_ret_kind,
                       uint32_t num_type_descs) {
    put_bytes(b, VM_MAGIC, VM_MAGIC_LEN);
    put_u32(b, VM_VERSION);
    put_u32(b, entry_fn);
    put_u8(b, entry_ret_kind);
    put_u8(b, 0);
    put_u16(b, 0);
    put_u32(b, num_type_descs);
}

static uint8_t *read_entire_file(const char *path, size_t *len_out) {
    FILE *f = fopen(path, "rb");
    assert(f != NULL);
    assert(fseek(f, 0, SEEK_END) == 0);
    long sz = ftell(f);
    assert(sz >= 0);
    assert(fseek(f, 0, SEEK_SET) == 0);
    uint8_t *buf = malloc((size_t)sz + 1u);
    assert(buf != NULL);
    if (sz > 0) assert(fread(buf, 1, (size_t)sz, f) == (size_t)sz);
    buf[sz] = 0;
    fclose(f);
    *len_out = (size_t)sz;
    return buf;
}

/* Build a 2-function VM module:
   fn 0 () -> void { ret; }
   fn 1 (i64 x) -> i64 { return x + add_const; } */
static stag_vm_module_t *build_vm_add_module(int64_t add_const) {
    buf_t b = {0};
    put_header(&b, 0u, 0u, 0u);
    put_u32(&b, 0u); /* num_globals */
    put_u32(&b, 0u); /* num_statics */
    put_u32(&b, 0u); /* num_exns */
    put_u32(&b, 0u); /* num_externs */
    put_u32(&b, 0u); /* num_extern_sigs / data */
    put_u32(&b, 2u); /* num_fns */

    /* fn 0: () -> void */
    put_u32(&b, 0u); put_u16(&b, 0u); put_u8(&b, TY_VOID); put_u8(&b, 0u);
    put_u32(&b, VM_NO_SHADOW_DESC); put_u32(&b, 0u); put_u32(&b, 0u); put_u32(&b, 0u);
    put_u32(&b, 0u); put_u32(&b, 0u); put_u32(&b, 0u);
    put_u32(&b, 1u); put_instr(&b, OP_RET, 0u, 0u, 0u, 0u, 0u);

    /* fn 1: (i64 x) -> i64 { r1 = add_const; r2 = r0 + r1; ret r2; } */
    put_u32(&b, 3u); put_u16(&b, 1u); put_u8(&b, TY_I64); put_u8(&b, 0u);
    put_u8(&b, TY_I64);
    put_u32(&b, VM_NO_SHADOW_DESC); put_u32(&b, 0u); put_u32(&b, 0u); put_u32(&b, 0u);
    put_u32(&b, 1u); put_u64(&b, (uint64_t)add_const);
    put_u32(&b, 0u); put_u32(&b, 0u);
    put_u32(&b, 3u);
    put_instr(&b, OP_CONST64, 0u, 0u, 1u, 0u, 0u);
    put_instr(&b, OP_BINOP, BIN_ADD, 8u, 2u, 0u, 1u);
    put_instr(&b, OP_RET, 1u, 0u, 0u, 2u, 0u);

    stag_vm_module_t *mod = NULL;
    char *err = NULL;
    stag_vm_status_t st = stag_vm_load(b.data, b.len, &mod, &err);
    if (st != STAG_VM_OK) {
        fprintf(stderr, "stag_vm_load failed: %s\n", err ? err : "(null)");
        free(err);
        abort();
    }
    free(b.data);
    return mod;
}

/* Format a valid Emit.tiered_module_-compatible LLVM IR for the 2-fn add module,
   returning `x + add_const` from fn 1 (with optional extra helper functions to
   vary compile work so concurrent revision races get exercised thoroughly). */
static char *format_tiered_add_ir(const char *prefix,
                                  uint64_t sig_hash,
                                  int64_t add_const,
                                  uint32_t extra_helpers) {
    size_t cap = 4096u + (size_t)extra_helpers * 512u;
    char *buf = malloc(cap);
    assert(buf != NULL);
    size_t pos = 0u;

    pos += (size_t)snprintf(buf + pos, cap - pos,
        "@stag.shared.stub.0 = private global ptr null, align 8\n"
        "@stag.shared.stub.1 = private global ptr null, align 8\n"
        "@stag.bind_done = private global i1 false\n"
        "declare void @llvm.trap() cold noreturn\n"
        "define void @%s_bind(ptr %%g, ptr %%s, ptr %%e, ptr %%stubs) {\n"
        "  %%done = load i1, ptr @stag.bind_done\n"
        "  br i1 %%done, label %%already, label %%do_bind\n"
        "already:\n"
        "  call void @llvm.trap()\n"
        "  unreachable\n"
        "do_bind:\n"
        "  store i1 true, ptr @stag.bind_done\n"
        "  %%p0 = load ptr, ptr %%stubs, align 8\n"
        "  store ptr %%p0, ptr @stag.shared.stub.0, align 8\n"
        "  %%sp1 = getelementptr ptr, ptr %%stubs, i64 1\n"
        "  %%p1 = load ptr, ptr %%sp1, align 8\n"
        "  store ptr %%p1, ptr @stag.shared.stub.1, align 8\n"
        "  ret void\n"
        "}\n"
        "define internal tailcc void @stag.fn.0(ptr %%rt) {\n"
        "  ret void\n"
        "}\n",
        prefix);

    for (uint32_t h = 0; h < extra_helpers; ++h) {
        pos += (size_t)snprintf(buf + pos, cap - pos,
            "define internal i64 @helper_%" PRIu32 "(i64 %%v) {\n"
            "  %%a = mul i64 %%v, %" PRIu32 "\n"
            "  %%b = xor i64 %%a, %" PRIu32 "\n"
            "  %%c = add i64 %%b, %" PRIu32 "\n"
            "  %%d = sub i64 %%c, %%b\n"
            "  ret i64 %%d\n"
            "}\n",
            h, (h * 3u + 1u), (h * 7u + 5u), h);
    }

    pos += (size_t)snprintf(buf + pos, cap - pos,
        "define internal tailcc i64 @stag.fn.1(ptr %%rt, i64 %%x) {\n"
        "  %%r0 = add i64 %%x, %" PRId64 "\n",
        add_const);
    for (uint32_t h = 0; h < extra_helpers; ++h) {
        pos += (size_t)snprintf(buf + pos, cap - pos,
            "  %%t%" PRIu32 " = call i64 @helper_%" PRIu32 "(i64 %%r%" PRIu32 ")\n"
            "  %%z%" PRIu32 " = sub i64 %%t%" PRIu32 ", %%t%" PRIu32 "\n"
            "  %%r%" PRIu32 " = add i64 %%r%" PRIu32 ", %%z%" PRIu32 "\n",
            h, h, h, h, h, h, h + 1u, h, h);
    }
    pos += (size_t)snprintf(buf + pos, cap - pos,
        "  ret i64 %%r%" PRIu32 "\n"
        "}\n"
        "@%s_meta = constant { i64, i32, i32, i32, i32 } "
        "{ i64 %" PRIu64 ", i32 2, i32 0, i32 0, i32 0 }, align 8\n"
        "@%s_fns = constant [2 x ptr] [ptr @stag.fn.0, ptr @stag.fn.1], align 8\n",
        extra_helpers, prefix, sig_hash, prefix);
    assert(pos < cap);
    return buf;
}

static uint64_t call_add_via_stub(stag_interop_session_t *session,
                                  stag_vm_module_t *mod,
                                  int64_t x) {
    stag_dispatch_slot_t *slot = stag_interop_find_vm_slot(session, mod, 1u);
    assert(slot != NULL);
    uint64_t arg = (uint64_t)x;
    uint8_t arg_ty = TY_I64;
    uint64_t ret = 0u;
    char *err = NULL;
    stag_interop_status_t st = stag_interop_call_native(
        session, slot->stub_ptr, 1u, &arg, &arg_ty, TY_I64, &ret, &err);
    assert(st == STAG_INTEROP_OK && err == NULL);
    return ret;
}

static uint64_t sum_module_calls(stag_interop_session_t *session,
                                 stag_vm_module_t *mod) {
    uint32_t n = stag_vm_fn_count(mod);
    uint64_t sum = 0u;
    for (uint32_t i = 0; i < n; ++i) {
        stag_dispatch_slot_t *slot = stag_interop_find_vm_slot(session, mod, i);
        assert(slot != NULL);
        sum += stag_atomic_u64_load(&slot->calls);
    }
    return sum;
}

/* ============================================================================
 * Test 1: Lifecycle, preconditions, exclusive ownership, wrong-thread check
 * ============================================================================ */

struct wrong_thread_arg {
    stag_bg_jit_t *bg;
    stag_vm_module_t *mod;
    const char *ir;
    stag_interop_status_t rc;
};

static void *wrong_thread_submit(void *p) {
    struct wrong_thread_arg *a = (struct wrong_thread_arg *)p;
    char *err = NULL;
    stag_bg_jit_handle_t h = 0u;
    a->rc = stag_bg_jit_submit(a->bg, a->mod, 1u, 2, "wrong_thread_mod", "wt",
                               a->ir, strlen(a->ir), &h, &err);
    assert(a->rc == STAG_INTEROP_ERR_INVALID_ARG);
    assert(h == 0u && err != NULL);
    free(err);
    return NULL;
}

static void test_lifecycle_and_preconditions(void) {
    char *err = NULL;
    /* NULL session rejected */
    assert(stag_bg_jit_create(NULL, 1u, &err) == NULL && err != NULL);
    free(err);

    stag_rt_t *rt = stag_rt_init();
    stag_interop_session_t *session = NULL;
    assert(stag_interop_create(rt, NULL, &session, &err) == STAG_INTEROP_OK && err == NULL);

    /* num_workers == 0 defaults to 1; exclusive ownership blocks a 2nd bg_jit */
    stag_bg_jit_t *bg = stag_bg_jit_create(session, 0u, &err);
    assert(bg != NULL && err == NULL);
    assert(stag_bg_jit_create(session, 1u, &err) == NULL && err != NULL);
    free(err);

    /* Destroy & re-attach succeeds (ownership released cleanly) */
    stag_bg_jit_destroy(bg);
    bg = stag_bg_jit_create(session, 2u, &err);
    assert(bg != NULL && err == NULL);

    /* Invalid handles return FAILED with caller-freed error copy */
    err = NULL;
    assert(stag_bg_jit_status(bg, 0u, &err) == STAG_BG_JIT_FAILED && err != NULL);
    free(err);
    assert(stag_bg_jit_status(bg, 99999u, &err) == STAG_BG_JIT_FAILED && err != NULL);
    free(err);
    assert(stag_bg_jit_wait(bg, 0u, 10u, &err) == STAG_BG_JIT_FAILED && err != NULL);
    free(err);
    assert(stag_bg_jit_wait(bg, 42u, 0u, &err) == STAG_BG_JIT_FAILED && err != NULL);
    free(err);

    stag_vm_module_t *mod = build_vm_add_module(10);
    char *ir = format_tiered_add_ir("p1", stag_vm_module_sig_hash(mod), 100, 0u);
    stag_bg_jit_handle_t h = 0u;

    /* Unregistered VM module rejected */
    assert(stag_bg_jit_submit(bg, mod, 1u, 2, "unreg", "p1", ir, strlen(ir), &h, &err) ==
           STAG_INTEROP_ERR_INVALID_ARG);
    assert(h == 0u && err != NULL);
    free(err);

    /* Registered but uninitialized VM module rejected */
    assert(stag_interop_register_vm_module(session, mod, NULL, &err) == STAG_INTEROP_OK && err == NULL);
    assert(stag_bg_jit_submit(bg, mod, 1u, 2, "uninit", "p1", ir, strlen(ir), &h, &err) ==
           STAG_INTEROP_ERR_VM);
    assert(h == 0u && err != NULL);
    free(err);

    assert(stag_vm_init(mod, rt) == STAG_VM_OK);

    /* Invalid opt_level rejected */
    assert(stag_bg_jit_submit(bg, mod, 1u, -1, "badopt1", "p1", ir, strlen(ir), &h, &err) ==
           STAG_INTEROP_ERR_INVALID_ARG);
    free(err);
    assert(stag_bg_jit_submit(bg, mod, 1u, 4, "badopt2", "p1", ir, strlen(ir), &h, &err) ==
           STAG_INTEROP_ERR_INVALID_ARG);
    free(err);

    /* Wrong-thread submission rejected (mutator thread invariant) */
    struct wrong_thread_arg wta = {bg, mod, ir, STAG_INTEROP_OK};
    pthread_t th;
    assert(pthread_create(&th, NULL, wrong_thread_submit, &wta) == 0);
    assert(pthread_join(th, NULL) == 0);
    assert(wta.rc == STAG_INTEROP_ERR_INVALID_ARG);

    /* Timeout test on PENDING_HOT + cancel transitions immediately */
    assert(stag_bg_jit_register_threshold(bg, mod, 1u, 2, 500u, "thresh_cancel", "p1",
                                          ir, strlen(ir), &h, &err) == STAG_INTEROP_OK && err == NULL);
    assert(h != 0u);
    assert(stag_bg_jit_status(bg, h, &err) == STAG_BG_JIT_PENDING_HOT && err == NULL);
    assert(stag_bg_jit_wait(bg, h, 20u, &err) == STAG_BG_JIT_PENDING_HOT && err == NULL);

    /* Duplicate orc_module_name rejected while active */
    stag_bg_jit_handle_t h_dup = 0u;
    assert(stag_bg_jit_submit(bg, mod, 2u, 2, "thresh_cancel", "p1",
                              ir, strlen(ir), &h_dup, &err) == STAG_INTEROP_ERR_ALREADY_REGISTERED);
    assert(h_dup == 0u && err != NULL);
    free(err);

    stag_bg_jit_cancel(bg, h);
    assert(stag_bg_jit_status(bg, h, &err) == STAG_BG_JIT_CANCELLED && err == NULL);
    assert(stag_bg_jit_wait(bg, h, 0u, &err) == STAG_BG_JIT_CANCELLED && err == NULL);

    /* Duplicate orc_module_name STILL rejected immediately even after CANCELLED! */
    assert(stag_bg_jit_submit(bg, mod, 2u, 2, "thresh_cancel", "p1",
                              ir, strlen(ir), &h_dup, &err) == STAG_INTEROP_ERR_ALREADY_REGISTERED);
    assert(h_dup == 0u && err != NULL);
    free(err);

    /* Per-job -O0 then -O2 multi-tier upgrade on the same module */
    char *ir_o0 = format_tiered_add_ir("tier_o0", stag_vm_module_sig_hash(mod), 100, 0u);
    char *ir_o2 = format_tiered_add_ir("tier_o2", stag_vm_module_sig_hash(mod), 200, 2u);
    assert(call_add_via_stub(session, mod, 5) == 15u);

    stag_bg_jit_handle_t h1 = 0u;
    assert(stag_bg_jit_submit(bg, mod, 1u, 0, "mod_o0", "tier_o0",
                              ir_o0, strlen(ir_o0), &h1, &err) == STAG_INTEROP_OK && err == NULL);
    assert(stag_bg_jit_wait(bg, h1, 0u, &err) == STAG_BG_JIT_READY && err == NULL);
    assert(call_add_via_stub(session, mod, 5) == 105u);

    /* Duplicate orc_module_name rejected immediately after READY too! */
    assert(stag_bg_jit_submit(bg, mod, 2u, 0, "mod_o0", "tier_o0",
                              ir_o0, strlen(ir_o0), &h_dup, &err) == STAG_INTEROP_ERR_ALREADY_REGISTERED);
    assert(h_dup == 0u && err != NULL);
    free(err);

    /* Synchronous stag_interop_tier_up_module on ALREADY-bound ORC module must fail
       cleanly instead of trapping on @stag.bind_done! */
    assert(stag_interop_tier_up_module(session, mod, "mod_o0", "tier_o0", &err) ==
           STAG_INTEROP_ERR_INVALID_ARG);
    assert(err != NULL);
    free(err);

    /* Revision 2 (-O2) upgrades cleanly over Revision 1 (-O0) */
    stag_bg_jit_handle_t h2 = 0u;
    assert(stag_bg_jit_submit(bg, mod, 2u, 2, "mod_o2", "tier_o2",
                              ir_o2, strlen(ir_o2), &h2, &err) == STAG_INTEROP_OK && err == NULL);
    assert(stag_bg_jit_wait(bg, h2, 0u, &err) == STAG_BG_JIT_READY && err == NULL);
    assert(call_add_via_stub(session, mod, 5) == 205u);

    free(ir);
    free(ir_o0);
    free(ir_o2);
    stag_bg_jit_destroy(bg);
    stag_rt_destroy(rt);
    stag_interop_destroy(session);
    stag_vm_destroy(mod);
    printf("[ok] test_lifecycle_and_preconditions\n");
}

/* ============================================================================
 * Test 2: Threshold-triggered tier-up (hot_threshold = 50)
 * ============================================================================ */

static void test_threshold_tier_up(void) {
    char *err = NULL;
    stag_rt_t *rt = stag_rt_init();
    stag_interop_session_t *session = NULL;
    assert(stag_interop_create(rt, NULL, &session, &err) == STAG_INTEROP_OK && err == NULL);
    stag_bg_jit_t *bg = stag_bg_jit_create(session, 1u, &err);
    assert(bg != NULL && err == NULL);

    stag_vm_module_t *mod = build_vm_add_module(10);
    assert(stag_interop_register_vm_module(session, mod, NULL, &err) == STAG_INTEROP_OK);
    assert(stag_vm_init(mod, rt) == STAG_VM_OK);

    char *ir = format_tiered_add_ir("hot50", stag_vm_module_sig_hash(mod), 10, 1u);
    stag_bg_jit_handle_t h = 0u;
    assert(stag_bg_jit_register_threshold(bg, mod, 1u, 2, 50u, "hot50_mod", "hot50",
                                          ir, strlen(ir), &h, &err) == STAG_INTEROP_OK && err == NULL);
    free(ir);

    /* 49 Tier-0 calls: must remain PENDING_HOT */
    for (int i = 0; i < 49; ++i) {
        assert(call_add_via_stub(session, mod, i) == (uint64_t)(i + 10));
    }
    assert(sum_module_calls(session, mod) == 49u);
    assert(stag_bg_jit_poll_hot(bg) == 0u);
    assert(stag_bg_jit_status(bg, h, NULL) == STAG_BG_JIT_PENDING_HOT);

    /* 50th call crosses hot_threshold = 50 -> poll_hot enqueues it */
    assert(call_add_via_stub(session, mod, 49) == 59u);
    assert(sum_module_calls(session, mod) == 50u);
    assert(stag_bg_jit_poll_hot(bg) == 1u);
    assert(stag_bg_jit_poll_hot(bg) == 0u); /* already enqueued */

    assert(stag_bg_jit_wait(bg, h, 0u, &err) == STAG_BG_JIT_READY && err == NULL);
    uint64_t calls_at_ready = sum_module_calls(session, mod);
    assert(calls_at_ready == 50u);

    /* 100 more calls: must execute compiled code with ZERO Tier-0 counter increments! */
    for (int i = 0; i < 100; ++i) {
        assert(call_add_via_stub(session, mod, i) == (uint64_t)(i + 10));
    }
    assert(sum_module_calls(session, mod) == calls_at_ready);

    stag_bg_jit_destroy(bg);
    stag_rt_destroy(rt);
    stag_interop_destroy(session);
    stag_vm_destroy(mod);
    printf("[ok] test_threshold_tier_up\n");
}

/* ============================================================================
 * Test 3: Stale-revision discard & concurrent revision racing (2 workers)
 * ============================================================================ */

static void test_stale_revision_and_supersede(void) {
    char *err = NULL;
    stag_rt_t *rt = stag_rt_init();
    stag_interop_session_t *session = NULL;
    assert(stag_interop_create(rt, NULL, &session, &err) == STAG_INTEROP_OK && err == NULL);
    stag_bg_jit_t *bg = stag_bg_jit_create(session, 2u, &err);
    assert(bg != NULL && err == NULL);

    /* Part A: explicit supersede deterministically cancels PENDING_HOT rev 1
       and blocks future rev 1 submissions */
    stag_vm_module_t *mod_a = build_vm_add_module(1);
    assert(stag_interop_register_vm_module(session, mod_a, NULL, &err) == STAG_INTEROP_OK);
    assert(stag_vm_init(mod_a, rt) == STAG_VM_OK);
    uint64_t hash_a = stag_vm_module_sig_hash(mod_a);

    char *ir_r1 = format_tiered_add_ir("sup_r1", hash_a, 111, 20u);
    char *ir_r2 = format_tiered_add_ir("sup_r2", hash_a, 222, 0u);
    stag_bg_jit_handle_t h1 = 0u, h1_late = 0u, h2 = 0u;
    assert(stag_bg_jit_register_threshold(bg, mod_a, 1u, 3, 100u, "sup_m1", "sup_r1",
                                          ir_r1, strlen(ir_r1), &h1, &err) == STAG_INTEROP_OK);
    assert(stag_bg_jit_status(bg, h1, NULL) == STAG_BG_JIT_PENDING_HOT);
    assert(stag_bg_jit_supersede(bg, mod_a, 2u) == STAG_INTEROP_OK);
    assert(stag_bg_jit_status(bg, h1, NULL) == STAG_BG_JIT_CANCELLED);
    assert(stag_bg_jit_submit(bg, mod_a, 1u, 0, "sup_m1_late", "sup_r1",
                              ir_r1, strlen(ir_r1), &h1_late, &err) == STAG_INTEROP_OK);
    assert(stag_bg_jit_status(bg, h1_late, NULL) == STAG_BG_JIT_CANCELLED);

    assert(stag_bg_jit_submit(bg, mod_a, 2u, 0, "sup_m2", "sup_r2",
                              ir_r2, strlen(ir_r2), &h2, &err) == STAG_INTEROP_OK);
    assert(stag_bg_jit_wait(bg, h1, 0u, NULL) == STAG_BG_JIT_CANCELLED);
    assert(stag_bg_jit_wait(bg, h2, 0u, &err) == STAG_BG_JIT_READY && err == NULL);
    assert(call_add_via_stub(session, mod_a, 0) == 222u);
    free(ir_r1);
    free(ir_r2);

    /* Part B1: 100% deterministic stale-revision discard via PENDING_HOT:
       register rev 1 as PENDING_HOT (cannot start), submit & publish rev 2 ->
       rev 1 is deterministically transitioned to CANCELLED; late submits of
       rev 2 (equal) and rev 1 (older) are deterministically CANCELLED! */
    stag_vm_module_t *mod_det = build_vm_add_module(0);
    assert(stag_interop_register_vm_module(session, mod_det, NULL, &err) == STAG_INTEROP_OK);
    assert(stag_vm_init(mod_det, rt) == STAG_VM_OK);
    uint64_t hash_det = stag_vm_module_sig_hash(mod_det);

    char *det_r1 = format_tiered_add_ir("det_r1", hash_det, 1111, 0u);
    char *det_r2 = format_tiered_add_ir("det_r2", hash_det, 2222, 0u);
    stag_bg_jit_handle_t hd1 = 0u, hd2 = 0u, hd_eq = 0u, hd_old = 0u;
    assert(stag_bg_jit_register_threshold(bg, mod_det, 1u, 0, 100u, "det_m1", "det_r1",
                                          det_r1, strlen(det_r1), &hd1, &err) == STAG_INTEROP_OK);
    assert(stag_bg_jit_status(bg, hd1, NULL) == STAG_BG_JIT_PENDING_HOT);

    assert(stag_bg_jit_submit(bg, mod_det, 2u, 0, "det_m2", "det_r2",
                              det_r2, strlen(det_r2), &hd2, &err) == STAG_INTEROP_OK);
    assert(stag_bg_jit_wait(bg, hd2, 0u, &err) == STAG_BG_JIT_READY && err == NULL);
    assert(stag_bg_jit_status(bg, hd1, NULL) == STAG_BG_JIT_CANCELLED);
    assert(stag_bg_jit_wait(bg, hd1, 0u, NULL) == STAG_BG_JIT_CANCELLED);
    assert(call_add_via_stub(session, mod_det, 3) == 2225u);

    /* Late submits with rev <= max_published_revision (2) must immediately cancel */
    assert(stag_bg_jit_submit(bg, mod_det, 2u, 0, "det_m2_eq", "det_r2",
                              det_r2, strlen(det_r2), &hd_eq, &err) == STAG_INTEROP_OK);
    assert(stag_bg_jit_status(bg, hd_eq, NULL) == STAG_BG_JIT_CANCELLED);
    assert(stag_bg_jit_submit(bg, mod_det, 1u, 0, "det_m1_old", "det_r1",
                              det_r1, strlen(det_r1), &hd_old, &err) == STAG_INTEROP_OK);
    assert(stag_bg_jit_status(bg, hd_old, NULL) == STAG_BG_JIT_CANCELLED);
    free(det_r1);
    free(det_r2);

    /* Part B2: synchronous stag_interop_tier_up_module advances revision past
       an already-registered PENDING_HOT async job (rev 5) so poll_hot discards
       it instead of overwriting the synchronous tier-up! */
    stag_vm_module_t *mod_sync = build_vm_add_module(0);
    assert(stag_interop_register_vm_module(session, mod_sync, NULL, &err) == STAG_INTEROP_OK);
    assert(stag_vm_init(mod_sync, rt) == STAG_VM_OK);
    uint64_t hash_sync = stag_vm_module_sig_hash(mod_sync);

    char *ir_async_r5 = format_tiered_add_ir("sync_ar5", hash_sync, 555, 0u);
    char *ir_sync_now = format_tiered_add_ir("sync_now", hash_sync, 777, 0u);
    char *ir_async_r6 = format_tiered_add_ir("sync_ar6", hash_sync, 888, 0u);
    stag_bg_jit_handle_t hs_r5 = 0u, hs_r6 = 0u;
    assert(stag_bg_jit_register_threshold(bg, mod_sync, 5u, 0, 1u, "sync_m_ar5", "sync_ar5",
                                          ir_async_r5, strlen(ir_async_r5), &hs_r5, &err) == STAG_INTEROP_OK);
    assert(stag_bg_jit_status(bg, hs_r5, NULL) == STAG_BG_JIT_PENDING_HOT);

    /* Load and synchronously tier up mod_sync via stag_interop_tier_up_module */
    assert(stag_orc_load_ir(stag_interop_orc(session), "sync_m_now",
                            ir_sync_now, strlen(ir_sync_now), &err) == 0 && err == NULL);
    assert(stag_interop_tier_up_module(session, mod_sync, "sync_m_now", "sync_now", &err) ==
           STAG_INTEROP_OK && err == NULL);
    assert(call_add_via_stub(session, mod_sync, 1) == 778u);

    /* poll_hot must observe rev 5 <= sync max_published_revision and cancel hs_r5! */
    assert(stag_bg_jit_poll_hot(bg) == 0u);
    assert(stag_bg_jit_status(bg, hs_r5, NULL) == STAG_BG_JIT_CANCELLED);
    assert(call_add_via_stub(session, mod_sync, 1) == 778u);

    /* A newer async job (rev 6 > 5) still upgrades cleanly over the sync tier-up! */
    assert(stag_bg_jit_submit(bg, mod_sync, 6u, 0, "sync_m_ar6", "sync_ar6",
                              ir_async_r6, strlen(ir_async_r6), &hs_r6, &err) == STAG_INTEROP_OK);
    assert(stag_bg_jit_wait(bg, hs_r6, 0u, &err) == STAG_BG_JIT_READY && err == NULL);
    assert(call_add_via_stub(session, mod_sync, 1) == 889u);
    free(ir_async_r5);
    free(ir_sync_now);
    free(ir_async_r6);

    /* Part C: concurrent 2-worker stress with rev 1 and rev 2 racing (in ALL
       scheduler orderings, rev 2 must be the final active published target!) */
    stag_vm_module_t *race_mods[4] = {0};
    for (int round = 0; round < 4; ++round) {
        stag_vm_module_t *m = build_vm_add_module(0);
        race_mods[round] = m;
        assert(stag_interop_register_vm_module(session, m, NULL, &err) == STAG_INTEROP_OK);
        assert(stag_vm_init(m, rt) == STAG_VM_OK);
        uint64_t hsh = stag_vm_module_sig_hash(m);

        char p1[32], p2[32], n1[32], n2[32];
        snprintf(p1, sizeof p1, "race_%d_r1", round);
        snprintf(p2, sizeof p2, "race_%d_r2", round);
        snprintf(n1, sizeof n1, "race_m_%d_r1", round);
        snprintf(n2, sizeof n2, "race_m_%d_r2", round);

        char *slow_ir = format_tiered_add_ir(p1, hsh, 1000 + round, 25u);
        char *fast_ir = format_tiered_add_ir(p2, hsh, 2000 + round, 0u);

        stag_bg_jit_handle_t j1 = 0u, j2 = 0u;
        assert(stag_bg_jit_submit(bg, m, 1u, 3, n1, p1, slow_ir, strlen(slow_ir), &j1, &err) == STAG_INTEROP_OK);
        assert(stag_bg_jit_submit(bg, m, 2u, 0, n2, p2, fast_ir, strlen(fast_ir), &j2, &err) == STAG_INTEROP_OK);

        stag_bg_jit_status_t s1 = stag_bg_jit_wait(bg, j1, 0u, NULL);
        stag_bg_jit_status_t s2 = stag_bg_jit_wait(bg, j2, 0u, NULL);
        assert(s2 == STAG_BG_JIT_READY);
        assert(s1 == STAG_BG_JIT_CANCELLED || s1 == STAG_BG_JIT_READY);
        assert(call_add_via_stub(session, m, 7) == (uint64_t)(2007 + round));

        free(slow_ir);
        free(fast_ir);
    }

    stag_bg_jit_destroy(bg);
    stag_rt_destroy(rt);
    stag_interop_destroy(session);
    stag_vm_destroy(mod_a);
    stag_vm_destroy(mod_det);
    stag_vm_destroy(mod_sync);
    for (int round = 0; round < 4; ++round) {
        stag_vm_destroy(race_mods[round]);
    }
    printf("[ok] test_stale_revision_and_supersede (deterministic + sync/async + 2-worker stress)\n");
}

/* ============================================================================
 * Test 4: Invalid IR, missing symbols, sig_hash mismatch, stub collision
 * ============================================================================ */

static void test_failure_isolation_and_recovery(void) {
    char *err = NULL;
    stag_rt_t *rt = stag_rt_init();
    stag_interop_session_t *session = NULL;
    assert(stag_interop_create(rt, NULL, &session, &err) == STAG_INTEROP_OK);
    stag_bg_jit_t *bg = stag_bg_jit_create(session, 1u, &err);
    assert(bg != NULL);

    stag_vm_module_t *mod = build_vm_add_module(10);
    /* Capture default VM entry pointer BEFORE interop registration installs stubs! */
    void *vm_entry_ptr = stag_vm_fn_code_ptr(mod, 1u);
    assert(vm_entry_ptr != NULL && stag_vm_owns_entry_ptr(mod, vm_entry_ptr));
    assert(stag_interop_register_vm_module(session, mod, NULL, &err) == STAG_INTEROP_OK);
    assert(stag_vm_init(mod, rt) == STAG_VM_OK);
    uint64_t real_hash = stag_vm_module_sig_hash(mod);

    /* 1. Malformed IR -> FAILED, non-empty error string, VM continues cleanly */
    const char *bad_ir = "define void @broken( { ret void }";
    stag_bg_jit_handle_t h_bad = 0u;
    assert(stag_bg_jit_submit(bg, mod, 1u, 2, "bad_ir_mod", "p",
                              bad_ir, strlen(bad_ir), &h_bad, &err) == STAG_INTEROP_OK);
    char *fail_err = NULL;
    assert(stag_bg_jit_wait(bg, h_bad, 0u, &fail_err) == STAG_BG_JIT_FAILED);
    assert(fail_err != NULL && fail_err[0] != '\0');
    free(fail_err);
    assert(call_add_via_stub(session, mod, 5) == 15u);

    /* 2. Valid IR missing @_meta -> FAILED, and orc_module_name stays reserved! */
    const char *empty_ir = "define void @unrelated() { ret void }\n";
    stag_bg_jit_handle_t h_nometa = 0u;
    assert(stag_bg_jit_submit(bg, mod, 2u, 0, "nometa_mod", "missing",
                              empty_ir, strlen(empty_ir), &h_nometa, &err) == STAG_INTEROP_OK);
    assert(stag_bg_jit_wait(bg, h_nometa, 0u, &fail_err) == STAG_BG_JIT_FAILED);
    assert(fail_err != NULL && strstr(fail_err, "missing_meta") != NULL);
    free(fail_err);

    /* Reusing "nometa_mod" after post-load FAILED must be rejected deterministically at submit time! */
    stag_bg_jit_handle_t h_dup_failed = 0u;
    assert(stag_bg_jit_submit(bg, mod, 2u, 0, "nometa_mod", "missing",
                              empty_ir, strlen(empty_ir), &h_dup_failed, &err) ==
           STAG_INTEROP_ERR_ALREADY_REGISTERED);
    assert(h_dup_failed == 0u && err != NULL);
    free(err);

    /* 3. Mismatched sig_hash -> FAILED, VM keeps running */
    char *wrong_hash_ir = format_tiered_add_ir("badhash", real_hash ^ UINT64_C(0xdeadbeef), 999, 0u);
    stag_bg_jit_handle_t h_hash = 0u;
    assert(stag_bg_jit_submit(bg, mod, 3u, 1, "badhash_mod", "badhash",
                              wrong_hash_ir, strlen(wrong_hash_ir), &h_hash, &err) == STAG_INTEROP_OK);
    free(wrong_hash_ir);
    assert(stag_bg_jit_wait(bg, h_hash, 0u, &fail_err) == STAG_BG_JIT_FAILED);
    assert(fail_err != NULL && strstr(fail_err, "metadata mismatch") != NULL);
    free(fail_err);
    assert(call_add_via_stub(session, mod, 5) == 15u);

    /* 4. Stub-collision rejection: @stubcol_fns[1] points to slot1->stub_ptr! */
    stag_dispatch_slot_t *slot1 = stag_interop_find_vm_slot(session, mod, 1u);
    assert(slot1 != NULL && slot1->stub_ptr != NULL);
    char stub_ir[1024];
    snprintf(stub_ir, sizeof stub_ir,
             "define internal tailcc void @stag.fn.0(ptr %%rt) { ret void }\n"
             "define void @stubcol_bind(ptr %%g, ptr %%s, ptr %%e, ptr %%st) { ret void }\n"
             "@stubcol_meta = constant { i64, i32, i32, i32, i32 } "
             "{ i64 %" PRIu64 ", i32 2, i32 0, i32 0, i32 0 }, align 8\n"
             "@stubcol_fns = constant [2 x ptr] [ptr @stag.fn.0, ptr inttoptr (i64 %" PRIu64 " to ptr)], align 8\n",
             real_hash, (uint64_t)(uintptr_t)slot1->stub_ptr);
    stag_bg_jit_handle_t h_stub = 0u;
    assert(stag_bg_jit_submit(bg, mod, 4u, 0, "stubcol_mod", "stubcol",
                              stub_ir, strlen(stub_ir), &h_stub, &err) == STAG_INTEROP_OK);
    assert(stag_bg_jit_wait(bg, h_stub, 0u, &fail_err) == STAG_BG_JIT_FAILED);
    assert(fail_err != NULL && strstr(fail_err, "invalid compiled function pointer") != NULL);
    free(fail_err);
    assert(call_add_via_stub(session, mod, 5) == 15u);

    /* 4b. VM entry pointer rejection (NOT a stub, but inside vm_mod's fn_entries range!): */
    assert(vm_entry_ptr != slot1->stub_ptr);
    char vm_entry_ir[1024];
    snprintf(vm_entry_ir, sizeof vm_entry_ir,
             "define internal tailcc void @stag.fn.0(ptr %%rt) { ret void }\n"
             "define void @vmcol_bind(ptr %%g, ptr %%s, ptr %%e, ptr %%st) { ret void }\n"
             "@vmcol_meta = constant { i64, i32, i32, i32, i32 } "
             "{ i64 %" PRIu64 ", i32 2, i32 0, i32 0, i32 0 }, align 8\n"
             "@vmcol_fns = constant [2 x ptr] [ptr @stag.fn.0, ptr inttoptr (i64 %" PRIu64 " to ptr)], align 8\n",
             real_hash, (uint64_t)(uintptr_t)vm_entry_ptr);
    stag_bg_jit_handle_t h_vmentry = 0u;
    assert(stag_bg_jit_submit(bg, mod, 4u, 0, "vmcol_mod", "vmcol",
                              vm_entry_ir, strlen(vm_entry_ir), &h_vmentry, &err) == STAG_INTEROP_OK);
    assert(stag_bg_jit_wait(bg, h_vmentry, 0u, &fail_err) == STAG_BG_JIT_FAILED);
    assert(fail_err != NULL && strstr(fail_err, "invalid compiled function pointer") != NULL);
    free(fail_err);
    assert(call_add_via_stub(session, mod, 5) == 15u);

    /* 5. Subsequent valid submission succeeds and publishes cleanly! */
    char *good_ir = format_tiered_add_ir("goodrec", real_hash, 77, 0u);
    stag_bg_jit_handle_t h_good = 0u;
    assert(stag_bg_jit_submit(bg, mod, 5u, 2, "goodrec_mod", "goodrec",
                              good_ir, strlen(good_ir), &h_good, &err) == STAG_INTEROP_OK);
    free(good_ir);
    assert(stag_bg_jit_wait(bg, h_good, 0u, &fail_err) == STAG_BG_JIT_READY && fail_err == NULL);
    assert(call_add_via_stub(session, mod, 5) == 82u);

    /* Error string copy from earlier FAILED job stays readable even after bg destroy! */
    char *saved_err = NULL;
    assert(stag_bg_jit_status(bg, h_bad, &saved_err) == STAG_BG_JIT_FAILED && saved_err != NULL);

    stag_bg_jit_destroy(bg);
    assert(strlen(saved_err) > 0u);
    free(saved_err);

    stag_rt_destroy(rt);
    stag_interop_destroy(session);
    stag_vm_destroy(mod);
    printf("[ok] test_failure_isolation_and_recovery\n");
}

/* ============================================================================
 * Test 5: Multi-worker (num_workers = 2) + concurrent bridge creation stress
 * ============================================================================ */

static void test_multiworker_and_bridge_stress(void) {
    char *err = NULL;
    stag_rt_t *rt = stag_rt_init();
    stag_interop_session_t *session = NULL;
    assert(stag_interop_create(rt, NULL, &session, &err) == STAG_INTEROP_OK);
    stag_bg_jit_t *bg = stag_bg_jit_create(session, 2u, &err);
    assert(bg != NULL);

    enum { NMODS = 6 };
    stag_vm_module_t *mods[NMODS];
    stag_bg_jit_handle_t handles[NMODS];

    for (int i = 0; i < NMODS; ++i) {
        mods[i] = build_vm_add_module(10 + i);
        assert(stag_interop_register_vm_module(session, mods[i], NULL, &err) == STAG_INTEROP_OK);
        assert(stag_vm_init(mods[i], rt) == STAG_VM_OK);
    }

    /* Submit all 6 modules concurrently at mixed opt levels (0, 1, 2, 3) */
    for (int i = 0; i < NMODS; ++i) {
        char pfx[32], mname[32];
        snprintf(pfx, sizeof pfx, "mw_%d", i);
        snprintf(mname, sizeof mname, "mw_mod_%d", i);
        char *ir = format_tiered_add_ir(pfx, stag_vm_module_sig_hash(mods[i]), 10 + i, 12u);
        assert(stag_bg_jit_submit(bg, mods[i], 1u, i % 4, mname, pfx,
                                  ir, strlen(ir), &handles[i], &err) == STAG_INTEROP_OK);
        free(ir);
    }

    /* While 2 background workers compile on session->orc, mutator concurrently:
       1. Executes all 6 modules (smoothly transitioning VM -> compiled mid-flight), AND
       2. Compiles fresh ccc->tailcc bridges for diverse signatures on the SAME stag_orc_t! */
    const uint8_t sigs[8][12] = {
        {TY_I64, TY_I64},
        {TY_I32, TY_F64, TY_I64},
        {TY_I8, TY_I16, TY_I32, TY_I64, TY_F32, TY_F64},
        {TY_I64, TY_I64, TY_I64, TY_I64, TY_I64, TY_I64, TY_I64, TY_I64, TY_I64},
        {TY_F64, TY_F64, TY_F64, TY_F64, TY_F64, TY_F64, TY_F64, TY_F64, TY_F64, TY_I64},
        {TY_PTR_GC, TY_I64, TY_F64, TY_I32},
        {TY_I64, TY_F32, TY_I64, TY_F64, TY_I32, TY_I8, TY_I16, TY_I64, TY_I64, TY_F64, TY_I64},
        {TY_I32},
    };
    const uint32_t sig_lens[8] = {2u, 3u, 6u, 9u, 10u, 4u, 11u, 1u};
    const uint8_t sig_rets[8] = {TY_I64, TY_F64, TY_I32, TY_I64, TY_F64, TY_VOID, TY_I64, TY_I32};

    for (int iter = 0; iter < 40; ++iter) {
        if (iter < 8) {
            stag_interop_bridge_fn br = NULL;
            assert(stag_interop_get_bridge(session, sig_lens[iter], sigs[iter],
                                           sig_rets[iter], &br, &err) == STAG_INTEROP_OK);
            assert(br != NULL && err == NULL);
        }
        for (int i = 0; i < NMODS; ++i) {
            assert(call_add_via_stub(session, mods[i], iter) == (uint64_t)(iter + 10 + i));
        }
    }

    for (int i = 0; i < NMODS; ++i) {
        assert(stag_bg_jit_wait(bg, handles[i], 0u, &err) == STAG_BG_JIT_READY && err == NULL);
        uint64_t before = sum_module_calls(session, mods[i]);
        for (int iter = 0; iter < 20; ++iter) {
            assert(call_add_via_stub(session, mods[i], iter + 100) == (uint64_t)(iter + 110 + i));
        }
        assert(sum_module_calls(session, mods[i]) == before);
    }

    stag_bg_jit_destroy(bg);
    stag_rt_destroy(rt);
    stag_interop_destroy(session);
    for (int i = 0; i < NMODS; ++i) {
        stag_vm_destroy(mods[i]);
    }
    printf("[ok] test_multiworker_and_bridge_stress\n");
}

/* ============================================================================
 * Test 6: Shutdown-under-load (submit 8 jobs, immediately destroy, zero leaks)
 * ============================================================================ */

static void test_shutdown_under_load(void) {
    char *err = NULL;
    stag_rt_t *rt = stag_rt_init();
    stag_interop_session_t *session = NULL;
    assert(stag_interop_create(rt, NULL, &session, &err) == STAG_INTEROP_OK);
    stag_bg_jit_t *bg = stag_bg_jit_create(session, 2u, &err);
    assert(bg != NULL);

    enum { NJOBS = 8 };
    stag_vm_module_t *mods[NJOBS];
    for (int i = 0; i < NJOBS; ++i) {
        mods[i] = build_vm_add_module(i);
        assert(stag_interop_register_vm_module(session, mods[i], NULL, &err) == STAG_INTEROP_OK);
        assert(stag_vm_init(mods[i], rt) == STAG_VM_OK);
    }

    for (int i = 0; i < NJOBS; ++i) {
        char pfx[32], mname[32];
        snprintf(pfx, sizeof pfx, "sd_%d", i);
        snprintf(mname, sizeof mname, "sd_mod_%d", i);
        char *ir = format_tiered_add_ir(pfx, stag_vm_module_sig_hash(mods[i]), i, 30u);
        stag_bg_jit_handle_t h = 0u;
        assert(stag_bg_jit_submit(bg, mods[i], 1u, 3, mname, pfx,
                                  ir, strlen(ir), &h, &err) == STAG_INTEROP_OK);
        free(ir);
    }

    /* Immediately shut down while workers are actively compiling / queue is full! */
    stag_bg_jit_destroy(bg);
    stag_rt_destroy(rt);
    stag_interop_destroy(session);
    for (int i = 0; i < NJOBS; ++i) {
        stag_vm_destroy(mods[i]);
    }
    printf("[ok] test_shutdown_under_load\n");
}

/* ============================================================================
 * Test 6b: q11 audit regressions:
 *   1. Blocked waiter drained cleanly by stag_bg_jit_shutdown AND by direct
 *      stag_bg_jit_destroy (zero UAF under ASan+UBSan+LSan, zero races under TSan!)
 *   2. stag_bg_jit_supersede before first submit (+ unregistered module rejection)
 *   3. Recreating stag_bg_jit on the same session preserves max_published_revision
 *      and min_allowed_revision
 * ============================================================================ */

struct blocked_waiter_arg {
    stag_bg_jit_t *bg;
    stag_bg_jit_handle_t handle;
    stag_bg_jit_status_t status;
    char *err;
};

static void *blocked_waiter_thread(void *arg) {
    struct blocked_waiter_arg *a = (struct blocked_waiter_arg *)arg;
    a->status = stag_bg_jit_wait(a->bg, a->handle, 0u, &a->err);
    return NULL;
}

static void wait_until_active_waiters(stag_bg_jit_t *bg, size_t target) {
    struct timespec ts = {0, 1000000}; /* 1 ms */
    while (stag_bg_jit_active_waiters_for_test(bg) < target) {
        sched_yield();
        nanosleep(&ts, NULL);
    }
}

static void *concurrent_shutdown_thread(void *arg) {
    stag_bg_jit_shutdown((stag_bg_jit_t *)arg);
    return NULL;
}

static void test_q11_audit_regressions(void) {
    char *err = NULL;

    /* 1A: Blocked waiter woken by stag_bg_jit_shutdown (idempotent!) -> join -> destroy */
    {
        stag_rt_t *rt = stag_rt_init();
        stag_interop_session_t *session = NULL;
        assert(stag_interop_create(rt, NULL, &session, &err) == STAG_INTEROP_OK);
        stag_bg_jit_t *bg = stag_bg_jit_create(session, 1u, &err);
        assert(bg != NULL);

        stag_vm_module_t *mod = build_vm_add_module(5);
        assert(stag_interop_register_vm_module(session, mod, NULL, &err) == STAG_INTEROP_OK);
        assert(stag_vm_init(mod, rt) == STAG_VM_OK);
        char *ir = format_tiered_add_ir("sd_wait1", stag_vm_module_sig_hash(mod), 50, 0u);
        stag_bg_jit_handle_t h = 0u;
        assert(stag_bg_jit_register_threshold(bg, mod, 1u, 0, 9999u, "sd_wait1_mod", "sd_wait1",
                                              ir, strlen(ir), &h, &err) == STAG_INTEROP_OK);
        free(ir);

        struct blocked_waiter_arg wa = {bg, h, STAG_BG_JIT_PENDING_HOT, NULL};
        pthread_t th;
        assert(pthread_create(&th, NULL, blocked_waiter_thread, &wa) == 0);
        wait_until_active_waiters(bg, 1u);

        /* Shutdown wakes waiter cleanly and is idempotent! */
        stag_bg_jit_shutdown(bg);
        stag_bg_jit_shutdown(bg);
        assert(pthread_join(th, NULL) == 0);
        assert(wa.status == STAG_BG_JIT_CANCELLED && wa.err == NULL);

        stag_bg_jit_destroy(bg);
        stag_rt_destroy(rt);
        stag_interop_destroy(session);
        stag_vm_destroy(mod);
    }

    /* 1B: Multiple blocked waiters + concurrent stag_bg_jit_shutdown callers,
       following the documented two-phase shutdown -> join all callers -> destroy contract! */
    {
        stag_rt_t *rt = stag_rt_init();
        stag_interop_session_t *session = NULL;
        assert(stag_interop_create(rt, NULL, &session, &err) == STAG_INTEROP_OK);
        stag_bg_jit_t *bg = stag_bg_jit_create(session, 2u, &err);
        assert(bg != NULL);

        stag_vm_module_t *mod = build_vm_add_module(5);
        assert(stag_interop_register_vm_module(session, mod, NULL, &err) == STAG_INTEROP_OK);
        assert(stag_vm_init(mod, rt) == STAG_VM_OK);
        char *ir = format_tiered_add_ir("sd_wait2", stag_vm_module_sig_hash(mod), 60, 0u);
        stag_bg_jit_handle_t h = 0u;
        assert(stag_bg_jit_register_threshold(bg, mod, 1u, 0, 9999u, "sd_wait2_mod", "sd_wait2",
                                              ir, strlen(ir), &h, &err) == STAG_INTEROP_OK);
        free(ir);

        struct blocked_waiter_arg wa1 = {bg, h, STAG_BG_JIT_PENDING_HOT, NULL};
        struct blocked_waiter_arg wa2 = {bg, h, STAG_BG_JIT_PENDING_HOT, NULL};
        pthread_t w1, w2, sd_th;
        assert(pthread_create(&w1, NULL, blocked_waiter_thread, &wa1) == 0);
        assert(pthread_create(&w2, NULL, blocked_waiter_thread, &wa2) == 0);
        wait_until_active_waiters(bg, 2u);

        /* Two threads call stag_bg_jit_shutdown concurrently while both waiters are blocked! */
        assert(pthread_create(&sd_th, NULL, concurrent_shutdown_thread, bg) == 0);
        stag_bg_jit_shutdown(bg);
        assert(pthread_join(sd_th, NULL) == 0);
        assert(pthread_join(w1, NULL) == 0);
        assert(pthread_join(w2, NULL) == 0);
        assert(wa1.status == STAG_BG_JIT_CANCELLED && wa1.err == NULL);
        assert(wa2.status == STAG_BG_JIT_CANCELLED && wa2.err == NULL);

        /* Exclusive destroy after all external threads have quiesced/joined */
        stag_bg_jit_destroy(bg);
        stag_rt_destroy(rt);
        stag_interop_destroy(session);
        stag_vm_destroy(mod);
    }

    /* 2 & 3: supersede before first submit (+ unregistered rejection),
       recreating stag_bg_jit on the same session preserves revision history,
       AND ORC-lifetime module-name reservation persists across recreate and
       rejects already-loaded ORC modules upfront! */
    {
        stag_rt_t *rt = stag_rt_init();
        stag_interop_session_t *session = NULL;
        assert(stag_interop_create(rt, NULL, &session, &err) == STAG_INTEROP_OK);
        stag_bg_jit_t *bg1 = stag_bg_jit_create(session, 1u, &err);
        assert(bg1 != NULL);

        stag_vm_module_t *unreg = build_vm_add_module(1);
        stag_vm_module_t *mod = build_vm_add_module(10);

        /* Unregistered module rejected cleanly */
        assert(stag_bg_jit_supersede(bg1, unreg, 5u) == STAG_INTEROP_ERR_INVALID_ARG);
        assert(stag_bg_jit_supersede(NULL, mod, 5u) == STAG_INTEROP_ERR_INVALID_ARG);
        assert(stag_bg_jit_supersede(bg1, NULL, 5u) == STAG_INTEROP_ERR_INVALID_ARG);

        assert(stag_interop_register_vm_module(session, mod, NULL, &err) == STAG_INTEROP_OK);
        assert(stag_vm_init(mod, rt) == STAG_VM_OK);
        uint64_t hsh = stag_vm_module_sig_hash(mod);

        /* Pre-load an unrelated ORC module directly via stag_orc_load_ir */
        const char *preloaded_ir = "define void @preloaded_helper() { ret void }\n";
        assert(stag_orc_load_ir(stag_interop_orc(session), "preloaded_orc_mod",
                                preloaded_ir, strlen(preloaded_ir), &err) == 0 && err == NULL);

        /* Supersede BEFORE any submit on mod -> zero-alloc, stored on session! */
        assert(stag_bg_jit_supersede(bg1, mod, 5u) == STAG_INTEROP_OK);

        char *ir4 = format_tiered_add_ir("pre_r4", hsh, 40, 0u);
        char *ir5 = format_tiered_add_ir("pre_r5", hsh, 50, 0u);
        char *ir6 = format_tiered_add_ir("pre_r6", hsh, 60, 0u);
        stag_bg_jit_handle_t h4 = 0u, h5 = 0u, h_dup = 0u;
        assert(stag_bg_jit_submit(bg1, mod, 4u, 0, "pre_m4", "pre_r4",
                                  ir4, strlen(ir4), &h4, &err) == STAG_INTEROP_OK);
        assert(stag_bg_jit_status(bg1, h4, NULL) == STAG_BG_JIT_CANCELLED);

        assert(stag_bg_jit_submit(bg1, mod, 5u, 0, "pre_m5", "pre_r5",
                                  ir5, strlen(ir5), &h5, &err) == STAG_INTEROP_OK);
        assert(stag_bg_jit_wait(bg1, h5, 0u, &err) == STAG_BG_JIT_READY && err == NULL);
        assert(call_add_via_stub(session, mod, 1) == 51u);

        /* Destroy bg1 and recreate bg2 on the SAME session:
           - max_published_revision == 5 MUST persist across recreate!
           - Previously loaded ("pre_m5"), previously cancelled ("pre_m4"), AND
             directly ORC-loaded ("preloaded_orc_mod") names MUST all be rejected
             deterministically upfront on bg2! */
        stag_bg_jit_destroy(bg1);
        stag_bg_jit_t *bg2 = stag_bg_jit_create(session, 1u, &err);
        assert(bg2 != NULL);

        assert(stag_bg_jit_submit(bg2, mod, 6u, 0, "pre_m5", "pre_r6",
                                  ir6, strlen(ir6), &h_dup, &err) == STAG_INTEROP_ERR_ALREADY_REGISTERED);
        assert(h_dup == 0u && err != NULL);
        free(err);

        assert(stag_bg_jit_submit(bg2, mod, 6u, 0, "pre_m4", "pre_r6",
                                  ir6, strlen(ir6), &h_dup, &err) == STAG_INTEROP_ERR_ALREADY_REGISTERED);
        assert(h_dup == 0u && err != NULL);
        free(err);

        assert(stag_bg_jit_submit(bg2, mod, 6u, 0, "preloaded_orc_mod", "pre_r6",
                                  ir6, strlen(ir6), &h_dup, &err) == STAG_INTEROP_ERR_ALREADY_REGISTERED);
        assert(h_dup == 0u && err != NULL);
        free(err);

        stag_bg_jit_handle_t h5_stale = 0u, h6 = 0u;
        assert(stag_bg_jit_submit(bg2, mod, 5u, 0, "post_m5_stale", "pre_r5",
                                  ir5, strlen(ir5), &h5_stale, &err) == STAG_INTEROP_OK);
        assert(stag_bg_jit_status(bg2, h5_stale, NULL) == STAG_BG_JIT_CANCELLED);

        assert(stag_bg_jit_submit(bg2, mod, 6u, 0, "post_m6", "pre_r6",
                                  ir6, strlen(ir6), &h6, &err) == STAG_INTEROP_OK);
        assert(stag_bg_jit_wait(bg2, h6, 0u, &err) == STAG_BG_JIT_READY && err == NULL);
        assert(call_add_via_stub(session, mod, 1) == 61u);

        free(ir4);
        free(ir5);
        free(ir6);
        stag_bg_jit_destroy(bg2);
        stag_rt_destroy(rt);
        stag_interop_destroy(session);
        stag_vm_destroy(mod);
        stag_vm_destroy(unreg);
    }

    printf("[ok] test_q11_audit_regressions (two-phase shutdown, supersede pre-submit, recreate revision & name persistence)\n");
}

/* ============================================================================
 * Test 7: Real Stag-Language Mid-Execution Live Concurrent Tier-Up
 * ============================================================================ */

typedef struct {
    stag_interop_session_t *session;
    stag_bg_jit_t *bg;
    stag_vm_module_t *vm_mod;
    const char *ir_text;
    size_t ir_len;
    const char *prefix;
    int opt_level;
    bool threshold_mode;
    uint64_t hot_threshold;
    stag_bg_jit_handle_t handle;
    bool submitted;
    bool observed_ready;
    int64_t ready_iter;
    uint64_t calls_at_ready;
    uint64_t calls_before_poll_trigger;
    bool poll_triggered;
} real_stag_bg_ctx_t;

static real_stag_bg_ctx_t g_real_ctx;

/* Host extern called from Stag's hot tail-recursive loop on every iteration:
   - In submit mode: submits background -O2 compile on iter 1, never blocks
     while compiling (except fallback wait at iter 700 on slow runs so >= 300
     iterations are guaranteed to run in Tier-1 -O2).
   - In threshold mode: registers with hot_threshold=50 before entry, polls
     hot on every iteration, verifies stays PENDING_HOT below threshold and
     enqueues once sum(calls) >= 50!
   - Once READY is observed mid-loop, snapshots sum(slot->calls) so after the
     loop finishes we verify ZERO additional Tier-0 VM calls occurred! */
int64_t bg_step_hook(int64_t iter) {
    real_stag_bg_ctx_t *c = &g_real_ctx;
    char *err = NULL;

    if (!c->threshold_mode) {
        if (iter == 1 && !c->submitted) {
            stag_interop_status_t st = stag_bg_jit_submit(
                c->bg, c->vm_mod, 1u, c->opt_level, "real_bg_mod", c->prefix,
                c->ir_text, c->ir_len, &c->handle, &err);
            if (st != STAG_INTEROP_OK) {
                fprintf(stderr, "bg_step_hook submit failed: %s\n", err ? err : "(null)");
                free(err);
                abort();
            }
            c->submitted = true;
        }
    } else {
        if (!c->poll_triggered) {
            uint64_t cur_calls = sum_module_calls(c->session, c->vm_mod);
            uint32_t enq = stag_bg_jit_poll_hot(c->bg);
            if (cur_calls < c->hot_threshold) {
                assert(enq == 0u);
                assert(stag_bg_jit_status(c->bg, c->handle, NULL) == STAG_BG_JIT_PENDING_HOT);
            } else {
                assert(enq == 1u);
                c->calls_before_poll_trigger = cur_calls;
                c->poll_triggered = true;
            }
        }
    }

    if (c->handle != 0u && !c->observed_ready) {
        stag_bg_jit_status_t st = stag_bg_jit_status(c->bg, c->handle, &err);
        if (st == STAG_BG_JIT_FAILED) {
            fprintf(stderr, "bg_step_hook: background compile FAILED: %s\n", err ? err : "(null)");
            free(err);
            abort();
        }
        if (st == STAG_BG_JIT_READY) {
            c->observed_ready = true;
            c->ready_iter = iter;
            c->calls_at_ready = sum_module_calls(c->session, c->vm_mod);
        } else if (iter == 700 && (!c->threshold_mode || c->poll_triggered)) {
            /* Guarantee the final 300 iterations execute in Tier-1 even under slow sanitizers. */
            st = stag_bg_jit_wait(c->bg, c->handle, 0u, &err);
            if (st != STAG_BG_JIT_READY) {
                fprintf(stderr, "bg_step_hook: wait failed (st=%d): %s\n", (int)st, err ? err : "(null)");
                free(err);
                abort();
            }
            c->observed_ready = true;
            c->ready_iter = iter;
            c->calls_at_ready = sum_module_calls(c->session, c->vm_mod);
        }
    }
    return c->observed_ready ? 1 : 0;
}

static void run_real_stag_bg_test(const char *svm_path,
                                  const char *ll_path,
                                  const char *prefix,
                                  int opt_level,
                                  bool threshold_mode) {
    size_t svm_len = 0u, ll_len = 0u;
    uint8_t *svm = read_entire_file(svm_path, &svm_len);
    uint8_t *ll = read_entire_file(ll_path, &ll_len);

    char *err = NULL;
    stag_rt_t *rt = stag_rt_init();
    stag_orc_t *orc = stag_orc_create(opt_level, &err);
    assert(orc != NULL && err == NULL);

    void *hook_addr = NULL;
    int64_t (*hook_fn)(int64_t) = bg_step_hook;
    memcpy(&hook_addr, &hook_fn, sizeof hook_addr);
    assert(stag_orc_define_symbol(orc, "bg_step_hook", hook_addr, &err) == 0 && err == NULL);

    stag_interop_session_t *session = NULL;
    assert(stag_interop_create(rt, orc, &session, &err) == STAG_INTEROP_OK && err == NULL);
    stag_bg_jit_t *bg = stag_bg_jit_create(session, 2u, &err);
    assert(bg != NULL && err == NULL);

    stag_vm_module_t *vm_mod = NULL;
    assert(stag_vm_load(svm, svm_len, &vm_mod, &err) == STAG_VM_OK && err == NULL);
    assert(stag_vm_register_extern(vm_mod, "bg_step_hook", hook_addr) == STAG_VM_OK);
    assert(stag_interop_register_vm_module(session, vm_mod, NULL, &err) == STAG_INTEROP_OK && err == NULL);
    assert(stag_vm_init(vm_mod, rt) == STAG_VM_OK);

    memset(&g_real_ctx, 0, sizeof g_real_ctx);
    g_real_ctx.session = session;
    g_real_ctx.bg = bg;
    g_real_ctx.vm_mod = vm_mod;
    g_real_ctx.ir_text = (const char *)ll;
    g_real_ctx.ir_len = ll_len;
    g_real_ctx.prefix = prefix;
    g_real_ctx.opt_level = opt_level;
    g_real_ctx.threshold_mode = threshold_mode;
    g_real_ctx.hot_threshold = 50u;

    if (threshold_mode) {
        assert(stag_bg_jit_register_threshold(
                   bg, vm_mod, 1u, opt_level, g_real_ctx.hot_threshold,
                   "real_bg_thresh_mod", prefix, (const char *)ll, ll_len,
                   &g_real_ctx.handle, &err) == STAG_INTEROP_OK && err == NULL);
        assert(stag_bg_jit_status(bg, g_real_ctx.handle, NULL) == STAG_BG_JIT_PENDING_HOT);
    }

    int32_t exit_code = -1;
    assert(stag_vm_run_entry(vm_mod, NULL, &exit_code) == STAG_VM_OK);
    assert(exit_code == 0);

    /* Verify mid-loop transition actually happened and Tier-0 calls froze at READY! */
    assert(g_real_ctx.observed_ready);
    assert(g_real_ctx.calls_at_ready > 0u);
    if (threshold_mode) {
        assert(g_real_ctx.poll_triggered);
        assert(g_real_ctx.calls_before_poll_trigger >= g_real_ctx.hot_threshold);
    }
    uint64_t calls_at_end = sum_module_calls(session, vm_mod);
    if (calls_at_end != g_real_ctx.calls_at_ready) {
        fprintf(stderr,
                "FAIL: Tier-0 calls did not freeze after READY (at_ready=%" PRIu64
                ", at_end=%" PRIu64 ", ready_iter=%" PRId64 ")\n",
                g_real_ctx.calls_at_ready, calls_at_end, g_real_ctx.ready_iter);
        abort();
    }

    /* Strict lifetime teardown order: bg_jit -> rt -> interop -> vm -> orc */
    stag_bg_jit_destroy(bg);
    stag_rt_destroy(rt);
    stag_interop_destroy(session);
    stag_vm_destroy(vm_mod);
    stag_orc_destroy(orc);
    free(svm);
    free(ll);
}

static int64_t vm_only_step_hook(int64_t iter) {
    (void)iter;
    return 0;
}

static void run_real_stag_vm_only(const char *svm_path) {
    size_t svm_len = 0u;
    uint8_t *svm = read_entire_file(svm_path, &svm_len);
    char *err = NULL;
    stag_rt_t *rt = stag_rt_init();
    stag_vm_module_t *vm_mod = NULL;
    assert(stag_vm_load(svm, svm_len, &vm_mod, &err) == STAG_VM_OK && err == NULL);
    void *hook_addr = NULL;
    int64_t (*hook_fn)(int64_t) = vm_only_step_hook;
    memcpy(&hook_addr, &hook_fn, sizeof hook_addr);
    assert(stag_vm_register_extern(vm_mod, "bg_step_hook", hook_addr) == STAG_VM_OK);
    assert(stag_vm_init(vm_mod, rt) == STAG_VM_OK);
    int32_t exit_code = -1;
    assert(stag_vm_run_entry(vm_mod, NULL, &exit_code) == STAG_VM_OK);
    assert(exit_code == 0);
    stag_rt_destroy(rt);
    stag_vm_destroy(vm_mod);
    free(svm);
}

int main(int argc, char **argv) {
    if (argc == 3 && strcmp(argv[1], "--vm-only") == 0) {
        run_real_stag_vm_only(argv[2]);
        return 0;
    }
    if (argc >= 2 && (strcmp(argv[1], "--real-stag") == 0 ||
                      strcmp(argv[1], "--real-stag-threshold") == 0)) {
        if (argc != 6) {
            fprintf(stderr, "usage: %s %s <opt_level> <svm> <ll> <prefix>\n", argv[0], argv[1]);
            return 2;
        }
        bool threshold_mode = (strcmp(argv[1], "--real-stag-threshold") == 0);
        int opt_level = atoi(argv[2]);
        run_real_stag_bg_test(argv[3], argv[4], argv[5], opt_level, threshold_mode);
        return 0;
    }

    test_lifecycle_and_preconditions();
    test_threshold_tier_up();
    test_stale_revision_and_supersede();
    test_failure_isolation_and_recovery();
    test_multiworker_and_bridge_stress();
    test_shutdown_under_load();
    test_q11_audit_regressions();
    printf("All stag_bg_jit unit & stress tests passed!\n");
    return 0;
}

