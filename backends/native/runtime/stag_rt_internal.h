#ifndef STAG_RT_INTERNAL_H
#define STAG_RT_INTERNAL_H
#include "stag_rt.h"

_Static_assert(sizeof(unsigned long long) == 8, "64-bit unsigned long long");
_Static_assert(sizeof(unsigned) == sizeof(uint32_t), "32-bit unsigned");

enum {
    PAGE_BITS = 16,
    PAGE = 1 << PAGE_BITS,
    SLAB_PAGE_BITS = 14,
    SLAB_PAGE = 1 << SLAB_PAGE_BITS,
    ARENA_BITS = 22,
    ARENA_BYTES = 1 << ARENA_BITS,
    ARENA_PAGES = ARENA_BYTES / SLAB_PAGE,
    ARENA_WORDS = ARENA_PAGES / 64,
    CLASSES = 36,
    OCC_BUCKETS = 5
};
_Static_assert(ARENA_BYTES == 64 * PAGE, "4 MiB arenas");
_Static_assert(ARENA_PAGES == ARENA_WORDS * 64, "arena page bitmap multiple of 64");
_Static_assert(OCC_BUCKETS <= 8, "avail_mask fits in uint8_t");
typedef unsigned char byte;
typedef struct slab slab;
typedef struct arena {
    struct arena *next, *prev;
    byte *base;
    uint64_t used[ARENA_WORDS];
    uint64_t committed[ARENA_WORDS];
    uint16_t free_pages;
    uint16_t committed_pages;
    bool in_full_list;
    slab *slabs[ARENA_PAGES];
} arena;
struct slab {
    struct slab *next, *available;
    arena *owner;
    byte *base;
    size_t pages, stride, count, magic;
    unsigned cls;
    uint16_t first, links[];
};
_Static_assert(_Alignof(arena) >= 2 && _Alignof(slab) >= 2, "entry.owner bit-0 tag");
typedef struct { uintptr_t page; void *owner; } entry;
typedef struct roots {
    struct roots *next;
    void *base;
    size_t words;
} roots;
typedef struct segment {
    struct segment *prev;
    size_t used, size;
    byte data[];
} segment;
typedef struct {
    segment *data;
    stag_region_mark_t mark;
    size_t prev_active;
    stag_shadow_frame_t *enter_frame;
} region_entry;
typedef struct { uint32_t id; char *name; } exn_name;
typedef struct {
    size_t pin_count;
    bool prev_alloc_allowed;
} ffi_mark_entry;
struct stag_rt {
    stag_shadow_stack_abi_t shadow;
    uint64_t call_args[STAG_INLINE_CALL_ARGS];
    uint64_t *overflow_args;
    size_t overflow_args_cap;
    int32_t argc;
    char **argv;
#ifdef _WIN32
    int32_t owned_argc;
    char **owned_argv;
#endif
    struct chunk *spare;
    arena *free_arenas, *full_arenas;
    void **ffi_pins;
    ffi_mark_entry *ffi_marks;
    size_t pin_count, pin_room, ffi_depth, ffi_room;
    bool ffi_alloc_allowed;
    slab *slabs, *available[CLASSES][OCC_BUCKETS];
    uint8_t avail_mask[CLASSES];
    entry *index;
    unsigned bits;
    uintptr_t heap_lo, heap_hi;
    size_t pages, slab_pages, live, threshold, min_words, space_overhead;
    bool debug;
    roots *globals;
    void **work;
    size_t todo, room;
    const void **constants;
    size_t nconstants;
    segment *statics, *spare_seg;
    region_entry *regions;
    size_t active;
    size_t depth, reserved;
    uint64_t generation;
    stag_exn_frame_t *handler;
    void *pending;
    exn_name *names;
    size_t nnames, name_room;
    uint64_t next_exn_tag;
    int64_t next_fresh_tag;
    /* Shared by all VM modules on this mutator, including nested calls. */
    uint32_t vm_exec_depth, vm_total_call_depth;
    void *live_state;
    void (*live_pre_destroy)(struct stag_rt *, void *);
    void (*live_post_destroy)(void *);
    void *output_sink;
    struct stag_vm_module *vm_modules;
};
_Static_assert(offsetof(struct stag_rt, shadow) == 0, "shadow stack ABI prefix");
_Static_assert(sizeof(stag_shadow_stack_abi_t) == STAG_CALL_ARGS_OFFSET, "shadow stack ABI size");
_Static_assert(offsetof(struct stag_rt, call_args) == STAG_CALL_ARGS_OFFSET, "call_args ABI offset");

static inline void *resize(void *p, size_t n, size_t unit) {
    if (!n || n > PTRDIFF_MAX / unit) abort();
    void *q = realloc(p, n * unit);
    if (!q) abort();
    return q;
}
static inline bool valid_bitmap(size_t words, size_t limit, const uint64_t *map) {
    if (limit > words) return false;
    return !(limit % 64) || !(map[limit / 64] >> (limit % 64));
}
/* Check multiplication and available storage before inspecting bitmap
   tails. The public ABI size operation aborts on overflow. */
static inline bool checked_size(uint64_t h, size_t cap, size_t room, size_t *bytes) {
    const uint64_t reserved = ((UINT64_C(1) << STAG_PAYLOAD_SHIFT) - 1) &
        ~(STAG_COLOR_MASK | (STAG_KIND_MASK << STAG_KIND_SHIFT));
    if ((h & reserved) || stag_header_color(h) == STAG_COLOR_INVALID ||
        (cap && stag_header_kind(h) != STAG_KIND_DESC_ARRAY)) return false;
    size_t words;
    switch (stag_header_kind(h)) {
    case STAG_KIND_BYTES:
    case STAG_KIND_PTR_ONLY:
        words = stag_header_size_words(h, 0);
        break;
    case STAG_KIND_INLINE_BITMAP:
        words = stag_header_payload(h) & STAG_INLINE_SIZE_MASK;
        if (!words || words > STAG_INLINE_LIMIT || ((h >> STAG_BITMAP_SHIFT) >> words)) return false;
        break;
    case STAG_KIND_DESC_FIXED: {
        const stag_type_desc_t *d = stag_header_descriptor(h);
        if ((uintptr_t)d < STAG_NON_POINTER_LIMIT || d->size_words > room / 8 ||
            !valid_bitmap(d->size_words, d->ptrdata_words, d->bitmap)) return false;
        words = d->size_words;
        break;
    }
    case STAG_KIND_DESC_ARRAY: {
        const stag_array_desc_t *d = stag_header_descriptor(h);
        if ((uintptr_t)d < STAG_NON_POINTER_LIMIT || room < 8 ||
            (cap && d->elem_size > (room - 8) / cap) ||
            d->elem_size > PTRDIFF_MAX || d->elem_words != stag_words_for_bytes(d->elem_size) ||
            (d->ptrdata_words && d->elem_size % 8) ||
            !valid_bitmap(d->elem_words, d->ptrdata_words, d->bitmap)) return false;
        words = stag_header_size_words(h, cap);
        break;
    }
    default: return false;
    }
    if (words > room / 8) return false;
    *bytes = words * 8;
    return true;
}
static inline bool checked_block(const void *p, size_t room, size_t *bytes) {
    uint64_t h = stag_header_load(p);
    bool array = stag_header_kind(h) == STAG_KIND_DESC_ARRAY;
    if (array && room < 8) return false;
    return checked_size(h, array ? stag_load_word(p) : 0, room, bytes);
}
static inline size_t payload_size(uint64_t h, size_t cap) {
    size_t bytes;
    if (!checked_size(h, cap, PTRDIFF_MAX - PAGE - 8, &bytes)) abort();
    return bytes;
}
static inline void *initialise(byte *p, uint64_t h, size_t cap, size_t bytes) {
    if (!bytes) return stag_header_kind(h) == STAG_KIND_BYTES ? stag_rt_empty_bytes() : stag_rt_empty_block();
    stag_header_store(p, h);
    memset(p, 0, bytes);
    if (stag_header_kind(h) == STAG_KIND_DESC_ARRAY) stag_store_word(p, cap);
    return p;
}
static inline size_t extent(const void *block) {
    uint64_t h = stag_header_load(block);
    if (stag_header_kind(h) == STAG_KIND_BYTES) return stag_header_payload(h);
    if (stag_header_kind(h) == STAG_KIND_DESC_ARRAY) {
        const stag_array_desc_t *d = stag_header_descriptor(h);
        return 8 + stag_load_word(block) * d->elem_size;
    }
    return 8 * stag_block_words(block);
}
static inline bool inside(const void *base, size_t n, const void *p) {
    return (uintptr_t)p - (uintptr_t)base < n;
}
static inline size_t stag_rt_page_home(uintptr_t page, unsigned bits) {
    return (page * UINT64_C(0x9e3779b97f4a7c15)) >> (64 - bits);
}
static inline size_t locate(const stag_rt_t *rt, uintptr_t page) {
    size_t i = stag_rt_page_home(page, rt->bits), mask = ((size_t)1 << rt->bits) - 1;
    while (rt->index[i].owner && rt->index[i].page != page) i = (i + 1) & mask;
    return i;
}
static inline size_t stag_next_headroom_words(const stag_rt_t *rt) {
    size_t extra = (rt->live / 100) * rt->space_overhead +
                   (rt->live % 100) * rt->space_overhead / 100;
    return extra < rt->min_words ? rt->min_words : extra;
}
static inline size_t stag_sweep_reserve_pages(const stag_rt_t *rt) {
    if (!rt->live) return 0;
    size_t extra_words = stag_next_headroom_words(rt);
    /* ~1.5x payload headroom covers 8-byte headers + class rounding so
       steady-state GC cycles reuse warm committed slabs with zero faults. */
    size_t reserve_bytes = extra_words <= SIZE_MAX / 12 ? extra_words * 12 : SIZE_MAX;
    return reserve_bytes / SLAB_PAGE;
}
/* Bounds only grow. A hit still requires a live 4 MiB chunk and a valid slot.
   entry.owner has bit 0 == 0 for a 4 MiB arena* and bit 0 == 1 for an oversized slab*. */
static inline byte *heap_slot(const stag_rt_t *rt, uintptr_t addr, size_t *room) {
    if (addr < STAG_NON_POINTER_LIMIT || addr < rt->heap_lo || addr >= rt->heap_hi) return NULL;
    void *raw = rt->index[locate(rt, addr >> ARENA_BITS)].owner;
    if (!raw) return NULL;
    slab *s;
    if (__builtin_expect(((uintptr_t)raw & 1u) == 0, 1)) {
        const arena *a = (const arena *)raw;
        s = a->slabs[(addr & (ARENA_BYTES - 1)) >> SLAB_PAGE_BITS];
        if (!s) return NULL;
    } else {
        s = (slab *)((uintptr_t)raw & ~(uintptr_t)1u);
        if (addr - (uintptr_t)s->base >= s->stride) return NULL;
    }
    /* ceil(2^32 / stride) is exact for offsets and strides below 2^16.
       Large spans use magic zero to select their only slot. */
    size_t i = ((addr - (uintptr_t)s->base) * s->magic) >> 32;
    if (i >= s->count) return NULL;
    *room = s->stride - 8;
    return s->base + i * s->stride + 8;
}
void stag_rt_page_remove(stag_rt_t *rt, uintptr_t page);
bool stag_rt_heap_index_valid(const stag_rt_t *rt);
void stag_rt_sweep(stag_rt_t *rt, bool destroy);
void stag_rt_free_stacks(stag_rt_t *rt);
void stag_rt_restore_stacks(stag_rt_t *rt, const stag_exn_frame_t *frame);
const void *stag_rt_static_start(const stag_rt_t *rt, const void *p);
static inline bool stag_known_block(const stag_rt_t *rt, const void *p) {
    return p && (stag_rt_heap_block_start(rt, p) == p || stag_rt_static_start(rt, p) == p);
}
const void *stag_rt_data_start(const stag_rt_t *rt, const void *p);
const void *stag_rt_segment_start(const segment *s, const void *p);
typedef void (*stag_exn_writer)(void *context, const void *bytes, size_t length);
/* Process exit only. Returned closures can still execute live code until
   the owning runtime is destroyed. */
void stag_rt_shutdown_live(stag_rt_t *rt);
void stag_rt_format_exn(const stag_rt_t *rt, const void *exn, stag_exn_writer write, void *context);
typedef void (*slot_fn)(void *context, void *slot);
void stag_rt_visit_shadow(const stag_rt_t *rt, const stag_shadow_frame_t *last,
                          slot_fn visit, void *ctx);
#endif
