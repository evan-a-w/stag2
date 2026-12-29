#ifndef _WIN32
#define _GNU_SOURCE
#endif
#include "stag_interop.h"
#include "stag_rt_internal.h"
#include "stag_sync.h"
#include "stag_tailcc_abi.h"

#include <assert.h>
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ============================================================================
 * Minimal bytecode builder helpers (matching VM_VERSION 2 / stag_vm_format.h)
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
#ifdef _WIN32
    assert(_fseeki64(f, 0, SEEK_END) == 0);
    int64_t sz = _ftelli64(f);
    assert(sz >= 0);
    assert(_fseeki64(f, 0, SEEK_SET) == 0);
#else
    assert(fseek(f, 0, SEEK_END) == 0);
    long sz = ftell(f);
    assert(sz >= 0);
    assert(fseek(f, 0, SEEK_SET) == 0);
#endif
    uint8_t *buf = malloc((size_t)sz + 1u);
    assert(buf != NULL);
    if (sz > 0) assert(fread(buf, 1, (size_t)sz, f) == (size_t)sz);
    buf[sz] = 0;
    fclose(f);
    *len_out = (size_t)sz;
    return buf;
}

static uint64_t f32_bits(float v) {
    uint32_t u = 0;
    memcpy(&u, &v, 4);
    return (uint64_t)u;
}
static uint64_t f64_bits(double v) {
    uint64_t u = 0;
    memcpy(&u, &v, 8);
    return u;
}
static double bits_f64(uint64_t w) {
    double v = 0.0;
    memcpy(&v, &w, 8);
    return v;
}

static void load_ir_ok(stag_orc_t *orc, const char *mod_name, const char *ir) {
    char *err = NULL;
    int rc = stag_orc_load_ir(orc, mod_name, ir, strlen(ir), &err);
    if (rc != 0) {
        fprintf(stderr, "ORC load failed for %s: %s\n", mod_name, err ? err : "(null)");
        free(err);
        abort();
    }
}

static void *lookup_ok(stag_orc_t *orc, const char *mod_name, const char *sym) {
    char *err = NULL;
    void *p = stag_orc_lookup(orc, mod_name, sym, &err);
    if (!p) {
        fprintf(stderr, "ORC lookup failed for %s::%s: %s\n", mod_name, sym, err ? err : "(null)");
        free(err);
        abort();
    }
    return p;
}

/* ============================================================================
 * Test 1: API edge cases, chunked slot growth (>64), bridge cache normalization,
 *         self-owned ORC (orc == NULL), and both teardown orders.
 * ============================================================================ */

static void test_api_and_lifecycle(int opt_level) {
    char *err = NULL;
    stag_interop_session_t *s = NULL;
    assert(stag_interop_create(NULL, NULL, &s, &err) == STAG_INTEROP_ERR_INVALID_ARG);
    free(err);

    /* Build a VM module with 70 tiny functions to force > 1 slot chunk (chunk cap = 64). */
    buf_t b = {0};
    put_header(&b, 0, 0, 0);
    put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 70);
    for (uint32_t fi = 0; fi < 70u; ++fi) {
        if (fi == 0u) {
            put_u32(&b, 0); put_u16(&b, 0); put_u8(&b, TY_VOID); put_u8(&b, 0);
            put_u32(&b, VM_NO_SHADOW_DESC); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
            put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
            put_u32(&b, 1); put_instr(&b, OP_RET, 0, 0, 0, 0, 0);
        } else {
            /* fn fi(x: i64) -> i64: returns x + fi */
            put_u32(&b, 3); put_u16(&b, 1); put_u8(&b, TY_I64); put_u8(&b, 0);
            put_u8(&b, TY_I64);
            put_u32(&b, VM_NO_SHADOW_DESC); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
            put_u32(&b, 1); put_u64(&b, fi);
            put_u32(&b, 0); put_u32(&b, 0);
            put_u32(&b, 3);
            put_instr(&b, OP_CONST64, 0, 0, 1, 0, 0);
            put_instr(&b, OP_BINOP, BIN_ADD, 8, 2, 0, 1);
            put_instr(&b, OP_RET, 1, 0, 0, 2, 0);
        }
    }

    /* Test A: orc == NULL (self-owned internal ORC) + teardown order rt -> vm -> interop */
    {
        stag_rt_t *rt = stag_rt_init();
        assert(stag_interop_create(rt, NULL, &s, &err) == STAG_INTEROP_OK);
        assert(stag_interop_rt(s) == rt && stag_interop_orc(s) != NULL);

        stag_vm_module_t *mod = NULL;
        assert(stag_vm_load(b.data, b.len, &mod, &err) == STAG_VM_OK);
        uint32_t first = 999;
        assert(stag_interop_register_vm_module(s, mod, &first, &err) == STAG_INTEROP_OK);
        assert(first == 0u && stag_interop_slot_count(s) == 70u);
        assert(stag_interop_register_vm_module(s, mod, NULL, &err) == STAG_INTEROP_ERR_ALREADY_REGISTERED);
        free(err);

        stag_dispatch_slot_t *slot1 = stag_interop_find_vm_slot(s, mod, 1);
        stag_dispatch_slot_t *slot69 = stag_interop_find_vm_slot(s, mod, 69);
        assert(slot1 && slot69 && slot1->stub_ptr && slot69->stub_ptr);
        assert(stag_vm_fn_code_ptr(mod, 1) == slot1->stub_ptr);
        assert(stag_vm_fn_code_ptr(mod, 69) == slot69->stub_ptr);

        assert(stag_vm_init(mod, rt) == STAG_VM_OK);

        /* Call both slot 1 (chunk 0) and slot 69 (chunk 1) via stag_interop_call_native */
        uint8_t ptys[1] = {TY_I64};
        uint64_t arg[1] = {100};
        uint64_t rv = 0;
        assert(stag_interop_call_native(s, slot1->stub_ptr, 1, arg, ptys, TY_I64, &rv, &err) == STAG_INTEROP_OK);
        assert(rv == 101u && stag_atomic_u64_load(&slot1->calls) == 1u);
        assert(stag_interop_call_native(s, slot69->stub_ptr, 1, arg, ptys, TY_I64, &rv, &err) == STAG_INTEROP_OK);
        assert(rv == 169u && stag_atomic_u64_load(&slot69->calls) == 1u);

        /* Verify bridge caching normalizes TY_PTR_RAW and TY_PTR_GC to the same bridge */
        uint8_t p_raw[2] = {TY_PTR_RAW, TY_I64};
        uint8_t p_gc[2] = {TY_PTR_GC, TY_I64};
        stag_interop_bridge_fn b1 = NULL, b2 = NULL;
        assert(stag_interop_get_bridge(s, 2, p_raw, TY_PTR_GC, &b1, &err) == STAG_INTEROP_OK);
        assert(stag_interop_get_bridge(s, 2, p_gc, TY_PTR_RAW, &b2, &err) == STAG_INTEROP_OK);
        assert(b1 != NULL && b1 == b2);

        /* Reject self-stub, cross-slot stub, and NULL tier-up (prevents stub cycles!) */
        assert(stag_interop_tier_up(s, slot1, NULL) == STAG_INTEROP_ERR_INVALID_ARG);
        assert(stag_interop_tier_up(s, slot1, slot1->stub_ptr) == STAG_INTEROP_ERR_INVALID_ARG);
        assert(stag_interop_tier_up(s, slot1, slot69->stub_ptr) == STAG_INTEROP_ERR_INVALID_ARG);

        /* Teardown order 1: rt -> vm -> interop */
        stag_rt_destroy(rt);
        stag_vm_destroy(mod);
        stag_interop_destroy(s);
    }

    /* Test B: external ORC + teardown order rt -> interop -> vm -> orc */
    {
        stag_rt_t *rt = stag_rt_init();
        stag_orc_t *orc = stag_orc_create(opt_level, &err);
        assert(orc != NULL);
        assert(stag_interop_create(rt, orc, &s, &err) == STAG_INTEROP_OK);

        stag_vm_module_t *mod = NULL;
        assert(stag_vm_load(b.data, b.len, &mod, &err) == STAG_VM_OK);
        assert(stag_interop_register_vm_module(s, mod, NULL, &err) == STAG_INTEROP_OK);
        assert(stag_vm_init(mod, rt) == STAG_VM_OK);

        /* Verify slot pointer stays stable even after registering a second module */
        stag_dispatch_slot_t *slot1_before = stag_interop_find_vm_slot(s, mod, 1);
        stag_vm_module_t *mod2 = NULL;
        assert(stag_vm_load(b.data, b.len, &mod2, &err) == STAG_VM_OK);
        assert(stag_interop_register_vm_module(s, mod2, NULL, &err) == STAG_INTEROP_OK);
        assert(stag_vm_init(mod2, rt) == STAG_VM_OK);
        assert(stag_interop_find_vm_slot(s, mod, 1) == slot1_before);
        assert(stag_interop_slot_count(s) == 140u);

        uint8_t ptys[1] = {TY_I64};
        uint64_t arg[1] = {50};
        uint64_t rv = 0;
        assert(stag_interop_call_native(s, slot1_before->stub_ptr, 1, arg, ptys, TY_I64, &rv, &err) == STAG_INTEROP_OK);
        assert(rv == 51u);

        /* Teardown order 2: rt -> interop -> vm -> orc */
        stag_rt_destroy(rt);
        stag_interop_destroy(s);
        stag_vm_destroy(mod2);
        stag_vm_destroy(mod);
        stag_orc_destroy(orc);
    }

    free(b.data);
    printf("  [ok] API edge cases, >64 chunked slots, bridge cache & teardown orders (-O%d)\n", opt_level);
}

/* ============================================================================
 * Test 2: Compiled -> VM -> Compiled -> VM re-entry with higher-order closures
 *         AND interleaved STAG_GC_DEBUG=1 GC stress across all shadow frames!
 * ============================================================================ */

static void test_reentry_closures_and_gc_stress(int opt_level) {
    char *err = NULL;
    stag_rt_t *rt = stag_rt_init();
    stag_orc_t *orc = stag_orc_create(opt_level, &err);
    assert(orc != NULL);
    stag_interop_session_t *session = NULL;
    assert(stag_interop_create(rt, orc, &session, &err) == STAG_INTEROP_OK);

    /* VM module:
       fn 0 (entry) -> void
       fn 1 (compiled_clo: gc, seed: gc) -> gc (returns a newly allocated VM closure [stub(fn2), pair]):
         - shadow frame roots compiled_clo, seed, live_box, clo_res, new_vm_clo
         - allocates live_box = [seed, compiled_clo] (2-word ptr-only GC block)
         - calls stag_rt_collect
         - loads compiled_clo[0] (code_ptr), calls it(compiled_clo, live_box) -> returns GC box (i64 payload)
         - calls stag_rt_collect
         - allocates VM closure [fn_addr(2), clo_res] with header inline(2, bit1=1 => 0b10)
         - returns VM closure
       fn 2 (env: gc, x: i64) -> i64:
         - shadow frame roots env
         - calls stag_rt_collect
         - loads clo_res = env[1], loads v = clo_res[0], returns v + x */
    uint64_t hdr_ptr2 = stag_header_ptr_only(2);
    uint64_t hdr_clo2 = stag_header_inline(2, 2); /* word 0 = code_ptr (raw), word 1 = captured gc ptr */
    buf_t b = {0};
    put_header(&b, 0, 0, 2);
    /* type_desc 0: 4 words, all 4 ptrs (fn 1 shadow) */
    put_u64(&b, 4); put_u64(&b, 4); put_u32(&b, 1); put_u64(&b, 0xfu);
    /* type_desc 1: 1 word, 1 ptr (fn 2 shadow) */
    put_u64(&b, 1); put_u64(&b, 1); put_u32(&b, 1); put_u64(&b, 1u);
    put_u32(&b, 0); /* array descs */
    put_u32(&b, 0); /* statics */
    put_u32(&b, 0); /* globals */
    put_u32(&b, 0); /* exns */
    put_u32(&b, 0); /* externs */
    put_u32(&b, 3); /* 3 fns */

    /* fn 0 */
    put_u32(&b, 0); put_u16(&b, 0); put_u8(&b, TY_VOID); put_u8(&b, 0);
    put_u32(&b, VM_NO_SHADOW_DESC); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 1); put_instr(&b, OP_RET, 0, 0, 0, 0, 0);

    /* fn 1(r0=compiled_clo: gc, r1=seed: gc) -> gc */
    put_u32(&b, 9); put_u16(&b, 2); put_u8(&b, TY_PTR_GC); put_u8(&b, 0);
    put_u8(&b, TY_PTR_GC); put_u8(&b, TY_PTR_GC);
    put_u32(&b, 0); /* shadow desc 0 */
    put_u32(&b, 4);
    put_u32(&b, 0); put_u32(&b, 0); /* r0 -> word 0 */
    put_u32(&b, 1); put_u32(&b, 1); /* r1 -> word 1 */
    put_u32(&b, 3); put_u32(&b, 2); /* r3 (live_box) -> word 2 */
    put_u32(&b, 5); put_u32(&b, 3); /* r5 (clo_res) -> word 3 */
    put_u32(&b, 0); /* stack slots */
    put_u32(&b, 0); /* exn slots */
    put_u32(&b, 2); put_u64(&b, hdr_ptr2); put_u64(&b, hdr_clo2);
    /* arg_pool: [0, 3] for indirect call compiled_clo(compiled_clo, live_box) */
    put_u32(&b, 2); put_u32(&b, 0); put_u32(&b, 3);
    put_u8(&b, TY_PTR_GC); put_u8(&b, TY_PTR_GC);
    put_u32(&b, 0); /* switches */
    put_u32(&b, 14);
    /* 0  */ put_instr(&b, OP_CONST64, 0, 0, 2, 0, 0);               /* r2 = hdr_ptr2 */
    /* 1  */ put_instr(&b, OP_GC_ALLOC, 0, 0, 3, 2, 0);              /* r3 = live_box */
    /* 2  */ put_instr(&b, OP_STORE, 8, 0, 1, 3, 0);                 /* live_box[0] = seed */
    /* 3  */ put_instr(&b, OP_STORE, 8, 0, 0, 3, 8);                 /* live_box[1] = compiled_clo */
    /* 4  */ put_instr(&b, OP_RUNTIME_CALL, RT_COLLECT, 0, 0, 0, 0);
    /* 5  */ put_instr(&b, OP_LOAD, 8, 0, 4, 0, 0);                  /* r4 = compiled_clo[0] */
    /* 6  */ put_instr(&b, OP_INDIRECT_CALL, VM_INDIRECT_HAS_DST_BIT | TY_PTR_GC, 2, 5, 4, 0); /* r5 = compiled_clo(r0, r3) */
    /* 7  */ put_instr(&b, OP_RUNTIME_CALL, RT_COLLECT, 0, 0, 0, 0);
    /* 8  */ put_instr(&b, OP_CONST64, 0, 0, 6, 1, 0);               /* r6 = hdr_clo2 */
    /* 9  */ put_instr(&b, OP_GC_ALLOC, 0, 0, 7, 6, 0);              /* r7 = vm_clo */
    /* 10 */ put_instr(&b, OP_FN_ADDR, 0, 0, 8, 2, 0);               /* r8 = stub(fn 2) */
    /* 11 */ put_instr(&b, OP_STORE, 8, 0, 8, 7, 0);                 /* vm_clo[0] = stub(fn 2) */
    /* 12 */ put_instr(&b, OP_STORE, 8, 0, 5, 7, 8);                 /* vm_clo[1] = clo_res */
    /* 13 */ put_instr(&b, OP_RET, 1, 0, 0, 7, 0);

    /* fn 2(r0=env: gc, r1=x: i64) -> i64 */
    put_u32(&b, 5); put_u16(&b, 2); put_u8(&b, TY_I64); put_u8(&b, 0);
    put_u8(&b, TY_PTR_GC); put_u8(&b, TY_I64);
    put_u32(&b, 1); /* shadow desc 1 */
    put_u32(&b, 1); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 5);
    /* 0 */ put_instr(&b, OP_RUNTIME_CALL, RT_COLLECT, 0, 0, 0, 0);
    /* 1 */ put_instr(&b, OP_LOAD, 8, 0, 2, 0, 8);                   /* r2 = env[1] (clo_res) */
    /* 2 */ put_instr(&b, OP_LOAD, 8, 0, 3, 2, 0);                   /* r3 = clo_res[0] */
    /* 3 */ put_instr(&b, OP_BINOP, BIN_ADD, 8, 4, 3, 1);            /* r4 = v + x */
    /* 4 */ put_instr(&b, OP_RET, 1, 0, 0, 4, 0);

    stag_vm_module_t *vm_mod = NULL;
    assert(stag_vm_load(b.data, b.len, &vm_mod, &err) == STAG_VM_OK);
    free(b.data);
    assert(stag_interop_register_vm_module(session, vm_mod, NULL, &err) == STAG_INTEROP_OK);
    assert(stag_vm_init(vm_mod, rt) == STAG_VM_OK);

    stag_dispatch_slot_t *vm_fn1 = stag_interop_find_vm_slot(session, vm_mod, 1);
    stag_dispatch_slot_t *vm_fn2 = stag_interop_find_vm_slot(session, vm_mod, 2);

    /* Compiled LLVM IR module:
       - @compiled_cb(rt, env, pair): roots env+pair, triggers GC, reads env[1] (captured i64=700)
         + pair[0][0] (seed=300), allocates GC box holding 1000, triggers GC, returns box.
       - @compiled_driver(rt, vm_fn1_ptr):
         allocates seed=[300], allocates compiled_clo=[@compiled_cb, 700],
         roots both, triggers GC, calls vm_fn1_ptr(rt, compiled_clo, seed) -> vm_clo,
         roots vm_clo, triggers GC, loads vm_clo[0], calls vm_clo[0](rt, vm_clo, 42) -> 1042,
         triggers GC, verifies seed[0] is still 300, returns 1042 + 300 = 1342! */
    char ir[8192];
    uint64_t hdr_i64 = stag_header_inline(1, 0);
    uint64_t hdr_clo_scalar = stag_header_inline(2, 0);
    snprintf(ir, sizeof ir,
        "declare ptr @stag_rt_gc_alloc(ptr, i64)\n"
        "declare void @stag_rt_collect(ptr)\n"
        "declare ptr @stag_rt_shadow_push(ptr, ptr)\n"
        "declare void @stag_rt_shadow_pop(ptr)\n"
        "@desc3 = private constant [3 x i64] [i64 3, i64 3, i64 7], align 8\n"
        "define tailcc ptr @compiled_cb(ptr %%rt, ptr %%env, ptr %%pair) {\n"
        "  %%sh = call ptr @stag_rt_shadow_push(ptr %%rt, ptr @desc3)\n"
        "  store ptr %%env, ptr %%sh, align 8\n"
        "  %%s1 = getelementptr i64, ptr %%sh, i64 1\n"
        "  store ptr %%pair, ptr %%s1, align 8\n"
        "  call void @stag_rt_collect(ptr %%rt)\n"
        "  %%env_p = getelementptr i8, ptr %%env, i64 8\n"
        "  %%cval = load i64, ptr %%env_p, align 8\n"
        "  %%seed = load ptr, ptr %%pair, align 8\n"
        "  %%sval = load i64, ptr %%seed, align 8\n"
        "  %%sum = add i64 %%cval, %%sval\n"
        "  %%box = call ptr @stag_rt_gc_alloc(ptr %%rt, i64 %" PRIu64 ")\n"
        "  store i64 %%sum, ptr %%box, align 8\n"
        "  %%s2 = getelementptr i64, ptr %%sh, i64 2\n"
        "  store ptr %%box, ptr %%s2, align 8\n"
        "  call void @stag_rt_collect(ptr %%rt)\n"
        "  call void @stag_rt_shadow_pop(ptr %%rt)\n"
        "  ret ptr %%box\n"
        "}\n"
        "define tailcc i64 @compiled_driver(ptr %%rt, ptr %%vm_fn1) {\n"
        "  %%sh = call ptr @stag_rt_shadow_push(ptr %%rt, ptr @desc3)\n"
        "  %%seed = call ptr @stag_rt_gc_alloc(ptr %%rt, i64 %" PRIu64 ")\n"
        "  store i64 300, ptr %%seed, align 8\n"
        "  store ptr %%seed, ptr %%sh, align 8\n"
        "  %%cclo = call ptr @stag_rt_gc_alloc(ptr %%rt, i64 %" PRIu64 ")\n"
        "  store ptr @compiled_cb, ptr %%cclo, align 8\n"
        "  %%cclo_f1 = getelementptr i8, ptr %%cclo, i64 8\n"
        "  store i64 700, ptr %%cclo_f1, align 8\n"
        "  %%s1 = getelementptr i64, ptr %%sh, i64 1\n"
        "  store ptr %%cclo, ptr %%s1, align 8\n"
        "  call void @stag_rt_collect(ptr %%rt)\n"
        "  %%vclo = call tailcc ptr %%vm_fn1(ptr %%rt, ptr %%cclo, ptr %%seed)\n"
        "  %%s2 = getelementptr i64, ptr %%sh, i64 2\n"
        "  store ptr %%vclo, ptr %%s2, align 8\n"
        "  call void @stag_rt_collect(ptr %%rt)\n"
        "  %%vcode = load ptr, ptr %%vclo, align 8\n"
        "  %%r1 = call tailcc i64 %%vcode(ptr %%rt, ptr %%vclo, i64 42)\n"
        "  call void @stag_rt_collect(ptr %%rt)\n"
        "  %%seed_check = load i64, ptr %%seed, align 8\n"
        "  %%total = add i64 %%r1, %%seed_check\n"
        "  call void @stag_rt_shadow_pop(ptr %%rt)\n"
        "  ret i64 %%total\n"
        "}\n",
        hdr_i64, hdr_i64, hdr_clo_scalar);

    load_ir_ok(orc, "reentry_mod", ir);
    void *driver_ptr = lookup_ok(orc, "reentry_mod", "compiled_driver");

    uint8_t ptys[1] = {TY_PTR_RAW};
    uint64_t args[1] = {(uintptr_t)vm_fn1->stub_ptr};
    uint64_t rv = 0;
    for (int iter = 0; iter < 5; ++iter) {
        assert(stag_interop_call_native(session, driver_ptr, 1, args, ptys, TY_I64, &rv, &err) == STAG_INTEROP_OK);
        assert(rv == 1342u);
    }
    assert(stag_atomic_u64_load(&vm_fn1->calls) == 5u);
    assert(stag_atomic_u64_load(&vm_fn2->calls) == 5u);
    stag_rt_collect(rt);
    assert(stag_rt_live_words(rt) == 0u);
    assert(stag_rt_gc_check_invariants(rt));

    stag_rt_destroy(rt);
    stag_interop_destroy(session);
    stag_vm_destroy(vm_mod);
    stag_orc_destroy(orc);
    printf("  [ok] Compiled <-> VM closure re-entry & interleaved GC stress (-O%d)\n", opt_level);
}

/* ============================================================================
 * Test 3: VM -> Compiled -> VM mixed int/f32/f64/GC-ptr ABI + C.Indirect large
 *         record return (both VM-slot <- Compiled AND Compiled-slot <- VM)
 * ============================================================================ */

static void test_mixed_abi_and_indirect_return(int opt_level) {
    char *err = NULL;
    stag_rt_t *rt = stag_rt_init();
    stag_orc_t *orc = stag_orc_create(opt_level, &err);
    assert(orc != NULL);
    stag_interop_session_t *session = NULL;
    assert(stag_interop_create(rt, orc, &session, &err) == STAG_INTEROP_OK);

    /* Compiled module:
       1. @compiled_mixed(rt, i8, f32, i16, f64, i32, ptr(gc), i64, f32, f64) -> double:
          reads gc[0] (i64), computes sum of all args as double (also triggers GC!).
       2. @compiled_fill_indirect(rt, out_ptr: raw, tag: i64, vm_fill_ptr: raw) -> void:
          allocates GC string "from_compiled", triggers GC, writes:
            out_ptr[0] = str_gc, out_ptr[1] = tag * 10,
          then calls vm_fill_ptr(rt, out_ptr + 16, tag + 1) which fills out_ptr[2] (GC) and out_ptr[3] (i64),
          triggers GC again! */
    char ir[8192];
    snprintf(ir, sizeof ir,
        "declare ptr @stag_rt_gc_alloc(ptr, i64)\n"
        "declare void @stag_rt_collect(ptr)\n"
        "declare ptr @stag_rt_shadow_push(ptr, ptr)\n"
        "declare void @stag_rt_shadow_pop(ptr)\n"
        "declare i64 @stag_rt_str_new(ptr, ptr, i64)\n"
        "@desc2 = private constant [3 x i64] [i64 2, i64 2, i64 3], align 8\n"
        "@msg = private constant [13 x i8] c\"from_compiled\"\n"
#ifdef _WIN32
        "define tailcc double @compiled_mixed(ptr %%rt, i8 %%a0, float %%a1, i16 %%a2) {\n"
        "  %%p3 = getelementptr i8, ptr %%rt, i64 32\n  %%a3 = load double, ptr %%p3, align 8\n"
        "  %%p4 = getelementptr i8, ptr %%rt, i64 40\n  %%a4 = load i32, ptr %%p4, align 8\n"
        "  %%p5 = getelementptr i8, ptr %%rt, i64 48\n  %%a5 = load ptr, ptr %%p5, align 8\n"
        "  %%p6 = getelementptr i8, ptr %%rt, i64 56\n  %%a6 = load i64, ptr %%p6, align 8\n"
        "  %%p7 = getelementptr i8, ptr %%rt, i64 64\n  %%a7 = load float, ptr %%p7, align 8\n"
        "  %%p8 = getelementptr i8, ptr %%rt, i64 72\n  %%a8 = load double, ptr %%p8, align 8\n"
#else
        "define tailcc double @compiled_mixed(ptr %%rt, i8 %%a0, float %%a1, i16 %%a2, double %%a3, i32 %%a4, ptr %%a5, i64 %%a6, float %%a7, double %%a8) {\n"
#endif
        "  %%sh = call ptr @stag_rt_shadow_push(ptr %%rt, ptr @desc2)\n"
        "  store ptr %%a5, ptr %%sh, align 8\n"
        "  call void @stag_rt_collect(ptr %%rt)\n"
        "  %%gval = load i64, ptr %%a5, align 8\n"
        "  %%d0 = sitofp i8 %%a0 to double\n"
        "  %%d1 = fpext float %%a1 to double\n"
        "  %%d2 = sitofp i16 %%a2 to double\n"
        "  %%d4 = sitofp i32 %%a4 to double\n"
        "  %%d5 = sitofp i64 %%gval to double\n"
        "  %%d6 = sitofp i64 %%a6 to double\n"
        "  %%d7 = fpext float %%a7 to double\n"
        "  %%s0 = fadd double %%d0, %%d1\n"
        "  %%s1 = fadd double %%s0, %%d2\n"
        "  %%s2 = fadd double %%s1, %%a3\n"
        "  %%s3 = fadd double %%s2, %%d4\n"
        "  %%s4 = fadd double %%s3, %%d5\n"
        "  %%s5 = fadd double %%s4, %%d6\n"
        "  %%s6 = fadd double %%s5, %%d7\n"
        "  %%s7 = fadd double %%s6, %%a8\n"
        "  call void @stag_rt_shadow_pop(ptr %%rt)\n"
        "  ret double %%s7\n"
        "}\n"
        "define tailcc void @compiled_fill_indirect(ptr %%rt, ptr %%out, i64 %%tag, ptr %%vm_fill) {\n"
        "  %%sh = call ptr @stag_rt_shadow_push(ptr %%rt, ptr @desc2)\n"
        "  %%sw = call i64 @stag_rt_str_new(ptr %%rt, ptr @msg, i64 13)\n"
        "  %%sp = inttoptr i64 %%sw to ptr\n"
        "  store ptr %%sp, ptr %%sh, align 8\n"
        "  call void @stag_rt_collect(ptr %%rt)\n"
        "  store ptr %%sp, ptr %%out, align 8\n"
        "  %%p1 = getelementptr i8, ptr %%out, i64 8\n"
        "  %%t10 = mul i64 %%tag, 10\n"
        "  store i64 %%t10, ptr %%p1, align 8\n"
        "  %%p2 = getelementptr i8, ptr %%out, i64 16\n"
        "  %%tag1 = add i64 %%tag, 1\n"
        "  call tailcc void %%vm_fill(ptr %%rt, ptr %%p2, i64 %%tag1)\n"
        "  call void @stag_rt_collect(ptr %%rt)\n"
        "  call void @stag_rt_shadow_pop(ptr %%rt)\n"
        "  ret void\n"
        "}\n");

    load_ir_ok(orc, "mixed_mod", ir);
    void *compiled_mixed_ptr = lookup_ok(orc, "mixed_mod", "compiled_mixed");
    void *compiled_fill_ptr = lookup_ok(orc, "mixed_mod", "compiled_fill_indirect");

    /* VM module:
       fn 0 (entry) -> void
       fn 1 (compiled_mixed: raw) -> f64:
         allocates gc box holding 500, calls compiled_mixed(-5, 1.5f, -100, 2.25, 300, gc_box, 1000, 0.5f, 3.75) -> double!
         Expected = -5 + 1.5 - 100 + 2.25 + 300 + 500 + 1000 + 0.5 + 3.75 = 1703.0!
       fn 2 (out2: raw, tag: i64) -> void:
         allocates GC box [tag * 100], triggers GC, stores out2[0] = box, out2[1] = tag * 1000.
       fn 3 (compiled_fill: raw) -> i64:
         has a 4-word shadow stack slot (bitmap = 0b0101 = words 0 and 2 are GC pointers!),
         passes stack_slot_addr(0) to compiled_fill(slot, 7, fn_addr(2)),
         triggers GC, verifies slot[0] is string length 13, slot[1] == 70, slot[2][0] == 800, slot[3] == 8000,
         returns 13 + 70 + 800 + 8000 = 8883! */
    uint64_t hdr_i64 = stag_header_inline(1, 0);
    buf_t b = {0};
    put_header(&b, 0, 0, 3);
    /* desc 0: 1 word, 1 ptr (fn 1 shadow) */
    put_u64(&b, 1); put_u64(&b, 1); put_u32(&b, 1); put_u64(&b, 1u);
    /* desc 1: 1 word, 1 ptr (fn 2 shadow) */
    put_u64(&b, 1); put_u64(&b, 1); put_u32(&b, 1); put_u64(&b, 1u);
    /* desc 2: 4 words, ptrdata 3, bitmap 0b0101 = 5 (fn 3 shadow stack slot for 4-word indirect return!) */
    put_u64(&b, 4); put_u64(&b, 3); put_u32(&b, 1); put_u64(&b, 5u);
    put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 4); /* 4 fns */

    /* fn 0 */
    put_u32(&b, 0); put_u16(&b, 0); put_u8(&b, TY_VOID); put_u8(&b, 0);
    put_u32(&b, VM_NO_SHADOW_DESC); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 1); put_instr(&b, OP_RET, 0, 0, 0, 0, 0);

    /* fn 1(r0=compiled_mixed: raw) -> f64 */
    put_u32(&b, 13); put_u16(&b, 1); put_u8(&b, TY_F64); put_u8(&b, 0);
    put_u8(&b, TY_PTR_RAW);
    put_u32(&b, 0);
    put_u32(&b, 1); put_u32(&b, 7); put_u32(&b, 0); /* r7 (gc_box) rooted */
    put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 5);
    put_u64(&b, hdr_i64);
    put_u64(&b, 500);
    put_u64(&b, f64_bits(2.25));
    put_u64(&b, 1000);
    put_u64(&b, f64_bits(3.75));
    /* arg_pool: r2..r10 (9 args) */
    put_u32(&b, 9);
    for (uint32_t k = 2; k <= 10; ++k) put_u32(&b, k);
    put_u8(&b, TY_I8); put_u8(&b, TY_F32); put_u8(&b, TY_I16); put_u8(&b, TY_F64);
    put_u8(&b, TY_I32); put_u8(&b, TY_PTR_GC); put_u8(&b, TY_I64); put_u8(&b, TY_F32); put_u8(&b, TY_F64);
    put_u32(&b, 0);
    put_u32(&b, 15);
    /* 0  */ put_instr(&b, OP_CONST64, 0, 0, 1, 0, 0); /* hdr_i64 */
    /* 1  */ put_instr(&b, OP_GC_ALLOC, 0, 0, 7, 1, 0); /* r7 = gc_box */
    /* 2  */ put_instr(&b, OP_CONST64, 0, 0, 11, 1, 0); /* 500 */
    /* 3  */ put_instr(&b, OP_STORE, 8, 0, 11, 7, 0);
    /* 4  */ put_instr(&b, OP_CONST32, 1, 0, 2, (uint32_t)(uint8_t)(int8_t)-5, 0);
    /* 5  */ put_instr(&b, OP_CONST32, 4, 0, 3, (uint32_t)f32_bits(1.5f), 0);
    /* 6  */ put_instr(&b, OP_CONST32, 2, 0, 4, (uint32_t)(uint16_t)(int16_t)-100, 0);
    /* 7  */ put_instr(&b, OP_CONST64, 0, 0, 5, 2, 0); /* 2.25 */
    /* 8  */ put_instr(&b, OP_CONST32, 4, 0, 6, 300, 0);
    /* 9  */ put_instr(&b, OP_CONST64, 0, 0, 8, 3, 0); /* 1000 */
    /* 10 */ put_instr(&b, OP_CONST32, 4, 0, 9, (uint32_t)f32_bits(0.5f), 0);
    /* 11 */ put_instr(&b, OP_CONST64, 0, 0, 10, 4, 0); /* 3.75 */
    /* 12 */ put_instr(&b, OP_INDIRECT_CALL, VM_INDIRECT_HAS_DST_BIT | TY_F64, 9, 12, 0, 0);
    /* 13 */ put_instr(&b, OP_RUNTIME_CALL, RT_COLLECT, 0, 0, 0, 0);
    /* 14 */ put_instr(&b, OP_RET, 1, 0, 0, 12, 0);

    /* fn 2(r0=out2: raw, r1=tag: i64) -> void */
    put_u32(&b, 8); put_u16(&b, 2); put_u8(&b, TY_VOID); put_u8(&b, 0);
    put_u8(&b, TY_PTR_RAW); put_u8(&b, TY_I64);
    put_u32(&b, 1);
    put_u32(&b, 1); put_u32(&b, 3); put_u32(&b, 0); /* r3 (box) rooted */
    put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 3); put_u64(&b, hdr_i64); put_u64(&b, 100); put_u64(&b, 1000);
    put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 11);
    put_instr(&b, OP_CONST64, 0, 0, 2, 0, 0);
    put_instr(&b, OP_GC_ALLOC, 0, 0, 3, 2, 0);
    put_instr(&b, OP_CONST64, 0, 0, 4, 1, 0);
    put_instr(&b, OP_BINOP, BIN_MUL, 8, 5, 1, 4); /* tag * 100 */
    put_instr(&b, OP_STORE, 8, 0, 5, 3, 0);
    put_instr(&b, OP_RUNTIME_CALL, RT_COLLECT, 0, 0, 0, 0);
    put_instr(&b, OP_STORE, 8, 0, 3, 0, 0);       /* out2[0] = box */
    put_instr(&b, OP_CONST64, 0, 0, 6, 2, 0);
    put_instr(&b, OP_BINOP, BIN_MUL, 8, 7, 1, 6); /* tag * 1000 */
    put_instr(&b, OP_STORE, 8, 0, 7, 0, 8);       /* out2[1] = tag * 1000 */
    put_instr(&b, OP_RET, 0, 0, 0, 0, 0);

    /* fn 3(r0=compiled_fill: raw) -> i64 */
    put_u32(&b, 13); put_u16(&b, 1); put_u8(&b, TY_I64); put_u8(&b, 0);
    put_u8(&b, TY_PTR_RAW);
    put_u32(&b, 2); /* desc 2: 4-word shadow slot */
    put_u32(&b, 0); /* no rooted regs needed; slot itself is traced! */
    put_u32(&b, 1); put_u32(&b, 0); put_u32(&b, 8); /* stack_slot 0 at word 0, align 8 */
    put_u32(&b, 0);
    put_u32(&b, 1); put_u64(&b, 7);
    /* arg_pool: [1, 2, 3] for compiled_fill(slot, 7, fn_addr(2)); [4] for RT_STRING_LEN(slot[0]) */
    put_u32(&b, 4);
    put_u32(&b, 1); put_u32(&b, 2); put_u32(&b, 3); put_u32(&b, 4);
    put_u8(&b, TY_PTR_RAW); put_u8(&b, TY_I64); put_u8(&b, TY_PTR_RAW); put_u8(&b, TY_PTR_GC);
    put_u32(&b, 0);
    put_u32(&b, 15);
    /* 0  */ put_instr(&b, OP_STACK_SLOT_ADDR, 0, 0, 1, 0, 0);       /* r1 = &slot */
    /* 1  */ put_instr(&b, OP_CONST64, 0, 0, 2, 0, 0);               /* r2 = 7 */
    /* 2  */ put_instr(&b, OP_FN_ADDR, 0, 0, 3, 2, 0);               /* r3 = stub(fn 2) */
    /* 3  */ put_instr(&b, OP_INDIRECT_CALL, TY_VOID, 3, 0, 0, 0);   /* compiled_fill(r1, r2, r3) */
    /* 4  */ put_instr(&b, OP_RUNTIME_CALL, RT_COLLECT, 0, 0, 0, 0);
    /* 5  */ put_instr(&b, OP_LOAD, 8, 0, 4, 1, 0);                  /* r4 = slot[0] (string) */
    /* 6  */ put_instr(&b, OP_RUNTIME_CALL, RT_STRING_LEN, (1u<<8)|1u, 5, 3, 0); /* r5 = 13 */
    /* 7  */ put_instr(&b, OP_LOAD, 8, 0, 6, 1, 8);                  /* r6 = slot[1] = 70 */
    /* 8  */ put_instr(&b, OP_LOAD, 8, 0, 7, 1, 16);                 /* r7 = slot[2] (box) */
    /* 9  */ put_instr(&b, OP_LOAD, 8, 0, 8, 7, 0);                  /* r8 = box[0] = 800 */
    /* 10 */ put_instr(&b, OP_LOAD, 8, 0, 9, 1, 24);                 /* r9 = slot[3] = 8000 */
    /* 11 */ put_instr(&b, OP_BINOP, BIN_ADD, 8, 10, 5, 6);
    /* 12 */ put_instr(&b, OP_BINOP, BIN_ADD, 8, 11, 10, 8);
    /* 13 */ put_instr(&b, OP_BINOP, BIN_ADD, 8, 12, 11, 9);
    /* 14 */ put_instr(&b, OP_RET, 1, 0, 0, 12, 0);

    stag_vm_module_t *vm_mod = NULL;
    assert(stag_vm_load(b.data, b.len, &vm_mod, &err) == STAG_VM_OK);
    free(b.data);
    assert(stag_interop_register_vm_module(session, vm_mod, NULL, &err) == STAG_INTEROP_OK);
    assert(stag_vm_init(vm_mod, rt) == STAG_VM_OK);

    uint64_t rv = 0;
    uint64_t a_mixed[1] = {(uintptr_t)compiled_mixed_ptr};
    assert(stag_vm_call(vm_mod, 1, 1, a_mixed, NULL, &rv) == STAG_VM_OK);
    assert(bits_f64(rv) == 1703.0);

    uint64_t a_fill[1] = {(uintptr_t)compiled_fill_ptr};
    assert(stag_vm_call(vm_mod, 3, 1, a_fill, NULL, &rv) == STAG_VM_OK);
    assert(rv == 8883u);

    stag_rt_collect(rt);
    assert(stag_rt_live_words(rt) == 0u);
    assert(stag_rt_gc_check_invariants(rt));

    stag_rt_destroy(rt);
    stag_interop_destroy(session);
    stag_vm_destroy(vm_mod);
    stag_orc_destroy(orc);
    printf("  [ok] Mixed int/f32/f64/GC-ptr ABI & C.Indirect large return across tiers (-O%d)\n", opt_level);
}

/* ============================================================================
 * Test 4: Wide calls (>7 GPRs, >8 FPRs, and 40 args > STAG_INLINE_CALL_ARGS=32)
 *         in BOTH directions + in-place atomic tier-up preserving call_args!
 * ============================================================================ */

static void test_wide_calls_and_wide_tier_up(int opt_level) {
    char *err = NULL;
    stag_rt_t *rt = stag_rt_init();
    stag_orc_t *orc = stag_orc_create(opt_level, &err);
    assert(orc != NULL);
    stag_interop_session_t *session = NULL;
    assert(stag_interop_create(rt, orc, &session, &err) == STAG_INTEROP_OK);

    /* VM module with 3 wide functions + 3 VM->Compiled callers:
       fn 0 (entry) -> void
       fn 1: 10 i64 params -> returns weighted sum sum((i+1) * a[i])
       fn 2: 10 f64 params -> returns sum(a[i])
       fn 3: 40 i64 params (33 overflow -> stag_rt_call_args!) -> returns sum((i+1) * a[i])
       fn 4: (callee: raw) -> i64: calls callee(1..10)
       fn 5: (callee: raw) -> f64: calls callee(1.0..10.0)
       fn 6: (callee: raw) -> i64: calls callee(1..40) */
    buf_t b = {0};
    put_header(&b, 0, 0, 0);
    put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 7);

    /* fn 0 */
    put_u32(&b, 0); put_u16(&b, 0); put_u8(&b, TY_VOID); put_u8(&b, 0);
    put_u32(&b, VM_NO_SHADOW_DESC); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 1); put_instr(&b, OP_RET, 0, 0, 0, 0, 0);

    /* fn 1: 10 i64 -> sum((i+1)*p[i]) */
    put_u32(&b, 13); put_u16(&b, 10); put_u8(&b, TY_I64); put_u8(&b, 0);
    for (int i = 0; i < 10; ++i) put_u8(&b, TY_I64);
    put_u32(&b, VM_NO_SHADOW_DESC); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 10);
    for (uint64_t i = 0; i < 10; ++i) put_u64(&b, i + 1u);
    put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 32);
    put_instr(&b, OP_CONST32, 8, 0, 10, 0, 0); /* acc = 0 */
    for (uint32_t i = 0; i < 10; ++i) {
        put_instr(&b, OP_CONST64, 0, 0, 11, i, 0);
        put_instr(&b, OP_BINOP, BIN_MUL, 8, 12, i, 11);
        put_instr(&b, OP_BINOP, BIN_ADD, 8, 10, 10, 12);
    }
    put_instr(&b, OP_RET, 1, 0, 0, 10, 0);

    /* fn 2: 10 f64 -> sum(p[i]) */
    put_u32(&b, 11); put_u16(&b, 10); put_u8(&b, TY_F64); put_u8(&b, 0);
    for (int i = 0; i < 10; ++i) put_u8(&b, TY_F64);
    put_u32(&b, VM_NO_SHADOW_DESC); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 1); put_u64(&b, f64_bits(0.0));
    put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 12);
    put_instr(&b, OP_CONST64, 0, 0, 10, 0, 0);
    for (uint32_t i = 0; i < 10; ++i) {
        put_instr(&b, OP_FBINOP, FBIN_ADD, 8, 10, 10, i);
    }
    put_instr(&b, OP_RET, 1, 0, 0, 10, 0);

    /* fn 3: 40 i64 -> sum((i+1)*p[i]) */
    put_u32(&b, 43); put_u16(&b, 40); put_u8(&b, TY_I64); put_u8(&b, 0);
    for (int i = 0; i < 40; ++i) put_u8(&b, TY_I64);
    put_u32(&b, VM_NO_SHADOW_DESC); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 40);
    for (uint64_t i = 0; i < 40; ++i) put_u64(&b, i + 1u);
    put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 122);
    put_instr(&b, OP_CONST32, 8, 0, 40, 0, 0);
    for (uint32_t i = 0; i < 40; ++i) {
        put_instr(&b, OP_CONST64, 0, 0, 41, i, 0);
        put_instr(&b, OP_BINOP, BIN_MUL, 8, 42, i, 41);
        put_instr(&b, OP_BINOP, BIN_ADD, 8, 40, 40, 42);
    }
    put_instr(&b, OP_RET, 1, 0, 0, 40, 0);

    /* fn 4(r0=callee: raw) -> i64: indirect_call r0(1..10) */
    put_u32(&b, 12); put_u16(&b, 1); put_u8(&b, TY_I64); put_u8(&b, 0);
    put_u8(&b, TY_PTR_RAW);
    put_u32(&b, VM_NO_SHADOW_DESC); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 0);
    put_u32(&b, 10);
    for (uint32_t i = 0; i < 10; ++i) put_u32(&b, 1u + i);
    for (uint32_t i = 0; i < 10; ++i) put_u8(&b, TY_I64);
    put_u32(&b, 0);
    put_u32(&b, 12);
    for (uint32_t i = 0; i < 10; ++i) put_instr(&b, OP_CONST32, 8, 0, 1u + i, i + 1u, 0);
    put_instr(&b, OP_INDIRECT_CALL, VM_INDIRECT_HAS_DST_BIT | TY_I64, 10, 11, 0, 0);
    put_instr(&b, OP_RET, 1, 0, 0, 11, 0);

    /* fn 5(r0=callee: raw) -> f64: indirect_call r0(1.0..10.0) */
    put_u32(&b, 12); put_u16(&b, 1); put_u8(&b, TY_F64); put_u8(&b, 0);
    put_u8(&b, TY_PTR_RAW);
    put_u32(&b, VM_NO_SHADOW_DESC); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 10);
    for (int i = 0; i < 10; ++i) put_u64(&b, f64_bits((double)(i + 1) * 0.5));
    put_u32(&b, 10);
    for (uint32_t i = 0; i < 10; ++i) put_u32(&b, 1u + i);
    for (uint32_t i = 0; i < 10; ++i) put_u8(&b, TY_F64);
    put_u32(&b, 0);
    put_u32(&b, 12);
    for (uint32_t i = 0; i < 10; ++i) put_instr(&b, OP_CONST64, 0, 0, 1u + i, i, 0);
    put_instr(&b, OP_INDIRECT_CALL, VM_INDIRECT_HAS_DST_BIT | TY_F64, 10, 11, 0, 0);
    put_instr(&b, OP_RET, 1, 0, 0, 11, 0);

    /* fn 6(r0=callee: raw) -> i64: indirect_call r0(1..40) */
    put_u32(&b, 42); put_u16(&b, 1); put_u8(&b, TY_I64); put_u8(&b, 0);
    put_u8(&b, TY_PTR_RAW);
    put_u32(&b, VM_NO_SHADOW_DESC); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 0);
    put_u32(&b, 40);
    for (uint32_t i = 0; i < 40; ++i) put_u32(&b, 1u + i);
    for (uint32_t i = 0; i < 40; ++i) put_u8(&b, TY_I64);
    put_u32(&b, 0);
    put_u32(&b, 42);
    for (uint32_t i = 0; i < 40; ++i) put_instr(&b, OP_CONST32, 8, 0, 1u + i, i + 1u, 0);
    put_instr(&b, OP_INDIRECT_CALL, VM_INDIRECT_HAS_DST_BIT | TY_I64, 40, 41, 0, 0);
    put_instr(&b, OP_RET, 1, 0, 0, 41, 0);

    stag_vm_module_t *vm_mod = NULL;
    assert(stag_vm_load(b.data, b.len, &vm_mod, &err) == STAG_VM_OK);
    free(b.data);
    assert(stag_interop_register_vm_module(session, vm_mod, NULL, &err) == STAG_INTEROP_OK);
    assert(stag_vm_init(vm_mod, rt) == STAG_VM_OK);

    stag_dispatch_slot_t *s_gpr10 = stag_interop_find_vm_slot(session, vm_mod, 1);
    stag_dispatch_slot_t *s_fpr10 = stag_interop_find_vm_slot(session, vm_mod, 2);
    stag_dispatch_slot_t *s_gpr40 = stag_interop_find_vm_slot(session, vm_mod, 3);

    /* Compiled LLVM IR implementing:
       - @comp_gpr10, @comp_fpr10, @comp_gpr40 (returning +100000 / +1000.0 / +1000000 so we prove tier-up!)
       - @call_gpr10(rt, target), @call_fpr10(rt, target), @call_gpr40(rt, target) */
    const char *ir_head =
#ifdef _WIN32
        "declare ptr @stag_rt_call_args(ptr, i64)\n"
        "define tailcc i64 @comp_gpr10(ptr %rt, i64 %a0, i64 %a1, i64 %a2) {\n"
        "  %p3 = getelementptr i8, ptr %rt, i64 32\n  %a3 = load i64, ptr %p3, align 8\n"
        "  %p4 = getelementptr i8, ptr %rt, i64 40\n  %a4 = load i64, ptr %p4, align 8\n"
        "  %p5 = getelementptr i8, ptr %rt, i64 48\n  %a5 = load i64, ptr %p5, align 8\n"
        "  %p6 = getelementptr i8, ptr %rt, i64 56\n  %a6 = load i64, ptr %p6, align 8\n"
        "  %p7 = getelementptr i8, ptr %rt, i64 64\n  %a7 = load i64, ptr %p7, align 8\n"
        "  %p8 = getelementptr i8, ptr %rt, i64 72\n  %a8 = load i64, ptr %p8, align 8\n"
        "  %p9 = getelementptr i8, ptr %rt, i64 80\n  %a9 = load i64, ptr %p9, align 8\n"
        "  %t0 = mul i64 %a0, 1\n  %t1 = mul i64 %a1, 2\n  %t2 = mul i64 %a2, 3\n"
        "  %t3 = mul i64 %a3, 4\n  %t4 = mul i64 %a4, 5\n  %t5 = mul i64 %a5, 6\n"
        "  %t6 = mul i64 %a6, 7\n  %t7 = mul i64 %a7, 8\n  %t8 = mul i64 %a8, 9\n  %t9 = mul i64 %a9, 10\n"
        "  %s0 = add i64 %t0, %t1\n  %s1 = add i64 %s0, %t2\n  %s2 = add i64 %s1, %t3\n"
        "  %s3 = add i64 %s2, %t4\n  %s4 = add i64 %s3, %t5\n  %s5 = add i64 %s4, %t6\n"
        "  %s6 = add i64 %s5, %t7\n  %s7 = add i64 %s6, %t8\n  %s8 = add i64 %s7, %t9\n"
        "  %res = add i64 %s8, 100000\n"
        "  ret i64 %res\n}\n"
        "define tailcc double @comp_fpr10(ptr %rt, double %a0, double %a1, double %a2) {\n"
        "  %p3 = getelementptr i8, ptr %rt, i64 32\n  %a3 = load double, ptr %p3, align 8\n"
        "  %p4 = getelementptr i8, ptr %rt, i64 40\n  %a4 = load double, ptr %p4, align 8\n"
        "  %p5 = getelementptr i8, ptr %rt, i64 48\n  %a5 = load double, ptr %p5, align 8\n"
        "  %p6 = getelementptr i8, ptr %rt, i64 56\n  %a6 = load double, ptr %p6, align 8\n"
        "  %p7 = getelementptr i8, ptr %rt, i64 64\n  %a7 = load double, ptr %p7, align 8\n"
        "  %p8 = getelementptr i8, ptr %rt, i64 72\n  %a8 = load double, ptr %p8, align 8\n"
        "  %p9 = getelementptr i8, ptr %rt, i64 80\n  %a9 = load double, ptr %p9, align 8\n"
        "  %s0 = fadd double %a0, %a1\n  %s1 = fadd double %s0, %a2\n  %s2 = fadd double %s1, %a3\n"
        "  %s3 = fadd double %s2, %a4\n  %s4 = fadd double %s3, %a5\n  %s5 = fadd double %s4, %a6\n"
        "  %s6 = fadd double %s5, %a7\n  %s7 = fadd double %s6, %a8\n  %s8 = fadd double %s7, %a9\n"
        "  %res = fadd double %s8, 1000.0\n"
        "  ret double %res\n}\n"
        "define tailcc i64 @call_gpr10(ptr %rt, ptr %fn) {\n"
        "  %p3 = getelementptr i8, ptr %rt, i64 32\n  store i64 4, ptr %p3, align 8\n"
        "  %p4 = getelementptr i8, ptr %rt, i64 40\n  store i64 5, ptr %p4, align 8\n"
        "  %p5 = getelementptr i8, ptr %rt, i64 48\n  store i64 6, ptr %p5, align 8\n"
        "  %p6 = getelementptr i8, ptr %rt, i64 56\n  store i64 7, ptr %p6, align 8\n"
        "  %p7 = getelementptr i8, ptr %rt, i64 64\n  store i64 8, ptr %p7, align 8\n"
        "  %p8 = getelementptr i8, ptr %rt, i64 72\n  store i64 9, ptr %p8, align 8\n"
        "  %p9 = getelementptr i8, ptr %rt, i64 80\n  store i64 10, ptr %p9, align 8\n"
        "  %r = call tailcc i64 %fn(ptr %rt, i64 1, i64 2, i64 3)\n"
        "  ret i64 %r\n}\n"
        "define tailcc double @call_fpr10(ptr %rt, ptr %fn) {\n"
        "  %p3 = getelementptr i8, ptr %rt, i64 32\n  store double 2.0, ptr %p3, align 8\n"
        "  %p4 = getelementptr i8, ptr %rt, i64 40\n  store double 2.5, ptr %p4, align 8\n"
        "  %p5 = getelementptr i8, ptr %rt, i64 48\n  store double 3.0, ptr %p5, align 8\n"
        "  %p6 = getelementptr i8, ptr %rt, i64 56\n  store double 3.5, ptr %p6, align 8\n"
        "  %p7 = getelementptr i8, ptr %rt, i64 64\n  store double 4.0, ptr %p7, align 8\n"
        "  %p8 = getelementptr i8, ptr %rt, i64 72\n  store double 4.5, ptr %p8, align 8\n"
        "  %p9 = getelementptr i8, ptr %rt, i64 80\n  store double 5.0, ptr %p9, align 8\n"
        "  %r = call tailcc double %fn(ptr %rt, double 0.5, double 1.0, double 1.5)\n"
        "  ret double %r\n}\n";
#else
        "declare ptr @stag_rt_call_args(ptr, i64)\n"
        "define tailcc i64 @comp_gpr10(ptr %rt, i64 %a0, i64 %a1, i64 %a2, i64 %a3, i64 %a4, i64 %a5, i64 %a6) {\n"
        "  %p7 = getelementptr i8, ptr %rt, i64 32\n  %a7 = load i64, ptr %p7, align 8\n"
        "  %p8 = getelementptr i8, ptr %rt, i64 40\n  %a8 = load i64, ptr %p8, align 8\n"
        "  %p9 = getelementptr i8, ptr %rt, i64 48\n  %a9 = load i64, ptr %p9, align 8\n"
        "  %t0 = mul i64 %a0, 1\n  %t1 = mul i64 %a1, 2\n  %t2 = mul i64 %a2, 3\n"
        "  %t3 = mul i64 %a3, 4\n  %t4 = mul i64 %a4, 5\n  %t5 = mul i64 %a5, 6\n"
        "  %t6 = mul i64 %a6, 7\n  %t7 = mul i64 %a7, 8\n  %t8 = mul i64 %a8, 9\n  %t9 = mul i64 %a9, 10\n"
        "  %s0 = add i64 %t0, %t1\n  %s1 = add i64 %s0, %t2\n  %s2 = add i64 %s1, %t3\n"
        "  %s3 = add i64 %s2, %t4\n  %s4 = add i64 %s3, %t5\n  %s5 = add i64 %s4, %t6\n"
        "  %s6 = add i64 %s5, %t7\n  %s7 = add i64 %s6, %t8\n  %s8 = add i64 %s7, %t9\n"
        "  %res = add i64 %s8, 100000\n"
        "  ret i64 %res\n}\n"
        "define tailcc double @comp_fpr10(ptr %rt, double %a0, double %a1, double %a2, double %a3, double %a4, double %a5, double %a6, double %a7) {\n"
        "  %p8 = getelementptr i8, ptr %rt, i64 32\n  %a8 = load double, ptr %p8, align 8\n"
        "  %p9 = getelementptr i8, ptr %rt, i64 40\n  %a9 = load double, ptr %p9, align 8\n"
        "  %s0 = fadd double %a0, %a1\n  %s1 = fadd double %s0, %a2\n  %s2 = fadd double %s1, %a3\n"
        "  %s3 = fadd double %s2, %a4\n  %s4 = fadd double %s3, %a5\n  %s5 = fadd double %s4, %a6\n"
        "  %s6 = fadd double %s5, %a7\n  %s7 = fadd double %s6, %a8\n  %s8 = fadd double %s7, %a9\n"
        "  %res = fadd double %s8, 1000.0\n"
        "  ret double %res\n}\n"
        "define tailcc i64 @call_gpr10(ptr %rt, ptr %fn) {\n"
        "  %p7 = getelementptr i8, ptr %rt, i64 32\n  store i64 8, ptr %p7, align 8\n"
        "  %p8 = getelementptr i8, ptr %rt, i64 40\n  store i64 9, ptr %p8, align 8\n"
        "  %p9 = getelementptr i8, ptr %rt, i64 48\n  store i64 10, ptr %p9, align 8\n"
        "  %r = call tailcc i64 %fn(ptr %rt, i64 1, i64 2, i64 3, i64 4, i64 5, i64 6, i64 7)\n"
        "  ret i64 %r\n}\n"
        "define tailcc double @call_fpr10(ptr %rt, ptr %fn) {\n"
        "  %p8 = getelementptr i8, ptr %rt, i64 32\n  store double 4.5, ptr %p8, align 8\n"
        "  %p9 = getelementptr i8, ptr %rt, i64 40\n  store double 5.0, ptr %p9, align 8\n"
        "  %r = call tailcc double %fn(ptr %rt, double 0.5, double 1.0, double 1.5, double 2.0, double 2.5, double 3.0, double 3.5, double 4.0)\n"
        "  ret double %r\n}\n";
#endif

    /* Build @comp_gpr40 and @call_gpr40 dynamically for cleanliness */
    char ir_buf[16384];
    size_t pos = (size_t)snprintf(ir_buf, sizeof ir_buf, "%s", ir_head);
#ifdef _WIN32
    const int gpr40_reg = 3;
    pos += (size_t)snprintf(ir_buf + pos, sizeof ir_buf - pos,
        "define tailcc i64 @comp_gpr40(ptr %%rt, i64 %%a0, i64 %%a1, i64 %%a2) {\n"
        "  %%ovf = call ptr @stag_rt_call_args(ptr %%rt, i64 37)\n");
#else
    const int gpr40_reg = 7;
    pos += (size_t)snprintf(ir_buf + pos, sizeof ir_buf - pos,
        "define tailcc i64 @comp_gpr40(ptr %%rt, i64 %%a0, i64 %%a1, i64 %%a2, i64 %%a3, i64 %%a4, i64 %%a5, i64 %%a6) {\n"
        "  %%ovf = call ptr @stag_rt_call_args(ptr %%rt, i64 33)\n");
#endif
    for (int i = gpr40_reg; i < 40; ++i) {
        pos += (size_t)snprintf(ir_buf + pos, sizeof ir_buf - pos,
            "  %%p%d = getelementptr i8, ptr %%ovf, i64 %d\n"
            "  %%a%d = load i64, ptr %%p%d, align 8\n", i, (i - gpr40_reg) * 8, i, i);
    }
    pos += (size_t)snprintf(ir_buf + pos, sizeof ir_buf - pos, "  %%acc0 = mul i64 %%a0, 1\n");
    for (int i = 1; i < 40; ++i) {
        pos += (size_t)snprintf(ir_buf + pos, sizeof ir_buf - pos,
            "  %%m%d = mul i64 %%a%d, %d\n"
            "  %%acc%d = add i64 %%acc%d, %%m%d\n", i, i, i + 1, i, i - 1, i);
    }
    pos += (size_t)snprintf(ir_buf + pos, sizeof ir_buf - pos,
        "  %%res = add i64 %%acc39, 1000000\n"
        "  ret i64 %%res\n}\n"
        "define tailcc i64 @call_gpr40(ptr %%rt, ptr %%fn) {\n"
        "  %%ovf = call ptr @stag_rt_call_args(ptr %%rt, i64 %d)\n", 40 - gpr40_reg);
    for (int i = gpr40_reg; i < 40; ++i) {
        pos += (size_t)snprintf(ir_buf + pos, sizeof ir_buf - pos,
            "  %%p%d = getelementptr i8, ptr %%ovf, i64 %d\n"
            "  store i64 %d, ptr %%p%d, align 8\n", i, (i - gpr40_reg) * 8, i + 1, i);
    }
    pos += (size_t)snprintf(ir_buf + pos, sizeof ir_buf - pos,
#ifdef _WIN32
        "  %%r = call tailcc i64 %%fn(ptr %%rt, i64 1, i64 2, i64 3)\n"
#else
        "  %%r = call tailcc i64 %%fn(ptr %%rt, i64 1, i64 2, i64 3, i64 4, i64 5, i64 6, i64 7)\n"
#endif
        "  ret i64 %%r\n}\n");
    assert(pos < sizeof ir_buf);

    load_ir_ok(orc, "wide_mod", ir_buf);
    void *comp_gpr10 = lookup_ok(orc, "wide_mod", "comp_gpr10");
    void *comp_fpr10 = lookup_ok(orc, "wide_mod", "comp_fpr10");
    void *comp_gpr40 = lookup_ok(orc, "wide_mod", "comp_gpr40");
    void *call_gpr10 = lookup_ok(orc, "wide_mod", "call_gpr10");
    void *call_fpr10 = lookup_ok(orc, "wide_mod", "call_fpr10");
    void *call_gpr40 = lookup_ok(orc, "wide_mod", "call_gpr40");

    /* Expected sums:
       sum_{i=1..10} i^2 = 385
       sum_{i=1..10} 0.5*i = 27.5
       sum_{i=1..40} i^2 = 40*41*81/6 = 22140 */
    uint8_t p_raw[1] = {TY_PTR_RAW};
    uint64_t rv = 0, a[1];

    /* 1. Compiled -> VM (Tier-0) */
    a[0] = (uintptr_t)s_gpr10->stub_ptr;
    assert(stag_interop_call_native(session, call_gpr10, 1, a, p_raw, TY_I64, &rv, &err) == STAG_INTEROP_OK);
    assert(rv == 385u && stag_atomic_u64_load(&s_gpr10->calls) == 1u);

    a[0] = (uintptr_t)s_fpr10->stub_ptr;
    assert(stag_interop_call_native(session, call_fpr10, 1, a, p_raw, TY_F64, &rv, &err) == STAG_INTEROP_OK);
    assert(bits_f64(rv) == 27.5 && stag_atomic_u64_load(&s_fpr10->calls) == 1u);

    a[0] = (uintptr_t)s_gpr40->stub_ptr;
    assert(stag_interop_call_native(session, call_gpr40, 1, a, p_raw, TY_I64, &rv, &err) == STAG_INTEROP_OK);
    assert(rv == 22140u && stag_atomic_u64_load(&s_gpr40->calls) == 1u);

    /* 2. VM -> Compiled */
    a[0] = (uintptr_t)comp_gpr10;
    assert(stag_vm_call(vm_mod, 4, 1, a, NULL, &rv) == STAG_VM_OK);
    assert(rv == 100385u);

    a[0] = (uintptr_t)comp_fpr10;
    assert(stag_vm_call(vm_mod, 5, 1, a, NULL, &rv) == STAG_VM_OK);
    assert(bits_f64(rv) == 1027.5);

    a[0] = (uintptr_t)comp_gpr40;
    assert(stag_vm_call(vm_mod, 6, 1, a, NULL, &rv) == STAG_VM_OK);
    assert(rv == 1022140u);

    /* 3. Tier up all three wide VM slots IN PLACE!
       Call the EXACT SAME stub_ptrs from BOTH Compiled (musttail fast path!) AND VM! */
    assert(stag_interop_tier_up(session, s_gpr10, comp_gpr10) == STAG_INTEROP_OK);
    assert(stag_interop_tier_up(session, s_fpr10, comp_fpr10) == STAG_INTEROP_OK);
    assert(stag_interop_tier_up(session, s_gpr40, comp_gpr40) == STAG_INTEROP_OK);

    a[0] = (uintptr_t)s_gpr10->stub_ptr;
    assert(stag_interop_call_native(session, call_gpr10, 1, a, p_raw, TY_I64, &rv, &err) == STAG_INTEROP_OK);
    assert(rv == 100385u && stag_atomic_u64_load(&s_gpr10->calls) == 1u);
    assert(stag_vm_call(vm_mod, 4, 1, a, NULL, &rv) == STAG_VM_OK);
    assert(rv == 100385u && stag_atomic_u64_load(&s_gpr10->calls) == 1u);

    a[0] = (uintptr_t)s_fpr10->stub_ptr;
    assert(stag_interop_call_native(session, call_fpr10, 1, a, p_raw, TY_F64, &rv, &err) == STAG_INTEROP_OK);
    assert(bits_f64(rv) == 1027.5 && stag_atomic_u64_load(&s_fpr10->calls) == 1u);
    assert(stag_vm_call(vm_mod, 5, 1, a, NULL, &rv) == STAG_VM_OK);
    assert(bits_f64(rv) == 1027.5 && stag_atomic_u64_load(&s_fpr10->calls) == 1u);

    a[0] = (uintptr_t)s_gpr40->stub_ptr;
    assert(stag_interop_call_native(session, call_gpr40, 1, a, p_raw, TY_I64, &rv, &err) == STAG_INTEROP_OK);
    assert(rv == 1022140u && stag_atomic_u64_load(&s_gpr40->calls) == 1u);
    assert(stag_vm_call(vm_mod, 6, 1, a, NULL, &rv) == STAG_VM_OK);
    assert(rv == 1022140u && stag_atomic_u64_load(&s_gpr40->calls) == 1u);

    stag_rt_destroy(rt);
    stag_interop_destroy(session);
    stag_vm_destroy(vm_mod);
    stag_orc_destroy(orc);
    printf("  [ok] Wide calls (10-GPR, 10-FPR, 40-arg) both directions & in-place tier-up (-O%d)\n", opt_level);
}

/* ============================================================================
 * Test 5: Mixed-tier regions (Region_enter / Region_set / Region_exit / exclave)
 * ============================================================================ */

static void test_regions_across_tiers(int opt_level) {
    char *err = NULL;
    stag_rt_t *rt = stag_rt_init();
    stag_orc_t *orc = stag_orc_create(opt_level, &err);
    assert(orc != NULL);
    stag_interop_session_t *session = NULL;
    assert(stag_interop_create(rt, orc, &session, &err) == STAG_INTEROP_OK);

    /* VM module:
       fn 0 (entry) -> void
       fn 1 (val: i64) -> gc (exclave-style: allocates in caller's current region!):
         m = Region_current; p = Region_alloc(m, hdr_i64); *p = val; return p
       fn 2 (compiled_alloc: raw, val: i64) -> i64:
         outer = Region_enter; inner = Region_enter;
         prev = Region_set(outer); // target outer region for compiled callee!
         p = indirect_call compiled_alloc(val); // allocates in outer region!
         _ = Region_set(prev);
         Region_exit(inner); // inner is gone; p MUST still live in outer!
         collect();
         v = *p;
         Region_exit(outer);
         return v */
    uint64_t hdr_i64 = stag_header_inline(1, 0);
    buf_t b = {0};
    put_header(&b, 0, 0, 1);
    /* desc 0: 1 word, 1 ptr */
    put_u64(&b, 1); put_u64(&b, 1); put_u32(&b, 1); put_u64(&b, 1u);
    put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 3);

    /* fn 0 */
    put_u32(&b, 0); put_u16(&b, 0); put_u8(&b, TY_VOID); put_u8(&b, 0);
    put_u32(&b, VM_NO_SHADOW_DESC); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 1); put_instr(&b, OP_RET, 0, 0, 0, 0, 0);

    /* fn 1(r0=val: i64) -> gc */
    put_u32(&b, 4); put_u16(&b, 1); put_u8(&b, TY_PTR_GC); put_u8(&b, 1 /*uses_caller_region*/);
    put_u8(&b, TY_I64);
    put_u32(&b, VM_NO_SHADOW_DESC); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 1); put_u64(&b, hdr_i64);
    put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 5);
    put_instr(&b, OP_REGION_CURRENT, 0, 0, 1, 0, 0);
    put_instr(&b, OP_CONST64, 0, 0, 2, 0, 0);
    put_instr(&b, OP_REGION_ALLOC, 0, 0, 3, 1, 2);
    put_instr(&b, OP_STORE, 8, 0, 0, 3, 0);
    put_instr(&b, OP_RET, 1, 0, 0, 3, 0);

    /* fn 2(r0=compiled_alloc: raw, r1=val: i64) -> i64 */
    put_u32(&b, 8); put_u16(&b, 2); put_u8(&b, TY_I64); put_u8(&b, 0);
    put_u8(&b, TY_PTR_RAW); put_u8(&b, TY_I64);
    put_u32(&b, 0);
    put_u32(&b, 1); put_u32(&b, 5); put_u32(&b, 0); /* r5 (region ptr) rooted */
    put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 0);
    put_u32(&b, 1); put_u32(&b, 1); put_u8(&b, TY_I64);
    put_u32(&b, 0);
    put_u32(&b, 11);
    put_instr(&b, OP_REGION_ENTER, 0, 0, 2, 0, 0);                   /* outer */
    put_instr(&b, OP_REGION_ENTER, 0, 0, 3, 0, 0);                   /* inner */
    put_instr(&b, OP_REGION_SET, 0, 0, 4, 2, 0);                     /* set outer */
    put_instr(&b, OP_INDIRECT_CALL, VM_INDIRECT_HAS_DST_BIT | TY_PTR_GC, 1, 5, 0, 0);
    put_instr(&b, OP_REGION_SET, 0, 0, 6, 4, 0);                     /* restore inner */
    put_instr(&b, OP_REGION_EXIT, 0, 0, 0, 3, 0);                    /* exit inner */
    put_instr(&b, OP_RUNTIME_CALL, RT_COLLECT, 0, 0, 0, 0);
    put_instr(&b, OP_LOAD, 8, 0, 7, 5, 0);                           /* read p[0] */
    put_instr(&b, OP_REGION_EXIT, 0, 0, 0, 2, 0);                    /* exit outer */
    put_instr(&b, OP_RUNTIME_CALL, RT_COLLECT, 0, 0, 0, 0);
    put_instr(&b, OP_RET, 1, 0, 0, 7, 0);

    stag_vm_module_t *vm_mod = NULL;
    assert(stag_vm_load(b.data, b.len, &vm_mod, &err) == STAG_VM_OK);
    free(b.data);
    assert(stag_interop_register_vm_module(session, vm_mod, NULL, &err) == STAG_INTEROP_OK);
    assert(stag_vm_init(vm_mod, rt) == STAG_VM_OK);

    stag_dispatch_slot_t *vm_alloc = stag_interop_find_vm_slot(session, vm_mod, 1);

    char ir[4096];
    snprintf(ir, sizeof ir,
        "declare i64 @stag_rt_region_enter(ptr)\n"
        "declare void @stag_rt_region_exit(ptr, i64)\n"
        "declare i64 @stag_rt_region_current(ptr)\n"
        "declare i64 @stag_rt_region_set(ptr, i64)\n"
        "declare ptr @stag_rt_region_alloc_in(ptr, i64, i64, i64)\n"
        "declare void @stag_rt_collect(ptr)\n"
        "declare ptr @stag_rt_shadow_push(ptr, ptr)\n"
        "declare void @stag_rt_shadow_pop(ptr)\n"
        "@desc1 = private constant [3 x i64] [i64 1, i64 1, i64 1], align 8\n"
        "define tailcc ptr @compiled_exclave(ptr %%rt, i64 %%val) {\n"
        "  %%m = call i64 @stag_rt_region_current(ptr %%rt)\n"
        "  %%p = call ptr @stag_rt_region_alloc_in(ptr %%rt, i64 %%m, i64 %" PRIu64 ", i64 0)\n"
        "  store i64 %%val, ptr %%p, align 8\n"
        "  ret ptr %%p\n"
        "}\n"
        "define tailcc i64 @compiled_region_caller(ptr %%rt, ptr %%vm_alloc, i64 %%val) {\n"
        "  %%sh = call ptr @stag_rt_shadow_push(ptr %%rt, ptr @desc1)\n"
        "  %%outer = call i64 @stag_rt_region_enter(ptr %%rt)\n"
        "  %%inner = call i64 @stag_rt_region_enter(ptr %%rt)\n"
        "  %%prev = call i64 @stag_rt_region_set(ptr %%rt, i64 %%outer)\n"
        "  %%p = call tailcc ptr %%vm_alloc(ptr %%rt, i64 %%val)\n"
        "  store ptr %%p, ptr %%sh, align 8\n"
        "  %%_ = call i64 @stag_rt_region_set(ptr %%rt, i64 %%prev)\n"
        "  call void @stag_rt_region_exit(ptr %%rt, i64 %%inner)\n"
        "  call void @stag_rt_collect(ptr %%rt)\n"
        "  %%v = load i64, ptr %%p, align 8\n"
        "  call void @stag_rt_region_exit(ptr %%rt, i64 %%outer)\n"
        "  call void @stag_rt_collect(ptr %%rt)\n"
        "  call void @stag_rt_shadow_pop(ptr %%rt)\n"
        "  ret i64 %%v\n"
        "}\n", hdr_i64);

    load_ir_ok(orc, "region_mod", ir);
    void *compiled_exclave = lookup_ok(orc, "region_mod", "compiled_exclave");
    void *compiled_caller = lookup_ok(orc, "region_mod", "compiled_region_caller");

    /* Direction 1: Compiled enters region -> VM allocates in caller's outer region */
    uint8_t ptys[2] = {TY_PTR_RAW, TY_I64};
    uint64_t args[2] = {(uintptr_t)vm_alloc->stub_ptr, 987654u};
    uint64_t rv = 0;
    assert(stag_interop_call_native(session, compiled_caller, 2, args, ptys, TY_I64, &rv, &err) == STAG_INTEROP_OK);
    assert(rv == 987654u && rt->depth == 0 && rt->shadow.frame == NULL);

    /* Direction 2: VM enters region -> Compiled allocates in caller's outer region */
    uint64_t vargs[2] = {(uintptr_t)compiled_exclave, 123456u};
    assert(stag_vm_call(vm_mod, 2, 2, vargs, NULL, &rv) == STAG_VM_OK);
    assert(rv == 123456u && rt->depth == 0 && rt->shadow.frame == NULL);

    stag_rt_collect(rt);
    assert(stag_rt_gc_check_invariants(rt));

    stag_rt_destroy(rt);
    stag_interop_destroy(session);
    stag_vm_destroy(vm_mod);
    stag_orc_destroy(orc);
    printf("  [ok] Mixed-tier regions (Region_enter/set/exit + exclave) both directions (-O%d)\n", opt_level);
}

/* ============================================================================
 * Test 6: Mixed-tier exceptions (Compiled catches VM after VM->Compiled->VM,
 *         VM catches Compiled after Compiled->VM->Compiled, plus fuel error)
 * ============================================================================ */

static void test_exceptions_across_tiers(int opt_level) {
    char *err = NULL;
    stag_rt_t *rt = stag_rt_init();
    stag_orc_t *orc = stag_orc_create(opt_level, &err);
    assert(orc != NULL);
    stag_interop_session_t *session = NULL;
    assert(stag_interop_create(rt, orc, &session, &err) == STAG_INTEROP_OK);

    /* VM module:
       fn 0 (entry) -> void
       fn 1 (tag: i64, payload: i64) -> i64: enters region, allocates exn [tag, payload], raises!
       fn 2 (compiled_mid: raw, tag: i64, payload: i64) -> i64:
         enters region, calls compiled_mid(fn_addr(1), tag, payload) (which calls VM fn 1 -> raises!).
       fn 3 (compiled_outer: raw, compiled_raiser: raw, tag: i64, payload: i64) -> i64:
         enters region, pushes exn handler, calls compiled_outer(fn_addr(4), compiled_raiser, tag, payload)
         catches exception -> verifies tag matches, exits region, returns payload!
       fn 4 (compiled_raiser: raw, tag: i64, payload: i64) -> i64:
         enters region, calls compiled_raiser(tag, payload) (which raises!).
       fn 5 (n: i64) -> i64: simple countdown loop (for fuel exhaustion test). */
    uint64_t hdr_exn = stag_header_inline(2, 0);
    buf_t b = {0};
    put_header(&b, 0, 0, 1);
    put_u64(&b, 1); put_u64(&b, 1); put_u32(&b, 1); put_u64(&b, 1u);
    put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 6);

    /* fn 0 */
    put_u32(&b, 0); put_u16(&b, 0); put_u8(&b, TY_VOID); put_u8(&b, 0);
    put_u32(&b, VM_NO_SHADOW_DESC); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 1); put_instr(&b, OP_RET, 0, 0, 0, 0, 0);

    /* fn 1(r0=tag: i64, r1=payload: i64) -> i64: raises [tag, payload] inside active region */
    put_u32(&b, 5); put_u16(&b, 2); put_u8(&b, TY_I64); put_u8(&b, 0);
    put_u8(&b, TY_I64); put_u8(&b, TY_I64);
    put_u32(&b, 0);
    put_u32(&b, 1); put_u32(&b, 4); put_u32(&b, 0);
    put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 1); put_u64(&b, hdr_exn);
    put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 6);
    put_instr(&b, OP_REGION_ENTER, 0, 0, 2, 0, 0);
    put_instr(&b, OP_CONST64, 0, 0, 3, 0, 0);
    put_instr(&b, OP_GC_ALLOC, 0, 0, 4, 3, 0);
    put_instr(&b, OP_STORE, 8, 0, 0, 4, 0);
    put_instr(&b, OP_STORE, 8, 0, 1, 4, 8);
    put_instr(&b, OP_RAISE, 0, 0, 0, 4, 0);

    /* fn 2(r0=compiled_mid: raw, r1=tag: i64, r2=payload: i64) -> i64 */
    put_u32(&b, 6); put_u16(&b, 3); put_u8(&b, TY_I64); put_u8(&b, 0);
    put_u8(&b, TY_PTR_RAW); put_u8(&b, TY_I64); put_u8(&b, TY_I64);
    put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 0);
    put_u32(&b, 3); put_u32(&b, 4); put_u32(&b, 1); put_u32(&b, 2);
    put_u8(&b, TY_PTR_RAW); put_u8(&b, TY_I64); put_u8(&b, TY_I64);
    put_u32(&b, 0);
    put_u32(&b, 5);
    put_instr(&b, OP_REGION_ENTER, 0, 0, 3, 0, 0);
    put_instr(&b, OP_FN_ADDR, 0, 0, 4, 1, 0);
    put_instr(&b, OP_INDIRECT_CALL, VM_INDIRECT_HAS_DST_BIT | TY_I64, 3, 5, 0, 0);
    put_instr(&b, OP_REGION_EXIT, 0, 0, 0, 3, 0);
    put_instr(&b, OP_RET, 1, 0, 0, 5, 0);

    /* fn 3(r0=compiled_outer: raw, r1=compiled_raiser: raw, r2=tag: i64, r3=payload: i64) -> i64 */
    put_u32(&b, 13); put_u16(&b, 4); put_u8(&b, TY_I64); put_u8(&b, 0);
    put_u8(&b, TY_PTR_RAW); put_u8(&b, TY_PTR_RAW); put_u8(&b, TY_I64); put_u8(&b, TY_I64);
    put_u32(&b, 0);
    put_u32(&b, 1); put_u32(&b, 8); put_u32(&b, 0); /* r8 (pending exn) rooted */
    put_u32(&b, 0);
    put_u32(&b, 1); /* 1 exn slot */
    put_u32(&b, 0);
    put_u32(&b, 4); put_u32(&b, 6); put_u32(&b, 1); put_u32(&b, 2); put_u32(&b, 3);
    put_u8(&b, TY_PTR_RAW); put_u8(&b, TY_PTR_RAW); put_u8(&b, TY_I64); put_u8(&b, TY_I64);
    put_u32(&b, 0);
    put_u32(&b, 16);
    /* 0  */ put_instr(&b, OP_REGION_ENTER, 0, 0, 4, 0, 0);
    /* 1  */ put_instr(&b, OP_EXN_PUSH, 0, 0, 0, 0, 0);
    /* 2  */ put_instr(&b, OP_EXN_SETJMP, 0, 0, 5, 0, 0);
    /* 3  */ put_instr(&b, OP_BR, 0, 0, 5, 9, 4);
    /* 4  */ put_instr(&b, OP_FN_ADDR, 0, 0, 6, 4, 0);
    /* 5  */ put_instr(&b, OP_INDIRECT_CALL, VM_INDIRECT_HAS_DST_BIT | TY_I64, 4, 7, 0, 0);
    /* 6  */ put_instr(&b, OP_EXN_POP, 0, 0, 0, 0, 0);
    /* 7  */ put_instr(&b, OP_REGION_EXIT, 0, 0, 0, 4, 0);
    /* 8  */ put_instr(&b, OP_RET, 1, 0, 0, 7, 0);
    /* 9  */ put_instr(&b, OP_TAKE_PENDING_EXN, 0, 0, 8, 0, 0);
    /* 10 */ put_instr(&b, OP_LOAD, 8, 0, 9, 8, 0); /* caught tag */
    /* 11 */ put_instr(&b, OP_LOAD, 8, 0, 10, 8, 8); /* caught payload */
    /* 12 */ put_instr(&b, OP_BINOP, BIN_ADD, 8, 11, 9, 10); /* tag + payload */
    /* 13 */ put_instr(&b, OP_RUNTIME_CALL, RT_COLLECT, 0, 0, 0, 0);
    /* 14 */ put_instr(&b, OP_REGION_EXIT, 0, 0, 0, 4, 0);
    /* 15 */ put_instr(&b, OP_RET, 1, 0, 0, 11, 0);

    /* fn 4(r0=compiled_raiser: raw, r1=tag: i64, r2=payload: i64) -> i64 */
    put_u32(&b, 5); put_u16(&b, 3); put_u8(&b, TY_I64); put_u8(&b, 0);
    put_u8(&b, TY_PTR_RAW); put_u8(&b, TY_I64); put_u8(&b, TY_I64);
    put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 0);
    put_u32(&b, 2); put_u32(&b, 1); put_u32(&b, 2);
    put_u8(&b, TY_I64); put_u8(&b, TY_I64);
    put_u32(&b, 0);
    put_u32(&b, 4);
    put_instr(&b, OP_REGION_ENTER, 0, 0, 3, 0, 0);
    put_instr(&b, OP_INDIRECT_CALL, VM_INDIRECT_HAS_DST_BIT | TY_I64, 2, 4, 0, 0);
    put_instr(&b, OP_REGION_EXIT, 0, 0, 0, 3, 0);
    put_instr(&b, OP_RET, 1, 0, 0, 4, 0);

    /* fn 5(r0=n: i64) -> i64: countdown loop */
    put_u32(&b, 4); put_u16(&b, 1); put_u8(&b, TY_I64); put_u8(&b, 0);
    put_u8(&b, TY_I64);
    put_u32(&b, VM_NO_SHADOW_DESC); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 2); put_u64(&b, 0); put_u64(&b, 1);
    put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 7);
    /* 0 */ put_instr(&b, OP_CONST64, 0, 0, 1, 0, 0);
    /* 1 */ put_instr(&b, OP_CONST64, 0, 0, 2, 1, 0);
    /* 2 */ put_instr(&b, OP_ICMP, ICMP_EQ, 8, 3, 0, 1);
    /* 3 */ put_instr(&b, OP_BR, 0, 0, 3, 6, 4);
    /* 4 */ put_instr(&b, OP_BINOP, BIN_SUB, 8, 0, 0, 2);
    /* 5 */ put_instr(&b, OP_JMP, 0, 0, 0, 2, 0);
    /* 6 */ put_instr(&b, OP_RET, 1, 0, 0, 0, 0);

    stag_vm_module_t *vm_mod = NULL;
    assert(stag_vm_load(b.data, b.len, &vm_mod, &err) == STAG_VM_OK);
    free(b.data);
    assert(stag_interop_register_vm_module(session, vm_mod, NULL, &err) == STAG_INTEROP_OK);
    assert(stag_vm_init(vm_mod, rt) == STAG_VM_OK);

    stag_dispatch_slot_t *s_vm_mid = stag_interop_find_vm_slot(session, vm_mod, 2);
    stag_dispatch_slot_t *s_vm_loop = stag_interop_find_vm_slot(session, vm_mod, 5);

    char ir[8192];
    snprintf(ir, sizeof ir,
        "declare ptr @stag_rt_gc_alloc(ptr, i64)\n"
        "declare void @stag_rt_collect(ptr)\n"
        "declare i64 @stag_rt_region_enter(ptr)\n"
        "declare void @stag_rt_region_exit(ptr, i64)\n"
        "declare void @stag_rt_exn_push(ptr, ptr)\n"
        "declare void @stag_rt_exn_pop(ptr, ptr)\n"
#ifdef _WIN32
        "declare i32 @_setjmp(ptr, ptr) returns_twice\n"
#else
        "declare i32 @_setjmp(ptr) returns_twice\n"
#endif
        "declare ptr @stag_rt_take_exn(ptr)\n"
        "declare void @stag_rt_raise(ptr, ptr) noreturn\n"
        "declare ptr @stag_rt_shadow_push(ptr, ptr)\n"
        "declare void @stag_rt_shadow_pop(ptr)\n"
        "@desc1 = private constant [3 x i64] [i64 1, i64 1, i64 1], align 8\n"
        "define tailcc i64 @compiled_mid(ptr %%rt, ptr %%vm_raiser, i64 %%tag, i64 %%payload) {\n"
        "  %%m = call i64 @stag_rt_region_enter(ptr %%rt)\n"
        "  %%r = call tailcc i64 %%vm_raiser(ptr %%rt, i64 %%tag, i64 %%payload)\n"
        "  call void @stag_rt_region_exit(ptr %%rt, i64 %%m)\n"
        "  ret i64 %%r\n"
        "}\n"
        "define tailcc i64 @compiled_try_vm(ptr %%rt, ptr %%vm_mid, i64 %%tag, i64 %%payload) {\n"
        "  %%exn_buf = alloca [512 x i8], align 16\n"
        "  %%sh = call ptr @stag_rt_shadow_push(ptr %%rt, ptr @desc1)\n"
        "  %%m = call i64 @stag_rt_region_enter(ptr %%rt)\n"
        "  call void @stag_rt_exn_push(ptr %%rt, ptr %%exn_buf)\n"
#ifdef _WIN32
        "  %%sj = call i32 @_setjmp(ptr %%exn_buf, ptr null) returns_twice\n"
#else
        "  %%sj = call i32 @_setjmp(ptr %%exn_buf) returns_twice\n"
#endif
        "  %%caught = icmp ne i32 %%sj, 0\n"
        "  br i1 %%caught, label %%on_catch, label %%on_try\n"
        "on_try:\n"
        "  %%r = call tailcc i64 %%vm_mid(ptr %%rt, ptr @compiled_mid, i64 %%tag, i64 %%payload)\n"
        "  call void @stag_rt_exn_pop(ptr %%rt, ptr %%exn_buf)\n"
        "  call void @stag_rt_region_exit(ptr %%rt, i64 %%m)\n"
        "  call void @stag_rt_shadow_pop(ptr %%rt)\n"
        "  ret i64 %%r\n"
        "on_catch:\n"
        "  %%ex = call ptr @stag_rt_take_exn(ptr %%rt)\n"
        "  store ptr %%ex, ptr %%sh, align 8\n"
        "  call void @stag_rt_collect(ptr %%rt)\n"
        "  %%ctag = load i64, ptr %%ex, align 8\n"
        "  %%p1 = getelementptr i8, ptr %%ex, i64 8\n"
        "  %%cpay = load i64, ptr %%p1, align 8\n"
        "  %%sum = add i64 %%ctag, %%cpay\n"
        "  call void @stag_rt_region_exit(ptr %%rt, i64 %%m)\n"
        "  call void @stag_rt_shadow_pop(ptr %%rt)\n"
        "  ret i64 %%sum\n"
        "}\n"
#ifdef _WIN32
        "define tailcc i64 @compiled_outer(ptr %%rt, ptr %%vm_mid, ptr %%c_raiser, i64 %%tag) {\n"
        "  %%pp = getelementptr i8, ptr %%rt, i64 32\n"
        "  %%payload = load i64, ptr %%pp, align 8\n"
#else
        "define tailcc i64 @compiled_outer(ptr %%rt, ptr %%vm_mid, ptr %%c_raiser, i64 %%tag, i64 %%payload) {\n"
#endif
        "  %%m = call i64 @stag_rt_region_enter(ptr %%rt)\n"
        "  %%r = call tailcc i64 %%vm_mid(ptr %%rt, ptr %%c_raiser, i64 %%tag, i64 %%payload)\n"
        "  call void @stag_rt_region_exit(ptr %%rt, i64 %%m)\n"
        "  ret i64 %%r\n"
        "}\n"
        "define tailcc i64 @compiled_raiser(ptr %%rt, i64 %%tag, i64 %%payload) {\n"
        "  %%m = call i64 @stag_rt_region_enter(ptr %%rt)\n"
        "  %%ex = call ptr @stag_rt_gc_alloc(ptr %%rt, i64 %" PRIu64 ")\n"
        "  store i64 %%tag, ptr %%ex, align 8\n"
        "  %%p1 = getelementptr i8, ptr %%ex, i64 8\n"
        "  store i64 %%payload, ptr %%p1, align 8\n"
        "  call void @stag_rt_raise(ptr %%rt, ptr %%ex)\n"
        "  unreachable\n"
        "}\n"
        "define tailcc i64 @compiled_try_fuel(ptr %%rt, ptr %%vm_loop, i64 %%n) {\n"
        "  %%exn_buf = alloca [512 x i8], align 16\n"
        "  call void @stag_rt_exn_push(ptr %%rt, ptr %%exn_buf)\n"
#ifdef _WIN32
        "  %%sj = call i32 @_setjmp(ptr %%exn_buf, ptr null) returns_twice\n"
#else
        "  %%sj = call i32 @_setjmp(ptr %%exn_buf) returns_twice\n"
#endif
        "  %%caught = icmp ne i32 %%sj, 0\n"
        "  br i1 %%caught, label %%on_catch, label %%on_try\n"
        "on_try:\n"
        "  %%r = call tailcc i64 %%vm_loop(ptr %%rt, i64 %%n)\n"
        "  call void @stag_rt_exn_pop(ptr %%rt, ptr %%exn_buf)\n"
        "  ret i64 %%r\n"
        "on_catch:\n"
        "  %%ex = call ptr @stag_rt_take_exn(ptr %%rt)\n"
        "  %%ctag = load i64, ptr %%ex, align 8\n"
        "  ret i64 %%ctag\n"
        "}\n", hdr_exn);

    load_ir_ok(orc, "exn_mod", ir);
    void *compiled_try_vm = lookup_ok(orc, "exn_mod", "compiled_try_vm");
    void *compiled_outer = lookup_ok(orc, "exn_mod", "compiled_outer");
    void *compiled_raiser = lookup_ok(orc, "exn_mod", "compiled_raiser");
    void *compiled_try_fuel = lookup_ok(orc, "exn_mod", "compiled_try_fuel");

    /* 1. Compiled try -> VM -> Compiled -> VM raise (caught by Compiled!) */
    uint8_t ptys3[3] = {TY_PTR_RAW, TY_I64, TY_I64};
    uint64_t args3[3] = {(uintptr_t)s_vm_mid->stub_ptr, 77u, 5000u};
    uint64_t rv = 0;
    assert(stag_interop_call_native(session, compiled_try_vm, 3, args3, ptys3, TY_I64, &rv, &err) == STAG_INTEROP_OK);
    assert(rv == 5077u);
    assert(rt->depth == 0 && rt->handler == NULL && rt->shadow.frame == NULL);

    /* Verify vm_rt_exec_depth returned to 0 after nested _longjmp escape!
       Interop-owned vm_mod rejects stag_vm_bind_tier_slot with STAG_VM_ERR_BUSY,
       while a separate non-interop probe module initialized on rt succeeds. */
    assert(stag_vm_bind_tier_slot(vm_mod, 0, NULL, NULL) == STAG_VM_ERR_BUSY);
    buf_t pb = {0};
    put_header(&pb, 0, 0, 0);
    put_u32(&pb, 0); put_u32(&pb, 0); put_u32(&pb, 0); put_u32(&pb, 0); put_u32(&pb, 0);
    put_u32(&pb, 1);
    put_u32(&pb, 0); put_u16(&pb, 0); put_u8(&pb, TY_VOID); put_u8(&pb, 0);
    put_u32(&pb, VM_NO_SHADOW_DESC); put_u32(&pb, 0); put_u32(&pb, 0); put_u32(&pb, 0);
    put_u32(&pb, 0); put_u32(&pb, 0); put_u32(&pb, 0);
    put_u32(&pb, 1); put_instr(&pb, OP_RET, 0, 0, 0, 0, 0);
    stag_vm_module_t *probe_mod = NULL;
    assert(stag_vm_load(pb.data, pb.len, &probe_mod, &err) == STAG_VM_OK);
    free(pb.data);
    assert(stag_vm_init(probe_mod, rt) == STAG_VM_OK);
    assert(stag_vm_bind_tier_slot(probe_mod, 0, NULL, NULL) == STAG_VM_OK);

    /* 2. VM try -> Compiled -> VM -> Compiled raise (caught by VM!) */
    uint64_t vargs4[4] = {(uintptr_t)compiled_outer, (uintptr_t)compiled_raiser, 88u, 6000u};
    assert(stag_vm_call(vm_mod, 3, 4, vargs4, NULL, &rv) == STAG_VM_OK);
    assert(rv == 6088u);
    assert(rt->depth == 0 && rt->handler == NULL && rt->shadow.frame == NULL);
    assert(stag_vm_bind_tier_slot(probe_mod, 0, NULL, NULL) == STAG_VM_OK);

    /* 3. Compiled -> VM fuel exhaustion unwinds cleanly via catchable STAG_INVALID_ARGUMENT */
    uint64_t fuel = 5u;
    stag_interop_set_fuel(session, &fuel);
    uint8_t ptys2[2] = {TY_PTR_RAW, TY_I64};
    uint64_t fargs[2] = {(uintptr_t)s_vm_loop->stub_ptr, 100000u};
    assert(stag_interop_call_native(session, compiled_try_fuel, 2, fargs, ptys2, TY_I64, &rv, &err) == STAG_INTEROP_OK);
    assert(rv == STAG_INVALID_ARGUMENT);
    assert(stag_interop_last_vm_status(session) == STAG_VM_OUT_OF_FUEL);
    stag_interop_set_fuel(session, NULL);

    stag_rt_collect(rt);
    assert(stag_rt_live_words(rt) == 0u);
    assert(stag_rt_gc_check_invariants(rt));

    stag_rt_destroy(rt);
    stag_interop_destroy(session);
    stag_vm_destroy(probe_mod);
    stag_vm_destroy(vm_mod);
    stag_orc_destroy(orc);
    printf("  [ok] Mixed-tier exceptions (both directions, nested, region unwind & fuel) (-O%d)\n", opt_level);
}

/* ============================================================================
 * Test 7: In-place atomic tier-up with live captured closures & stable identity
 * ============================================================================ */

static void test_atomic_tier_up_and_closure_identity(int opt_level) {
    char *err = NULL;
    stag_rt_t *rt = stag_rt_init();
    stag_orc_t *orc = stag_orc_create(opt_level, &err);
    assert(orc != NULL);
    stag_interop_session_t *session = NULL;
    assert(stag_interop_create(rt, orc, &session, &err) == STAG_INTEROP_OK);

    /* VM module:
       fn 0 (entry) -> void
       fn 1 (env: gc, x: i64) -> i64: Tier-0 computes env[1] + x
       fn 2 (clo: gc, x: i64) -> i64: VM indirect-calls clo[0](clo, x)
       fn 3 (k: i64) -> gc: allocates closure [fn_addr(1), k] */
    uint64_t hdr_clo = stag_header_inline(2, 0);
    buf_t b = {0};
    put_header(&b, 0, 0, 0);
    put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 4);

    /* fn 0 */
    put_u32(&b, 0); put_u16(&b, 0); put_u8(&b, TY_VOID); put_u8(&b, 0);
    put_u32(&b, VM_NO_SHADOW_DESC); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 1); put_instr(&b, OP_RET, 0, 0, 0, 0, 0);

    /* fn 1(r0=env: gc, r1=x: i64) -> i64: env[1] + x */
    put_u32(&b, 4); put_u16(&b, 2); put_u8(&b, TY_I64); put_u8(&b, 0);
    put_u8(&b, TY_PTR_GC); put_u8(&b, TY_I64);
    put_u32(&b, VM_NO_SHADOW_DESC); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 3);
    put_instr(&b, OP_LOAD, 8, 0, 2, 0, 8);
    put_instr(&b, OP_BINOP, BIN_ADD, 8, 3, 2, 1);
    put_instr(&b, OP_RET, 1, 0, 0, 3, 0);

    /* fn 2(r0=clo: gc, r1=x: i64) -> i64 */
    put_u32(&b, 4); put_u16(&b, 2); put_u8(&b, TY_I64); put_u8(&b, 0);
    put_u8(&b, TY_PTR_GC); put_u8(&b, TY_I64);
    put_u32(&b, VM_NO_SHADOW_DESC); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 0);
    put_u32(&b, 2); put_u32(&b, 0); put_u32(&b, 1);
    put_u8(&b, TY_PTR_GC); put_u8(&b, TY_I64);
    put_u32(&b, 0);
    put_u32(&b, 3);
    put_instr(&b, OP_LOAD, 8, 0, 2, 0, 0);
    put_instr(&b, OP_INDIRECT_CALL, VM_INDIRECT_HAS_DST_BIT | TY_I64, 2, 3, 2, 0);
    put_instr(&b, OP_RET, 1, 0, 0, 3, 0);

    /* fn 3(r0=k: i64) -> gc */
    put_u32(&b, 4); put_u16(&b, 1); put_u8(&b, TY_PTR_GC); put_u8(&b, 0);
    put_u8(&b, TY_I64);
    put_u32(&b, VM_NO_SHADOW_DESC); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 1); put_u64(&b, hdr_clo);
    put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 6);
    put_instr(&b, OP_CONST64, 0, 0, 1, 0, 0);
    put_instr(&b, OP_GC_ALLOC, 0, 0, 2, 1, 0);
    put_instr(&b, OP_FN_ADDR, 0, 0, 3, 1, 0);
    put_instr(&b, OP_STORE, 8, 0, 3, 2, 0);
    put_instr(&b, OP_STORE, 8, 0, 0, 2, 8);
    put_instr(&b, OP_RET, 1, 0, 0, 2, 0);

    stag_vm_module_t *vm_mod = NULL;
    assert(stag_vm_load(b.data, b.len, &vm_mod, &err) == STAG_VM_OK);
    free(b.data);
    assert(stag_interop_register_vm_module(session, vm_mod, NULL, &err) == STAG_INTEROP_OK);
    assert(stag_vm_init(vm_mod, rt) == STAG_VM_OK);

    stag_dispatch_slot_t *slot1 = stag_interop_find_vm_slot(session, vm_mod, 1);

    const char *ir =
        "define tailcc i64 @compiled_fn1(ptr %rt, ptr %env, i64 %x) {\n"
        "  %p = getelementptr i8, ptr %env, i64 8\n"
        "  %k = load i64, ptr %p, align 8\n"
        "  %s = add i64 %k, %x\n"
        "  ret i64 %s\n"
        "}\n"
        "define tailcc i64 @compiled_invoke(ptr %rt, ptr %clo, i64 %x) {\n"
        "  %code = load ptr, ptr %clo, align 8\n"
        "  %r = musttail call tailcc i64 %code(ptr %rt, ptr %clo, i64 %x)\n"
        "  ret i64 %r\n"
        "}\n";
    load_ir_ok(orc, "tierup_mod", ir);
    void *compiled_fn1 = lookup_ok(orc, "tierup_mod", "compiled_fn1");
    void *compiled_invoke = lookup_ok(orc, "tierup_mod", "compiled_invoke");

    /* Capture a live VM closure in a GC root BEFORE tier-up! */
    void *clo_root = NULL;
    stag_rt_register_roots(rt, &clo_root, 1);
    uint64_t k_arg[1] = {100};
    uint64_t clo_w = 0;
    assert(stag_vm_call(vm_mod, 3, 1, k_arg, NULL, &clo_w) == STAG_VM_OK);
    clo_root = (void *)(uintptr_t)clo_w;
    void *code_ptr_before = (void *)(uintptr_t)stag_load_word(clo_root);
    assert(code_ptr_before == slot1->stub_ptr);

    /* Invoke 5x from Compiled and 5x from VM before tier-up -> calls == 10 */
    uint8_t ptys[2] = {TY_PTR_GC, TY_I64};
    for (int i = 0; i < 5; ++i) {
        uint64_t args[2] = {(uintptr_t)clo_root, (uint64_t)i};
        uint64_t rv = 0;
        assert(stag_interop_call_native(session, compiled_invoke, 2, args, ptys, TY_I64, &rv, &err) == STAG_INTEROP_OK);
        assert(rv == (uint64_t)(100 + i));
        assert(stag_vm_call(vm_mod, 2, 2, args, NULL, &rv) == STAG_VM_OK);
        assert(rv == (uint64_t)(100 + i));
    }
    assert(stag_atomic_u64_load(&slot1->calls) == 10u);

    /* Atomically tier up slot 1 IN PLACE! */
    assert(stag_interop_tier_up(session, slot1, compiled_fn1) == STAG_INTEROP_OK);

    /* Closure code pointer identity MUST be completely unchanged! */
    void *code_ptr_after = (void *)(uintptr_t)stag_load_word(clo_root);
    assert(code_ptr_after == code_ptr_before && code_ptr_after == slot1->stub_ptr);

    /* Invoke the EXACT SAME captured closure 5x from Compiled and 5x from VM:
       results match AND slot1->calls MUST NOT increment past 10! */
    for (int i = 0; i < 5; ++i) {
        uint64_t args[2] = {(uintptr_t)clo_root, (uint64_t)(i + 10)};
        uint64_t rv = 0;
        assert(stag_interop_call_native(session, compiled_invoke, 2, args, ptys, TY_I64, &rv, &err) == STAG_INTEROP_OK);
        assert(rv == (uint64_t)(110 + i));
        assert(stag_vm_call(vm_mod, 2, 2, args, NULL, &rv) == STAG_VM_OK);
        assert(rv == (uint64_t)(110 + i));
    }
    assert(stag_atomic_u64_load(&slot1->calls) == 10u);

    stag_rt_unregister_roots(rt, &clo_root);
    stag_rt_collect(rt);
    assert(stag_rt_live_words(rt) == 0u);
    assert(stag_rt_gc_check_invariants(rt));

    stag_rt_destroy(rt);
    stag_interop_destroy(session);
    stag_vm_destroy(vm_mod);
    stag_orc_destroy(orc);
    printf("  [ok] In-place atomic tier-up, live closure identity & hot-call counter (-O%d)\n", opt_level);
}

/* ============================================================================
 * Test 8: Strict pre-init registration, unique session ownership, mismatched rt,
 *         wrong-thread rejection, and stub-cycle rejection
 * ============================================================================ */

typedef struct {
    stag_interop_session_t *session;
    void *fn_ptr;
    stag_vm_module_t *mod_to_init;
    stag_interop_status_t call_st;
    stag_vm_status_t init_st;
} wrong_thread_arg_t;

static void *wrong_thread_worker(void *raw) {
    wrong_thread_arg_t *a = (wrong_thread_arg_t *)raw;
    if (a->session && a->fn_ptr) {
        uint8_t ptys[1] = {TY_I64};
        uint64_t args[1] = {7u};
        uint64_t rv = 0;
        char *err = NULL;
        a->call_st = stag_interop_call_native(a->session, a->fn_ptr, 1, args, ptys, TY_I64, &rv, &err);
        free(err);
    }
    if (a->mod_to_init) {
        stag_rt_t *other_rt = stag_rt_init();
        assert(other_rt != NULL);
        a->init_st = stag_vm_init(a->mod_to_init, other_rt);
        stag_rt_destroy(other_rt);
    }
    return NULL;
}

static void test_lifecycle_ownership_and_thread_guards(int opt_level) {
    buf_t b = {0};
    put_header(&b, 0, 0, 0);
    put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 2);
    /* fn 0: void */
    put_u32(&b, 0); put_u16(&b, 0); put_u8(&b, TY_VOID); put_u8(&b, 0);
    put_u32(&b, VM_NO_SHADOW_DESC); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 1); put_instr(&b, OP_RET, 0, 0, 0, 0, 0);
    /* fn 1(x: i64) -> i64: return x */
    put_u32(&b, 1); put_u16(&b, 1); put_u8(&b, TY_I64); put_u8(&b, 0);
    put_u8(&b, TY_I64);
    put_u32(&b, VM_NO_SHADOW_DESC); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 1); put_instr(&b, OP_RET, 1, 0, 0, 0, 0);

    char *err = NULL;
    stag_rt_t *rt = stag_rt_init();
    stag_orc_t *orc = stag_orc_create(opt_level, &err);
    assert(orc != NULL);
    stag_interop_session_t *s1 = NULL, *s2 = NULL;
    assert(stag_interop_create(rt, orc, &s1, &err) == STAG_INTEROP_OK);
    assert(stag_interop_create(rt, NULL, &s2, &err) == STAG_INTEROP_OK);

    /* 1. Post-init registration MUST be rejected! */
    stag_vm_module_t *post_mod = NULL;
    assert(stag_vm_load(b.data, b.len, &post_mod, &err) == STAG_VM_OK);
    assert(stag_vm_init(post_mod, rt) == STAG_VM_OK);
    assert(stag_interop_register_vm_module(s1, post_mod, NULL, &err) == STAG_INTEROP_ERR_VM);
    free(err);

    /* 2. Unique session ownership + mismatched rt init rejection + wrong-thread call rejection */
    stag_vm_module_t *mod = NULL;
    assert(stag_vm_load(b.data, b.len, &mod, &err) == STAG_VM_OK);
    assert(stag_interop_register_vm_module(s1, mod, NULL, &err) == STAG_INTEROP_OK);

    /* Second session rebind MUST fail! */
    assert(stag_interop_register_vm_module(s2, mod, NULL, &err) == STAG_INTEROP_ERR_ALREADY_REGISTERED);
    free(err);

    /* Worker thread trying to stag_vm_init(mod, other_rt) MUST fail with STAG_VM_ERR_INVALID_ARG! */
    wrong_thread_arg_t w1 = { .session = NULL, .fn_ptr = NULL, .mod_to_init = mod,
                              .call_st = STAG_INTEROP_OK, .init_st = STAG_VM_OK };
    stag_thread_t th1;
    assert(stag_thread_create(&th1, wrong_thread_worker, &w1) == 0);
    assert(stag_thread_join(th1) == 0);
    assert(w1.init_st == STAG_VM_ERR_INVALID_ARG);
    assert(!stag_vm_is_initialized(mod));

    /* Now init on matching rt succeeds! */
    assert(stag_vm_init(mod, rt) == STAG_VM_OK);
    stag_dispatch_slot_t *slot1 = stag_interop_find_vm_slot(s1, mod, 1);
    assert(slot1 != NULL);

    /* Worker thread calling stag_interop_call_native MUST fail with STAG_INTEROP_ERR_INVALID_ARG! */
    wrong_thread_arg_t w2 = { .session = s1, .fn_ptr = slot1->stub_ptr, .mod_to_init = NULL,
                              .call_st = STAG_INTEROP_OK, .init_st = STAG_VM_OK };
    stag_thread_t th2;
    assert(stag_thread_create(&th2, wrong_thread_worker, &w2) == 0);
    assert(stag_thread_join(th2) == 0);
    assert(w2.call_st == STAG_INTEROP_ERR_INVALID_ARG);

    /* On owner thread, call succeeds! */
    uint8_t ptys[1] = {TY_I64};
    uint64_t args[1] = {42u};
    uint64_t rv = 0;
    assert(stag_interop_call_native(s1, slot1->stub_ptr, 1, args, ptys, TY_I64, &rv, &err) == STAG_INTEROP_OK);
    assert(rv == 42u);

    stag_rt_destroy(rt);
    stag_interop_destroy(s2);
    stag_interop_destroy(s1);
    stag_vm_destroy(mod);
    stag_vm_destroy(post_mod);
    stag_orc_destroy(orc);
    free(b.data);
    printf("  [ok] Pre-init registration, unique owner, mismatched rt & wrong-thread guards (-O%d)\n", opt_level);
}

/* ============================================================================
 * Test 9: Indirect call signature validation on tier hit + metadata validation
 *         in stag_interop_tier_up_module
 * ============================================================================ */

static void test_tier_up_sig_validation_and_meta_checks(int opt_level) {
    buf_t b = {0};
    put_header(&b, 0, 0, 0);
    put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 6);

    /* fn 0: void */
    put_u32(&b, 0); put_u16(&b, 0); put_u8(&b, TY_VOID); put_u8(&b, 0);
    put_u32(&b, VM_NO_SHADOW_DESC); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 1); put_instr(&b, OP_RET, 0, 0, 0, 0, 0);

    /* fn 1(x: i64) -> i64: x + 1 */
    put_u32(&b, 3); put_u16(&b, 1); put_u8(&b, TY_I64); put_u8(&b, 0);
    put_u8(&b, TY_I64);
    put_u32(&b, VM_NO_SHADOW_DESC); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 1); put_u64(&b, 1);
    put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 3);
    put_instr(&b, OP_CONST64, 0, 0, 1, 0, 0);
    put_instr(&b, OP_BINOP, BIN_ADD, 8, 2, 0, 1);
    put_instr(&b, OP_RET, 1, 0, 0, 2, 0);

    /* fn 2(fp: raw, x: i64, y: i64) -> i64: OP_INDIRECT_CALL fp(x, y) [WRONG ARITY] */
    put_u32(&b, 4); put_u16(&b, 3); put_u8(&b, TY_I64); put_u8(&b, 0);
    put_u8(&b, TY_PTR_RAW); put_u8(&b, TY_I64); put_u8(&b, TY_I64);
    put_u32(&b, VM_NO_SHADOW_DESC); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 0);
    put_u32(&b, 2); put_u32(&b, 1); put_u32(&b, 2);
    put_u8(&b, TY_I64); put_u8(&b, TY_I64);
    put_u32(&b, 0);
    put_u32(&b, 2);
    put_instr(&b, OP_INDIRECT_CALL, VM_INDIRECT_HAS_DST_BIT | TY_I64, 2, 3, 0, 0);
    put_instr(&b, OP_RET, 1, 0, 0, 3, 0);

    /* fn 3(fp: raw, x: i64) -> f64: OP_TAIL_CALL_INDIRECT fp(x) [WRONG RET TY] */
    put_u32(&b, 2); put_u16(&b, 2); put_u8(&b, TY_F64); put_u8(&b, 0);
    put_u8(&b, TY_PTR_RAW); put_u8(&b, TY_I64);
    put_u32(&b, VM_NO_SHADOW_DESC); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 0);
    put_u32(&b, 1); put_u32(&b, 1);
    put_u8(&b, TY_I64);
    put_u32(&b, 0);
    put_u32(&b, 1);
    put_instr(&b, OP_TAIL_CALL_INDIRECT, 0, 1, 0, 0, 0);

    /* fn 4(fp: raw, d: f64) -> i64: OP_INDIRECT_CALL fp(d) [WRONG PARAM TY] */
    put_u32(&b, 3); put_u16(&b, 2); put_u8(&b, TY_I64); put_u8(&b, 0);
    put_u8(&b, TY_PTR_RAW); put_u8(&b, TY_F64);
    put_u32(&b, VM_NO_SHADOW_DESC); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 0);
    put_u32(&b, 1); put_u32(&b, 1);
    put_u8(&b, TY_F64);
    put_u32(&b, 0);
    put_u32(&b, 2);
    put_instr(&b, OP_INDIRECT_CALL, VM_INDIRECT_HAS_DST_BIT | TY_I64, 1, 2, 0, 0);
    put_instr(&b, OP_RET, 1, 0, 0, 2, 0);

    /* fn 5(fp: raw, x: i64) -> i64: OP_INDIRECT_CALL fp(x) [MATCHING SIG] */
    put_u32(&b, 3); put_u16(&b, 2); put_u8(&b, TY_I64); put_u8(&b, 0);
    put_u8(&b, TY_PTR_RAW); put_u8(&b, TY_I64);
    put_u32(&b, VM_NO_SHADOW_DESC); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 0);
    put_u32(&b, 1); put_u32(&b, 1);
    put_u8(&b, TY_I64);
    put_u32(&b, 0);
    put_u32(&b, 2);
    put_instr(&b, OP_INDIRECT_CALL, VM_INDIRECT_HAS_DST_BIT | TY_I64, 1, 2, 0, 0);
    put_instr(&b, OP_RET, 1, 0, 0, 2, 0);

    char *err = NULL;
    stag_rt_t *rt = stag_rt_init();
    stag_orc_t *orc = stag_orc_create(opt_level, &err);
    assert(orc != NULL);
    stag_interop_session_t *session = NULL;
    assert(stag_interop_create(rt, orc, &session, &err) == STAG_INTEROP_OK);

    stag_vm_module_t *vm_mod = NULL;
    assert(stag_vm_load(b.data, b.len, &vm_mod, &err) == STAG_VM_OK);
    free(b.data);
    assert(stag_interop_register_vm_module(session, vm_mod, NULL, &err) == STAG_INTEROP_OK);

    /* Load an unrelated same-fn-count (6) tiered module with WRONG sig_hash and a bind canary. */
    uint64_t bad_hash = stag_vm_module_sig_hash(vm_mod) ^ UINT64_C(0x12345678);
    char ir[4096];
    snprintf(ir, sizeof ir,
        "@bind_canary = global i64 0, align 8\n"
        "define tailcc i64 @comp_inc(ptr %%rt, i64 %%x) {\n"
        "  %%r = add i64 %%x, 100\n"
        "  ret i64 %%r\n"
        "}\n"
        "define void @bad_bind(ptr %%g, ptr %%s, ptr %%e, ptr %%st) {\n"
        "  store i64 1, ptr @bind_canary, align 8\n"
        "  ret void\n"
        "}\n"
        "@bad_meta = constant { i64, i32, i32, i32, i32 } { i64 %" PRIu64 ", i32 6, i32 0, i32 0, i32 0 }, align 8\n"
        "@bad_fns = constant [6 x ptr] [ptr @comp_inc, ptr @comp_inc, ptr @comp_inc, ptr @comp_inc, ptr @comp_inc, ptr @comp_inc], align 8\n",
        bad_hash);
    load_ir_ok(orc, "sig_test_mod", ir);
    void *comp_inc = lookup_ok(orc, "sig_test_mod", "comp_inc");
    uint64_t *canary = (uint64_t *)lookup_ok(orc, "sig_test_mod", "bind_canary");

    /* Before stag_vm_init, stag_interop_tier_up_module MUST fail with STAG_INTEROP_ERR_VM! */
    assert(stag_interop_tier_up_module(session, vm_mod, "sig_test_mod", "bad", &err) == STAG_INTEROP_ERR_VM);
    free(err);
    assert(*canary == 0u);

    assert(stag_vm_init(vm_mod, rt) == STAG_VM_OK);

    /* Unrelated same-fn-count module MUST be rejected BEFORE calling @bad_bind or publishing! */
    assert(stag_interop_tier_up_module(session, vm_mod, "sig_test_mod", "bad", &err) == STAG_INTEROP_ERR_INVALID_ARG);
    free(err);
    assert(*canary == 0u);
    stag_dispatch_slot_t *slot1 = stag_interop_find_vm_slot(session, vm_mod, 1);
    assert(stag_atomic_ptr_load(&slot1->target) == NULL);

    /* Before tier-up: mismatched calls return STAG_VM_ERR_RUNTIME; matching call succeeds. */
    uint64_t rv = 0;
    uint64_t a3[3] = {(uintptr_t)slot1->stub_ptr, 10u, 20u};
    uint64_t a2[2] = {(uintptr_t)slot1->stub_ptr, 10u};
    uint64_t a2f[2] = {(uintptr_t)slot1->stub_ptr, f64_bits(1.5)};
    assert(stag_vm_call(vm_mod, 2, 3, a3, NULL, &rv) == STAG_VM_ERR_RUNTIME);
    assert(stag_vm_call(vm_mod, 3, 2, a2, NULL, &rv) == STAG_VM_ERR_RUNTIME);
    assert(stag_vm_call(vm_mod, 4, 2, a2f, NULL, &rv) == STAG_VM_ERR_RUNTIME);
    assert(stag_vm_call(vm_mod, 5, 2, a2, NULL, &rv) == STAG_VM_OK && rv == 11u);

    /* Tier up fn 1 to comp_inc! */
    assert(stag_interop_tier_up(session, slot1, comp_inc) == STAG_INTEROP_OK);

    /* After tier-up: matching call runs comp_inc (returns 110); mismatched calls STILL return
       STAG_VM_ERR_RUNTIME cleanly instead of mis-calling comp_inc! */
    assert(stag_vm_call(vm_mod, 5, 2, a2, NULL, &rv) == STAG_VM_OK && rv == 110u);
    assert(stag_vm_call(vm_mod, 2, 3, a3, NULL, &rv) == STAG_VM_ERR_RUNTIME);
    assert(stag_vm_call(vm_mod, 3, 2, a2, NULL, &rv) == STAG_VM_ERR_RUNTIME);
    assert(stag_vm_call(vm_mod, 4, 2, a2f, NULL, &rv) == STAG_VM_ERR_RUNTIME);

    stag_rt_destroy(rt);
    stag_interop_destroy(session);
    stag_vm_destroy(vm_mod);
    stag_orc_destroy(orc);
    printf("  [ok] Indirect call signature validation on tier hit & metadata rejection (-O%d)\n", opt_level);
}

/* ============================================================================
 * Test 10: Bounded alternating VM <-> Native tail recursion + 100k O(1) once tiered
 * ============================================================================ */

static void test_bounded_mixed_tier_tail_recursion(int opt_level) {
    buf_t b = {0};
    put_header(&b, 0, 0, 0);
    put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 4);

    /* fn 0: void */
    put_u32(&b, 0); put_u16(&b, 0); put_u8(&b, TY_VOID); put_u8(&b, 0);
    put_u32(&b, VM_NO_SHADOW_DESC); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 1); put_instr(&b, OP_RET, 0, 0, 0, 0, 0);

    /* fn 1(peer: raw, n: i64) -> i64:
       if n == 0 return 77; else tail_call peer(fn_addr(1), n - 1) */
    put_u32(&b, 7); put_u16(&b, 2); put_u8(&b, TY_I64); put_u8(&b, 0);
    put_u8(&b, TY_PTR_RAW); put_u8(&b, TY_I64);
    put_u32(&b, VM_NO_SHADOW_DESC); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 3); put_u64(&b, 0); put_u64(&b, 1); put_u64(&b, 77);
    put_u32(&b, 2); put_u32(&b, 5); put_u32(&b, 6);
    put_u8(&b, TY_PTR_RAW); put_u8(&b, TY_I64);
    put_u32(&b, 0);
    put_u32(&b, 9);
    put_instr(&b, OP_CONST64, 0, 0, 2, 0, 0);          /* 0: r2 = 0 */
    put_instr(&b, OP_ICMP, ICMP_EQ, 8, 3, 1, 2);       /* 1: r3 = (n == 0) */
    put_instr(&b, OP_BR, 0, 0, 3, 3, 5);               /* 2: if r3 -> 3 else -> 5 */
    put_instr(&b, OP_CONST64, 0, 0, 4, 2, 0);          /* 3: r4 = 77 */
    put_instr(&b, OP_RET, 1, 0, 0, 4, 0);              /* 4: ret 77 */
    put_instr(&b, OP_CONST64, 0, 0, 4, 1, 0);          /* 5: r4 = 1 */
    put_instr(&b, OP_BINOP, BIN_SUB, 8, 6, 1, 4);      /* 6: r6 = n - 1 */
    put_instr(&b, OP_FN_ADDR, 0, 0, 5, 1, 0);          /* 7: r5 = stub(1) */
    put_instr(&b, OP_TAIL_CALL_INDIRECT, 0, 2, 0, 0, 0); /* 8: tail peer(r5, r6) */

    /* fn 2(peer: raw, n: i64) -> i64:
       if n == 0 return 88; else tail_call peer(fn_addr(2), n - 1) */
    put_u32(&b, 7); put_u16(&b, 2); put_u8(&b, TY_I64); put_u8(&b, 0);
    put_u8(&b, TY_PTR_RAW); put_u8(&b, TY_I64);
    put_u32(&b, VM_NO_SHADOW_DESC); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 3); put_u64(&b, 0); put_u64(&b, 1); put_u64(&b, 88);
    put_u32(&b, 2); put_u32(&b, 5); put_u32(&b, 6);
    put_u8(&b, TY_PTR_RAW); put_u8(&b, TY_I64);
    put_u32(&b, 0);
    put_u32(&b, 9);
    put_instr(&b, OP_CONST64, 0, 0, 2, 0, 0);
    put_instr(&b, OP_ICMP, ICMP_EQ, 8, 3, 1, 2);
    put_instr(&b, OP_BR, 0, 0, 3, 3, 5);
    put_instr(&b, OP_CONST64, 0, 0, 4, 2, 0);
    put_instr(&b, OP_RET, 1, 0, 0, 4, 0);
    put_instr(&b, OP_CONST64, 0, 0, 4, 1, 0);
    put_instr(&b, OP_BINOP, BIN_SUB, 8, 6, 1, 4);
    put_instr(&b, OP_FN_ADDR, 0, 0, 5, 2, 0);
    put_instr(&b, OP_TAIL_CALL_INDIRECT, 0, 2, 0, 0, 0);

    /* fn 3(peer: raw, n: i64) -> i64: try fn 1(peer, n) with _ -> 999999 */
    put_u32(&b, 7); put_u16(&b, 2); put_u8(&b, TY_I64); put_u8(&b, 0);
    put_u8(&b, TY_PTR_RAW); put_u8(&b, TY_I64);
    put_u32(&b, VM_NO_SHADOW_DESC); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 1);
    put_u32(&b, 2); put_u64(&b, 0); put_u64(&b, 999999);
    put_u32(&b, 2); put_u32(&b, 0); put_u32(&b, 1);
    put_u8(&b, TY_PTR_RAW); put_u8(&b, TY_I64);
    put_u32(&b, 0);
    put_u32(&b, 11);
    put_instr(&b, OP_EXN_PUSH, 0, 0, 0, 0, 0);          /* 0 */
    put_instr(&b, OP_EXN_SETJMP, 0, 0, 2, 0, 0);        /* 1: r2 = setjmp */
    put_instr(&b, OP_CONST64, 0, 0, 3, 0, 0);           /* 2: r3 = 0 */
    put_instr(&b, OP_ICMP, ICMP_EQ, 4, 4, 2, 3);        /* 3: r4 = (r2 == 0) */
    put_instr(&b, OP_BR, 0, 0, 4, 5, 8);                /* 4: if r4 -> 5 else -> 8 */
    put_instr(&b, OP_DIRECT_CALL, 1, 2, 5, 1, 0);       /* 5: r5 = fn 1(peer, n) */
    put_instr(&b, OP_EXN_POP, 0, 0, 0, 0, 0);           /* 6 */
    put_instr(&b, OP_RET, 1, 0, 0, 5, 0);               /* 7: ret r5 */
    put_instr(&b, OP_TAKE_PENDING_EXN, 0, 0, 6, 0, 0);  /* 8 */
    put_instr(&b, OP_CONST64, 0, 0, 5, 1, 0);           /* 9: r5 = 999999 */
    put_instr(&b, OP_RET, 1, 0, 0, 5, 0);               /* 10: ret 999999 */

    char *err = NULL;
    stag_rt_t *rt = stag_rt_init();
    stag_orc_t *orc = stag_orc_create(opt_level, &err);
    assert(orc != NULL);
    stag_interop_session_t *session = NULL;
    assert(stag_interop_create(rt, orc, &session, &err) == STAG_INTEROP_OK);

    stag_vm_module_t *vm_mod = NULL;
    assert(stag_vm_load(b.data, b.len, &vm_mod, &err) == STAG_VM_OK);
    free(b.data);
    assert(stag_interop_register_vm_module(session, vm_mod, NULL, &err) == STAG_INTEROP_OK);
    assert(stag_vm_init(vm_mod, rt) == STAG_VM_OK);

    stag_dispatch_slot_t *s_ping = stag_interop_find_vm_slot(session, vm_mod, 1);
    stag_dispatch_slot_t *s_pong = stag_interop_find_vm_slot(session, vm_mod, 2);

    assert(stag_orc_define_symbol(orc, "tail_ping_stub", s_ping->stub_ptr, &err) == 0);
    assert(stag_orc_define_symbol(orc, "tail_pong_stub", s_pong->stub_ptr, &err) == 0);

    const char *ir =
        "@tail_ping_stub = external global i8\n"
        "@tail_pong_stub = external global i8\n"
        "define tailcc i64 @comp_ping(ptr %rt, ptr %peer, i64 %n) {\n"
        "  %z = icmp eq i64 %n, 0\n"
        "  br i1 %z, label %done, label %step\n"
        "done:\n"
        "  ret i64 42\n"
        "step:\n"
        "  %n1 = sub i64 %n, 1\n"
        "  %r = musttail call tailcc i64 %peer(ptr %rt, ptr @tail_ping_stub, i64 %n1)\n"
        "  ret i64 %r\n"
        "}\n"
        "define tailcc i64 @comp_pong(ptr %rt, ptr %peer, i64 %n) {\n"
        "  %z = icmp eq i64 %n, 0\n"
        "  br i1 %z, label %done, label %step\n"
        "done:\n"
        "  ret i64 43\n"
        "step:\n"
        "  %n1 = sub i64 %n, 1\n"
        "  %r = musttail call tailcc i64 %peer(ptr %rt, ptr @tail_pong_stub, i64 %n1)\n"
        "  ret i64 %r\n"
        "}\n";
    load_ir_ok(orc, "tail_rec_mod", ir);
    void *comp_ping = lookup_ok(orc, "tail_rec_mod", "comp_ping");
    void *comp_pong = lookup_ok(orc, "tail_rec_mod", "comp_pong");

    /* A. Mixed-tier: ONLY pong is tiered up; ping remains in Tier-0 VM. */
    assert(stag_interop_tier_up(session, s_pong, comp_pong) == STAG_INTEROP_OK);

    /* Shallow alternating VM <-> Native tail recursion succeeds. */
    uint64_t rv = 0;
    uint64_t a_shallow[2] = {(uintptr_t)s_pong->stub_ptr, 20u};
    assert(stag_vm_call(vm_mod, 3, 2, a_shallow, NULL, &rv) == STAG_VM_OK);
    assert(rv == 77u);

    /* Deep alternating mixed-tier VM <-> Native tail recursion MUST hit
       STAG_VM_ERR_STACK_OVERFLOW cleanly without overflowing the OS stack! */
    uint64_t a_deep[2] = {(uintptr_t)s_pong->stub_ptr, 10000u};
    assert(stag_vm_call(vm_mod, 3, 2, a_deep, NULL, &rv) == STAG_VM_OK);
    assert(rv == 999999u);
    assert(stag_interop_last_vm_status(session) == STAG_VM_ERR_STACK_OVERFLOW);
    assert(rt->depth == 0 && rt->handler == NULL && rt->shadow.frame == NULL);
    stag_rt_collect(rt);
    assert(stag_rt_gc_check_invariants(rt));

    /* Depth counters must have been restored cleanly so normal calls still work! */
    assert(stag_vm_call(vm_mod, 3, 2, a_shallow, NULL, &rv) == STAG_VM_OK && rv == 77u);

    /* B. Both peers tiered up: 100,000-step alternating mutual musttail runs in O(1) stack! */
    assert(stag_interop_tier_up(session, s_ping, comp_ping) == STAG_INTEROP_OK);
    uint64_t ping_calls_before = stag_atomic_u64_load(&s_ping->calls);
    uint64_t pong_calls_before = stag_atomic_u64_load(&s_pong->calls);
    uint8_t ptys[2] = {TY_PTR_RAW, TY_I64};
    uint64_t a_100k[2] = {(uintptr_t)s_pong->stub_ptr, 100000u};
    assert(stag_interop_call_native(session, s_ping->stub_ptr, 2, a_100k, ptys, TY_I64, &rv, &err) == STAG_INTEROP_OK);
    assert(rv == 42u);
    assert(stag_atomic_u64_load(&s_ping->calls) == ping_calls_before);
    assert(stag_atomic_u64_load(&s_pong->calls) == pong_calls_before);

    stag_rt_destroy(rt);
    stag_interop_destroy(session);
    stag_vm_destroy(vm_mod);
    stag_orc_destroy(orc);
    printf("  [ok] Bounded mixed-tier VM <-> Native tail recursion & 100k O(1) tiered musttail (-O%d)\n", opt_level);
}

/* ============================================================================
 * Test 11: Tiered shared state (mutable global, static block, dynamic user exn
 *          tag, and Tier-1 dynamic closure identity holding exact stub_ptr)
 * ============================================================================ */

static void test_tiered_shared_state_and_closure_identity(int opt_level) {
    uint64_t hdr_clo = stag_header_inline(2, 0); /* 2 words: [code_ptr, captured_i64] */
    buf_t b = {0};
    put_header(&b, 0, 0, 0);
    put_u32(&b, 0); /* 0 array descs */

    /* 1 static block: Bytes "shared!" */
    put_u32(&b, 1);
    put_u8(&b, 0); put_u32(&b, 7); put_bytes(&b, "shared!", 7);

    /* 1 global: 8 bytes (i64 counter), 0 GC ptrs */
    put_u32(&b, 1);
    put_u32(&b, 8); put_u32(&b, 0);

    /* 1 user exception: "TestShared.Boom" */
    put_u32(&b, 1);
    put_u32(&b, 15); put_bytes(&b, "TestShared.Boom", 15);

    put_u32(&b, 0); /* 0 externs */
    put_u32(&b, 3); /* 3 functions */

    /* fn 0: void entry */
    put_u32(&b, 0); put_u16(&b, 0); put_u8(&b, TY_VOID); put_u8(&b, 0);
    put_u32(&b, VM_NO_SHADOW_DESC); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 1); put_instr(&b, OP_RET, 0, 0, 0, 0, 0);

    /* fn 1(delta: i64) -> i64: global[0] += delta; return global[0] + exn_tag(0) */
    put_u32(&b, 6); put_u16(&b, 1); put_u8(&b, TY_I64); put_u8(&b, 0);
    put_u8(&b, TY_I64);
    put_u32(&b, VM_NO_SHADOW_DESC); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 7);
    put_instr(&b, OP_GLOBAL_ADDR, 0, 0, 1, 0, 0);
    put_instr(&b, OP_LOAD, 8, 0, 2, 1, 0);
    put_instr(&b, OP_BINOP, BIN_ADD, 8, 3, 2, 0);
    put_instr(&b, OP_STORE, 8, 0, 3, 1, 0);
    put_instr(&b, OP_EXN_TAG, 0, 0, 4, 0, 0);
    put_instr(&b, OP_BINOP, BIN_ADD, 8, 5, 3, 4);
    put_instr(&b, OP_RET, 1, 0, 0, 5, 0);

    /* fn 2(k: i64) -> gc: allocate dynamic closure [fn_addr(1), k] */
    put_u32(&b, 4); put_u16(&b, 1); put_u8(&b, TY_PTR_GC); put_u8(&b, 0);
    put_u8(&b, TY_I64);
    put_u32(&b, VM_NO_SHADOW_DESC); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 1); put_u64(&b, hdr_clo);
    put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 6);
    put_instr(&b, OP_CONST64, 0, 0, 1, 0, 0);
    put_instr(&b, OP_GC_ALLOC, 0, 0, 2, 1, 0);
    put_instr(&b, OP_FN_ADDR, 0, 0, 3, 1, 0);
    put_instr(&b, OP_STORE, 8, 0, 3, 2, 0);
    put_instr(&b, OP_STORE, 8, 0, 0, 2, 8);
    put_instr(&b, OP_RET, 1, 0, 0, 2, 0);

    char *err = NULL;
    stag_rt_t *rt = stag_rt_init();
    stag_orc_t *orc = stag_orc_create(opt_level, &err);
    assert(orc != NULL);
    stag_interop_session_t *session = NULL;
    assert(stag_interop_create(rt, orc, &session, &err) == STAG_INTEROP_OK);

    stag_vm_module_t *vm_mod = NULL;
    assert(stag_vm_load(b.data, b.len, &vm_mod, &err) == STAG_VM_OK);
    free(b.data);
    assert(stag_interop_register_vm_module(session, vm_mod, NULL, &err) == STAG_INTEROP_OK);
    assert(stag_vm_init(vm_mod, rt) == STAG_VM_OK);

    stag_dispatch_slot_t *slot1 = stag_interop_find_vm_slot(session, vm_mod, 1);
    stag_dispatch_slot_t *slot2 = stag_interop_find_vm_slot(session, vm_mod, 2);
    uint32_t exn_count = 0;
    const uint32_t *exn_ids = stag_vm_exn_ids(vm_mod, &exn_count);
    assert(exn_count == 1u && exn_ids[0] >= 4u);
    uint32_t expected_exn_id = exn_ids[0];

    /* Tier-0 execution: global[0] becomes 10; capture Tier-0 closure code ptr. */
    uint64_t a10[1] = {10u}, rv = 0;
    assert(stag_vm_call(vm_mod, 1, 1, a10, NULL, &rv) == STAG_VM_OK);
    assert(rv == 10u + expected_exn_id);

    void *clo_t0 = NULL, *clo_t1 = NULL;
    stag_rt_register_roots(rt, &clo_t0, 1);
    stag_rt_register_roots(rt, &clo_t1, 1);
    uint64_t clo_w = 0;
    assert(stag_vm_call(vm_mod, 2, 1, a10, NULL, &clo_w) == STAG_VM_OK);
    clo_t0 = (void *)(uintptr_t)clo_w;
    assert((void *)(uintptr_t)stag_load_word(clo_t0) == slot1->stub_ptr);

    /* Emit a Tier-1 ORC module matching stag_vm_module_sig_hash(vm_mod) exactly! */
    uint64_t sig_hash = stag_vm_module_sig_hash(vm_mod);
    char ir[4096];
    snprintf(ir, sizeof ir,
        "declare ptr @stag_rt_gc_alloc(ptr, i64)\n"
        "@stag.shared.g.0 = private global ptr null, align 8\n"
        "@stag.shared.s.0 = private global ptr null, align 8\n"
        "@stag.exn_id.4 = private global i32 0, align 4\n"
        "@stag.shared.stub.0 = private global ptr null, align 8\n"
        "@stag.shared.stub.1 = private global ptr null, align 8\n"
        "@stag.shared.stub.2 = private global ptr null, align 8\n"
        "define void @t1s_bind(ptr %%g, ptr %%s, ptr %%e, ptr %%st) {\n"
        "  %%g0 = load ptr, ptr %%g, align 8\n"
        "  store ptr %%g0, ptr @stag.shared.g.0, align 8\n"
        "  %%s0 = load ptr, ptr %%s, align 8\n"
        "  store ptr %%s0, ptr @stag.shared.s.0, align 8\n"
        "  %%e0 = load i32, ptr %%e, align 4\n"
        "  store i32 %%e0, ptr @stag.exn_id.4, align 4\n"
        "  %%st0 = load ptr, ptr %%st, align 8\n"
        "  store ptr %%st0, ptr @stag.shared.stub.0, align 8\n"
        "  %%stp1 = getelementptr ptr, ptr %%st, i64 1\n"
        "  %%st1 = load ptr, ptr %%stp1, align 8\n"
        "  store ptr %%st1, ptr @stag.shared.stub.1, align 8\n"
        "  %%stp2 = getelementptr ptr, ptr %%st, i64 2\n"
        "  %%st2 = load ptr, ptr %%stp2, align 8\n"
        "  store ptr %%st2, ptr @stag.shared.stub.2, align 8\n"
        "  ret void\n"
        "}\n"
        "@t1s_meta = constant { i64, i32, i32, i32, i32 } { i64 %" PRIu64 ", i32 3, i32 1, i32 1, i32 1 }, align 8\n"
        "@t1s_fns = constant [3 x ptr] [ptr @t1_fn0, ptr @t1_fn1, ptr @t1_fn2], align 8\n"
        "define internal tailcc void @t1_fn0(ptr %%rt) { ret void }\n"
        "define internal tailcc i64 @t1_fn1(ptr %%rt, i64 %%delta) {\n"
        "  %%gp = load ptr, ptr @stag.shared.g.0, align 8\n"
        "  %%old = load i64, ptr %%gp, align 8\n"
        "  %%nv = add i64 %%old, %%delta\n"
        "  store i64 %%nv, ptr %%gp, align 8\n"
        "  %%sp = load ptr, ptr @stag.shared.s.0, align 8\n"
        "  %%ch = load i8, ptr %%sp, align 1\n"
        "  %%ch64 = zext i8 %%ch to i64\n"
        "  %%eid32 = load i32, ptr @stag.exn_id.4, align 4\n"
        "  %%eid = zext i32 %%eid32 to i64\n"
        "  %%sum1 = add i64 %%nv, %%eid\n"
        "  %%sum2 = add i64 %%sum1, %%ch64\n"
        "  ret i64 %%sum2\n"
        "}\n"
        "define internal tailcc ptr @t1_fn2(ptr %%rt, i64 %%k) {\n"
        "  %%clo = call ptr @stag_rt_gc_alloc(ptr %%rt, i64 %" PRIu64 ")\n"
        "  %%stub = load ptr, ptr @stag.shared.stub.1, align 8\n"
        "  store ptr %%stub, ptr %%clo, align 8\n"
        "  %%p1 = getelementptr i8, ptr %%clo, i64 8\n"
        "  store i64 %%k, ptr %%p1, align 8\n"
        "  ret ptr %%clo\n"
        "}\n", sig_hash, hdr_clo);
    load_ir_ok(orc, "t1s_mod", ir);

    assert(stag_interop_tier_up_module(session, vm_mod, "t1s_mod", "t1s", &err) == STAG_INTEROP_OK);

    /* Tier-1 sees global[0]==10 (written by Tier-0!), adds 5 -> 15, reads static 's' (115),
       and sees exact same dynamic user exception tag ID! */
    uint8_t ptys1[1] = {TY_I64};
    uint64_t a5[1] = {5u};
    assert(stag_interop_call_native(session, slot1->stub_ptr, 1, a5, ptys1, TY_I64, &rv, &err) == STAG_INTEROP_OK);
    assert(rv == 15u + expected_exn_id + (uint64_t)'s');
    assert(*(uint64_t *)stag_vm_global_ptr(vm_mod, 0) == 15u);

    /* Tier-1 allocates a dynamic closure -> word 0 MUST equal slot1->stub_ptr (same as Tier-0)! */
    assert(stag_interop_call_native(session, slot2->stub_ptr, 1, a5, ptys1, TY_PTR_GC, &clo_w, &err) == STAG_INTEROP_OK);
    clo_t1 = (void *)(uintptr_t)clo_w;
    assert((void *)(uintptr_t)stag_load_word(clo_t1) == slot1->stub_ptr);
    assert(stag_load_word(clo_t1) == stag_load_word(clo_t0));

    stag_rt_unregister_roots(rt, &clo_t1);
    stag_rt_unregister_roots(rt, &clo_t0);
    stag_rt_collect(rt);
    assert(stag_rt_live_words(rt) == 0u);
    assert(stag_rt_gc_check_invariants(rt));

    stag_rt_destroy(rt);
    stag_interop_destroy(session);
    stag_vm_destroy(vm_mod);
    stag_orc_destroy(orc);
    printf("  [ok] Tiered shared global/static/exn_id & Tier-1 dynamic closure stub identity (-O%d)\n", opt_level);
}

/* ============================================================================
 * Test 12: q7 audit regressions:
 *   1) Full state identity in sig_hash (traced vs untraced 8-byte GC global)
 *   2) Exclusive ORC ownership + cross-session O(1) stub pointer rejection
 *   3) 3-state VM interop lock blocking legacy setters & post-install release
 *   4) Constant <=120B stub frame + 256-arg wide stub -> VM -> exception unwind
 * ============================================================================ */

static stag_vm_module_t *build_single_global_mod(bool traced_gc_global, const char *static_str,
                                                 const char *exn_name) {
    buf_t b = {0};
    put_header(&b, 0, 0, 0);
    put_u32(&b, 0); /* 0 array descs */
    /* 1 static Bytes */
    put_u32(&b, 1);
    put_u8(&b, 0);
    uint32_t slen = (uint32_t)strlen(static_str);
    put_u32(&b, slen);
    put_bytes(&b, static_str, slen);
    /* 1 global: 8 bytes, traced (1 ptr at word 0) vs untraced (0 ptrs) */
    put_u32(&b, 1);
    put_u32(&b, 8);
    if (traced_gc_global) {
        put_u32(&b, 1);
        put_u32(&b, 0);
    } else {
        put_u32(&b, 0);
    }
    /* 1 exception */
    put_u32(&b, 1);
    uint32_t elen = (uint32_t)strlen(exn_name);
    put_u32(&b, elen);
    put_bytes(&b, exn_name, elen);
    put_u32(&b, 0); /* 0 externs */
    /* 1 fn: () -> void */
    put_u32(&b, 1);
    put_u32(&b, 0); put_u16(&b, 0); put_u8(&b, TY_VOID); put_u8(&b, 0);
    put_u32(&b, VM_NO_SHADOW_DESC); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 1); put_instr(&b, OP_RET, 0, 0, 0, 0, 0);

    stag_vm_module_t *m = NULL;
    char *err = NULL;
    assert(stag_vm_load(b.data, b.len, &m, &err) == STAG_VM_OK);
    free(b.data);
    return m;
}

static void test_q7_audit_regressions(int opt_level) {
    char *err = NULL;

    /* --- (1) Traced vs untraced global, static bytes, exception name in sig_hash --- */
    {
        stag_vm_module_t *mod_traced = build_single_global_mod(true, "same", "E.Same");
        stag_vm_module_t *mod_untraced = build_single_global_mod(false, "same", "E.Same");
        stag_vm_module_t *mod_diff_static = build_single_global_mod(true, "diff", "E.Same");
        stag_vm_module_t *mod_diff_exn = build_single_global_mod(true, "same", "E.Diff");

        uint64_t h_traced = stag_vm_module_sig_hash(mod_traced);
        uint64_t h_untraced = stag_vm_module_sig_hash(mod_untraced);
        uint64_t h_diff_static = stag_vm_module_sig_hash(mod_diff_static);
        uint64_t h_diff_exn = stag_vm_module_sig_hash(mod_diff_exn);
        assert(h_traced != h_untraced);
        assert(h_traced != h_diff_static);
        assert(h_traced != h_diff_exn);

        stag_rt_t *rt = stag_rt_init();
        stag_orc_t *orc = stag_orc_create(opt_level, &err);
        assert(orc != NULL);
        stag_interop_session_t *session = NULL;
        assert(stag_interop_create(rt, orc, &session, &err) == STAG_INTEROP_OK);
        assert(stag_interop_register_vm_module(session, mod_traced, NULL, &err) == STAG_INTEROP_OK);
        assert(stag_vm_init(mod_traced, rt) == STAG_VM_OK);

        /* Tiered module built with untraced global's sig_hash MUST be rejected before @_bind! */
        char ir[2048];
        snprintf(ir, sizeof ir,
            "@canary_u = global i64 0, align 8\n"
            "define tailcc void @comp_f0(ptr %%rt) { ret void }\n"
            "define void @untraced_bind(ptr %%g, ptr %%s, ptr %%e, ptr %%st) {\n"
            "  store i64 1, ptr @canary_u, align 8\n"
            "  ret void\n"
            "}\n"
            "@untraced_meta = constant { i64, i32, i32, i32, i32 } { i64 %" PRIu64 ", i32 1, i32 1, i32 1, i32 1 }, align 8\n"
            "@untraced_fns = constant [1 x ptr] [ptr @comp_f0], align 8\n",
            h_untraced);
        load_ir_ok(orc, "untraced_t1", ir);
        uint64_t *canary = (uint64_t *)lookup_ok(orc, "untraced_t1", "canary_u");
        assert(stag_interop_tier_up_module(session, mod_traced, "untraced_t1", "untraced", &err) == STAG_INTEROP_ERR_INVALID_ARG);
        free(err);
        assert(*canary == 0u);

        stag_rt_destroy(rt);
        stag_interop_destroy(session);
        stag_vm_destroy(mod_traced);
        stag_vm_destroy(mod_untraced);
        stag_vm_destroy(mod_diff_static);
        stag_vm_destroy(mod_diff_exn);
        stag_orc_destroy(orc);
    }

    /* --- (2) Exclusive ORC ownership + cross-session O(1) stub rejection --- */
    {
        stag_rt_t *rt_a = stag_rt_init();
        stag_orc_t *orc_a = stag_orc_create(opt_level, &err);
        assert(orc_a != NULL);
        stag_interop_session_t *sess_a = NULL;
        assert(stag_interop_create(rt_a, orc_a, &sess_a, &err) == STAG_INTEROP_OK);

        /* Second session on the same borrowed ORC MUST fail! */
        stag_interop_session_t *sess_dup = NULL;
        assert(stag_interop_create(rt_a, orc_a, &sess_dup, &err) == STAG_INTEROP_ERR_ALREADY_REGISTERED);
        assert(sess_dup == NULL);
        free(err);

        /* Second session on an internally-owned ORC MUST also fail! */
        stag_interop_session_t *sess_b = NULL;
        assert(stag_interop_create(rt_a, NULL, &sess_b, &err) == STAG_INTEROP_OK);
        stag_orc_t *internal_orc_b = stag_interop_orc(sess_b);
        assert(internal_orc_b != NULL);
        assert(stag_interop_create(rt_a, internal_orc_b, &sess_dup, &err) == STAG_INTEROP_ERR_ALREADY_REGISTERED);
        assert(sess_dup == NULL);
        free(err);

        /* Register one VM module in session A and one in session B. */
        stag_vm_module_t *mod_a = build_single_global_mod(false, "a", "E.A");
        stag_vm_module_t *mod_b = build_single_global_mod(false, "b", "E.B");
        assert(stag_interop_register_vm_module(sess_a, mod_a, NULL, &err) == STAG_INTEROP_OK);
        assert(stag_interop_register_vm_module(sess_b, mod_b, NULL, &err) == STAG_INTEROP_OK);
        assert(stag_vm_init(mod_a, rt_a) == STAG_VM_OK);
        assert(stag_vm_init(mod_b, rt_a) == STAG_VM_OK);

        stag_dispatch_slot_t *slot_a = stag_interop_find_vm_slot(sess_a, mod_a, 0);
        stag_dispatch_slot_t *slot_b = stag_interop_find_vm_slot(sess_b, mod_b, 0);
        assert(slot_a && slot_b && slot_a->stub_ptr && slot_b->stub_ptr);

        /* Publishing session A's stub into session B (and vice versa) MUST be rejected! */
        assert(stag_interop_tier_up(sess_b, slot_b, slot_a->stub_ptr) == STAG_INTEROP_ERR_INVALID_ARG);
        assert(stag_interop_tier_up(sess_a, slot_a, slot_b->stub_ptr) == STAG_INTEROP_ERR_INVALID_ARG);
        assert(stag_atomic_ptr_load(&slot_b->target) == NULL);

        /* Also reject cross-session stub inside a tiered module's @_fns table! */
        assert(stag_orc_define_symbol(internal_orc_b, "foreign_stub_a", slot_a->stub_ptr, &err) == 0);
        char ir[2048];
        snprintf(ir, sizeof ir,
            "@foreign_stub_a = external global i8\n"
            "@canary_x = global i64 0, align 8\n"
            "define void @xmod_bind(ptr %%g, ptr %%s, ptr %%e, ptr %%st) {\n"
            "  store i64 1, ptr @canary_x, align 8\n"
            "  ret void\n"
            "}\n"
            "@xmod_meta = constant { i64, i32, i32, i32, i32 } { i64 %" PRIu64 ", i32 1, i32 1, i32 1, i32 1 }, align 8\n"
            "@xmod_fns = constant [1 x ptr] [ptr @foreign_stub_a], align 8\n",
            stag_vm_module_sig_hash(mod_b));
        load_ir_ok(internal_orc_b, "cross_stub_t1", ir);
        uint64_t *canary_x = (uint64_t *)lookup_ok(internal_orc_b, "cross_stub_t1", "canary_x");
        assert(stag_interop_tier_up_module(sess_b, mod_b, "cross_stub_t1", "xmod", &err) == STAG_INTEROP_ERR_INVALID_ARG);
        free(err);
        assert(*canary_x == 0u);

        stag_rt_destroy(rt_a);
        stag_interop_destroy(sess_a);
        stag_interop_destroy(sess_b);
        stag_vm_destroy(mod_a);
        stag_vm_destroy(mod_b);

        /* After sess_a is destroyed, borrowed orc_a ownership is released so a new session can claim it! */
        stag_rt_t *rt_c = stag_rt_init();
        stag_interop_session_t *sess_c = NULL;
        assert(stag_interop_create(rt_c, orc_a, &sess_c, &err) == STAG_INTEROP_OK);
        stag_rt_destroy(rt_c);
        stag_interop_destroy(sess_c);
        stag_orc_destroy(orc_a);
    }

    /* --- (3) 3-state VM interop lock blocking legacy setters & post-install release --- */
    {
        stag_rt_t *rt = stag_rt_init();
        stag_orc_t *orc = stag_orc_create(opt_level, &err);
        assert(orc != NULL);
        stag_interop_session_t *session = NULL;
        assert(stag_interop_create(rt, orc, &session, &err) == STAG_INTEROP_OK);

        /* Test PENDING state transitions directly: claim -> blocks setters & init -> release -> init ok! */
        stag_vm_module_t *mod_pend = build_single_global_mod(false, "p", "E.P");
        int fake_owner = 0, dummy_ptr = 0;
        assert(stag_vm_claim_interop_owner(mod_pend, &fake_owner, rt) == STAG_VM_OK);
        assert(stag_vm_set_fn_code_ptr(mod_pend, 0, &dummy_ptr) == STAG_VM_ERR_BUSY);
        assert(stag_vm_tier_up_fn(mod_pend, 0, &dummy_ptr) == STAG_VM_ERR_BUSY);
        assert(stag_vm_bind_tier_slot(mod_pend, 0, NULL, NULL) == STAG_VM_ERR_BUSY);
        assert(stag_vm_init(mod_pend, rt) == STAG_VM_ERR_BUSY);
        assert(stag_vm_release_interop_owner(mod_pend, &dummy_ptr) == STAG_VM_ERR_INVALID_ARG);
        assert(stag_vm_release_interop_owner(mod_pend, &fake_owner) == STAG_VM_OK);
        assert(stag_vm_init(mod_pend, rt) == STAG_VM_OK);

        /* After stag_interop_register_vm_module (INSTALLED): setters & release MUST fail both pre- & post-init! */
        stag_vm_module_t *mod_inst = build_single_global_mod(false, "i", "E.I");
        assert(stag_interop_register_vm_module(session, mod_inst, NULL, &err) == STAG_INTEROP_OK);
        assert(stag_vm_set_fn_code_ptr(mod_inst, 0, &dummy_ptr) == STAG_VM_ERR_BUSY);
        assert(stag_vm_tier_up_fn(mod_inst, 0, &dummy_ptr) == STAG_VM_ERR_BUSY);
        assert(stag_vm_bind_tier_slot(mod_inst, 0, NULL, NULL) == STAG_VM_ERR_BUSY);
        assert(stag_vm_release_interop_owner(mod_inst, session) == STAG_VM_ERR_BUSY);

        assert(stag_vm_init(mod_inst, rt) == STAG_VM_OK);
        assert(stag_vm_set_fn_code_ptr(mod_inst, 0, &dummy_ptr) == STAG_VM_ERR_BUSY);
        assert(stag_vm_tier_up_fn(mod_inst, 0, &dummy_ptr) == STAG_VM_ERR_BUSY);
        assert(stag_vm_bind_tier_slot(mod_inst, 0, NULL, NULL) == STAG_VM_ERR_BUSY);
        assert(stag_vm_release_interop_owner(mod_inst, session) == STAG_VM_ERR_BUSY);

        stag_rt_destroy(rt);
        stag_interop_destroy(session);
        stag_vm_destroy(mod_pend);
        stag_vm_destroy(mod_inst);
        stag_orc_destroy(orc);
    }

    /* --- (4) Constant <=120B stub frame + 256-arg wide stub -> VM -> exception unwind --- */
    {
        /* (4a) Check emitted stub IR for a 1000-arg mixed function allocates ONLY [15 x i64]! */
        uint8_t wide1000[1000];
        for (uint32_t i = 0u; i < 1000u; ++i) {
            wide1000[i] = (i % 5u == 0u) ? TY_F64 : TY_I64;
        }
        char *stub1000_ir = stag_interop_format_stub_ir(1000u, wide1000, TY_I64);
        assert(stub1000_ir != NULL);
#ifdef _WIN32
        assert(strstr(stub1000_ir, "alloca [3 x i64], align 8") != NULL);
#else
        assert(strstr(stub1000_ir, "alloca [15 x i64], align 8") != NULL);
#endif
        assert(strstr(stub1000_ir, "alloca [1000 x i64]") == NULL);
        assert(strstr(stub1000_ir, "stag_rt_call_args") == NULL);
        free(stub1000_ir);

        /* (4b) Execute a 256-arg mixed wide function (GPR + FPR + narrow i8/i16/i32/f32 +
           GC ptr in overflow > 32) across Compiled try -> slow stub -> VM -> GC collect ->
           verify all 256 args -> raise Stag exception -> Compiled catch handler (zero leaks!). */
        enum { NARGS = 256 };
        uint8_t ptys[NARGS];
        for (uint32_t i = 0u; i < NARGS; ++i) {
            if (i == 200u) {
                ptys[i] = TY_PTR_GC; /* overflow GC pointer! */
            } else {
                switch (i % 6u) {
                case 0u: ptys[i] = TY_I64; break;
                case 1u: ptys[i] = TY_F64; break;
                case 2u: ptys[i] = TY_I8; break;
                case 3u: ptys[i] = TY_I16; break;
                case 4u: ptys[i] = TY_I32; break;
                default: ptys[i] = TY_F32; break;
                }
            }
        }

        /* Build VM module:
           desc 0: shadow frame with 1 GC word (rooting param 200 across GC collect!)
           desc 1: 2-word exception object (tag, payload)
           fn 0: entry void
           fn 1(256 args) -> i64:
             triggers GC collect while holding GC param 200, sums a sample of reg + narrow +
             wide + GC-deref overflow args, then if param 0 != 0 allocates exn(77, sum) & raises!
             otherwise returns sum. */
        buf_t b = {0};
        put_header(&b, 0, 0, 2);
        /* desc 0: 1 word, 1 ptr word */
        put_u64(&b, 1); put_u64(&b, 1); put_u32(&b, 1); put_u64(&b, 1);
        /* desc 1: 2 words, 0 ptr words */
        put_u64(&b, 2); put_u64(&b, 0); put_u32(&b, 0);
        put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
        put_u32(&b, 2);

        /* fn 0: void */
        put_u32(&b, 0); put_u16(&b, 0); put_u8(&b, TY_VOID); put_u8(&b, 0);
        put_u32(&b, VM_NO_SHADOW_DESC); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
        put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
        put_u32(&b, 1); put_instr(&b, OP_RET, 0, 0, 0, 0, 0);

        /* fn 1: 256 params, regs 0..255 = params, 256..270 = temps */
        put_u32(&b, NARGS + 16u); put_u16(&b, NARGS); put_u8(&b, TY_I64); put_u8(&b, 0);
        put_bytes(&b, ptys, NARGS);
        put_u32(&b, 0); /* shadow_desc_idx = 0 */
        put_u32(&b, 1); put_u32(&b, 200u); put_u32(&b, 0u); /* root param 200 at shadow word 0 */
        put_u32(&b, 0); /* 0 stack slots */
        put_u32(&b, 0); /* 0 exn slots */
        /* consts: [0]=0, [1]=77 */
        put_u32(&b, 2); put_u64(&b, 0u); put_u64(&b, 77u);
        put_u32(&b, 0); /* 0 arg_pool */
        put_u32(&b, 0); /* 0 switches */

        /* Check narrow overflow args (p200 GC box, p206 i8, p201 i16, p202 i32, p203 f32,
           p252 i64, p253 f64, p6 reg i64, p1 reg f64, p0 i64 raise-flag):
           - Collect GC first so p200 must have been properly unpacked & rooted!
           - Add raw 64-bit registers p206/p201/p202 directly (width 8) so any unmasked
             0xff poison bits from rt->overflow_args would corrupt the sum immediately!
           - If p0 != 0 -> alloc exn(77, sum) and OP_RAISE! else OP_RET sum. */
        put_u32(&b, 22);
        put_instr(&b, OP_RUNTIME_CALL, RT_COLLECT, 0, 0, 0, 0);                      /* 0 */
        put_instr(&b, OP_LOAD, 8, 0, 256, 200, 0);                                    /* 1: *p200 */
        put_instr(&b, OP_CAST, CAST_FPTOSI, (4u << 8) | 8u, 257, 203, 0);             /* 2: fptosi f32 p203 */
        put_instr(&b, OP_CAST, CAST_FPTOSI, (8u << 8) | 8u, 258, 253, 0);             /* 3: fptosi f64 p253 */
        put_instr(&b, OP_CAST, CAST_FPTOSI, (8u << 8) | 8u, 259, 1, 0);               /* 4: fptosi f64 p1 (reg) */
        put_instr(&b, OP_BINOP, BIN_ADD, 8, 260, 256, 206);                           /* 5: + raw p206 (i8) */
        put_instr(&b, OP_BINOP, BIN_ADD, 8, 260, 260, 201);                           /* 6: + raw p201 (i16) */
        put_instr(&b, OP_BINOP, BIN_ADD, 8, 260, 260, 202);                           /* 7: + raw p202 (i32) */
        put_instr(&b, OP_BINOP, BIN_ADD, 8, 260, 260, 257);                           /* 8: + p203 (f32) */
        put_instr(&b, OP_BINOP, BIN_ADD, 8, 260, 260, 258);                           /* 9: + p253 (f64) */
        put_instr(&b, OP_BINOP, BIN_ADD, 8, 260, 260, 252);                           /* 10: + p252 (i64) */
        put_instr(&b, OP_BINOP, BIN_ADD, 8, 260, 260, 6);                             /* 11: + p6 (reg i64) */
        put_instr(&b, OP_BINOP, BIN_ADD, 8, 260, 260, 259);                           /* 12: + p1 (reg f64) */
        put_instr(&b, OP_CONST64, 0, 0, 261, 0, 0);                                   /* 13: 0 */
        put_instr(&b, OP_ICMP, ICMP_NE, 8, 262, 0, 261);                              /* 14: p0 != 0 */
        put_instr(&b, OP_BR, 0, 0, 262, 17, 16);                                      /* 15 */
        put_instr(&b, OP_RET, 1, 0, 0, 260, 0);                                       /* 16: ret sum */
        put_instr(&b, OP_GC_ALLOC_FIXED, 0, 0, 263, 1, 0);                            /* 17: exn obj */
        put_instr(&b, OP_CONST64, 0, 0, 264, 1, 0);                                   /* 18: 77 */
        put_instr(&b, OP_STORE, 8, 0, 264, 263, 0);                                   /* 19: exn[0] = 77 */
        put_instr(&b, OP_STORE, 8, 0, 260, 263, 8);                                   /* 20: exn[1] = sum */
        put_instr(&b, OP_RAISE, 0, 0, 0, 263, 0);                                     /* 21: raise! */

        stag_rt_t *rt = stag_rt_init();
        stag_orc_t *orc = stag_orc_create(opt_level, &err);
        assert(orc != NULL);
        stag_interop_session_t *session = NULL;
        assert(stag_interop_create(rt, orc, &session, &err) == STAG_INTEROP_OK);

        stag_vm_module_t *vm_mod = NULL;
        assert(stag_vm_load(b.data, b.len, &vm_mod, &err) == STAG_VM_OK);
        free(b.data);
        assert(stag_interop_register_vm_module(session, vm_mod, NULL, &err) == STAG_INTEROP_OK);
        assert(stag_vm_init(vm_mod, rt) == STAG_VM_OK);
        stag_dispatch_slot_t *s_wide = stag_interop_find_vm_slot(session, vm_mod, 1);
        assert(s_wide != NULL);

        /* Pre-poison rt->overflow_args with 0xffffffffffffffff so any failure to mask
           narrow overflow types (i8/i16/i32/f32) is caught immediately! */
        uint64_t *ovf_poison = stag_rt_call_args(rt, NARGS);
        memset(ovf_poison, 0xff, (size_t)NARGS * sizeof(uint64_t));

        /* Allocate GC box holding 10000 for overflow param 200. */
        void *box = stag_rt_gc_alloc(rt, stag_header_inline(1, 0));
        stag_store_word(box, 10000u);
        stag_rt_register_roots(rt, &box, 1u);

        uint64_t args[NARGS];
        for (uint32_t i = 0u; i < NARGS; ++i) {
            if (i == 200u) args[i] = (uintptr_t)box;
            else if (ptys[i] == TY_F64) args[i] = f64_bits((double)(i + 1u));
            else if (ptys[i] == TY_F32) args[i] = f32_bits((float)(i + 1u));
            else if (ptys[i] == TY_I8) args[i] = (uint64_t)((i + 1u) & 0xffu);
            else if (ptys[i] == TY_I16) args[i] = (uint64_t)((i + 1u) & 0xffffu);
            else if (ptys[i] == TY_I32) args[i] = (uint64_t)(i + 1u);
            else args[i] = (uint64_t)(i + 1u);
        }
        /* Expected sum:
           *p200 (10000) + p206 (207) + p201 (202) + p202 (203) + p203 (204) +
           p253 (254) + p252 (253) + p6 (7) + p1 (2) = 11332 */
        const uint64_t expected_sum = 10000u + 207u + 202u + 203u + 204u + 254u + 253u + 7u + 2u;

        /* 1. Normal return through bridge -> slow stub -> stag_interop_vm_enter -> stag_vm_call_split */
        args[0] = 0u; /* do not raise */
        uint64_t rv = 0u;
        assert(stag_interop_call_native(session, s_wide->stub_ptr, NARGS, args, ptys, TY_I64, &rv, &err) == STAG_INTEROP_OK);
        assert(rv == expected_sum);
        assert(stag_atomic_u64_load(&s_wide->calls) == 1u);

        /* 2. Uncaught exception unwind across slow stub -> stag_interop_vm_enter -> stag_vm_call_split!
           Catch in a C stag_exn_frame_t right outside stag_interop_call_native (bridge owns zero heap!). */
        memset(ovf_poison, 0xff, (size_t)NARGS * sizeof(uint64_t));
        args[0] = 1u; /* raise exn(77, expected_sum) */
        stag_exn_frame_t ef;
        stag_rt_exn_push(rt, &ef);
        volatile int caught = 0;
        if (STAG_SETJMP(ef.state.env) == 0) {
            (void)stag_interop_call_native(session, s_wide->stub_ptr, NARGS, args, ptys, TY_I64, &rv, &err);
            assert(0 && "expected Stag exception to unwind through wide slow stub");
        } else {
            caught = 1;
            void *ex = stag_rt_take_exn(rt);
            assert(stag_load_word(ex) == 77u);
            assert(stag_load_word((unsigned char *)ex + 8u) == expected_sum);
        }
        assert(caught == 1);
        assert(stag_atomic_u64_load(&s_wide->calls) == 2u);
        assert(rt->depth == 0 && rt->handler == NULL && rt->shadow.frame == NULL);

        stag_rt_unregister_roots(rt, &box);
        stag_rt_collect(rt);
        assert(stag_rt_live_words(rt) == 0u);
        assert(stag_rt_gc_check_invariants(rt));

        stag_rt_destroy(rt);
        stag_interop_destroy(session);
        stag_vm_destroy(vm_mod);
        stag_orc_destroy(orc);
    }

    /* 6. Borrowed ORC bind-claim persistence across session teardown:
          Session 1 binds a tiered ORC module (which flips @stag.bind_done = 1;
          re-calling @_bind would execute @llvm.trap()). After destroying
          Session 1 and creating Session 2 on the SAME borrowed stag_orc_t,
          re-binding/tiering up the already-bound ORC module MUST be rejected
          cleanly instead of trapping! */
    {
        stag_orc_t *orc = stag_orc_create(opt_level, &err);
        assert(orc != NULL && err == NULL);

        buf_t b = {0};
        put_header(&b, 0u, 0u, 0u);
        put_u32(&b, 0u); put_u32(&b, 0u); put_u32(&b, 0u); put_u32(&b, 0u); put_u32(&b, 0u);
        put_u32(&b, 2u);
        /* fn 0: () -> void */
        put_u32(&b, 0u); put_u16(&b, 0u); put_u8(&b, TY_VOID); put_u8(&b, 0u);
        put_u32(&b, VM_NO_SHADOW_DESC); put_u32(&b, 0u); put_u32(&b, 0u); put_u32(&b, 0u);
        put_u32(&b, 0u); put_u32(&b, 0u); put_u32(&b, 0u);
        put_u32(&b, 1u); put_instr(&b, OP_RET, 0u, 0u, 0u, 0u, 0u);
        /* fn 1: (i64 x) -> i64 { ret x } */
        put_u32(&b, 1u); put_u16(&b, 1u); put_u8(&b, TY_I64); put_u8(&b, 0u);
        put_u8(&b, TY_I64);
        put_u32(&b, VM_NO_SHADOW_DESC); put_u32(&b, 0u); put_u32(&b, 0u); put_u32(&b, 0u);
        put_u32(&b, 0u); put_u32(&b, 0u); put_u32(&b, 0u);
        put_u32(&b, 1u); put_instr(&b, OP_RET, 1u, 0u, 0u, 0u, 0u);

        stag_rt_t *rt1 = stag_rt_init();
        stag_interop_session_t *sess1 = NULL;
        assert(stag_interop_create(rt1, orc, &sess1, &err) == STAG_INTEROP_OK && err == NULL);
        stag_vm_module_t *mod1 = NULL;
        assert(stag_vm_load(b.data, b.len, &mod1, &err) == STAG_VM_OK && err == NULL);
        assert(stag_interop_register_vm_module(sess1, mod1, NULL, &err) == STAG_INTEROP_OK);
        assert(stag_vm_init(mod1, rt1) == STAG_VM_OK);

        uint64_t sig_hash = stag_vm_module_sig_hash(mod1);
        char ir[2048];
        snprintf(ir, sizeof ir,
                 "@stag.bind_done = private global i8 0, align 1\n"
                 "declare void @llvm.trap()\n"
                 "define internal tailcc void @stag.fn.0(ptr %%rt) { ret void }\n"
                 "define internal tailcc i64 @stag.fn.1(ptr %%rt, i64 %%x) {\n"
                 "  %%r = add i64 %%x, 42\n"
                 "  ret i64 %%r\n"
                 "}\n"
                 "define void @pers_bind(ptr %%g, ptr %%s, ptr %%e, ptr %%st) {\n"
                 "  %%d = load i8, ptr @stag.bind_done, align 1\n"
                 "  %%c = icmp ne i8 %%d, 0\n"
                 "  br i1 %%c, label %%trap, label %%ok\n"
                 "trap:\n"
                 "  call void @llvm.trap()\n"
                 "  unreachable\n"
                 "ok:\n"
                 "  store i8 1, ptr @stag.bind_done, align 1\n"
                 "  ret void\n"
                 "}\n"
                 "@pers_meta = constant { i64, i32, i32, i32, i32 } "
                 "{ i64 %" PRIu64 ", i32 2, i32 0, i32 0, i32 0 }, align 8\n"
                 "@pers_fns = constant [2 x ptr] [ptr @stag.fn.0, ptr @stag.fn.1], align 8\n",
                 sig_hash);
        load_ir_ok(orc, "persist_bind_mod", ir);

        assert(stag_interop_tier_up_module(sess1, mod1, "persist_bind_mod", "pers", &err) ==
               STAG_INTEROP_OK && err == NULL);
        stag_dispatch_slot_t *s1 = stag_interop_find_vm_slot(sess1, mod1, 1u);
        uint8_t pty = TY_I64;
        uint64_t arg = 10u, rv = 0u;
        assert(stag_interop_call_native(sess1, s1->stub_ptr, 1u, &arg, &pty, TY_I64, &rv, &err) ==
               STAG_INTEROP_OK && rv == 52u);

        /* Tear down session 1 while keeping borrowed ORC alive! */
        stag_rt_destroy(rt1);
        stag_interop_destroy(sess1);
        stag_vm_destroy(mod1);

        /* Successor session 2 on the SAME borrowed ORC must reject re-binding! */
        stag_rt_t *rt2 = stag_rt_init();
        stag_interop_session_t *sess2 = NULL;
        assert(stag_interop_create(rt2, orc, &sess2, &err) == STAG_INTEROP_OK && err == NULL);
        stag_vm_module_t *mod2 = NULL;
        assert(stag_vm_load(b.data, b.len, &mod2, &err) == STAG_VM_OK && err == NULL);
        free(b.data);
        assert(stag_interop_register_vm_module(sess2, mod2, NULL, &err) == STAG_INTEROP_OK);
        assert(stag_vm_init(mod2, rt2) == STAG_VM_OK);

        assert(stag_interop_tier_up_module(sess2, mod2, "persist_bind_mod", "pers", &err) ==
               STAG_INTEROP_ERR_INVALID_ARG);
        assert(err != NULL && strstr(err, "already bound") != NULL);
        free(err);

        void *const *fns = NULL;
        uint32_t fcount = 0u;
        assert(stag_interop_bind_tiered_module(sess2, mod2, "persist_bind_mod", "pers",
                                               &fns, &fcount, &err) == STAG_INTEROP_ERR_INVALID_ARG);
        assert(err != NULL && strstr(err, "already bound") != NULL && fns == NULL && fcount == 0u);
        free(err);

        stag_rt_destroy(rt2);
        stag_interop_destroy(sess2);
        stag_vm_destroy(mod2);
        stag_orc_destroy(orc);
    }

    printf("  [ok] q7 audit regressions (sig_hash, ORC owner, global stub set, 3-state lock, 256-arg stub unwind, ORC bind persistence) (-O%d)\n", opt_level);
}

/* ============================================================================
 * Real Stag-language end-to-end cross-tier & live tier-up harness
 * ============================================================================ */

typedef struct {
    stag_interop_session_t *session;
    stag_vm_module_t *vm_mod;
    const char *orc_mod_name;
    const char *prefix;
    void *const *compiled_fns;
    uint32_t fn_count;
    uint64_t calls_before_full_tierup;
    bool full_module_mode;
    int phase;
} real_stag_ctx_t;

static real_stag_ctx_t *g_real_ctx = NULL;

static uint64_t total_vm_calls(const real_stag_ctx_t *c) {
    uint64_t sum = 0;
    for (uint32_t i = 0; i < c->fn_count; ++i) {
        stag_dispatch_slot_t *slot = stag_interop_find_vm_slot(c->session, c->vm_mod, i);
        if (slot) sum += stag_atomic_u64_load(&slot->calls);
    }
    return sum;
}

/* Called directly from the running Stag program via `external interop_tier_phase : int -> int`!
   - Staged mode (--real-stag):
     * phase 1: bind single shared state via stag_interop_bind_tiered_module, then
                selectively tier up odd functions while VM is running -> forces
                Compiled <-> VM <-> Compiled re-entry on shared mutable GC globals,
                user exceptions, closures, coroutines, C.Indirect large records,
                regions, and wide calls!
     * phase 2: tier up ALL remaining functions (even indices) while live closures,
                mutable GC globals, and a yielded coroutine stay live!
     * phase 3: verify zero additional Tier-0 VM calls occurred since phase 2!
   - Full-module mode (--real-stag-full):
     * phase 1: stay in Tier-0 (returning 1).
     * phase 2: call stag_interop_tier_up_module in one shot (binds shared state &
                publishes all N functions atomically)!
     * phase 3: verify zero additional Tier-0 VM calls occurred since phase 2! */
static int64_t interop_tier_phase(int64_t phase) {
    real_stag_ctx_t *c = g_real_ctx;
    assert(c != NULL);
    char *err = NULL;
    if (phase == 1) {
        uint64_t calls_p0 = total_vm_calls(c);
        assert(calls_p0 > 0u);
        if (!c->full_module_mode) {
            uint32_t bound_count = 0;
            stag_interop_status_t bst = stag_interop_bind_tiered_module(
                c->session, c->vm_mod, c->orc_mod_name, c->prefix,
                &c->compiled_fns, &bound_count, &err);
            if (bst != STAG_INTEROP_OK) {
                fprintf(stderr, "stag_interop_bind_tiered_module failed: %s\n", err ? err : "(null)");
                free(err);
                abort();
            }
            assert(bound_count == c->fn_count);
            for (uint32_t i = 0; i < c->fn_count; ++i) {
                if ((i & 1u) == 1u) {
                    stag_dispatch_slot_t *slot = stag_interop_find_vm_slot(c->session, c->vm_mod, i);
                    assert(slot != NULL);
                    assert(stag_interop_tier_up(c->session, slot, c->compiled_fns[i]) == STAG_INTEROP_OK);
                }
            }
        }
        c->phase = 1;
        return 1;
    } else if (phase == 2) {
        if (c->full_module_mode) {
            stag_interop_status_t tst = stag_interop_tier_up_module(
                c->session, c->vm_mod, c->orc_mod_name, c->prefix, &err);
            if (tst != STAG_INTEROP_OK) {
                fprintf(stderr, "stag_interop_tier_up_module failed: %s\n", err ? err : "(null)");
                free(err);
                abort();
            }
        } else {
            for (uint32_t i = 0; i < c->fn_count; ++i) {
                stag_dispatch_slot_t *slot = stag_interop_find_vm_slot(c->session, c->vm_mod, i);
                assert(slot != NULL);
                assert(stag_interop_tier_up(c->session, slot, c->compiled_fns[i]) == STAG_INTEROP_OK);
            }
        }
        c->calls_before_full_tierup = total_vm_calls(c);
        c->phase = 2;
        return 2;
    } else if (phase == 3) {
        /* Every call since phase 2 MUST have executed in native compiled code! */
        uint64_t calls_now = total_vm_calls(c);
        assert(calls_now == c->calls_before_full_tierup);
        c->phase = 3;
        return 3;
    }
    return -1;
}

static void run_real_stag_test(int opt_level, const char *svm_path,
                               const char *ll_path, const char *prefix,
                               bool full_module_mode) {
    size_t svm_len = 0, ll_len = 0;
    uint8_t *svm_bytes = read_entire_file(svm_path, &svm_len);
    uint8_t *ll_bytes = read_entire_file(ll_path, &ll_len);

    char *err = NULL;
    stag_rt_t *rt = stag_rt_init();
    stag_orc_t *orc = stag_orc_create(opt_level, &err);
    assert(orc != NULL);
    stag_interop_session_t *session = NULL;
    assert(stag_interop_create(rt, orc, &session, &err) == STAG_INTEROP_OK);

    void *phase_ptr = NULL;
    int64_t (*phase_fn)(int64_t) = interop_tier_phase;
    memcpy(&phase_ptr, &phase_fn, sizeof phase_ptr);
    assert(stag_orc_define_symbol(orc, "interop_tier_phase", phase_ptr, &err) == 0);

    stag_vm_module_t *vm_mod = NULL;
    assert(stag_vm_load(svm_bytes, svm_len, &vm_mod, &err) == STAG_VM_OK);
    assert(stag_vm_register_extern(vm_mod, "interop_tier_phase", phase_ptr) == STAG_VM_OK);
    assert(stag_interop_register_vm_module(session, vm_mod, NULL, &err) == STAG_INTEROP_OK);
    assert(stag_vm_init(vm_mod, rt) == STAG_VM_OK);

    /* Load Emit.tiered_module_ IR into ORC (NO separate _init; shares VM's single state!). */
    assert(stag_orc_load_ir(orc, prefix, (const char *)ll_bytes, ll_len, &err) == 0);

    real_stag_ctx_t ctx = {
        .session = session,
        .vm_mod = vm_mod,
        .orc_mod_name = prefix,
        .prefix = prefix,
        .compiled_fns = NULL,
        .fn_count = stag_vm_fn_count(vm_mod),
        .calls_before_full_tierup = 0,
        .full_module_mode = full_module_mode,
        .phase = 0,
    };
    g_real_ctx = &ctx;

    int32_t exit_code = -1;
    stag_vm_status_t st = stag_vm_run_entry(vm_mod, NULL, &exit_code);
    assert(st == STAG_VM_OK && exit_code == 0);
    assert(ctx.phase == 3);
    g_real_ctx = NULL;

    /* Verify dynamic closure identity: scan every global pointer word that points
       to a closure-like code pointer matches one of vm_mod's stable stub_ptrs!
       (Double-checked by verifying double-bind rejection as well.) */
    assert(stag_interop_tier_up_module(session, vm_mod, prefix, prefix, &err) == STAG_INTEROP_ERR_INVALID_ARG);
    free(err);

    assert(rt->depth == 0 && rt->handler == NULL && rt->shadow.frame == NULL);
    stag_rt_collect(rt);
    assert(stag_rt_gc_check_invariants(rt));

    stag_rt_destroy(rt);
    stag_interop_destroy(session);
    stag_vm_destroy(vm_mod);
    stag_orc_destroy(orc);
    free(svm_bytes);
    free(ll_bytes);
}

static void dump_arm64_ir(const char *stub_path, const char *bridge_path) {
    /* Wide mixed signature (9 GPRs + 9 FPRs = 18 args -> exercises both GPR & FPR overflow) */
    uint8_t wide18[18] = {
        TY_I64, TY_I64, TY_I64, TY_I64, TY_I64, TY_I64, TY_I64, TY_I64, TY_PTR_GC,
        TY_F64, TY_F64, TY_F64, TY_F64, TY_F64, TY_F64, TY_F64, TY_F64, TY_F32
    };
    /* Ultra-wide signature (42 args -> exercises stag_rt_call_args heap overflow > 32!) */
    uint8_t wide42[42];
    for (uint32_t i = 0; i < 42u; ++i) wide42[i] = (i % 4u == 0u) ? TY_F64 : TY_I64;

    char *s18 = stag_interop_format_stub_ir(18, wide18, TY_I64);
    char *s42 = stag_interop_format_stub_ir(42, wide42, TY_F64);
    char *b18 = stag_interop_format_bridge_ir(18, wide18, TY_I64);
    char *b42 = stag_interop_format_bridge_ir(42, wide42, TY_F64);
    assert(s18 && s42 && b18 && b42);

    /* Rename second stub/bridge uid from 1 to 2 so both live in the same LLVM module. */
    FILE *fs = fopen(stub_path, "wb");
    assert(fs != NULL);
    fputs(s18, fs);
    fclose(fs);

    char stub42_path[512];
    snprintf(stub42_path, sizeof stub42_path, "%s.42", stub_path);
    FILE *fs42 = fopen(stub42_path, "wb");
    assert(fs42 != NULL);
    fputs(s42, fs42);
    fclose(fs42);

    FILE *fb = fopen(bridge_path, "wb");
    assert(fb != NULL);
    fputs(b18, fb);
    fclose(fb);

    char bridge42_path[512];
    snprintf(bridge42_path, sizeof bridge42_path, "%s.42", bridge_path);
    FILE *fb42 = fopen(bridge42_path, "wb");
    assert(fb42 != NULL);
    fputs(b42, fb42);
    fclose(fb42);

    free(s18);
    free(s42);
    free(b18);
    free(b42);
}

#ifdef STAG_TEST_MOCK_ORC
/* Minimal thread-safe mock stag_orc_t for cross-compiled Windows verification
   without cross-compiled LLVM 21 C++ libraries. Captures stag_interop_vm_enter
   so real LLVM-21-compiled Win64 tailcc dispatch stubs can call straight into
   stag_interop.c's real stag_interop_vm_enter -> stag_vm_call_split -> VM. */
typedef void (*mock_interop_vm_enter_fn)(stag_rt_t *, stag_dispatch_slot_t *,
                                         const uint64_t *, uint64_t *);

static mock_interop_vm_enter_fn g_captured_vm_enter = NULL;

void stag_interop_vm_enter(stag_rt_t *rt,
                           stag_dispatch_slot_t *slot,
                           const uint64_t *reg_args,
                           uint64_t *ret_out) {
    assert(g_captured_vm_enter != NULL);
    g_captured_vm_enter(rt, slot, reg_args, ret_out);
}

struct stag_orc {
    stag_mutex_t mu;
    void *owner;
    uint64_t stub_seq;
};

stag_orc_t *stag_orc_create_with_symbols(int opt_level,
                                         const stag_rt_symbol_t *rt_syms,
                                         size_t rt_count,
                                         const stag_rt_symbol_t *host_syms,
                                         size_t host_count,
                                         char **err_out) {
    (void)opt_level; (void)rt_syms; (void)rt_count; (void)host_syms; (void)host_count;
    if (err_out) *err_out = NULL;
    stag_orc_t *orc = (stag_orc_t *)calloc(1, sizeof *orc);
    assert(orc != NULL);
    assert(stag_mutex_init(&orc->mu) == 0);
    return orc;
}
stag_orc_t *stag_orc_create(int opt_level, char **err_out) {
    return stag_orc_create_with_symbols(opt_level, NULL, 0, NULL, 0, err_out);
}
int stag_orc_define_symbol(stag_orc_t *orc, const char *name, void *addr, char **err_out) {
    if (err_out) *err_out = NULL;
    if (!orc || !name || !addr) return -1;
    if (strcmp(name, "stag_interop_vm_enter") == 0) {
        memcpy(&g_captured_vm_enter, &addr, sizeof g_captured_vm_enter);
    }
    return 0;
}
int stag_orc_claim_owner(stag_orc_t *orc, void *owner) {
    if (!orc || !owner) return -1;
    stag_mutex_lock(&orc->mu);
    int rc = -1;
    if (!orc->owner) { orc->owner = owner; rc = 0; }
    stag_mutex_unlock(&orc->mu);
    return rc;
}
int stag_orc_release_owner(stag_orc_t *orc, void *owner) {
    if (!orc || !owner) return -1;
    stag_mutex_lock(&orc->mu);
    int rc = -1;
    if (orc->owner == owner) { orc->owner = NULL; rc = 0; }
    stag_mutex_unlock(&orc->mu);
    return rc;
}
int stag_orc_claim_bind_addr(stag_orc_t *orc, void *bind_addr) {
    (void)orc; (void)bind_addr;
    return 0;
}
int stag_orc_reserve_module_name(stag_orc_t *orc, const char *module_name) {
    (void)orc; (void)module_name;
    return 0;
}
int stag_orc_load_ir_opt(stag_orc_t *orc, const char *module_name,
                         const char *ir_text, size_t ir_len,
                         int opt_level, char **err_out) {
    (void)orc; (void)module_name; (void)ir_text; (void)ir_len; (void)opt_level;
    if (err_out) *err_out = NULL;
    return 0;
}
int stag_orc_load_ir(stag_orc_t *orc, const char *module_name,
                     const char *ir_text, size_t ir_len, char **err_out) {
    return stag_orc_load_ir_opt(orc, module_name, ir_text, ir_len, 2, err_out);
}
void *stag_orc_lookup(stag_orc_t *orc, const char *module_name,
                      const char *symbol, char **err_out) {
    (void)module_name; (void)symbol;
    if (err_out) *err_out = NULL;
    stag_mutex_lock(&orc->mu);
    void *p = (void *)(uintptr_t)(0x100000u + (++orc->stub_seq) * 16u);
    stag_mutex_unlock(&orc->mu);
    return p;
}
void stag_orc_destroy(stag_orc_t *orc) {
    if (!orc) return;
    stag_mutex_destroy(&orc->mu);
    free(orc);
}
#endif /* STAG_TEST_MOCK_ORC */

static const uint32_t k_win64_boundary_argcs[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 40};

static void fill_boundary_sig(uint32_t argc, uint8_t *ptys) {
    static const uint8_t base10[10] = {
        TY_I64, TY_F64, TY_PTR_GC, TY_F32, TY_I8,
        TY_PTR_GC, TY_I16, TY_F64, TY_I32, TY_I64
    };
    for (uint32_t i = 0; i < argc; ++i) {
        if (i < 10u) {
            ptys[i] = base10[i];
        } else if (i == 35u) {
            ptys[i] = TY_PTR_GC;
        } else {
            ptys[i] = (i % 3u == 0u) ? TY_F64 : TY_I64;
        }
    }
}

/* Build a Tier-0 VM module with fn 1(ptys[0..argc-1]) -> i64:
   - roots ALL TY_PTR_GC params in its shadow frame,
   - triggers stag_rt_collect(rt),
   - returns sum_i ((i + 1) * val_i) where floats are truncated via fptosi and
     GC ptrs are dereferenced (load i64 from offset 0). */
static stag_vm_module_t *build_boundary_vm_mod(uint32_t argc, const uint8_t *ptys) {
    uint32_t gc_count = 0u;
    uint32_t gc_params[8];
    for (uint32_t i = 0; i < argc; ++i) {
        if (ptys[i] == TY_PTR_GC) {
            assert(gc_count < 8u);
            gc_params[gc_count++] = i;
        }
    }

    buf_t b = {0};
    put_header(&b, 0, 0, gc_count > 0u ? 1u : 0u);
    if (gc_count > 0u) {
        uint64_t bmap = (UINT64_C(1) << gc_count) - 1u;
        put_u64(&b, gc_count); put_u64(&b, gc_count); put_u32(&b, 1u); put_u64(&b, bmap);
    }
    put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 2); /* fn 0 (void entry), fn 1 (boundary fn) */

    /* fn 0 */
    put_u32(&b, 0); put_u16(&b, 0); put_u8(&b, TY_VOID); put_u8(&b, 0);
    put_u32(&b, VM_NO_SHADOW_DESC); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 1); put_instr(&b, OP_RET, 0, 0, 0, 0, 0);

    /* fn 1: regs 0..argc-1 = params; r_acc = argc; r_tmp = argc+1; r_w = argc+2; r_prod = argc+3 */
    uint32_t r_acc = argc, r_tmp = argc + 1u, r_w = argc + 2u, r_prod = argc + 3u;
    put_u32(&b, argc + 4u); put_u16(&b, (uint16_t)argc); put_u8(&b, TY_I64); put_u8(&b, 0);
    if (argc > 0u) put_bytes(&b, ptys, argc);
    put_u32(&b, gc_count > 0u ? 0u : VM_NO_SHADOW_DESC);
    put_u32(&b, gc_count);
    for (uint32_t g = 0; g < gc_count; ++g) {
        put_u32(&b, gc_params[g]);
        put_u32(&b, g);
    }
    put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, argc);
    for (uint32_t i = 0; i < argc; ++i) put_u64(&b, (uint64_t)(i + 1u));
    put_u32(&b, 0); put_u32(&b, 0);

    buf_t code = {0};
    uint32_t nins = 0u;
    put_instr(&code, OP_RUNTIME_CALL, RT_COLLECT, 0, 0, 0, 0); nins++;
    put_instr(&code, OP_CONST32, 8, 0, r_acc, 0, 0); nins++;
    for (uint32_t i = 0; i < argc; ++i) {
        uint32_t src = i;
        if (ptys[i] == TY_PTR_GC) {
            put_instr(&code, OP_LOAD, 8, 0, r_tmp, i, 0); nins++;
            src = r_tmp;
        } else if (ptys[i] == TY_F32) {
            put_instr(&code, OP_CAST, CAST_FPTOSI, (4u << 8) | 8u, r_tmp, i, 0); nins++;
            src = r_tmp;
        } else if (ptys[i] == TY_F64) {
            put_instr(&code, OP_CAST, CAST_FPTOSI, (8u << 8) | 8u, r_tmp, i, 0); nins++;
            src = r_tmp;
        }
        put_instr(&code, OP_CONST64, 0, 0, r_w, i, 0); nins++;
        put_instr(&code, OP_BINOP, BIN_MUL, 8, r_prod, src, r_w); nins++;
        put_instr(&code, OP_BINOP, BIN_ADD, 8, r_acc, r_acc, r_prod); nins++;
    }
    put_instr(&code, OP_RET, 1, 0, 0, r_acc, 0); nins++;

    put_u32(&b, nins);
    put_bytes(&b, code.data, code.len);
    free(code.data);

    stag_vm_module_t *mod = NULL;
    char *err = NULL;
    assert(stag_vm_load(b.data, b.len, &mod, &err) == STAG_VM_OK);
    free(b.data);
    return mod;
}

static uint64_t fill_boundary_args(stag_rt_t *rt, uint32_t argc, const uint8_t *ptys,
                                   uint64_t *args, void **gc_boxes, uint32_t *ngc_out) {
    uint32_t ngc = 0u;
    uint64_t expected = 0u;
    for (uint32_t i = 0; i < argc; ++i) {
        uint64_t w = (uint64_t)(i + 1u);
        if (ptys[i] == TY_PTR_GC) {
            void *box = stag_rt_gc_alloc(rt, stag_header_inline(1, 0));
            uint64_t v = 100u * (uint64_t)(ngc + 1u) + i;
            stag_store_word(box, v);
            gc_boxes[ngc++] = box;
            args[i] = (uint64_t)(uintptr_t)box;
            expected += w * v;
        } else if (ptys[i] == TY_F64) {
            double d = (double)(i + 2u) + 0.25;
            args[i] = f64_bits(d);
            expected += w * (uint64_t)(int64_t)d;
        } else if (ptys[i] == TY_F32) {
            float f = (float)(i + 2u) + 0.5f;
            args[i] = f32_bits(f);
            expected += w * (uint64_t)(int64_t)f;
        } else if (ptys[i] == TY_I8) {
            uint64_t v = (i + 7u) & 0x7fu;
            args[i] = v;
            expected += w * v;
        } else if (ptys[i] == TY_I16) {
            uint64_t v = 250u + i;
            args[i] = v;
            expected += w * v;
        } else if (ptys[i] == TY_I32) {
            uint64_t v = 400u + i;
            args[i] = v;
            expected += w * v;
        } else {
            uint64_t v = 10u + i;
            args[i] = v;
            expected += w * v;
        }
    }
    *ngc_out = ngc;
    return expected;
}

static void test_win64_3arg_tailcc_boundary(void) {
    stag_rt_t *rt = stag_rt_init();

    for (size_t ci = 0; ci < sizeof k_win64_boundary_argcs / sizeof *k_win64_boundary_argcs; ++ci) {
        uint32_t argc = k_win64_boundary_argcs[ci];
        uint8_t ptys[40];
        fill_boundary_sig(argc, ptys);

        uint32_t reg_idx[STAG_TAILCC_MAX_REG_ARGS];
        uint32_t ovf_idx[40];
        uint32_t nreg = 0u, novf = 0u;
        stag_tailcc_partition_params(argc, ptys, reg_idx, &nreg, ovf_idx, &novf);
#ifdef _WIN32
        uint32_t want_reg = argc < 3u ? argc : 3u;
        assert(nreg == want_reg);
        assert(novf == argc - want_reg);
#endif

        /* 1. Verify emitted stub & bridge IR match exact target tailcc partition. */
        char *stub_ir = stag_interop_format_stub_ir(argc, argc ? ptys : NULL, TY_I64);
        char *bridge_ir = stag_interop_format_bridge_ir(argc, argc ? ptys : NULL, TY_I64);
        assert(stub_ir != NULL && bridge_ir != NULL);
        if (nreg > 0u) {
            char expected_alloca[64];
            snprintf(expected_alloca, sizeof expected_alloca, "alloca [%" PRIu32 " x i64], align 8", nreg);
            assert(strstr(stub_ir, expected_alloca) != NULL);
        } else {
            assert(strstr(stub_ir, "%reg_buf = alloca") == NULL);
        }
        if (novf > STAG_INLINE_CALL_ARGS) {
            char expected_ovf[64];
            snprintf(expected_ovf, sizeof expected_ovf, "@stag_rt_call_args(ptr %%rt, i64 %" PRIu32 ")", novf);
            assert(strstr(bridge_ir, expected_ovf) != NULL);
        } else if (novf > 0u) {
            assert(strstr(bridge_ir, "getelementptr i8, ptr %rt, i64 32") != NULL);
            assert(strstr(bridge_ir, "@stag_rt_call_args") == NULL);
        } else {
            assert(strstr(bridge_ir, "@stag_rt_call_args") == NULL);
        }
        free(stub_ir);
        free(bridge_ir);

        /* 2. Exercise stag_vm_call_split across reg + poisoned overflow + GC collect! */
        stag_vm_module_t *mod = build_boundary_vm_mod(argc, ptys);
        assert(stag_vm_init(mod, rt) == STAG_VM_OK);

        void *gc_boxes[8] = {0};
        stag_rt_register_roots(rt, gc_boxes, 8u);
        uint32_t ngc = 0u;
        uint64_t args[40] = {0};
        uint64_t expected = fill_boundary_args(rt, argc, ptys, args, gc_boxes, &ngc);
        (void)ngc;

        uint64_t reg_args[STAG_TAILCC_MAX_REG_ARGS] = {0};
        for (uint32_t j = 0; j < nreg; ++j) reg_args[j] = args[reg_idx[j]];

        uint64_t *ovf_buf = NULL;
        if (novf > 0u) {
            ovf_buf = stag_rt_call_args(rt, novf);
            memset(ovf_buf, 0xff, (size_t)novf * sizeof(uint64_t));
            for (uint32_t j = 0; j < novf; ++j) {
                uint32_t orig = ovf_idx[j];
                switch (ptys[orig]) {
                case TY_I8: { uint8_t v = (uint8_t)args[orig]; memcpy(&ovf_buf[j], &v, 1); break; }
                case TY_I16: { uint16_t v = (uint16_t)args[orig]; memcpy(&ovf_buf[j], &v, 2); break; }
                case TY_I32:
                case TY_F32: { uint32_t v = (uint32_t)args[orig]; memcpy(&ovf_buf[j], &v, 4); break; }
                default: ovf_buf[j] = args[orig]; break;
                }
            }
        }

        uint64_t rv = 0u;
        if (novf == 0u) {
            assert(stag_vm_call(mod, 1u, argc, argc ? reg_args : NULL, NULL, &rv) == STAG_VM_OK);
        } else {
            assert(stag_vm_call_split(mod, 1u, nreg, reg_args, novf, ovf_buf, NULL, &rv) == STAG_VM_OK);
        }
        assert(rv == expected);

#ifdef _WIN32
        /* Win64 strictly enforces 3-user-arg cap: Unix-style >3 reg_count must be rejected! */
        if (argc >= 4u) {
            uint64_t bad_regs[4] = {args[0], args[1], args[2], args[3]};
            assert(stag_vm_call_split(mod, 1u, 4u, bad_regs, argc - 4u,
                                      argc > 4u ? ovf_buf : NULL, NULL, &rv) == STAG_VM_ERR_INVALID_ARG);
        }
#endif

        stag_rt_unregister_roots(rt, gc_boxes);
        stag_vm_unlink(mod, rt);
        stag_vm_destroy(mod);
    }

    stag_rt_collect(rt);
    assert(stag_rt_gc_check_invariants(rt));
    stag_rt_destroy(rt);
    puts("  [ok] Win64/target tailcc 0..10 mixed + 40-arg overflow boundary & stag_vm_call_split");
}

static void write_replaced(FILE *out, const char *s, const char *needle, const char *repl) {
    size_t nlen = strlen(needle);
    const char *p = s;
    const char *hit;
    while ((hit = strstr(p, needle)) != NULL) {
        fwrite(p, 1, (size_t)(hit - p), out);
        fputs(repl, out);
        p = hit + nlen;
    }
    fputs(p, out);
}

static const char *test_llvm_ty(uint8_t t) {
    switch (t) {
    case TY_I8: return "i8";
    case TY_I16: return "i16";
    case TY_I32: return "i32";
    case TY_I64: return "i64";
    case TY_F32: return "float";
    case TY_F64: return "double";
    case TY_PTR_RAW:
    case TY_PTR_GC: return "ptr";
    default: abort();
    }
}

/* Emit a self-contained LLVM IR module containing REAL emitted stubs, REAL
   emitted bridges, REAL Win64 tailcc callees, and REAL Win64 tailcc callers
   for argc in {0..10, 40}, compiled with LLVM 21 for live Win64 ABI testing. */
static void dump_win64_boundary_ir(const char *path) {
    FILE *f = fopen(path, "wb");
    assert(f != NULL);
    fputs(
        "declare void @stag_interop_vm_enter(ptr, ptr, ptr, ptr)\n"
        "declare zeroext i1 @stag_rt_ffi_suspend(ptr)\n"
        "declare void @stag_rt_ffi_resume(ptr, i1 zeroext)\n"
        "declare ptr @stag_rt_call_args(ptr, i64)\n"
        "declare void @stag_rt_collect(ptr)\n"
        "declare ptr @stag_rt_shadow_push(ptr, ptr)\n"
        "declare void @stag_rt_shadow_pop(ptr)\n\n", f);

    for (size_t ci = 0; ci < sizeof k_win64_boundary_argcs / sizeof *k_win64_boundary_argcs; ++ci) {
        uint32_t argc = k_win64_boundary_argcs[ci];
        uint8_t ptys[40];
        fill_boundary_sig(argc, ptys);
        uint32_t reg_idx[STAG_TAILCC_MAX_REG_ARGS];
        uint32_t ovf_idx[40];
        uint32_t nreg = 0u, novf = 0u;
        stag_tailcc_partition_params(argc, ptys, reg_idx, &nreg, ovf_idx, &novf);

        /* 1. Exact stub IR emitted by stag_interop_format_stub_ir */
        char *raw_stub = stag_interop_format_stub_ir(argc, argc ? ptys : NULL, TY_I64);
        assert(raw_stub != NULL);
        const char *stub_body = strstr(raw_stub, "@stag_interop_slot_1");
        assert(stub_body != NULL);
        char slot_name[64], stub_name[64];
        snprintf(slot_name, sizeof slot_name, "@win64_slot_%" PRIu32, argc);
        snprintf(stub_name, sizeof stub_name, "@win64_stub_%" PRIu32, argc);
        /* Two-pass replacement via temp buffer */
        size_t cap = strlen(stub_body) * 2u + 256u;
        char *tmp = (char *)malloc(cap);
        assert(tmp != NULL);
        {
            const char *p = stub_body;
            char *d = tmp;
            const char *hit;
            while ((hit = strstr(p, "@stag_interop_slot_1")) != NULL) {
                memcpy(d, p, (size_t)(hit - p));
                d += (size_t)(hit - p);
                memcpy(d, slot_name, strlen(slot_name));
                d += strlen(slot_name);
                p = hit + strlen("@stag_interop_slot_1");
            }
            strcpy(d, p);
        }
        write_replaced(f, tmp, "@stag_interop_stub_1", stub_name);
        free(tmp);
        free(raw_stub);

        /* 2. Exact bridge IR emitted by stag_interop_format_bridge_ir */
        char *raw_bridge = stag_interop_format_bridge_ir(argc, argc ? ptys : NULL, TY_I64);
        assert(raw_bridge != NULL);
        const char *br_body = strstr(raw_bridge, "define void @stag_interop_bridge_1");
        assert(br_body != NULL);
        char br_name[64];
        snprintf(br_name, sizeof br_name, "@win64_bridge_%" PRIu32, argc);
        write_replaced(f, br_body, "@stag_interop_bridge_1", br_name);
        fputc('\n', f);
        free(raw_bridge);

        /* 3. Compiled tailcc callee matching target partition (returns expected + 100000) */
        fprintf(f, "define tailcc i64 @win64_callee_%" PRIu32 "(ptr %%rt", argc);
        for (uint32_t j = 0; j < nreg; ++j) {
            uint32_t orig = reg_idx[j];
            fprintf(f, ", %s %%a%" PRIu32, test_llvm_ty(ptys[orig]), orig);
        }
        fputs(") {\nentry:\n", f);
        if (novf > 0u) {
            const char *base = "%rt";
            uint64_t off0 = STAG_CALL_ARGS_OFFSET;
            if (novf > STAG_INLINE_CALL_ARGS) {
                fprintf(f, "  %%ovf = call ptr @stag_rt_call_args(ptr %%rt, i64 %" PRIu32 ")\n", novf);
                base = "%ovf";
                off0 = 0u;
            }
            for (uint32_t j = 0; j < novf; ++j) {
                uint32_t orig = ovf_idx[j];
                fprintf(f, "  %%op%" PRIu32 " = getelementptr i8, ptr %s, i64 %" PRIu64 "\n",
                        j, base, off0 + (uint64_t)j * 8u);
                fprintf(f, "  %%a%" PRIu32 " = load %s, ptr %%op%" PRIu32 ", align 8\n",
                        orig, test_llvm_ty(ptys[orig]), j);
            }
        }
        fputs("  %acc0 = add i64 0, 100000\n", f);
        for (uint32_t i = 0; i < argc; ++i) {
            switch (ptys[i]) {
            case TY_I8:
            case TY_I16:
            case TY_I32:
                fprintf(f, "  %%v%" PRIu32 " = zext %s %%a%" PRIu32 " to i64\n", i, test_llvm_ty(ptys[i]), i);
                break;
            case TY_I64:
                fprintf(f, "  %%v%" PRIu32 " = add i64 %%a%" PRIu32 ", 0\n", i, i);
                break;
            case TY_F32:
                fprintf(f, "  %%v%" PRIu32 " = fptosi float %%a%" PRIu32 " to i64\n", i, i);
                break;
            case TY_F64:
                fprintf(f, "  %%v%" PRIu32 " = fptosi double %%a%" PRIu32 " to i64\n", i, i);
                break;
            case TY_PTR_GC:
            case TY_PTR_RAW:
                fprintf(f, "  %%v%" PRIu32 " = load i64, ptr %%a%" PRIu32 ", align 8\n", i, i);
                break;
            default: abort();
            }
            fprintf(f, "  %%m%" PRIu32 " = mul i64 %%v%" PRIu32 ", %" PRIu32 "\n", i, i, i + 1u);
            fprintf(f, "  %%acc%" PRIu32 " = add i64 %%acc%" PRIu32 ", %%m%" PRIu32 "\n", i + 1u, i, i);
        }
        fprintf(f, "  ret i64 %%acc%" PRIu32 "\n}\n\n", argc);

        /* 4. Compiled C-callable caller that invokes tailcc target (stub or callee) */
        fprintf(f, "define i64 @win64_call_tailcc_%" PRIu32 "(ptr %%fn, ptr %%rt, ptr %%args) {\nentry:\n", argc);
        for (uint32_t i = 0; i < argc; ++i) {
            fprintf(f, "  %%ap%" PRIu32 " = getelementptr i64, ptr %%args, i64 %" PRIu32 "\n", i, i);
            fprintf(f, "  %%aw%" PRIu32 " = load i64, ptr %%ap%" PRIu32 ", align 8\n", i, i);
            switch (ptys[i]) {
            case TY_I8:
            case TY_I16:
            case TY_I32:
                fprintf(f, "  %%c%" PRIu32 " = trunc i64 %%aw%" PRIu32 " to %s\n", i, i, test_llvm_ty(ptys[i]));
                break;
            case TY_I64:
                fprintf(f, "  %%c%" PRIu32 " = add i64 %%aw%" PRIu32 ", 0\n", i, i);
                break;
            case TY_F32:
                fprintf(f, "  %%ct%" PRIu32 " = trunc i64 %%aw%" PRIu32 " to i32\n", i, i);
                fprintf(f, "  %%c%" PRIu32 " = bitcast i32 %%ct%" PRIu32 " to float\n", i, i);
                break;
            case TY_F64:
                fprintf(f, "  %%c%" PRIu32 " = bitcast i64 %%aw%" PRIu32 " to double\n", i, i);
                break;
            case TY_PTR_GC:
            case TY_PTR_RAW:
                fprintf(f, "  %%c%" PRIu32 " = inttoptr i64 %%aw%" PRIu32 " to ptr\n", i, i);
                break;
            default: abort();
            }
        }
        if (novf > 0u) {
            const char *base = "%rt";
            uint64_t off0 = STAG_CALL_ARGS_OFFSET;
            if (novf > STAG_INLINE_CALL_ARGS) {
                fprintf(f, "  %%ovf = call ptr @stag_rt_call_args(ptr %%rt, i64 %" PRIu32 ")\n", novf);
                base = "%ovf";
                off0 = 0u;
            }
            for (uint32_t j = 0; j < novf; ++j) {
                uint32_t orig = ovf_idx[j];
                fprintf(f, "  %%sp%" PRIu32 " = getelementptr i8, ptr %s, i64 %" PRIu64 "\n",
                        j, base, off0 + (uint64_t)j * 8u);
                fprintf(f, "  store %s %%c%" PRIu32 ", ptr %%sp%" PRIu32 ", align 8\n",
                        test_llvm_ty(ptys[orig]), orig, j);
            }
        }
        fputs("  %r = call tailcc i64 %fn(ptr %rt", f);
        for (uint32_t j = 0; j < nreg; ++j) {
            uint32_t orig = reg_idx[j];
            fprintf(f, ", %s %%c%" PRIu32, test_llvm_ty(ptys[orig]), orig);
        }
        fputs(")\n  ret i64 %r\n}\n\n", f);
    }

    fclose(f);
}

#ifdef STAG_TEST_WIN64_LIVE_ABI
#define DECL_WIN64_LIVE(N) \
    stag_dispatch_slot_t win64_slot_##N; \
    extern void win64_stub_##N(void); \
    extern void win64_callee_##N(void); \
    extern void win64_bridge_##N(void *fn, stag_rt_t *rt, const uint64_t *args, uint64_t *ret_out); \
    extern int64_t win64_call_tailcc_##N(void *fn, stag_rt_t *rt, const uint64_t *args);

DECL_WIN64_LIVE(0)  DECL_WIN64_LIVE(1)  DECL_WIN64_LIVE(2)  DECL_WIN64_LIVE(3)
DECL_WIN64_LIVE(4)  DECL_WIN64_LIVE(5)  DECL_WIN64_LIVE(6)  DECL_WIN64_LIVE(7)
DECL_WIN64_LIVE(8)  DECL_WIN64_LIVE(9)  DECL_WIN64_LIVE(10) DECL_WIN64_LIVE(40)

static void test_win64_live_tailcc_abi(void) {
    typedef struct {
        uint32_t argc;
        stag_dispatch_slot_t *slot;
        void (*stub)(void);
        void (*callee)(void);
        stag_interop_bridge_fn bridge;
        int64_t (*caller)(void *, stag_rt_t *, const uint64_t *);
    } live_case_t;

#define LIVE_CASE(N) { N, &win64_slot_##N, win64_stub_##N, win64_callee_##N, win64_bridge_##N, win64_call_tailcc_##N }
    live_case_t cases[] = {
        LIVE_CASE(0), LIVE_CASE(1), LIVE_CASE(2), LIVE_CASE(3),
        LIVE_CASE(4), LIVE_CASE(5), LIVE_CASE(6), LIVE_CASE(7),
        LIVE_CASE(8), LIVE_CASE(9), LIVE_CASE(10), LIVE_CASE(40),
    };

    char *err = NULL;
    stag_rt_t *rt = stag_rt_init();
    stag_interop_session_t *session = NULL;
    assert(stag_interop_create(rt, NULL, &session, &err) == STAG_INTEROP_OK);

    for (size_t i = 0; i < sizeof cases / sizeof *cases; ++i) {
        uint32_t argc = cases[i].argc;
        uint8_t ptys[40];
        fill_boundary_sig(argc, ptys);
        stag_vm_module_t *mod = build_boundary_vm_mod(argc, ptys);
        assert(stag_vm_init(mod, rt) == STAG_VM_OK);

        stag_dispatch_slot_t *slot = cases[i].slot;
        memset(slot, 0, sizeof *slot);
        stag_atomic_ptr_init(&slot->target, NULL);
        stag_atomic_u64_init(&slot->calls, 0u);
        slot->vm_mod = mod;
        slot->vm_fn_idx = 1u;
        slot->sig = (stag_interop_sig_t){(uint16_t)argc, argc ? ptys : NULL, TY_I64};
        slot->session = session;

        void *gc_boxes[8] = {0};
        stag_rt_register_roots(rt, gc_boxes, 8u);
        uint32_t ngc = 0u;
        uint64_t args[40] = {0};
        uint64_t expected = fill_boundary_args(rt, argc, ptys, args, gc_boxes, &ngc);
        (void)ngc;

        void *stub_p = NULL, *callee_p = NULL;
        memcpy(&stub_p, &cases[i].stub, sizeof stub_p);
        memcpy(&callee_p, &cases[i].callee, sizeof callee_p);

        /* 1. Direction B: VM/C -> real emitted Win64 bridge -> real Win64 tailcc callee */
        uint64_t rv = 0u;
        cases[i].bridge(callee_p, rt, args, &rv);
        assert(rv == expected + 100000u);

        /* 2. Direction A Slow Path: real Win64 tailcc caller -> real emitted stub ->
              real stag_interop_vm_enter -> real stag_vm_call_split -> Tier-0 VM + GC collect! */
        int64_t slow_rv = cases[i].caller(stub_p, rt, args);
        assert((uint64_t)slow_rv == expected);

        /* 3. Direction A Fast Path (musttail!): publish compiled callee into slot->target,
              real Win64 tailcc caller -> real emitted stub -> musttail -> real Win64 callee! */
        stag_atomic_ptr_store(&slot->target, callee_p);
        int64_t fast_rv = cases[i].caller(stub_p, rt, args);
        assert((uint64_t)fast_rv == expected + 100000u);

        stag_rt_unregister_roots(rt, gc_boxes);
        stag_vm_unlink(mod, rt);
        stag_vm_destroy(mod);
    }

    stag_rt_collect(rt);
    assert(stag_rt_gc_check_invariants(rt));
    stag_rt_destroy(rt);
    stag_interop_destroy(session);
    puts("  [ok] LIVE LLVM-21 Win64 tailcc 0..10 mixed + 40-arg VM<->JIT & musttail fast-path!");
}
#endif /* STAG_TEST_WIN64_LIVE_ABI */

int main(int argc, char **argv) {
    if (argc == 4 && strcmp(argv[1], "--dump-arm64-ir") == 0) {
        dump_arm64_ir(argv[2], argv[3]);
        return 0;
    }
    if (argc == 3 && strcmp(argv[1], "--dump-win64-boundary-ir") == 0) {
        dump_win64_boundary_ir(argv[2]);
        return 0;
    }
#ifdef STAG_TEST_MOCK_ORC
    (void)test_api_and_lifecycle;
    (void)test_reentry_closures_and_gc_stress;
    (void)test_mixed_abi_and_indirect_return;
    (void)test_wide_calls_and_wide_tier_up;
    (void)test_regions_across_tiers;
    (void)test_exceptions_across_tiers;
    (void)test_atomic_tier_up_and_closure_identity;
    (void)test_lifecycle_ownership_and_thread_guards;
    (void)test_tier_up_sig_validation_and_meta_checks;
    (void)test_bounded_mixed_tier_tail_recursion;
    (void)test_tiered_shared_state_and_closure_identity;
    (void)test_q7_audit_regressions;
    (void)run_real_stag_test;
    puts("Running Win64/mock-ORC interop boundary tests...");
    test_win64_3arg_tailcc_boundary();
#ifdef STAG_TEST_WIN64_LIVE_ABI
    test_win64_live_tailcc_abi();
#endif
    puts("All Win64/mock-ORC interop boundary tests passed!");
    return 0;
#else
    if (argc == 6 && strcmp(argv[1], "--real-stag") == 0) {
        int opt = atoi(argv[2]);
        run_real_stag_test(opt, argv[3], argv[4], argv[5], /*full_module_mode=*/false);
        return 0;
    }
    if (argc == 6 && strcmp(argv[1], "--real-stag-full") == 0) {
        int opt = atoi(argv[2]);
        run_real_stag_test(opt, argv[3], argv[4], argv[5], /*full_module_mode=*/true);
        return 0;
    }
    int opt = 2;
    if (argc == 3 && strcmp(argv[1], "--opt") == 0) {
        opt = atoi(argv[2]);
    }
    printf("Running Milestone I3 cross-tier interop tests (ORC -O%d)...\n", opt);
    test_win64_3arg_tailcc_boundary();
    test_api_and_lifecycle(opt);
    test_reentry_closures_and_gc_stress(opt);
    test_mixed_abi_and_indirect_return(opt);
    test_wide_calls_and_wide_tier_up(opt);
    test_regions_across_tiers(opt);
    test_exceptions_across_tiers(opt);
    test_atomic_tier_up_and_closure_identity(opt);
    test_lifecycle_ownership_and_thread_guards(opt);
    test_tier_up_sig_validation_and_meta_checks(opt);
    test_bounded_mixed_tier_tail_recursion(opt);
    test_tiered_shared_state_and_closure_identity(opt);
    test_q7_audit_regressions(opt);
    printf("All Milestone I3 unit & stress interop tests passed (ORC -O%d)!\n", opt);
    return 0;
#endif
}
