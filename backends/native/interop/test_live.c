/* Unit tests for libstag_orc.{so,dylib} + stag_live.c (Milestone I5 + audit fixes):
   - Single-instance stag_rt_t verified across shared libstag_orc boundary
   - Scoped per-rt output sink hook & restoration on exception unwind
   - Host root table GC rooting under STAG_GC_DEBUG=1
   - Reentrant stag_live_load_expr from inside VM output callback returns BUSY (-2)
     without dangling pointers or ASan UAF on subsequent evals/teardown (HIGH #4)
   - Two threads with independent stag_rt_t live sessions where thread 2 destroys
     its rt while thread 1 continues executing cleanly (HIGH #5)
   - Host output callback raising a Stag exception caught by a guest `try` handler
     followed by another guest `print_string`, verifying output sink stays intact,
     AND nested evaluation on two instances preserving outer fuel & status (HIGH #6)
   - Reserved extern symbols ("stag_live_*", "stag_bg_jit_*", "__stag_live_host_slot")
     rejected by stag_vm_load (MEDIUM #9) */
#ifndef _WIN32
#define _GNU_SOURCE
#endif
#include "host.h"
#include "stag_live.h"
#include "stag_bg_jit.h"
#include "stag_interop.h"
#include "stag_vm.h"
#include "stag_rt.h"
#include "stag_rt_symbols.h"
#include "stag_sync.h"
#include "stag_vm_format.h"

#include <assert.h>
#ifndef _WIN32
#include <signal.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ============================================================================
 * Minimal STAGVM01 bytecode builder helpers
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
        b->data = (uint8_t *)realloc(b->data, nc);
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
    if (n > 0) memcpy(b->data + b->len, p, n);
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

/* VM statics contain raw bytes. The loader builds the string header. */
static void put_string(buf_t *b, const char *text) {
    size_t len = strlen(text);
    put_u8(b, 0);
    put_u32(b, (uint32_t)len);
    put_bytes(b, text, len);
}

/* Build a minimal VM module with 1 global (result slot: 8 bytes, 0 ptrs) that
   prints `msg` via RT_PRINT_STRING and returns. */
static buf_t build_print_module(const char *msg) {
    buf_t b = {0};
    put_header(&b, 0, 0, 0);
    put_u32(&b, 0); /* array descs */
    /* 1 static bytes block */
    put_u32(&b, 1);
    put_string(&b, msg);
    /* 1 global: 8 bytes, 0 ptrs */
    put_u32(&b, 1);
    put_u32(&b, 8);
    put_u32(&b, 0);
    put_u32(&b, 0); /* exns */
    put_u32(&b, 0); /* externs */
    /* 1 fn: void () { r0 = static[0]; RT_PRINT_STRING(r0); ret } */
    put_u32(&b, 1);
    put_u32(&b, 1); /* nregs = 1 */
    put_u16(&b, 0); /* nparams */
    put_u8(&b, TY_VOID);
    put_u8(&b, 0);
    put_u32(&b, VM_NO_SHADOW_DESC);
    put_u32(&b, 0); /* rooted */
    put_u32(&b, 0); /* stack slots */
    put_u32(&b, 0); /* exn slots */
    put_u32(&b, 0); /* const pool */
    /* arg pool: 1 entry -> reg 0, TY_PTR_GC */
    put_u32(&b, 1);
    put_u32(&b, 0);
    put_u8(&b, TY_PTR_GC);
    put_u32(&b, 0); /* switch tables */
    put_u32(&b, 3); /* 3 instrs */
    put_instr(&b, OP_STATIC_ADDR, 0, 0, 0, 0, 0);
    put_instr(&b, OP_RUNTIME_CALL, RT_PRINT_STRING, 1, 0, 0, 0);
    put_instr(&b, OP_RET, 0, 0, 0, 0, 0);
    return b;
}

/* Build a VM module that does:
     try print_string "first" with _ -> print_string "caught";
     print_string "after"
   so we can verify that if the host output callback raises on "first", the
   output sink is properly restored before entering the guest's catch handler
   so BOTH "caught" and "after" flow into the sink! */
static buf_t build_try_print_module(bool rethrow) {
    const char *s0 = "first";
    const char *s1 = "caught";
    const char *s2 = "after";
    buf_t b = {0};
    put_header(&b, 0, 0, 0);
    put_u32(&b, 0); /* array descs */
    /* 3 static string blocks */
    put_u32(&b, 3);
    const char *strs[3] = {s0, s1, s2};
    for (int i = 0; i < 3; ++i) {
        put_string(&b, strs[i]);
    }
    /* 1 global: 8 bytes */
    put_u32(&b, 1);
    put_u32(&b, 8);
    put_u32(&b, 0);
    put_u32(&b, 0); /* exns */
    put_u32(&b, 0); /* externs */
    /* 1 fn with 1 exn slot:
       regs: r0=s0, r1=setjmp_rc, r2=caught_exn, r3=s1, r4=s2 */
    put_u32(&b, 1);
    put_u32(&b, 5); /* nregs */
    put_u16(&b, 0); /* nparams */
    put_u8(&b, TY_VOID);
    put_u8(&b, 0);
    put_u32(&b, VM_NO_SHADOW_DESC);
    put_u32(&b, 0); /* rooted */
    put_u32(&b, 0); /* stack slots */
    put_u32(&b, 1); /* 1 exn slot */
    put_u32(&b, 0); /* const pool */
    /* arg pool: [0]=r0, [1]=r3, [2]=r4 */
    put_u32(&b, 3);
    put_u32(&b, 0); put_u32(&b, 3); put_u32(&b, 4);
    put_u8(&b, TY_PTR_GC); put_u8(&b, TY_PTR_GC); put_u8(&b, TY_PTR_GC);
    put_u32(&b, 0); /* switch tables */
    put_u32(&b, 19); /* two sequential guest handlers */
    /* 0  */ put_instr(&b, OP_EXN_PUSH, 0, 0, 0, 0, 0);
    /* 1  */ put_instr(&b, OP_EXN_SETJMP, 0, 0, 1, 0, 0);
    /* 2  */ put_instr(&b, OP_BR, 0, 0, 1, 7, 3);
    /* 3  */ put_instr(&b, OP_STATIC_ADDR, 0, 0, 0, 0, 0);
    /* 4  */ put_instr(&b, OP_RUNTIME_CALL, RT_PRINT_STRING, 1, 0, 0, 0);
    /* 5  */ put_instr(&b, OP_EXN_POP, 0, 0, 0, 0, 0);
    /* 6  */ put_instr(&b, OP_JMP, 0, 0, 0, 16, 0);
    /* 7  */ put_instr(&b, OP_TAKE_PENDING_EXN, 0, 0, 2, 0, 0);
    /* 8  */ put_instr(&b, OP_EXN_PUSH, 0, 0, 0, 0, 0);
    /* 9  */ put_instr(&b, OP_EXN_SETJMP, 0, 0, 1, 0, 0);
    /* 10 */ put_instr(&b, OP_BR, 0, 0, 1, 15, 11);
    /* 11 */ put_instr(&b, OP_STATIC_ADDR, 0, 0, 3, 1, 0);
    /* 12 */ put_instr(&b, OP_RUNTIME_CALL, RT_PRINT_STRING, 1, 0, 1, 0);
    /* 13 */ put_instr(&b, OP_EXN_POP, 0, 0, 0, 0, 0);
    /* 14 */ put_instr(&b, OP_JMP, 0, 0, 0, 16, 0);
    /* 15 */ put_instr(&b, OP_TAKE_PENDING_EXN, 0, 0, 3, 0, 0);
    /* 16 */ put_instr(&b, OP_STATIC_ADDR, 0, 0, 4, 2, 0);
    /* 17 */ put_instr(&b, OP_RUNTIME_CALL, RT_PRINT_STRING, 1, 0, 2, 0);
    if (rethrow) put_instr(&b, OP_RAISE, 0, 0, 0, 2, 0);
    else put_instr(&b, OP_RET, 0, 0, 0, 0, 0);
    return b;
}

/* Build a VM module with a loop of `iters` steps after printing "start", so we
   can test that a nested eval on a second instance inside the output callback
   does NOT clobber the outer instance's fuel budget! */
static buf_t build_print_then_loop_module(uint64_t iters) {
    const char *s0 = "start";
    buf_t b = {0};
    put_header(&b, 0, 0, 0);
    put_u32(&b, 0);
    put_u32(&b, 1);
    put_string(&b, s0);
    put_u32(&b, 1);
    put_u32(&b, 8);
    put_u32(&b, 0);
    put_u32(&b, 0);
    put_u32(&b, 0);
    /* fn 0: print "start"; i = iters; while i > 0 { i = i - 1; } ret */
    put_u32(&b, 1);
    put_u32(&b, 5); /* r0=str, r1=i, r2=0, r3=1, r4=cmp */
    put_u16(&b, 0);
    put_u8(&b, TY_VOID);
    put_u8(&b, 0);
    put_u32(&b, VM_NO_SHADOW_DESC);
    put_u32(&b, 0);
    put_u32(&b, 0);
    put_u32(&b, 0);
    put_u32(&b, 3);
    put_u64(&b, iters);
    put_u64(&b, 0u);
    put_u64(&b, 1u);
    put_u32(&b, 1);
    put_u32(&b, 0); put_u8(&b, TY_PTR_GC);
    put_u32(&b, 0);
    put_u32(&b, 10);
    /* 0 */ put_instr(&b, OP_STATIC_ADDR, 0, 0, 0, 0, 0);
    /* 1 */ put_instr(&b, OP_RUNTIME_CALL, RT_PRINT_STRING, 1, 0, 0, 0);
    /* 2 */ put_instr(&b, OP_CONST64, 0, 0, 1, 0, 0); /* r1 = iters */
    /* 3 */ put_instr(&b, OP_CONST64, 0, 0, 2, 1, 0); /* r2 = 0 */
    /* 4 */ put_instr(&b, OP_CONST64, 0, 0, 3, 2, 0); /* r3 = 1 */
    /* 5 */ put_instr(&b, OP_ICMP, 4 /*Sgt*/, 8, 4, 1, 2);
    /* 6 */ put_instr(&b, OP_BR, 0, 0, 4, 7, 9);
    /* 7 */ put_instr(&b, OP_BINOP, 1 /*Sub*/, 8, 1, 1, 3);
    /* 8 */ put_instr(&b, OP_JMP, 0, 0, 0, 5, 0);
    /* 9 */ put_instr(&b, OP_RET, 0, 0, 0, 0, 0);
    return b;
}

/* Build a minimal VM module referencing a forbidden extern symbol name. */
static buf_t build_extern_module(const char *sym_name) {
    buf_t b = {0};
    put_header(&b, 0, 0, 0);
    put_u32(&b, 0);
    put_u32(&b, 0);
    put_u32(&b, 0);
    put_u32(&b, 0);
    put_u32(&b, 1); /* 1 extern */
    size_t nlen = strlen(sym_name);
    put_u32(&b, (uint32_t)nlen);
    put_bytes(&b, sym_name, nlen);
    put_u8(&b, 2); /* 2 params */
    put_u8(&b, ABI_PLAIN_PTR_GC);
    put_u8(&b, 0); /* flags */
    put_u8(&b, ABI_PLAIN_I64);
    put_u8(&b, ABI_PLAIN_I64);
    put_u32(&b, 1);
    put_u32(&b, 0); put_u16(&b, 0); put_u8(&b, TY_VOID); put_u8(&b, 0);
    put_u32(&b, VM_NO_SHADOW_DESC);
    put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 1);
    put_instr(&b, OP_RET, 0, 0, 0, 0, 0);
    return b;
}

/* ============================================================================
 * Basic tests
 * ============================================================================ */

typedef struct {
    char buf[256];
    size_t len;
} capture_t;

static void capture_cb(void *ctx, const unsigned char *data, size_t size) {
    capture_t *c = (capture_t *)ctx;
    if (c->len + size < sizeof(c->buf)) {
        memcpy(c->buf + c->len, data, size);
        c->len += size;
        c->buf[c->len] = '\0';
    }
}

static void test_output_sink_and_unwind(stag_rt_t *rt) {
    capture_t outer = {0}, inner = {0};
    stag_host_output_sink_t s1 = {0}, s2 = {0};

    stag_host_push_output_sink(&s1, capture_cb, &outer);
    assert(stag_output(1, (const unsigned char *)"a", 1, 0) == 0);

    stag_host_output_sink_t *saved = stag_host_current_output_sink();
    stag_host_push_output_sink(&s2, capture_cb, &inner);
    assert(stag_output(1, (const unsigned char *)"b", 1, 1) == 0);

    stag_exn_frame_t f;
    stag_rt_exn_push(rt, &f);
    if (STAG_SETJMP(f.state.env) == 0) {
        stag_rt_raise(rt, stag_rt_gc_alloc(rt, stag_header_inline(1, 0)));
    } else {
        (void)stag_rt_take_exn(rt);
        stag_host_restore_output_sink(saved);
    }

    assert(stag_output(1, (const unsigned char *)"c", 1, 0) == 0);
    stag_host_pop_output_sink(&s1);
    assert(stag_host_current_output_sink() == NULL);

    assert(strcmp(outer.buf, "ac") == 0);
    assert(strcmp(inner.buf, "b\n") == 0);
    printf("PASS test_output_sink_and_unwind\n");
}

static void test_single_rt_across_shared_orc(stag_rt_t *rt) {
    size_t rt_count = 0;
    const stag_rt_symbol_t *rt_syms = stag_rt_exported_symbols(&rt_count);
    const stag_rt_symbol_t host_syms[] = {
        {"stag_input", (void (*)(void))stag_input},
        {"stag_output", (void (*)(void))stag_output},
        {"stag_write_file", (void (*)(void))stag_write_file},
    };
    char *err = NULL;
    stag_orc_t *orc = stag_orc_create_with_symbols(2, rt_syms, rt_count,
                                                   host_syms, 3, &err);
    assert(orc != NULL && err == NULL);

    const char *ir =
        "declare ptr @stag_rt_current()\n"
        "define ptr @check_rt() {\n"
        "  %r = call ptr @stag_rt_current()\n"
        "  ret ptr %r\n"
        "}\n";
    assert(stag_orc_load_ir(orc, "check_rt_mod", ir, strlen(ir), &err) == 0);
    typedef stag_rt_t *(*check_fn)(void);
    check_fn fn = (check_fn)(uintptr_t)stag_orc_lookup(orc, "check_rt_mod", "check_rt", &err);
    assert(fn != NULL);
    assert(fn() == rt);

    stag_orc_destroy(orc);
    printf("PASS test_single_rt_across_shared_orc\n");
}

static void test_host_table_gc_roots(stag_rt_t *rt) {
    int64_t tid = stag_live_host_table_create(2);
    assert(tid > 0);

    size_t mark = stag_rt_ffi_enter(rt);
    stag_str_t s = stag_str_new((const uint8_t *)"rooted-string", 13);
    assert(stag_live_host_table_set_ptr(tid, 0, s) == 0);
    assert(stag_live_host_table_set_word(tid, 1, UINT64_C(0xdeadbeefcafebabe)) == 0);
    stag_rt_ffi_leave(rt, mark);

    for (int i = 0; i < 5; ++i) {
        stag_rt_collect(rt);
        assert(stag_rt_gc_check_invariants(rt));
    }

    uint64_t got_ptr = stag_live_host_get_ptr(tid, 0);
    assert(got_ptr == s);
    assert(stag_str_len(got_ptr) == 13);
    assert(memcmp(stag_str_data(got_ptr), "rooted-string", 13) == 0);
    assert(stag_live_host_get_word(tid, 1) == UINT64_C(0xdeadbeefcafebabe));
    printf("PASS test_host_table_gc_roots\n");
}

/* ============================================================================
 * MEDIUM #9: Reserved extern symbols rejected by stag_vm_load
 * ============================================================================ */

static void test_reserved_live_externs_rejected(void) {
    const char *forbidden[] = {
        "stag_live_eval_box",
        "stag_live_host_get_ptr",
        "stag_bg_jit_submit",
        "native_embed_eval_box_ret",
        "__stag_live_host_slot",
    };
    for (size_t i = 0; i < sizeof forbidden / sizeof *forbidden; ++i) {
        buf_t b = build_extern_module(forbidden[i]);
        stag_vm_module_t *mod = NULL;
        char *err = NULL;
        stag_vm_status_t st = stag_vm_load(b.data, b.len, &mod, &err);
        assert(st != STAG_VM_OK && mod == NULL);
        free(err);
        free(b.data);
    }
    /* stag_vm_load_live accepts ONLY __stag_live_host_slot with exact ABI,
       still rejecting stag_live_* and stag_bg_jit_*! */
    {
        buf_t b = build_extern_module("stag_live_eval_box");
        stag_vm_module_t *mod = NULL;
        char *err = NULL;
        assert(stag_vm_load_live(b.data, b.len, &mod, &err) != STAG_VM_OK);
        free(err);
        free(b.data);
    }
    {
        buf_t b = build_extern_module("__stag_live_host_slot");
        stag_vm_module_t *mod = NULL;
        char *err = NULL;
        assert(stag_vm_load_live(b.data, b.len, &mod, &err) == STAG_VM_OK && mod != NULL);
        assert(stag_vm_register_extern(mod, "__stag_live_host_slot",
                                       (void *)(uintptr_t)&stag_live_host_get_ptr) != STAG_VM_OK);
        assert(stag_vm_register_internal_extern(mod, "__stag_live_host_slot",
                                                (void *)(uintptr_t)&stag_live_host_get_ptr) == STAG_VM_OK);
        stag_vm_destroy(mod);
        free(b.data);
    }
    printf("PASS test_reserved_live_externs_rejected\n");
}

/* ============================================================================
 * HIGH #4: Reentrant stag_live_load_expr from VM output callback -> BUSY (-2)
 * ============================================================================ */

typedef struct {
    int64_t inst_id;
    const uint8_t *vm_bytes;
    size_t vm_len;
    int64_t reentrant_rc;
    bool called;
} reentrant_ctx_t;

static void reentrant_output_cb(void *ctx_raw, const unsigned char *data, size_t size) {
    (void)data;
    (void)size;
    reentrant_ctx_t *ctx = (reentrant_ctx_t *)ctx_raw;
    ctx->called = true;
    stag_str_t empty = (stag_str_t)(uintptr_t)stag_rt_empty_bytes();
    stag_str_t vms = stag_rt_str_new(stag_rt_current(), ctx->vm_bytes, ctx->vm_len);
    stag_str_t err = empty;
    ctx->reentrant_rc = stag_live_load_expr(ctx->inst_id, vms, empty, empty, 0, empty, &err);
}

static void test_global_copy(stag_rt_t *rt) {
    buf_t b = {0};
    put_header(&b, 0, 0, 0);
    put_u32(&b, 0); put_u32(&b, 0); /* no arrays or statics */
    put_u32(&b, 3); /* result, value and initialisation flag */
    for (int i = 0; i < 3; i++) { put_u32(&b, 8); put_u32(&b, 0); }
    put_u32(&b, 0); put_u32(&b, 0); /* no exceptions or externs */
    put_u32(&b, 1); put_u32(&b, 2); /* one function, two registers */
    put_u16(&b, 0); put_u8(&b, TY_VOID); put_u8(&b, 0);
    put_u32(&b, VM_NO_SHADOW_DESC);
    for (int i = 0; i < 6; i++) put_u32(&b, 0); /* slots and pools */
    put_u32(&b, 4);
    put_instr(&b, OP_GLOBAL_ADDR, 0, 0, 0, 2, 0);
    put_instr(&b, OP_CONST32, 8, 0, 1, 2, 0);
    put_instr(&b, OP_STORE, 8, 0, 1, 0, 0);
    put_instr(&b, OP_RET, 0, 0, 0, 0, 0);

    buf_t desc = {0};
    put_u32(&desc, 1); put_u32(&desc, 1); put_u8(&desc, 'a');
    put_u32(&desc, 1); put_u32(&desc, 2);
    int64_t old = stag_live_instance_create(STAG_LIVE_ENGINE_VM, 0, 0, 0, 0);
    int64_t next = stag_live_instance_create_revised(old, 0);
    assert(old > 0 && next > 0);
    stag_str_t empty = (stag_str_t)(uintptr_t)stag_rt_empty_bytes(), err = empty;
    size_t mark = stag_rt_ffi_enter(rt);
    stag_str_t bytes = stag_str_new(b.data, b.len);
    stag_str_t globals = stag_str_new(desc.data, desc.len);
    int64_t expr = stag_live_load_expr(old, bytes, empty, empty, 0, globals, &err);
    assert(expr > 0);
    uint64_t box;
    assert(stag_live_eval_box(expr, 10000, &box, &err) == STAG_LIVE_EVAL_OK);
    stag_str_t a = stag_str_new((const uint8_t *)"a", 1);
    stag_str_t bkey = stag_str_new((const uint8_t *)"b", 1);
    assert(stag_live_instance_global_state(old, a) == 2);
    assert(stag_live_instance_copy_shared_global(old, a, old, bkey) == -1);
    assert(stag_live_instance_global_state(old, bkey) == 0);
    assert(stag_live_instance_copy_shared_global(old, a, next, bkey) == 0);
    assert(stag_live_instance_global_state(next, bkey) == 2);
    stag_rt_ffi_leave(rt, mark);
    free(b.data);
    free(desc.data);
    puts("PASS test_global_copy");
}

static void test_reentrant_load_rejected_cleanly(stag_rt_t *rt) {
    int64_t inst = stag_live_instance_create(STAG_LIVE_ENGINE_VM, 0, 0, 0, 0u);
    assert(inst > 0);

    buf_t m1 = build_print_module("hello");
    stag_str_t empty = (stag_str_t)(uintptr_t)stag_rt_empty_bytes();
    stag_str_t vms1 = stag_rt_str_new(rt, m1.data, m1.len);
    stag_str_t err = empty;
    int64_t e1 = stag_live_load_expr(inst, vms1, empty, empty, 0, empty, &err);
    assert(e1 > 0);

    reentrant_ctx_t rctx = {
        .inst_id = inst,
        .vm_bytes = m1.data,
        .vm_len = m1.len,
        .reentrant_rc = 0,
        .called = false,
    };
    stag_host_output_sink_t sink = {0};
    stag_host_push_output_sink(&sink, reentrant_output_cb, &rctx);

    uint64_t box_out = 0;
    int64_t st = stag_live_eval_box(e1, 10000, &box_out, &err);
    stag_host_pop_output_sink(&sink);

    assert(st == STAG_LIVE_EVAL_OK);
    assert(rctx.called);
    /* Must have been cleanly rejected as BUSY (-2) BEFORE mutating session! */
    assert(rctx.reentrant_rc == -2);
    assert(stag_live_instance_copy_shared_global(inst, empty, inst, empty) == -1);

    /* Subsequent load & eval must work cleanly with zero dangling pointers. */
    vms1 = stag_rt_str_new(rt, m1.data, m1.len);
    int64_t e2 = stag_live_load_expr(inst, vms1, empty, empty, 0, empty, &err);
    assert(e2 > 0);
    capture_t cap = {0};
    stag_host_output_sink_t sink2 = {0};
    stag_host_push_output_sink(&sink2, capture_cb, &cap);
    assert(stag_live_eval_box(e2, 10000, &box_out, &err) == STAG_LIVE_EVAL_OK);
    stag_host_pop_output_sink(&sink2);
    assert(strcmp(cap.buf, "hello") == 0);

    free(m1.data);
    printf("PASS test_reentrant_load_rejected_cleanly\n");
}

/* ============================================================================
 * HIGH #6: (a) Host callback raising exn caught by guest `try` keeps sink intact
 *          (b) Nested evaluation preserves outer fuel and status
 * ============================================================================ */

static stag_rt_t *g_throw_cb_rt = NULL;
static char g_throw_cap[256];
static size_t g_throw_cap_len = 0;
static int g_throw_calls = 0;
static void *g_thrown;

/* Compiled tailcc-free C host closure? We test via ORC-compiled tailcc closure
   so live_output_sink_fn invokes a REAL Stag closure box! */
static void c_host_output_impl(uint64_t str_word) {
    size_t len = stag_str_len(str_word);
    const uint8_t *data = stag_str_data(str_word);
    if (g_throw_cap_len + len < sizeof(g_throw_cap)) {
        memcpy(g_throw_cap + g_throw_cap_len, data, len);
        g_throw_cap_len += len;
        g_throw_cap[g_throw_cap_len] = '\0';
    }
    g_throw_calls++;
    if (g_throw_calls <= 2) {
        /* Both are caught. The guest can still rethrow the first. */
        stag_rt_t *rt = g_throw_cb_rt;
        void *exn = stag_rt_gc_alloc(rt, stag_header_inline(2, 0));
        if (g_throw_calls == 1) g_thrown = exn;
        *(uint64_t *)exn = STAG_FAILURE;
        stag_rt_raise(rt, exn);
    }
    stag_rt_collect(g_throw_cb_rt);
}

static int64_t g_nested_inner_expr = 0;
static int64_t g_nested_inner_st = -1;

static void c_nested_eval_cb(uint64_t str_word) {
    (void)str_word;
    uint64_t inner_box = 0;
    stag_str_t err = (stag_str_t)(uintptr_t)stag_rt_empty_bytes();
    /* Run inner expression with tiny fuel (1000), finishing OK. */
    g_nested_inner_st = stag_live_eval_box(g_nested_inner_expr, 1000, &inner_box, &err);
}

static uint64_t make_orc_closure_box(stag_rt_t *rt, stag_orc_t *orc,
                                     const char *mod_name, const char *c_sym,
                                     void *c_fn) {
    char *err = NULL;
    assert(stag_orc_define_symbol(orc, c_sym, c_fn, &err) == 0);
    char ir[512];
    snprintf(ir, sizeof ir,
             "declare void @%s(i64)\n"
             "define tailcc void @cb_wrapper(ptr %%rt, ptr addrspace(1) %%env, ptr addrspace(1) %%s) {\n"
             "  %%w = ptrtoint ptr addrspace(1) %%s to i64\n"
             "  call void @%s(i64 %%w)\n"
             "  ret void\n"
             "}\n",
             c_sym, c_sym);
    assert(stag_orc_load_ir(orc, mod_name, ir, strlen(ir), &err) == 0);
    void *fn_ptr = stag_orc_lookup(orc, mod_name, "cb_wrapper", &err);
    assert(fn_ptr != NULL);

    /* Closure block: 1 word holding code pointer (untraced) */
    void *closure = stag_rt_gc_alloc(rt, stag_header_inline(1, 0));
    *(void **)closure = fn_ptr;
    stag_rt_register_roots(rt, &closure, 1u);
    /* Box[closure]: 1 traced pointer word */
    void *box = stag_rt_gc_alloc(rt, stag_header_inline(1, 1));
    *(void **)box = closure;
    stag_rt_unregister_roots(rt, &closure);
    return (uint64_t)(uintptr_t)box;
}

static void test_host_exn_caught_by_guest_and_nested_fuel(stag_rt_t *rt) {
    char *err = NULL;
    size_t rt_count = 0;
    const stag_rt_symbol_t *rt_syms = stag_rt_exported_symbols(&rt_count);
    const stag_rt_symbol_t host_syms[] = {
        {"stag_input", (void (*)(void))stag_input},
        {"stag_output", (void (*)(void))stag_output},
        {"stag_write_file", (void (*)(void))stag_write_file},
    };
    stag_orc_t *helper_orc = stag_orc_create_with_symbols(2, rt_syms, rt_count,
                                                          host_syms, 3, &err);
    assert(helper_orc != NULL);

    /* (a) Host output callback throws on "first"; guest try catches it and prints
           "caught" then "after". Sink MUST remain intact for both! */
    g_throw_cb_rt = rt;
    g_throw_cap[0] = '\0';
    g_throw_cap_len = 0;
    g_throw_calls = 0;

    uint64_t cb_box = make_orc_closure_box(rt, helper_orc, "throw_cb_mod",
                                           "test_c_host_output_impl",
                                           (void *)(uintptr_t)&c_host_output_impl);
    int64_t inst = stag_live_instance_create(STAG_LIVE_ENGINE_VM, 0, 0, 0, cb_box);
    assert(inst > 0);

    buf_t m_try = build_try_print_module(false);
    stag_str_t empty = (stag_str_t)(uintptr_t)stag_rt_empty_bytes();
    stag_str_t vms = stag_rt_str_new(rt, m_try.data, m_try.len);
    stag_str_t eval_err = empty;
    int64_t expr_try = stag_live_load_expr(inst, vms, empty, empty, 0, empty, &eval_err);
    if (expr_try <= 0) fprintf(stderr, "load try: %.*s\n", (int)stag_str_len(eval_err), stag_str_data(eval_err));
    assert(expr_try > 0);

    uint64_t box_out = 0;
    int64_t st = stag_live_eval_box(expr_try, 10000, &box_out, &eval_err);
    assert(st == STAG_LIVE_EVAL_OK);
    assert(g_throw_calls == 3);
    assert(strcmp(g_throw_cap, "firstcaughtafter") == 0);
    free(m_try.data);

    /* The successful prints after the catch must not overwrite the pending
       host exception, even if they trigger a collection. */
    g_throw_calls = 0;
    g_throw_cap_len = 0;
    buf_t again = build_try_print_module(true);
    vms = stag_rt_str_new(rt, again.data, again.len);
    free(again.data);
    int64_t rethrow = stag_live_load_expr(inst, vms, empty, empty, 0, empty, &eval_err);
    assert(rethrow > 0);
    stag_exn_frame_t handler;
    stag_rt_exn_push(rt, &handler);
    if (STAG_SETJMP(handler.state.env) == 0) {
        (void)stag_live_eval_box(rethrow, 10000, &box_out, &eval_err);
        assert(0 && "expected the original host exception");
    } else {
        assert(stag_rt_take_exn(rt) == g_thrown);
    }
    assert(strcmp(g_throw_cap, "firstcaughtafter") == 0);

    /* (b) Nested eval on inst2 inside inst1's output callback preserves inst1's
           tight fuel budget (50): outer loop of 5000 iterations MUST STILL
           exhaust fuel after inner eval finishes! */
    int64_t inst_inner = stag_live_instance_create(STAG_LIVE_ENGINE_VM, 0, 0, 0, 0u);
    assert(inst_inner > 0);
    buf_t m_inner = build_print_module("inner");
    stag_str_t vms_in = stag_rt_str_new(rt, m_inner.data, m_inner.len);
    g_nested_inner_expr = stag_live_load_expr(inst_inner, vms_in, empty, empty, 0, empty, &eval_err);
    assert(g_nested_inner_expr > 0);
    g_nested_inner_st = -1;

    uint64_t nested_cb_box = make_orc_closure_box(rt, helper_orc, "nested_cb_mod",
                                                  "test_c_nested_eval_cb",
                                                  (void *)(uintptr_t)&c_nested_eval_cb);
    int64_t inst_outer = stag_live_instance_create(STAG_LIVE_ENGINE_VM, 0, 0, 0, nested_cb_box);
    assert(inst_outer > 0);
    buf_t m_outer = build_print_then_loop_module(5000);
    stag_str_t vms_out = stag_rt_str_new(rt, m_outer.data, m_outer.len);
    int64_t expr_outer = stag_live_load_expr(inst_outer, vms_out, empty, empty, 0, empty, &eval_err);
    assert(expr_outer > 0);

    /* Outer fuel = 50; after printing "start" (which triggers inner eval with
       fuel=1000 that returns OK), outer MUST still have its stacked fuel=50
       and hit OUT_OF_FUEL on the 5000-iteration loop! */
    int64_t outer_st = stag_live_eval_box(expr_outer, 50, &box_out, &eval_err);
    assert(g_nested_inner_st == STAG_LIVE_EVAL_OK);
    assert(outer_st == STAG_LIVE_EVAL_ERROR);
    const char expected[] = "Evaluation instruction limit exceeded";
    assert(stag_str_len(eval_err) == sizeof expected - 1);
    assert(memcmp(stag_str_data(eval_err), expected, sizeof expected - 1) == 0);

    free(m_inner.data);
    free(m_outer.data);
    stag_orc_destroy(helper_orc);
    printf("PASS test_host_exn_caught_by_guest_and_nested_fuel\n");
}

/* ============================================================================
 * HIGH #5: Two independent threads with separate stag_rt_t live sessions;
 *          thread 2 destroys its rt while thread 1 continues executing cleanly
 * ============================================================================ */

typedef struct {
    stag_mutex_t mu;
    stag_cond_t cv;
    bool t1_ready;
    bool t2_destroyed;
} two_thread_sync_t;

static void *thread2_fn(void *arg) {
    two_thread_sync_t *sync = (two_thread_sync_t *)arg;

    /* Wait until thread 1 has initialized its stag_rt_t & live session. */
    stag_mutex_lock(&sync->mu);
    while (!sync->t1_ready) stag_cond_wait(&sync->cv, &sync->mu);
    stag_mutex_unlock(&sync->mu);

    stag_rt_t *rt2 = stag_rt_init_v2();
    assert(rt2 != NULL);

    int64_t inst2 = stag_live_instance_create(STAG_LIVE_ENGINE_VM, 0, 0, 0, 0u);
    assert(inst2 > 0);
    buf_t m2 = build_print_module("from-t2");
    stag_str_t empty = (stag_str_t)(uintptr_t)stag_rt_empty_bytes();
    stag_str_t vms2 = stag_rt_str_new(rt2, m2.data, m2.len);
    stag_str_t err = empty;
    int64_t e2 = stag_live_load_expr(inst2, vms2, empty, empty, 0, empty, &err);
    assert(e2 > 0);

    capture_t cap2 = {0};
    stag_host_output_sink_t sink2 = {0};
    stag_host_push_output_sink(&sink2, capture_cb, &cap2);
    uint64_t box_out = 0;
    assert(stag_live_eval_box(e2, 10000, &box_out, &err) == STAG_LIVE_EVAL_OK);
    stag_host_pop_output_sink(&sink2);
    assert(strcmp(cap2.buf, "from-t2") == 0);
    free(m2.data);

    /* Destroy rt2 completely while thread 1 is still active! */
    stag_rt_destroy(rt2);

    stag_mutex_lock(&sync->mu);
    sync->t2_destroyed = true;
    stag_cond_signal(&sync->cv);
    stag_mutex_unlock(&sync->mu);
    return NULL;
}

static void test_two_threads_independent_rt_teardown(void) {
    two_thread_sync_t sync = {0};
    assert(stag_mutex_init(&sync.mu) == 0);
    assert(stag_cond_init(&sync.cv) == 0);
    stag_thread_t t2;
    assert(stag_thread_create(&t2, thread2_fn, &sync) == 0);

    stag_rt_t *rt1 = stag_rt_init_v2();
    assert(rt1 != NULL);

    int64_t inst1 = stag_live_instance_create(STAG_LIVE_ENGINE_VM, 0, 0, 0, 0u);
    assert(inst1 > 0);
    buf_t m1 = build_print_module("from-t1");
    stag_str_t empty = (stag_str_t)(uintptr_t)stag_rt_empty_bytes();
    stag_str_t vms1 = stag_rt_str_new(rt1, m1.data, m1.len);
    stag_str_t err = empty;
    int64_t e1 = stag_live_load_expr(inst1, vms1, empty, empty, 0, empty, &err);
    assert(e1 > 0);

    stag_mutex_lock(&sync.mu);
    sync.t1_ready = true;
    stag_cond_signal(&sync.cv);
    while (!sync.t2_destroyed) stag_cond_wait(&sync.cv, &sync.mu);
    stag_mutex_unlock(&sync.mu);

    assert(stag_thread_join(t2) == 0);

    /* Thread 2 has completely destroyed rt2 + its live engine.
       Thread 1's rt1, live engine, and output sink MUST still execute cleanly! */
    capture_t cap1 = {0};
    stag_host_output_sink_t sink1 = {0};
    stag_host_push_output_sink(&sink1, capture_cb, &cap1);
    uint64_t box_out = 0;
    assert(stag_live_eval_box(e1, 10000, &box_out, &err) == STAG_LIVE_EVAL_OK);
    stag_host_pop_output_sink(&sink1);
    assert(strcmp(cap1.buf, "from-t1") == 0);

    free(m1.data);
    stag_rt_destroy(rt1);
    stag_cond_destroy(&sync.cv);
    stag_mutex_destroy(&sync.mu);
    printf("PASS test_two_threads_independent_rt_teardown\n");
}

static void test_compiled_reentry_suspends_ffi_alloc(stag_rt_t *rt) {
    char *err = NULL;
    size_t rt_count = 0;
    const stag_rt_symbol_t *rt_syms = stag_rt_exported_symbols(&rt_count);
    const stag_rt_symbol_t host_syms[] = {
        {"stag_input", (void (*)(void))stag_input},
        {"stag_output", (void (*)(void))stag_output},
        {"stag_write_file", (void (*)(void))stag_write_file},
    };
    stag_orc_t *orc = stag_orc_create_with_symbols(0, rt_syms, rt_count,
                                                   host_syms, 3, &err);
    assert(orc != NULL);
    stag_interop_session_t *session = NULL;
    assert(stag_interop_create(rt, orc, &session, &err) == STAG_INTEROP_OK);
    assert(session != NULL);

    /* Compiled Stag function calling stag_str_new directly (as a misannotated
       [@@noalloc] C function would, with no stag_rt_ffi_enter). */
    const char *ir =
        "declare i64 @stag_str_new(ptr, i64)\n"
        "@s = private constant [2 x i8] c\"hi\"\n"
        "define tailcc i64 @guest_bad_noalloc(ptr %rt) {\n"
        "  %r = call i64 @stag_str_new(ptr @s, i64 2)\n"
        "  ret i64 %r\n"
        "}\n"
        "define tailcc i64 @guest_ok(ptr %rt) {\n"
        "  ret i64 42\n"
        "}\n";
    assert(stag_orc_load_ir(orc, "reentry_ffi_mod", ir, strlen(ir), &err) == 0);
    void *bad_fn = stag_orc_lookup(orc, "reentry_ffi_mod", "guest_bad_noalloc", &err);
    void *ok_fn = stag_orc_lookup(orc, "reentry_ffi_mod", "guest_ok", &err);
    assert(bad_fn != NULL && ok_fn != NULL);

    size_t outer = stag_rt_ffi_enter(rt);
    stag_str_t pin = stag_str_new((const uint8_t *)"outer-pin", 9);

    /* Normal compiled re-entry succeeds and restores outer ffi_alloc_allowed + pins. */
    uint64_t rv = 0;
    assert(stag_interop_call_native(session, ok_fn, 0u, NULL, NULL, TY_I64, &rv, &err) == STAG_INTEROP_OK);
    assert(rv == 42u);
    stag_str_t after = stag_str_new((const uint8_t *)"still-allowed", 13);
    assert(stag_str_len(after) == 13);
    stag_rt_collect(rt);
    assert(stag_str_len(pin) == 9 && !memcmp(stag_str_data(pin), "outer-pin", 9));

    /* Compiled re-entry calling stag_str_new without ffi_enter must SIGABRT,
       both through stag_interop_call_native and when calling a raw bridge
       obtained directly from stag_interop_get_bridge. */
    stag_interop_bridge_fn bridge = NULL;
    assert(stag_interop_get_bridge(session, 0u, NULL, TY_I64, &bridge, &err) == STAG_INTEROP_OK);
    assert(bridge != NULL);

    rv = 0;
    bridge(ok_fn, rt, NULL, &rv);
    assert(rv == 42u);
    stag_str_t after_direct = stag_str_new((const uint8_t *)"after-direct", 12);
    assert(stag_str_len(after_direct) == 12);
    stag_rt_collect(rt);
    assert(stag_str_len(pin) == 9 && !memcmp(stag_str_data(pin), "outer-pin", 9));

#ifndef _WIN32
    for (int direct = 0; direct < 2; ++direct) {
        fflush(stdout);
        pid_t pid = fork();
        assert(pid >= 0);
        if (pid == 0) {
            struct rlimit core = {0, 0};
            if (setrlimit(RLIMIT_CORE, &core)) _exit(2);
            if (direct) {
                bridge(bad_fn, rt, NULL, &rv);
            } else {
                (void)stag_interop_call_native(session, bad_fn, 0u, NULL, NULL, TY_I64, &rv, &err);
            }
            _exit(0);
        }
        int status = 0;
        assert(waitpid(pid, &status, 0) == pid);
        assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
    }
#else
    (void)bad_fn;
#endif

    stag_rt_ffi_leave(rt, outer);
    stag_interop_destroy(session);
    stag_orc_destroy(orc);
    printf("PASS test_compiled_reentry_suspends_ffi_alloc\n");
}

int main(void) {
    test_reserved_live_externs_rejected();

    {
        stag_rt_t *rt = stag_rt_init_v2();
        assert(rt != NULL);

        test_output_sink_and_unwind(rt);
        test_single_rt_across_shared_orc(rt);
        test_host_table_gc_roots(rt);
        test_global_copy(rt);
        test_reentrant_load_rejected_cleanly(rt);
        test_host_exn_caught_by_guest_and_nested_fuel(rt);
        test_compiled_reentry_suspends_ffi_alloc(rt);

        stag_rt_destroy(rt);
    }

    test_two_threads_independent_rt_teardown();
    printf("ALL test_live PASSED\n");
    return 0;
}
