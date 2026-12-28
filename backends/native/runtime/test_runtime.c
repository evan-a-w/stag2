#define _XOPEN_SOURCE 700
#include "stag_rt_internal.h"
#include "stag_rt_symbols.h"
#include <assert.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

static void boundaries(stag_rt_t *rt) {
    assert(stag_rt_gc_alloc(rt, stag_header_bytes(0)) == stag_rt_empty_bytes());
    assert(stag_rt_gc_alloc(rt, stag_header_ptr_only(0)) == stag_rt_empty_block());
    assert(stag_rt_empty_bytes() != stag_rt_empty_block());
    assert(!stag_rt_heap_block_start(rt, (void *)4095));
    void *roots[CLASSES + 3] = {0};
    stag_rt_register_roots(rt, roots, CLASSES + 3);
    size_t words = 1;
    for (unsigned i = 0; i < CLASSES; ++i) {
        size_t n = words * 8 - 1;
        byte *p = roots[i] = stag_rt_gc_alloc(rt, stag_header_bytes(n));
        slab *s = rt->slabs;
        assert(s->cls == i);
        for (size_t offset = 0; offset < PAGE; ++offset)
            assert((offset * s->magic >> 32) == offset / s->stride);
        assert(!stag_rt_heap_block_start(rt, p - 1));
        assert(stag_rt_heap_block_start(rt, p) == p);
        assert(stag_rt_heap_block_start(rt, p + n - 1) == p);
        assert(!stag_rt_heap_block_start(rt, p + n));
        words = rt->slabs->stride / 8;
    }
    assert(words == 1025);
    for (size_t i = CLASSES; i < CLASSES + 3; ++i) {
        size_t n = (i - CLASSES + 5) * PAGE + 17;
        byte *p = roots[i] = stag_rt_gc_alloc(rt, stag_header_bytes(n));
        assert(stag_rt_heap_block_start(rt, p + PAGE) == p);
        assert(stag_rt_heap_block_start(rt, p + n - 1) == p);
        assert(!stag_rt_heap_block_start(rt, p + n));
    }
    for (unsigned i = 1; i < CLASSES + 3; i += 2) roots[i] = NULL;
    stag_rt_collect(rt);
    for (unsigned i = 0; i < CLASSES + 3; i += 2)
        assert(stag_rt_heap_block_start(rt, roots[i]) == roots[i]);
    stag_rt_unregister_roots(rt, roots);
    stag_rt_collect(rt);
    assert(!stag_rt_live_words(rt));
}

static stag_type_desc_t *descriptor(size_t n, size_t limit, uint64_t mask) {
    stag_type_desc_t *d = calloc(1, sizeof *d + ((limit + 63) / 64) * 8);
    assert(d);
    d->size_words = n;
    d->ptrdata_words = limit;
    if (limit) d->bitmap[0] = mask;
    return d;
}
static void graph(stag_rt_t *rt) {
    stag_type_desc_t *d = descriptor(70, 67, 1);
    d->bitmap[1] = 4;
    stag_array_desc_t *a = malloc(sizeof *a + 8);
    assert(a);
    *a = (stag_array_desc_t){24, 3, 2};
    a->bitmap[0] = 2;
    uint64_t h = stag_header_fixed(d);
    assert(stag_header_descriptor(h) == d);
    uint64_t *fixed = stag_rt_gc_alloc(rt, h);
    void *root = (byte *)fixed + 9;
    stag_rt_register_roots(rt, &root, 1);
    uint64_t *array = stag_rt_gc_alloc_array(rt, a, 4);
    fixed[66] = (uintptr_t)array + 8;
    assert(array[0] == 4 && stag_block_words(array) == 13);
    uint64_t *mixed = stag_rt_gc_alloc(rt, stag_header_inline(50, UINT64_C(1) << 49));
    array[11] = (uintptr_t)mixed;
    uint64_t *cycle = stag_rt_gc_alloc(rt, stag_header_ptr_only(2));
    mixed[49] = (uintptr_t)cycle;
    cycle[0] = (uintptr_t)fixed;
    cycle[1] = (uintptr_t)stag_rt_gc_alloc(rt, stag_header_bytes(9));
    fixed[0] = 4095;
    void *garbage = stag_rt_gc_alloc(rt, stag_header_bytes(10));
    mixed[0] = array[1] = fixed[69] = (uintptr_t)garbage;
    stag_rt_collect(rt);
    assert(stag_rt_live_words(rt) == 70 + 13 + 50 + 2 + 2);
    assert(!stag_rt_heap_block_start(rt, garbage));
    if (rt->debug) assert(stag_load_word(garbage) == UINT64_C(0x5555555555555555));
    stag_rt_unregister_roots(rt, &root);
    stag_rt_collect(rt);
    assert(!stag_rt_live_words(rt));
    *a = (stag_array_desc_t){3, 1, 0};
    byte *packed = stag_rt_gc_alloc_array(rt, a, 5);
    assert(stag_block_words(packed) == 3 && !stag_rt_heap_block_start(rt, packed + 23));
    stag_rt_collect(rt);
    free(a);
    free(d);
}

static void region_frames(stag_rt_t *rt) {
    stag_type_desc_t *d = descriptor(64, 64, UINT64_C(1) << 63);
    uint64_t *ancestor = stag_rt_shadow_push(rt, d);
    uintptr_t live = (uintptr_t)stag_rt_gc_alloc(rt, stag_header_bytes(8));
    ancestor[63] = live;
    uint64_t *entry_slots = stag_rt_shadow_push(rt, d);
    for (unsigned multi = 0; multi < 2; ++multi) {
        stag_region_mark_t mark = stag_rt_region_enter(rt);
        byte *local = stag_rt_region_alloc(rt, stag_header_bytes(16), 0);
        entry_slots[63] = (uintptr_t)(local + 1);
        uint64_t *child = stag_rt_shadow_push(rt, d);
        child[63] = multi
            ? (uintptr_t)stag_rt_region_alloc(rt, stag_header_bytes(PAGE), 0)
            : (uintptr_t)local;
        stag_rt_collect(rt);
        stag_rt_region_exit(rt, mark);
        assert(!entry_slots[63] && !child[63] && ancestor[63] == live);
        stag_rt_collect(rt);
        assert(stag_rt_heap_block_start(rt, (void *)live) == (void *)live);
        stag_rt_shadow_pop(rt);
    }
    stag_rt_shadow_pop(rt);
    stag_rt_shadow_pop(rt);
    free(d);
    stag_rt_collect(rt);
}

static void stacks(stag_rt_t *rt) {
    stag_type_desc_t *d = descriptor(3, 3, 5);
    uint64_t *slots = stag_rt_shadow_push(rt, d);
    byte *first = stag_rt_shadow(rt)->chunk_start;
    stag_region_mark_t outer = stag_rt_region_enter(rt);
    uint64_t *local = stag_rt_region_alloc(rt, stag_header_ptr_only(1), 0);
    slots[0] = (uintptr_t)local;
    local[0] = (uintptr_t)stag_rt_gc_alloc(rt, stag_header_bytes(8));
    void *bad = local;
    stag_rt_register_roots(rt, &bad, 1);
    assert(!stag_rt_gc_check_invariants(rt));
    stag_rt_unregister_roots(rt, &bad);
    stag_region_mark_t inner = stag_rt_region_enter(rt);
    byte *small = stag_rt_region_alloc(rt, stag_header_bytes(5), 0);
    slots[2] = slots[1] = (uintptr_t)(small + 1);
    uint64_t *large = stag_rt_region_alloc(rt, stag_header_ptr_only(9000), 0);
    large[8999] = (uintptr_t)stag_rt_gc_alloc(rt, stag_header_bytes(16));
    assert(stag_rt_data_stack_contains(rt, large + 8999));
    for (int i = 0; i < 2000; ++i) stag_rt_shadow_push(rt, d);
    assert(first != stag_rt_shadow(rt)->chunk_start);
    rt->shadow.frame->slots[0] = (uintptr_t)stag_rt_gc_alloc(rt, stag_header_bytes(32));
    stag_rt_collect(rt);
    assert(stag_rt_live_words(rt) == 7);
    stag_rt_region_exit(rt, inner);
    if (rt->debug) assert(*small == 0x55);
    assert(slots[2] == 0 && slots[1] != 0 && slots[0] == (uintptr_t)local);
    for (int i = 0; i < 2000; ++i) stag_rt_shadow_pop(rt);
    assert(first == rt->shadow.chunk_start);
    stag_rt_collect(rt);
    assert(stag_rt_live_words(rt) == 1);
    stag_rt_region_exit(rt, outer);
    assert(slots[0] == 0);
    stag_rt_shadow_pop(rt);
    stag_rt_collect(rt);
    assert(!stag_rt_live_words(rt));
    free(d);
}

static void targeting(stag_rt_t *rt) {
    stag_region_mark_t outer = stag_rt_region_enter(rt);
    stag_region_mark_t inner = stag_rt_region_enter(rt);
    uint64_t *cell = stag_rt_region_alloc_in(rt, outer, stag_header_ptr_only(1), 0);
    *cell = stag_rt_str_new(rt, (const uint8_t *)"root", 4);
    assert(stag_rt_region_set(rt, outer) == inner);
    stag_exn_frame_t f;
    stag_rt_exn_push(rt, &f);
    if (!_setjmp(f.state.env)) {
        assert(stag_rt_region_set(rt, inner) == outer);
        stag_rt_region_enter(rt);
        stag_rt_region_alloc(rt, stag_header_bytes(8), 0);
        uint64_t *exn = stag_rt_gc_alloc(rt, stag_header_inline(1, 0));
        *exn = STAG_DIVISION_BY_ZERO;
        stag_rt_raise(rt, exn);
    }
    assert(stag_rt_take_exn(rt) && stag_rt_region_current(rt) == outer);
    stag_rt_region_exit(rt, inner);
    stag_rt_collect(rt);
    assert(stag_rt_data_stack_contains(rt, cell) && stag_str_len(*cell) == 4);
    stag_rt_region_exit(rt, outer);
    assert(!stag_rt_region_current(rt) && rt->spare_seg);
    stag_rt_collect(rt);
}

static void bad_diagnostics(stag_rt_t *rt) {
    FILE *capture = tmpfile();
    int saved = dup(1);
    assert(capture && saved >= 0 && dup2(fileno(capture), 1) == 1);
    stag_rt_suite_diagnostic(rt, (void *)1);
    stag_rt_suite_diagnostic(rt, stag_rt_empty_bytes());
    uint64_t *short_block = stag_rt_gc_alloc(rt, stag_header_inline(1, 0));
    *short_block = STAG_FAILURE;
    stag_rt_suite_diagnostic(rt, short_block);
    uint64_t *bad = stag_rt_gc_alloc(rt, stag_header_inline(2, 0));
    bad[0] = STAG_FAILURE;
    bad[1] = 4096;
    stag_rt_suite_diagnostic(rt, bad);
    off_t start = lseek(1, 0, SEEK_CUR);
    assert(start > 0);
    uint8_t message[5003], received[sizeof message];
    for (size_t i = 0; i < sizeof message; ++i) message[i] = (uint8_t)i;
    stag_type_desc_t *desc = descriptor(1, 1, 1);
    uint64_t *root = stag_rt_shadow_push(rt, desc);
    root[0] = stag_rt_str_new(rt, message, sizeof message);
    uint64_t *failure = stag_rt_gc_alloc(rt, stag_header_inline(2, 2));
    failure[0] = STAG_FAILURE;
    failure[1] = root[0];
    stag_rt_suite_diagnostic(rt, failure);
    assert(lseek(1, 0, SEEK_CUR) == start + (off_t)sizeof message);
    assert(pread(1, received, sizeof received, start) == (ssize_t)sizeof received);
    assert(memcmp(received, message, sizeof message) == 0);
    stag_rt_shadow_pop(rt);
    free(desc);
    assert(dup2(saved, 1) == 1);
    close(saved);
    assert(lseek(fileno(capture), 0, SEEK_CUR) > 0);
    fclose(capture);
    stag_rt_collect(rt);
}

static void exceptions(stag_rt_t *rt) {
    stag_type_desc_t *d = descriptor(1, 1, 1);
    uint64_t *slot = stag_rt_shadow_push(rt, d);
    stag_region_mark_t outer = stag_rt_region_enter(rt);
    void *saved = stag_rt_region_alloc(rt, stag_header_bytes(17), 0);
    stag_exn_frame_t f;
    stag_rt_exn_push(rt, &f);
    if (_setjmp(f.state.env) == 0) {
        stag_rt_region_enter(rt);
        *slot = (uintptr_t)stag_rt_region_alloc(rt, stag_header_bytes(PAGE), 0);
        stag_rt_shadow_enter_chunk(rt, PAGE);
        uint64_t *temp = stag_rt_shadow_push(rt, d);
        *temp = stag_rt_str_new(rt, (const uint8_t *)"oops", 4);
        uint64_t *exn = stag_rt_gc_alloc(rt, stag_header_inline(2, 2));
        exn[0] = STAG_FAILURE;
        exn[1] = *temp;
        stag_rt_raise(rt, exn);
    }
    assert(*slot == 0 && rt->shadow.frame->slots == slot && stag_rt_data_stack_contains(rt, saved));
    stag_rt_collect(rt);
    assert(stag_rt_live_words(rt) == 3);
    uint64_t *caught = stag_rt_take_exn(rt);
    FILE *out = tmpfile();
    assert(out);
    stag_rt_print_exn(rt, out, caught);
    stag_rt_write_exn(rt, out, caught, false);
    fputc('|', out);
    caught[1] = 4096;
    stag_rt_print_exn(rt, out, caught);
    caught[1] = 0;
    stag_rt_register_exn(rt, UINT32_MAX, "Sparse");
    stag_rt_register_exn(rt, 8, "My_error");
    assert(rt->nnames == 2);
    caught[0] = 8;
    stag_rt_print_exn(rt, out, caught);
    rewind(out);
    char text[128] = {0};
    assert(fread(text, 1, sizeof text - 1, out) > 0);
    assert(!strcmp(text, "oops\noops|Uncaught exception Failure\nUncaught exception My_error\n"));
    fclose(out);
    stag_rt_region_exit(rt, outer);
    stag_rt_shadow_pop(rt);
    free(d);
    stag_rt_collect(rt);
    assert(!stag_rt_live_words(rt));
}

static void strings(stag_rt_t *rt) {
    assert(stag_str_len(stag_rt_str_new(rt, NULL, 0)) == 0);
    stag_str_t s = stag_rt_str_new(rt, (const uint8_t *)"xa\0b", 4);
    stag_str_t copy = stag_rt_str_new(rt, stag_str_data(s) + 1, 3);
    stag_rt_register_roots(rt, &copy, 1);
    stag_rt_collect(rt);
    assert(stag_str_len(copy) == 3 && !memcmp(stag_str_data(copy), "a\0b", 3));
    stag_rt_unregister_roots(rt, &copy);
    stag_rt_collect(rt);
}

static void constants(stag_rt_t *rt) {
    static uint64_t compiled[2];
    compiled[0] = stag_header_recolor(stag_header_ptr_only(1), STAG_COLOR_IMMORTAL);
    const void *blocks[] = {compiled + 1};
    stag_rt_register_static_blocks(rt, blocks, 1);
    uint64_t *p = stag_rt_static_alloc(rt, stag_header_ptr_only(1), 0);
    *p = (uintptr_t)blocks[0];
    compiled[1] = (uintptr_t)p;
    void *mortal = stag_rt_gc_alloc(rt, stag_header_bytes(1));
    compiled[1] = (uintptr_t)mortal;
    assert(!stag_rt_gc_check_invariants(rt));
    compiled[1] = (uintptr_t)p;
    *p = (uintptr_t)mortal;
    assert(!stag_rt_gc_check_invariants(rt));
    *p = (uintptr_t)stag_rt_empty_bytes();
    assert(stag_rt_gc_check_invariants(rt));
    uint64_t h = stag_header_load(mortal);
    stag_header_store(mortal, h | 0x80);
    assert(!stag_rt_gc_check_invariants(rt));
    stag_header_store(mortal, h);
    stag_rt_collect(rt);
}

static void stress(stag_rt_t *rt) {
    uint64_t *p = stag_rt_gc_alloc(rt, stag_header_ptr_only(500));
    stag_rt_register_roots(rt, &p, 1);
    for (size_t i = 0; i < 500; ++i) {
        uint64_t *q = stag_rt_gc_alloc(rt, stag_header_ptr_only(1024));
        p[i] = (uintptr_t)q;
        q[7] = (uintptr_t)p;
        assert(stag_rt_heap_block_start(rt, q + 1023) == q);
    }
    stag_rt_collect(rt);
    assert(stag_rt_arena_count(rt) > 1 && stag_rt_live_words(rt) == 500 * 1025);
    for (size_t i = 0; i < 500; i += 2) p[i] = 0;
    stag_rt_collect(rt);
    assert(stag_rt_live_words(rt) == 500 + 250 * 1024);
    stag_rt_unregister_roots(rt, &p);
    stag_rt_collect(rt);
    assert(stag_rt_arena_count(rt) == 1 && !stag_rt_live_words(rt));
}
/* The pointer cell spans the handler. Both allocations made in its own
   region after _setjmp must survive even when the second starts a segment. */
static void enclosing_region(stag_rt_t *rt, bool nested) {
    stag_region_mark_t outer = stag_rt_region_enter(rt);
    uint64_t *cells = stag_rt_region_alloc(rt, stag_header_ptr_only(2), 0);
    stag_type_desc_t *desc = descriptor(2, 2, 3);
    uint64_t *slots = stag_rt_shadow_push(rt, desc);
    stag_exn_frame_t f;
    stag_rt_exn_push(rt, &f);
    if (_setjmp(f.state.env) == 0) {
        byte *small = stag_rt_region_alloc(rt, stag_header_bytes(31), 0);
        byte *big = stag_rt_region_alloc(rt, stag_header_bytes(PAGE + 10), 0);
        small[30] = 42;
        big[PAGE] = 99;
        cells[0] = (uintptr_t)(small + 30);
        cells[1] = (uintptr_t)(big + PAGE);
        if (nested) {
            for (unsigned i = 0; i < 2; ++i) {
                stag_rt_region_enter(rt);
                byte *p = stag_rt_region_alloc(rt, stag_header_bytes(PAGE + 3), 0);
                slots[i] = (uintptr_t)(p + PAGE);
            }
        }
        stag_rt_ffi_enter(rt);
        (void)stag_str_new((const byte *)"pinned", 6);
        uint64_t *e = stag_rt_gc_alloc(rt, stag_header_inline(1, 0));
        e[0] = STAG_DIVISION_BY_ZERO;
        stag_rt_raise(rt, e);
    }
    assert(*(byte *)(uintptr_t)cells[0] == 42 && *(byte *)(uintptr_t)cells[1] == 99);
    assert(!slots[0] && !slots[1] && !rt->ffi_depth && !rt->pin_count);
    assert(stag_rt_take_exn(rt));
    stag_rt_collect(rt);
    assert(!stag_rt_live_words(rt));
    stag_rt_region_exit(rt, outer);
    stag_rt_shadow_pop(rt);
    free(desc);
}

static void ffi_scope(stag_rt_t *rt) {
    size_t mark = stag_rt_ffi_enter(rt);
    stag_str_t outputs[40];
    for (byte i = 0; i < 40; ++i) outputs[i] = stag_str_new(&i, 1);
    size_t inner = stag_rt_ffi_enter(rt);
    (void)stag_str_new((const byte *)"nested", 6);
    stag_rt_collect(rt);
    assert(stag_rt_live_words(rt) == 41);
    stag_rt_ffi_leave(rt, inner);
    stag_rt_collect(rt);
    assert(stag_rt_live_words(rt) == 40);
    for (byte i = 0; i < 40; ++i) assert(*stag_str_data(outputs[i]) == i);
    stag_rt_register_roots(rt, outputs, 1);
    stag_rt_ffi_leave(rt, mark);
    stag_rt_collect(rt);
    assert(stag_rt_live_words(rt) == 1);
    stag_rt_unregister_roots(rt, outputs);
    stag_rt_collect(rt);
    assert(!stag_rt_live_words(rt));

    /* Suspend/resume across C -> Stag re-entry preserves outer pins and
       restores ffi_alloc_allowed on both normal resume and exception unwind. */
    size_t outer = stag_rt_ffi_enter(rt);
    stag_str_t outer_pin = stag_str_new((const byte *)"outer", 5);
    assert(rt->ffi_alloc_allowed);
    bool saved = stag_rt_ffi_suspend(rt);
    assert(saved && !rt->ffi_alloc_allowed && rt->ffi_depth == outer);
    /* Inner allocating FFI still works and restores suspended state on leave. */
    size_t inner2 = stag_rt_ffi_enter(rt);
    assert(rt->ffi_alloc_allowed);
    stag_str_t inner_str = stag_str_new((const byte *)"inner", 5);
    assert(stag_str_len(inner_str) == 5);
    stag_rt_ffi_leave(rt, inner2);
    assert(!rt->ffi_alloc_allowed && rt->ffi_depth == outer);
    /* Outer pin survives GC while suspended. */
    stag_rt_collect(rt);
    assert(stag_rt_live_words(rt) == 1 && !memcmp(stag_str_data(outer_pin), "outer", 5));
    /* Exception unwind restores the handler's ffi_alloc_allowed state. */
    stag_rt_ffi_resume(rt, saved);
    assert(rt->ffi_alloc_allowed);
    stag_exn_frame_t ef;
    stag_rt_exn_push(rt, &ef);
    if (_setjmp(ef.state.env) == 0) {
        (void)stag_rt_ffi_suspend(rt);
        assert(!rt->ffi_alloc_allowed);
        uint64_t *exn = stag_rt_gc_alloc(rt, stag_header_inline(1, 0));
        exn[0] = STAG_DIVISION_BY_ZERO;
        stag_rt_raise(rt, exn);
    }
    assert(stag_rt_take_exn(rt) != NULL);
    assert(rt->ffi_alloc_allowed && rt->ffi_depth == outer);
    stag_str_t after_unwind = stag_str_new((const byte *)"after", 5);
    assert(stag_str_len(after_unwind) == 5);
    stag_rt_collect(rt);
    assert(stag_rt_live_words(rt) == 2 && !memcmp(stag_str_data(outer_pin), "outer", 5));
    stag_rt_ffi_leave(rt, outer);
    assert(!rt->ffi_alloc_allowed && rt->ffi_depth == 0);
    stag_rt_collect(rt);
    assert(!stag_rt_live_words(rt));
}

static void chunks(stag_rt_t *rt) {
    assert((void *)stag_rt_shadow(rt) == (void *)rt);
    stag_rt_shadow_enter_chunk(rt, PAGE);
    byte *base = rt->shadow.chunk_start;
    stag_rt_shadow_leave_chunk(rt);
    assert(rt->spare);
    stag_rt_shadow_enter_chunk(rt, PAGE + 8);
    assert(rt->spare && rt->shadow.chunk_start != base);
    stag_rt_shadow_leave_chunk(rt);
    stag_rt_shadow_enter_chunk(rt, 8);
    assert(!rt->spare && rt->shadow.chunk_start == base);
    stag_rt_shadow_leave_chunk(rt);
}

static void arrays(stag_rt_t *rt, stag_array_desc_t *d) {
    *d = (stag_array_desc_t){520, 65, 65};
    d->bitmap[0] = 0;
    d->bitmap[1] = 1;
    uint64_t *zero = stag_rt_gc_alloc_array(rt, d, 0);
    assert(!*zero && stag_block_words(zero) == 1);
    d->bitmap[1] = 2;
    assert(!stag_rt_gc_check_invariants(rt));
    d->bitmap[1] = 1;
    *zero = UINT64_MAX;
    assert(!stag_rt_gc_check_invariants(rt));
    *zero = 0;
    stag_rt_collect(rt);
    uint64_t h = stag_header_array(d);
    uint64_t *perm = stag_rt_static_alloc(rt, h, 2);
    assert(*perm == 2 && stag_block_words(perm) == 131);
    perm[130] = (uintptr_t)stag_rt_empty_bytes();
    stag_region_mark_t mark = stag_rt_region_enter(rt);
    uint64_t *local = stag_rt_region_alloc(rt, h, 2);
    assert(*local == 2 && stag_block_words(local) == 131);
    local[130] = (uintptr_t)stag_rt_gc_alloc(rt, stag_header_bytes(4));
    stag_rt_collect(rt);
    assert(stag_rt_live_words(rt) == 1);
    region_entry *top = &rt->regions[rt->depth - 1];
    stag_region_mark_t saved_mark = top->mark;
    top->mark &= 0xffffff;
    assert(!stag_rt_gc_check_invariants(rt));
    top->mark = saved_mark;
    ++rt->regions[rt->depth - 1].data->used;
    assert(!stag_rt_gc_check_invariants(rt));
    --rt->regions[rt->depth - 1].data->used;
    stag_rt_region_exit(rt, mark);
    stag_rt_collect(rt);
    assert(!stag_rt_live_words(rt));
}

static void multipage(stag_rt_t *rt) {
    void *roots[3] = {0};
    stag_rt_register_roots(rt, roots, 3);
    roots[0] = stag_rt_gc_alloc(rt, stag_header_bytes(PAGE));
    assert(rt->slabs->owner && rt->slabs->pages == 2);
    roots[1] = stag_rt_gc_alloc(rt, stag_header_bytes(64 * PAGE - 8));
    assert(rt->slabs->owner && rt->slabs->owner->used == UINT64_MAX);
    assert(stag_rt_arena_count(rt) == 2);
    roots[2] = stag_rt_gc_alloc(rt, stag_header_bytes(64 * PAGE));
    assert(!rt->slabs->owner && rt->slabs->pages == 65);
    roots[1] = NULL;
    stag_rt_collect(rt);
    assert(stag_rt_arena_count(rt) == 1);
    assert(stag_rt_heap_block_start(rt, (byte *)roots[2] + 64 * PAGE - 1) == roots[2]);
    stag_rt_unregister_roots(rt, roots);
    stag_rt_collect(rt);
    assert(rt->arenas && !rt->arenas->used);
}

/* Three colliding entries at the end of the table force deletion to
   move both following entries across the wrap boundary. */
static void wraparound(void) {
    entry table[16] = {0};
    stag_rt_t mock = {.index = table, .bits = 4, .pages = 3};
    slab owner = {0};
    uintptr_t keys[3];
    uintptr_t k = 0;
    for (size_t i = 0; i < 3; ++i) {
        while (stag_rt_page_home(++k, 4) != 15) {}
        keys[i] = k;
        table[(15 + i) % 16] = (entry){k, &owner};
    }
    stag_rt_page_remove(&mock, keys[0]);
    assert(mock.pages == 2 && table[15].page == keys[1] && table[0].page == keys[2]);
    assert(!table[1].owner);
    stag_rt_page_remove(&mock, keys[1]);
    assert(table[15].page == keys[2] && !table[0].owner);
}

enum invalid_op {
    DESTROY_NULL,
    NULL_STATIC,
    LOW_STATIC,
    INVALID_COLOUR,
    BAD_BITMAP,
    BAD_KIND,
    EMPTY_CHUNK,
    LIVE_CHUNK,
    MORTAL_STATIC,
    STALE_MARK,
    NULL_FIXED,
    RESERVED_BIT,
    EMPTY_INLINE,
    INLINE_TAIL,
    BAD_CAPACITY,
    DEAD_BAD_CAPACITY,
    ANCESTOR_SLOT,
    POPPED_FRAME,
    EXN_TAG_OVERFLOW,
    EXN_TAG_NULL_NAME,
    EXN_TAG_NULL_RT,
    FRESH_TAG_OVERFLOW,
    FRESH_TAG_NULL_RT,
    CALL_ARGS_NULL,
    CALL_ARGS_OVERFLOW,
    STR_NEW_OUTSIDE_FFI,
    STR_NEW_EMPTY_OUTSIDE_FFI,
    STR_NEW_SUSPENDED,
    STR_NEW_EMPTY_SUSPENDED,
    INVALID_OP_COUNT
};
static void invalid_operation(stag_rt_t *rt, unsigned op) {
    stag_type_desc_t *desc = descriptor(1, 1, 2);
    const void *low[] = {(void *)1};
    switch (op) {
    case DESTROY_NULL: stag_rt_destroy(NULL); break;
    case CALL_ARGS_NULL: (void)stag_rt_call_args(NULL, 1); break;
    case CALL_ARGS_OVERFLOW: (void)stag_rt_call_args(rt, (size_t)PTRDIFF_MAX / sizeof(uint64_t) + 1); break;
    case NULL_STATIC: stag_rt_register_static_blocks(rt, NULL, 1); break;
    case LOW_STATIC: stag_rt_register_static_blocks(rt, low, 1); break;
    case INVALID_COLOUR: stag_rt_static_alloc(rt, stag_header_bytes(1) | STAG_COLOR_INVALID, 0); break;
    case BAD_BITMAP: stag_rt_gc_alloc(rt, stag_header_fixed(desc)); break;
    case BAD_KIND: (void)stag_header_desc(STAG_KIND_BYTES, desc); break;
    case EMPTY_CHUNK:
    case LIVE_CHUNK:
        desc->bitmap[0] = 1;
        stag_rt_shadow_push(rt, desc);
        if (op == EMPTY_CHUNK) {
            stag_rt_shadow_enter_chunk(rt, PAGE);
            stag_rt_shadow_pop(rt);
        } else stag_rt_shadow_leave_chunk(rt);
        break;
    case NULL_FIXED: stag_rt_gc_alloc(rt, stag_header_make(STAG_KIND_DESC_FIXED, 0)); break;
    case RESERVED_BIT: stag_rt_gc_alloc(rt, stag_header_bytes(1) | 0x80); break;
    case EMPTY_INLINE: stag_rt_gc_alloc(rt, stag_header_make(STAG_KIND_INLINE_BITMAP, 0)); break;
    case INLINE_TAIL: stag_rt_gc_alloc(rt, stag_header_inline(1, 1) | (UINT64_C(2) << STAG_BITMAP_SHIFT)); break;
    case BAD_CAPACITY:
    case DEAD_BAD_CAPACITY: {
        rt->debug = false;
        stag_array_desc_t *a = malloc(sizeof *a + 8);
        assert(a);
        *a = (stag_array_desc_t){8, 1, 1};
        a->bitmap[0] = 1;
        /* Keep live words above the bogus size. Only the slot bound
           should reject this capacity, even when the array is dead. */
        void *live = stag_rt_gc_alloc(rt, stag_header_bytes(32));
        stag_rt_register_roots(rt, &live, 1);
        uint64_t *p = stag_rt_gc_alloc_array(rt, a, 1);
        if (op == BAD_CAPACITY) stag_rt_register_roots(rt, &p, 1);
        p[0] = 2;
        stag_rt_collect(rt);
        break;
    }
    case ANCESTOR_SLOT:
    case POPPED_FRAME: {
        rt->debug = true;
        desc->bitmap[0] = 1;
        uint64_t *older = stag_rt_shadow_push(rt, desc);
        stag_rt_shadow_push(rt, desc);
        stag_region_mark_t mark = stag_rt_region_enter(rt);
        if (op == POPPED_FRAME) {
            stag_rt_shadow_pop(rt);
            stag_rt_shadow_push(rt, desc);
        } else older[0] = (uintptr_t)stag_rt_region_alloc(rt, stag_header_bytes(8), 0);
        stag_rt_region_exit(rt, mark);
        break;
    }
    case STALE_MARK: {
        stag_region_mark_t stale = stag_rt_region_enter(rt);
        stag_rt_region_exit(rt, stale);
        stag_rt_region_enter(rt);
        stag_rt_region_alloc_in(rt, stale, stag_header_bytes(1), 0);
        break;
    }
    case MORTAL_STATIC: {
        const void *mortal[] = {stag_rt_gc_alloc(rt, stag_header_bytes(1))};
        stag_rt_register_static_blocks(rt, mortal, 1);
        break;
    }
    case EXN_TAG_OVERFLOW:
        stag_rt_register_exn(rt, UINT32_MAX, "Max");
        (void)stag_rt_alloc_exn_tag(rt, "Overflow");
        break;
    case EXN_TAG_NULL_NAME:
        (void)stag_rt_alloc_exn_tag(rt, NULL);
        break;
    case EXN_TAG_NULL_RT:
        (void)stag_rt_alloc_exn_tag(NULL, "Missing");
        break;
    case FRESH_TAG_OVERFLOW:
        rt->next_fresh_tag = INT64_MAX;
        (void)stag_rt_fresh_tag(rt);
        break;
    case FRESH_TAG_NULL_RT:
        (void)stag_rt_fresh_tag(NULL);
        break;
    case STR_NEW_OUTSIDE_FFI:
        (void)stag_str_new((const uint8_t *)"boom", 4);
        break;
    case STR_NEW_EMPTY_OUTSIDE_FFI:
        (void)stag_str_new(NULL, 0);
        break;
    case STR_NEW_SUSPENDED:
        (void)stag_rt_ffi_enter(rt);
        (void)stag_str_new((const uint8_t *)"pin", 3);
        (void)stag_rt_ffi_suspend(rt);
        (void)stag_str_new((const uint8_t *)"boom", 4);
        break;
    case STR_NEW_EMPTY_SUSPENDED:
        (void)stag_rt_ffi_enter(rt);
        (void)stag_rt_ffi_suspend(rt);
        (void)stag_str_new(NULL, 0);
        break;
    }
    free(desc);
}

static void guards(stag_rt_t *rt) {
    for (unsigned op = 0; op < INVALID_OP_COUNT; ++op) {
        pid_t pid = fork();
        assert(pid >= 0);
        if (!pid) {
            struct rlimit core = {0, 0};
            if (setrlimit(RLIMIT_CORE, &core)) _exit(2);
            invalid_operation(rt, op);
            _exit(0);
        }
        int status;
        assert(waitpid(pid, &status, 0) == pid);
        assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
    }
}

static void corrupt_metadata(stag_rt_t *rt) {
    (void)stag_rt_gc_alloc(rt, stag_header_bytes(8));
    slab *saved = rt->available[0];
    assert(saved);
    rt->available[0] = NULL;
    assert(!stag_rt_gc_check_invariants(rt));
    rt->available[0] = saved;
    uint64_t used = saved->owner->used;
    saved->owner->used = 0;
    assert(!stag_rt_gc_check_invariants(rt));
    saved->owner->used = used;
    stag_rt_collect(rt);
}

static void bounded_print(stag_rt_t *rt) {
    uint64_t *exn = stag_rt_static_alloc(rt, stag_header_inline(2, 2), 0);
    exn[0] = STAG_INVALID_ARGUMENT;
    void *text = stag_rt_static_alloc(rt, stag_header_bytes(8192), 0);
    exn[1] = (uintptr_t)text;
    FILE *out = tmpfile();
    assert(out);
    stag_rt_print_exn(rt, out, text);
    stag_rt_print_exn(rt, out, exn);
    assert(ftell(out) < 4200);
    rewind(out);
    char line[64];
    assert(fgets(line, sizeof line, out));
    assert(!strcmp(line, "Uncaught exception <invalid>\n"));
    assert(!fseek(out, -4, SEEK_END));
    assert(fgets(line, sizeof line, out) && !strcmp(line, "...\n"));
    fclose(out);
}

static void primitives(stag_rt_t *rt) {
    char *args[] = {"app", "abc", "de"};
    stag_rt_set_args(rt, 3, args);
    uint64_t r[3] = {0};
    stag_rt_register_roots(rt, r, 3);
    r[0] = stag_rt_argv(rt);
    r[1] = stag_rt_char_to_string(rt, ':');
    r[2] = stag_rt_string_concat(rt, r[1], r[0]);
    assert(stag_str_len(r[2]) == 6 && !memcmp(stag_str_data(r[2]), "abc:de", 6));
    r[0] = stag_rt_string_sub(rt, r[2], 0, 3);
    r[1] = stag_rt_string_append(rt, r[0], r[1]);
    assert(stag_str_len(r[1]) == 4 && stag_rt_string_compare(rt, r[0], r[1]) < 0);
    assert(stag_rt_string_equal(rt, r[2], r[2]));
    assert(stag_str_len(stag_rt_int_to_string(rt, INT64_MIN)) == 20);
    assert(!stag_str_len(stag_rt_string_sub(rt, r[0], 3, 0)));
    stag_str_t last = stag_rt_char_to_string(rt, 'z');
    stag_str_t twice = stag_rt_string_append(rt, last, last);
    assert(!memcmp(stag_str_data(twice), "zz", 2));
    last = stag_rt_argv(rt);
    assert(stag_str_len(stag_rt_string_concat(rt, r[0], last)) == 8);
    assert(stag_rt_int_div(rt, INT64_MIN, -1) == INT64_MIN && !stag_rt_int_rem(rt, INT64_MIN, -1));
    stag_exn_frame_t frame;
    stag_rt_exn_push(rt, &frame);
    if (!_setjmp(frame.state.env)) { stag_rt_int_div(rt, 42, 0); abort(); }
    assert(stag_load_word(stag_rt_take_exn(rt)) == STAG_DIVISION_BY_ZERO);
    stag_rt_exn_push(rt, &frame);
    if (!_setjmp(frame.state.env)) { stag_rt_char_of_code(rt, 256); abort(); }
    assert(stag_load_word(stag_rt_take_exn(rt)) == STAG_INVALID_ARGUMENT);
    stag_rt_exn_push(rt, &frame);
    if (!_setjmp(frame.state.env)) { stag_rt_string_sub(rt, r[0], -1, 0); abort(); }
    assert(stag_load_word(stag_rt_take_exn(rt)) == STAG_INVALID_ARGUMENT);
    stag_rt_exn_push(rt, &frame);
    if (!_setjmp(frame.state.env)) { stag_rt_char_of_code(rt, -1); abort(); }
    assert(stag_load_word(stag_rt_take_exn(rt)) == STAG_INVALID_ARGUMENT);
    stag_rt_exn_push(rt, &frame);
    if (!_setjmp(frame.state.env)) { stag_rt_string_sub(rt, r[0], 1, INT64_MAX); abort(); }
    assert(stag_load_word(stag_rt_take_exn(rt)) == STAG_INVALID_ARGUMENT);
    /* String.to_char_array and String.of_char_array */
    {
        static const uint8_t raw_bytes[] = { 0x00, 'A', 0x80, 0xff, 'Z' };
        r[0] = stag_rt_str_new(rt, raw_bytes, sizeof raw_bytes);
        r[1] = stag_rt_string_to_char_array(rt, r[0]);
        uint64_t *hdr = (uint64_t *)(uintptr_t)r[1];
        assert(hdr[0] == 5 && hdr[1] == 5);
        uint8_t *buf = (uint8_t *)(uintptr_t)hdr[2];
        assert(!memcmp(buf, raw_bytes, 5));
        /* Full slice, sub-slice, empty slice */
        r[2] = stag_rt_string_of_char_array(rt, r[1], 0, 5);
        assert(stag_str_len(r[2]) == 5 && !memcmp(stag_str_data(r[2]), raw_bytes, 5));
        r[2] = stag_rt_string_of_char_array(rt, r[1], 1, 3);
        assert(stag_str_len(r[2]) == 3 && !memcmp(stag_str_data(r[2]), raw_bytes + 1, 3));
        assert(stag_str_len(stag_rt_string_of_char_array(rt, r[1], 5, 0)) == 0);
        /* Mutation-after-snapshot independence */
        buf[1] = 'X';
        assert(stag_str_data(r[2])[0] == 'A');
        assert(stag_str_data(r[0])[1] == 'A');
        /* Empty string roundtrip */
        r[2] = stag_rt_str_new(rt, NULL, 0);
        uint64_t empty_arr = stag_rt_string_to_char_array(rt, r[2]);
        assert(((uint64_t *)(uintptr_t)empty_arr)[0] == 0);
        assert(stag_str_len(stag_rt_string_of_char_array(rt, empty_arr, 0, 0)) == 0);
        /* Out-of-bounds checks raise Invalid_argument "String.of_char_array" */
        int64_t bad_cases[6][2] = {
            {-1, 0}, {0, -1}, {6, 0}, {4, 2}, {1, INT64_MAX}, {INT64_MAX, 1}
        };
        for (int ci = 0; ci < 6; ++ci) {
            stag_rt_exn_push(rt, &frame);
            if (!_setjmp(frame.state.env)) {
                stag_rt_string_of_char_array(rt, r[1], bad_cases[ci][0], bad_cases[ci][1]);
                abort();
            }
            uint64_t *ex = stag_rt_take_exn(rt);
            assert(ex[0] == STAG_INVALID_ARGUMENT);
            assert(stag_str_len(ex[1]) == 20 && !memcmp(stag_str_data(ex[1]), "String.of_char_array", 20));
        }
        r[0] = stag_rt_str_new(rt, (const uint8_t *)"abc", 3);
    }
    r[1] = stag_rt_str_new(rt, (const uint8_t *)"x\0y", 3);
    stag_rt_exn_push(rt, &frame);
    if (!_setjmp(frame.state.env)) { stag_rt_read_file(rt, r[1]); abort(); }
    assert(stag_load_word(stag_rt_take_exn(rt)) == STAG_SYS_ERROR);
    stag_rt_exn_push(rt, &frame);
    if (!_setjmp(frame.state.env)) { stag_rt_write_file(rt, r[1], r[0]); abort(); }
    assert(stag_load_word(stag_rt_take_exn(rt)) == STAG_SYS_ERROR);
    static const char bad_path[] = "/dev/null/child";
    const size_t path_len = sizeof bad_path - 1;
    r[1] = stag_rt_str_new(rt, (const uint8_t *)bad_path, path_len);
    for (int writing = 0; writing <= 1; ++writing) {
        stag_rt_exn_push(rt, &frame);
        if (!_setjmp(frame.state.env)) {
            if (writing) stag_rt_write_file(rt, r[1], r[0]);
            else stag_rt_read_file(rt, r[1]);
            abort();
        }
        uint64_t *error = stag_rt_take_exn(rt);
        assert(error[0] == STAG_SYS_ERROR && stag_str_len(error[1]) > path_len + 2);
        assert(!memcmp(stag_str_data(error[1]), bad_path, path_len));
        assert(!memcmp(stag_str_data(error[1]) + path_len, ": ", 2));
    }
    stag_rt_unregister_roots(rt, r);
    stag_rt_set_args(rt, 0, NULL);
}

static void call_args(stag_rt_t *rt) {
    assert(stag_rt_call_args(rt, 0) == rt->call_args);
    assert(stag_rt_call_args(rt, 1) == rt->call_args);
    assert(stag_rt_call_args(rt, STAG_INLINE_CALL_ARGS) == rt->call_args);
    assert(!rt->overflow_args && !rt->overflow_args_cap);
    for (size_t i = 0; i < STAG_INLINE_CALL_ARGS; ++i)
        rt->call_args[i] = UINT64_C(0x1000) + i;
    for (size_t i = 0; i < STAG_INLINE_CALL_ARGS; ++i)
        assert(stag_rt_call_args(rt, STAG_INLINE_CALL_ARGS)[i] == UINT64_C(0x1000) + i);

    const size_t first = STAG_INLINE_CALL_ARGS + 1;
    uint64_t *buf = stag_rt_call_args(rt, first);
    assert(buf && buf != rt->call_args && buf == rt->overflow_args && rt->overflow_args_cap == first);
    for (size_t i = 0; i < first; ++i) buf[i] = UINT64_C(0x2000) + i;
    assert(stag_rt_call_args(rt, first) == buf);
    for (size_t i = 0; i < first; ++i) assert(buf[i] == UINT64_C(0x2000) + i);

    const size_t second = STAG_INLINE_CALL_ARGS + 64;
    buf = stag_rt_call_args(rt, second);
    assert(buf && buf == rt->overflow_args && rt->overflow_args_cap == second);
    for (size_t i = 0; i < first; ++i) assert(buf[i] == UINT64_C(0x2000) + i);
    for (size_t i = 0; i < second; ++i) buf[i] = UINT64_C(0x3000) + i;
    assert(stag_rt_call_args(rt, first) == buf && rt->overflow_args_cap == second);
    for (size_t i = 0; i < second; ++i) assert(buf[i] == UINT64_C(0x3000) + i);

    assert(stag_rt_call_args(rt, STAG_INLINE_CALL_ARGS) == rt->call_args);
}

struct text_buf {
    char data[128];
    size_t len;
};
static void write_buf(void *ctx, const void *bytes, size_t n) {
    struct text_buf *b = ctx;
    assert(n < sizeof b->data - b->len);
    memcpy(b->data + b->len, bytes, n);
    b->len += n;
    b->data[b->len] = '\0';
}
static void assert_exn_name(const stag_rt_t *rt, const void *exn, const char *expected) {
    struct text_buf b = {.len = 0};
    stag_rt_format_exn(rt, exn, write_buf, &b);
    assert(!strcmp(b.data, expected));
}
static void multimodule(void) {
    assert(stag_rt_current() == NULL);
    stag_rt_t *rt_v2 = stag_rt_init_v2();
    assert(rt_v2 && stag_rt_current() == rt_v2 && stag_rt_call_args(rt_v2, 1) == rt_v2->call_args);
    stag_rt_destroy(rt_v2);
    assert(stag_rt_current() == NULL);
    stag_rt_t *rt = stag_rt_init();
    assert(stag_rt_current() == rt);

    uint32_t t0 = stag_rt_alloc_exn_tag(rt, "ModA.Boom");
    uint32_t t1 = stag_rt_alloc_exn_tag(rt, "ModB.Boom");
    assert(t0 == 4 && t1 == 5);

    /* Static registration above next_exn_tag must advance next_exn_tag past it. */
    stag_rt_register_exn(rt, 20, "Static.High");
    uint32_t t2 = stag_rt_alloc_exn_tag(rt, "ModC.AfterHigh");
    assert(t2 == 21);

    /* Static registration below next_exn_tag must not rewind next_exn_tag. */
    stag_rt_register_exn(rt, 10, "Static.Mid");
    uint32_t t3 = stag_rt_alloc_exn_tag(rt, "ModD.AfterMid");
    assert(t3 == 22);

    uint64_t *exn = stag_rt_static_alloc(rt, stag_header_inline(1, 0), 0);
    exn[0] = t0;
    assert_exn_name(rt, exn, "Uncaught exception ModA.Boom");
    exn[0] = t1;
    assert_exn_name(rt, exn, "Uncaught exception ModB.Boom");
    exn[0] = 20;
    assert_exn_name(rt, exn, "Uncaught exception Static.High");
    exn[0] = t2;
    assert_exn_name(rt, exn, "Uncaught exception ModC.AfterHigh");
    exn[0] = 10;
    assert_exn_name(rt, exn, "Uncaught exception Static.Mid");
    exn[0] = t3;
    assert_exn_name(rt, exn, "Uncaught exception ModD.AfterMid");

    int64_t f1 = stag_rt_fresh_tag(rt);
    int64_t f2 = stag_rt_fresh_tag(rt);
    int64_t f3 = stag_rt_fresh_tag(rt);
    assert(f1 == 1 && f2 == 2 && f3 == 3);

    size_t sym_count = 0;
    const stag_rt_symbol_t *syms = stag_rt_exported_symbols(&sym_count);
    assert(syms != NULL && sym_count > 0);
    bool saw_current = false, saw_alloc_exn = false, saw_fresh = false, saw_str_new = false;
    bool saw_rt_str_new = false, saw_init_v2 = false, saw_call_args = false;
    for (size_t i = 0; i < sym_count; ++i) {
        assert(syms[i].name != NULL && syms[i].name[0] != '\0' && syms[i].addr != NULL);
        for (size_t j = i + 1; j < sym_count; ++j)
            assert(strcmp(syms[i].name, syms[j].name) != 0);
        if (!strcmp(syms[i].name, "stag_rt_current")) saw_current = true;
        if (!strcmp(syms[i].name, "stag_rt_alloc_exn_tag")) saw_alloc_exn = true;
        if (!strcmp(syms[i].name, "stag_rt_fresh_tag")) saw_fresh = true;
        if (!strcmp(syms[i].name, "stag_str_new")) saw_str_new = true;
        if (!strcmp(syms[i].name, "stag_rt_str_new")) saw_rt_str_new = true;
        if (!strcmp(syms[i].name, "stag_rt_init_v2")) saw_init_v2 = true;
        if (!strcmp(syms[i].name, "stag_rt_call_args")) saw_call_args = true;
    }
    assert(saw_current && saw_alloc_exn && saw_fresh && saw_str_new && saw_rt_str_new && saw_init_v2 && saw_call_args);

    assert(stag_rt_gc_check_invariants(rt));
    stag_rt_destroy(rt);
    assert(stag_rt_current() == NULL);
}

int main(void) {
    assert(stag_rt_current() == NULL);
    stag_rt_t *rt = stag_rt_init();
    assert(stag_rt_current() == rt);
    stag_rt_collect(rt);
    guards(rt);
    call_args(rt);
    primitives(rt);
    stag_rt_collect(rt);
    corrupt_metadata(rt);
    bounded_print(rt);
    wraparound();
    chunks(rt);
    multipage(rt);
    enclosing_region(rt, false);
    enclosing_region(rt, true);
    ffi_scope(rt);
    stag_array_desc_t *desc = malloc(sizeof *desc + 16);
    assert(desc);
    arrays(rt, desc);
    boundaries(rt);
    graph(rt);
    region_frames(rt);
    stacks(rt);
    targeting(rt);
    bad_diagnostics(rt);
    exceptions(rt);
    strings(rt);
    constants(rt);
    stress(rt);
    assert(stag_rt_gc_check_invariants(rt));
    stag_rt_destroy(rt);
    assert(stag_rt_current() == NULL);
    free(desc);
    multimodule();
    puts("Native runtime tests passed");
    return 0;
}
