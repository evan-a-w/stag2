#include "stag_rt_internal.h"

static void *bump(segment **stack, segment **spare, uint64_t h, size_t cap) {
    size_t bytes = payload_size(h, cap);
    if (!bytes) return initialise(NULL, h, cap, 0);
    size_t n = bytes + 8;
    segment *s = *stack;
    if (!s || n > s->size - s->used) {
        size_t size = n > PAGE ? n : PAGE;
        if (size == PAGE && spare && *spare) {
            s = *spare;
            *spare = NULL;
        } else s = resize(NULL, 1, sizeof *s + size);
        *s = (segment){*stack, 0, size};
        *stack = s;
    }
    byte *p = s->data + s->used + 8;
    s->used += n;
    return initialise(p, h, cap, bytes);
}

const void *stag_rt_segment_start(const segment *s, const void *p) {
    for (; s; s = s->prev) {
        if (!inside(s->data, s->used, p)) continue;
        for (size_t i = 0; i < s->used;) {
            const byte *block = s->data + i + 8;
            size_t bytes;
            if (s->used > s->size || s->used % 8 || !checked_block(block, s->used - i - 8, &bytes)) return NULL;
            if (inside(block, extent(block), p)) return block;
            i += 8 + bytes;
        }
        break;
    }
    return NULL;
}
void *stag_rt_static_alloc(stag_rt_t *rt, uint64_t h, size_t cap) {
    if (stag_header_color(h) == STAG_COLOR_INVALID || stag_header_color(h) == STAG_COLOR_MARKED) abort();
    return bump(&rt->statics, NULL, stag_header_recolor(h, STAG_COLOR_IMMORTAL), cap);
}
void stag_rt_register_static_blocks(stag_rt_t *rt, const void *const *blocks, size_t count) {
    if (!count) return;
    if (!blocks || count > SIZE_MAX - rt->nconstants) abort();
    for (size_t i = 0; i < count; ++i) {
        if ((uintptr_t)blocks[i] < STAG_NON_POINTER_LIMIT) abort();
        uint64_t h = stag_header_load(blocks[i]);
        if (stag_header_color(h) != STAG_COLOR_IMMORTAL) abort();
        (void)payload_size(h, stag_header_kind(h) == STAG_KIND_DESC_ARRAY ? stag_load_word(blocks[i]) : 0);
    }
    rt->constants = resize(rt->constants, rt->nconstants + count, sizeof *blocks);
    memcpy(rt->constants + rt->nconstants, blocks, count * sizeof *blocks);
    rt->nconstants += count;
}
const void *stag_rt_static_start(const stag_rt_t *rt, const void *p) {
    if ((uintptr_t)p < STAG_NON_POINTER_LIMIT) return NULL;
    if (p == stag_rt_empty_block() || p == stag_rt_empty_bytes()) return p;
    for (size_t i = 0; i < rt->nconstants; ++i) {
        const void *base = rt->constants[i];
        if (p == base || inside(base, extent(base), p)) return base;
    }
    return stag_rt_segment_start(rt->statics, p);
}

const void *stag_rt_data_start(const stag_rt_t *rt, const void *p) {
    for (size_t i = rt->depth; i; --i) {
        const void *block = stag_rt_segment_start(rt->regions[i-1].data, p);
        if (block) return block;
    }
    return NULL;
}
bool stag_rt_data_stack_contains(const stag_rt_t *rt, const void *p) {
    return stag_rt_data_start(rt, p) != NULL;
}
static size_t region_index(const stag_rt_t *rt, stag_region_mark_t mark) {
    size_t i = mark & 0xffffff;
    if (i >= rt->depth || rt->regions[i].mark != mark) abort();
    return i;
}
stag_region_mark_t stag_rt_region_current(const stag_rt_t *rt) {
    return rt->active ? rt->regions[rt->active - 1].mark : 0;
}
stag_region_mark_t stag_rt_region_set(stag_rt_t *rt, stag_region_mark_t mark) {
    stag_region_mark_t old = stag_rt_region_current(rt);
    rt->active = mark ? region_index(rt, mark) + 1 : 0;
    return old;
}
stag_region_mark_t stag_rt_region_enter(stag_rt_t *rt) {
    if (rt->depth >= (1u << 24) || ++rt->generation >= (UINT64_C(1) << 38)) abort();
    if (rt->depth == rt->reserved) {
        rt->reserved = rt->reserved ? 2 * rt->reserved : 16;
        rt->regions = resize(rt->regions, rt->reserved, sizeof(region_entry));
    }
    stag_region_mark_t mark = (rt->generation << 24) | rt->depth;
    rt->regions[rt->depth++] = (region_entry){NULL, mark, rt->active, rt->shadow.frame};
    rt->active = rt->depth;
    return mark;
}
void *stag_rt_region_alloc_in(stag_rt_t *rt, stag_region_mark_t mark, uint64_t h, size_t cap) {
    if ((!mark && !rt->active) || stag_header_color(h) != STAG_COLOR_UNMARKED) abort();
    size_t i = mark ? region_index(rt, mark) : rt->active - 1;
    return bump(&rt->regions[i].data, &rt->spare_seg, h, cap);
}
void *stag_rt_region_alloc(stag_rt_t *rt, uint64_t h, size_t cap) {
    return stag_rt_region_alloc_in(rt, 0, h, cap);
}
typedef struct { const byte *base; size_t used; } interval;
static void clear_single(void *ctx, void *slot) {
    const interval *range = ctx;
    if (inside(range->base, range->used, (void *)(uintptr_t)stag_load_word(slot)))
        stag_store_word(slot, 0);
}
static void clear_dead(void *ctx, void *slot) {
    const void *p = (const void *)(uintptr_t)stag_load_word(slot);
    for (segment *s = ctx; s; s = s->prev) {
        if (inside(s->data, s->used, p)) {
            stag_store_word(slot, 0);
            return;
        }
    }
}
static void reject_dead(void *ctx, void *slot) {
    const void *p = (const void *)(uintptr_t)stag_load_word(slot);
    for (segment *s = ctx; s; s = s->prev)
        if (inside(s->data, s->used, p)) abort();
}

static void pop_region(stag_rt_t *rt, const stag_shadow_frame_t *last) {
    region_entry r = rt->regions[--rt->depth];
    rt->active = r.prev_active;
    if (rt->active > rt->depth) abort();
    if (rt->debug && last) {
        const stag_shadow_frame_t *f = rt->shadow.frame;
        while (f && f != last) f = f->prev;
        if (!f) abort();
    }
    if (!r.data) return;
    /* Older frames cannot hold references into this lexical region. */
    if (!r.data->prev) {
        interval range = {r.data->data, r.data->used};
        stag_rt_visit_shadow(rt, last, clear_single, &range);
    } else {
        stag_rt_visit_shadow(rt, last, clear_dead, r.data);
    }
    if (rt->debug && last) stag_rt_visit_shadow(rt, NULL, reject_dead, r.data);
    while (r.data) {
        segment *s = r.data;
        r.data = s->prev;
        if (rt->debug) memset(s->data, 0x55, s->size);
        if (!rt->spare_seg && s->size == PAGE) rt->spare_seg = s;
        else free(s);
    }
}

void stag_rt_region_exit(stag_rt_t *rt, stag_region_mark_t mark) {
    if (!rt->depth || rt->regions[rt->depth-1].mark != mark) abort();
    pop_region(rt, rt->regions[rt->depth-1].enter_frame);
}

typedef struct chunk {
    stag_shadow_stack_abi_t saved;
    byte data[];
} chunk;
stag_shadow_stack_abi_t *stag_rt_shadow(stag_rt_t *rt) { return &rt->shadow; }
void stag_rt_shadow_enter_chunk(stag_rt_t *rt, size_t bytes) {
    size_t n = bytes > PAGE ? bytes : PAGE;
    if (n > PTRDIFF_MAX - sizeof(chunk)) abort();
    chunk *c;
    if (n == PAGE && rt->spare) {
        c = rt->spare;
        rt->spare = NULL;
    } else c = resize(NULL, 1, sizeof *c + n);
    c->saved = rt->shadow;
    rt->shadow = (stag_shadow_stack_abi_t){c->data, c->data + n, c->saved.frame, c->data};
}
/* Unwind may discard live frames. The public leave operation cannot. */
static void discard_chunk(stag_rt_t *rt) {
    if (!rt->shadow.chunk_start) abort();
    bool stash = !rt->spare && rt->shadow.limit - rt->shadow.chunk_start == PAGE;
    chunk *c = (chunk *)(rt->shadow.chunk_start - offsetof(chunk, data));
    rt->shadow = c->saved;
    if (stash) rt->spare = c;
    else free(c);
}
void stag_rt_shadow_leave_chunk(stag_rt_t *rt) {
    if (rt->shadow.top != rt->shadow.chunk_start) abort();
    discard_chunk(rt);
}
uint64_t *stag_rt_shadow_push(stag_rt_t *rt, const stag_shadow_frame_desc_t *d) {
    if (d->size_words > (PTRDIFF_MAX - sizeof(stag_shadow_frame_t)) / 8) abort();
    size_t n = sizeof(stag_shadow_frame_t) + 8 * d->size_words;
    stag_shadow_stack_abi_t *a = &rt->shadow;
    if (!a->top || (size_t)(a->limit - a->top) < n) stag_rt_shadow_enter_chunk(rt, n);
    stag_shadow_frame_t *frame = (void *)a->top;
    frame->prev = a->frame;
    frame->desc = d;
    memset(frame->slots, 0, 8 * d->size_words);
    a->frame = frame;
    a->top += n;
    return frame->slots;
}
void stag_rt_shadow_pop(stag_rt_t *rt) {
    stag_shadow_stack_abi_t *a = &rt->shadow;
    if (!a->frame || !a->chunk_start || a->top == a->chunk_start ||
        !inside(a->chunk_start, (size_t)(a->top - a->chunk_start), a->frame)) abort();
    /* Check before reuse can give a replacement frame the same address. */
    if (rt->debug && rt->depth && rt->regions[rt->depth-1].enter_frame == a->frame) abort();
    a->top = (byte *)a->frame;
    a->frame = a->frame->prev;
    if (a->top == a->chunk_start) stag_rt_shadow_leave_chunk(rt);
}
void stag_rt_restore_stacks(stag_rt_t *rt, const stag_exn_frame_t *frame) {
    while (rt->shadow.chunk_start != frame->state.shadow.chunk_start)
        discard_chunk(rt);
    rt->shadow = frame->state.shadow;
    if (frame->state.depth > rt->depth) abort();
    /* The original entry frame may have been in a discarded chunk. */
    while (rt->depth > frame->state.depth) pop_region(rt, NULL);
    stag_rt_region_set(rt, frame->state.mark);
}
void stag_rt_free_stacks(stag_rt_t *rt) {
    while (rt->depth) pop_region(rt, NULL);
    while (rt->statics) {
        segment *s = rt->statics;
        rt->statics = s->prev;
        free(s);
    }
    free(rt->regions);
    free(rt->spare_seg);
    while (rt->shadow.chunk_start) discard_chunk(rt);
    free(rt->spare);
}
