#include "stag_rt_internal.h"

void stag_rt_register_roots(stag_rt_t *rt, void *base, size_t words) {
    if (words > PTRDIFF_MAX / 8 || (!base && words)) abort();
    roots *r = resize(NULL, 1, sizeof *r);
    *r = (roots){rt->globals, base, words};
    rt->globals = r;
}
void stag_rt_unregister_roots(stag_rt_t *rt, void *base) {
    roots **link = &rt->globals;
    while (*link && (*link)->base != base) link = &(*link)->next;
    if (!*link) abort();
    roots *r = *link;
    *link = r->next;
    free(r);
}

static bool bitmap(void *base, size_t words, size_t limit, const uint64_t *map,
                   slot_fn visit, void *ctx) {
    if (limit > words) return false;
    for (size_t i = 0; i < limit; i += 64) {
        uint64_t bits = map[i / 64];
        if (limit - i < 64 && (bits >> (limit - i))) return false;
        for (; bits; bits &= bits - 1)
            visit(ctx, (byte *)base + 8 * (i + __builtin_ctzll(bits)));
    }
    return true;
}
static void all_words(void *p, size_t count, slot_fn visit, void *ctx) {
    for (size_t i = 0; i < count; ++i) visit(ctx, (byte *)p + 8 * i);
}
static bool scan(void *p, slot_fn visit, void *ctx) {
    uint64_t h = stag_header_load(p);
    switch (stag_header_kind(h)) {
    case STAG_KIND_BYTES: return true;
    case STAG_KIND_PTR_ONLY: all_words(p, stag_header_payload(h), visit, ctx); return true;
    case STAG_KIND_INLINE_BITMAP: {
        uint64_t bits = h >> STAG_BITMAP_SHIFT;
        size_t words = stag_block_words(p);
        return words && words <= STAG_INLINE_LIMIT && bitmap(p, words, words, &bits, visit, ctx);
    }
    case STAG_KIND_DESC_FIXED: {
        const stag_type_desc_t *d = stag_header_descriptor(h);
        return bitmap(p, d->size_words, d->ptrdata_words, d->bitmap, visit, ctx);
    }
    case STAG_KIND_DESC_ARRAY: {
        const stag_array_desc_t *d = stag_header_descriptor(h);
        if (d->elem_words != stag_words_for_bytes(d->elem_size)) return false;
        if (!d->ptrdata_words) return true;
        if (d->elem_size % 8 || d->ptrdata_words > d->elem_words) return false;
        size_t capacity = stag_load_word(p);
        for (size_t i = 0; i < capacity; ++i)
            if (!bitmap((byte *)p + 8 + i * d->elem_size, d->elem_words,
                        d->ptrdata_words, d->bitmap, visit, ctx)) return false;
        return true;
    }
    default: return false;
    }
}
static bool shadow_frames(const stag_rt_t *rt, const stag_shadow_frame_t *last,
                          slot_fn visit, void *ctx) {
    for (stag_shadow_frame_t *f = rt->shadow.frame; f; f = f->prev) {
        const stag_type_desc_t *d = f->desc;
        if (!bitmap(f->slots, d->size_words, d->ptrdata_words, d->bitmap, visit, ctx)) return false;
        if (f == last) break;
    }
    return true;
}
void stag_rt_visit_shadow(const stag_rt_t *rt, const stag_shadow_frame_t *last,
                          slot_fn visit, void *ctx) {
    if (!shadow_frames(rt, last, visit, ctx)) abort();
}
static bool segments(segment *s, unsigned color, slot_fn visit, void *ctx) {
    for (; s; s = s->prev) {
        if (s->used > s->size || s->used % 8) return false;
        for (size_t i = 0; i < s->used;) {
            byte *p = s->data + i + 8;
            uint64_t h = stag_header_load(p);
            size_t bytes;
            if (stag_header_color(h) != color || !checked_block(p, s->used - i - 8, &bytes) ||
                !scan(p, visit, ctx)) return false;
            i += 8 + bytes;
        }
    }
    return true;
}
static void globals(const stag_rt_t *rt, slot_fn visit, void *ctx) {
    for (roots *r = rt->globals; r; r = r->next) all_words(r->base, r->words, visit, ctx);
    all_words(rt->ffi_pins, rt->pin_count, visit, ctx);
    void *pending = rt->pending;
    visit(ctx, &pending);
}

static bool regions(const stag_rt_t *rt, slot_fn visit, void *ctx) {
    if (rt->active > rt->depth || rt->depth > rt->reserved) return false;
    for (size_t i = 0; i < rt->depth; ++i) {
        region_entry *r = &rt->regions[i];
        if (!(r->mark >> 24) || (r->mark & 0xffffff) != i || r->prev_active > i ||
            !segments(r->data, STAG_COLOR_UNMARKED, visit, ctx)) return false;
    }
    return true;
}
typedef enum { IMMORTAL, MANAGED, LOCAL } lifetime;
typedef struct { const stag_rt_t *rt; lifetime kind; bool ok; } validation;
static void check_ptr(void *ctx, void *slot) {
    validation *v = ctx;
    uintptr_t addr = stag_load_word(slot);
    if (addr < STAG_NON_POINTER_LIMIT) return;
    void *p = (void *)addr;
    if (v->kind != IMMORTAL && stag_rt_heap_block_start(v->rt, p)) return;
    if (v->kind == LOCAL && stag_rt_data_stack_contains(v->rt, p)) return;
    if (!stag_rt_static_start(v->rt, p)) v->ok = false;
}

bool stag_rt_gc_check_invariants(const stag_rt_t *rt) {
    validation v = {rt, IMMORTAL, true};
    if (rt->todo || !stag_rt_heap_index_valid(rt)) return false;
    for (size_t i = 0; i < rt->nconstants; ++i) {
        const void *p = rt->constants[i];
        size_t bytes;
        if ((uintptr_t)p < STAG_NON_POINTER_LIMIT ||
            stag_header_color(stag_header_load(p)) != STAG_COLOR_IMMORTAL ||
            !checked_block(p, PTRDIFF_MAX, &bytes)) return false;
    }
    for (size_t i = 0; i < rt->nconstants; ++i)
        if (!scan((void *)rt->constants[i], check_ptr, &v)) return false;
    if (!segments(rt->statics, STAG_COLOR_IMMORTAL, check_ptr, &v)) return false;
    v.kind = MANAGED;
    globals(rt, check_ptr, &v);
    size_t words = 0, pages = 0;
    for (slab *s = rt->slabs; s; s = s->next) {
        pages += s->pages;
        if (!s->stride || !s->count || s->count > s->pages * PAGE / s->stride) return false;
        size_t vacant = 0;
        for (size_t i = 0; i < s->count; ++i) {
            byte *p = s->base + i * s->stride + 8;
            uint64_t h = stag_header_load(p);
            if (stag_header_color(h) != STAG_COLOR_UNMARKED) return false;
            if (stag_header_kind(h) == STAG_KIND_FREE) {
                if (stag_header_payload(h) != s->stride / 8 - 1) return false;
                ++vacant;
                continue;
            }
            size_t bytes;
            if (!checked_block(p, s->stride - 8, &bytes) || !bytes ||
                stag_rt_heap_block_start(rt, p) != p || !scan(p, check_ptr, &v)) return false;
            words += bytes / 8;
        }
        for (unsigned i = s->first; i != UINT16_MAX; i = s->links[i]) {
            if (i >= s->count || !vacant ||
                stag_header_kind(stag_load_word(s->base + s->stride * i)) != STAG_KIND_FREE) return false;
            --vacant;
        }
        if (vacant) return false;
    }
    v.kind = LOCAL;
    return words == rt->live && pages == rt->pages &&
           shadow_frames(rt, NULL, check_ptr, &v) &&
           regions(rt, check_ptr, &v) && v.ok;
}

static void mark(void *ctx, void *slot) {
    stag_rt_t *rt = ctx;
    uintptr_t addr = stag_load_word(slot);
    size_t room, bytes;
    byte *p = heap_slot(rt, addr, &room);
    if (!p) return;
    uint64_t h = stag_header_load(p);
    if (stag_header_color(h) != STAG_COLOR_UNMARKED || stag_header_kind(h) == STAG_KIND_FREE) return;
    /* Array capacity lives in the payload, unlike fixed layout metadata.
       Bound it by the slab slot before computing an extent or scanning. */
    if ((rt->debug || stag_header_kind(h) == STAG_KIND_DESC_ARRAY) &&
        !checked_block(p, room, &bytes)) abort();
    if (addr != (uintptr_t)p && !inside(p, extent(p), (void *)addr)) return;
    stag_header_store(p, stag_header_recolor(h, STAG_COLOR_MARKED));
    switch (stag_header_kind(h)) {
    case STAG_KIND_BYTES: return;
    case STAG_KIND_INLINE_BITMAP:
        if (!(h >> STAG_BITMAP_SHIFT)) return;
        break;
    case STAG_KIND_DESC_FIXED:
        if (!((const stag_type_desc_t *)stag_header_descriptor(h))->ptrdata_words) return;
        break;
    case STAG_KIND_DESC_ARRAY:
        if (!((const stag_array_desc_t *)stag_header_descriptor(h))->ptrdata_words) return;
        break;
    }
    if (rt->room == rt->todo) {
        rt->room = rt->room ? 2 * rt->room : 64;
        rt->work = resize(rt->work, rt->room, sizeof(void *));
    }
    rt->work[rt->todo++] = p;
}
void stag_rt_collect(stag_rt_t *rt) {
    if (rt->debug && !stag_rt_gc_check_invariants(rt)) abort();
    globals(rt, mark, rt);
    stag_rt_visit_shadow(rt, NULL, mark, rt);
    if (!regions(rt, mark, rt)) abort();
    while (rt->todo)
        if (!scan(rt->work[--rt->todo], mark, rt)) abort();
    stag_rt_sweep(rt, false);
    size_t extra = (rt->live / 100) * rt->space_overhead +
                   (rt->live % 100) * rt->space_overhead / 100;
    rt->threshold = rt->live + (extra < rt->min_words ? rt->min_words : extra);
    if (rt->debug && !stag_rt_gc_check_invariants(rt)) abort();
}
