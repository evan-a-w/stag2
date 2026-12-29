#ifndef _WIN32
#define _GNU_SOURCE
#endif
#include "stag_vm.h"
#include "stag_vm_format.h"
#include "stag_rt_internal.h"
#include "stag_sync.h"

#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

/* ============================================================================
 * Minimal bytecode emitter helpers for self-contained C unit tests
 * ============================================================================ */

typedef struct {
    uint8_t *data;
    size_t len;
    size_t cap;
} buf_t;

static void buf_grow(buf_t *b, size_t extra) {
    if (b->len + extra <= b->cap) return;
    size_t nc = b->cap ? b->cap * 2u : 256u;
    while (nc < b->len + extra) nc *= 2u;
    b->data = realloc(b->data, nc);
    assert(b->data != NULL);
    b->cap = nc;
}

static void put_u8(buf_t *b, uint8_t v) {
    buf_grow(b, 1);
    b->data[b->len++] = v;
}

static void put_u16(buf_t *b, uint16_t v) {
    put_u8(b, (uint8_t)(v & 0xffu));
    put_u8(b, (uint8_t)((v >> 8) & 0xffu));
}

static void put_u32(buf_t *b, uint32_t v) {
    put_u16(b, (uint16_t)(v & 0xffffu));
    put_u16(b, (uint16_t)((v >> 16) & 0xffffu));
}

static void put_u64(buf_t *b, uint64_t v) {
    put_u32(b, (uint32_t)(v & 0xffffffffu));
    put_u32(b, (uint32_t)((v >> 32) & 0xffffffffu));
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

static void put_header(buf_t *b, uint32_t entry_fn, uint8_t ret_kind, uint32_t n_tdescs) {
    put_bytes(b, VM_MAGIC, VM_MAGIC_LEN);
    put_u32(b, VM_VERSION);
    put_u32(b, entry_fn);
    put_u8(b, ret_kind);
    put_u8(b, 0u);
    put_u16(b, 0u);
    put_u32(b, n_tdescs);
}

#define NO_SHADOW VM_NO_SHADOW_DESC

static buf_t make_simple_ret42(void) {
    buf_t b = {0};
    put_header(&b, 0, 1, 0); /* 0 type descs */
    put_u32(&b, 0); /* 0 array descs */
    put_u32(&b, 0); /* 0 statics */
    put_u32(&b, 0); /* 0 globals */
    put_u32(&b, 0); /* 0 exns */
    put_u32(&b, 0); /* 0 externs */
    put_u32(&b, 1); /* 1 fn */
    put_u32(&b, 1); /* num_regs */
    put_u16(&b, 0); /* num_params */
    put_u8(&b, 3);  /* ret_ty = I32 */
    put_u8(&b, 0);  /* uses_caller_region */
    put_u32(&b, NO_SHADOW);
    put_u32(&b, 0); /* rooted */
    put_u32(&b, 0); /* stack_slots */
    put_u32(&b, 0); /* exn_slots */
    put_u32(&b, 0); /* consts */
    put_u32(&b, 0); /* arg_pool */
    put_u32(&b, 0); /* switches */
    put_u32(&b, 2); /* code_len */
    put_instr(&b, OP_CONST32, 4, 0, 0, 42, 0);
    put_instr(&b, OP_RET, 1, 0, 0, 0, 0);
    return b;
}

/* ============================================================================
 * 1. Strict Bytecode Validation Tests
 * ============================================================================ */

static void expect_load_fail(const uint8_t *data, size_t len, stag_vm_status_t expect_st) {
    stag_vm_module_t *mod = (stag_vm_module_t *)(uintptr_t)0xdeadbeef;
    char *err = NULL;
    stag_vm_status_t st = stag_vm_load(data, len, &mod, &err);
    assert(st == expect_st);
    assert(mod == NULL);
    assert(err != NULL && err[0] != '\0');
    free(err);
}

static void test_malformed_bytecode(void) {
    /* Invalid arguments */
    char *err = NULL;
    assert(stag_vm_load(NULL, 0, NULL, &err) == STAG_VM_ERR_INVALID_ARG);
    free(err);
    stag_vm_module_t *mod = NULL;
    assert(stag_vm_load(NULL, 16, &mod, &err) == STAG_VM_ERR_INVALID_ARG);
    free(err);

    /* Empty / wrong magic / wrong version */
    uint8_t dummy[32] = {0};
    expect_load_fail(dummy, 0, STAG_VM_ERR_FORMAT);
    expect_load_fail(dummy, 7, STAG_VM_ERR_FORMAT);
    memcpy(dummy, "STAGVM99", 8);
    expect_load_fail(dummy, 24, STAG_VM_ERR_FORMAT);

    /* Valid baseline + byte-by-byte truncation sweep */
    buf_t valid = make_simple_ret42();
    for (size_t cut = 0; cut < valid.len; ++cut) {
        expect_load_fail(valid.data, cut, STAG_VM_ERR_FORMAT);
    }

    /* Trailing garbage byte */
    buf_t trailing = {0};
    put_bytes(&trailing, valid.data, valid.len);
    put_u8(&trailing, 0x00);
    expect_load_fail(trailing.data, trailing.len, STAG_VM_ERR_FORMAT);
    free(trailing.data);

    /* Corrupt version */
    buf_t bad = {0};
    put_bytes(&bad, valid.data, valid.len);
    bad.data[8] = (uint8_t)(VM_VERSION + 1u);
    expect_load_fail(bad.data, bad.len, STAG_VM_ERR_FORMAT);

    /* Corrupt flags */
    memcpy(bad.data, valid.data, valid.len);
    bad.data[17] = 1;
    expect_load_fail(bad.data, bad.len, STAG_VM_ERR_FORMAT);

    /* Corrupt reserved */
    memcpy(bad.data, valid.data, valid.len);
    bad.data[18] = 1;
    expect_load_fail(bad.data, bad.len, STAG_VM_ERR_FORMAT);

    /* Corrupt entry_ret_kind */
    memcpy(bad.data, valid.data, valid.len);
    bad.data[16] = 2;
    expect_load_fail(bad.data, bad.len, STAG_VM_ERR_FORMAT);

    /* Corrupt opcode to invalid 99 */
    memcpy(bad.data, valid.data, valid.len);
    bad.data[valid.len - 32] = 99;
    expect_load_fail(bad.data, bad.len, STAG_VM_ERR_FORMAT);

    /* Corrupt dst register to out-of-bounds (1 when num_regs == 1) */
    memcpy(bad.data, valid.data, valid.len);
    bad.data[valid.len - 32 + 4] = 1;
    expect_load_fail(bad.data, bad.len, STAG_VM_ERR_FORMAT);

    /* Corrupt last instruction to non-terminator (OP_MOV) */
    memcpy(bad.data, valid.data, valid.len);
    bad.data[valid.len - 16] = OP_MOV;
    bad.data[valid.len - 16 + 1] = 0;
    expect_load_fail(bad.data, bad.len, STAG_VM_ERR_FORMAT);

    /* Crafted huge num_type_descs (0xffffffff) in small buffer -> instant format error, no OOM */
    memcpy(bad.data, valid.data, valid.len);
    bad.data[20] = 0xff; bad.data[21] = 0xff; bad.data[22] = 0xff; bad.data[23] = 0xff;
    expect_load_fail(bad.data, bad.len, STAG_VM_ERR_FORMAT);

    /* Invalid type descriptor bitmap (trailing high bit set) */
    buf_t bad_desc = {0};
    put_header(&bad_desc, 0, 1, 1);
    put_u64(&bad_desc, 2); /* size_words = 2 */
    put_u64(&bad_desc, 1); /* ptrdata_words = 1 */
    put_u32(&bad_desc, 1); /* 1 bitmap word */
    put_u64(&bad_desc, 3); /* bit 1 set even though ptrdata_words = 1! */
    put_u32(&bad_desc, 0); put_u32(&bad_desc, 0); put_u32(&bad_desc, 0);
    put_u32(&bad_desc, 0); put_u32(&bad_desc, 0); put_u32(&bad_desc, 1);
    put_u32(&bad_desc, 1); put_u16(&bad_desc, 0); put_u8(&bad_desc, 3); put_u8(&bad_desc, 0);
    put_u32(&bad_desc, NO_SHADOW); put_u32(&bad_desc, 0); put_u32(&bad_desc, 0);
    put_u32(&bad_desc, 0); put_u32(&bad_desc, 0); put_u32(&bad_desc, 0);
    put_u32(&bad_desc, 0); put_u32(&bad_desc, 2);
    put_instr(&bad_desc, OP_CONST32, 4, 0, 0, 42, 0);
    put_instr(&bad_desc, OP_RET, 1, 0, 0, 0, 0);
    expect_load_fail(bad_desc.data, bad_desc.len, STAG_VM_ERR_FORMAT);
    free(bad_desc.data);

    /* Invalid stack slot alignment (3, not power of two) */
    buf_t bad_slot = {0};
    put_header(&bad_slot, 0, 1, 1);
    put_u64(&bad_slot, 2); put_u64(&bad_slot, 0); put_u32(&bad_slot, 0);
    put_u32(&bad_slot, 0); put_u32(&bad_slot, 0); put_u32(&bad_slot, 0);
    put_u32(&bad_slot, 0); put_u32(&bad_slot, 0); put_u32(&bad_slot, 1);
    put_u32(&bad_slot, 1); put_u16(&bad_slot, 0); put_u8(&bad_slot, 3); put_u8(&bad_slot, 0);
    put_u32(&bad_slot, 0); /* shadow_desc_idx = 0 */
    put_u32(&bad_slot, 0); /* rooted */
    put_u32(&bad_slot, 1); put_u32(&bad_slot, 0); put_u32(&bad_slot, 3); /* bad align=3 */
    put_u32(&bad_slot, 0); put_u32(&bad_slot, 0); put_u32(&bad_slot, 0);
    put_u32(&bad_slot, 0); put_u32(&bad_slot, 2);
    put_instr(&bad_slot, OP_CONST32, 4, 0, 0, 42, 0);
    put_instr(&bad_slot, OP_RET, 1, 0, 0, 0, 0);
    expect_load_fail(bad_slot.data, bad_slot.len, STAG_VM_ERR_FORMAT);
    free(bad_slot.data);

    free(bad.data);
    free(valid.data);
    puts("  [ok] malformed bytecode validation");
}

/* ============================================================================
 * 2. Lifecycle & Double-Init Guard Tests
 * ============================================================================ */

static void test_lifecycle_and_double_init(void) {
    stag_vm_destroy(NULL);

    buf_t valid = make_simple_ret42();
    stag_vm_module_t *mod = NULL;
    char *err = NULL;
    assert(stag_vm_load(valid.data, valid.len, &mod, &err) == STAG_VM_OK);
    assert(err == NULL && mod != NULL);
    free(valid.data);

    /* Running before init must fail cleanly */
    int32_t rc = 0;
    assert(stag_vm_run_entry(mod, NULL, &rc) == STAG_VM_ERR_NOT_INIT);

    stag_rt_t *rt = stag_rt_init();
    assert(stag_vm_init(mod, rt) == STAG_VM_OK);
    assert(stag_vm_init(mod, rt) == STAG_VM_ERR_ALREADY_INIT);
    assert(stag_rt_gc_check_invariants(rt));

    assert(stag_vm_run_entry(mod, NULL, &rc) == STAG_VM_OK);
    assert(rc == 42);
    assert(stag_rt_gc_check_invariants(rt));

    stag_rt_destroy(rt);
    stag_vm_destroy(mod);
    puts("  [ok] lifecycle & double-init guard");
}

/* ============================================================================
 * 3. 200k+ Direct & Indirect Tail Recursion + GC Stress (O(1) C stack)
 * ============================================================================ */

static void test_tail_recursion_200k(void) {
    /* fn 0 (entry -> i32): calls fn 1(200000, 0, null_gc) and checks sum;
       fn 1 (direct tail rec): if n == 0 return acc; else allocate a GC pair every
         1000 steps (rooted in shadow frame!), then tail-call fn 2 via indirect Fn_addr!
       fn 2 (indirect tail rec): decrements n, adds n to acc, tail-calls fn 1 directly!
       Total tail calls = 400,000 across alternating direct & indirect tail calls! */
    buf_t b = {0};
    /* 1 type desc for shadow frame: 1 word, 1 ptr */
    put_header(&b, 0, 1, 1);
    put_u64(&b, 1); put_u64(&b, 1); put_u32(&b, 1); put_u64(&b, 1);
    put_u32(&b, 0); /* array descs */
    put_u32(&b, 0); /* statics */
    put_u32(&b, 0); /* globals */
    put_u32(&b, 0); /* exns */
    put_u32(&b, 0); /* externs */
    put_u32(&b, 3); /* 3 functions */

    /* fn 0: entry() -> i32
       r0 = 200000 (i64), r1 = 0 (i64), r2 = null (gc), r3 = call fn1(r0,r1,r2), r4 = trunc r3 -> i32 */
    put_u32(&b, 5); put_u16(&b, 0); put_u8(&b, 3); put_u8(&b, 0);
    put_u32(&b, NO_SHADOW); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 2); put_u64(&b, 200000); put_u64(&b, 0);
    put_u32(&b, 3); put_u32(&b, 0); put_u32(&b, 1); put_u32(&b, 2);
    put_u8(&b, TY_I64); put_u8(&b, TY_I64); put_u8(&b, TY_PTR_GC);
    put_u32(&b, 0); /* switches */
    put_u32(&b, 6); /* code_len */
    put_instr(&b, OP_CONST64, 0, 0, 0, 0, 0);
    put_instr(&b, OP_CONST64, 0, 0, 1, 1, 0);
    put_instr(&b, OP_CONST32, 8, 0, 2, 0, 0);
    put_instr(&b, OP_DIRECT_CALL, 1, 3, 3, 1, 0);
    put_instr(&b, OP_CAST, 0 /*Trunc*/, (8 << 8) | 4, 4, 3, 0);
    put_instr(&b, OP_RET, 1, 0, 0, 4, 0);

    /* fn 1(r0=n: i64, r1=acc: i64, r2=obj: gc) -> i64
       Shadow frame roots r2 at word 0.
       If n == 0 return acc;
       r4 = n & 1023; if r4 == 0: alloc 2-word ptr-only block, store r2 in word 0, r2 = new_block;
       r7 = fn_addr(2); tail_call_indirect r7(r0, r1, r2) */
    uint64_t hdr_pair = stag_header_ptr_only(2);
    put_u32(&b, 9); put_u16(&b, 3); put_u8(&b, 4); put_u8(&b, 0);
    put_u8(&b, 4); put_u8(&b, 4); put_u8(&b, 8);
    put_u32(&b, 0); /* shadow_desc_idx = 0 */
    put_u32(&b, 1); put_u32(&b, 2); put_u32(&b, 0); /* r2 -> shadow word 0 */
    put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 3); put_u64(&b, 0); put_u64(&b, 1023); put_u64(&b, hdr_pair);
    put_u32(&b, 3); put_u32(&b, 0); put_u32(&b, 1); put_u32(&b, 2);
    put_u8(&b, TY_I64); put_u8(&b, TY_I64); put_u8(&b, TY_PTR_GC);
    put_u32(&b, 0);
    put_u32(&b, 13);
    /* pc 0 */ put_instr(&b, OP_CONST64, 0, 0, 3, 0, 0);         /* r3 = 0 */
    /* pc 1 */ put_instr(&b, OP_ICMP, 0 /*Eq*/, 8, 4, 0, 3);     /* r4 = (n == 0) */
    /* pc 2 */ put_instr(&b, OP_BR, 0, 0, 4, 3, 4);              /* if eq -> pc 3 else pc 4 */
    /* pc 3 */ put_instr(&b, OP_RET, 1, 0, 0, 1, 0);             /* ret acc */
    /* pc 4 */ put_instr(&b, OP_CONST64, 0, 0, 5, 1, 0);         /* r5 = 1023 */
    /* pc 5 */ put_instr(&b, OP_BINOP, 7 /*And*/, 8, 6, 0, 5);   /* r6 = n & 1023 */
    /* pc 6 */ put_instr(&b, OP_ICMP, 0 /*Eq*/, 8, 4, 6, 3);     /* r4 = (r6 == 0) */
    /* pc 7 */ put_instr(&b, OP_BR, 0, 0, 4, 8, 11);             /* if alloc -> pc 8 else pc 11 */
    /* pc 8 */ put_instr(&b, OP_CONST64, 0, 0, 7, 2, 0);         /* r7 = hdr_pair */
    /* pc 9 */ put_instr(&b, OP_GC_ALLOC, 0, 0, 8, 7, 0);        /* r8 = alloc */
    /* pc 10*/ put_instr(&b, OP_MOV, 0, 0, 2, 8, 0);             /* r2 = r8 (updates shadow!) */
    /* pc 11*/ put_instr(&b, OP_FN_ADDR, 0, 0, 7, 2, 0);         /* r7 = fn 2 */
    /* pc 12*/ put_instr(&b, OP_TAIL_CALL_INDIRECT, 0, 3, 0, 7, 0);

    /* fn 2(r0=n: i64, r1=acc: i64, r2=obj: gc) -> i64
       n' = n - 1, acc' = acc + n, tail_call_direct fn 1(n', acc', obj) */
    put_u32(&b, 6); put_u16(&b, 3); put_u8(&b, 4); put_u8(&b, 0);
    put_u8(&b, 4); put_u8(&b, 4); put_u8(&b, 8);
    put_u32(&b, 0);
    put_u32(&b, 1); put_u32(&b, 2); put_u32(&b, 0);
    put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 1); put_u64(&b, 1);
    put_u32(&b, 3); put_u32(&b, 4); put_u32(&b, 5); put_u32(&b, 2);
    put_u8(&b, TY_I64); put_u8(&b, TY_I64); put_u8(&b, TY_PTR_GC);
    put_u32(&b, 0);
    put_u32(&b, 4);
    put_instr(&b, OP_CONST64, 0, 0, 3, 0, 0);                    /* r3 = 1 */
    put_instr(&b, OP_BINOP, 1 /*Sub*/, 8, 4, 0, 3);              /* r4 = n - 1 */
    put_instr(&b, OP_BINOP, 0 /*Add*/, 8, 5, 1, 0);              /* r5 = acc + n */
    put_instr(&b, OP_TAIL_CALL_DIRECT, 0, 3, 0, 1, 0);

    stag_vm_module_t *mod = NULL;
    char *err = NULL;
    assert(stag_vm_load(b.data, b.len, &mod, &err) == STAG_VM_OK);
    free(b.data);

    stag_rt_t *rt = stag_rt_init();
    assert(stag_vm_init(mod, rt) == STAG_VM_OK);
    int32_t rc = 0;
    assert(stag_vm_run_entry(mod, NULL, &rc) == STAG_VM_OK);
    /* sum(1..200000) = 200000 * 200001 / 2 = 20000100000 */
    int32_t expected = (int32_t)(UINT64_C(20000100000) & UINT64_C(0xffffffff));
    assert(rc == expected);
    assert(rt->shadow.frame == NULL);
    assert(stag_rt_region_current(rt) == 0);
    assert(stag_rt_gc_check_invariants(rt));

    stag_rt_destroy(rt);
    stag_vm_destroy(mod);
    puts("  [ok] 200k+ direct & indirect tail recursion (400k tail calls)");
}

/* ============================================================================
 * 4. Fuel Exhaustion Clean Unwind (deep calls + regions + exn handlers + shadow)
 * ============================================================================ */

static void test_fuel_exhaustion_unwind(void) {
    /* fn 0 (entry -> i32): pushes exn slot 0, enters region, calls fn 1(200) -> exits region, pops exn
       fn 1(n: i64) -> i64: enters region, allocates in region + GC, pushes exn slot 0,
         recursively calls fn 1(n - 1) if n > 0, then pops exn, exits region, returns n. */
    buf_t b = {0};
    put_header(&b, 0, 1, 1);
    put_u64(&b, 1); put_u64(&b, 1); put_u32(&b, 1); put_u64(&b, 1); /* shadow desc: 1 ptr */
    put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 2); /* 2 functions */

    /* fn 0: entry() -> i32 */
    put_u32(&b, 6); put_u16(&b, 0); put_u8(&b, 3); put_u8(&b, 0);
    put_u32(&b, 0); /* shadow frame */
    put_u32(&b, 0); /* rooted */
    put_u32(&b, 0); /* stack_slots */
    put_u32(&b, 1); /* 1 exn slot */
    put_u32(&b, 1); put_u64(&b, 50); /* depth = 50 */
    put_u32(&b, 1); put_u32(&b, 2); put_u8(&b, TY_I64);
    put_u32(&b, 0);
    put_u32(&b, 11);
    /* 0 */ put_instr(&b, OP_REGION_ENTER, 0, 0, 0, 0, 0);
    /* 1 */ put_instr(&b, OP_EXN_PUSH, 0, 0, 0, 0, 0);
    /* 2 */ put_instr(&b, OP_EXN_SETJMP, 0, 0, 1, 0, 0);
    /* 3 */ put_instr(&b, OP_BR, 0, 0, 1, 9, 4);
    /* 4 */ put_instr(&b, OP_CONST64, 0, 0, 2, 0, 0);
    /* 5 */ put_instr(&b, OP_DIRECT_CALL, 1, 1, 3, 1, 0);
    /* 6 */ put_instr(&b, OP_EXN_POP, 0, 0, 0, 0, 0);
    /* 7 */ put_instr(&b, OP_REGION_EXIT, 0, 0, 0, 0, 0);
    /* 8 */ put_instr(&b, OP_CAST, 0, (8 << 8) | 4, 4, 3, 0);
    /* 9 */ put_instr(&b, OP_CONST32, 4, 0, 5, 77, 0);
    /* 10*/ put_instr(&b, OP_RET, 1, 0, 0, 5, 0);

    /* fn 1(r0=n: i64) -> i64 */
    uint64_t hdr_bytes = stag_header_bytes(32);
    put_u32(&b, 10); put_u16(&b, 1); put_u8(&b, 4); put_u8(&b, 0);
    put_u8(&b, 4);
    put_u32(&b, 0); /* shadow frame */
    put_u32(&b, 1); put_u32(&b, 3); put_u32(&b, 0); /* r3 rooted */
    put_u32(&b, 0);
    put_u32(&b, 1); /* 1 exn slot */
    put_u32(&b, 3); put_u64(&b, 0); put_u64(&b, 1); put_u64(&b, hdr_bytes);
    put_u32(&b, 1); put_u32(&b, 7); put_u8(&b, TY_I64);
    put_u32(&b, 0);
    put_u32(&b, 18);
    /* 0  */ put_instr(&b, OP_REGION_ENTER, 0, 0, 1, 0, 0);
    /* 1  */ put_instr(&b, OP_CONST64, 0, 0, 2, 2, 0);         /* hdr_bytes */
    /* 2  */ put_instr(&b, OP_REGION_ALLOC, 0, 0, 3, 1, 2);    /* region alloc -> rooted r3 */
    /* 3  */ put_instr(&b, OP_GC_ALLOC, 0, 0, 4, 2, 0);        /* gc alloc */
    /* 4  */ put_instr(&b, OP_EXN_PUSH, 0, 0, 0, 0, 0);
    /* 5  */ put_instr(&b, OP_EXN_SETJMP, 0, 0, 5, 0, 0);
    /* 6  */ put_instr(&b, OP_BR, 0, 0, 5, 16, 7);
    /* 7  */ put_instr(&b, OP_CONST64, 0, 0, 6, 0, 0);         /* 0 */
    /* 8  */ put_instr(&b, OP_ICMP, 0 /*Eq*/, 8, 8, 0, 6);
    /* 9  */ put_instr(&b, OP_BR, 0, 0, 8, 13, 10);
    /* 10 */ put_instr(&b, OP_CONST64, 0, 0, 6, 1, 0);         /* 1 */
    /* 11 */ put_instr(&b, OP_BINOP, 1 /*Sub*/, 8, 7, 0, 6);   /* n - 1 */
    /* 12 */ put_instr(&b, OP_DIRECT_CALL, 1, 1, 9, 1, 0);
    /* 13 */ put_instr(&b, OP_EXN_POP, 0, 0, 0, 0, 0);
    /* 14 */ put_instr(&b, OP_REGION_EXIT, 0, 0, 0, 1, 0);
    /* 15 */ put_instr(&b, OP_RET, 1, 0, 0, 0, 0);
    /* 16 */ put_instr(&b, OP_REGION_EXIT, 0, 0, 0, 1, 0);
    /* 17 */ put_instr(&b, OP_RET, 1, 0, 0, 0, 0);

    stag_vm_module_t *mod = NULL;
    char *err = NULL;
    assert(stag_vm_load(b.data, b.len, &mod, &err) == STAG_VM_OK);
    free(b.data);

    stag_rt_t *rt = stag_rt_init();
    assert(stag_vm_init(mod, rt) == STAG_VM_OK);

    const uint64_t budgets[] = {0, 1, 2, 5, 10, 25, 60, 120};
    for (size_t i = 0; i < sizeof budgets / sizeof *budgets; ++i) {
        uint64_t fuel = budgets[i];
        int32_t rc = -1;
        stag_vm_status_t st = stag_vm_run_entry(mod, &fuel, &rc);
        assert(st == STAG_VM_OUT_OF_FUEL);
        assert(fuel == 0);
        /* Verify 100% clean runtime state after unwind! */
        assert(rt->shadow.frame == NULL);
        assert(rt->depth == 0);
        assert(rt->handler == NULL);
        assert(stag_rt_region_current(rt) == 0);
        stag_rt_collect(rt);
        assert(stag_rt_gc_check_invariants(rt));
    }

    /* Running afterwards with sufficient fuel succeeds cleanly on the same rt! */
    uint64_t plenty = 10000;
    int32_t rc = 0;
    assert(stag_vm_run_entry(mod, &plenty, &rc) == STAG_VM_OK);
    assert(rc == 77 && plenty > 0);
    assert(rt->shadow.frame == NULL && rt->depth == 0 && rt->handler == NULL);
    stag_rt_collect(rt);
    assert(stag_rt_gc_check_invariants(rt));

    stag_rt_destroy(rt);
    stag_vm_destroy(mod);
    puts("  [ok] fuel exhaustion clean unwind (shadow + regions + exns)");
}

/* ============================================================================
 * 5. Nested Exceptions in Same Function + Stack Slot Alignment > 8
 * ============================================================================ */

static void test_nested_exn_and_aligned_slots(void) {
    /* fn 0:
       - checks Stack_slot_addr alignment (align = 16 and align = 32)
       - pushes exn slot 0 (outer), enters region R0
       - pushes exn slot 1 (inner), enters region R1
       - allocates exception block with user exn tag 0 ("Test.Inner") and raises
       - inner catches it, takes pending exn, checks tag, re-raises it
       - outer catches it, takes pending exn, checks tag, returns 99! */
    buf_t b = {0};
    /* Shadow desc: 10 words, word 0 = rooted exn reg, words 1..3 = align-16 slot (1 pad + 2 words),
       words 4..9 = align-32 slot (3 pad + 2 words). ptrdata_words = 1, bitmap = 1 */
    put_header(&b, 0, 1, 1);
    put_u64(&b, 10); put_u64(&b, 1); put_u32(&b, 1); put_u64(&b, 1);
    put_u32(&b, 0); /* array descs */
    put_u32(&b, 0); /* statics */
    put_u32(&b, 0); /* globals */
    put_u32(&b, 1); /* 1 user exn */
    put_u32(&b, 10); put_bytes(&b, "Test.Inner", 10);
    put_u32(&b, 0); /* externs */
    put_u32(&b, 1); /* 1 fn */

    uint64_t hdr_exn = stag_header_inline(1, 0);
    put_u32(&b, 16); put_u16(&b, 0); put_u8(&b, 3); put_u8(&b, 0);
    put_u32(&b, 0); /* shadow_desc_idx */
    put_u32(&b, 1); put_u32(&b, 7); put_u32(&b, 0); /* r7 rooted at word 0 */
    put_u32(&b, 2);
    put_u32(&b, 1); put_u32(&b, 16); /* slot 0: align 16 */
    put_u32(&b, 4); put_u32(&b, 32); /* slot 1: align 32 */
    put_u32(&b, 2); /* 2 exn slots */
    put_u32(&b, 4); put_u64(&b, 15); put_u64(&b, 31); put_u64(&b, 0); put_u64(&b, hdr_exn);
    put_u32(&b, 0); /* arg_pool */
    put_u32(&b, 0); /* switches */
    put_u32(&b, 32); /* code_len */
    /* Check slot 0 align 16 and slot 1 align 32 */
    /* 0  */ put_instr(&b, OP_STACK_SLOT_ADDR, 0, 0, 0, 0, 0);
    /* 1  */ put_instr(&b, OP_CAST, 10 /*Ptr_to_int*/, (8<<8)|8, 1, 0, 0);
    /* 2  */ put_instr(&b, OP_CONST64, 0, 0, 2, 0, 0);           /* 15 */
    /* 3  */ put_instr(&b, OP_BINOP, 7 /*And*/, 8, 3, 1, 2);
    /* 4  */ put_instr(&b, OP_CONST64, 0, 0, 4, 2, 0);           /* 0 */
    /* 5  */ put_instr(&b, OP_ICMP, 0 /*Eq*/, 8, 5, 3, 4);
    /* 6  */ put_instr(&b, OP_BR, 0, 0, 5, 7, 31);
    /* 7  */ put_instr(&b, OP_STACK_SLOT_ADDR, 0, 0, 0, 1, 0);
    /* 8  */ put_instr(&b, OP_CAST, 10, (8<<8)|8, 1, 0, 0);
    /* 9  */ put_instr(&b, OP_CONST64, 0, 0, 2, 1, 0);           /* 31 */
    /* 10 */ put_instr(&b, OP_BINOP, 7 /*And*/, 8, 3, 1, 2);
    /* 11 */ put_instr(&b, OP_ICMP, 0 /*Eq*/, 8, 5, 3, 4);
    /* 12 */ put_instr(&b, OP_BR, 0, 0, 5, 13, 31);
    /* Outer try (slot 0) */
    /* 13 */ put_instr(&b, OP_EXN_PUSH, 0, 0, 0, 0, 0);
    /* 14 */ put_instr(&b, OP_EXN_SETJMP, 0, 0, 6, 0, 0);
    /* 15 */ put_instr(&b, OP_BR, 0, 0, 6, 26, 16);              /* caught outer -> 26 */
    /* 16 */ put_instr(&b, OP_REGION_ENTER, 0, 0, 8, 0, 0);
    /* Inner try (slot 1) */
    /* 17 */ put_instr(&b, OP_EXN_PUSH, 0, 0, 0, 1, 0);
    /* 18 */ put_instr(&b, OP_EXN_SETJMP, 0, 0, 9, 1, 0);
    /* 19 */ put_instr(&b, OP_BR, 0, 0, 9, 24, 20);              /* caught inner -> 24 */
    /* 20 */ put_instr(&b, OP_REGION_ENTER, 0, 0, 10, 0, 0);
    /* 21 */ put_instr(&b, OP_CONST64, 0, 0, 11, 3, 0);          /* hdr_exn */
    /* 22 */ put_instr(&b, OP_GC_ALLOC, 0, 0, 7, 11, 0);
    /* 23 */ put_instr(&b, OP_RAISE, 0, 0, 0, 7, 0);             /* raise to inner! */
    /* Inner catch: take exn and re-raise to outer! */
    /* 24 */ put_instr(&b, OP_TAKE_PENDING_EXN, 0, 0, 7, 0, 0);
    /* 25 */ put_instr(&b, OP_RAISE, 0, 0, 0, 7, 0);             /* raise to outer! */
    /* Outer catch: take exn, return 99 */
    /* 26 */ put_instr(&b, OP_TAKE_PENDING_EXN, 0, 0, 7, 0, 0);
    /* 27 */ put_instr(&b, OP_EXN_TAG, 0, 0, 12, 0, 0);
    /* 28 */ put_instr(&b, OP_STORE, 8, 0, 12, 7, 0);
    /* 29 */ put_instr(&b, OP_CONST32, 4, 0, 13, 99, 0);
    /* 30 */ put_instr(&b, OP_RET, 1, 0, 0, 13, 0);
    /* 31 */ put_instr(&b, OP_UNREACHABLE, 0, 0, 0, 0, 0);

    stag_vm_module_t *mod = NULL;
    char *err = NULL;
    assert(stag_vm_load(b.data, b.len, &mod, &err) == STAG_VM_OK);
    free(b.data);

    stag_rt_t *rt = stag_rt_init();
    assert(stag_vm_init(mod, rt) == STAG_VM_OK);
    int32_t rc = 0;
    assert(stag_vm_run_entry(mod, NULL, &rc) == STAG_VM_OK);
    assert(rc == 99);
    assert(rt->shadow.frame == NULL && rt->depth == 0 && rt->handler == NULL);
    stag_rt_collect(rt);
    assert(stag_rt_gc_check_invariants(rt));

    stag_rt_destroy(rt);
    stag_vm_destroy(mod);
    puts("  [ok] nested exceptions & >8-byte aligned stack slots");
}

/* ============================================================================
 * 6. Multi-Module VM-to-VM Closures, Extern C FFI, & Milestone I3 Hooks
 * ============================================================================ */

static stag_str_t host_make_greeting(uint8_t flag, int8_t s8, double d) {
    char tmp[64];
    snprintf(tmp, sizeof tmp, "%u:%d:%.1f", (unsigned)flag, (int)s8, d);
    return stag_str_new((const uint8_t *)tmp, strlen(tmp));
}

static int64_t g_checkpoint_seen = 0;
static void test_checkpoint_cb(void *ctx, int64_t id) {
    int *count = ctx;
    ++(*count);
    g_checkpoint_seen = id;
}

static stag_vm_status_t test_native_hook(void *ctx, stag_rt_t *rt, void *callee,
                                         uint32_t argc, const uint64_t *args,
                                         const uint8_t *arg_tys, uint8_t ret_ty,
                                         uint64_t *ret_out) {
    (void)rt;
    assert(callee == ctx);
    assert(argc == 1 && arg_tys && arg_tys[0] == TY_I64 && ret_ty == TY_I64);
    *ret_out = args[0] + 1000u;
    return STAG_VM_OK;
}

static void test_multimodule_ffi_and_hooks(bool tail_first) {
    /* Module A: exports static closure for fn 1(env: gc, x: i64) -> x + 100;
       entry returns pointer to fn 1 via stag_vm_call.
       Also tests Extern_c_call to host_make_greeting, malloc, free, Checkpoint,
       and native_call_hook! */
    buf_t ba = {0};
    put_header(&ba, 0, 1, 1);
    put_u64(&ba, 1); put_u64(&ba, 1); put_u32(&ba, 1); put_u64(&ba, 1);
    put_u32(&ba, 0); /* array descs */
    put_u32(&ba, 2); /* 2 statics: Bytes("1:-7:2.5"), Closure(1) */
    put_u8(&ba, 0); put_u32(&ba, 8); put_bytes(&ba, "1:-7:2.5", 8);
    put_u8(&ba, 1); put_u32(&ba, 1);
    put_u32(&ba, 1); /* 1 global: 16 bytes, 1 ptr at word 0 */
    put_u32(&ba, 16); put_u32(&ba, 1); put_u32(&ba, 0);
    put_u32(&ba, 1); put_u32(&ba, 5); put_bytes(&ba, "Mod.A", 5);
    /* 3 externs: host_make_greeting(Bool, Signed I8, F64) -> Ptr Gc; malloc; free */
    put_u32(&ba, 3);
    put_u32(&ba, 18); put_bytes(&ba, "host_make_greeting", 18);
    put_u8(&ba, 3); put_u8(&ba, 12 /*Ptr Gc*/); put_u8(&ba, 0 /*flags*/);
    put_u8(&ba, 13 /*Bool*/); put_u8(&ba, 2 /*Signed I8*/); put_u8(&ba, 10 /*F64*/);
    put_u32(&ba, 6); put_bytes(&ba, "malloc", 6);
    put_u8(&ba, 1); put_u8(&ba, 11); put_u8(&ba, 0 /*flags*/); put_u8(&ba, 8);
    put_u32(&ba, 4); put_bytes(&ba, "free", 4);
    put_u8(&ba, 1); put_u8(&ba, 0); put_u8(&ba, 0 /*flags*/); put_u8(&ba, 11);

    put_u32(&ba, 3); /* 3 functions */

    /* fn 0 (entry -> i32): exercises extern C + GC rooting + malloc/free + checkpoint + global */
    double d25 = 2.5;
    uint64_t d25_bits = 0;
    memcpy(&d25_bits, &d25, 8);
    put_u32(&ba, 12); put_u16(&ba, 0); put_u8(&ba, 3); put_u8(&ba, 0);
    put_u32(&ba, 0); /* shadow */
    put_u32(&ba, 1); put_u32(&ba, 3); put_u32(&ba, 0); /* r3 rooted */
    put_u32(&ba, 0); put_u32(&ba, 0);
    put_u32(&ba, 3); put_u64(&ba, d25_bits); put_u64(&ba, 64); put_u64(&ba, 12345);
    /* arg_pool: [0,1,2] for greeting; [3,4] for string_equal; [6] for malloc; [7] for free */
    put_u32(&ba, 7);
    put_u32(&ba, 0); put_u32(&ba, 1); put_u32(&ba, 2);
    put_u32(&ba, 3); put_u32(&ba, 4);
    put_u32(&ba, 6); put_u32(&ba, 7);
    put_u8(&ba, TY_I8); put_u8(&ba, TY_I8); put_u8(&ba, TY_F64);
    put_u8(&ba, TY_PTR_GC); put_u8(&ba, TY_PTR_GC);
    put_u8(&ba, TY_I64); put_u8(&ba, TY_PTR_RAW);
    put_u32(&ba, 0);
    put_u32(&ba, 15);
    /* 0  */ put_instr(&ba, OP_CONST32, 1, 0, 0, 5, 0);              /* Bool arg = 5 -> normalized 1 */
    /* 1  */ put_instr(&ba, OP_CONST32, 1, 0, 1, (uint32_t)(uint8_t)(int8_t)-7, 0);
    /* 2  */ put_instr(&ba, OP_CONST64, 0, 0, 2, 0, 0);              /* 2.5 */
    /* 3  */ put_instr(&ba, OP_EXTERN_C_CALL, 1, 3, 3, 0, 0);        /* r3 = greeting */
    /* 4  */ put_instr(&ba, OP_GLOBAL_ADDR, 0, 0, 8, 0, 0);
    /* 5  */ put_instr(&ba, OP_STORE, 8, 0, 3, 8, 0);                /* store greeting in global root */
    /* 6  */ put_instr(&ba, OP_RUNTIME_CALL, 2 /*Collect*/, 0, 0, 0, 0);
    /* 7  */ put_instr(&ba, OP_STATIC_ADDR, 0, 0, 4, 0, 0);          /* "1:-7:2.5" */
    /* 8  */ put_instr(&ba, OP_RUNTIME_CALL, 19 /*String_equal*/, (1<<8)|2, 5, 3, 0);
    /* 9  */ put_instr(&ba, OP_CONST64, 0, 0, 6, 1, 0);              /* 64 */
    /* 10 */ put_instr(&ba, OP_EXTERN_C_CALL, 1, 1, 7, 1, 5);        /* malloc(64) */
    /* 11 */ put_instr(&ba, OP_EXTERN_C_CALL, 0, 1, 0, 2, 6);        /* free(r7) */
    /* 12 */ put_instr(&ba, OP_CONST64, 0, 0, 9, 2, 0);              /* 12345 */
    /* 13 */ put_instr(&ba, OP_CHECKPOINT, 0, 0, 0, 9, 0);
    /* 14 */ put_instr(&ba, OP_RET, 1, 0, 0, 5, 0);                  /* returns 1 if equal */

    /* fn 1 (env: gc, x: i64) -> i64: returns x + 100 */
    put_u32(&ba, 4); put_u16(&ba, 2); put_u8(&ba, 4); put_u8(&ba, 0);
    put_u8(&ba, 8); put_u8(&ba, 4);
    put_u32(&ba, NO_SHADOW); put_u32(&ba, 0); put_u32(&ba, 0); put_u32(&ba, 0);
    put_u32(&ba, 1); put_u64(&ba, 100);
    put_u32(&ba, 0); put_u32(&ba, 0);
    put_u32(&ba, 3);
    put_instr(&ba, OP_CONST64, 0, 0, 2, 0, 0);
    put_instr(&ba, OP_BINOP, 0 /*Add*/, 8, 3, 1, 2);
    put_instr(&ba, OP_RET, 1, 0, 0, 3, 0);

    /* fn 2 (callee: raw, x: i64) -> i64: tail-calls callee(x) indirectly (for native hook test) */
    put_u32(&ba, 2); put_u16(&ba, 2); put_u8(&ba, 4); put_u8(&ba, 0);
    put_u8(&ba, 7); put_u8(&ba, 4);
    put_u32(&ba, NO_SHADOW); put_u32(&ba, 0); put_u32(&ba, 0); put_u32(&ba, 0);
    put_u32(&ba, 0);
    put_u32(&ba, 1); put_u32(&ba, 1); put_u8(&ba, TY_I64);
    put_u32(&ba, 0);
    put_u32(&ba, 1);
    put_instr(&ba, OP_TAIL_CALL_INDIRECT, 0, 1, 0, 0, 0);

    /* Module B: calls a cross-module closure code pointer passed in as arg0 via Indirect_call */
    buf_t bb = {0};
    put_header(&bb, 0, 0, 0);
    put_u32(&bb, 0); put_u32(&bb, 0); put_u32(&bb, 0);
    put_u32(&bb, 1); put_u32(&bb, 5); put_bytes(&bb, "Mod.B", 5);
    put_u32(&bb, 0);
    put_u32(&bb, 2);
    /* fn 0: entry() -> void */
    put_u32(&bb, 0); put_u16(&bb, 0); put_u8(&bb, 0); put_u8(&bb, 0);
    put_u32(&bb, NO_SHADOW); put_u32(&bb, 0); put_u32(&bb, 0); put_u32(&bb, 0);
    put_u32(&bb, 0); put_u32(&bb, 0); put_u32(&bb, 0);
    put_u32(&bb, 1); put_instr(&bb, OP_RET, 0, 0, 0, 0, 0);
    /* fn 1 (code_ptr: raw, env: gc, x: i64) -> i64: indirect_call code_ptr(env, x) */
    put_u32(&bb, 4); put_u16(&bb, 3); put_u8(&bb, 4); put_u8(&bb, 0);
    put_u8(&bb, 7); put_u8(&bb, 8); put_u8(&bb, 4);
    put_u32(&bb, NO_SHADOW); put_u32(&bb, 0); put_u32(&bb, 0); put_u32(&bb, 0);
    put_u32(&bb, 0);
    put_u32(&bb, 2); put_u32(&bb, 1); put_u32(&bb, 2);
    put_u8(&bb, TY_PTR_GC); put_u8(&bb, TY_I64);
    put_u32(&bb, 0);
    put_u32(&bb, 2);
    put_instr(&bb, OP_INDIRECT_CALL, VM_INDIRECT_HAS_DST_BIT | TY_I64, 2, 3, 0, 0);
    put_instr(&bb, OP_RET, 1, 0, 0, 3, 0);

    stag_vm_module_t *mod_a = NULL, *mod_b = NULL;
    char *err = NULL;
    assert(stag_vm_load(ba.data, ba.len, &mod_a, &err) == STAG_VM_OK);
    assert(stag_vm_load(bb.data, bb.len, &mod_b, &err) == STAG_VM_OK);
    stag_vm_module_t *successor = NULL, *middle = NULL, *caller = NULL;
    assert(stag_vm_load(ba.data, ba.len, &successor, &err) == STAG_VM_OK);
    assert(stag_vm_load(ba.data, ba.len, &middle, &err) == STAG_VM_OK);
    assert(stag_vm_load(bb.data, bb.len, &caller, &err) == STAG_VM_OK);
    free(ba.data);
    free(bb.data);

    void *greeting_ptr = NULL;
    stag_str_t (*greeting_fn)(uint8_t, int8_t, double) = host_make_greeting;
    memcpy(&greeting_ptr, &greeting_fn, sizeof greeting_ptr);
    assert(stag_vm_register_extern(mod_a, "host_make_greeting", greeting_ptr) == STAG_VM_OK);

    int cp_count = 0;
    stag_vm_set_checkpoint_hook(mod_a, test_checkpoint_cb, &cp_count);
    int fake_native_stub = 0;
    stag_vm_set_native_call_hook(mod_a, test_native_hook, &fake_native_stub);

    /* Test I3 code pointer override on mod_a fn 1 before init! */
    int custom_stub_slot = 0;
    assert(stag_vm_fn_count(mod_a) == 3);
    assert(stag_vm_set_fn_code_ptr(mod_a, 1, &custom_stub_slot) == STAG_VM_OK);
    assert(stag_vm_fn_code_ptr(mod_a, 1) == &custom_stub_slot);

    stag_rt_t *rt = stag_rt_init();
    assert(stag_vm_init(mod_a, rt) == STAG_VM_OK);
    assert(stag_vm_init(mod_b, rt) == STAG_VM_OK);

    int32_t eq_ok = 0;
    assert(stag_vm_run_entry(mod_a, NULL, &eq_ok) == STAG_VM_OK);
    assert(eq_ok == 1);
    assert(cp_count == 1 && g_checkpoint_seen == 12345);

    /* Cross-module indirect call from mod_b to mod_a's fn 1 via custom_stub_slot! */
    uint64_t cross_args[3] = {(uintptr_t)&custom_stub_slot, 0, 23};
    uint64_t cross_ret = 0;
    assert(stag_vm_call(mod_b, 1, 3, cross_args, NULL, &cross_ret) == STAG_VM_OK);
    assert(cross_ret == 123);

    /* Native tail-call hook test (for Milestone I3 interop) */
    uint64_t hook_args[2] = {(uintptr_t)&fake_native_stub, 55};
    uint64_t hook_ret = 0;
    assert(stag_vm_call(mod_a, 2, 2, hook_args, NULL, &hook_ret) == STAG_VM_OK);
    assert(hook_ret == 1055);

    stag_rt_collect(rt);
    assert(stag_rt_gc_check_invariants(rt));

    assert(rt->vm_modules == mod_b);
    stag_rt_destroy(rt);
    /* Delayed disposal of A's rooted global must never unregister from
       a successor runtime, even when the allocator reuses the address. */
    stag_rt_t *next_rt = stag_rt_init();
    void *next_root = NULL;
    stag_rt_register_roots(next_rt, &next_root, 1);
    roots *sentinel = next_rt->globals;
    assert(!next_rt->vm_modules);
    assert(stag_vm_register_extern(successor, "host_make_greeting", greeting_ptr) == STAG_VM_OK);
    assert(stag_vm_set_fn_code_ptr(successor, 1, &custom_stub_slot) == STAG_VM_OK);
    assert(stag_vm_init(successor, next_rt) == STAG_VM_OK);
    roots *owned = next_rt->globals;
    assert(owned->base == stag_vm_global_ptr(successor, 0) && owned->next == sentinel);
    stag_vm_destroy(mod_a);
    stag_vm_destroy(mod_b);
    assert(next_rt->vm_modules == successor && next_rt->globals == owned);
    stag_rt_collect(next_rt);
    assert(stag_rt_gc_check_invariants(next_rt));
    /* The caller at the head must still reach the tail after unlinking
       a rooted module from the middle of the runtime's registry, while
       rt->constants and descriptors stay valid for GC invariant checks
       until stag_rt_destroy(next_rt) precedes stag_vm_destroy. */
    assert(stag_vm_register_extern(middle, "host_make_greeting", greeting_ptr) == STAG_VM_OK);
    assert(stag_vm_init(middle, next_rt) == STAG_VM_OK);
    assert(stag_vm_init(caller, next_rt) == STAG_VM_OK);
    assert(next_rt->globals->base == stag_vm_global_ptr(middle, 0));
    assert(next_rt->globals->next == owned);
    stag_vm_unlink(middle, next_rt);
    stag_vm_unlink(middle, next_rt); /* idempotent */
    assert(stag_vm_init(middle, next_rt) == STAG_VM_ERR_ALREADY_INIT);
    assert(stag_vm_call(middle, 0, 0, NULL, NULL, &cross_ret) == STAG_VM_ERR_NOT_INIT);
    assert(next_rt->vm_modules == caller && next_rt->globals == owned);
    stag_rt_collect(next_rt);
    assert(stag_rt_gc_check_invariants(next_rt));
    cross_ret = 0;
    assert(stag_vm_call(caller, 1, 3, cross_args, NULL, &cross_ret) == STAG_VM_OK);
    assert(cross_ret == 123);
    if (tail_first) {
        stag_vm_unlink(successor, next_rt);
        assert(next_rt->vm_modules == caller && next_rt->globals == sentinel);
        stag_rt_collect(next_rt);
        assert(stag_rt_gc_check_invariants(next_rt));
        stag_vm_unlink(caller, next_rt);
    } else {
        stag_vm_unlink(caller, next_rt);
        assert(next_rt->vm_modules == successor && next_rt->globals == owned);
        stag_rt_collect(next_rt);
        assert(stag_rt_gc_check_invariants(next_rt));
        stag_vm_unlink(successor, next_rt);
    }
    assert(!next_rt->vm_modules && next_rt->globals == sentinel);
    stag_rt_collect(next_rt);
    assert(stag_rt_gc_check_invariants(next_rt));
    stag_rt_unregister_roots(next_rt, &next_root);
    stag_rt_destroy(next_rt);
    stag_vm_destroy(middle);
    stag_vm_destroy(successor);
    stag_vm_destroy(caller);
    puts("  [ok] multi-module closures, C FFI, checkpoint & I3 native hook");
}

/* ============================================================================
 * 7. Uncaught Exception Propagation to Outer C stag_exn_frame_t (Zero Leaks)
 * ============================================================================ */

static void test_uncaught_exn_to_c_handler(void) {
    buf_t b = {0};
    put_header(&b, 0, 0, 0);
    put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 1); put_u32(&b, 11); put_bytes(&b, "Main.Escape", 11);
    put_u32(&b, 0);
    put_u32(&b, 1);
    uint64_t hdr = stag_header_inline(1, 0);
    put_u32(&b, 3); put_u16(&b, 0); put_u8(&b, 0); put_u8(&b, 0);
    put_u32(&b, NO_SHADOW); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 1); put_u64(&b, hdr);
    put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 5);
    put_instr(&b, OP_CONST64, 0, 0, 0, 0, 0);
    put_instr(&b, OP_GC_ALLOC, 0, 0, 1, 0, 0);
    put_instr(&b, OP_EXN_TAG, 0, 0, 2, 0, 0);
    put_instr(&b, OP_STORE, 8, 0, 2, 1, 0);
    put_instr(&b, OP_RAISE, 0, 0, 0, 1, 0);

    stag_vm_module_t *mod = NULL;
    char *err = NULL;
    assert(stag_vm_load(b.data, b.len, &mod, &err) == STAG_VM_OK);
    free(b.data);

    stag_rt_t *rt = stag_rt_init();
    assert(stag_vm_init(mod, rt) == STAG_VM_OK);

    stag_exn_frame_t frame;
    stag_rt_exn_push(rt, &frame);
    if (STAG_SETJMP(frame.state.env) == 0) {
        (void)stag_vm_run_entry(mod, NULL, NULL);
        abort();
    }
    void *exn = stag_rt_take_exn(rt);
    assert(exn != NULL);
    assert(stag_load_word(exn) >= 4);
    assert(rt->shadow.frame == NULL && rt->depth == 0 && rt->handler == NULL);
    stag_rt_collect(rt);
    assert(stag_rt_gc_check_invariants(rt));

    stag_rt_destroy(rt);
    stag_vm_destroy(mod);
    puts("  [ok] uncaught exception propagation to C handler (leak-free)");
}

/* ============================================================================
 * 8. Arithmetic, Shift, NaN FCmp, & Cast UBSan Edge Cases
 * ============================================================================ */

static void test_arith_and_nan_edge_cases(void) {
    /* Exercise INT64_MIN / -1, INT64_MIN % -1, shift >= width, negative Ashr,
       NaN Oeq/One/Uno/Ord, Fptosi(NaN/Inf), Fptoui(-1.0/NaN). */
    buf_t b = {0};
    put_header(&b, 0, 1, 0);
    put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 1);

    double nan_v = NAN;
    double neg_v = -42.5;
    uint64_t nan_bits = 0, neg_bits = 0;
    memcpy(&nan_bits, &nan_v, 8);
    memcpy(&neg_bits, &neg_v, 8);

    put_u32(&b, 16); put_u16(&b, 0); put_u8(&b, 3); put_u8(&b, 0);
    put_u32(&b, NO_SHADOW); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 5);
    put_u64(&b, (uint64_t)INT64_MIN);
    put_u64(&b, UINT64_MAX); /* -1 */
    put_u64(&b, 100);        /* shift >= 64 */
    put_u64(&b, nan_bits);
    put_u64(&b, neg_bits);
    put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 18);
    /* 0  */ put_instr(&b, OP_CONST64, 0, 0, 0, 0, 0);         /* INT64_MIN */
    /* 1  */ put_instr(&b, OP_CONST64, 0, 0, 1, 1, 0);         /* -1 */
    /* 2  */ put_instr(&b, OP_CONST64, 0, 0, 2, 2, 0);         /* 100 */
    /* 3  */ put_instr(&b, OP_CONST64, 0, 0, 3, 3, 0);         /* NaN */
    /* 4  */ put_instr(&b, OP_CONST64, 0, 0, 4, 4, 0);         /* -42.5 */
    /* 5  */ put_instr(&b, OP_BINOP, 3 /*Sdiv*/, 8, 5, 0, 1);  /* INT64_MIN / -1 */
    /* 6  */ put_instr(&b, OP_BINOP, 4 /*Srem*/, 8, 6, 0, 1);  /* INT64_MIN % -1 == 0 */
    /* 7  */ put_instr(&b, OP_BINOP, 10 /*Shl*/, 8, 7, 1, 2);  /* -1 << 100 == 0 */
    /* 8  */ put_instr(&b, OP_BINOP, 12 /*Ashr*/, 8, 8, 0, 2); /* INT64_MIN >>a 100 == -1 */
    /* 9  */ put_instr(&b, OP_FCMP, 1 /*One*/, 8, 9, 3, 4);    /* One(NaN, -42.5) == 0! */
    /* 10 */ put_instr(&b, OP_FCMP, 6 /*Uno*/, 8, 10, 3, 4);   /* Uno(NaN, -42.5) == 1! */
    /* 11 */ put_instr(&b, OP_CAST, 3 /*Fptosi*/, (8<<8)|8, 11, 3, 0); /* NaN -> 0 */
    /* 12 */ put_instr(&b, OP_CAST, 4 /*Fptoui*/, (8<<8)|8, 12, 4, 0); /* -42.5 -> 0 */
    /* Combine checks: expect r6==0, r7==0, r9==0, r10==1, r11==0, r12==0, r8==-1 */
    /* 13 */ put_instr(&b, OP_BINOP, 0 /*Add*/, 8, 13, 6, 7);
    /* 14 */ put_instr(&b, OP_BINOP, 0 /*Add*/, 8, 13, 13, 9);
    /* 15 */ put_instr(&b, OP_BINOP, 0 /*Add*/, 8, 13, 13, 10);
    /* 16 */ put_instr(&b, OP_CAST, 0 /*Trunc*/, (8<<8)|4, 14, 13, 0);
    /* 17 */ put_instr(&b, OP_RET, 1, 0, 0, 14, 0);            /* returns 1 */

    stag_vm_module_t *mod = NULL;
    char *err = NULL;
    assert(stag_vm_load(b.data, b.len, &mod, &err) == STAG_VM_OK);
    free(b.data);

    stag_rt_t *rt = stag_rt_init();
    assert(stag_vm_init(mod, rt) == STAG_VM_OK);
    int32_t rc = 0;
    assert(stag_vm_run_entry(mod, NULL, &rc) == STAG_VM_OK);
    assert(rc == 1);

    stag_rt_destroy(rt);
    stag_vm_destroy(mod);
    puts("  [ok] arithmetic, shift, NaN fcmp & cast edge cases");
}

/* ============================================================================
 * 9. C1/H2/M2/L2 Hardened Validation Regression Tests
 * ============================================================================ */

static buf_t make_single_extern_mod_flags(const char *name, uint8_t ret_abi,
                                          uint8_t flags, uint8_t nparams,
                                          const uint8_t *params) {
    buf_t b = {0};
    put_header(&b, 0, 0, 0);
    put_u32(&b, 0); /* array descs */
    put_u32(&b, 0); /* statics */
    put_u32(&b, 0); /* globals */
    put_u32(&b, 0); /* exns */
    put_u32(&b, 1); /* 1 extern */
    uint32_t nlen = (uint32_t)strlen(name);
    put_u32(&b, nlen);
    put_bytes(&b, name, nlen);
    put_u8(&b, nparams);
    put_u8(&b, ret_abi);
    put_u8(&b, flags);
    if (nparams > 0) put_bytes(&b, params, nparams);
    put_u32(&b, 1); /* 1 fn: void entry() { ret } */
    put_u32(&b, 0); put_u16(&b, 0); put_u8(&b, TY_VOID); put_u8(&b, 0);
    put_u32(&b, NO_SHADOW); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 1);
    put_instr(&b, OP_RET, 0, 0, 0, 0, 0);
    return b;
}

static buf_t make_single_extern_mod(const char *name, uint8_t ret_abi,
                                    uint8_t nparams, const uint8_t *params) {
    return make_single_extern_mod_flags(name, ret_abi, 0u, nparams, params);
}

static void test_hardened_validation_regressions(void) {
    /* C1: Crafted malloc/free with wrong signatures and reserved runtime names */
    {
        buf_t b = make_single_extern_mod("free", ABI_NONE, 0, NULL);
        expect_load_fail(b.data, b.len, STAG_VM_ERR_FORMAT);
        free(b.data);
    }
    {
        buf_t b = make_single_extern_mod("malloc", ABI_NONE, 0, NULL);
        expect_load_fail(b.data, b.len, STAG_VM_ERR_FORMAT);
        free(b.data);
    }
    {
        uint8_t p[1] = {ABI_PLAIN_F64};
        buf_t b = make_single_extern_mod("malloc", ABI_PLAIN_PTR_RAW, 1, p);
        expect_load_fail(b.data, b.len, STAG_VM_ERR_FORMAT);
        free(b.data);
    }
    {
        buf_t b = make_single_extern_mod("stag_rt_init", ABI_PLAIN_PTR_RAW, 0, NULL);
        expect_load_fail(b.data, b.len, STAG_VM_ERR_FORMAT);
        free(b.data);
    }
    {
        uint8_t p[2] = {ABI_PLAIN_PTR_RAW, ABI_PLAIN_I64};
        buf_t b = make_single_extern_mod("stag_str_new", ABI_PLAIN_PTR_GC, 2, p);
        expect_load_fail(b.data, b.len, STAG_VM_ERR_FORMAT);
        free(b.data);
    }
    {
        buf_t b = make_single_extern_mod("stag_orc_create", ABI_PLAIN_PTR_RAW, 0, NULL);
        expect_load_fail(b.data, b.len, STAG_VM_ERR_FORMAT);
        free(b.data);
    }
    {
        buf_t b = make_single_extern_mod("stag_input", ABI_PLAIN_PTR_RAW, 0, NULL);
        expect_load_fail(b.data, b.len, STAG_VM_ERR_FORMAT);
        free(b.data);
    }
    {
        buf_t b = make_single_extern_mod("123invalid", ABI_NONE, 0, NULL);
        expect_load_fail(b.data, b.len, STAG_VM_ERR_FORMAT);
        free(b.data);
    }

    /* H2 / ABI trampoline: Unsupported C ABI signatures (> 8 GPR or > 8 FPR) rejected at load time */
    {
        uint8_t p9[9] = {
            ABI_PLAIN_I64, ABI_PLAIN_I64, ABI_PLAIN_I64, ABI_PLAIN_I64,
            ABI_PLAIN_I64, ABI_PLAIN_I64, ABI_PLAIN_I64, ABI_PLAIN_I64, ABI_PLAIN_I64
        };
        buf_t b = make_single_extern_mod("too_many_gprs", ABI_PLAIN_I64, 9, p9);
        expect_load_fail(b.data, b.len, STAG_VM_ERR_FORMAT);
        free(b.data);
    }
    {
        uint8_t pf9[9] = {
            ABI_PLAIN_F64, ABI_PLAIN_F64, ABI_PLAIN_F64, ABI_PLAIN_F64,
            ABI_PLAIN_F64, ABI_PLAIN_F64, ABI_PLAIN_F64, ABI_PLAIN_F64, ABI_PLAIN_F64
        };
        buf_t b = make_single_extern_mod("too_many_fprs", ABI_PLAIN_F64, 9, pf9);
        expect_load_fail(b.data, b.len, STAG_VM_ERR_FORMAT);
        free(b.data);
    }
    {
        uint8_t pmix[17] = {
            ABI_PLAIN_I64, ABI_PLAIN_F64, ABI_PLAIN_I64, ABI_PLAIN_F64,
            ABI_PLAIN_I64, ABI_PLAIN_F64, ABI_PLAIN_I64, ABI_PLAIN_F64,
            ABI_PLAIN_I64, ABI_PLAIN_F64, ABI_PLAIN_I64, ABI_PLAIN_F64,
            ABI_PLAIN_I64, ABI_PLAIN_F64, ABI_PLAIN_I64, ABI_PLAIN_F64,
            ABI_PLAIN_I64
        };
        buf_t b = make_single_extern_mod("too_many_mixed_gpr", ABI_PLAIN_F64, 17, pmix);
        expect_load_fail(b.data, b.len, STAG_VM_ERR_FORMAT);
        free(b.data);
    }

    /* Oversized empty-bitmap shadow descriptor (2^40 words = 8 TiB) rejected at load time */
    {
        buf_t b = {0};
        put_header(&b, 0, 0, 1);
        put_u64(&b, UINT64_C(1) << 40); /* 8 TiB shadow frame, empty bitmap! */
        put_u64(&b, 0); put_u32(&b, 0);
        put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
        put_u32(&b, 1);
        put_u32(&b, 0); put_u16(&b, 0); put_u8(&b, TY_VOID); put_u8(&b, 0);
        put_u32(&b, 0); /* shadow_desc_idx = 0 */
        put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
        put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
        put_u32(&b, 1); put_instr(&b, OP_RET, 0, 0, 0, 0, 0);
        expect_load_fail(b.data, b.len, STAG_VM_ERR_FORMAT);
        free(b.data);
    }

    /* M2: DoS-header with giant num_regs in tiny bytecode rejected immediately */
    {
        buf_t b = {0};
        put_header(&b, 0, 0, 0);
        put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
        put_u32(&b, 1); /* 1 fn */
        put_u32(&b, 10000000u); /* DoS num_regs */
        put_u16(&b, 0); put_u8(&b, TY_VOID); put_u8(&b, 0);
        put_u32(&b, NO_SHADOW); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
        put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
        put_u32(&b, 1);
        put_instr(&b, OP_RET, 0, 0, 0, 0, 0);
        expect_load_fail(b.data, b.len, STAG_VM_ERR_FORMAT);
        free(b.data);
    }

    /* L2: Oversized type descriptor (> (PTRDIFF_MAX - PAGE - 8) / 8) rejected */
    {
        buf_t b = {0};
        put_header(&b, 0, 0, 1);
        put_u64(&b, ((uint64_t)PTRDIFF_MAX - 65536u) / 8u); /* > VM_MAX_TYPE_DESC_WORDS */
        put_u64(&b, 0); put_u32(&b, 0);
        put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
        put_u32(&b, 1);
        put_u32(&b, 0); put_u16(&b, 0); put_u8(&b, TY_VOID); put_u8(&b, 0);
        put_u32(&b, NO_SHADOW); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
        put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
        put_u32(&b, 1); put_instr(&b, OP_RET, 0, 0, 0, 0, 0);
        expect_load_fail(b.data, b.len, STAG_VM_ERR_FORMAT);
        free(b.data);
    }

    /* L2: Duplicate rooted_regs shadow word rejected */
    {
        buf_t b = {0};
        put_header(&b, 0, 0, 1);
        put_u64(&b, 2); put_u64(&b, 2); put_u32(&b, 1); put_u64(&b, 3); /* bits 0,1 set */
        put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
        put_u32(&b, 1);
        put_u32(&b, 2); put_u16(&b, 0); put_u8(&b, TY_VOID); put_u8(&b, 0);
        put_u32(&b, 0);
        put_u32(&b, 2);
        put_u32(&b, 0); put_u32(&b, 0); /* r0 -> word 0 */
        put_u32(&b, 1); put_u32(&b, 0); /* r1 -> word 0 (DUPLICATE!) */
        put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
        put_u32(&b, 2);
        put_instr(&b, OP_CONST32, 8, 0, 0, 0, 0);
        put_instr(&b, OP_RET, 0, 0, 0, 0, 0);
        expect_load_fail(b.data, b.len, STAG_VM_ERR_FORMAT);
        free(b.data);
    }

    /* L2: rooted_reg pointing to untraced (clear bitmap bit) shadow word rejected */
    {
        buf_t b = {0};
        put_header(&b, 0, 0, 1);
        put_u64(&b, 2); put_u64(&b, 1); put_u32(&b, 1); put_u64(&b, 1); /* only bit 0 set */
        put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
        put_u32(&b, 1);
        put_u32(&b, 1); put_u16(&b, 0); put_u8(&b, TY_VOID); put_u8(&b, 0);
        put_u32(&b, 0);
        put_u32(&b, 1); put_u32(&b, 0); put_u32(&b, 1); /* r0 -> word 1 (bit clear!) */
        put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
        put_u32(&b, 1); put_instr(&b, OP_RET, 0, 0, 0, 0, 0);
        expect_load_fail(b.data, b.len, STAG_VM_ERR_FORMAT);
        free(b.data);
    }

    /* L2: align > 8 stack slot overlapping a traced bitmap bit rejected */
    {
        buf_t b = {0};
        put_header(&b, 0, 0, 1);
        put_u64(&b, 4); put_u64(&b, 2); put_u32(&b, 1); put_u64(&b, 2); /* bit 1 set */
        put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
        put_u32(&b, 1);
        put_u32(&b, 1); put_u16(&b, 0); put_u8(&b, TY_VOID); put_u8(&b, 0);
        put_u32(&b, 0);
        put_u32(&b, 0); /* rooted */
        put_u32(&b, 1); put_u32(&b, 0); put_u32(&b, 16); /* word 0..1 align 16 overlaps bit 1! */
        put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
        put_u32(&b, 1); put_instr(&b, OP_RET, 0, 0, 0, 0, 0);
        expect_load_fail(b.data, b.len, STAG_VM_ERR_FORMAT);
        free(b.data);
    }

    puts("  [ok] hardened validation (C1 externs, H2 ABI, M2 DoS, L2 descriptors/bitmaps)");
}

/* ============================================================================
 * 10. C2: OP_EXN_PUSH / OP_EXN_SETJMP Pairing & Re-push Safety
 * ============================================================================ */

static void test_exn_pairing_and_repush(void) {
    /* Crafted OP_EXN_PUSH 0 without OP_EXN_SETJMP -> rejected at load */
    {
        buf_t b = {0};
        put_header(&b, 0, 0, 0);
        put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
        put_u32(&b, 1);
        put_u32(&b, 1); put_u16(&b, 0); put_u8(&b, TY_VOID); put_u8(&b, 0);
        put_u32(&b, NO_SHADOW); put_u32(&b, 0); put_u32(&b, 0);
        put_u32(&b, 1); /* 1 exn slot */
        put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
        put_u32(&b, 3);
        put_instr(&b, OP_CONST32, 8, 0, 0, 0, 0);
        put_instr(&b, OP_EXN_PUSH, 0, 0, 0, 0, 0);
        put_instr(&b, OP_RAISE, 0, 0, 0, 0, 0);
        expect_load_fail(b.data, b.len, STAG_VM_ERR_FORMAT);
        free(b.data);
    }

    /* Crafted jump directly to OP_EXN_SETJMP -> rejected at load */
    {
        buf_t b = {0};
        put_header(&b, 0, 0, 0);
        put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
        put_u32(&b, 1);
        put_u32(&b, 2); put_u16(&b, 0); put_u8(&b, TY_VOID); put_u8(&b, 0);
        put_u32(&b, NO_SHADOW); put_u32(&b, 0); put_u32(&b, 0);
        put_u32(&b, 1);
        put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
        put_u32(&b, 5);
        put_instr(&b, OP_JMP, 0, 0, 0, 2, 0);          /* jumps straight to SETJMP! */
        put_instr(&b, OP_EXN_PUSH, 0, 0, 0, 0, 0);
        put_instr(&b, OP_EXN_SETJMP, 0, 0, 0, 0, 0);
        put_instr(&b, OP_EXN_POP, 0, 0, 0, 0, 0);
        put_instr(&b, OP_RET, 0, 0, 0, 0, 0);
        expect_load_fail(b.data, b.len, STAG_VM_ERR_FORMAT);
        free(b.data);
    }

    /* Crafted re-push of stale slot without setjmp -> rejected at load */
    {
        buf_t b = {0};
        put_header(&b, 0, 0, 0);
        put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
        put_u32(&b, 1);
        put_u32(&b, 2); put_u16(&b, 0); put_u8(&b, TY_VOID); put_u8(&b, 0);
        put_u32(&b, NO_SHADOW); put_u32(&b, 0); put_u32(&b, 0);
        put_u32(&b, 1);
        put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
        put_u32(&b, 6);
        put_instr(&b, OP_EXN_PUSH, 0, 0, 0, 0, 0);
        put_instr(&b, OP_EXN_SETJMP, 0, 0, 0, 0, 0);
        put_instr(&b, OP_EXN_POP, 0, 0, 0, 0, 0);
        put_instr(&b, OP_EXN_PUSH, 0, 0, 0, 0, 0);     /* stale slot re-push without setjmp! */
        put_instr(&b, OP_RAISE, 0, 0, 0, 1, 0);
        put_instr(&b, OP_RET, 0, 0, 0, 0, 0);
        expect_load_fail(b.data, b.len, STAG_VM_ERR_FORMAT);
        free(b.data);
    }

    /* Valid sequential reuse of exn slot 0: push/setjmp/pop then push/setjmp/raise -> catches at 2nd! */
    {
        buf_t b = {0};
        put_header(&b, 0, 1, 0);
        put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
        put_u32(&b, 1);
        uint64_t hdr = stag_header_inline(1, 0);
        put_u32(&b, 6); put_u16(&b, 0); put_u8(&b, TY_I32); put_u8(&b, 0);
        put_u32(&b, NO_SHADOW); put_u32(&b, 0); put_u32(&b, 0);
        put_u32(&b, 1);
        put_u32(&b, 1); put_u64(&b, hdr);
        put_u32(&b, 0); put_u32(&b, 0);
        put_u32(&b, 14);
        /* 0  */ put_instr(&b, OP_EXN_PUSH, 0, 0, 0, 0, 0);
        /* 1  */ put_instr(&b, OP_EXN_SETJMP, 0, 0, 0, 0, 0);
        /* 2  */ put_instr(&b, OP_BR, 0, 0, 0, 12, 3);   /* if caught at 1st -> return 11 (wrong) */
        /* 3  */ put_instr(&b, OP_EXN_POP, 0, 0, 0, 0, 0);
        /* 4  */ put_instr(&b, OP_EXN_PUSH, 0, 0, 0, 0, 0);
        /* 5  */ put_instr(&b, OP_EXN_SETJMP, 0, 0, 1, 0, 0);
        /* 6  */ put_instr(&b, OP_BR, 0, 0, 1, 10, 7);   /* if caught at 2nd -> return 22 (right) */
        /* 7  */ put_instr(&b, OP_CONST64, 0, 0, 2, 0, 0);
        /* 8  */ put_instr(&b, OP_GC_ALLOC, 0, 0, 3, 2, 0);
        /* 9  */ put_instr(&b, OP_RAISE, 0, 0, 0, 3, 0);
        /* 10 */ put_instr(&b, OP_TAKE_PENDING_EXN, 0, 0, 4, 0, 0);
        /* 11 */ put_instr(&b, OP_CONST32, 4, 0, 5, 22, 0);
        /* 12 */ put_instr(&b, OP_RET, 1, 0, 0, 5, 0);
        /* 13 */ put_instr(&b, OP_UNREACHABLE, 0, 0, 0, 0, 0);

        stag_vm_module_t *mod = NULL;
        char *err = NULL;
        assert(stag_vm_load(b.data, b.len, &mod, &err) == STAG_VM_OK);
        free(b.data);
        stag_rt_t *rt = stag_rt_init();
        assert(stag_vm_init(mod, rt) == STAG_VM_OK);
        int32_t rc = 0;
        assert(stag_vm_run_entry(mod, NULL, &rc) == STAG_VM_OK);
        assert(rc == 22);
        assert(rt->handler == NULL);
        stag_rt_destroy(rt);
        stag_vm_destroy(mod);
    }

    puts("  [ok] C2 OP_EXN_PUSH/OP_EXN_SETJMP pairing & re-push safety");
}

/* ============================================================================
 * 11. H2: Mixed Float/Double & 8-Int C FFI Dispatch (Zero Dummy Args)
 * ============================================================================ */

static double host_mix_fdd(float a, double b, double c) {
    return (double)a * 100.0 + b * 10.0 + c;
}

static double host_mix_ifdfd(int64_t k, float a, double b, float c, double d) {
    return (double)k + (double)a * 2.0 + b * 4.0 + (double)c * 8.0 + d * 16.0;
}

static int64_t host_sum8(int64_t a, int64_t b, int64_t c, int64_t d,
                         int64_t e, int64_t f, int64_t g, int64_t h) {
    return a + 2 * b + 3 * c + 4 * d + 5 * e + 6 * f + 7 * g + 8 * h;
}

static void test_ffi_mixed_abi_dispatch(void) {
    buf_t b = {0};
    put_header(&b, 0, 1, 0);
    put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 3); /* 3 externs */
    /* extern 0: host_mix_fdd(f32, f64, f64) -> f64 */
    put_u32(&b, 12); put_bytes(&b, "host_mix_fdd", 12);
    put_u8(&b, 3); put_u8(&b, ABI_PLAIN_F64); put_u8(&b, 0);
    put_u8(&b, ABI_PLAIN_F32); put_u8(&b, ABI_PLAIN_F64); put_u8(&b, ABI_PLAIN_F64);
    /* extern 1: host_mix_ifdfd(i64, f32, f64, f32, f64) -> f64 */
    put_u32(&b, 14); put_bytes(&b, "host_mix_ifdfd", 14);
    put_u8(&b, 5); put_u8(&b, ABI_PLAIN_F64); put_u8(&b, 0);
    put_u8(&b, ABI_PLAIN_I64); put_u8(&b, ABI_PLAIN_F32); put_u8(&b, ABI_PLAIN_F64);
    put_u8(&b, ABI_PLAIN_F32); put_u8(&b, ABI_PLAIN_F64);
    /* extern 2: host_sum8(i64 x 8) -> i64 */
    put_u32(&b, 9); put_bytes(&b, "host_sum8", 9);
    put_u8(&b, 8); put_u8(&b, ABI_PLAIN_I64); put_u8(&b, 0);
    for (int k = 0; k < 8; ++k) put_u8(&b, ABI_PLAIN_I64);

    put_u32(&b, 1); /* 1 fn */
    float f15 = 1.5f, f05 = 0.5f;
    uint32_t f15_bits = 0, f05_bits = 0;
    memcpy(&f15_bits, &f15, 4);
    memcpy(&f05_bits, &f05, 4);
    double d25 = 2.5, d325 = 3.25;
    uint64_t d25_bits = 0, d325_bits = 0;
    memcpy(&d25_bits, &d25, 8);
    memcpy(&d325_bits, &d325, 8);

    put_u32(&b, 16); put_u16(&b, 0); put_u8(&b, TY_I32); put_u8(&b, 0);
    put_u32(&b, NO_SHADOW); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 3); put_u64(&b, d25_bits); put_u64(&b, d325_bits); put_u64(&b, 1000);
    /* arg_pool: [0,1,2] for fdd; [3,0,1,4,2] for ifdfd; [5,6,7,8,9,10,11,12] for sum8 */
    put_u32(&b, 16);
    put_u32(&b, 0); put_u32(&b, 1); put_u32(&b, 2);
    put_u32(&b, 3); put_u32(&b, 0); put_u32(&b, 1); put_u32(&b, 4); put_u32(&b, 2);
    for (uint32_t k = 5; k < 13; ++k) put_u32(&b, k);
    put_u8(&b, TY_F32); put_u8(&b, TY_F64); put_u8(&b, TY_F64);
    put_u8(&b, TY_I64); put_u8(&b, TY_F32); put_u8(&b, TY_F64); put_u8(&b, TY_F32); put_u8(&b, TY_F64);
    for (uint32_t k = 0; k < 8; ++k) put_u8(&b, TY_I64);
    put_u32(&b, 0); /* switches */
    put_u32(&b, 22);
    /* 0  */ put_instr(&b, OP_CONST32, 4, 0, 0, f15_bits, 0);
    /* 1  */ put_instr(&b, OP_CONST64, 0, 0, 1, 0, 0);
    /* 2  */ put_instr(&b, OP_CONST64, 0, 0, 2, 1, 0);
    /* 3  */ put_instr(&b, OP_CONST64, 0, 0, 3, 2, 0);          /* 1000 */
    /* 4  */ put_instr(&b, OP_CONST32, 4, 0, 4, f05_bits, 0);
    /* 5..12: ints 1..8 */
    for (uint32_t k = 0; k < 8; ++k) {
        put_instr(&b, OP_CONST32, 8, 0, 5 + k, k + 1, 0);
    }
    /* 13 */ put_instr(&b, OP_EXTERN_C_CALL, 1, 3, 13, 0, 0);    /* fdd(1.5, 2.5, 3.25) = 178.25 */
    /* 14 */ put_instr(&b, OP_EXTERN_C_CALL, 1, 5, 14, 1, 3);    /* ifdfd(1000,1.5,2.5,0.5,3.25) = 1069.0 */
    /* 15 */ put_instr(&b, OP_EXTERN_C_CALL, 1, 8, 15, 2, 8);    /* sum8(1..8) = 204 */
    /* 16 */ put_instr(&b, OP_FBINOP, FBIN_ADD, 8, 13, 13, 14);  /* 1247.25 */
    /* 17 */ put_instr(&b, OP_FBINOP, FBIN_ADD, 8, 13, 13, 13);  /* 2494.5 */
    /* 18 */ put_instr(&b, OP_FBINOP, FBIN_ADD, 8, 13, 13, 13);  /* 4989.0 */
    /* 19 */ put_instr(&b, OP_CAST, CAST_FPTOSI, (8 << 8) | 8, 14, 13, 0); /* 4989 */
    /* 20 */ put_instr(&b, OP_BINOP, BIN_ADD, 8, 14, 14, 15);    /* 4989 + 204 = 5193 */
    /* 21 */ put_instr(&b, OP_RET, 1, 0, 0, 14, 0);

    stag_vm_module_t *mod = NULL;
    char *err = NULL;
    assert(stag_vm_load(b.data, b.len, &mod, &err) == STAG_VM_OK);
    free(b.data);

    void *p0 = NULL, *p1 = NULL, *p2 = NULL;
    double (*f0)(float, double, double) = host_mix_fdd;
    double (*f1)(int64_t, float, double, float, double) = host_mix_ifdfd;
    int64_t (*f2)(int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t) = host_sum8;
    memcpy(&p0, &f0, sizeof p0);
    memcpy(&p1, &f1, sizeof p1);
    memcpy(&p2, &f2, sizeof p2);
    assert(stag_vm_register_extern(mod, "host_mix_fdd", p0) == STAG_VM_OK);
    assert(stag_vm_register_extern(mod, "host_mix_ifdfd", p1) == STAG_VM_OK);
    assert(stag_vm_register_extern(mod, "host_sum8", p2) == STAG_VM_OK);

    stag_rt_t *rt = stag_rt_init();
    assert(stag_vm_init(mod, rt) == STAG_VM_OK);
    int32_t rc = 0;
    assert(stag_vm_run_entry(mod, NULL, &rc) == STAG_VM_OK);
    assert(rc == 5193);

    stag_rt_destroy(rt);
    stag_vm_destroy(mod);
    puts("  [ok] H2 mixed (f,d,d), (i,f,d,f,d) & 8-int C FFI dispatch");
}

/* ============================================================================
 * 12. H3: Tier-up Routing (`stag_vm_tier_up_fn`) + O(1) Custom Stub Table
 * ============================================================================ */

typedef struct {
    void *expected_native_ptr;
    int calls;
} tier_up_hook_ctx_t;

static stag_vm_status_t tier_up_native_hook(void *ctx, stag_rt_t *rt, void *callee,
                                            uint32_t argc, const uint64_t *args,
                                            const uint8_t *arg_tys, uint8_t ret_ty,
                                            uint64_t *ret_out) {
    (void)rt;
    tier_up_hook_ctx_t *h = (tier_up_hook_ctx_t *)ctx;
    assert(callee == h->expected_native_ptr);
    assert(argc == 2u && arg_tys && arg_tys[0] == TY_PTR_GC && arg_tys[1] == TY_I64 && ret_ty == TY_I64);
    h->calls++;
    /* Tiered-up native version adds 9000 instead of Tier-0's +10! */
    *ret_out = args[1] + 9000u;
    return STAG_VM_OK;
}

static void test_tier_up_routing(void) {
    /* Module with 1 static Closure pointing at fn 1, and 3 functions:
       fn 0 (entry) -> void
       fn 1 (env: gc, x: i64) -> i64: Tier-0 returns x + 10
       fn 2 (callee: raw, x: i64) -> i64: indirect_call callee(NULL, x)
       fn 3 (x: i64) -> i64: loads static closure 0 code ptr and indirect_calls it(closure, x) */
    buf_t b = {0};
    put_header(&b, 0, 0, 0);
    put_u32(&b, 0); /* array descs */
    put_u32(&b, 1); /* 1 static closure -> fn 1 */
    put_u8(&b, 1); put_u32(&b, 1);
    put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 4); /* 4 fns */

    /* fn 0 */
    put_u32(&b, 0); put_u16(&b, 0); put_u8(&b, TY_VOID); put_u8(&b, 0);
    put_u32(&b, NO_SHADOW); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 1); put_instr(&b, OP_RET, 0, 0, 0, 0, 0);

    /* fn 1(env: gc, x: i64) -> i64: x + 10 */
    put_u32(&b, 4); put_u16(&b, 2); put_u8(&b, TY_I64); put_u8(&b, 0);
    put_u8(&b, TY_PTR_GC); put_u8(&b, TY_I64);
    put_u32(&b, NO_SHADOW); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 1); put_u64(&b, 10);
    put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 3);
    put_instr(&b, OP_CONST64, 0, 0, 2, 0, 0);
    put_instr(&b, OP_BINOP, BIN_ADD, 8, 3, 1, 2);
    put_instr(&b, OP_RET, 1, 0, 0, 3, 0);

    /* fn 2(callee: raw, x: i64) -> i64: indirect_call callee(0, x) */
    put_u32(&b, 4); put_u16(&b, 2); put_u8(&b, TY_I64); put_u8(&b, 0);
    put_u8(&b, TY_PTR_RAW); put_u8(&b, TY_I64);
    put_u32(&b, NO_SHADOW); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 0);
    put_u32(&b, 2); put_u32(&b, 2); put_u32(&b, 1);
    put_u8(&b, TY_PTR_GC); put_u8(&b, TY_I64);
    put_u32(&b, 0);
    put_u32(&b, 3);
    put_instr(&b, OP_CONST32, 8, 0, 2, 0, 0);
    put_instr(&b, OP_INDIRECT_CALL, VM_INDIRECT_HAS_DST_BIT | TY_I64, 2, 3, 0, 0);
    put_instr(&b, OP_RET, 1, 0, 0, 3, 0);

    /* fn 3(x: i64) -> i64: r1 = static_addr(0); r2 = load[r1+0]; r3 = indirect_call r2(r1, x) */
    put_u32(&b, 4); put_u16(&b, 1); put_u8(&b, TY_I64); put_u8(&b, 0);
    put_u8(&b, TY_I64);
    put_u32(&b, NO_SHADOW); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 0);
    put_u32(&b, 2); put_u32(&b, 1); put_u32(&b, 0);
    put_u8(&b, TY_PTR_GC); put_u8(&b, TY_I64);
    put_u32(&b, 0);
    put_u32(&b, 4);
    put_instr(&b, OP_STATIC_ADDR, 0, 0, 1, 0, 0);
    put_instr(&b, OP_LOAD, 8, 0, 2, 1, 0);
    put_instr(&b, OP_INDIRECT_CALL, VM_INDIRECT_HAS_DST_BIT | TY_I64, 2, 3, 2, 0);
    put_instr(&b, OP_RET, 1, 0, 0, 3, 0);

    stag_vm_module_t *mod = NULL;
    char *err = NULL;
    assert(stag_vm_load(b.data, b.len, &mod, &err) == STAG_VM_OK);
    free(b.data);

    void *default_entry = stag_vm_fn_code_ptr(mod, 1);
    int vm_stub_marker = 0;
    int native_target_marker = 0;

    tier_up_hook_ctx_t hctx = {&native_target_marker, 0};
    stag_vm_set_native_call_hook(mod, tier_up_native_hook, &hctx);

    /* Install a VM-owned entry stub before init -> MUST still route to Tier-0! */
    assert(stag_vm_set_fn_code_ptr(mod, 1, &vm_stub_marker) == STAG_VM_OK);

    stag_rt_t *rt = stag_rt_init();
    assert(stag_vm_init(mod, rt) == STAG_VM_OK);

    uint64_t rv = 0;
    uint64_t a_stub[2] = {(uintptr_t)&vm_stub_marker, 5};
    assert(stag_vm_call(mod, 2, 2, a_stub, NULL, &rv) == STAG_VM_OK);
    assert(rv == 15 && hctx.calls == 0); /* Tier-0 ran, hook NOT called */

    uint64_t a_x[1] = {5};
    assert(stag_vm_call(mod, 3, 1, a_x, NULL, &rv) == STAG_VM_OK);
    assert(rv == 15 && hctx.calls == 0); /* Static closure ran Tier-0 */

    /* Now tier up fn 1 -> MUST route to native_call_hook (NOT loop into vm_exec)! */
    assert(stag_vm_tier_up_fn(mod, 1, &native_target_marker) == STAG_VM_OK);
    assert(stag_vm_fn_code_ptr(mod, 1) == &native_target_marker);

    /* 1) Indirect call via updated native_target_marker -> hits native_call_hook! */
    uint64_t a_nat[2] = {(uintptr_t)&native_target_marker, 5};
    assert(stag_vm_call(mod, 2, 2, a_nat, NULL, &rv) == STAG_VM_OK);
    assert(rv == 9005 && hctx.calls == 1);

    /* 2) Indirect call via static Closure block (updated on tier-up!) -> hits native_call_hook! */
    assert(stag_vm_call(mod, 3, 1, a_x, NULL, &rv) == STAG_VM_OK);
    assert(rv == 9005 && hctx.calls == 2);

    /* 3) Indirect call via stale default_entry (&fn_entries[1]) -> redirects to native_call_hook! */
    uint64_t a_old[2] = {(uintptr_t)default_entry, 7};
    assert(stag_vm_call(mod, 2, 2, a_old, NULL, &rv) == STAG_VM_OK);
    assert(rv == 9007 && hctx.calls == 3);

    stag_rt_destroy(rt);
    stag_vm_destroy(mod);
    puts("  [ok] H3 stag_vm_tier_up_fn routes indirect calls to native_call_hook");
}

/* ============================================================================
 * 13. H1: Multi-Runtime Pthread Concurrency (Zero Race on vm_modules_head)
 * ============================================================================ */

static void *concurrency_worker(void *arg) {
    int tid = *(int *)arg;
    for (int iter = 0; iter < 20; ++iter) {
        /* Build two small modules per thread and do a cross-module indirect call. */
        buf_t ba = {0};
        put_header(&ba, 0, 0, 0);
        put_u32(&ba, 0); put_u32(&ba, 0); put_u32(&ba, 0); put_u32(&ba, 0); put_u32(&ba, 0);
        put_u32(&ba, 2);
        put_u32(&ba, 0); put_u16(&ba, 0); put_u8(&ba, TY_VOID); put_u8(&ba, 0);
        put_u32(&ba, NO_SHADOW); put_u32(&ba, 0); put_u32(&ba, 0); put_u32(&ba, 0);
        put_u32(&ba, 0); put_u32(&ba, 0); put_u32(&ba, 0);
        put_u32(&ba, 1); put_instr(&ba, OP_RET, 0, 0, 0, 0, 0);
        /* fn 1(x: i64) -> i64: x + tid + 1 */
        put_u32(&ba, 3); put_u16(&ba, 1); put_u8(&ba, TY_I64); put_u8(&ba, 0);
        put_u8(&ba, TY_I64);
        put_u32(&ba, NO_SHADOW); put_u32(&ba, 0); put_u32(&ba, 0); put_u32(&ba, 0);
        put_u32(&ba, 1); put_u64(&ba, (uint64_t)(tid + 1));
        put_u32(&ba, 0); put_u32(&ba, 0);
        put_u32(&ba, 3);
        put_instr(&ba, OP_CONST64, 0, 0, 1, 0, 0);
        put_instr(&ba, OP_BINOP, BIN_ADD, 8, 2, 0, 1);
        put_instr(&ba, OP_RET, 1, 0, 0, 2, 0);

        buf_t bb = {0};
        put_header(&bb, 0, 0, 0);
        put_u32(&bb, 0); put_u32(&bb, 0); put_u32(&bb, 0); put_u32(&bb, 0); put_u32(&bb, 0);
        put_u32(&bb, 2);
        put_u32(&bb, 0); put_u16(&bb, 0); put_u8(&bb, TY_VOID); put_u8(&bb, 0);
        put_u32(&bb, NO_SHADOW); put_u32(&bb, 0); put_u32(&bb, 0); put_u32(&bb, 0);
        put_u32(&bb, 0); put_u32(&bb, 0); put_u32(&bb, 0);
        put_u32(&bb, 1); put_instr(&bb, OP_RET, 0, 0, 0, 0, 0);
        /* fn 1(callee: raw, x: i64) -> i64: indirect_call callee(x) */
        put_u32(&bb, 3); put_u16(&bb, 2); put_u8(&bb, TY_I64); put_u8(&bb, 0);
        put_u8(&bb, TY_PTR_RAW); put_u8(&bb, TY_I64);
        put_u32(&bb, NO_SHADOW); put_u32(&bb, 0); put_u32(&bb, 0); put_u32(&bb, 0);
        put_u32(&bb, 0);
        put_u32(&bb, 1); put_u32(&bb, 1); put_u8(&bb, TY_I64);
        put_u32(&bb, 0);
        put_u32(&bb, 2);
        put_instr(&bb, OP_INDIRECT_CALL, VM_INDIRECT_HAS_DST_BIT | TY_I64, 1, 2, 0, 0);
        put_instr(&bb, OP_RET, 1, 0, 0, 2, 0);

        stag_vm_module_t *ma = NULL, *mb = NULL;
        char *err = NULL;
        assert(stag_vm_load(ba.data, ba.len, &ma, &err) == STAG_VM_OK);
        assert(stag_vm_load(bb.data, bb.len, &mb, &err) == STAG_VM_OK);
        free(ba.data);
        free(bb.data);

        int local_stub = 0;
        assert(stag_vm_set_fn_code_ptr(ma, 1, &local_stub) == STAG_VM_OK);

        stag_rt_t *rt = stag_rt_init();
        assert(stag_vm_init(ma, rt) == STAG_VM_OK);
        assert(stag_vm_init(mb, rt) == STAG_VM_OK);

        uint64_t args[2] = {(uintptr_t)&local_stub, (uint64_t)iter};
        uint64_t rv = 0;
        assert(stag_vm_call(mb, 1, 2, args, NULL, &rv) == STAG_VM_OK);
        assert(rv == (uint64_t)(iter + tid + 1));

        stag_rt_destroy(rt);
        stag_vm_destroy(ma);
        stag_vm_destroy(mb);
    }
    return NULL;
}

static void test_pthread_multi_runtime_concurrency(void) {
    stag_thread_t threads[4];
    int tids[4] = {0, 1, 2, 3};
    for (int i = 0; i < 4; ++i) {
        assert(stag_thread_create(&threads[i], concurrency_worker, &tids[i]) == 0);
    }
    for (int i = 0; i < 4; ++i) {
        assert(stag_thread_join(threads[i]) == 0);
    }
    puts("  [ok] H1 multi-runtime thread concurrency (4 threads x 20 iters)");
}

/* ============================================================================
 * 14. H4 & M4: Deep Non-Tail Recursion & Cross-Frame OP_REGION_EXIT Rejection
 * ============================================================================ */

static void test_deep_nontail_and_region_exit_guard(void) {
    /* H4: 4,000-deep non-tail recursion (works cleanly even under ASan+UBSan!) */
    {
        buf_t b = {0};
        put_header(&b, 0, 1, 0);
        put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
        put_u32(&b, 2);
        /* fn 0() -> i32: call fn 1(4000) */
        put_u32(&b, 3); put_u16(&b, 0); put_u8(&b, TY_I32); put_u8(&b, 0);
        put_u32(&b, NO_SHADOW); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
        put_u32(&b, 1); put_u64(&b, 4000);
        put_u32(&b, 1); put_u32(&b, 0); put_u8(&b, TY_I64);
        put_u32(&b, 0);
        put_u32(&b, 4);
        put_instr(&b, OP_CONST64, 0, 0, 0, 0, 0);
        put_instr(&b, OP_DIRECT_CALL, 1, 1, 1, 1, 0);
        put_instr(&b, OP_CAST, CAST_TRUNC, (8 << 8) | 4, 2, 1, 0);
        put_instr(&b, OP_RET, 1, 0, 0, 2, 0);

        /* fn 1(n: i64) -> i64: if n == 0 return 0 else return 1 + fn1(n - 1) */
        put_u32(&b, 7); put_u16(&b, 1); put_u8(&b, TY_I64); put_u8(&b, 0);
        put_u8(&b, TY_I64);
        put_u32(&b, NO_SHADOW); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
        put_u32(&b, 2); put_u64(&b, 0); put_u64(&b, 1);
        put_u32(&b, 1); put_u32(&b, 4); put_u8(&b, TY_I64);
        put_u32(&b, 0);
        put_u32(&b, 9);
        /* 0 */ put_instr(&b, OP_CONST64, 0, 0, 1, 0, 0);
        /* 1 */ put_instr(&b, OP_ICMP, ICMP_EQ, 8, 2, 0, 1);
        /* 2 */ put_instr(&b, OP_BR, 0, 0, 2, 3, 4);
        /* 3 */ put_instr(&b, OP_RET, 1, 0, 0, 1, 0);
        /* 4 */ put_instr(&b, OP_CONST64, 0, 0, 3, 1, 0);
        /* 5 */ put_instr(&b, OP_BINOP, BIN_SUB, 8, 4, 0, 3);
        /* 6 */ put_instr(&b, OP_DIRECT_CALL, 1, 1, 5, 1, 0);
        /* 7 */ put_instr(&b, OP_BINOP, BIN_ADD, 8, 6, 5, 3);
        /* 8 */ put_instr(&b, OP_RET, 1, 0, 0, 6, 0);

        stag_vm_module_t *mod = NULL;
        char *err = NULL;
        assert(stag_vm_load(b.data, b.len, &mod, &err) == STAG_VM_OK);
        free(b.data);
        stag_rt_t *rt = stag_rt_init();
        assert(stag_vm_init(mod, rt) == STAG_VM_OK);
        int32_t rc = 0;
        assert(stag_vm_run_entry(mod, NULL, &rc) == STAG_VM_OK);
        assert(rc == 4000);
        stag_rt_destroy(rt);
        stag_vm_destroy(mod);
    }

    /* M4: Cross-frame OP_REGION_EXIT returns STAG_VM_ERR_RUNTIME cleanly (no abort) */
    {
        buf_t b = {0};
        put_header(&b, 0, 0, 0);
        put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
        put_u32(&b, 2);
        /* fn 0() -> void: m = region_enter; call fn 1(m); region_exit(m); ret */
        put_u32(&b, 1); put_u16(&b, 0); put_u8(&b, TY_VOID); put_u8(&b, 0);
        put_u32(&b, NO_SHADOW); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
        put_u32(&b, 0);
        put_u32(&b, 1); put_u32(&b, 0); put_u8(&b, TY_I64);
        put_u32(&b, 0);
        put_u32(&b, 4);
        put_instr(&b, OP_REGION_ENTER, 0, 0, 0, 0, 0);
        put_instr(&b, OP_DIRECT_CALL, 0, 1, 0, 1, 0);
        put_instr(&b, OP_REGION_EXIT, 0, 0, 0, 0, 0);
        put_instr(&b, OP_RET, 0, 0, 0, 0, 0);

        /* fn 1(m: i64) -> void: attempts to exit caller's region m! */
        put_u32(&b, 1); put_u16(&b, 1); put_u8(&b, TY_VOID); put_u8(&b, 0);
        put_u8(&b, TY_I64);
        put_u32(&b, NO_SHADOW); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
        put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
        put_u32(&b, 2);
        put_instr(&b, OP_REGION_EXIT, 0, 0, 0, 0, 0);
        put_instr(&b, OP_RET, 0, 0, 0, 0, 0);

        stag_vm_module_t *mod = NULL;
        char *err = NULL;
        assert(stag_vm_load(b.data, b.len, &mod, &err) == STAG_VM_OK);
        free(b.data);
        stag_rt_t *rt = stag_rt_init();
        assert(stag_vm_init(mod, rt) == STAG_VM_OK);
        assert(stag_vm_run_entry(mod, NULL, NULL) == STAG_VM_ERR_RUNTIME);
        assert(rt->depth == 0 && rt->shadow.frame == NULL && rt->handler == NULL);
        stag_rt_destroy(rt);
        stag_vm_destroy(mod);
    }

    puts("  [ok] H4 4k non-tail recursion & M4 cross-frame OP_REGION_EXIT guard");
}

/* ============================================================================
 * 15. Assembly ABI Trampoline: FP-first, Alternating, & 8-GPR + 8-FPR (16 args)
 * ============================================================================ */

static double host_fp_first(double d, int64_t i) {
    return d * 10.0 + (double)i;
}

static double host_alternating(float f0, int8_t s8, double d1, int16_t s16,
                               int32_t i32, float f2, void *p, double d3) {
    int64_t pv = *(const int64_t *)p;
    return (double)f0 + (double)s8 + d1 + (double)s16 + (double)i32 + (double)f2 + (double)pv + d3;
}

static double host_8gpr_8fpr(int64_t g0, double f0, int64_t g1, float f1,
                             int64_t g2, double f2, int64_t g3, float f3,
                             int64_t g4, double f4, int64_t g5, float f5,
                             int64_t g6, double f6, int64_t g7, float f7) {
    double gs = (double)(g0 * 1 + g1 * 2 + g2 * 3 + g3 * 4 +
                         g4 * 5 + g5 * 6 + g6 * 7 + g7 * 8);
    double fs = f0 * 1.0 + (double)f1 * 2.0 + f2 * 3.0 + (double)f3 * 4.0 +
                f4 * 5.0 + (double)f5 * 6.0 + f6 * 7.0 + (double)f7 * 8.0;
    return gs + fs;
}

static void test_ffi_trampoline_full_abi(void) {
    static int64_t pointed_val = 50000;

    buf_t b = {0};
    put_header(&b, 0, 1, 0);
    put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 3); /* 3 externs */

    /* extern 0: host_fp_first(f64, i64) -> f64 */
    put_u32(&b, 13); put_bytes(&b, "host_fp_first", 13);
    put_u8(&b, 2); put_u8(&b, ABI_PLAIN_F64); put_u8(&b, 0);
    put_u8(&b, ABI_PLAIN_F64); put_u8(&b, ABI_PLAIN_I64);

    /* extern 1: host_alternating(f32, s8, f64, s16, i32, f32, ptr, f64) -> f64 */
    put_u32(&b, 16); put_bytes(&b, "host_alternating", 16);
    put_u8(&b, 8); put_u8(&b, ABI_PLAIN_F64); put_u8(&b, 0);
    put_u8(&b, ABI_PLAIN_F32);
    put_u8(&b, ABI_SIGNED_I8);
    put_u8(&b, ABI_PLAIN_F64);
    put_u8(&b, ABI_SIGNED_I16);
    put_u8(&b, ABI_PLAIN_I32);
    put_u8(&b, ABI_PLAIN_F32);
    put_u8(&b, ABI_PLAIN_PTR_RAW);
    put_u8(&b, ABI_PLAIN_F64);

    /* extern 2: host_8gpr_8fpr(8 gprs + 8 fprs interleaved) -> f64 */
    put_u32(&b, 14); put_bytes(&b, "host_8gpr_8fpr", 14);
    put_u8(&b, 16); put_u8(&b, ABI_PLAIN_F64); put_u8(&b, 0);
    for (int k = 0; k < 4; ++k) {
        put_u8(&b, ABI_PLAIN_I64);
        put_u8(&b, ABI_PLAIN_F64);
        put_u8(&b, ABI_PLAIN_I64);
        put_u8(&b, ABI_PLAIN_F32);
    }

    put_u32(&b, 1); /* 1 fn */
    double d_vals[4] = {1.5, 2.5, 3.5, 4.5};
    float f_vals[4] = {0.5f, 1.5f, 2.5f, 3.5f};
    uint64_t d_bits[4];
    uint32_t f_bits[4];
    for (int k = 0; k < 4; ++k) {
        memcpy(&d_bits[k], &d_vals[k], 8);
        memcpy(&f_bits[k], &f_vals[k], 4);
    }

    /* Regs:
       0..3: d_vals[0..3]
       4..7: f_vals[0..3]
       8..15: g0..g7 = 1..8
       16: s8 = -7 (0xf9), 17: s16 = -300 (0xfed4), 18: i32 = -10000
       19: &pointed_val
       20: r0, 21: r1, 22: r2, 23: sum_f, 24: sum_i */
    put_u32(&b, 25); put_u16(&b, 0); put_u8(&b, TY_I32); put_u8(&b, 0);
    put_u32(&b, NO_SHADOW); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    /* consts: 0..3 = d_bits[0..3], 4 = &pointed_val */
    put_u32(&b, 5);
    for (int k = 0; k < 4; ++k) put_u64(&b, d_bits[k]);
    put_u64(&b, (uint64_t)(uintptr_t)&pointed_val);

    /* arg_pool:
       [0..1]:   0, 14 (d_vals[0]=1.5, g6=7) -> 15 + 7 = 22
       [2..9]:   4, 16, 1, 17, 18, 5, 19, 2 -> 0.5 - 7 + 2.5 - 300 - 10000 + 1.5 + 50000 + 3.5 = 39701
       [10..25]: 8,0, 9,4, 10,1, 11,5, 12,2, 13,6, 14,3, 15,7 */
    put_u32(&b, 26);
    put_u32(&b, 0); put_u32(&b, 14);
    put_u32(&b, 4); put_u32(&b, 16); put_u32(&b, 1); put_u32(&b, 17);
    put_u32(&b, 18); put_u32(&b, 5); put_u32(&b, 19); put_u32(&b, 2);
    for (uint32_t k = 0; k < 4; ++k) {
        put_u32(&b, 8 + 2 * k);     put_u32(&b, k);
        put_u32(&b, 8 + 2 * k + 1); put_u32(&b, 4 + k);
    }
    put_u8(&b, TY_F64); put_u8(&b, TY_I64);
    put_u8(&b, TY_F32); put_u8(&b, TY_I8); put_u8(&b, TY_F64); put_u8(&b, TY_I16);
    put_u8(&b, TY_I32); put_u8(&b, TY_F32); put_u8(&b, TY_PTR_RAW); put_u8(&b, TY_F64);
    for (uint32_t k = 0; k < 4; ++k) {
        put_u8(&b, TY_I64); put_u8(&b, TY_F64);
        put_u8(&b, TY_I64); put_u8(&b, TY_F32);
    }

    put_u32(&b, 0); /* switches */
    put_u32(&b, 27);
    for (uint32_t k = 0; k < 4; ++k) put_instr(&b, OP_CONST64, 0, 0, k, k, 0);
    for (uint32_t k = 0; k < 4; ++k) put_instr(&b, OP_CONST32, 4, 0, 4 + k, f_bits[k], 0);
    for (uint32_t k = 0; k < 8; ++k) put_instr(&b, OP_CONST32, 8, 0, 8 + k, k + 1, 0);
    put_instr(&b, OP_CONST32, 1, 0, 16, (uint32_t)(uint8_t)(int8_t)-7, 0);
    put_instr(&b, OP_CONST32, 2, 0, 17, (uint32_t)(uint16_t)(int16_t)-300, 0);
    put_instr(&b, OP_CONST32, 4, 0, 18, (uint32_t)(int32_t)-10000, 0);
    put_instr(&b, OP_CONST64, 0, 0, 19, 4, 0);
    put_instr(&b, OP_EXTERN_C_CALL, 1, 2, 20, 0, 0);
    put_instr(&b, OP_EXTERN_C_CALL, 1, 8, 21, 1, 2);
    put_instr(&b, OP_EXTERN_C_CALL, 1, 16, 22, 2, 10);
    put_instr(&b, OP_FBINOP, FBIN_ADD, 8, 23, 20, 21);
    put_instr(&b, OP_FBINOP, FBIN_ADD, 8, 23, 23, 22);
    put_instr(&b, OP_CAST, CAST_FPTOSI, (8 << 8) | 4, 24, 23, 0);
    put_instr(&b, OP_RET, 1, 0, 0, 24, 0);

    stag_vm_module_t *mod = NULL;
    char *err = NULL;
    assert(stag_vm_load(b.data, b.len, &mod, &err) == STAG_VM_OK);
    free(b.data);

    void *p0 = NULL, *p1 = NULL, *p2 = NULL;
    double (*f0)(double, int64_t) = host_fp_first;
    double (*f1)(float, int8_t, double, int16_t, int32_t, float, void *, double) = host_alternating;
    double (*f2)(int64_t, double, int64_t, float, int64_t, double, int64_t, float,
                 int64_t, double, int64_t, float, int64_t, double, int64_t, float) = host_8gpr_8fpr;
    memcpy(&p0, &f0, sizeof p0);
    memcpy(&p1, &f1, sizeof p1);
    memcpy(&p2, &f2, sizeof p2);
    assert(stag_vm_register_extern(mod, "host_fp_first", p0) == STAG_VM_OK);
    assert(stag_vm_register_extern(mod, "host_alternating", p1) == STAG_VM_OK);
    assert(stag_vm_register_extern(mod, "host_8gpr_8fpr", p2) == STAG_VM_OK);

    stag_rt_t *rt = stag_rt_init();
    assert(stag_vm_init(mod, rt) == STAG_VM_OK);
    int32_t rc = 0;
    assert(stag_vm_run_entry(mod, NULL, &rc) == STAG_VM_OK);

    double e0 = host_fp_first(d_vals[0], 7);
    double e1 = host_alternating(f_vals[0], -7, d_vals[1], -300, -10000, f_vals[1], &pointed_val, d_vals[2]);
    double e2 = host_8gpr_8fpr(1, d_vals[0], 2, f_vals[0], 3, d_vals[1], 4, f_vals[1],
                               5, d_vals[2], 6, f_vals[2], 7, d_vals[3], 8, f_vals[3]);
    assert(rc == (int32_t)(e0 + e1 + e2));

    stag_rt_destroy(rt);
    stag_vm_destroy(mod);
    puts("  [ok] assembly ABI trampoline (FP-first, alternating narrow/ptr/FP, 8-GPR + 8-FPR)");
}

/* ============================================================================
 * 16. Conflict-Free Per-Runtime Pointer Registration & Mutator/Busy Guards
 * ============================================================================ */

typedef struct {
    stag_vm_module_t *mod;
    void *stub_ptr;
    void *native_ptr;
    stag_vm_status_t set_st;
    stag_vm_status_t tier_st;
    stag_vm_status_t call_st;
} wrong_thread_arg_t;

static void *wrong_thread_worker(void *arg) {
    wrong_thread_arg_t *w = (wrong_thread_arg_t *)arg;
    w->set_st = stag_vm_set_fn_code_ptr(w->mod, 1, w->stub_ptr);
    w->tier_st = stag_vm_tier_up_fn(w->mod, 1, w->native_ptr);
    w->call_st = stag_vm_call(w->mod, 0, 0, NULL, NULL, NULL);
    return NULL;
}

typedef struct {
    stag_vm_module_t *mod;
    void *stub_ptr;
    void *native_ptr;
    stag_vm_status_t set_st;
    stag_vm_status_t tier_st;
    int seen;
} busy_cp_ctx_t;

static void busy_checkpoint_cb(void *ctx, int64_t id) {
    (void)id;
    busy_cp_ctx_t *b = (busy_cp_ctx_t *)ctx;
    b->seen++;
    b->set_st = stag_vm_set_fn_code_ptr(b->mod, 1, b->stub_ptr);
    b->tier_st = stag_vm_tier_up_fn(b->mod, 1, b->native_ptr);
}

static buf_t make_two_fn_checkpoint_mod(void) {
    buf_t b = {0};
    put_header(&b, 0, 0, 0);
    put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 3); /* fn 0 (entry), fn 1, fn 2 */
    /* fn 0: checkpoint(1); ret */
    put_u32(&b, 1); put_u16(&b, 0); put_u8(&b, TY_VOID); put_u8(&b, 0);
    put_u32(&b, NO_SHADOW); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 3);
    put_instr(&b, OP_CONST32, 8, 0, 0, 1, 0);
    put_instr(&b, OP_CHECKPOINT, 0, 0, 0, 0, 0);
    put_instr(&b, OP_RET, 0, 0, 0, 0, 0);
    /* fn 1, fn 2: void() { ret } */
    for (int f = 0; f < 2; ++f) {
        put_u32(&b, 0); put_u16(&b, 0); put_u8(&b, TY_VOID); put_u8(&b, 0);
        put_u32(&b, NO_SHADOW); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
        put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
        put_u32(&b, 1);
        put_instr(&b, OP_RET, 0, 0, 0, 0, 0);
    }
    return b;
}

static void test_pointer_conflicts_and_mutator_guards(void) {
    buf_t ba = make_two_fn_checkpoint_mod();
    buf_t bb = make_two_fn_checkpoint_mod();
    buf_t bc = make_two_fn_checkpoint_mod();

    stag_vm_module_t *mod_a = NULL, *mod_b = NULL, *mod_c = NULL;
    char *err = NULL;
    assert(stag_vm_load(ba.data, ba.len, &mod_a, &err) == STAG_VM_OK);
    assert(stag_vm_load(bb.data, bb.len, &mod_b, &err) == STAG_VM_OK);
    assert(stag_vm_load(bc.data, bc.len, &mod_c, &err) == STAG_VM_OK);
    free(ba.data);
    free(bb.data);
    free(bc.data);

    int stub1 = 0, stub2 = 0, stub3 = 0, native1 = 0, native2 = 0;
    void *def_a0 = stag_vm_fn_code_ptr(mod_a, 0);
    void *def_a1 = stag_vm_fn_code_ptr(mod_a, 1);

    /* Same-module conflicts (pre-init) */
    assert(stag_vm_set_fn_code_ptr(mod_a, 1, &stub1) == STAG_VM_OK);
    assert(stag_vm_set_fn_code_ptr(mod_a, 2, &stub1) == STAG_VM_ERR_INVALID_ARG);
    assert(stag_vm_set_fn_code_ptr(mod_a, 2, def_a1) == STAG_VM_ERR_INVALID_ARG);
    assert(stag_vm_tier_up_fn(mod_a, 1, &stub1) == STAG_VM_ERR_INVALID_ARG);
    assert(stag_vm_tier_up_fn(mod_a, 2, &stub1) == STAG_VM_ERR_INVALID_ARG);
    assert(stag_vm_tier_up_fn(mod_a, 1, def_a1) == STAG_VM_ERR_INVALID_ARG);
    assert(stag_vm_tier_up_fn(mod_a, 2, &native1) == STAG_VM_OK);
    assert(stag_vm_set_fn_code_ptr(mod_a, 1, &native1) == STAG_VM_ERR_INVALID_ARG);

    stag_rt_t *rt = stag_rt_init();
    assert(stag_vm_init(mod_a, rt) == STAG_VM_OK);
    assert(stag_vm_init(mod_b, rt) == STAG_VM_OK);

    /* Cross-module conflicts on same rt */
    assert(stag_vm_set_fn_code_ptr(mod_b, 1, &stub1) == STAG_VM_ERR_INVALID_ARG);
    assert(stag_vm_set_fn_code_ptr(mod_b, 1, def_a0) == STAG_VM_ERR_INVALID_ARG);
    assert(stag_vm_set_fn_code_ptr(mod_b, 1, &native1) == STAG_VM_ERR_INVALID_ARG);
    assert(stag_vm_tier_up_fn(mod_b, 1, &stub1) == STAG_VM_ERR_INVALID_ARG);
    assert(stag_vm_tier_up_fn(mod_b, 1, def_a0) == STAG_VM_ERR_INVALID_ARG);
    assert(stag_vm_set_fn_code_ptr(mod_b, 1, &stub2) == STAG_VM_OK);

    /* Retired stub stays reserved for module lifetime: tiering up mod_a fn 1
       from &stub1 to &native2 must keep &stub1 reserved on mod_a and mod_b! */
    assert(stag_vm_tier_up_fn(mod_a, 1, &native2) == STAG_VM_OK);
    assert(stag_vm_set_fn_code_ptr(mod_a, 2, &stub1) == STAG_VM_ERR_INVALID_ARG);
    assert(stag_vm_set_fn_code_ptr(mod_b, 2, &stub1) == STAG_VM_ERR_INVALID_ARG);
    assert(stag_vm_tier_up_fn(mod_b, 2, &stub1) == STAG_VM_ERR_INVALID_ARG);

    /* Pre-init conflict caught during stag_vm_init without touching rt */
    assert(stag_vm_set_fn_code_ptr(mod_c, 1, &stub1) == STAG_VM_OK);
    assert(stag_vm_init(mod_c, rt) == STAG_VM_ERR_INVALID_ARG);

    /* Active-execution busy guard via checkpoint hook */
    busy_cp_ctx_t bctx = {mod_a, &stub3, &native2, STAG_VM_OK, STAG_VM_OK, 0};
    stag_vm_set_checkpoint_hook(mod_a, busy_checkpoint_cb, &bctx);
    assert(stag_vm_run_entry(mod_a, NULL, NULL) == STAG_VM_OK);
    assert(bctx.seen == 1);
    assert(bctx.set_st == STAG_VM_ERR_BUSY);
    assert(bctx.tier_st == STAG_VM_ERR_BUSY);

    /* Wrong-thread guard */
    wrong_thread_arg_t w = {mod_a, &stub3, &native2, STAG_VM_OK, STAG_VM_OK, STAG_VM_OK};
    stag_thread_t th;
    assert(stag_thread_create(&th, wrong_thread_worker, &w) == 0);
    assert(stag_thread_join(th) == 0);
    assert(w.set_st == STAG_VM_ERR_INVALID_ARG);
    assert(w.tier_st == STAG_VM_ERR_INVALID_ARG);
    assert(w.call_st == STAG_VM_ERR_INVALID_ARG);

    stag_rt_destroy(rt);
    stag_vm_destroy(mod_a);
    stag_vm_destroy(mod_b);
    stag_vm_destroy(mod_c);
    puts("  [ok] conflict-free per-rt pointer registration, busy & wrong-thread guards");
}

/* ============================================================================
 * 17. Same-Frame OP_REGION_EXIT Below Active Handler + Call-Depth Limit
 * ============================================================================ */

static void test_same_frame_region_exit_and_depth_limit(void) {
    /* 1. Enter region -> push/setjmp exn handler -> exit that region -> STAG_VM_ERR_RUNTIME! */
    {
        buf_t b = {0};
        put_header(&b, 0, 0, 0);
        put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
        put_u32(&b, 1);
        uint64_t hdr = stag_header_inline(1, 0);
        put_u32(&b, 5); put_u16(&b, 0); put_u8(&b, TY_VOID); put_u8(&b, 0);
        put_u32(&b, NO_SHADOW); put_u32(&b, 0); put_u32(&b, 0);
        put_u32(&b, 1); /* 1 exn slot */
        put_u32(&b, 1); put_u64(&b, hdr);
        put_u32(&b, 0); put_u32(&b, 0);
        put_u32(&b, 10);
        /* 0 */ put_instr(&b, OP_REGION_ENTER, 0, 0, 0, 0, 0);
        /* 1 */ put_instr(&b, OP_EXN_PUSH, 0, 0, 0, 0, 0);
        /* 2 */ put_instr(&b, OP_EXN_SETJMP, 0, 0, 1, 0, 0);
        /* 3 */ put_instr(&b, OP_BR, 0, 0, 1, 8, 4);
        /* 4 */ put_instr(&b, OP_REGION_EXIT, 0, 0, 0, 0, 0); /* illegal: below handler! */
        /* 5 */ put_instr(&b, OP_CONST64, 0, 0, 2, 0, 0);
        /* 6 */ put_instr(&b, OP_GC_ALLOC, 0, 0, 3, 2, 0);
        /* 7 */ put_instr(&b, OP_RAISE, 0, 0, 0, 3, 0);
        /* 8 */ put_instr(&b, OP_TAKE_PENDING_EXN, 0, 0, 4, 0, 0);
        /* 9 */ put_instr(&b, OP_RET, 0, 0, 0, 0, 0);

        stag_vm_module_t *mod = NULL;
        char *err = NULL;
        assert(stag_vm_load(b.data, b.len, &mod, &err) == STAG_VM_OK);
        free(b.data);
        stag_rt_t *rt = stag_rt_init();
        assert(stag_vm_init(mod, rt) == STAG_VM_OK);
        assert(stag_vm_run_entry(mod, NULL, NULL) == STAG_VM_ERR_RUNTIME);
        assert(rt->depth == 0 && rt->handler == NULL && rt->shadow.frame == NULL);
        assert(stag_rt_gc_check_invariants(rt));
        stag_rt_destroy(rt);
        stag_vm_destroy(mod);
    }

    /* 2. Runaway non-tail recursion (20,000 > VM_MAX_CALL_DEPTH) returns STAG_VM_ERR_STACK_OVERFLOW */
    {
        buf_t b = {0};
        put_header(&b, 0, 1, 1);
        put_u64(&b, 1); put_u64(&b, 1); put_u32(&b, 1); put_u64(&b, 1); /* 1-word shadow desc */
        put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
        put_u32(&b, 2);

        /* fn 0() -> i32: call fn 1(20000) */
        put_u32(&b, 3); put_u16(&b, 0); put_u8(&b, TY_I32); put_u8(&b, 0);
        put_u32(&b, NO_SHADOW); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
        put_u32(&b, 1); put_u64(&b, 20000);
        put_u32(&b, 1); put_u32(&b, 0); put_u8(&b, TY_I64);
        put_u32(&b, 0);
        put_u32(&b, 4);
        put_instr(&b, OP_CONST64, 0, 0, 0, 0, 0);
        put_instr(&b, OP_DIRECT_CALL, 1, 1, 1, 1, 0);
        put_instr(&b, OP_CAST, CAST_TRUNC, (8 << 8) | 4, 2, 1, 0);
        put_instr(&b, OP_RET, 1, 0, 0, 2, 0);

        /* fn 1(n: i64) -> i64: enters region, pushes shadow, recurses non-tail */
        put_u32(&b, 8); put_u16(&b, 1); put_u8(&b, TY_I64); put_u8(&b, 0);
        put_u8(&b, TY_I64);
        put_u32(&b, 0); /* shadow frame */
        put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
        put_u32(&b, 2); put_u64(&b, 0); put_u64(&b, 1);
        put_u32(&b, 1); put_u32(&b, 4); put_u8(&b, TY_I64);
        put_u32(&b, 0);
        put_u32(&b, 12);
        /* 0  */ put_instr(&b, OP_REGION_ENTER, 0, 0, 7, 0, 0);
        /* 1  */ put_instr(&b, OP_CONST64, 0, 0, 1, 0, 0);
        /* 2  */ put_instr(&b, OP_ICMP, ICMP_EQ, 8, 2, 0, 1);
        /* 3  */ put_instr(&b, OP_BR, 0, 0, 2, 4, 6);
        /* 4  */ put_instr(&b, OP_REGION_EXIT, 0, 0, 0, 7, 0);
        /* 5  */ put_instr(&b, OP_RET, 1, 0, 0, 1, 0);
        /* 6  */ put_instr(&b, OP_CONST64, 0, 0, 3, 1, 0);
        /* 7  */ put_instr(&b, OP_BINOP, BIN_SUB, 8, 4, 0, 3);
        /* 8  */ put_instr(&b, OP_DIRECT_CALL, 1, 1, 5, 1, 0);
        /* 9  */ put_instr(&b, OP_BINOP, BIN_ADD, 8, 6, 5, 3);
        /* 10 */ put_instr(&b, OP_REGION_EXIT, 0, 0, 0, 7, 0);
        /* 11 */ put_instr(&b, OP_RET, 1, 0, 0, 6, 0);

        stag_vm_module_t *mod = NULL;
        char *err = NULL;
        assert(stag_vm_load(b.data, b.len, &mod, &err) == STAG_VM_OK);
        free(b.data);
        stag_rt_t *rt = stag_rt_init();
        assert(stag_vm_init(mod, rt) == STAG_VM_OK);
        int32_t rc = -1;
        assert(stag_vm_run_entry(mod, NULL, &rc) == STAG_VM_ERR_STACK_OVERFLOW);
        assert(rt->depth == 0 && rt->handler == NULL && rt->shadow.frame == NULL);
        stag_rt_collect(rt);
        assert(stag_rt_gc_check_invariants(rt));
        stag_rt_destroy(rt);
        stag_vm_destroy(mod);
    }

    /* 3. Repeated caught deep exceptions (50 x 500 = 25,000 frames > 16,384) restore call_depth */
    {
        buf_t b = {0};
        put_header(&b, 0, 1, 0);
        put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
        put_u32(&b, 2);

        /* fn 0() -> i32: loop 50 times: push/setjmp, call fn 1(500) which raises, catch & continue */
        put_u32(&b, 8); put_u16(&b, 0); put_u8(&b, TY_I32); put_u8(&b, 0);
        put_u32(&b, NO_SHADOW); put_u32(&b, 0); put_u32(&b, 0);
        put_u32(&b, 1); /* 1 exn slot */
        put_u32(&b, 3); put_u64(&b, 50); put_u64(&b, 500); put_u64(&b, 1);
        put_u32(&b, 1); put_u32(&b, 1); put_u8(&b, TY_I64);
        put_u32(&b, 0);
        put_u32(&b, 16);
        /* 0  */ put_instr(&b, OP_CONST64, 0, 0, 0, 0, 0);       /* r0 = 50 (iters) */
        /* 1  */ put_instr(&b, OP_CONST64, 0, 0, 1, 1, 0);       /* r1 = 500 (depth) */
        /* 2  */ put_instr(&b, OP_CONST64, 0, 0, 2, 2, 0);       /* r2 = 1 */
        /* 3  */ put_instr(&b, OP_CONST32, 8, 0, 3, 0, 0);       /* r3 = 0 */
        /* 4  */ put_instr(&b, OP_ICMP, ICMP_EQ, 8, 4, 0, 3);    /* loop: r0 == 0? */
        /* 5  */ put_instr(&b, OP_BR, 0, 0, 4, 14, 6);
        /* 6  */ put_instr(&b, OP_EXN_PUSH, 0, 0, 0, 0, 0);
        /* 7  */ put_instr(&b, OP_EXN_SETJMP, 0, 0, 5, 0, 0);
        /* 8  */ put_instr(&b, OP_BR, 0, 0, 5, 11, 9);
        /* 9  */ put_instr(&b, OP_DIRECT_CALL, 0, 1, 0, 1, 0);   /* raises at depth 500 */
        /* 10 */ put_instr(&b, OP_EXN_POP, 0, 0, 0, 0, 0);
        /* 11 */ put_instr(&b, OP_TAKE_PENDING_EXN, 0, 0, 6, 0, 0);
        /* 12 */ put_instr(&b, OP_BINOP, BIN_SUB, 8, 0, 0, 2);   /* r0 -= 1 */
        /* 13 */ put_instr(&b, OP_JMP, 0, 0, 0, 4, 0);
        /* 14 */ put_instr(&b, OP_CONST32, 4, 0, 7, 50, 0);
        /* 15 */ put_instr(&b, OP_RET, 1, 0, 0, 7, 0);

        /* fn 1(n: i64) -> void: if n == 0 raise else call fn 1(n - 1) */
        uint64_t hdr = stag_header_inline(1, 0);
        put_u32(&b, 6); put_u16(&b, 1); put_u8(&b, TY_VOID); put_u8(&b, 0);
        put_u8(&b, TY_I64);
        put_u32(&b, NO_SHADOW); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
        put_u32(&b, 3); put_u64(&b, 0); put_u64(&b, 1); put_u64(&b, hdr);
        put_u32(&b, 1); put_u32(&b, 4); put_u8(&b, TY_I64);
        put_u32(&b, 0);
        put_u32(&b, 10);
        /* 0 */ put_instr(&b, OP_CONST64, 0, 0, 1, 0, 0);
        /* 1 */ put_instr(&b, OP_ICMP, ICMP_EQ, 8, 2, 0, 1);
        /* 2 */ put_instr(&b, OP_BR, 0, 0, 2, 3, 6);
        /* 3 */ put_instr(&b, OP_CONST64, 0, 0, 3, 2, 0);
        /* 4 */ put_instr(&b, OP_GC_ALLOC, 0, 0, 5, 3, 0);
        /* 5 */ put_instr(&b, OP_RAISE, 0, 0, 0, 5, 0);
        /* 6 */ put_instr(&b, OP_CONST64, 0, 0, 3, 1, 0);
        /* 7 */ put_instr(&b, OP_BINOP, BIN_SUB, 8, 4, 0, 3);
        /* 8 */ put_instr(&b, OP_DIRECT_CALL, 0, 1, 0, 1, 0);
        /* 9 */ put_instr(&b, OP_RET, 0, 0, 0, 0, 0);

        stag_vm_module_t *mod = NULL;
        char *err = NULL;
        assert(stag_vm_load(b.data, b.len, &mod, &err) == STAG_VM_OK);
        free(b.data);
        stag_rt_t *rt = stag_rt_init();
        assert(stag_vm_init(mod, rt) == STAG_VM_OK);
        int32_t rc = 0;
        assert(stag_vm_run_entry(mod, NULL, &rc) == STAG_VM_OK);
        assert(rc == 50);
        assert(rt->depth == 0 && rt->handler == NULL && rt->shadow.frame == NULL);
        stag_rt_destroy(rt);
        stag_vm_destroy(mod);
    }

    puts("  [ok] same-frame OP_REGION_EXIT guard, call-depth limit & exn depth restore");
}

/* ============================================================================
 * 18. Nested Native-Hook Re-Entry + Uncaught Rethrow into Outer VM Handler
 * ============================================================================ */

typedef struct {
    stag_vm_module_t *mod;
    void *expected_callee;
    int calls;
} nested_reentry_ctx_t;

static stag_vm_status_t nested_reentry_hook(void *ctx, stag_rt_t *rt, void *callee,
                                            uint32_t argc, const uint64_t *args,
                                            const uint8_t *arg_tys, uint8_t ret_ty,
                                            uint64_t *ret_out) {
    (void)rt;
    (void)args;
    (void)arg_tys;
    (void)ret_out;
    nested_reentry_ctx_t *nc = (nested_reentry_ctx_t *)ctx;
    assert(callee == nc->expected_callee);
    assert(argc == 0u && ret_ty == TY_VOID);
    nc->calls++;
    /* Re-enter stag_vm_call on fn 1, which raises an uncaught exception.
       Inner stag_vm_call must clean up its ctx, decrement vm_rt_exec_depth,
       and re-raise directly into the outer VM frame's Exn_setjmp handler! */
    (void)stag_vm_call(nc->mod, 1, 0, NULL, NULL, NULL);
    abort(); /* unreachable: fn 1 always raises */
}

static void test_nested_reentry_exn_rethrow(void) {
    static int native_hook_marker = 0;

    buf_t b = {0};
    put_header(&b, 0, 1, 1);
    put_u64(&b, 1); put_u64(&b, 1); put_u32(&b, 1); put_u64(&b, 1); /* 1-word shadow desc */
    put_u32(&b, 0); /* array descs */
    put_u32(&b, 0); /* statics */
    put_u32(&b, 0); /* globals */
    put_u32(&b, 1); /* 1 user exn */
    put_u32(&b, 12); put_bytes(&b, "Test.Reenter", 12);
    put_u32(&b, 0); /* externs */
    put_u32(&b, 2); /* fn 0 (outer entry), fn 1 (inner raiser) */

    /* fn 0() -> i32:
       r0 = region_enter
       exn_push 0; r1 = exn_setjmp 0; if r1 != 0 goto catch
       r2 = &native_hook_marker; indirect_call r2()
       exn_pop 0; region_exit r0; ret 111 (wrong)
     catch:
       r3 = take_pending_exn (rooted at shadow word 0)
       r4 = load64 [r3 + 0]; r5 = exn_tag 0; r6 = (r4 == r5)
       region_exit r0
       if r6 != 0 ret 777 else ret 222 */
    put_u32(&b, 9); put_u16(&b, 0); put_u8(&b, TY_I32); put_u8(&b, 0);
    put_u32(&b, 0); /* shadow desc 0 */
    put_u32(&b, 1); put_u32(&b, 3); put_u32(&b, 0); /* r3 rooted */
    put_u32(&b, 0); /* stack slots */
    put_u32(&b, 1); /* 1 exn slot */
    put_u32(&b, 1); put_u64(&b, (uint64_t)(uintptr_t)&native_hook_marker);
    put_u32(&b, 0); /* arg_pool */
    put_u32(&b, 0); /* switches */
    put_u32(&b, 19);
    /* 0  */ put_instr(&b, OP_REGION_ENTER, 0, 0, 0, 0, 0);
    /* 1  */ put_instr(&b, OP_EXN_PUSH, 0, 0, 0, 0, 0);
    /* 2  */ put_instr(&b, OP_EXN_SETJMP, 0, 0, 1, 0, 0);
    /* 3  */ put_instr(&b, OP_BR, 0, 0, 1, 10, 4);
    /* 4  */ put_instr(&b, OP_CONST64, 0, 0, 2, 0, 0);
    /* 5  */ put_instr(&b, OP_INDIRECT_CALL, 0, 0, 0, 2, 0);
    /* 6  */ put_instr(&b, OP_EXN_POP, 0, 0, 0, 0, 0);
    /* 7  */ put_instr(&b, OP_REGION_EXIT, 0, 0, 0, 0, 0);
    /* 8  */ put_instr(&b, OP_CONST32, 4, 0, 7, 111, 0);
    /* 9  */ put_instr(&b, OP_RET, 1, 0, 0, 7, 0);
    /* 10 */ put_instr(&b, OP_TAKE_PENDING_EXN, 0, 0, 3, 0, 0);
    /* 11 */ put_instr(&b, OP_LOAD, 8, 0, 4, 3, 0);
    /* 12 */ put_instr(&b, OP_EXN_TAG, 0, 0, 5, 0, 0);
    /* 13 */ put_instr(&b, OP_ICMP, ICMP_EQ, 8, 6, 4, 5);
    /* 14 */ put_instr(&b, OP_REGION_EXIT, 0, 0, 0, 0, 0);
    /* 15 */ put_instr(&b, OP_BR, 0, 0, 6, 16, 18);
    /* 16 */ put_instr(&b, OP_CONST32, 4, 0, 8, 777, 0);
    /* 17 */ put_instr(&b, OP_RET, 1, 0, 0, 8, 0);
    /* 18 */ put_instr(&b, OP_UNREACHABLE, 0, 0, 0, 0, 0);

    /* fn 1() -> void: enters region, allocates exn block, stores tag 0, raises */
    uint64_t hdr = stag_header_inline(1, 0);
    put_u32(&b, 4); put_u16(&b, 0); put_u8(&b, TY_VOID); put_u8(&b, 0);
    put_u32(&b, 0); /* shadow desc 0 */
    put_u32(&b, 1); put_u32(&b, 2); put_u32(&b, 0); /* r2 rooted */
    put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 1); put_u64(&b, hdr);
    put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 6);
    put_instr(&b, OP_REGION_ENTER, 0, 0, 0, 0, 0);
    put_instr(&b, OP_CONST64, 0, 0, 1, 0, 0);
    put_instr(&b, OP_GC_ALLOC, 0, 0, 2, 1, 0);
    put_instr(&b, OP_EXN_TAG, 0, 0, 3, 0, 0);
    put_instr(&b, OP_STORE, 8, 0, 3, 2, 0);
    put_instr(&b, OP_RAISE, 0, 0, 0, 2, 0);

    stag_vm_module_t *mod = NULL;
    char *err = NULL;
    assert(stag_vm_load(b.data, b.len, &mod, &err) == STAG_VM_OK);
    free(b.data);

    nested_reentry_ctx_t nctx = {mod, &native_hook_marker, 0};
    stag_vm_set_native_call_hook(mod, nested_reentry_hook, &nctx);

    stag_rt_t *rt = stag_rt_init();
    assert(stag_vm_init(mod, rt) == STAG_VM_OK);

    int32_t rc = 0;
    assert(stag_vm_run_entry(mod, NULL, &rc) == STAG_VM_OK);
    assert(rc == 777 && nctx.calls == 1);
    assert(rt->depth == 0 && rt->handler == NULL && rt->shadow.frame == NULL);
    stag_rt_collect(rt);
    assert(stag_rt_gc_check_invariants(rt));

    /* Verify vm_rt_exec_depth returned to 0 (not stale after inner _longjmp escape)! */
    int post_stub = 0;
    assert(stag_vm_set_fn_code_ptr(mod, 1, &post_stub) == STAG_VM_OK);

    stag_rt_destroy(rt);
    stag_vm_destroy(mod);
    puts("  [ok] nested native-hook re-entry & uncaught exception rethrow");
}

static void test_fn_sig_and_atomic_tier_slot(void) {
    /* Module with fn 0 (entry -> void), fn 1(x: i64, y: f64) -> i64: Tier-0 returns x + 1,
       fn 2(callee: raw, x: i64, y: f64) -> i64: indirect_call callee(x, y),
       fn 3(x: i64, y: f64) -> i64: direct_call fn 1(x, y). */
    buf_t b = {0};
    put_header(&b, 0, 0, 0);
    put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 4);

    /* fn 0 */
    put_u32(&b, 0); put_u16(&b, 0); put_u8(&b, TY_VOID); put_u8(&b, 0);
    put_u32(&b, NO_SHADOW); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 1); put_instr(&b, OP_RET, 0, 0, 0, 0, 0);

    /* fn 1(x: i64, y: f64) -> i64: x + 1 */
    put_u32(&b, 4); put_u16(&b, 2); put_u8(&b, TY_I64); put_u8(&b, 0);
    put_u8(&b, TY_I64); put_u8(&b, TY_F64);
    put_u32(&b, NO_SHADOW); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 1); put_u64(&b, 1);
    put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 3);
    put_instr(&b, OP_CONST64, 0, 0, 2, 0, 0);
    put_instr(&b, OP_BINOP, BIN_ADD, 8, 3, 0, 2);
    put_instr(&b, OP_RET, 1, 0, 0, 3, 0);

    /* fn 2(callee: raw, x: i64, y: f64) -> i64 */
    put_u32(&b, 4); put_u16(&b, 3); put_u8(&b, TY_I64); put_u8(&b, 0);
    put_u8(&b, TY_PTR_RAW); put_u8(&b, TY_I64); put_u8(&b, TY_F64);
    put_u32(&b, NO_SHADOW); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 0);
    put_u32(&b, 2); put_u32(&b, 1); put_u32(&b, 2);
    put_u8(&b, TY_I64); put_u8(&b, TY_F64);
    put_u32(&b, 0);
    put_u32(&b, 2);
    put_instr(&b, OP_INDIRECT_CALL, VM_INDIRECT_HAS_DST_BIT | TY_I64, 2, 3, 0, 0);
    put_instr(&b, OP_RET, 1, 0, 0, 3, 0);

    /* fn 3(x: i64, y: f64) -> i64: direct call fn 1 */
    put_u32(&b, 3); put_u16(&b, 2); put_u8(&b, TY_I64); put_u8(&b, 0);
    put_u8(&b, TY_I64); put_u8(&b, TY_F64);
    put_u32(&b, NO_SHADOW); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 0);
    put_u32(&b, 2); put_u32(&b, 0); put_u32(&b, 1);
    put_u8(&b, TY_I64); put_u8(&b, TY_F64);
    put_u32(&b, 0);
    put_u32(&b, 2);
    put_instr(&b, OP_DIRECT_CALL, 1, 2, 2, 1, 0);
    put_instr(&b, OP_RET, 1, 0, 0, 2, 0);

    stag_vm_module_t *mod = NULL;
    char *err = NULL;
    assert(stag_vm_load(b.data, b.len, &mod, &err) == STAG_VM_OK);
    free(b.data);

    assert(stag_vm_entry_fn(mod) == 0u);
    uint16_t np = 0;
    const uint8_t *ptys = NULL;
    uint8_t rty = 0;
    assert(stag_vm_fn_sig(mod, 1, &np, &ptys, &rty));
    assert(np == 2u && ptys[0] == TY_I64 && ptys[1] == TY_F64 && rty == TY_I64);
    assert(!stag_vm_fn_sig(mod, 99, &np, &ptys, &rty));

    int stub_marker = 0, native_marker = 0;
    stag_atomic_ptr_t slot_target;
    stag_atomic_u64_t slot_calls;
    stag_atomic_ptr_init(&slot_target, NULL);
    stag_atomic_u64_init(&slot_calls, 0u);
    assert(!stag_vm_is_initialized(mod));
    assert(stag_vm_module_sig_hash(mod) != 0u);
    assert(stag_vm_set_fn_code_ptr(mod, 1, &stub_marker) == STAG_VM_OK);
    assert(stag_vm_bind_tier_slot(mod, 1, &slot_target, &slot_calls) == STAG_VM_OK);

    stag_rt_t *rt = stag_rt_init();
    assert(stag_vm_init(mod, rt) == STAG_VM_OK);
    assert(stag_vm_is_initialized(mod));

    uint64_t rv = 0;
    uint64_t args_direct[2] = {41u, 0u};
    uint64_t args_indirect[3] = {(uintptr_t)&stub_marker, 41u, 0u};
    assert(stag_vm_call(mod, 3, 2, args_direct, NULL, &rv) == STAG_VM_OK);
    assert(rv == 42u && stag_atomic_u64_load(&slot_calls) == 1u);
    assert(stag_vm_call(mod, 2, 3, args_indirect, NULL, &rv) == STAG_VM_OK);
    assert(rv == 42u && stag_atomic_u64_load(&slot_calls) == 2u);

    /* Flip atomic target to native_marker without mutating mod!
       With no hook installed, both direct & indirect calls MUST see tiered-up
       target and fail with STAG_VM_ERR_RUNTIME without incrementing slot_calls. */
    stag_atomic_ptr_store(&slot_target, &native_marker);
    assert(stag_vm_call(mod, 3, 2, args_direct, NULL, &rv) == STAG_VM_ERR_RUNTIME);
    assert(stag_vm_call(mod, 2, 3, args_indirect, NULL, &rv) == STAG_VM_ERR_RUNTIME);
    assert(stag_atomic_u64_load(&slot_calls) == 2u);

    /* Post-init interop owner claim MUST be rejected with STAG_VM_ERR_ALREADY_INIT. */
    int dummy_owner = 0;
    assert(stag_vm_claim_interop_owner(mod, &dummy_owner, rt) == STAG_VM_ERR_ALREADY_INIT);

    stag_rt_destroy(rt);
    stag_vm_destroy(mod);
    puts("  [ok] stag_vm_fn_sig & lock-free atomic stag_vm_bind_tier_slot");
}

static int64_t host_observe_ffi_depth(int64_t addend) {
    stag_rt_t *rt = stag_rt_current();
    assert(rt != NULL);
    return (int64_t)(rt->ffi_alloc_allowed ? 1 : 0) * 100 + addend;
}

static int64_t host_call_str_new_for_test(int64_t len) {
    if (len == 0) {
        (void)stag_str_new(NULL, 0);
        return 0;
    }
    stag_str_t s = stag_str_new((const uint8_t *)"ok", 2);
    return (int64_t)stag_str_len(s);
}

static int64_t host_abi0(void) { return 11; }
static int64_t host_abi1(int64_t a0) { return a0 * 3; }
static double host_abi2(int64_t a0, double a1) { return (double)a0 + a1 * 2.0; }
static double host_abi3(double a0, const int64_t *a1, float a2) {
    return a0 * 4.0 + (double)(*a1) + (double)a2 * 8.0;
}
static double host_abi4(int64_t a0, double a1, const int64_t *a2, float a3) {
    return (double)a0 + a1 * 2.0 + (double)(*a2) + (double)a3 * 4.0;
}
static double host_abi5(int64_t a0, double a1, int64_t a2, float a3, const int64_t *a4) {
    return (double)a0 + a1 * 2.0 + (double)a2 * 3.0 + (double)a3 * 4.0 + (double)(*a4);
}
static double host_abi6(double a0, int64_t a1, double a2, int64_t a3, double a4, const int64_t *a5) {
    return a0 + (double)a1 * 2.0 + a2 * 3.0 + (double)a3 * 4.0 + a4 * 5.0 + (double)(*a5);
}
static double host_abi7(int64_t a0, double a1, int64_t a2, double a3,
                        const int64_t *a4, float a5, int64_t a6) {
    return (double)a0 + a1 * 2.0 + (double)a2 * 3.0 + a3 * 4.0 +
           (double)(*a4) + (double)a5 * 6.0 + (double)a6 * 7.0;
}
static double host_abi8(double a0, float a1, int64_t a2, const int64_t *a3,
                        double a4, int64_t a5, float a6, int64_t a7) {
    return a0 + (double)a1 * 2.0 + (double)a2 * 3.0 + (double)(*a3) +
           a4 * 5.0 + (double)a5 * 6.0 + (double)a6 * 7.0 + (double)a7 * 8.0;
}
static double host_abi9(int64_t a0, double a1, int64_t a2, double a3, int64_t a4,
                        const int64_t *a5, float a6, double a7, int64_t a8) {
    return (double)a0 + a1 * 2.0 + (double)a2 * 3.0 + a3 * 4.0 + (double)a4 * 5.0 +
           (double)(*a5) + (double)a6 * 7.0 + a7 * 8.0 + (double)a8 * 9.0;
}
static double host_abi10(double a0, int64_t a1, float a2, const int64_t *a3, int64_t a4,
                         double a5, int64_t a6, float a7, double a8, int64_t a9) {
    return a0 + (double)a1 * 2.0 + (double)a2 * 3.0 + (double)(*a3) + (double)a4 * 5.0 +
           a5 * 6.0 + (double)a6 * 7.0 + (double)a7 * 8.0 + a8 * 9.0 + (double)a9 * 10.0;
}

static uint64_t run_single_extern_call(const char *name,
                                       void *fn_ptr,
                                       uint8_t num_params,
                                       const uint8_t *param_abis,
                                       const uint8_t *param_tys,
                                       uint8_t ret_abi,
                                       uint8_t ret_ty,
                                       const uint64_t *arg_vals) {
    buf_t b = {0};
    put_header(&b, 0, 0, 0);
    put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 1); /* 1 extern */
    uint32_t nlen = (uint32_t)strlen(name);
    put_u32(&b, nlen); put_bytes(&b, name, nlen);
    put_u8(&b, num_params); put_u8(&b, ret_abi); put_u8(&b, 0u);
    for (uint8_t i = 0; i < num_params; ++i) put_u8(&b, param_abis[i]);

    put_u32(&b, 2); /* fn 0: entry void; fn 1: calls extern -> ret_ty */
    put_u32(&b, 0); put_u16(&b, 0); put_u8(&b, TY_VOID); put_u8(&b, 0);
    put_u32(&b, NO_SHADOW); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 1); put_instr(&b, OP_RET, 0, 0, 0, 0, 0);

    put_u32(&b, (uint32_t)num_params + 1u);
    put_u16(&b, num_params);
    put_u8(&b, ret_ty);
    put_u8(&b, 0);
    for (uint8_t i = 0; i < num_params; ++i) put_u8(&b, param_tys[i]);
    put_u32(&b, NO_SHADOW); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 0);
    put_u32(&b, num_params);
    for (uint32_t i = 0; i < num_params; ++i) put_u32(&b, i);
    for (uint32_t i = 0; i < num_params; ++i) put_u8(&b, param_tys[i]);
    put_u32(&b, 0);
    put_u32(&b, 2);
    put_instr(&b, OP_EXTERN_C_CALL, 1, num_params, num_params, 0, 0);
    put_instr(&b, OP_RET, 1, 0, 0, num_params, 0);

    stag_vm_module_t *mod = NULL;
    char *err = NULL;
    assert(stag_vm_load(b.data, b.len, &mod, &err) == STAG_VM_OK);
    free(b.data);
    if (fn_ptr) {
        assert(stag_vm_register_extern(mod, name, fn_ptr) == STAG_VM_OK);
    }
    stag_rt_t *rt = stag_rt_init();
    assert(stag_vm_init(mod, rt) == STAG_VM_OK);
    uint64_t rv = 0;
    assert(stag_vm_call(mod, 1, num_params, arg_vals, NULL, &rv) == STAG_VM_OK);
    stag_rt_destroy(rt);
    stag_vm_destroy(mod);
    return rv;
}

static uint64_t vm_f64_bits(double d) {
    uint64_t u = 0;
    memcpy(&u, &d, 8);
    return u;
}

static double vm_bits_f64(uint64_t u) {
    double d = 0.0;
    memcpy(&d, &u, 8);
    return d;
}

static uint64_t vm_f32_bits(float f) {
    uint32_t u = 0;
    memcpy(&u, &f, 4);
    return (uint64_t)u;
}

static void test_ffi_mixed_0_to_10_and_reserved_setjmp(void) {
    /* Reserved setjmp / longjmp symbols must be rejected at load time. */
    {
        uint8_t p[1] = {ABI_PLAIN_PTR_RAW};
        buf_t b1 = make_single_extern_mod_flags("setjmp", ABI_PLAIN_I32, 0u, 1, p);
        expect_load_fail(b1.data, b1.len, STAG_VM_ERR_FORMAT);
        free(b1.data);
        buf_t b2 = make_single_extern_mod_flags("longjmp", ABI_NONE, 0u, 1, p);
        expect_load_fail(b2.data, b2.len, STAG_VM_ERR_FORMAT);
        free(b2.data);
    }

    static int64_t pv = 700;
    const uint64_t p_addr = (uint64_t)(uintptr_t)&pv;
    void *fp = NULL;

    /* 0 args */
    {
        int64_t (*f)(void) = host_abi0;
        memcpy(&fp, &f, sizeof fp);
        uint64_t rv = run_single_extern_call("host_abi0", fp, 0, NULL, NULL, ABI_PLAIN_I64, TY_I64, NULL);
        assert((int64_t)rv == host_abi0());
    }
    /* 1 arg */
    {
        int64_t (*f)(int64_t) = host_abi1;
        memcpy(&fp, &f, sizeof fp);
        uint8_t abis[1] = {ABI_PLAIN_I64};
        uint8_t tys[1] = {TY_I64};
        uint64_t args[1] = {19};
        uint64_t rv = run_single_extern_call("host_abi1", fp, 1, abis, tys, ABI_PLAIN_I64, TY_I64, args);
        assert((int64_t)rv == host_abi1(19));
    }
    /* 2 args */
    {
        double (*f)(int64_t, double) = host_abi2;
        memcpy(&fp, &f, sizeof fp);
        uint8_t abis[2] = {ABI_PLAIN_I64, ABI_PLAIN_F64};
        uint8_t tys[2] = {TY_I64, TY_F64};
        uint64_t args[2] = {10, vm_f64_bits(3.5)};
        uint64_t rv = run_single_extern_call("host_abi2", fp, 2, abis, tys, ABI_PLAIN_F64, TY_F64, args);
        assert(vm_bits_f64(rv) == host_abi2(10, 3.5));
    }
    /* 3 args */
    {
        double (*f)(double, const int64_t *, float) = host_abi3;
        memcpy(&fp, &f, sizeof fp);
        uint8_t abis[3] = {ABI_PLAIN_F64, ABI_PLAIN_PTR_RAW, ABI_PLAIN_F32};
        uint8_t tys[3] = {TY_F64, TY_PTR_RAW, TY_F32};
        uint64_t args[3] = {vm_f64_bits(2.25), p_addr, vm_f32_bits(1.5f)};
        uint64_t rv = run_single_extern_call("host_abi3", fp, 3, abis, tys, ABI_PLAIN_F64, TY_F64, args);
        assert(vm_bits_f64(rv) == host_abi3(2.25, &pv, 1.5f));
    }
    /* 4 args (fills Win64 slots 0..3) */
    {
        double (*f)(int64_t, double, const int64_t *, float) = host_abi4;
        memcpy(&fp, &f, sizeof fp);
        uint8_t abis[4] = {ABI_PLAIN_I64, ABI_PLAIN_F64, ABI_PLAIN_PTR_RAW, ABI_PLAIN_F32};
        uint8_t tys[4] = {TY_I64, TY_F64, TY_PTR_RAW, TY_F32};
        uint64_t args[4] = {12, vm_f64_bits(1.5), p_addr, vm_f32_bits(2.5f)};
        uint64_t rv = run_single_extern_call("host_abi4", fp, 4, abis, tys, ABI_PLAIN_F64, TY_F64, args);
        assert(vm_bits_f64(rv) == host_abi4(12, 1.5, &pv, 2.5f));
    }
    /* 5 args (first Win64 stack arg at [rsp+32]) */
    {
        double (*f)(int64_t, double, int64_t, float, const int64_t *) = host_abi5;
        memcpy(&fp, &f, sizeof fp);
        uint8_t abis[5] = {ABI_PLAIN_I64, ABI_PLAIN_F64, ABI_PLAIN_I64, ABI_PLAIN_F32, ABI_PLAIN_PTR_RAW};
        uint8_t tys[5] = {TY_I64, TY_F64, TY_I64, TY_F32, TY_PTR_RAW};
        uint64_t args[5] = {1, vm_f64_bits(2.5), 3, vm_f32_bits(4.5f), p_addr};
        uint64_t rv = run_single_extern_call("host_abi5", fp, 5, abis, tys, ABI_PLAIN_F64, TY_F64, args);
        assert(vm_bits_f64(rv) == host_abi5(1, 2.5, 3, 4.5f, &pv));
    }
    /* 6 args */
    {
        double (*f)(double, int64_t, double, int64_t, double, const int64_t *) = host_abi6;
        memcpy(&fp, &f, sizeof fp);
        uint8_t abis[6] = {ABI_PLAIN_F64, ABI_PLAIN_I64, ABI_PLAIN_F64, ABI_PLAIN_I64, ABI_PLAIN_F64, ABI_PLAIN_PTR_RAW};
        uint8_t tys[6] = {TY_F64, TY_I64, TY_F64, TY_I64, TY_F64, TY_PTR_RAW};
        uint64_t args[6] = {vm_f64_bits(1.25), 2, vm_f64_bits(3.5), 4, vm_f64_bits(5.75), p_addr};
        uint64_t rv = run_single_extern_call("host_abi6", fp, 6, abis, tys, ABI_PLAIN_F64, TY_F64, args);
        assert(vm_bits_f64(rv) == host_abi6(1.25, 2, 3.5, 4, 5.75, &pv));
    }
    /* 7 args */
    {
        double (*f)(int64_t, double, int64_t, double, const int64_t *, float, int64_t) = host_abi7;
        memcpy(&fp, &f, sizeof fp);
        uint8_t abis[7] = {ABI_PLAIN_I64, ABI_PLAIN_F64, ABI_PLAIN_I64, ABI_PLAIN_F64,
                           ABI_PLAIN_PTR_RAW, ABI_PLAIN_F32, ABI_PLAIN_I64};
        uint8_t tys[7] = {TY_I64, TY_F64, TY_I64, TY_F64, TY_PTR_RAW, TY_F32, TY_I64};
        uint64_t args[7] = {10, vm_f64_bits(2.5), 30, vm_f64_bits(4.25), p_addr, vm_f32_bits(0.5f), 70};
        uint64_t rv = run_single_extern_call("host_abi7", fp, 7, abis, tys, ABI_PLAIN_F64, TY_F64, args);
        assert(vm_bits_f64(rv) == host_abi7(10, 2.5, 30, 4.25, &pv, 0.5f, 70));
    }
    /* 8 args */
    {
        double (*f)(double, float, int64_t, const int64_t *, double, int64_t, float, int64_t) = host_abi8;
        memcpy(&fp, &f, sizeof fp);
        uint8_t abis[8] = {ABI_PLAIN_F64, ABI_PLAIN_F32, ABI_PLAIN_I64, ABI_PLAIN_PTR_RAW,
                           ABI_PLAIN_F64, ABI_PLAIN_I64, ABI_PLAIN_F32, ABI_PLAIN_I64};
        uint8_t tys[8] = {TY_F64, TY_F32, TY_I64, TY_PTR_RAW, TY_F64, TY_I64, TY_F32, TY_I64};
        uint64_t args[8] = {vm_f64_bits(1.5), vm_f32_bits(2.5f), 3, p_addr,
                            vm_f64_bits(5.5), 6, vm_f32_bits(7.5f), 8};
        uint64_t rv = run_single_extern_call("host_abi8", fp, 8, abis, tys, ABI_PLAIN_F64, TY_F64, args);
        assert(vm_bits_f64(rv) == host_abi8(1.5, 2.5f, 3, &pv, 5.5, 6, 7.5f, 8));
    }
    /* 9 args */
    {
        double (*f)(int64_t, double, int64_t, double, int64_t, const int64_t *, float, double, int64_t) = host_abi9;
        memcpy(&fp, &f, sizeof fp);
        uint8_t abis[9] = {ABI_PLAIN_I64, ABI_PLAIN_F64, ABI_PLAIN_I64, ABI_PLAIN_F64, ABI_PLAIN_I64,
                           ABI_PLAIN_PTR_RAW, ABI_PLAIN_F32, ABI_PLAIN_F64, ABI_PLAIN_I64};
        uint8_t tys[9] = {TY_I64, TY_F64, TY_I64, TY_F64, TY_I64, TY_PTR_RAW, TY_F32, TY_F64, TY_I64};
        uint64_t args[9] = {1, vm_f64_bits(2.5), 3, vm_f64_bits(4.5), 5,
                            p_addr, vm_f32_bits(6.5f), vm_f64_bits(7.5), 9};
        uint64_t rv = run_single_extern_call("host_abi9", fp, 9, abis, tys, ABI_PLAIN_F64, TY_F64, args);
        assert(vm_bits_f64(rv) == host_abi9(1, 2.5, 3, 4.5, 5, &pv, 6.5f, 7.5, 9));
    }
    /* 10 args */
    {
        double (*f)(double, int64_t, float, const int64_t *, int64_t, double, int64_t, float, double, int64_t) = host_abi10;
        memcpy(&fp, &f, sizeof fp);
        uint8_t abis[10] = {ABI_PLAIN_F64, ABI_PLAIN_I64, ABI_PLAIN_F32, ABI_PLAIN_PTR_RAW, ABI_PLAIN_I64,
                            ABI_PLAIN_F64, ABI_PLAIN_I64, ABI_PLAIN_F32, ABI_PLAIN_F64, ABI_PLAIN_I64};
        uint8_t tys[10] = {TY_F64, TY_I64, TY_F32, TY_PTR_RAW, TY_I64,
                           TY_F64, TY_I64, TY_F32, TY_F64, TY_I64};
        uint64_t args[10] = {vm_f64_bits(1.5), 2, vm_f32_bits(3.5f), p_addr, 5,
                             vm_f64_bits(6.5), 7, vm_f32_bits(8.5f), vm_f64_bits(9.5), 10};
        uint64_t rv = run_single_extern_call("host_abi10", fp, 10, abis, tys, ABI_PLAIN_F64, TY_F64, args);
        assert(vm_bits_f64(rv) == host_abi10(1.5, 2, 3.5f, &pv, 5, 6.5, 7, 8.5f, 9.5, 10));
    }
    puts("  [ok] C FFI trampoline 0..10 mixed int/float/double/ptr args & setjmp/longjmp guard");
}

static void test_dll_symbol_lookup(const char *dll_path) {
#ifdef _WIN32
    int wlen = MultiByteToWideChar(CP_UTF8, 0, dll_path, -1, NULL, 0);
    assert(wlen > 0);
    wchar_t *wpath = (wchar_t *)malloc((size_t)wlen * sizeof(wchar_t));
    assert(wpath != NULL);
    assert(MultiByteToWideChar(CP_UTF8, 0, dll_path, -1, wpath, wlen) > 0);
    HMODULE h = LoadLibraryW(wpath);
    free(wpath);
    assert(h != NULL);
#else
    void *h = dlopen(dll_path, RTLD_NOW | RTLD_GLOBAL);
    assert(h != NULL);
#endif
    static int64_t pv = 500;
    uint8_t abis[6] = {ABI_PLAIN_I64, ABI_PLAIN_F64, ABI_PLAIN_PTR_RAW,
                       ABI_PLAIN_F32, ABI_PLAIN_I64, ABI_PLAIN_F64};
    uint8_t tys[6] = {TY_I64, TY_F64, TY_PTR_RAW, TY_F32, TY_I64, TY_F64};
    uint64_t args[6] = {10, vm_f64_bits(2.5), (uint64_t)(uintptr_t)&pv,
                        vm_f32_bits(1.5f), 20, vm_f64_bits(3.25)};
    /* fn_ptr == NULL: resolved dynamically via K32EnumProcessModules+GetProcAddress / dlsym! */
    uint64_t rv = run_single_extern_call("stag_test_dll_mix6", NULL, 6, abis, tys,
                                         ABI_PLAIN_F64, TY_F64, args);
    /* Expected: 10 + 2.5*2 + 500 + 1.5*4 + 20*5 + 3.25*8 = 10 + 5 + 500 + 6 + 100 + 26 = 647.0 */
    assert(vm_bits_f64(rv) == 647.0);
#ifdef _WIN32
    FreeLibrary(h);
#else
    dlclose(h);
#endif
    puts("  [ok] dynamic DLL/shared-library symbol lookup via LoadLibraryW/dlopen");
}

static void run_bad_noalloc_child(void) {
#ifdef _WIN32
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
#endif
    buf_t bad_call = {0};
    put_header(&bad_call, 0, 1, 0);
    put_u32(&bad_call, 0); put_u32(&bad_call, 0); put_u32(&bad_call, 0); put_u32(&bad_call, 0);
    put_u32(&bad_call, 1);
    put_u32(&bad_call, 11); put_bytes(&bad_call, "bad_noalloc", 11);
    put_u8(&bad_call, 1); put_u8(&bad_call, ABI_PLAIN_I64); put_u8(&bad_call, VM_EXTERN_NOALLOC);
    put_u8(&bad_call, ABI_PLAIN_I64);
    put_u32(&bad_call, 1);
    put_u32(&bad_call, 3); put_u16(&bad_call, 0); put_u8(&bad_call, TY_I32); put_u8(&bad_call, 0);
    put_u32(&bad_call, NO_SHADOW); put_u32(&bad_call, 0); put_u32(&bad_call, 0); put_u32(&bad_call, 0);
    put_u32(&bad_call, 1); put_u64(&bad_call, 0);
    put_u32(&bad_call, 1); put_u32(&bad_call, 0);
    put_u8(&bad_call, TY_I64);
    put_u32(&bad_call, 0);
    put_u32(&bad_call, 4);
    put_instr(&bad_call, OP_CONST64, 0, 0, 0, 0, 0);
    put_instr(&bad_call, OP_EXTERN_C_CALL, 1, 1, 1, 0, 0);
    put_instr(&bad_call, OP_CAST, CAST_TRUNC, (8 << 8) | 4, 2, 1, 0);
    put_instr(&bad_call, OP_RET, 1, 0, 0, 2, 0);

    stag_rt_t *rt = stag_rt_init();
    size_t outer_mark = stag_rt_ffi_enter(rt);
    (void)outer_mark;
    stag_vm_module_t *bmod = NULL;
    char *err = NULL;
    assert(stag_vm_load(bad_call.data, bad_call.len, &bmod, &err) == STAG_VM_OK);
    free(bad_call.data);
    void *bad_ptr = NULL;
    int64_t (*bfp)(int64_t) = host_call_str_new_for_test;
    memcpy(&bad_ptr, &bfp, sizeof bad_ptr);
    assert(stag_vm_register_extern(bmod, "bad_noalloc", bad_ptr) == STAG_VM_OK);
    assert(stag_vm_init(bmod, rt) == STAG_VM_OK);
    int32_t rc = 0;
    (void)stag_vm_run_entry(bmod, NULL, &rc);
    _exit(0);
}

static void test_noalloc_extern_and_flags(void) {
    /* Invalid extern flags and reserved stag_host_ prefix must be rejected at load time. */
    {
        uint8_t p[1] = {ABI_PLAIN_I64};
        buf_t bad = make_single_extern_mod_flags("bad_flags_fn", ABI_PLAIN_I64, 2u, 1, p);
        expect_load_fail(bad.data, bad.len, STAG_VM_ERR_FORMAT);
        free(bad.data);
        buf_t host_res = make_single_extern_mod_flags("stag_host_push_output_sink", ABI_PLAIN_I64, 0u, 1, p);
        expect_load_fail(host_res.data, host_res.len, STAG_VM_ERR_FORMAT);
        free(host_res.data);
    }
    /* Duplicate extern symbol names must be rejected at load time. */
    {
        buf_t dup = {0};
        put_header(&dup, 0, 0, 0);
        put_u32(&dup, 0); put_u32(&dup, 0); put_u32(&dup, 0); put_u32(&dup, 0);
        put_u32(&dup, 2);
        put_u32(&dup, 6); put_bytes(&dup, "dup_fn", 6);
        put_u8(&dup, 0); put_u8(&dup, ABI_NONE); put_u8(&dup, 0u);
        put_u32(&dup, 6); put_bytes(&dup, "dup_fn", 6);
        put_u8(&dup, 0); put_u8(&dup, ABI_NONE); put_u8(&dup, VM_EXTERN_NOALLOC);
        put_u32(&dup, 1);
        put_u32(&dup, 0); put_u16(&dup, 0); put_u8(&dup, TY_VOID); put_u8(&dup, 0);
        put_u32(&dup, NO_SHADOW); put_u32(&dup, 0); put_u32(&dup, 0); put_u32(&dup, 0);
        put_u32(&dup, 0); put_u32(&dup, 0); put_u32(&dup, 0);
        put_u32(&dup, 1);
        put_instr(&dup, OP_RET, 0, 0, 0, 0, 0);
        expect_load_fail(dup.data, dup.len, STAG_VM_ERR_FORMAT);
        free(dup.data);
    }
    /* Extern 0: allocating (flags=0) -> ffi_alloc_allowed == 1 => 107
       Extern 1: noalloc (flags=VM_EXTERN_NOALLOC) -> ffi_alloc_allowed == 0 => 5 */
    buf_t b = {0};
    put_header(&b, 0, 1, 0);
    put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 2);
    put_u32(&b, 10); put_bytes(&b, "obs_normal", 10);
    put_u8(&b, 1); put_u8(&b, ABI_PLAIN_I64); put_u8(&b, 0u); put_u8(&b, ABI_PLAIN_I64);
    put_u32(&b, 11); put_bytes(&b, "obs_noalloc", 11);
    put_u8(&b, 1); put_u8(&b, ABI_PLAIN_I64); put_u8(&b, VM_EXTERN_NOALLOC); put_u8(&b, ABI_PLAIN_I64);

    put_u32(&b, 1);
    put_u32(&b, 6); put_u16(&b, 0); put_u8(&b, TY_I32); put_u8(&b, 0);
    put_u32(&b, NO_SHADOW); put_u32(&b, 0); put_u32(&b, 0); put_u32(&b, 0);
    put_u32(&b, 2); put_u64(&b, 7); put_u64(&b, 5);
    put_u32(&b, 2); put_u32(&b, 0); put_u32(&b, 1);
    put_u8(&b, TY_I64); put_u8(&b, TY_I64);
    put_u32(&b, 0);
    put_u32(&b, 7);
    put_instr(&b, OP_CONST64, 0, 0, 0, 0, 0);
    put_instr(&b, OP_CONST64, 0, 0, 1, 1, 0);
    put_instr(&b, OP_EXTERN_C_CALL, 1, 1, 2, 0, 0); /* 107 */
    put_instr(&b, OP_EXTERN_C_CALL, 1, 1, 3, 1, 1); /* 5 */
    put_instr(&b, OP_BINOP, BIN_ADD, 8, 4, 2, 3);   /* 112 */
    put_instr(&b, OP_CAST, CAST_TRUNC, (8 << 8) | 4, 5, 4, 0);
    put_instr(&b, OP_RET, 1, 0, 0, 5, 0);

    stag_vm_module_t *mod = NULL;
    char *err = NULL;
    assert(stag_vm_load(b.data, b.len, &mod, &err) == STAG_VM_OK);
    free(b.data);
    void *fn_ptr = NULL;
    int64_t (*fp)(int64_t) = host_observe_ffi_depth;
    memcpy(&fn_ptr, &fp, sizeof fn_ptr);
    assert(stag_vm_register_extern(mod, "obs_normal", fn_ptr) == STAG_VM_OK);
    assert(stag_vm_register_extern(mod, "obs_noalloc", fn_ptr) == STAG_VM_OK);

    stag_rt_t *rt = stag_rt_init();
    assert(stag_vm_init(mod, rt) == STAG_VM_OK);
    int32_t exit_code = 0;
    assert(stag_vm_run_entry(mod, NULL, &exit_code) == STAG_VM_OK);
    assert(exit_code == 112);
    assert(rt->ffi_depth == 0 && !rt->ffi_alloc_allowed);

    /* Outer allocating FFI re-entering VM: outer pin must survive, inner
       allocating extern succeeds, inner noalloc extern sees ffi_alloc_allowed=0
       (112 again), and outer ffi_alloc_allowed is restored on return. */
    size_t outer_mark = stag_rt_ffi_enter(rt);
    stag_str_t outer_pin = stag_str_new((const uint8_t *)"pinned", 6);
    assert(rt->ffi_alloc_allowed);
    exit_code = 0;
    assert(stag_vm_run_entry(mod, NULL, &exit_code) == STAG_VM_OK);
    assert(exit_code == 112);
    assert(rt->ffi_alloc_allowed && rt->ffi_depth == outer_mark);
    stag_rt_collect(rt);
    assert(stag_str_len(outer_pin) == 6 && !memcmp(stag_str_data(outer_pin), "pinned", 6));

    /* Inside outer FFI -> VM re-entry, a misannotated noalloc extern calling
       stag_str_new (even with len == 0) must abort. */
    {
        fflush(stdout);
#ifdef _WIN32
        wchar_t exe[MAX_PATH];
        DWORD elen = GetModuleFileNameW(NULL, exe, MAX_PATH);
        assert(elen > 0 && elen < MAX_PATH);
        wchar_t cmd[MAX_PATH + 64];
        swprintf(cmd, sizeof cmd / sizeof cmd[0], L"\"%ls\" --child-bad-noalloc", exe);
        STARTUPINFOW si = {0};
        si.cb = sizeof si;
        PROCESS_INFORMATION pi = {0};
        assert(CreateProcessW(exe, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi));
        assert(WaitForSingleObject(pi.hProcess, INFINITE) == WAIT_OBJECT_0);
        DWORD code = 0;
        assert(GetExitCodeProcess(pi.hProcess, &code));
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        assert(code != 0);
#else
        pid_t pid = fork();
        assert(pid >= 0);
        if (pid == 0) {
            struct rlimit core = {0, 0};
            if (setrlimit(RLIMIT_CORE, &core)) _exit(2);
            run_bad_noalloc_child();
        }
        int status = 0;
        assert(waitpid(pid, &status, 0) == pid);
        assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
#endif
    }

    stag_rt_ffi_leave(rt, outer_mark);
    stag_rt_destroy(rt);
    stag_vm_destroy(mod);
    puts("  [ok] VM_EXTERN_NOALLOC, duplicate extern rejection, and suspended re-entry guard");
}

int main(int argc, char **argv) {
    if (argc == 2 && strcmp(argv[1], "--child-bad-noalloc") == 0) {
        run_bad_noalloc_child();
        return 0;
    }
    if (argc == 3 && strcmp(argv[1], "--emit-smoke-svm") == 0) {
        buf_t b = make_simple_ret42();
        FILE *f = fopen(argv[2], "wb");
        assert(f != NULL);
        assert(fwrite(b.data, 1, b.len, f) == b.len);
        fclose(f);
        free(b.data);
        return 0;
    }
    puts("Running C11 Tier-0 VM unit & stress tests...");
    test_malformed_bytecode();
    test_lifecycle_and_double_init();
    test_tail_recursion_200k();
    test_fuel_exhaustion_unwind();
    test_nested_exn_and_aligned_slots();
    test_multimodule_ffi_and_hooks(false);
    test_multimodule_ffi_and_hooks(true);
    test_uncaught_exn_to_c_handler();
    test_arith_and_nan_edge_cases();
    test_hardened_validation_regressions();
    test_exn_pairing_and_repush();
    test_ffi_mixed_abi_dispatch();
    test_tier_up_routing();
    test_pthread_multi_runtime_concurrency();
    test_deep_nontail_and_region_exit_guard();
    test_ffi_trampoline_full_abi();
    test_ffi_mixed_0_to_10_and_reserved_setjmp();
    test_pointer_conflicts_and_mutator_guards();
    test_same_frame_region_exit_and_depth_limit();
    test_nested_reentry_exn_rethrow();
    test_fn_sig_and_atomic_tier_slot();
    test_noalloc_extern_and_flags();
    if (argc == 3 && strcmp(argv[1], "--test-dll") == 0) {
        test_dll_symbol_lookup(argv[2]);
    }
    puts("All C11 Tier-0 VM unit & stress tests passed!");
    return 0;
}
