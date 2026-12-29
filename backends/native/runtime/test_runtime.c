#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#define PSAPI_VERSION 2
#include <windows.h>
#include <psapi.h>
#include <fcntl.h>
#include <io.h>
#include "stag_rt_internal.h"
#include "stag_rt_symbols.h"
#include <assert.h>

extern void stag2_checkpoint(int64_t marker);

static size_t test_page_size(void) {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    return (size_t)si.dwPageSize;
}

static FILE *test_tmpfile(void) {
    wchar_t dir[MAX_PATH], path[MAX_PATH];
    DWORD dlen = GetTempPathW(MAX_PATH, dir);
    assert(dlen > 0 && dlen < MAX_PATH);
    assert(GetTempFileNameW(dir, L"stg", 0, path) != 0);
    HANDLE h = CreateFileW(path, GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, NULL);
    assert(h != INVALID_HANDLE_VALUE);
    int fd = _open_osfhandle((intptr_t)h, _O_RDWR | _O_BINARY);
    assert(fd >= 0);
    FILE *f = _fdopen(fd, "w+b");
    assert(f != NULL);
    return f;
}
#else
#define _XOPEN_SOURCE 700
#include "stag_rt_internal.h"
#include "stag_rt_symbols.h"
#include <assert.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

static size_t test_page_size(void) {
    return (size_t)sysconf(_SC_PAGESIZE);
}

static FILE *test_tmpfile(void) {
    return tmpfile();
}
#endif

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
    if (!STAG_SETJMP(f.state.env)) {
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
    FILE *capture = test_tmpfile();
#ifdef _WIN32
    int saved = _dup(1);
    assert(capture && saved >= 0 && _dup2(_fileno(capture), 1) == 0);
#else
    int saved = dup(1);
    assert(capture && saved >= 0 && dup2(fileno(capture), 1) == 1);
#endif
    stag_rt_suite_diagnostic(rt, (void *)1);
    stag_rt_suite_diagnostic(rt, stag_rt_empty_bytes());
    uint64_t *short_block = stag_rt_gc_alloc(rt, stag_header_inline(1, 0));
    *short_block = STAG_FAILURE;
    stag_rt_suite_diagnostic(rt, short_block);
    uint64_t *bad = stag_rt_gc_alloc(rt, stag_header_inline(2, 0));
    bad[0] = STAG_FAILURE;
    bad[1] = 4096;
    stag_rt_suite_diagnostic(rt, bad);
#ifdef _WIN32
    int64_t start = _lseeki64(1, 0, SEEK_CUR);
#else
    off_t start = lseek(1, 0, SEEK_CUR);
#endif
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
#ifdef _WIN32
    int64_t end = _lseeki64(1, 0, SEEK_CUR);
    assert(end == start + (int64_t)sizeof message);
    assert(_lseeki64(1, start, SEEK_SET) == start);
    assert(_read(1, received, (unsigned)sizeof received) == (int)sizeof received);
    assert(_lseeki64(1, end, SEEK_SET) == end);
#else
    assert(lseek(1, 0, SEEK_CUR) == start + (off_t)sizeof message);
    assert(pread(1, received, sizeof received, start) == (ssize_t)sizeof received);
#endif
    assert(memcmp(received, message, sizeof message) == 0);
    stag_rt_shadow_pop(rt);
    free(desc);
#ifdef _WIN32
    assert(_dup2(saved, 1) == 0);
    _close(saved);
    assert(_lseeki64(_fileno(capture), 0, SEEK_CUR) > 0);
#else
    assert(dup2(saved, 1) == 1);
    close(saved);
    assert(lseek(fileno(capture), 0, SEEK_CUR) > 0);
#endif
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
    if (STAG_SETJMP(f.state.env) == 0) {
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
    FILE *out = test_tmpfile();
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
    if (STAG_SETJMP(f.state.env) == 0) {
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
    if (STAG_SETJMP(ef.state.env) == 0) {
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
    void *roots[4] = {0};
    stag_rt_register_roots(rt, roots, 4);
    roots[0] = stag_rt_gc_alloc(rt, stag_header_bytes(SLAB_PAGE + 1));
    assert(rt->slabs->owner && rt->slabs->pages == 2);
    roots[1] = stag_rt_gc_alloc(rt, stag_header_bytes(PAGE));
    assert(rt->slabs->owner && rt->slabs->pages == 5);
    roots[2] = stag_rt_gc_alloc(rt, stag_header_bytes(ARENA_BYTES - 8));
    assert(rt->slabs->owner && rt->slabs->pages == ARENA_PAGES &&
           rt->slabs->owner->free_pages == 0 && rt->slabs->owner->in_full_list);
    for (size_t w = 0; w < ARENA_WORDS; ++w)
        assert(rt->slabs->owner->used[w] == UINT64_MAX);
    assert(stag_rt_arena_count(rt) == 2);
    roots[3] = stag_rt_gc_alloc(rt, stag_header_bytes(ARENA_BYTES));
    assert(!rt->slabs->owner && rt->slabs->pages == ARENA_PAGES + 1);
    assert(stag_rt_heap_block_start(rt, (byte *)roots[3] + ARENA_BYTES - 1) == roots[3]);
    assert(stag_rt_heap_block_start(rt, (byte *)roots[3] + ARENA_BYTES) == NULL);
    /* Drop both 4 MiB objects so free committed memory exceeds reserve and
       the extra empty arena is unmapped immediately. */
    roots[2] = NULL;
    roots[3] = NULL;
    stag_rt_collect(rt);
    assert(stag_rt_arena_count(rt) == 1);
    assert(stag_rt_heap_block_start(rt, (byte *)roots[1] + PAGE - 1) == roots[1]);
    stag_rt_unregister_roots(rt, roots);
    stag_rt_collect(rt);
    assert(rt->free_arenas && !rt->full_arenas &&
           rt->free_arenas->free_pages == ARENA_PAGES);
    for (size_t w = 0; w < ARENA_WORDS; ++w) {
        assert(rt->free_arenas->used[w] == 0);
        if (test_page_size() <= ARENA_BYTES)
            assert(rt->free_arenas->committed[w] == 0);
    }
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
#ifdef _WIN32
    (void)rt;
    wchar_t exe[MAX_PATH];
    DWORD elen = GetModuleFileNameW(NULL, exe, MAX_PATH);
    assert(elen > 0 && elen < MAX_PATH);
    for (unsigned op = 0; op < INVALID_OP_COUNT; ++op) {
        wchar_t cmd[MAX_PATH + 64];
        int n = swprintf(cmd, sizeof cmd / sizeof cmd[0], L"\"%ls\" --guard-op %u", exe, op);
        assert(n > 0 && (size_t)n < sizeof cmd / sizeof cmd[0]);
        STARTUPINFOW si;
        PROCESS_INFORMATION pi;
        memset(&si, 0, sizeof si);
        memset(&pi, 0, sizeof pi);
        si.cb = sizeof si;
        assert(CreateProcessW(exe, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi));
        assert(WaitForSingleObject(pi.hProcess, INFINITE) == WAIT_OBJECT_0);
        DWORD code = 0;
        assert(GetExitCodeProcess(pi.hProcess, &code));
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        assert(code != 0);
    }
#else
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
#endif
}

static void corrupt_metadata(stag_rt_t *rt) {
    (void)stag_rt_gc_alloc(rt, stag_header_bytes(8));
    unsigned b = OCC_BUCKETS - 1;
    slab *saved = rt->available[0][b];
    assert(saved && (rt->avail_mask[0] & (1u << b)));
    rt->available[0][b] = NULL;
    assert(!stag_rt_gc_check_invariants(rt));
    rt->avail_mask[0] &= (uint8_t)~(1u << b);
    assert(!stag_rt_gc_check_invariants(rt));
    rt->available[0][b] = saved;
    assert(!stag_rt_gc_check_invariants(rt));
    rt->avail_mask[0] |= (uint8_t)(1u << b);
    assert(stag_rt_gc_check_invariants(rt));
    uint64_t used0 = saved->owner->used[0];
    saved->owner->used[0] = 0;
    assert(!stag_rt_gc_check_invariants(rt));
    saved->owner->used[0] = used0;
    uint64_t comm0 = saved->owner->committed[0];
    saved->owner->committed[0] = 0;
    assert(!stag_rt_gc_check_invariants(rt));
    saved->owner->committed[0] = comm0;
    uint16_t fp = saved->owner->free_pages;
    saved->owner->free_pages = (uint16_t)(fp - 1);
    assert(!stag_rt_gc_check_invariants(rt));
    saved->owner->free_pages = fp;
    assert(stag_rt_gc_check_invariants(rt));
    stag_rt_collect(rt);
}

static void bounded_print(stag_rt_t *rt) {
    uint64_t *exn = stag_rt_static_alloc(rt, stag_header_inline(2, 2), 0);
    exn[0] = STAG_INVALID_ARGUMENT;
    void *text = stag_rt_static_alloc(rt, stag_header_bytes(8192), 0);
    exn[1] = (uintptr_t)text;
    FILE *out = test_tmpfile();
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
    stag_rt_set_args_utf8(rt, 3, args);
    uint64_t t0 = stag_rt_monotonic_ns(rt);
    uint64_t t1 = stag_rt_monotonic_ns(rt);
    assert(t1 >= t0);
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
    if (!STAG_SETJMP(frame.state.env)) { stag_rt_int_div(rt, 42, 0); abort(); }
    assert(stag_load_word(stag_rt_take_exn(rt)) == STAG_DIVISION_BY_ZERO);
    stag_rt_exn_push(rt, &frame);
    if (!STAG_SETJMP(frame.state.env)) { stag_rt_char_of_code(rt, 256); abort(); }
    assert(stag_load_word(stag_rt_take_exn(rt)) == STAG_INVALID_ARGUMENT);
    stag_rt_exn_push(rt, &frame);
    if (!STAG_SETJMP(frame.state.env)) { stag_rt_string_sub(rt, r[0], -1, 0); abort(); }
    assert(stag_load_word(stag_rt_take_exn(rt)) == STAG_INVALID_ARGUMENT);
    stag_rt_exn_push(rt, &frame);
    if (!STAG_SETJMP(frame.state.env)) { stag_rt_char_of_code(rt, -1); abort(); }
    assert(stag_load_word(stag_rt_take_exn(rt)) == STAG_INVALID_ARGUMENT);
    stag_rt_exn_push(rt, &frame);
    if (!STAG_SETJMP(frame.state.env)) { stag_rt_string_sub(rt, r[0], 1, INT64_MAX); abort(); }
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
            if (!STAG_SETJMP(frame.state.env)) {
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
    if (!STAG_SETJMP(frame.state.env)) { stag_rt_read_file(rt, r[1]); abort(); }
    assert(stag_load_word(stag_rt_take_exn(rt)) == STAG_SYS_ERROR);
    stag_rt_exn_push(rt, &frame);
    if (!STAG_SETJMP(frame.state.env)) { stag_rt_write_file(rt, r[1], r[0]); abort(); }
    assert(stag_load_word(stag_rt_take_exn(rt)) == STAG_SYS_ERROR);
#ifdef _WIN32
    static const char bad_path[] = "?:\\nonexistent_stag_dir\\child";
#else
    static const char bad_path[] = "/dev/null/child";
#endif
    const size_t path_len = sizeof bad_path - 1;
    r[1] = stag_rt_str_new(rt, (const uint8_t *)bad_path, path_len);
    for (int writing = 0; writing <= 1; ++writing) {
        stag_rt_exn_push(rt, &frame);
        if (!STAG_SETJMP(frame.state.env)) {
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
    stag_rt_set_args_utf8(rt, 0, NULL);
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

static size_t arena_committed_bytes(const stag_rt_t *rt) {
    size_t pages = 0;
    for (const arena *a = rt->free_arenas; a; a = a->next)
        pages += a->committed_pages;
    for (const arena *a = rt->full_arenas; a; a = a->next)
        pages += a->committed_pages;
    return pages * SLAB_PAGE;
}

static size_t test_decommit_granule(void) {
    size_t ps = test_page_size();
    return ps <= SLAB_PAGE ? 1 : ps / SLAB_PAGE;
}

/* Compute the exact committed bytes required by live OS-page granules across all arenas. */
static size_t live_granule_bytes(const stag_rt_t *rt, bool assert_exact) {
    size_t g = test_decommit_granule();
    if (g > ARENA_PAGES) return arena_committed_bytes(rt);
    size_t expected_pages = 0;
    const arena *lists[2] = { rt->free_arenas, rt->full_arenas };
    for (unsigned l = 0; l < 2; ++l) {
        for (const arena *a = lists[l]; a; a = a->next) {
            for (size_t idx = 0; idx < ARENA_PAGES; idx += g) {
                bool any_used = false;
                size_t comm_count = 0;
                for (size_t k = 0; k < g; ++k) {
                    size_t p = idx + k;
                    if ((a->used[p / 64] >> (p % 64)) & 1) any_used = true;
                    if ((a->committed[p / 64] >> (p % 64)) & 1) ++comm_count;
                }
                if (any_used) {
                    assert(comm_count == g);
                    expected_pages += g;
                } else if (assert_exact) {
                    assert(comm_count == 0);
                } else {
                    assert(comm_count == 0 || comm_count == g);
                }
            }
        }
    }
    size_t expected_bytes = expected_pages * SLAB_PAGE;
    if (assert_exact) assert(arena_committed_bytes(rt) == expected_bytes);
    return expected_bytes;
}

/* Deterministic, OS-page-size-agnostic verification that every arena's
   committed bitmap matches the exact union of live OS-page granules in used[]
   (used when reserve == 0, e.g. empty heap or min_words == 0). */
static size_t assert_committed_matches_granules(const stag_rt_t *rt) {
    return live_granule_bytes(rt, true);
}

#if defined(__linux__)
static size_t read_rss_bytes(void) {
    FILE *f = fopen("/proc/self/statm", "r");
    if (!f) return 0;
    unsigned long total = 0, resident = 0;
    int ok = fscanf(f, "%lu %lu", &total, &resident);
    fclose(f);
    if (ok != 2) return 0;
    return (size_t)resident * (size_t)sysconf(_SC_PAGESIZE);
}
#elif defined(_WIN32)
static size_t read_rss_bytes(void) {
    PROCESS_MEMORY_COUNTERS pmc;
    if (!GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof pmc)) return 0;
    return (size_t)pmc.WorkingSetSize;
}
#endif

static void slab_sizing_and_interior(stag_rt_t *rt) {
    /* Table-driven check across ALL 36 size classes: verify slab sizing,
       first- and last-slot interior-pointer GC marking, slot-end padding, and
       slab tail-padding rejection. */
    const bool saved_debug = rt->debug;
    stag_rt_collect(rt);

    for (unsigned cls = 0; cls < CLASSES; ++cls) {
        size_t words = cls < 8 ? (size_t)cls + 1 : (size_t)(5 + cls % 4) << (cls / 4 - 1);
        size_t stride = (words + 1) * 8;
        size_t expected_pages = stride <= 168 ? 1 : stride <= 456 ? 2 : 4;
        size_t cap = (expected_pages * SLAB_PAGE) / stride;
        size_t payload = words * 8 - 1; /* odd length exercises intra-slot padding */

        void **slots = calloc(cap, sizeof(void *));
        assert(slots);
        rt->debug = false;
        stag_rt_register_roots(rt, slots, cap);
        for (size_t i = 0; i < cap; ++i) {
            byte *p = stag_rt_gc_alloc(rt, stag_header_bytes(payload));
            memset(p, (int)(0x20 + cls + (i == cap - 1 ? 1 : 0)), payload);
            slots[i] = p;
        }
        slab *s = rt->slabs;
        assert(s->cls == cls && s->stride == stride && s->pages == expected_pages &&
               s->count == cap && s->owner != NULL);
        byte *p0 = slots[0];
        byte *plast = slots[cap - 1];
        /* Keep ONLY interior pointers into slot 0 and the last slot. */
        void *interior[2] = { p0 + payload / 2, plast + payload - 1 };
        stag_rt_register_roots(rt, interior, 2);
        stag_rt_unregister_roots(rt, slots);
        free(slots);

        rt->debug = saved_debug;
        stag_rt_collect(rt);
        assert(stag_rt_gc_check_invariants(rt));

        /* Both first and last slots survived via interior roots. */
        assert(stag_rt_heap_block_start(rt, p0 - 1) == NULL);
        assert(stag_rt_heap_block_start(rt, p0) == p0);
        assert(stag_rt_heap_block_start(rt, p0 + payload / 2) == p0);
        assert(stag_rt_heap_block_start(rt, p0 + payload - 1) == p0);
        assert(stag_rt_heap_block_start(rt, p0 + payload) == NULL);
        assert(p0[0] == (byte)(0x20 + cls) && p0[payload - 1] == (byte)(0x20 + cls));

        assert(stag_rt_heap_block_start(rt, plast - 1) == NULL);
        assert(stag_rt_heap_block_start(rt, plast) == plast);
        assert(stag_rt_heap_block_start(rt, plast + payload / 2) == plast);
        assert(stag_rt_heap_block_start(rt, plast + payload - 1) == plast);
        assert(stag_rt_heap_block_start(rt, plast + payload) == NULL);
        assert(plast[0] == (byte)(0x21 + cls) && plast[payload - 1] == (byte)(0x21 + cls));

        /* Every byte in the slab's unused tail padding must be rejected. */
        size_t tail_start = s->count * s->stride;
        size_t slab_bytes = s->pages * SLAB_PAGE;
        for (size_t off = tail_start; off < slab_bytes; ++off)
            assert(stag_rt_heap_block_start(rt, s->base + off) == NULL);

        stag_rt_unregister_roots(rt, interior);
        stag_rt_collect(rt);
        assert(!stag_rt_live_words(rt));
    }

    /* Table-driven check across large objects (arena-resident & oversized > 4 MiB). */
    static const struct { size_t payload; size_t pages; bool in_arena; } large_cases[] = {
        { SLAB_PAGE + 1,          2,                   true  },
        { 32768,                  3,                   true  },
        { PAGE,                   5,                   true  },
        { ARENA_BYTES - 8,        ARENA_PAGES,         true  },
        { ARENA_BYTES + 123,      ARENA_PAGES + 1,     false },
        { 2 * ARENA_BYTES + 123,  2 * ARENA_PAGES + 1, false },
    };
    enum { NLARGE = sizeof large_cases / sizeof large_cases[0] };
    void *interior_roots[NLARGE] = {0};
    byte *starts[NLARGE] = {0};
    stag_rt_register_roots(rt, interior_roots, NLARGE);
    for (size_t i = 0; i < NLARGE; ++i) {
        size_t n = large_cases[i].payload;
        byte *p = stag_rt_gc_alloc(rt, stag_header_bytes(n));
        slab *s = rt->slabs;
        assert(s->cls == CLASSES && s->pages == large_cases[i].pages);
        assert((s->owner != NULL) == large_cases[i].in_arena);
        p[0] = (byte)(0x80 + i);
        p[n - 1] = (byte)(0x90 + i);
        starts[i] = p;
        interior_roots[i] = p + n / 2 + 1;
        assert(stag_rt_heap_block_start(rt, p - 1) == NULL);
        assert(stag_rt_heap_block_start(rt, p + 17) == p);
        if (n > ARENA_BYTES + 32)
            assert(stag_rt_heap_block_start(rt, p + ARENA_BYTES + 17) == p);
        assert(stag_rt_heap_block_start(rt, interior_roots[i]) == p);
        assert(stag_rt_heap_block_start(rt, p + n - 1) == p);
        assert(stag_rt_heap_block_start(rt, p + n) == NULL);
    }
    stag_rt_collect(rt);
    assert(stag_rt_gc_check_invariants(rt));
    for (size_t i = 0; i < NLARGE; ++i) {
        size_t n = large_cases[i].payload;
        assert(stag_rt_heap_block_start(rt, interior_roots[i]) == starts[i]);
        assert(starts[i][0] == (byte)(0x80 + i));
        assert(starts[i][n - 1] == (byte)(0x90 + i));
    }
    stag_rt_unregister_roots(rt, interior_roots);
    stag_rt_collect(rt);
    assert(!stag_rt_live_words(rt));
}

static void occupancy_buckets_and_drain(stag_rt_t *rt) {
    /* Class 1: 2 words (16 B payload, 24 B stride) -> 682 slots per 16 KiB slab.
       Build one dense slab (~82% full -> bucket 0) and one sparse slab (~0.3%
       full -> bucket 4), verify new allocations pack into the dense slab while
       the sparse slab stays untouched and drains cleanly when its roots drop. */
    bool saved_debug = rt->debug;
    rt->debug = false;
    stag_rt_collect(rt);

    enum { CAP = 682, DENSE_KEEP = 560, SPARSE_KEEP = 2 };
    void **dense_roots = calloc(CAP, sizeof(void *));
    void **sparse_roots = calloc(CAP, sizeof(void *));
    assert(dense_roots && sparse_roots);
    stag_rt_register_roots(rt, dense_roots, CAP);
    stag_rt_register_roots(rt, sparse_roots, CAP);

    /* Fill Slab A completely. */
    for (size_t i = 0; i < CAP; ++i)
        dense_roots[i] = stag_rt_gc_alloc(rt, stag_header_bytes(16));
    slab *slab_a = rt->slabs;
    assert(slab_a->cls == 1 && slab_a->count == CAP);

    /* Fill Slab B completely. */
    for (size_t i = 0; i < CAP; ++i)
        sparse_roots[i] = stag_rt_gc_alloc(rt, stag_header_bytes(16));
    slab *slab_b = rt->slabs;
    assert(slab_b != slab_a && slab_b->cls == 1 && slab_b->count == CAP);

    /* Retain 560/682 (~82%) in Slab A and 2/682 (~0.3%) in Slab B. */
    for (size_t i = DENSE_KEEP; i < CAP; ++i) dense_roots[i] = NULL;
    for (size_t i = SPARSE_KEEP; i < CAP; ++i) sparse_roots[i] = NULL;
    stag_rt_collect(rt);
    assert(stag_rt_gc_check_invariants(rt));
    assert(rt->available[1][0] == slab_a);
    assert(rt->available[1][4] == slab_b);

    /* Allocate 100 objects: every single one must go into dense Slab A,
       never re-pinning sparse Slab B. */
    for (size_t i = 0; i < 100; ++i) {
        byte *p = stag_rt_gc_alloc(rt, stag_header_bytes(16));
        assert(inside(slab_a->base, slab_a->pages * SLAB_PAGE, p));
        assert(!inside(slab_b->base, slab_b->pages * SLAB_PAGE, p));
    }
    assert(stag_rt_gc_check_invariants(rt));

    /* Drop Slab B's 2 remaining survivors and collect: Slab B must free. */
    for (size_t i = 0; i < SPARSE_KEEP; ++i) sparse_roots[i] = NULL;
    size_t pages_before = rt->slab_pages;
    stag_rt_collect(rt);
    assert(rt->slab_pages == pages_before - 1);
    assert(rt->available[1][4] == NULL);
    assert(stag_rt_gc_check_invariants(rt));

    stag_rt_unregister_roots(rt, sparse_roots);
    stag_rt_unregister_roots(rt, dense_roots);
    free(sparse_roots);
    free(dense_roots);
    rt->debug = saved_debug;
    stag_rt_collect(rt);
    assert(!stag_rt_live_words(rt));
}

static void decommit_partial_arena(stag_rt_t *rt) {
    bool saved_debug = rt->debug;
    size_t saved_min_words = rt->min_words;
    rt->debug = false;
    stag_rt_collect(rt);

    const size_t g = test_decommit_granule();
    const size_t nslabs = (g * 3 <= ARENA_PAGES) ? (g * 3 >= 24 ? g * 3 : 24) : 24;
    enum { CAP = 682 };
    void **keepers = calloc(nslabs, sizeof(void *));
    assert(keepers);
    stag_rt_register_roots(rt, keepers, nslabs);

    /* Allocate nslabs full 16 KiB slabs inside a single 4 MiB arena, keeping 1 root per slab. */
    for (size_t s = 0; s < nslabs; ++s) {
        for (size_t i = 0; i < CAP; ++i) {
            void *p = stag_rt_gc_alloc(rt, stag_header_bytes(16));
            if (i == 0) keepers[s] = p;
        }
    }
    stag_rt_collect(rt);
    assert(stag_rt_arena_count(rt) == 1);
    assert(rt->slab_pages == nslabs);
    size_t comm_full = assert_committed_matches_granules(rt);
    assert(comm_full >= nslabs * SLAB_PAGE);

    /* Phase 0 (steady-state warm reserve): with default min_words (3 MiB
       reserve >> 384 KiB freed), dropping odd slabs keeps them warm and
       committed so the next cycle reuses them with zero page faults! */
    for (size_t s = 1; s < nslabs; s += 2) keepers[s] = NULL;
    stag_rt_collect(rt);
    assert(stag_rt_arena_count(rt) == 1);
    assert(rt->slab_pages == nslabs / 2);
    assert(arena_committed_bytes(rt) == comm_full);
    assert(stag_rt_gc_check_invariants(rt));

    /* Phase A (excess decommit above reserve): drop min_words to 0 so reserve
       is 0 pages and verify OS-page-size-agnostic granule decommit vs sibling retention. */
    rt->min_words = 0;
    stag_rt_collect(rt);
    assert(stag_rt_arena_count(rt) == 1);
    assert(stag_rt_gc_check_invariants(rt));
    (void)assert_committed_matches_granules(rt);

    /* Phase B: drop all remaining slabs in the first complete OS-page granule(s)
       while keeping slabs in later granule(s) live in the same arena. */
    size_t comm_after_granule_drop = comm_full;
    if (g * 2 <= nslabs && g <= ARENA_PAGES) {
        for (size_t s = 0; s < g; ++s) keepers[s] = NULL;
        stag_rt_collect(rt);
        assert(stag_rt_arena_count(rt) == 1);
        assert(stag_rt_gc_check_invariants(rt));
        comm_after_granule_drop = assert_committed_matches_granules(rt);
        assert(comm_after_granule_drop < comm_full);
    }

    /* Phase C: allocate fresh 1-page large slabs into the dropped/decommitted
       slots of the same arena and verify decommitted pages fault back in
       cleanly with committed bytes growing and no extra arena allocated. */
    bool *realloced = calloc(nslabs, sizeof(bool));
    assert(realloced);
    for (size_t s = 0; s < nslabs; ++s) {
        if (keepers[s]) continue;
        byte *q = stag_rt_gc_alloc(rt, stag_header_bytes(SLAB_PAGE - 8));
        memset(q, (int)(0xa0 + (s & 0x3f)), SLAB_PAGE - 8);
        keepers[s] = q;
        realloced[s] = true;
    }
    stag_rt_collect(rt);
    assert(stag_rt_arena_count(rt) == 1);
    for (size_t s = 0; s < nslabs; ++s) {
        if (!realloced[s]) continue;
        byte *q = keepers[s];
        byte want = (byte)(0xa0 + (s & 0x3f));
        assert(q[0] == want && q[SLAB_PAGE - 9] == want);
    }
    free(realloced);
    assert(stag_rt_gc_check_invariants(rt));
    size_t comm_after_recommit = assert_committed_matches_granules(rt);
    if (g * 2 <= nslabs && g <= ARENA_PAGES)
        assert(comm_after_recommit > comm_after_granule_drop);

    stag_rt_unregister_roots(rt, keepers);
    free(keepers);
    rt->min_words = saved_min_words;
    rt->debug = saved_debug;
    stag_rt_collect(rt);
    assert(!stag_rt_live_words(rt));
    if (g <= ARENA_PAGES) assert(assert_committed_matches_granules(rt) == 0);
}

static void fragmentation_and_rss_stress(stag_rt_t *rt) {
    /* Simulate the cold self-compile class-1 (24 B Cons/Box) pinning workload:
       allocate many simultaneously-live small 2-word objects, retain 0.05%
       (1 in 2000) phase-1 survivors, verify headroom-bounded decommit + arena
       unmap, run phase-2 churn, then tear down to 0 committed bytes. */
    const bool debug = rt->debug;
    const size_t total = debug ? 2000 : 1500000;
    const size_t keep_stride = debug ? 200 : 2000;
    const size_t keep_count = total / keep_stride;
    const size_t churn_batches = debug ? 2 : 10;
    const size_t churn_per_batch = debug ? 200 : 100000;

    stag_rt_collect(rt);
    void **phase1 = calloc(total, sizeof(void *));
    void **survivors = calloc(keep_count, sizeof(void *));
    assert(phase1 && survivors);
    stag_rt_register_roots(rt, phase1, total);
    stag_rt_register_roots(rt, survivors, keep_count);

    size_t kept = 0;
    for (size_t i = 0; i < total; ++i) {
        uint64_t *p = stag_rt_gc_alloc(rt, stag_header_bytes(16));
        p[0] = i;
        p[1] = ~i;
        phase1[i] = p;
        if (i % keep_stride == 0 && kept < keep_count)
            survivors[kept++] = p;
    }
    assert(kept == keep_count);
    size_t peak_slab_bytes = rt->slab_pages * SLAB_PAGE;
    size_t peak_arenas = stag_rt_arena_count(rt);
#if defined(__linux__) || defined(_WIN32)
    size_t peak_rss = read_rss_bytes();
#endif

    /* Drop 99.95% of phase-1 objects, keeping only sparse survivors. */
    stag_rt_unregister_roots(rt, phase1);
    free(phase1);
    stag_rt_collect(rt);
    assert(stag_rt_gc_check_invariants(rt));
    size_t pinned_slab_bytes = rt->slab_pages * SLAB_PAGE;
    /* Each survivor can pin at most one 16 KiB slab (4x better than 64 KiB). */
    assert(pinned_slab_bytes <= keep_count * SLAB_PAGE);
    size_t live_gran = live_granule_bytes(rt, false);
    size_t pinned_comm_bytes = arena_committed_bytes(rt);
    size_t reserve_bytes = stag_sweep_reserve_pages(rt) * SLAB_PAGE;
    size_t g_bytes = test_decommit_granule() * SLAB_PAGE;
    assert(pinned_comm_bytes >= live_gran);
    if (test_decommit_granule() <= ARENA_PAGES)
        assert(pinned_comm_bytes <= live_gran + reserve_bytes + g_bytes);
    for (size_t k = 0; k < keep_count; ++k) {
        byte *p = survivors[k];
        assert(stag_rt_heap_block_start(rt, p + 9) == p);
    }
#if defined(__linux__) || defined(_WIN32)
    size_t pinned_rss = read_rss_bytes();
#endif

    /* Phase-2 churn: allocate and drop 24 B objects across batches. */
    for (size_t b = 0; b < churn_batches; ++b) {
        for (size_t i = 0; i < churn_per_batch; ++i) {
            uint64_t *p = stag_rt_gc_alloc(rt, stag_header_bytes(16));
            p[0] = b ^ i;
        }
        stag_rt_collect(rt);
    }
    assert(stag_rt_gc_check_invariants(rt));
    size_t post_churn_slab_bytes = rt->slab_pages * SLAB_PAGE;
    assert(post_churn_slab_bytes <= keep_count * SLAB_PAGE);

    /* Verify all survivors and interior-pointer lookups remain intact. */
    for (size_t k = 0; k < keep_count; ++k) {
        uint64_t *p = survivors[k];
        size_t idx = k * keep_stride;
        assert(stag_rt_heap_block_start(rt, (byte *)p + 15) == p);
        assert(p[0] == idx && p[1] == ~idx);
    }

    stag_rt_unregister_roots(rt, survivors);
    free(survivors);
    stag_rt_collect(rt);
    assert(!stag_rt_live_words(rt));
    assert(rt->slab_pages == 0);
    assert(stag_rt_arena_count(rt) == 1);
    assert(rt->bits <= 6);
    if (test_decommit_granule() <= ARENA_PAGES)
        assert(assert_committed_matches_granules(rt) == 0);
    assert(stag_rt_gc_check_invariants(rt));

    /* Verify 4 MiB chunk-index shrinking & post-shrink interior lookup. */
    if (!debug) {
        enum { NCHUNKS = 52 };
        void *big[NCHUNKS] = {0};
        stag_rt_register_roots(rt, big, NCHUNKS);
        for (size_t i = 0; i < NCHUNKS; ++i)
            big[i] = stag_rt_gc_alloc(rt, stag_header_bytes(ARENA_BYTES - 8));
        unsigned grown_bits = rt->bits;
        assert(grown_bits >= 7);
        for (size_t i = 1; i < NCHUNKS; ++i) big[i] = NULL;
        stag_rt_collect(rt);
        assert(rt->bits < grown_bits);
        assert(stag_rt_heap_block_start(rt, (byte *)big[0] + ARENA_BYTES / 2) == big[0]);
        assert(stag_rt_gc_check_invariants(rt));
        stag_rt_unregister_roots(rt, big);
        stag_rt_collect(rt);
        assert(!stag_rt_live_words(rt) && stag_rt_arena_count(rt) == 1);
    }

#if defined(__linux__) || defined(_WIN32)
    size_t after_rss = read_rss_bytes();
    if (!debug && peak_rss > 0 && pinned_rss > 0 && after_rss > 0) {
        printf("  [frag/rss] peak_slabs=%.1f MiB (%zu arenas) pinned_slabs=%.1f MiB "
               "post_churn_slabs=%.1f MiB pinned_comm=%.1f MiB "
               "peak_rss=%.1f MiB pinned_rss=%.1f MiB after_rss=%.1f MiB\n",
               (double)peak_slab_bytes / (1024.0 * 1024.0), peak_arenas,
               (double)pinned_slab_bytes / (1024.0 * 1024.0),
               (double)post_churn_slab_bytes / (1024.0 * 1024.0),
               (double)pinned_comm_bytes / (1024.0 * 1024.0),
               (double)peak_rss / (1024.0 * 1024.0),
               (double)pinned_rss / (1024.0 * 1024.0),
               (double)after_rss / (1024.0 * 1024.0));
    }
#else
    (void)peak_slab_bytes;
    (void)peak_arenas;
#endif
}

#ifdef _WIN32
static void windows_argv_io_and_checkpoint(void) {
    wchar_t exe[MAX_PATH], dir[MAX_PATH], ev_path[MAX_PATH], out_path[MAX_PATH];
    DWORD elen = GetModuleFileNameW(NULL, exe, MAX_PATH);
    assert(elen > 0 && elen < MAX_PATH);
    DWORD dlen = GetTempPathW(MAX_PATH, dir);
    assert(dlen > 0 && dlen < MAX_PATH);
    assert(GetTempFileNameW(dir, L"sev", 0, ev_path) != 0);
    assert(GetTempFileNameW(dir, L"sot", 0, out_path) != 0);

    SECURITY_ATTRIBUTES sa;
    memset(&sa, 0, sizeof sa);
    sa.nLength = sizeof sa;
    sa.bInheritHandle = TRUE;
    HANDLE out_h = CreateFileW(out_path, GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    assert(out_h != INVALID_HANDLE_VALUE);

    assert(SetEnvironmentVariableW(L"STAG_EVENTS_FILE", ev_path));
    wchar_t cmd[MAX_PATH + 128];
    int n = swprintf(cmd, sizeof cmd / sizeof cmd[0],
                     L"\"%ls\" --win-argv-checkpoint \"caf\u00e9\" \"\u65e5\u672c\u8a9e\"", exe);
    assert(n > 0 && (size_t)n < sizeof cmd / sizeof cmd[0]);

    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof si);
    memset(&pi, 0, sizeof pi);
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = out_h;
    si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    assert(CreateProcessW(exe, cmd, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi));
    SetEnvironmentVariableW(L"STAG_EVENTS_FILE", NULL);
    CloseHandle(out_h);
    assert(WaitForSingleObject(pi.hProcess, INFINITE) == WAIT_OBJECT_0);
    DWORD code = 1;
    assert(GetExitCodeProcess(pi.hProcess, &code));
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    assert(code == 0);

    /* Verify stdout bytes are exact LF (no CRLF translation) and checkpoint offset matches. */
    FILE *fout = _wfopen(out_path, L"rb");
    assert(fout);
    char out_buf[64] = {0};
    size_t out_n = fread(out_buf, 1, sizeof out_buf - 1, fout);
    fclose(fout);
    assert(out_n == 12 && !memcmp(out_buf, "hello\nworld\n", 12));

    FILE *fev = _wfopen(ev_path, L"rb");
    assert(fev);
    char ev_buf[128] = {0};
    size_t ev_n = fread(ev_buf, 1, sizeof ev_buf - 1, fev);
    fclose(fev);
    assert(ev_n == strlen("checkpoint 42 6\ncheckpoint 99 12\n"));
    assert(!strcmp(ev_buf, "checkpoint 42 6\ncheckpoint 99 12\n"));

    DeleteFileW(ev_path);
    DeleteFileW(out_path);
}

static int run_win_argv_checkpoint_child(int argc, char **argv) {
    stag_rt_t *rt = stag_rt_init();
    stag_rt_set_args(rt, (int32_t)argc, argv);
    uint64_t r[3] = {0};
    stag_rt_register_roots(rt, r, 3);
    r[0] = stag_rt_argv(rt);
    r[1] = stag_rt_char_to_string(rt, '|');
    r[2] = stag_rt_string_concat(rt, r[1], r[0]);
    static const char expected[] = "--win-argv-checkpoint|caf\xc3\xa9|\xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e";
    assert(stag_str_len(r[2]) == sizeof expected - 1);
    assert(!memcmp(stag_str_data(r[2]), expected, sizeof expected - 1));
    /* Also verify UTF-8 filename write/read round-trip via host.c. */
    wchar_t dir[MAX_PATH];
    DWORD dlen = GetTempPathW(MAX_PATH, dir);
    assert(dlen > 0 && dlen < MAX_PATH);
    char utf8_dir[MAX_PATH * 4];
    int ulen = WideCharToMultiByte(CP_UTF8, 0, dir, -1, utf8_dir, (int)sizeof utf8_dir, NULL, NULL);
    assert(ulen > 0);
    char fpath[MAX_PATH * 4 + 64];
    snprintf(fpath, sizeof fpath, "%sstag_utf8_caf\xc3\xa9_%lu.tmp",
             utf8_dir, (unsigned long)GetCurrentProcessId());
    r[0] = stag_rt_str_new(rt, (const uint8_t *)fpath, strlen(fpath));
    r[1] = stag_rt_str_new(rt, (const uint8_t *)"line1\nline2\n", 12);
    stag_rt_write_file(rt, r[0], r[1]);
    r[2] = stag_rt_read_file(rt, r[0]);
    assert(stag_str_len(r[2]) == 12 && !memcmp(stag_str_data(r[2]), "line1\nline2\n", 12));
    wchar_t wfpath[MAX_PATH * 2];
    int wlen = MultiByteToWideChar(CP_UTF8, 0, fpath, -1, wfpath, (int)(sizeof wfpath / sizeof wfpath[0]));
    assert(wlen > 0);
    DeleteFileW(wfpath);

    /* Verify exact binary stdout + stag2_checkpoint offsets. */
    r[0] = stag_rt_str_new(rt, (const uint8_t *)"hello", 5);
    stag_rt_print_endline(rt, r[0]);
    stag2_checkpoint(42);
    r[0] = stag_rt_str_new(rt, (const uint8_t *)"world", 5);
    stag_rt_print_endline(rt, r[0]);
    stag2_checkpoint(99);
    stag_rt_unregister_roots(rt, r);
    stag_rt_destroy(rt);
    return 0;
}
#endif

int main(int argc, char **argv) {
#ifdef _WIN32
    if (argc == 3 && !strcmp(argv[1], "--guard-op")) {
        SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
        _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
        stag_rt_t *rt = stag_rt_init();
        invalid_operation(rt, (unsigned)atoi(argv[2]));
        _exit(0);
    }
    if (argc >= 2 && !strcmp(argv[1], "--win-argv-checkpoint")) {
        return run_win_argv_checkpoint_child(argc, argv);
    }
#else
    (void)argc;
    (void)argv;
#endif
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
    slab_sizing_and_interior(rt);
    occupancy_buckets_and_drain(rt);
    decommit_partial_arena(rt);
    fragmentation_and_rss_stress(rt);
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
#ifdef _WIN32
    windows_argv_io_and_checkpoint();
#endif
    puts("Native runtime tests passed");
    return 0;
}
