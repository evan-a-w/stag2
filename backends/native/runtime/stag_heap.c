#define _POSIX_C_SOURCE 200809L
#include "stag_rt_internal.h"

static _Thread_local stag_rt_t *current;
static uint64_t empty_block[2] = { STAG_COLOR_IMMORTAL | (STAG_KIND_PTR_ONLY << STAG_KIND_SHIFT), 0 };
static uint64_t empty_bytes[2] = { STAG_COLOR_IMMORTAL | (STAG_KIND_BYTES << STAG_KIND_SHIFT), 0 };
void *stag_rt_empty_block(void) { return &empty_block[1]; }
void *stag_rt_empty_bytes(void) { return &empty_bytes[1]; }

void stag_rt_set_args(stag_rt_t *rt, int32_t argc, char **argv) {
    rt->argc = argc;
    rt->argv = argv;
}

void stag_rt_get_args(const stag_rt_t *rt, int32_t *argc_out, char ***argv_out) {
    if (argc_out) *argc_out = rt ? rt->argc : 0;
    if (argv_out) *argv_out = rt ? rt->argv : NULL;
}

stag_rt_t *stag_rt_current(void) { return current; }

stag_rt_t *stag_rt_init(void) {
    if (current) abort();
    stag_rt_t *rt = calloc(1, sizeof *rt);
    if (!rt) abort();
    current = rt;
    rt->heap_lo = UINTPTR_MAX;
    rt->threshold = rt->min_words = 262144;
    rt->space_overhead = 120;
    rt->next_exn_tag = STAG_SYS_ERROR + 1;
#ifdef STAG_GC_DEBUG
    rt->debug = true;
#else
    const char *debug = getenv("STAG_GC_DEBUG");
    rt->debug = debug && !strcmp(debug, "1");
#endif
    return rt;
}

stag_rt_t *stag_rt_init_v2(void) { return stag_rt_init(); }

void *stag_rt_get_live_state(const stag_rt_t *rt) {
    return rt ? rt->live_state : NULL;
}

void stag_rt_set_live_state(stag_rt_t *rt, void *state,
                            void (*pre_destroy)(stag_rt_t *, void *),
                            void (*post_destroy)(void *)) {
    if (!rt) return;
    rt->live_state = state;
    rt->live_pre_destroy = pre_destroy;
    rt->live_post_destroy = post_destroy;
}

void *stag_rt_get_output_sink(const stag_rt_t *rt) {
    return rt ? rt->output_sink : NULL;
}

void stag_rt_set_output_sink(stag_rt_t *rt, void *sink) {
    if (!rt) return;
    rt->output_sink = sink;
}

void stag_rt_shutdown_live(stag_rt_t *rt) {
    if (!rt || current != rt) return;
    void *state = rt->live_state;
    void (*pre)(stag_rt_t *, void *) = rt->live_pre_destroy;
    void (*post)(void *) = rt->live_post_destroy;
    rt->live_state = NULL;
    rt->live_pre_destroy = NULL;
    rt->live_post_destroy = NULL;
    if (pre) pre(rt, state);
    if (post) post(state);
}

void stag_rt_destroy(stag_rt_t *rt) {
    if (!rt || current != rt) abort();
    void *state = rt->live_state;
    void (*pre)(stag_rt_t *, void *) = rt->live_pre_destroy;
    void (*post)(void *) = rt->live_post_destroy;
    rt->live_state = NULL;
    rt->live_pre_destroy = NULL;
    rt->live_post_destroy = NULL;
    if (pre) pre(rt, state);
    stag_rt_sweep(rt, true);
    stag_rt_free_stacks(rt);
    while (rt->globals) stag_rt_unregister_roots(rt, rt->globals->base);
    for (size_t i = 0; i < rt->nnames; ++i) free(rt->names[i].name);
    free(rt->overflow_args);
    free(rt->ffi_marks);
    free(rt->ffi_pins);
    free(rt->names);
    free(rt->constants);
    free(rt->index);
    free(rt->work);
    free(rt);
    current = NULL;
    if (post) post(state);
}

uint64_t *stag_rt_call_args(stag_rt_t *rt, size_t count) {
    if (!rt) abort();
    if (count <= STAG_INLINE_CALL_ARGS) return rt->call_args;
    if (count > rt->overflow_args_cap) {
        rt->overflow_args = resize(rt->overflow_args, count, sizeof *rt->overflow_args);
        rt->overflow_args_cap = count;
    }
    return rt->overflow_args;
}

size_t stag_rt_live_words(const stag_rt_t *rt) { return rt->live; }
size_t stag_rt_arena_count(const stag_rt_t *rt) {
    size_t n = 0;
    for (arena *a = rt->arenas; a; a = a->next) ++n;
    return n;
}

static void insert(stag_rt_t *rt, slab *s) {
    size_t old = (size_t)1 << rt->bits;
    rt->pages += s->pages;
    if (rt->pages * 4 > old * 3) {
        entry *prev = rt->index;
        if (!prev) rt->bits = 4;
        while (rt->pages * 4 > ((size_t)1 << rt->bits) * 3) ++rt->bits;
        rt->index = calloc((size_t)1 << rt->bits, sizeof(entry));
        if (!rt->index) abort();
        if (prev) {
            for (size_t i = 0; i < old; ++i)
                if (prev[i].owner) rt->index[locate(rt, prev[i].page)] = prev[i];
            free(prev);
        }
    }
    for (size_t i = 0; i < s->pages; ++i) {
        uintptr_t page = ((uintptr_t)s->base >> PAGE_BITS) + i;
        rt->index[locate(rt, page)] = (entry){page, s};
    }
}
void stag_rt_page_remove(stag_rt_t *rt, uintptr_t page) {
    size_t hole = locate(rt, page), mask = ((size_t)1 << rt->bits) - 1;
    for (size_t i = (hole + 1) & mask; rt->index[i].owner; i = (i + 1) & mask) {
        size_t start = stag_rt_page_home(rt->index[i].page, rt->bits);
        if (((hole - start) & mask) < ((i - start) & mask)) {
            rt->index[hole] = rt->index[i];
            hole = i;
        }
    }
    rt->index[hole].owner = NULL;
    --rt->pages;
}

bool stag_rt_heap_index_valid(const stag_rt_t *rt) {
    size_t occupied = 0;
    bool found_hint = !rt->hint;
    for (arena *a = rt->arenas; a; a = a->next) {
        if (a == rt->hint) found_hint = true;
        for (size_t i = 0; i < ARENA_PAGES; ++i) {
            if (!((a->used >> i) & 1)) continue;
            if (!rt->index) return false;
            uintptr_t page = ((uintptr_t)a->base >> PAGE_BITS) + i;
            slab *s = rt->index[locate(rt, page)].owner;
            if (!s || s->owner != a || !inside(s->base, s->pages * PAGE, a->base + i * PAGE))
                return false;
            ++occupied;
        }
    }
    if (!found_hint) return false;
    size_t available[CLASSES] = {0};
    for (slab *s = rt->slabs; s; s = s->next) {
        if (!rt->index || s->cls > CLASSES || !s->pages ||
            (s->pages <= ARENA_PAGES) != (s->owner != NULL)) return false;
        if (s->owner) {
            if (s->pages > occupied) return false;
            occupied -= s->pages;
        }
        for (size_t i = 0; i < s->pages; ++i) {
            uintptr_t page = ((uintptr_t)s->base >> PAGE_BITS) + i;
            if (rt->index[locate(rt, page)].owner != s) return false;
        }
        if (s->first != UINT16_MAX) {
            if (s->cls >= CLASSES) return false;
            ++available[s->cls];
        }
    }
    for (unsigned i = 0; i < CLASSES; ++i) {
        for (slab *s = rt->available[i]; s; s = s->available) {
            if (!available[i] || s->cls != i || s->first == UINT16_MAX) return false;
            --available[i];
        }
        if (available[i]) return false;
    }
    return !occupied;
}

void *stag_rt_heap_block_start(const stag_rt_t *rt, const void *p) {
    size_t room, bytes;
    byte *block = heap_slot(rt, (uintptr_t)p, &room);
    if (!block || !checked_block(block, room, &bytes)) return NULL;
    return inside(block, extent(block), p) ? block : NULL;
}

/* Exact through eight words, then four equal steps per doubling.
   Index words - 1 so a boundary belongs to the smaller class. */
static unsigned word_class(size_t words) {
    if (words <= 8) return (unsigned)words - 1;
    if (words > 1024) return CLASSES;
    unsigned shift = 61 - __builtin_clzll(words - 1);
    return 4 * shift + ((words - 1) >> shift);
}
static size_t class_words(unsigned cls) {
    return cls < 8 ? cls + 1 : (5 + cls % 4) << (cls / 4 - 1);
}
static byte *pages(stag_rt_t *rt, size_t count) {
    void *p;
    if (posix_memalign(&p, PAGE, count * PAGE)) abort();
    uintptr_t start = (uintptr_t)p, end = start + count * PAGE;
    if (end < start) abort();
    if (start < rt->heap_lo) rt->heap_lo = start;
    if (end > rt->heap_hi) rt->heap_hi = end;
    return p;
}
static uint64_t page_mask(size_t count) {
    return UINT64_MAX >> (ARENA_PAGES - count);
}
static byte *get_pages(stag_rt_t *rt, slab *s) {
    if (s->pages > ARENA_PAGES) return pages(rt, s->pages);
    uint64_t mask = page_mask(s->pages);
    arena *start = rt->hint ? rt->hint : rt->arenas;
    if (start) {
        arena *a = start;
        do {
            if (a->used != UINT64_MAX) {
                for (size_t i = 0; i <= ARENA_PAGES - s->pages; ++i) {
                    if (a->used & (mask << i)) continue;
                    a->used |= mask << i;
                    s->owner = a;
                    rt->hint = a->used == UINT64_MAX && a->next ? a->next : a;
                    return a->base + i * PAGE;
                }
            }
            a = a->next ? a->next : rt->arenas;
        } while (a != start);
    }
    arena *fresh = resize(NULL, 1, sizeof *fresh);
    *fresh = (arena){NULL, pages(rt, ARENA_PAGES), mask};
    if (start) {
        fresh->next = start->next;
        start->next = fresh;
    } else rt->arenas = fresh;
    s->owner = rt->hint = fresh;
    return fresh->base;
}
static void vacate(stag_rt_t *rt, slab *s, size_t i) {
    byte *p = s->base + i * s->stride + 8;
    stag_header_store(p, stag_header_make(STAG_KIND_FREE, s->stride / 8 - 1));
    if (rt->debug) memset(p, 0x55, s->stride - 8);
    s->links[i] = s->first;
    s->first = (uint16_t)i;
}
static slab *new_slab(stag_rt_t *rt, unsigned cls, size_t bytes) {
    bool large = cls == CLASSES;
    size_t stride = large ? bytes + 8 : (class_words(cls) + 1) * 8;
    size_t n = large ? 1 : PAGE / stride;
    slab *s = resize(NULL, 1, sizeof *s + n * sizeof(uint16_t));
    *s = (slab){.next = rt->slabs, .pages = (stride + PAGE - 1) / PAGE,
                .stride = stride, .count = n, .cls = cls, .first = UINT16_MAX,
                .magic = large ? 0 : (UINT64_C(0xffffffff) / stride + 1)};
    s->base = get_pages(rt, s);
    for (size_t i = n; i; --i) vacate(rt, s, i - 1);
    insert(rt, s);
    return rt->slabs = s;
}
static void *allocate(stag_rt_t *rt, uint64_t h, size_t cap) {
    if (stag_header_color(h) != STAG_COLOR_UNMARKED) abort();
    size_t bytes = payload_size(h, cap), words = bytes / 8;
    if (rt->debug || rt->live + words > rt->threshold) stag_rt_collect(rt);
    if (!words) return initialise(NULL, h, cap, 0);
    unsigned cls = word_class(words);
    slab *s = cls < CLASSES ? rt->available[cls] : NULL;
    if (!s) s = new_slab(rt, cls, bytes);
    unsigned i = s->first;
    s->first = s->links[i];
    if (cls < CLASSES) rt->available[cls] = s->first == UINT16_MAX ? s->available : s;
    rt->live += words;
    return initialise(s->base + i * s->stride + 8, h, cap, bytes);
}
void *stag_rt_gc_alloc(stag_rt_t *rt, uint64_t h) { return allocate(rt, h, 0); }
void *stag_rt_gc_alloc_array(stag_rt_t *rt, const stag_array_desc_t *d, size_t cap) {
    return allocate(rt, stag_header_array(d), cap);
}

void stag_rt_sweep(stag_rt_t *rt, bool destroy) {
    memset(rt->available, 0, sizeof rt->available);
    for (slab **link = &rt->slabs; *link;) {
        slab *s = *link;
        bool keep = false;
        if (!destroy) for (size_t i = 0; i < s->count; ++i) {
            byte *block = s->base + i * s->stride + 8;
            uint64_t h = stag_header_load(block);
            if (stag_header_kind(h) == STAG_KIND_FREE) continue;
            if (stag_header_color(h) == STAG_COLOR_MARKED) {
                stag_header_store(block, stag_header_recolor(h, STAG_COLOR_UNMARKED));
                keep = true;
            } else {
                size_t words;
                if (stag_header_kind(h) == STAG_KIND_DESC_ARRAY) {
                    size_t bytes;
                    if (!checked_block(block, s->stride - 8, &bytes)) abort();
                    words = bytes / 8;
                } else words = stag_header_size_words(h, 0);
                if (words > rt->live) abort();
                rt->live -= words;
                vacate(rt, s, i);
            }
        }
        if (keep) {
            if (s->cls < CLASSES && s->first != UINT16_MAX) {
                s->available = rt->available[s->cls];
                rt->available[s->cls] = s;
            }
            link = &s->next;
        } else {
            for (size_t i = 0; i < s->pages; ++i)
                stag_rt_page_remove(rt, ((uintptr_t)s->base >> PAGE_BITS) + i);
            if (s->owner) {
                size_t page = (size_t)(s->base - s->owner->base) / PAGE;
                s->owner->used &= ~(page_mask(s->pages) << page);
                rt->hint = s->owner;
            } else free(s->base);
            *link = s->next;
            free(s);
        }
    }
    for (arena **link = &rt->arenas; *link;) {
        arena *a = *link;
        if (destroy || (!a->used && link != &rt->arenas)) {
            *link = a->next;
            if (rt->hint == a) rt->hint = rt->arenas;
            free(a->base);
            free(a);
        } else link = &a->next;
    }
}

const uint8_t *stag_str_data(stag_str_t s) { return (const uint8_t *)(uintptr_t)s; }
size_t stag_str_len(stag_str_t s) {
    uint64_t h = stag_header_load(stag_str_data(s));
    if (stag_header_kind(h) != STAG_KIND_BYTES) abort();
    return stag_header_payload(h);
}
size_t stag_rt_ffi_enter(stag_rt_t *rt) {
    if (rt->ffi_depth == rt->ffi_room) {
        rt->ffi_room = rt->ffi_room ? 2 * rt->ffi_room : 8;
        rt->ffi_marks = resize(rt->ffi_marks, rt->ffi_room, sizeof *rt->ffi_marks);
    }
    rt->ffi_marks[rt->ffi_depth++] = (ffi_mark_entry){
        .pin_count = rt->pin_count,
        .prev_alloc_allowed = rt->ffi_alloc_allowed,
    };
    rt->ffi_alloc_allowed = true;
    return rt->ffi_depth;
}
void stag_rt_ffi_leave(stag_rt_t *rt, size_t mark) {
    if (!mark || mark != rt->ffi_depth) abort();
    ffi_mark_entry prev = rt->ffi_marks[--rt->ffi_depth];
    rt->pin_count = prev.pin_count;
    rt->ffi_alloc_allowed = prev.prev_alloc_allowed;
}
bool stag_rt_ffi_suspend(stag_rt_t *rt) {
    if (!rt) abort();
    bool saved = rt->ffi_alloc_allowed;
    rt->ffi_alloc_allowed = false;
    return saved;
}
void stag_rt_ffi_resume(stag_rt_t *rt, bool saved) {
    if (!rt) abort();
    rt->ffi_alloc_allowed = saved;
}
stag_str_t stag_rt_str_new(stag_rt_t *rt, const uint8_t *data, size_t len) {
    if (!len) return (uintptr_t)stag_rt_empty_bytes();
    if (!rt || !data) abort();
    uintptr_t addr = (uintptr_t)data;
    void *root = addr >= rt->heap_lo && addr < rt->heap_hi
        ? stag_rt_heap_block_start(rt, data) : NULL;
    if (root) stag_rt_register_roots(rt, &root, 1);
    void *p = stag_rt_gc_alloc(rt, stag_header_bytes(len));
    memcpy(p, data, len);
    if (root) stag_rt_unregister_roots(rt, &root);
    return (uintptr_t)p;
}
stag_str_t stag_str_new(const uint8_t *data, size_t len) {
    if (!current || !current->ffi_alloc_allowed) abort();
    if (!len) return (uintptr_t)stag_rt_empty_bytes();
    stag_str_t s = stag_rt_str_new(current, data, len);
    if (current->pin_count == current->pin_room) {
        current->pin_room = current->pin_room ? 2 * current->pin_room : 16;
        current->ffi_pins = resize(current->ffi_pins, current->pin_room, sizeof(void *));
    }
    current->ffi_pins[current->pin_count++] = (void *)(uintptr_t)s;
    return s;
}
