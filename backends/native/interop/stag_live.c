#ifndef _WIN32
#define _GNU_SOURCE
#endif
#include "stag_live.h"
#include "stag_bg_jit.h"
#include "stag_interop.h"
#include "stag_vm.h"
#include "host.h"
#include "stag_rt_internal.h"
#include "stag_rt_symbols.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ============================================================================
 * Helpers for strings and error formatting
 * ============================================================================ */

static char *dup_cstr(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s);
    char *copy = (char *)malloc(n + 1u);
    if (!copy) return NULL;
    memcpy(copy, s, n + 1u);
    return copy;
}

static stag_str_t make_str(const char *s) {
    if (!s || !*s) return (stag_str_t)(uintptr_t)stag_rt_empty_bytes();
    return stag_rt_str_new(stag_rt_current(), (const uint8_t *)s, strlen(s));
}

static char *dup_stag_str(stag_str_t s) {
    size_t len = stag_str_len(s);
    const uint8_t *data = stag_str_data(s);
    char *copy = (char *)malloc(len + 1u);
    if (!copy) return NULL;
    if (len > 0u) memcpy(copy, data, len);
    copy[len] = '\0';
    return copy;
}

typedef struct {
    char *data;
    size_t len;
    size_t cap;
} str_buf_t;

static void str_buf_write(void *ctx, const void *bytes, size_t n) {
    str_buf_t *b = (str_buf_t *)ctx;
    if (!n) return;
    if (b->len + n + 1u > b->cap) {
        size_t next = b->cap ? b->cap * 2u : 128u;
        while (next < b->len + n + 1u) next *= 2u;
        char *p = (char *)realloc(b->data, next);
        if (!p) return;
        b->data = p;
        b->cap = next;
    }
    memcpy(b->data + b->len, bytes, n);
    b->len += n;
    b->data[b->len] = '\0';
}

static stag_str_t format_exn_to_stag_str(stag_rt_t *rt, const void *exn) {
    str_buf_t buf = {0};
    stag_rt_format_exn(rt, exn, str_buf_write, &buf);
    stag_str_t out = buf.data ? stag_rt_str_new(rt, (const uint8_t *)buf.data, buf.len)
                              : make_str("Uncaught exception");
    free(buf.data);
    return out;
}

/* ============================================================================
 * Host -> Guest zero-copy root table
 * ============================================================================ */

typedef struct {
    int64_t id;
    size_t count;
    void **ptr_slots;     /* GC-rooted box[T] pointers */
    uint64_t *word_slots; /* untraced scalar words */
    bool roots_registered;
} host_table_t;

/* ============================================================================
 * Shared instance globals & exception tags
 * ============================================================================ */

typedef struct {
    char *key;
    void *val_mem;
    uint8_t *flag_mem; /* 8-byte aligned 0=uninit, 1=running, 2=done, 3=failed */
    uint32_t size;
    uint32_t num_ptrs;
    uint32_t *ptr_words;
    bool roots_registered;
} shared_global_t;

typedef struct {
    char *name;
    uint32_t tag;
} shared_exn_t;

/* Shared re-entrancy guard + output closure box across revised instances. */
typedef struct {
    bool busy;
    void *output_closure_box; /* GC-rooted box[string -> unit] */
    bool root_registered;
} live_guard_t;

typedef struct live_expr live_expr_t;
typedef struct live_engine live_engine_t;
typedef struct stag_live_eval_frame stag_live_eval_frame_t;

typedef struct {
    int64_t id;
    stag_live_engine_t engine_kind;
    int opt_level;
    uint64_t hot_threshold;
    int64_t host_table_id;
    live_guard_t *guard;
    bool destroyed;

    shared_global_t *globals;
    size_t global_count;
    size_t global_cap;

    shared_exn_t *exns;
    size_t exn_count;
    size_t exn_cap;
} live_instance_t;

struct live_expr {
    int64_t id;
    int64_t inst_id;
    stag_vm_module_t *vm_mod;
    void *entry_stub_ptr;
    uint32_t result_global_idx;
    stag_bg_jit_handle_t bg_handle;
    bool sync_jit_ready;
    bool sync_jit_failed;
    char *sync_jit_err;
};

/* ============================================================================
 * Per-stag_rt_t live engine state (zero process-global state)
 * ============================================================================ */

struct live_engine {
    stag_rt_t *rt;
    stag_orc_t *orc;
    stag_interop_session_t *session;
    stag_bg_jit_t *bg;
    uint64_t orc_mod_seq;

    host_table_t **tables;
    size_t table_count;
    size_t table_cap;

    live_guard_t **guards;
    size_t guard_count;
    size_t guard_cap;

    live_instance_t **instances;
    size_t instance_count;
    size_t instance_cap;

    live_expr_t **exprs;
    size_t expr_count;
    size_t expr_cap;

    /* VM modules registered with session that are either CLI modules or
       orphaned after failed stag_vm_init; kept alive until stag_interop_destroy
       so session->vm_mods never holds a dangling pointer. */
    stag_vm_module_t **owned_mods;
    size_t owned_mod_count;
    size_t owned_mod_cap;
};

static void live_pre_destroy(stag_rt_t *rt, void *state);
static void live_post_destroy(void *state);

static live_engine_t *get_engine(void) {
    stag_rt_t *rt = stag_rt_current();
    if (!rt) return NULL;
    live_engine_t *live = (live_engine_t *)stag_rt_get_live_state(rt);
    if (!live || live->rt != rt) return NULL;
    return live;
}

static live_engine_t *ensure_engine(char **err_out) {
    if (err_out) *err_out = NULL;
    stag_rt_t *rt = stag_rt_current();
    if (!rt) {
        if (err_out) *err_out = dup_cstr("stag_live: no active stag_rt_current()");
        return NULL;
    }
    live_engine_t *existing = (live_engine_t *)stag_rt_get_live_state(rt);
    if (existing) {
        if (existing->rt != rt) {
            if (err_out) *err_out = dup_cstr("stag_live: active stag_rt_t mismatch");
            return NULL;
        }
        return existing;
    }

    live_engine_t *live = (live_engine_t *)calloc(1u, sizeof *live);
    if (!live) {
        if (err_out) *err_out = dup_cstr("stag_live: out of memory");
        return NULL;
    }

    size_t rt_count = 0;
    const stag_rt_symbol_t *rt_syms = stag_rt_exported_symbols(&rt_count);
    const stag_rt_symbol_t host_syms[] = {
        {"stag_input", (void (*)(void))stag_input},
        {"stag_output", (void (*)(void))stag_output},
        {"stag_write_file", (void (*)(void))stag_write_file},
    };
    char *err = NULL;
    stag_orc_t *orc = stag_orc_create_with_symbols(2, rt_syms, rt_count,
                                                   host_syms, 3, &err);
    if (!orc) {
        free(live);
        if (err_out) *err_out = err ? err : dup_cstr("stag_live: stag_orc_create_with_symbols failed");
        else free(err);
        return NULL;
    }
    /* Define ONLY the private compiler-internal host-slot lookup symbol in ORC. */
    if (stag_orc_define_symbol(orc, "__stag_live_host_slot",
                               (void *)(uintptr_t)&stag_live_host_get_ptr, &err) != 0) {
        stag_orc_destroy(orc);
        free(live);
        if (err_out) *err_out = err ? err : dup_cstr("stag_live: failed to define internal host slot symbol in ORC");
        else free(err);
        return NULL;
    }

    stag_interop_session_t *session = NULL;
    if (stag_interop_create(rt, orc, &session, &err) != STAG_INTEROP_OK) {
        stag_orc_destroy(orc);
        free(live);
        if (err_out) *err_out = err ? err : dup_cstr("stag_live: stag_interop_create failed");
        else free(err);
        return NULL;
    }

    stag_bg_jit_t *bg = stag_bg_jit_create(session, 1u, &err);
    if (!bg) {
        stag_interop_destroy(session);
        stag_orc_destroy(orc);
        free(live);
        if (err_out) *err_out = err ? err : dup_cstr("stag_live: stag_bg_jit_create failed");
        else free(err);
        return NULL;
    }

    live->rt = rt;
    live->orc = orc;
    live->session = session;
    live->bg = bg;
    live->orc_mod_seq = 1u;

    stag_rt_set_live_state(rt, live, live_pre_destroy, live_post_destroy);
    return live;
}

static bool reserve_owned_mods(live_engine_t *live, size_t extra) {
    if (live->owned_mod_count + extra <= live->owned_mod_cap) return true;
    size_t next = live->owned_mod_cap ? live->owned_mod_cap * 2u : 8u;
    while (next < live->owned_mod_count + extra) next *= 2u;
    stag_vm_module_t **nv = (stag_vm_module_t **)realloc(live->owned_mods, next * sizeof *nv);
    if (!nv) return false;
    live->owned_mods = nv;
    live->owned_mod_cap = next;
    return true;
}

static bool reserve_exprs(live_engine_t *live, size_t extra) {
    if (live->expr_count + extra <= live->expr_cap) return true;
    size_t next = live->expr_cap ? live->expr_cap * 2u : 16u;
    while (next < live->expr_count + extra) next *= 2u;
    live_expr_t **nv = (live_expr_t **)realloc(live->exprs, next * sizeof *nv);
    if (!nv) return false;
    live->exprs = nv;
    live->expr_cap = next;
    return true;
}

static host_table_t *find_table(live_engine_t *live, int64_t table_id) {
    if (!live || table_id <= 0 || (size_t)table_id > live->table_count) return NULL;
    return live->tables[(size_t)(table_id - 1)];
}

static live_instance_t *find_instance(live_engine_t *live, int64_t inst_id) {
    if (!live || inst_id <= 0 || (size_t)inst_id > live->instance_count) return NULL;
    return live->instances[(size_t)(inst_id - 1)];
}

static live_expr_t *find_expr(live_engine_t *live, int64_t expr_id) {
    if (!live || expr_id <= 0 || (size_t)expr_id > live->expr_count) return NULL;
    return live->exprs[(size_t)(expr_id - 1)];
}

/* ============================================================================
 * Host -> Guest root table implementation
 * ============================================================================ */

int64_t stag_live_host_table_create(int64_t count) {
    if (count < 0) return -1;
    char *err = NULL;
    live_engine_t *live = ensure_engine(&err);
    if (!live) {
        free(err);
        return -1;
    }
    host_table_t *t = (host_table_t *)calloc(1u, sizeof *t);
    if (!t) return -1;
    t->count = (size_t)count;
    if (t->count > 0u) {
        t->ptr_slots = (void **)calloc(t->count, sizeof(void *));
        t->word_slots = (uint64_t *)calloc(t->count, sizeof(uint64_t));
        if (!t->ptr_slots || !t->word_slots) {
            free(t->ptr_slots);
            free(t->word_slots);
            free(t);
            return -1;
        }
        stag_rt_register_roots(live->rt, t->ptr_slots, t->count);
        t->roots_registered = true;
    }
    if (live->table_count == live->table_cap) {
        size_t next = live->table_cap ? live->table_cap * 2u : 8u;
        host_table_t **nv = (host_table_t **)realloc(live->tables, next * sizeof *nv);
        if (!nv) {
            if (t->roots_registered) stag_rt_unregister_roots(live->rt, t->ptr_slots);
            free(t->ptr_slots);
            free(t->word_slots);
            free(t);
            return -1;
        }
        live->tables = nv;
        live->table_cap = next;
    }
    t->id = (int64_t)(live->table_count + 1u);
    live->tables[live->table_count++] = t;
    return t->id;
}

int64_t stag_live_host_table_set_ptr(int64_t table_id, int64_t slot, uint64_t gc_box_ptr) {
    live_engine_t *live = get_engine();
    host_table_t *t = find_table(live, table_id);
    if (!t || slot < 0 || (size_t)slot >= t->count) return -1;
    t->ptr_slots[(size_t)slot] = (void *)(uintptr_t)gc_box_ptr;
    return 0;
}

int64_t stag_live_host_table_set_word(int64_t table_id, int64_t slot, uint64_t word) {
    live_engine_t *live = get_engine();
    host_table_t *t = find_table(live, table_id);
    if (!t || slot < 0 || (size_t)slot >= t->count) return -1;
    t->word_slots[(size_t)slot] = word;
    return 0;
}

uint64_t stag_live_host_get_ptr(int64_t table_id, int64_t slot) {
    live_engine_t *live = get_engine();
    host_table_t *t = find_table(live, table_id);
    if (!t || slot < 0 || (size_t)slot >= t->count) return 0u;
    return (uint64_t)(uintptr_t)t->ptr_slots[(size_t)slot];
}

uint64_t stag_live_host_get_word(int64_t table_id, int64_t slot) {
    live_engine_t *live = get_engine();
    host_table_t *t = find_table(live, table_id);
    if (!t || slot < 0 || (size_t)slot >= t->count) return 0u;
    return t->word_slots[(size_t)slot];
}

/* ============================================================================
 * Shared globals & exception tags per instance
 * ============================================================================ */

static shared_global_t *find_shared_global(live_instance_t *inst, const char *key) {
    for (size_t i = 0; i < inst->global_count; ++i) {
        if (strcmp(inst->globals[i].key, key) == 0) return &inst->globals[i];
    }
    return NULL;
}

static shared_global_t *ensure_shared_global(live_engine_t *live,
                                             live_instance_t *inst,
                                             const char *key,
                                             uint32_t size,
                                             const uint32_t *ptr_words,
                                             uint32_t num_ptrs) {
    shared_global_t *existing = find_shared_global(inst, key);
    if (existing) {
        if (existing->size != size || existing->num_ptrs != num_ptrs) return NULL;
        for (uint32_t j = 0; j < num_ptrs; ++j) {
            if (existing->ptr_words[j] != ptr_words[j]) return NULL;
        }
        return existing;
    }

    if (inst->global_count == inst->global_cap) {
        size_t next = inst->global_cap ? inst->global_cap * 2u : 16u;
        shared_global_t *nv = (shared_global_t *)realloc(inst->globals, next * sizeof *nv);
        if (!nv) return NULL;
        inst->globals = nv;
        inst->global_cap = next;
    }

    size_t alloc_size = (size_t)stag_words_for_bytes(size) * STAG_WORD_BYTES;
    if (alloc_size < STAG_WORD_BYTES) alloc_size = STAG_WORD_BYTES;

    char *kcopy = dup_cstr(key);
    void *val_mem = calloc(1u, alloc_size);
    uint8_t *flag_mem = (uint8_t *)calloc(1u, STAG_WORD_BYTES);
    uint32_t *pwords = num_ptrs > 0u ? (uint32_t *)malloc(num_ptrs * sizeof(uint32_t)) : NULL;
    if (!kcopy || !val_mem || !flag_mem || (num_ptrs > 0u && !pwords)) {
        free(kcopy);
        free(val_mem);
        free(flag_mem);
        free(pwords);
        return NULL;
    }
    if (num_ptrs > 0u) memcpy(pwords, ptr_words, num_ptrs * sizeof(uint32_t));

    for (uint32_t j = 0; j < num_ptrs; ++j) {
        void *slot = (unsigned char *)val_mem + (size_t)pwords[j] * STAG_WORD_BYTES;
        stag_rt_register_roots(live->rt, slot, 1u);
    }

    shared_global_t *g = &inst->globals[inst->global_count++];
    g->key = kcopy;
    g->val_mem = val_mem;
    g->flag_mem = flag_mem;
    g->size = size;
    g->num_ptrs = num_ptrs;
    g->ptr_words = pwords;
    g->roots_registered = num_ptrs > 0u;
    return g;
}

static uint32_t ensure_shared_exn(live_engine_t *live, live_instance_t *inst, const char *name) {
    for (size_t i = 0; i < inst->exn_count; ++i) {
        if (strcmp(inst->exns[i].name, name) == 0) return inst->exns[i].tag;
    }
    if (inst->exn_count == inst->exn_cap) {
        size_t next = inst->exn_cap ? inst->exn_cap * 2u : 8u;
        shared_exn_t *nv = (shared_exn_t *)realloc(inst->exns, next * sizeof *nv);
        if (!nv) return 0u;
        inst->exns = nv;
        inst->exn_cap = next;
    }
    char *copy = dup_cstr(name);
    if (!copy) return 0u;
    uint32_t tag = stag_rt_alloc_exn_tag(live->rt, name);
    inst->exns[inst->exn_count].name = copy;
    inst->exns[inst->exn_count].tag = tag;
    inst->exn_count++;
    return tag;
}

/* ============================================================================
 * Instance creation, revision & teardown
 * ============================================================================ */

static int64_t register_instance(live_engine_t *live, live_instance_t *inst) {
    if (live->instance_count == live->instance_cap) {
        size_t next = live->instance_cap ? live->instance_cap * 2u : 8u;
        live_instance_t **nv = (live_instance_t **)realloc(live->instances, next * sizeof *nv);
        if (!nv) return -1;
        live->instances = nv;
        live->instance_cap = next;
    }
    inst->id = (int64_t)(live->instance_count + 1u);
    live->instances[live->instance_count++] = inst;
    return inst->id;
}

int64_t stag_live_instance_create(int64_t engine_kind,
                                  int64_t opt_level,
                                  int64_t hot_threshold,
                                  int64_t host_table_id,
                                  uint64_t output_closure_box) {
    if (engine_kind < 0 || engine_kind > 2 || opt_level < 0 || opt_level > 3 ||
        hot_threshold < 0) {
        return -1;
    }
    char *err = NULL;
    live_engine_t *live = ensure_engine(&err);
    if (!live) {
        free(err);
        return -1;
    }

    live_guard_t *guard = (live_guard_t *)calloc(1u, sizeof *guard);
    if (!guard) return -1;
    guard->busy = false;
    guard->output_closure_box = (void *)(uintptr_t)output_closure_box;
    if (guard->output_closure_box) {
        stag_rt_register_roots(live->rt, &guard->output_closure_box, 1u);
        guard->root_registered = true;
    }
    if (live->guard_count == live->guard_cap) {
        size_t next = live->guard_cap ? live->guard_cap * 2u : 8u;
        live_guard_t **nv = (live_guard_t **)realloc(live->guards, next * sizeof *nv);
        if (!nv) {
            if (guard->root_registered) stag_rt_unregister_roots(live->rt, &guard->output_closure_box);
            free(guard);
            return -1;
        }
        live->guards = nv;
        live->guard_cap = next;
    }
    live->guards[live->guard_count++] = guard;

    live_instance_t *inst = (live_instance_t *)calloc(1u, sizeof *inst);
    if (!inst) return -1;
    inst->engine_kind = (stag_live_engine_t)engine_kind;
    inst->opt_level = (int)opt_level;
    inst->hot_threshold = (uint64_t)hot_threshold;
    inst->host_table_id = host_table_id;
    inst->guard = guard;

    int64_t id = register_instance(live, inst);
    if (id < 0) {
        free(inst);
        return -1;
    }
    return id;
}

int64_t stag_live_instance_create_revised(int64_t parent_inst_id,
                                          int64_t host_table_id) {
    live_engine_t *live = get_engine();
    live_instance_t *parent = find_instance(live, parent_inst_id);
    if (!parent || parent->destroyed) return -1;
    if (parent->guard->busy) return -2;

    live_instance_t *inst = (live_instance_t *)calloc(1u, sizeof *inst);
    if (!inst) return -1;
    inst->engine_kind = parent->engine_kind;
    inst->opt_level = parent->opt_level;
    inst->hot_threshold = parent->hot_threshold;
    inst->host_table_id = host_table_id >= 0 ? host_table_id : parent->host_table_id;
    inst->guard = parent->guard; /* share output callback and reentrancy guard */

    int64_t id = register_instance(live, inst);
    if (id < 0) {
        free(inst);
        return -1;
    }
    return id;
}

int64_t stag_live_instance_is_busy(int64_t inst_id) {
    live_engine_t *live = get_engine();
    live_instance_t *inst = find_instance(live, inst_id);
    if (!inst || !inst->guard) return 0;
    return inst->guard->busy ? 1 : 0;
}

int64_t stag_live_instance_global_state(int64_t inst_id, stag_str_t key) {
    live_engine_t *live = get_engine();
    live_instance_t *inst = find_instance(live, inst_id);
    if (!inst) return 0;
    char *k = dup_stag_str(key);
    if (!k) return 0;
    shared_global_t *g = find_shared_global(inst, k);
    free(k);
    if (!g) return 0;
    return (int64_t)(*g->flag_mem);
}

int64_t stag_live_instance_copy_shared_global(int64_t old_inst_id,
                                              stag_str_t old_key,
                                              int64_t new_inst_id,
                                              stag_str_t new_key) {
    live_engine_t *live = get_engine();
    live_instance_t *old_inst = find_instance(live, old_inst_id);
    live_instance_t *new_inst = find_instance(live, new_inst_id);
    if (!old_inst || !new_inst || old_inst == new_inst) return -1;
    char *ok = dup_stag_str(old_key);
    char *nk = dup_stag_str(new_key);
    if (!ok || !nk) {
        free(ok);
        free(nk);
        return -1;
    }
    shared_global_t *og = find_shared_global(old_inst, ok);
    if (!og || *og->flag_mem != 2u) {
        free(ok);
        free(nk);
        return -1;
    }
    const void *payload = og->val_mem;
    const uint32_t size = og->size;
    shared_global_t *ng = ensure_shared_global(live, new_inst, nk, size,
                                               og->ptr_words, og->num_ptrs);
    free(ok);
    free(nk);
    if (!ng) return -1;
    memcpy(ng->val_mem, payload, size);
    *ng->flag_mem = 2u;
    return 0;
}

int64_t stag_live_instance_copy_exn_tag(int64_t old_inst_id,
                                        int64_t new_inst_id,
                                        stag_str_t exn_name) {
    live_engine_t *live = get_engine();
    live_instance_t *old_inst = find_instance(live, old_inst_id);
    live_instance_t *new_inst = find_instance(live, new_inst_id);
    if (!old_inst || !new_inst) return -1;
    char *name = dup_stag_str(exn_name);
    if (!name) return -1;

    uint32_t old_tag = 0u;
    bool found = false;
    for (size_t i = 0; i < old_inst->exn_count; ++i) {
        if (strcmp(old_inst->exns[i].name, name) == 0) {
            old_tag = old_inst->exns[i].tag;
            found = true;
            break;
        }
    }
    if (!found) {
        free(name);
        return 0; /* not yet instantiated in old_inst */
    }
    for (size_t j = 0; j < new_inst->exn_count; ++j) {
        if (strcmp(new_inst->exns[j].name, name) == 0) {
            free(name);
            return new_inst->exns[j].tag == old_tag ? 0 : -1;
        }
    }
    if (new_inst->exn_count == new_inst->exn_cap) {
        size_t next = new_inst->exn_cap ? new_inst->exn_cap * 2u : 8u;
        shared_exn_t *nv = (shared_exn_t *)realloc(new_inst->exns, next * sizeof *nv);
        if (!nv) {
            free(name);
            return -1;
        }
        new_inst->exns = nv;
        new_inst->exn_cap = next;
    }
    new_inst->exns[new_inst->exn_count].name = name;
    new_inst->exns[new_inst->exn_count].tag = old_tag;
    new_inst->exn_count++;
    return 0;
}

void stag_live_supersede(int64_t inst_id) {
    live_engine_t *live = get_engine();
    if (!live || !live->bg) return;
    for (size_t i = 0; i < live->expr_count; ++i) {
        live_expr_t *e = live->exprs[i];
        if (!e || e->inst_id != inst_id) continue;
        if (e->bg_handle != 0u) {
            stag_bg_jit_cancel(live->bg, e->bg_handle);
        }
        if (e->vm_mod != NULL) {
            (void)stag_bg_jit_supersede(live->bg, e->vm_mod, UINT64_MAX);
        }
    }
}

void stag_live_destroy_instance(int64_t inst_id) {
    live_engine_t *live = get_engine();
    live_instance_t *inst = find_instance(live, inst_id);
    if (!inst || inst->destroyed) return;
    stag_live_supersede(inst_id);
    inst->destroyed = true;
}

/* ============================================================================
 * Binary reader for compact shared_globals_desc & argv_packed
 * ============================================================================ */

static bool read_u32le(const uint8_t **p, const uint8_t *end, uint32_t *out) {
    if ((size_t)(end - *p) < 4u) return false;
    const uint8_t *b = *p;
    *out = (uint32_t)b[0] | ((uint32_t)b[1] << 8) |
           ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
    *p += 4;
    return true;
}

/* ============================================================================
 * Live expression loading (reentrant-safe & transactional)
 * ============================================================================ */

int64_t stag_live_load_expr(int64_t inst_id,
                            stag_str_t vm_bytes,
                            stag_str_t tiered_ir,
                            stag_str_t prefix,
                            int64_t result_global_idx,
                            stag_str_t shared_globals_desc,
                            stag_str_t *err_out) {
    /* Reject reentrant registration BEFORE touching session or VM state. */
    if (stag_vm_is_executing()) {
        if (err_out) *err_out = make_str("BUSY: reentrant module registration while VM is executing");
        return -2;
    }
    live_engine_t *live = get_engine();
    live_instance_t *inst = find_instance(live, inst_id);
    if (!inst || inst->destroyed) {
        if (err_out) *err_out = make_str("stag_live_load_expr: invalid or destroyed instance");
        return -1;
    }

    char *err = NULL;
    stag_vm_module_t *mod = NULL;
    stag_vm_status_t vst = stag_vm_load_live(stag_str_data(vm_bytes),
                                             stag_str_len(vm_bytes), &mod, &err);
    if (vst != STAG_VM_OK) {
        if (err_out) *err_out = make_str(err ? err : "stag_vm_load_live failed");
        free(err);
        return -1;
    }

    if (result_global_idx < 0 ||
        (uint32_t)result_global_idx >= stag_vm_global_count(mod)) {
        stag_vm_destroy(mod);
        if (err_out) *err_out = make_str("stag_live_load_expr: result_global_idx out of bounds");
        return -1;
    }

    /* Bind private internal host-slot lookup symbol (exact ABI verified by stag_vm_load_live). */
    if (stag_vm_register_internal_extern(mod, "__stag_live_host_slot",
                                         (void *)(uintptr_t)&stag_live_host_get_ptr) != STAG_VM_OK) {
        stag_vm_destroy(mod);
        if (err_out) *err_out = make_str("stag_live_load_expr: failed to register internal host slot extern");
        return -1;
    }

    /* Bind shared context globals (val_mem + flag_mem) BEFORE stag_vm_init. */
    {
        const uint8_t *p = stag_str_data(shared_globals_desc);
        const uint8_t *end = p + stag_str_len(shared_globals_desc);
        if (p < end) {
            uint32_t count = 0u;
            if (!read_u32le(&p, end, &count)) {
                stag_vm_destroy(mod);
                if (err_out) *err_out = make_str("stag_live_load_expr: corrupt shared globals header");
                return -1;
            }
            for (uint32_t i = 0; i < count; ++i) {
                uint32_t klen = 0u, cell_idx = 0u, flag_idx = 0u;
                if (!read_u32le(&p, end, &klen) || (size_t)(end - p) < klen) {
                    stag_vm_destroy(mod);
                    if (err_out) *err_out = make_str("stag_live_load_expr: corrupt shared global key");
                    return -1;
                }
                char *key = (char *)malloc(klen + 1u);
                if (!key) {
                    stag_vm_destroy(mod);
                    if (err_out) *err_out = make_str("stag_live_load_expr: out of memory");
                    return -1;
                }
                if (klen > 0u) memcpy(key, p, klen);
                key[klen] = '\0';
                p += klen;
                if (!read_u32le(&p, end, &cell_idx) || !read_u32le(&p, end, &flag_idx)) {
                    free(key);
                    stag_vm_destroy(mod);
                    if (err_out) *err_out = make_str("stag_live_load_expr: corrupt shared global indices");
                    return -1;
                }
                uint32_t cell_size = stag_vm_global_size(mod, cell_idx);
                uint32_t nptrs = 0u;
                const uint32_t *pwords = stag_vm_global_ptr_words(mod, cell_idx, &nptrs);
                shared_global_t *sg = ensure_shared_global(live, inst, key, cell_size, pwords, nptrs);
                free(key);
                if (!sg ||
                    stag_vm_bind_external_global(mod, cell_idx, sg->val_mem, sg->size) != STAG_VM_OK ||
                    stag_vm_bind_external_global(mod, flag_idx, sg->flag_mem, STAG_WORD_BYTES) != STAG_VM_OK) {
                    stag_vm_destroy(mod);
                    if (err_out) *err_out = make_str("stag_live_load_expr: failed to bind shared global");
                    return -1;
                }
            }
        }
    }

    /* Bind shared exception tags BEFORE stag_vm_init so exception identity
       matches across all expressions in the same instance. */
    uint32_t exn_count = stag_vm_exn_count(mod);
    for (uint32_t i = 0; i < exn_count; ++i) {
        const char *ename = stag_vm_exn_name(mod, i);
        uint32_t tag = ensure_shared_exn(live, inst, ename ? ename : "");
        if (tag == 0u || stag_vm_bind_external_exn_tag(mod, i, tag) != STAG_VM_OK) {
            stag_vm_destroy(mod);
            if (err_out) *err_out = make_str("stag_live_load_expr: failed to bind shared exception tag");
            return -1;
        }
    }

    /* Transactional pre-allocation BEFORE mutating session->vm_mods:
       ensure zero fallible host allocations remain after registration. */
    live_expr_t *expr = (live_expr_t *)calloc(1u, sizeof *expr);
    if (!expr || !reserve_exprs(live, 1u) || !reserve_owned_mods(live, 1u)) {
        free(expr);
        stag_vm_destroy(mod);
        if (err_out) *err_out = make_str("stag_live_load_expr: out of memory");
        return -1;
    }

    uint32_t first_slot = 0u;
    if (stag_interop_register_vm_module(live->session, mod, &first_slot, &err) != STAG_INTEROP_OK) {
        free(expr);
        stag_vm_destroy(mod);
        if (err_out) *err_out = make_str(err ? err : "stag_interop_register_vm_module failed");
        free(err);
        return -1;
    }

    /* From this point on, mod is registered in live->session->vm_mods and MUST
       NOT be destroyed until stag_interop_destroy(live->session) runs! */
    if (stag_vm_init(mod, live->rt) != STAG_VM_OK) {
        live->owned_mods[live->owned_mod_count++] = mod; /* pre-reserved */
        free(expr);
        if (err_out) *err_out = make_str("stag_vm_init failed");
        return -1;
    }

    expr->inst_id = inst_id;
    expr->vm_mod = mod;
    expr->entry_stub_ptr = stag_vm_fn_code_ptr(mod, stag_vm_entry_fn(mod));
    expr->result_global_idx = (uint32_t)result_global_idx;

    if (inst->engine_kind == STAG_LIVE_ENGINE_BACKGROUND_JIT ||
        inst->engine_kind == STAG_LIVE_ENGINE_NATIVE_JIT) {
        char orc_name[64];
        snprintf(orc_name, sizeof orc_name, "stag_live_mod_%" PRIu64, live->orc_mod_seq++);
        char *prefix_c = dup_stag_str(prefix);
        const char *ir_data = (const char *)stag_str_data(tiered_ir);
        size_t ir_len = stag_str_len(tiered_ir);
        if (!prefix_c) {
            expr->sync_jit_failed = true;
            expr->sync_jit_err = dup_cstr("out of memory");
        } else if (inst->engine_kind == STAG_LIVE_ENGINE_BACKGROUND_JIT) {
            stag_interop_status_t bst;
            if (inst->hot_threshold == 0u) {
                bst = stag_bg_jit_submit(live->bg, mod, 1u, inst->opt_level,
                                         orc_name, prefix_c, ir_data, ir_len,
                                         &expr->bg_handle, &err);
            } else {
                bst = stag_bg_jit_register_threshold(live->bg, mod, 1u,
                                                     inst->opt_level,
                                                     inst->hot_threshold,
                                                     orc_name, prefix_c,
                                                     ir_data, ir_len,
                                                     &expr->bg_handle, &err);
            }
            if (bst != STAG_INTEROP_OK) {
                expr->sync_jit_failed = true;
                expr->sync_jit_err = err ? err : dup_cstr("background JIT submission failed");
                err = NULL;
            }
        } else {
            /* STAG_LIVE_ENGINE_NATIVE_JIT: synchronous ORC compile + tier-up. */
            if (stag_orc_load_ir_opt(live->orc, orc_name, ir_data, ir_len,
                                     inst->opt_level, &err) != 0) {
                free(prefix_c);
                expr->sync_jit_failed = true;
                expr->sync_jit_err = err ? err : dup_cstr("stag_orc_load_ir_opt failed");
                if (err_out) *err_out = make_str(expr->sync_jit_err);
                /* Retain mod until teardown so session->vm_mods never dangles. */
                expr->id = (int64_t)(live->expr_count + 1u);
                live->exprs[live->expr_count++] = expr;
                return -1;
            }
            if (stag_interop_tier_up_module(live->session, mod, orc_name, prefix_c, &err) != STAG_INTEROP_OK) {
                free(prefix_c);
                expr->sync_jit_failed = true;
                expr->sync_jit_err = err ? err : dup_cstr("stag_interop_tier_up_module failed");
                if (err_out) *err_out = make_str(expr->sync_jit_err);
                expr->id = (int64_t)(live->expr_count + 1u);
                live->exprs[live->expr_count++] = expr;
                return -1;
            }
            expr->sync_jit_ready = true;
        }
        free(prefix_c);
        free(err);
    }

    expr->id = (int64_t)(live->expr_count + 1u);
    live->exprs[live->expr_count++] = expr; /* pre-reserved */
    return expr->id;
}

/* ============================================================================
 * Scoped guest output forwarding & stacked eval frames
 * ============================================================================ */

typedef struct {
    live_engine_t *live;
    stag_rt_t *rt;
    live_guard_t *guard;
    stag_host_output_sink_t *sink;
    void **host_exceptions; /* Rooted [exception, next] chain for this evaluation. */
} output_cb_ctx_t;

struct stag_live_eval_frame {
    uint64_t *prev_fuel;
    stag_vm_status_t prev_vm_status;
    stag_host_output_sink_t *saved_sink;
    bool saved_gc_debug;
    uint64_t fuel_rem;
    stag_host_output_sink_t sink;
    output_cb_ctx_t cb_ctx;
    void *caught_exn;
    stag_interop_status_t call_st;
    char *call_err;
};

static void live_output_sink_fn(void *ctx_raw, const unsigned char *data, size_t size) {
    output_cb_ctx_t *ctx = (output_cb_ctx_t *)ctx_raw;
    if (!ctx || !ctx->live || !ctx->guard || !ctx->guard->output_closure_box) return;

    stag_rt_t *rt = ctx->rt;

    stag_str_t s = stag_rt_str_new(rt, data, size);
    void *str_root = (void *)(uintptr_t)s;
    stag_rt_register_roots(rt, &str_root, 1u);

    void *closure_ptr = *(void **)ctx->guard->output_closure_box;
    void *code_ptr = *(void **)closure_ptr;
    uint64_t args[2] = {
        (uint64_t)(uintptr_t)closure_ptr,
        (uint64_t)(uintptr_t)str_root,
    };
    const uint8_t arg_tys[2] = { TY_PTR_GC, TY_PTR_GC };

    stag_exn_frame_t cb_frame;
    void *volatile caught = NULL;
    stag_rt_exn_push(rt, &cb_frame);
    if (STAG_SETJMP(cb_frame.state.env) == 0) {
        char *call_err = NULL;
        (void)stag_interop_call_native(ctx->live->session, code_ptr, 2u,
                                       args, arg_tys, TY_VOID, NULL, &call_err);
        free(call_err);
        stag_rt_exn_pop(rt, &cb_frame);
    } else {
        caught = stag_rt_take_exn(rt);
    }

    stag_rt_unregister_roots(rt, &str_root);

    if (caught) {
        /* Restore this evaluation's output sink BEFORE propagating into guest
           code so that if a guest `try` handler catches the host callback's
           exception, subsequent guest output continues flowing to the sink. */
        /* A guest may catch several callback exceptions, print again and
           rethrow any earlier one. Preserve exact identities until unwind. */
        void *pending = caught;
        stag_rt_register_roots(rt, &pending, 1u);
        void **entry = stag_rt_gc_alloc(rt, stag_header_inline(2, 3));
        entry[0] = pending;
        entry[1] = ctx->host_exceptions;
        ctx->host_exceptions = entry;
        stag_rt_unregister_roots(rt, &pending);
        if (ctx->sink) {
            stag_host_restore_output_sink(ctx->sink);
        }
        stag_rt_raise(rt, caught);
    }
}

static void abort_running_globals(live_instance_t *inst) {
    for (size_t i = 0; i < inst->global_count; ++i) {
        if (*inst->globals[i].flag_mem == 1u) {
            *inst->globals[i].flag_mem = 3u;
        }
    }
}

/* ============================================================================
 * Live expression evaluation (caller-owned frames)
 * ============================================================================ */

/* Keep the mutable evaluation frame in the caller. C11 makes modified
   automatic locals of the setjmp function indeterminate after longjmp. */
static void call_live_entry(live_engine_t *live, live_expr_t *expr, stag_live_eval_frame_t *ev) {
    stag_rt_t *rt = live->rt;
    stag_exn_frame_t frame;
    stag_rt_exn_push(rt, &frame);
    if (STAG_SETJMP(frame.state.env) == 0) {
        char *err_local = NULL;
        stag_interop_status_t st = stag_interop_call_native(
            live->session, expr->entry_stub_ptr,
            0u, NULL, NULL, TY_VOID, NULL, &err_local);
        ev->call_st = st;
        ev->call_err = err_local;
        stag_rt_exn_pop(rt, &frame);
    } else {
        ev->caught_exn = stag_rt_take_exn(rt);
    }
}

int64_t stag_live_eval_box(int64_t expr_id,
                           int64_t fuel,
                           uint64_t *box_out,
                           stag_str_t *err_out) {
    live_engine_t *live = get_engine();
    if (!live) {
        if (err_out) *err_out = make_str("stag_live_eval_box: no active stag_rt_t live engine");
        return STAG_LIVE_EVAL_ERROR;
    }
    live_expr_t *expr = find_expr(live, expr_id);
    if (!expr) {
        if (err_out) *err_out = make_str("stag_live_eval_box: invalid expression handle");
        return STAG_LIVE_EVAL_ERROR;
    }
    live_instance_t *inst = find_instance(live, expr->inst_id);
    if (!inst || inst->destroyed) {
        if (err_out) *err_out = make_str("stag_live_eval_box: destroyed instance");
        return STAG_LIVE_EVAL_ERROR;
    }
    if (inst->guard->busy) {
        return STAG_LIVE_EVAL_BUSY;
    }

    stag_rt_t *rt = live->rt;
    inst->guard->busy = true;

    stag_live_eval_frame_t eval_frame;
    memset(&eval_frame, 0, sizeof eval_frame);
    stag_live_eval_frame_t *ev = &eval_frame;

    ev->saved_gc_debug = rt->debug;
    const char *live_gc_env = getenv("STAG_LIVE_GC_DEBUG");
    if (live_gc_env && strcmp(live_gc_env, "1") == 0) {
        rt->debug = true;
    }

    void *result_slot = stag_vm_global_ptr(expr->vm_mod, expr->result_global_idx);
    if (result_slot) *(uint64_t *)result_slot = 0u;

    ev->cb_ctx.live = live;
    ev->cb_ctx.rt = rt;
    ev->cb_ctx.guard = inst->guard;
    ev->cb_ctx.sink = inst->guard->output_closure_box ? &ev->sink : NULL;
    stag_rt_register_roots(rt, &ev->cb_ctx.host_exceptions, 1u);

    ev->saved_sink = stag_host_current_output_sink();
    if (inst->guard->output_closure_box) {
        stag_host_push_output_sink(&ev->sink, live_output_sink_fn, &ev->cb_ctx);
    }

    ev->prev_fuel = stag_interop_get_fuel(live->session);
    ev->prev_vm_status = stag_interop_last_vm_status(live->session);
    ev->fuel_rem = fuel > 0 ? (uint64_t)fuel : 1u;
    ev->call_st = STAG_INTEROP_OK;
    ev->call_err = NULL;
    ev->caught_exn = NULL;

    stag_interop_clear_last_vm_status(live->session);
    stag_interop_set_fuel(live->session, &ev->fuel_rem);

    call_live_entry(live, expr, ev);

    stag_vm_status_t vm_st = stag_interop_last_vm_status(live->session);

    /* Restore stacked fuel, VM status, output sink and GC debug. */
    stag_interop_set_fuel(live->session, ev->prev_fuel);
    stag_interop_set_last_vm_status(live->session, ev->prev_vm_status);
    stag_host_restore_output_sink(ev->saved_sink);
    rt->debug = ev->saved_gc_debug;
    inst->guard->busy = false;

    if (expr->bg_handle != 0u && inst->hot_threshold > 0u) {
        (void)stag_bg_jit_poll_hot(live->bg);
    }

    /* Re-raise a host callback exception ONLY if it escaped uncaught through
       guest code (if the guest caught it, ev->caught_exn is NULL or different). */
    bool from_host = false;
    for (void **p = ev->cb_ctx.host_exceptions; p; p = p[1]) {
        if (p[0] == ev->caught_exn) { from_host = true; break; }
    }
    stag_rt_unregister_roots(rt, &ev->cb_ctx.host_exceptions);
    if (from_host) {
        free(ev->call_err);
        abort_running_globals(inst);
        stag_rt_raise(rt, ev->caught_exn);
    }

    /* Interop propagates VM errors by raising Invalid_argument. Preserve
       the more precise fuel status before formatting ordinary exceptions. */
    if (vm_st == STAG_VM_OUT_OF_FUEL || ev->caught_exn != NULL) {
        free(ev->call_err);
        abort_running_globals(inst);
        if (err_out) *err_out = vm_st == STAG_VM_OUT_OF_FUEL
            ? make_str("Evaluation instruction limit exceeded")
            : format_exn_to_stag_str(rt, ev->caught_exn);
        return STAG_LIVE_EVAL_ERROR;
    }
    if (ev->call_st != STAG_INTEROP_OK) {
        abort_running_globals(inst);
        if (err_out) *err_out = make_str(ev->call_err ? ev->call_err : "Native evaluation failed");
        free(ev->call_err);
        return STAG_LIVE_EVAL_ERROR;
    }
    free(ev->call_err);

    uint64_t boxed = result_slot ? *(uint64_t *)result_slot : 0u;
    if (result_slot) *(uint64_t *)result_slot = 0u;
    if (box_out) *box_out = boxed;
    return STAG_LIVE_EVAL_OK;
}

uint64_t stag_live_eval_box_ret(int64_t expr_id,
                                int64_t fuel,
                                int64_t *status_out,
                                stag_str_t *err_out) {
    uint64_t box_ptr = 0u;
    int64_t st = stag_live_eval_box(expr_id, fuel, &box_ptr, err_out);
    if (status_out) *status_out = st;
    if (st == STAG_LIVE_EVAL_OK && box_ptr != 0u) {
        return box_ptr;
    }
    return (uint64_t)(uintptr_t)stag_rt_empty_block();
}

/* ============================================================================
 * JIT status & wait
 * ============================================================================ */

static int64_t map_bg_status(stag_bg_jit_status_t st, char *err, stag_str_t *err_out) {
    if (st == STAG_BG_JIT_FAILED && err_out) {
        *err_out = make_str(err ? err : "Background JIT compilation failed");
    }
    free(err);
    switch (st) {
        case STAG_BG_JIT_PENDING_HOT: return STAG_LIVE_JIT_PENDING_HOT;
        case STAG_BG_JIT_QUEUED:      return STAG_LIVE_JIT_QUEUED;
        case STAG_BG_JIT_COMPILING:   return STAG_LIVE_JIT_COMPILING;
        case STAG_BG_JIT_READY:       return STAG_LIVE_JIT_READY;
        case STAG_BG_JIT_FAILED:      return STAG_LIVE_JIT_FAILED;
        case STAG_BG_JIT_CANCELLED:   return STAG_LIVE_JIT_CANCELLED;
        default:                      return STAG_LIVE_JIT_FAILED;
    }
}

int64_t stag_live_status(int64_t expr_id, stag_str_t *err_out) {
    live_engine_t *live = get_engine();
    live_expr_t *expr = find_expr(live, expr_id);
    if (!expr) return STAG_LIVE_JIT_NOT_APPLICABLE;
    live_instance_t *inst = find_instance(live, expr->inst_id);
    if (!inst) return STAG_LIVE_JIT_NOT_APPLICABLE;
    if (inst->engine_kind == STAG_LIVE_ENGINE_VM) {
        return STAG_LIVE_JIT_NOT_APPLICABLE;
    }
    if (expr->sync_jit_ready) return STAG_LIVE_JIT_READY;
    if (expr->sync_jit_failed) {
        if (err_out) *err_out = make_str(expr->sync_jit_err ? expr->sync_jit_err : "JIT failed");
        return STAG_LIVE_JIT_FAILED;
    }
    if (expr->bg_handle == 0u) return STAG_LIVE_JIT_NOT_APPLICABLE;
    if (inst->hot_threshold > 0u) (void)stag_bg_jit_poll_hot(live->bg);
    char *err = NULL;
    stag_bg_jit_status_t st = stag_bg_jit_status(live->bg, expr->bg_handle, &err);
    return map_bg_status(st, err, err_out);
}

int64_t stag_live_wait(int64_t expr_id, int64_t timeout_ms, stag_str_t *err_out) {
    live_engine_t *live = get_engine();
    live_expr_t *expr = find_expr(live, expr_id);
    if (!expr) return STAG_LIVE_JIT_NOT_APPLICABLE;
    live_instance_t *inst = find_instance(live, expr->inst_id);
    if (!inst) return STAG_LIVE_JIT_NOT_APPLICABLE;
    if (inst->engine_kind == STAG_LIVE_ENGINE_VM) {
        return STAG_LIVE_JIT_NOT_APPLICABLE;
    }
    if (expr->sync_jit_ready) return STAG_LIVE_JIT_READY;
    if (expr->sync_jit_failed) {
        if (err_out) *err_out = make_str(expr->sync_jit_err ? expr->sync_jit_err : "JIT failed");
        return STAG_LIVE_JIT_FAILED;
    }
    if (expr->bg_handle == 0u) return STAG_LIVE_JIT_NOT_APPLICABLE;
    if (inst->hot_threshold > 0u) (void)stag_bg_jit_poll_hot(live->bg);
    uint64_t ms = timeout_ms > 0 ? (uint64_t)timeout_ms : 0u;
    char *err = NULL;
    stag_bg_jit_status_t st = stag_bg_jit_wait(live->bg, expr->bg_handle, ms, &err);
    return map_bg_status(st, err, err_out);
}

/* ============================================================================
 * CLI program execution (--vm and --background-jit)
 * ============================================================================ */

int64_t stag_live_run_program(stag_str_t vm_bytes,
                              stag_str_t tiered_ir,
                              stag_str_t prefix,
                              int64_t use_bg_jit,
                              int64_t opt_level,
                              stag_str_t argv_packed,
                              int64_t *exit_code_out,
                              stag_str_t *err_out) {
    if (exit_code_out) *exit_code_out = 0;
    if (stag_vm_is_executing()) {
        if (err_out) *err_out = make_str("BUSY: reentrant program execution while VM is executing");
        return -2;
    }
    char *err = NULL;
    live_engine_t *live = ensure_engine(&err);
    if (!live) {
        if (err_out) *err_out = make_str(err ? err : "stag_live: engine init failed");
        free(err);
        return -1;
    }

    const uint8_t *p = stag_str_data(argv_packed);
    const uint8_t *end = p + stag_str_len(argv_packed);
    uint32_t arg_count = 0u;
    if (p < end && !read_u32le(&p, end, &arg_count)) {
        if (err_out) *err_out = make_str("stag_live_run_program: corrupt argv");
        return -1;
    }
    char **guest_argv = (char **)calloc((size_t)arg_count + 2u, sizeof(char *));
    if (!guest_argv) {
        if (err_out) *err_out = make_str("stag_live_run_program: out of memory");
        return -1;
    }
    guest_argv[0] = dup_cstr("stag2");
    if (!guest_argv[0]) {
        free(guest_argv);
        if (err_out) *err_out = make_str("stag_live_run_program: out of memory");
        return -1;
    }
    for (uint32_t i = 0; i < arg_count; ++i) {
        uint32_t len = 0u;
        if (!read_u32le(&p, end, &len) || (size_t)(end - p) < len) {
            for (uint32_t j = 0; j <= i; ++j) free(guest_argv[j]);
            free(guest_argv);
            if (err_out) *err_out = make_str("stag_live_run_program: corrupt argv entry");
            return -1;
        }
        guest_argv[i + 1u] = (char *)malloc(len + 1u);
        if (!guest_argv[i + 1u]) {
            for (uint32_t j = 0; j <= i; ++j) free(guest_argv[j]);
            free(guest_argv);
            if (err_out) *err_out = make_str("stag_live_run_program: out of memory");
            return -1;
        }
        if (len > 0u) memcpy(guest_argv[i + 1u], p, len);
        guest_argv[i + 1u][len] = '\0';
        p += len;
    }

    stag_vm_module_t *mod = NULL;
    if (stag_vm_load(stag_str_data(vm_bytes), stag_str_len(vm_bytes), &mod, &err) != STAG_VM_OK) {
        for (uint32_t j = 0; j <= arg_count; ++j) free(guest_argv[j]);
        free(guest_argv);
        if (err_out) *err_out = make_str(err ? err : "stag_vm_load failed");
        free(err);
        return -1;
    }

    if (!reserve_owned_mods(live, 1u)) {
        stag_vm_destroy(mod);
        for (uint32_t j = 0; j <= arg_count; ++j) free(guest_argv[j]);
        free(guest_argv);
        if (err_out) *err_out = make_str("stag_live_run_program: out of memory");
        return -1;
    }

    uint32_t first_slot = 0u;
    if (stag_interop_register_vm_module(live->session, mod, &first_slot, &err) != STAG_INTEROP_OK) {
        stag_vm_destroy(mod);
        for (uint32_t j = 0; j <= arg_count; ++j) free(guest_argv[j]);
        free(guest_argv);
        if (err_out) *err_out = make_str(err ? err : "stag_interop_register_vm_module failed");
        free(err);
        return -1;
    }

    /* Registered in live->session: track ownership immediately so it is never
       destroyed before stag_interop_destroy. */
    live->owned_mods[live->owned_mod_count++] = mod;

    if (stag_vm_init(mod, live->rt) != STAG_VM_OK) {
        for (uint32_t j = 0; j <= arg_count; ++j) free(guest_argv[j]);
        free(guest_argv);
        if (err_out) *err_out = make_str("stag_vm_init failed");
        return -1;
    }

    stag_bg_jit_handle_t bg_handle = 0u;
    if (use_bg_jit) {
        char orc_name[64];
        snprintf(orc_name, sizeof orc_name, "stag_live_cli_%" PRIu64, live->orc_mod_seq++);
        char *prefix_c = dup_stag_str(prefix);
        if (prefix_c) {
            int opt = (opt_level >= 0 && opt_level <= 3) ? (int)opt_level : 2;
            (void)stag_bg_jit_submit(live->bg, mod, 1u, opt, orc_name, prefix_c,
                                     (const char *)stag_str_data(tiered_ir),
                                     stag_str_len(tiered_ir),
                                     &bg_handle, &err);
            free(err);
            err = NULL;
            free(prefix_c);
        }
    }

    int32_t saved_argc = 0;
    char **saved_argv = NULL;
    stag_rt_get_args(live->rt, &saved_argc, &saved_argv);
    stag_rt_set_args_utf8(live->rt, (int32_t)(arg_count + 1u), guest_argv);

    void *entry_stub = stag_vm_fn_code_ptr(mod, stag_vm_entry_fn(mod));
    stag_exn_frame_t frame;
    void *volatile caught_exn = NULL;
    volatile stag_interop_status_t call_st = STAG_INTEROP_OK;
    char *volatile call_err = NULL;

    stag_rt_exn_push(live->rt, &frame);
    if (STAG_SETJMP(frame.state.env) == 0) {
        char *err_local = NULL;
        call_st = stag_interop_call_native(live->session, entry_stub,
                                           0u, NULL, NULL, TY_VOID, NULL, &err_local);
        call_err = err_local;
        stag_rt_exn_pop(live->rt, &frame);
    } else {
        caught_exn = stag_rt_take_exn(live->rt);
    }

    stag_rt_set_args_utf8(live->rt, saved_argc, saved_argv);
    if (bg_handle != 0u) stag_bg_jit_cancel(live->bg, bg_handle);

    for (uint32_t j = 0; j <= arg_count; ++j) free(guest_argv[j]);
    free(guest_argv);

    if (caught_exn != NULL) {
        free((char *)call_err);
        if (err_out) *err_out = format_exn_to_stag_str(live->rt, caught_exn);
        return -1;
    }
    if (call_st != STAG_INTEROP_OK) {
        if (err_out) *err_out = make_str(call_err ? (const char *)call_err : "Native VM execution failed");
        free((char *)call_err);
        return -1;
    }
    free((char *)call_err);
    if (exit_code_out) *exit_code_out = 0;
    return 0;
}

/* ============================================================================
 * Two-phase per-stag_rt_t shutdown & teardown:
 *   Phase 1 (live_pre_destroy): stop & join bg workers -> destroy interop
 *     session -> unlink VM modules & unregister GC roots while rt is alive ->
 *     free host/instance/guard tables (retaining VM module statics/descriptors
 *     until rt is destroyed so rt->constants and heap objects stay valid).
 *   Phase 2 (live_post_destroy): destroy unlinked VM modules & expr wrappers
 *     after rt heap is freed -> destroy ORC -> free live_engine_t.
 * ============================================================================ */

static void live_pre_destroy(stag_rt_t *rt, void *state) {
    live_engine_t *live = (live_engine_t *)state;
    if (!live) return;

    if (live->bg) {
        stag_bg_jit_shutdown(live->bg);
        stag_bg_jit_destroy(live->bg);
        live->bg = NULL;
    }

    if (live->session) {
        stag_interop_destroy(live->session);
        live->session = NULL;
    }

    for (size_t i = 0; i < live->expr_count; ++i) {
        live_expr_t *e = live->exprs[i];
        if (!e) continue;
        stag_vm_unlink(e->vm_mod, rt);
    }

    for (size_t i = 0; i < live->owned_mod_count; ++i) {
        stag_vm_unlink(live->owned_mods[i], rt);
    }

    bool rt_alive = (rt != NULL && stag_rt_current() == rt);

    for (size_t i = 0; i < live->instance_count; ++i) {
        live_instance_t *inst = live->instances[i];
        if (!inst) continue;
        for (size_t j = 0; j < inst->global_count; ++j) {
            shared_global_t *g = &inst->globals[j];
            if (rt_alive && g->roots_registered) {
                for (uint32_t k = 0; k < g->num_ptrs; ++k) {
                    void *slot = (unsigned char *)g->val_mem + (size_t)g->ptr_words[k] * STAG_WORD_BYTES;
                    stag_rt_unregister_roots(rt, slot);
                }
            }
            free(g->key);
            free(g->val_mem);
            free(g->flag_mem);
            free(g->ptr_words);
        }
        free(inst->globals);
        for (size_t j = 0; j < inst->exn_count; ++j) {
            free(inst->exns[j].name);
        }
        free(inst->exns);
        free(inst);
    }
    free(live->instances);
    live->instances = NULL;
    live->instance_count = live->instance_cap = 0;

    for (size_t i = 0; i < live->guard_count; ++i) {
        live_guard_t *g = live->guards[i];
        if (!g) continue;
        if (rt_alive && g->root_registered) {
            stag_rt_unregister_roots(rt, &g->output_closure_box);
        }
        free(g);
    }
    free(live->guards);
    live->guards = NULL;
    live->guard_count = live->guard_cap = 0;

    for (size_t i = 0; i < live->table_count; ++i) {
        host_table_t *t = live->tables[i];
        if (!t) continue;
        if (rt_alive && t->roots_registered) {
            stag_rt_unregister_roots(rt, t->ptr_slots);
        }
        free(t->ptr_slots);
        free(t->word_slots);
        free(t);
    }
    free(live->tables);
    live->tables = NULL;
    live->table_count = live->table_cap = 0;

    live->rt = NULL;
}

static void live_post_destroy(void *state) {
    live_engine_t *live = (live_engine_t *)state;
    if (!live) return;
    for (size_t i = 0; i < live->expr_count; ++i) {
        live_expr_t *e = live->exprs[i];
        if (!e) continue;
        stag_vm_destroy(e->vm_mod);
        free(e->sync_jit_err);
        free(e);
    }
    free(live->exprs);
    live->exprs = NULL;
    live->expr_count = live->expr_cap = 0;

    for (size_t i = 0; i < live->owned_mod_count; ++i) {
        stag_vm_destroy(live->owned_mods[i]);
    }
    free(live->owned_mods);
    live->owned_mods = NULL;
    live->owned_mod_count = live->owned_mod_cap = 0;

    if (live->orc) {
        stag_orc_destroy(live->orc);
        live->orc = NULL;
    }
    free(live);
}
