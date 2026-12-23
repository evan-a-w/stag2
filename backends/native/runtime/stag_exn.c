#define _XOPEN_SOURCE 700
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
void stag_rt_register_exn(stag_rt_t *rt, unsigned id, const char *name) {
    if (id < sizeof builtins / sizeof *builtins || !name) abort();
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
}
void stag_rt_exn_push(stag_rt_t *rt, stag_exn_frame_t *f) {
    f->state.prev = rt->handler;
    f->state.shadow = rt->shadow;
    f->state.depth = rt->depth;
    f->state.ffi_depth = rt->ffi_depth;
    f->state.mark = rt->depth ? rt->marks[rt->depth - 1].mark : 0;
    rt->handler = f;
}
void stag_rt_exn_pop(stag_rt_t *rt, stag_exn_frame_t *f) {
    if (rt->handler != f) abort();
    rt->handler = f->state.prev;
}

static bool known(const stag_rt_t *rt, const void *p) {
    return p && (stag_rt_heap_block_start(rt, p) == p || stag_static_start(rt, p) == p);
}
/* Exception payload starts with a numeric id. Only the built-in string
   exceptions have a known payload type in the absence of compiler metadata. */
void stag_rt_print_exn(const stag_rt_t *rt, FILE *out, const void *exn) {
    fputs("Uncaught exception ", out);
    if (!known(rt, exn) || stag_header_kind(stag_header_load(exn)) == STAG_KIND_BYTES || extent(exn) < 8) {
        fputs("<invalid>\n", out);
        return;
    }
    uint64_t id = stag_load_word(exn);
    const char *name = id < sizeof builtins / sizeof *builtins ? builtins[id] : NULL;
    if (!name) {
        size_t i = name_index(rt, id);
        if (i < rt->nnames && rt->names[i].id == id) name = rt->names[i].name;
    }
    const size_t limit = 4096;
    if (!name) name = "<unknown>";
    size_t n = strlen(name);
    fwrite(name, 1, n < limit ? n : limit, out);
    if (n > limit) fputs("...", out);
    if (id >= STAG_INVALID_ARGUMENT && id <= STAG_SYS_ERROR && extent(exn) >= 16) {
        const void *s = (const void *)(uintptr_t)stag_load_word((const byte *)exn + 8);
        if (known(rt, s) && stag_header_kind(stag_header_load(s)) == STAG_KIND_BYTES) {
            fputs(": ", out);
            size_t length = extent(s);
            fwrite(s, 1, length < limit ? length : limit, out);
            if (length > limit) fputs("...", out);
        }
    }
    fputc('\n', out);
}
_Noreturn void stag_rt_raise(stag_rt_t *rt, void *exn) {
    stag_exn_frame_t *f = rt->handler;
    if (!f) {
        stag_rt_print_exn(rt, stderr, exn);
        exit(EXIT_FAILURE);
    }
    rt->pending = exn;
    stag_rt_exn_pop(rt, f);
    if (f->state.ffi_depth > rt->ffi_depth) abort();
    while (rt->ffi_depth > f->state.ffi_depth) stag_rt_ffi_leave(rt, rt->ffi_depth);
    stag_restore_stacks(rt, f);
    _longjmp(f->state.env, 1);
}
void *stag_rt_take_exn(stag_rt_t *rt) {
    void *exn = rt->pending;
    rt->pending = NULL;
    return exn;
}
