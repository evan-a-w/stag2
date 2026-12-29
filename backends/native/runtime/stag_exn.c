#ifndef _WIN32
#define _XOPEN_SOURCE 700
#endif
#include "stag_rt_internal.h"

static const char *const builtins[] = {"Division_by_zero", "Invalid_argument", "Failure", "Sys_error"};
static size_t name_index(const stag_rt_t *rt, uint64_t id) {
    size_t i = 0, end = rt->nnames;
    while (i < end) {
        size_t mid = i + (end - i) / 2;
        if (rt->names[mid].id < id) i = mid + 1;
        else end = mid;
    }
    return i;
}
void stag_rt_register_exn(stag_rt_t *rt, uint32_t id, const char *name) {
    if (!rt || id < sizeof builtins / sizeof *builtins || !name) abort();
    size_t i = name_index(rt, id);
    if (i == rt->nnames || rt->names[i].id != id) {
        if (rt->nnames == rt->name_room) {
            rt->name_room = rt->name_room ? rt->name_room * 2 : 8;
            rt->names = resize(rt->names, rt->name_room, sizeof(exn_name));
        }
        memmove(rt->names + i + 1, rt->names + i, (rt->nnames - i) * sizeof(exn_name));
        rt->names[i] = (exn_name){id, NULL};
        ++rt->nnames;
    }
    size_t len = strlen(name) + 1;
    char *copy = resize(NULL, len, 1);
    memcpy(copy, name, len);
    free(rt->names[i].name);
    rt->names[i].name = copy;
    if ((uint64_t)id >= rt->next_exn_tag) rt->next_exn_tag = (uint64_t)id + 1;
}
uint32_t stag_rt_alloc_exn_tag(stag_rt_t *rt, const char *name) {
    if (!rt || !name) abort();
    if (rt->next_exn_tag < sizeof builtins / sizeof *builtins)
        rt->next_exn_tag = sizeof builtins / sizeof *builtins;
    if (rt->next_exn_tag > UINT32_MAX) abort();
    uint32_t id = (uint32_t)rt->next_exn_tag;
    stag_rt_register_exn(rt, id, name);
    return id;
}
int64_t stag_rt_fresh_tag(stag_rt_t *rt) {
    if (!rt || rt->next_fresh_tag == INT64_MAX) abort();
    return ++rt->next_fresh_tag;
}
void stag_rt_exn_push(stag_rt_t *rt, stag_exn_frame_t *f) {
    f->state.prev = rt->handler;
    f->state.shadow = rt->shadow;
    f->state.depth = rt->depth;
    f->state.ffi_depth = rt->ffi_depth;
    f->state.mark = stag_rt_region_current(rt);
    f->state.ffi_alloc_allowed = rt->ffi_alloc_allowed ? 1u : 0u;
    rt->handler = f;
}
void stag_rt_exn_pop(stag_rt_t *rt, stag_exn_frame_t *f) {
    if (rt->handler != f) abort();
    rt->handler = f->state.prev;
}

/* Exception payload starts with a numeric id. Only the built-in string
   exceptions have a known payload type in the absence of compiler metadata. */
void stag_rt_format_exn(const stag_rt_t *rt, const void *exn, stag_exn_writer write, void *context) {
    const char *name = "<invalid>";
    if (stag_known_block(rt, exn) && stag_header_kind(stag_header_load(exn)) != STAG_KIND_BYTES && extent(exn) >= 8) {
        uint64_t id = stag_load_word(exn);
        if (id >= STAG_INVALID_ARGUMENT && id <= STAG_SYS_ERROR && extent(exn) >= 16) {
            const void *s = (const void *)(uintptr_t)stag_load_word((const byte *)exn + 8);
            if (stag_known_block(rt, s) && stag_header_kind(stag_header_load(s)) == STAG_KIND_BYTES) {
                write(context, s, extent(s));
                return;
            }
        }
        if (id < sizeof builtins / sizeof *builtins) name = builtins[id];
        else {
            size_t i = name_index(rt, id);
            name = i < rt->nnames && rt->names[i].id == id ? rt->names[i].name : "<unknown>";
        }
    }
    static const char prefix[] = "Uncaught exception ";
    write(context, prefix, sizeof prefix - 1);
    write(context, name, strlen(name));
}
static void write_bounded(void *context, const void *bytes, size_t n) {
    FILE *out = context;
    const size_t limit = 4096;
    fwrite(bytes, 1, n < limit ? n : limit, out);
    if (n > limit) fputs("...", out);
}
void stag_rt_write_exn(const stag_rt_t *rt, FILE *out, const void *exn, bool newline) {
    stag_rt_format_exn(rt, exn, write_bounded, out);
    if (newline) fputc('\n', out);
}
void stag_rt_print_exn(const stag_rt_t *rt, FILE *out, const void *exn) {
    stag_rt_write_exn(rt, out, exn, true);
}
_Noreturn void stag_rt_raise(stag_rt_t *rt, void *exn) {
    stag_exn_frame_t *f = rt->handler;
    if (!f) {
        stag_rt_print_exn(rt, stderr, exn);
        stag_rt_shutdown_live(rt);
        exit(EXIT_FAILURE);
    }
    rt->pending = exn;
    stag_rt_exn_pop(rt, f);
    if (f->state.ffi_depth > rt->ffi_depth) abort();
    while (rt->ffi_depth > f->state.ffi_depth) stag_rt_ffi_leave(rt, rt->ffi_depth);
    rt->ffi_alloc_allowed = f->state.ffi_alloc_allowed != 0u;
    stag_rt_restore_stacks(rt, f);
    STAG_LONGJMP(f->state.env, 1);
}
void *stag_rt_take_exn(stag_rt_t *rt) {
    void *exn = rt->pending;
    rt->pending = NULL;
    return exn;
}
