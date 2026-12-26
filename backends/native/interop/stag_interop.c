#define _GNU_SOURCE
#include "stag_interop_internal.h"
#include "host.h"
#include "stag_rt_symbols.h"

#include <inttypes.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

_Static_assert(offsetof(stag_dispatch_slot_t, target) == 0,
               "stag_dispatch_slot_t.target must be at offset 0 for stub atomic loads");
_Static_assert(sizeof(stag_atomic_ptr_t) == sizeof(void *),
               "stag_atomic_ptr_t must match pointer size");

#define INTEROP_MAX_REG_GPRS 7u
#define INTEROP_MAX_REG_FPRS 8u
#define INTEROP_MAX_PARAMS 65535u

static _Atomic(uint64_t) interop_uid_seq = 1u;

/* ============================================================================
 * Process-global O(1) live dispatch-stub pointer registry
 *
 * Leaf lock (never acquires any session or VM lock while held). Tracks every
 * live `stag_interop` stub pointer across all sessions so tier-up can reject
 * any stub pointer (including cross-session stubs) in O(1) without scanning
 * slot arrays. Frees its backing table automatically when count drops to 0.
 * ============================================================================ */

typedef struct {
    uintptr_t *keys;
    size_t cap;
    size_t count;
    unsigned bits;
} global_stub_set_t;

static pthread_mutex_t g_stub_registry_mu = PTHREAD_MUTEX_INITIALIZER;
static global_stub_set_t g_stub_set = {0};

static inline size_t stub_ptr_hash(uintptr_t key, unsigned bits) {
    uint64_t x = (uint64_t)key;
    x ^= x >> 3;
    return (size_t)((x * UINT64_C(0x9e3779b97f4a7c15)) >> (64u - bits));
}

static bool global_stub_set_grow_locked(size_t min_entries) {
    size_t new_cap = g_stub_set.cap ? g_stub_set.cap : 64u;
    unsigned new_bits = g_stub_set.cap ? g_stub_set.bits : 6u;
    while (min_entries * 10u >= new_cap * 7u) {
        if (new_cap > SIZE_MAX / 2u / sizeof(uintptr_t)) return false;
        new_cap *= 2u;
        new_bits++;
    }
    if (new_cap == g_stub_set.cap) return true;
    uintptr_t *nk = calloc(new_cap, sizeof *nk);
    if (!nk) return false;
    size_t mask = new_cap - 1u;
    for (size_t i = 0u; i < g_stub_set.cap; ++i) {
        uintptr_t k = g_stub_set.keys[i];
        if (k != 0u) {
            size_t j = stub_ptr_hash(k, new_bits);
            while (nk[j] != 0u) j = (j + 1u) & mask;
            nk[j] = k;
        }
    }
    free(g_stub_set.keys);
    g_stub_set.keys = nk;
    g_stub_set.cap = new_cap;
    g_stub_set.bits = new_bits;
    return true;
}

static bool global_stub_set_insert_many(void *const *ptrs, uint32_t count) {
    if (count == 0u) return true;
    pthread_mutex_lock(&g_stub_registry_mu);
    if (count > SIZE_MAX - g_stub_set.count ||
        !global_stub_set_grow_locked(g_stub_set.count + (size_t)count)) {
        pthread_mutex_unlock(&g_stub_registry_mu);
        return false;
    }
    size_t mask = g_stub_set.cap - 1u;
    for (uint32_t n = 0u; n < count; ++n) {
        uintptr_t k = (uintptr_t)ptrs[n];
        if (k == 0u) continue;
        size_t i = stub_ptr_hash(k, g_stub_set.bits);
        while (g_stub_set.keys[i] != 0u) {
            if (g_stub_set.keys[i] == k) goto next_ptr;
            i = (i + 1u) & mask;
        }
        g_stub_set.keys[i] = k;
        g_stub_set.count++;
    next_ptr:;
    }
    pthread_mutex_unlock(&g_stub_registry_mu);
    return true;
}

static void global_stub_set_remove_one_locked(uintptr_t k) {
    if (g_stub_set.count == 0u || k == 0u) return;
    size_t mask = g_stub_set.cap - 1u;
    size_t i = stub_ptr_hash(k, g_stub_set.bits);
    while (g_stub_set.keys[i] != 0u) {
        if (g_stub_set.keys[i] == k) {
            /* Backward-shift deletion: zero tombstones, preserves probe chains. */
            size_t gap = i;
            size_t cur = (gap + 1u) & mask;
            while (g_stub_set.keys[cur] != 0u) {
                size_t home = stub_ptr_hash(g_stub_set.keys[cur], g_stub_set.bits);
                if (((gap - home) & mask) < ((cur - home) & mask)) {
                    g_stub_set.keys[gap] = g_stub_set.keys[cur];
                    gap = cur;
                }
                cur = (cur + 1u) & mask;
            }
            g_stub_set.keys[gap] = 0u;
            g_stub_set.count--;
            if (g_stub_set.count == 0u) {
                free(g_stub_set.keys);
                g_stub_set.keys = NULL;
                g_stub_set.cap = 0u;
                g_stub_set.bits = 0u;
            }
            return;
        }
        i = (i + 1u) & mask;
    }
}

static void global_stub_set_remove_many(void *const *ptrs, uint32_t count) {
    if (count == 0u) return;
    pthread_mutex_lock(&g_stub_registry_mu);
    for (uint32_t n = 0u; n < count; ++n) {
        global_stub_set_remove_one_locked((uintptr_t)ptrs[n]);
    }
    pthread_mutex_unlock(&g_stub_registry_mu);
}

static void global_stub_set_remove_slots(stag_dispatch_slot_t *const *slots, uint32_t count) {
    if (count == 0u) return;
    pthread_mutex_lock(&g_stub_registry_mu);
    for (uint32_t n = 0u; n < count; ++n) {
        if (slots[n]) {
            global_stub_set_remove_one_locked((uintptr_t)slots[n]->stub_ptr);
        }
    }
    pthread_mutex_unlock(&g_stub_registry_mu);
}

static bool global_stub_set_contains(void *ptr) {
    uintptr_t k = (uintptr_t)ptr;
    if (k == 0u) return false;
    pthread_mutex_lock(&g_stub_registry_mu);
    bool found = false;
    if (g_stub_set.count > 0u) {
        size_t mask = g_stub_set.cap - 1u;
        size_t i = stub_ptr_hash(k, g_stub_set.bits);
        while (g_stub_set.keys[i] != 0u) {
            if (g_stub_set.keys[i] == k) {
                found = true;
                break;
            }
            i = (i + 1u) & mask;
        }
    }
    pthread_mutex_unlock(&g_stub_registry_mu);
    return found;
}

/* ============================================================================
 * Error & IR string buffer helpers
 * ============================================================================ */

static void clear_err(char **err_out) {
    if (err_out) *err_out = NULL;
}

static void set_err(char **err_out, const char *fmt, ...) {
    if (!err_out) return;
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0) {
        va_end(ap2);
        *err_out = NULL;
        return;
    }
    char *buf = malloc((size_t)n + 1u);
    if (buf) vsnprintf(buf, (size_t)n + 1u, fmt, ap2);
    va_end(ap2);
    *err_out = buf;
}

typedef struct {
    char *data;
    size_t len;
    size_t cap;
    bool oom;
} ir_buf_t;

static bool ir_reserve(ir_buf_t *b, size_t extra) {
    if (b->oom) return false;
    if (extra > SIZE_MAX - b->len - 1u) {
        b->oom = true;
        return false;
    }
    size_t need = b->len + extra + 1u;
    if (need <= b->cap) return true;
    size_t new_cap = b->cap ? b->cap : 1024u;
    while (new_cap < need) {
        if (new_cap > SIZE_MAX / 2u) {
            new_cap = need;
            break;
        }
        new_cap *= 2u;
    }
    char *p = realloc(b->data, new_cap);
    if (!p) {
        b->oom = true;
        return false;
    }
    b->data = p;
    b->cap = new_cap;
    return true;
}

static void ir_puts(ir_buf_t *b, const char *s) {
    size_t n = strlen(s);
    if (!ir_reserve(b, n)) return;
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = '\0';
}

static void ir_printf(ir_buf_t *b, const char *fmt, ...) {
    if (b->oom) return;
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0) {
        va_end(ap2);
        b->oom = true;
        return;
    }
    if (!ir_reserve(b, (size_t)n)) {
        va_end(ap2);
        return;
    }
    vsnprintf(b->data + b->len, (size_t)n + 1u, fmt, ap2);
    va_end(ap2);
    b->len += (size_t)n;
}

/* ============================================================================
 * Type & ABI helpers (exact match with Native_llvm.Frame PR #30 ABI)
 * ============================================================================ */

static inline bool vm_ty_is_valid_param(uint8_t t) {
    return t >= TY_I8 && t <= TY_PTR_GC;
}

static inline bool vm_ty_is_valid_ret(uint8_t t) {
    return t <= TY_PTR_GC;
}

static inline bool vm_ty_is_float(uint8_t t) {
    return t == TY_F32 || t == TY_F64;
}

static const char *llvm_ty_name(uint8_t t) {
    switch (t) {
    case TY_VOID:    return "void";
    case TY_I8:      return "i8";
    case TY_I16:     return "i16";
    case TY_I32:     return "i32";
    case TY_I64:     return "i64";
    case TY_F32:     return "float";
    case TY_F64:     return "double";
    case TY_PTR_RAW: return "ptr";
    case TY_PTR_GC:  return "ptr";
    default:         return NULL;
    }
}

static char sig_ty_char(uint8_t t) {
    switch (t) {
    case TY_VOID:    return 'v';
    case TY_I8:      return 'b';
    case TY_I16:     return 's';
    case TY_I32:     return 'i';
    case TY_I64:     return 'l';
    case TY_F32:     return 'f';
    case TY_F64:     return 'd';
    case TY_PTR_RAW:
    case TY_PTR_GC:  return 'p';
    default:         return '?';
    }
}

static uint64_t hash_str(const char *s, size_t len) {
    uint64_t h = UINT64_C(14695981039346656037);
    for (size_t i = 0; i < len; ++i) {
        h ^= (uint8_t)s[i];
        h *= UINT64_C(1099511628211);
    }
    return h ? h : 1u;
}

/* Partition parameter indices [0..argc-1] into register-passed indices
   (<= 7 user GPRs + <= 8 FPRs, preserving relative order) and overflow
   indices (preserving relative order), identical to Native_llvm.Frame.partition. */
static void partition_params(uint32_t argc,
                             const uint8_t *param_tys,
                             uint32_t *reg_indices,
                             uint32_t *reg_count_out,
                             uint32_t *ovf_indices,
                             uint32_t *ovf_count_out) {
    uint32_t gpr = 0, fpr = 0, nreg = 0, novf = 0;
    for (uint32_t i = 0; i < argc; ++i) {
        if (vm_ty_is_float(param_tys[i])) {
            if (fpr < INTEROP_MAX_REG_FPRS) {
                reg_indices[nreg++] = i;
                fpr++;
            } else {
                ovf_indices[novf++] = i;
            }
        } else {
            if (gpr < INTEROP_MAX_REG_GPRS) {
                reg_indices[nreg++] = i;
                gpr++;
            } else {
                ovf_indices[novf++] = i;
            }
        }
    }
    *reg_count_out = nreg;
    *ovf_count_out = novf;
}

/* Emit LLVM IR converting typed SSA value `src_name` (of `ty`) to `i64` in `dst_name`. */
static void emit_to_i64(ir_buf_t *b, uint8_t ty, const char *src_name, const char *dst_name) {
    switch (ty) {
    case TY_I8:
    case TY_I16:
    case TY_I32:
        ir_printf(b, "  %s = zext %s %s to i64\n", dst_name, llvm_ty_name(ty), src_name);
        break;
    case TY_I64:
        ir_printf(b, "  %s = add i64 %s, 0\n", dst_name, src_name);
        break;
    case TY_F32:
        ir_printf(b, "  %s.bc = bitcast float %s to i32\n", dst_name, src_name);
        ir_printf(b, "  %s = zext i32 %s.bc to i64\n", dst_name, dst_name);
        break;
    case TY_F64:
        ir_printf(b, "  %s = bitcast double %s to i64\n", dst_name, src_name);
        break;
    case TY_PTR_RAW:
    case TY_PTR_GC:
        ir_printf(b, "  %s = ptrtoint ptr %s to i64\n", dst_name, src_name);
        break;
    default:
        abort();
    }
}

/* Emit LLVM IR converting `i64` SSA value `src_name` to `ty` in `dst_name`. */
static void emit_from_i64(ir_buf_t *b, uint8_t ty, const char *src_name, const char *dst_name) {
    switch (ty) {
    case TY_I8:
    case TY_I16:
    case TY_I32:
        ir_printf(b, "  %s = trunc i64 %s to %s\n", dst_name, src_name, llvm_ty_name(ty));
        break;
    case TY_I64:
        ir_printf(b, "  %s = add i64 %s, 0\n", dst_name, src_name);
        break;
    case TY_F32:
        ir_printf(b, "  %s.tr = trunc i64 %s to i32\n", dst_name, src_name);
        ir_printf(b, "  %s = bitcast i32 %s.tr to float\n", dst_name, dst_name);
        break;
    case TY_F64:
        ir_printf(b, "  %s = bitcast i64 %s to double\n", dst_name, src_name);
        break;
    case TY_PTR_RAW:
    case TY_PTR_GC:
        ir_printf(b, "  %s = inttoptr i64 %s to ptr\n", dst_name, src_name);
        break;
    default:
        abort();
    }
}

/* ============================================================================
 * Session data structures
 * ============================================================================ */

typedef struct {
    stag_vm_module_t *vm_mod;
    stag_dispatch_slot_t *slots;
    uint32_t first_slot;
    uint32_t fn_count;
    uint64_t min_allowed_revision;
    bool has_published;
    uint64_t max_published_revision;
    uint64_t max_known_revision;
} registered_vm_mod_t;

typedef struct {
    char *key;
    size_t key_len;
    uint64_t hash;
    stag_interop_bridge_fn fn;
} bridge_entry_t;

struct stag_interop_session {
    stag_rt_t *rt;
    stag_orc_t *orc;
    bool owns_orc;

    uint64_t *fuel;
    _Atomic(int) last_vm_status;

    /* Protects registered VM modules, slot storage, and bound-module tracking.
       Never held across execution of VM/compiled Stag code. */
    pthread_mutex_t mu;

    /* Pointer-stable slot storage: each module's slots live in their own
       heap-allocated block kept in `slot_blocks` until stag_interop_destroy
       (including blocks whose addresses were already defined in ORC before a
       failed registration, preventing dangling ORC symbols or address reuse). */
    stag_dispatch_slot_t **slot_blocks;
    uint32_t num_slot_blocks;
    uint32_t cap_slot_blocks;

    stag_dispatch_slot_t **slot_index;
    uint32_t slot_count;
    uint32_t slot_cap;

    registered_vm_mod_t *vm_mods;
    uint32_t vm_mod_count;
    uint32_t vm_mod_cap;

    /* Exclusive background-JIT manager attached to this session (if any). */
    void *bg_jit_owner;

    /* Thread-safe bridge cache (always unlocked before calling any bridge!) */
    pthread_mutex_t bridge_mu;
    bridge_entry_t *bridges;
    size_t bridge_cap;
    size_t bridge_count;
};

/* ============================================================================
 * Direction A slow path: Compiled -> VM entry point
 * ============================================================================ */

static const char *vm_status_message(stag_vm_status_t st) {
    switch (st) {
    case STAG_VM_OUT_OF_FUEL:        return "stag_interop: Tier-0 VM ran out of fuel";
    case STAG_VM_ERR_STACK_OVERFLOW: return "stag_interop: Tier-0 VM call stack overflow";
    case STAG_VM_ERR_OOM:            return "stag_interop: Tier-0 VM out of memory";
    case STAG_VM_ERR_NOT_INIT:       return "stag_interop: Tier-0 VM module not initialized";
    case STAG_VM_ERR_INVALID_ARG:    return "stag_interop: invalid Tier-0 VM call arguments";
    default:                         return "stag_interop: Tier-0 VM runtime error";
    }
}

/* Called by generated tailcc dispatch stubs when slot->target == NULL.
   `reg_args` holds ONLY the <= 15 register-passed arguments (<= 120 bytes on
   the stub's stack); any overflow arguments remain in `rt->call_args` or
   `stag_rt_call_args(rt, novf)` and are unpacked straight into the VM's
   arena-backed execution frame by `stag_vm_call_split`.
   GC-safety: zero Stag GC allocations occur before `stag_vm_call`/`stag_vm_call_split`
   roots all parameters in the callee's shadow frame.
   Exception-safety: owns zero heap allocations; if the VM raises an uncaught
   Stag exception, `stag_rt_raise` `_longjmp()`s straight over this frame and
   the stub frame back to the compiled caller's handler with zero leaks. */
static void stag_interop_vm_enter(stag_rt_t *rt,
                                  stag_dispatch_slot_t *slot,
                                  const uint64_t *reg_args,
                                  uint64_t *ret_out) {
    if (!rt || !slot || !slot->session || rt != slot->session->rt ||
        stag_rt_current() != rt || !slot->vm_mod) {
        abort();
    }
    stag_interop_session_t *session = slot->session;
    uint32_t argc = slot->sig.param_count;
    const uint8_t *ptys = slot->sig.param_tys;
    uint32_t gpr = 0u, fpr = 0u;
    for (uint32_t i = 0u; i < argc; ++i) {
        if (vm_ty_is_float(ptys[i])) {
            if (fpr < INTEROP_MAX_REG_FPRS) fpr++;
        } else {
            if (gpr < INTEROP_MAX_REG_GPRS) gpr++;
        }
    }
    uint32_t nreg = gpr + fpr;
    uint32_t novf = argc - nreg;

    stag_vm_status_t st;
    if (novf == 0u) {
        st = stag_vm_call(slot->vm_mod, slot->vm_fn_idx,
                          argc, reg_args, session->fuel, ret_out);
    } else {
        const uint64_t *ovf_args = stag_rt_call_args(rt, novf);
        st = stag_vm_call_split(slot->vm_mod, slot->vm_fn_idx,
                                nreg, reg_args, novf, ovf_args,
                                session->fuel, ret_out);
    }
    if (st != STAG_VM_OK) {
        atomic_store_explicit(&session->last_vm_status, (int)st, memory_order_relaxed);
        const char *msg = vm_status_message(st);
        stag_rt_invalid(rt, stag_rt_str_new(rt, (const uint8_t *)msg, strlen(msg)));
    }
}

/* ============================================================================
 * Direction B hook: VM -> Compiled via cached ccc -> tailcc bridge
 * ============================================================================ */

static stag_vm_status_t interop_native_call_hook(void *ctx,
                                                 stag_rt_t *rt,
                                                 void *callee_code_ptr,
                                                 uint32_t argc,
                                                 const uint64_t *args,
                                                 const uint8_t *arg_tys,
                                                 uint8_t ret_ty,
                                                 uint64_t *ret_out) {
    stag_interop_session_t *session = (stag_interop_session_t *)ctx;
    if (!session || rt != session->rt || !callee_code_ptr) {
        return STAG_VM_ERR_RUNTIME;
    }
    stag_interop_bridge_fn bridge = NULL;
    stag_interop_status_t st = stag_interop_get_bridge(session, argc, arg_tys, ret_ty, &bridge, NULL);
    if (st != STAG_INTEROP_OK || !bridge) {
        return STAG_VM_ERR_RUNTIME;
    }
    /* Zero mutexes held and zero heap allocations live across bridge(...):
       if callee_code_ptr raises a Stag exception, stag_rt_raise _longjmp()s
       cleanly over this frame back to the VM's stag_exn_frame_t. The bridge
       itself suspends and restores ffi_alloc_allowed around the tailcc call. */
    uint64_t tmp_ret = 0;
    uint64_t *dst = (ret_ty != TY_VOID) ? (ret_out ? ret_out : &tmp_ret) : NULL;
    bridge(callee_code_ptr, rt, args, dst);
    return STAG_VM_OK;
}

/* ============================================================================
 * Synchronised registry & slot storage helpers (caller holds session->mu)
 * ============================================================================ */

static bool grow_u32_cap(uint32_t cur_cap, uint32_t needed, uint32_t init_cap, uint32_t *out) {
    if (needed <= cur_cap) {
        *out = cur_cap;
        return true;
    }
    uint32_t nc = cur_cap ? cur_cap : init_cap;
    while (nc < needed) {
        if (nc > UINT32_MAX / 2u) {
            nc = needed;
            break;
        }
        nc *= 2u;
    }
    *out = nc;
    return true;
}

static bool reserve_slot_blocks_locked(stag_interop_session_t *s, uint32_t add) {
    if (add > UINT32_MAX - s->num_slot_blocks) return false;
    uint32_t need = s->num_slot_blocks + add;
    if (need <= s->cap_slot_blocks) return true;
    uint32_t nc = 0;
    grow_u32_cap(s->cap_slot_blocks, need, 4u, &nc);
    if ((size_t)nc > SIZE_MAX / sizeof *s->slot_blocks) return false;
    stag_dispatch_slot_t **nb = realloc(s->slot_blocks, (size_t)nc * sizeof *nb);
    if (!nb) return false;
    s->slot_blocks = nb;
    s->cap_slot_blocks = nc;
    return true;
}

static bool reserve_slot_index_locked(stag_interop_session_t *s, uint32_t add) {
    if (add > UINT32_MAX - s->slot_count) return false;
    uint32_t need = s->slot_count + add;
    if (need <= s->slot_cap) return true;
    uint32_t nc = 0;
    grow_u32_cap(s->slot_cap, need, 64u, &nc);
    if ((size_t)nc > SIZE_MAX / sizeof *s->slot_index) return false;
    stag_dispatch_slot_t **ni = realloc(s->slot_index, (size_t)nc * sizeof *ni);
    if (!ni) return false;
    s->slot_index = ni;
    s->slot_cap = nc;
    return true;
}

static bool reserve_vm_mods_locked(stag_interop_session_t *s, uint32_t add) {
    if (add > UINT32_MAX - s->vm_mod_count) return false;
    uint32_t need = s->vm_mod_count + add;
    if (need <= s->vm_mod_cap) return true;
    uint32_t nc = 0;
    grow_u32_cap(s->vm_mod_cap, need, 8u, &nc);
    if ((size_t)nc > SIZE_MAX / sizeof *s->vm_mods) return false;
    registered_vm_mod_t *nm = realloc(s->vm_mods, (size_t)nc * sizeof *nm);
    if (!nm) return false;
    s->vm_mods = nm;
    s->vm_mod_cap = nc;
    return true;
}

static registered_vm_mod_t *find_registered_vm_mod_locked(stag_interop_session_t *s,
                                                          const stag_vm_module_t *vm_mod) {
    for (uint32_t i = 0; i < s->vm_mod_count; ++i) {
        if (s->vm_mods[i].vm_mod == vm_mod) return &s->vm_mods[i];
    }
    return NULL;
}

static bool is_known_stub_or_vm_entry_locked(const stag_interop_session_t *s, void *ptr) {
    if (!ptr) return true;
    /* O(1) process-global check across ALL live interop sessions (blocks both
       intra-session and cross-session musttail stub cycles). */
    if (global_stub_set_contains(ptr)) return true;
    for (uint32_t m = 0; m < s->vm_mod_count; ++m) {
        if (stag_vm_owns_entry_ptr(s->vm_mods[m].vm_mod, ptr)) return true;
    }
    return false;
}

/* ============================================================================
 * Bridge hash table helpers (caller holds session->bridge_mu)
 * ============================================================================ */

static stag_interop_bridge_fn bridge_map_find_locked(const stag_interop_session_t *s,
                                                     const char *key, size_t key_len,
                                                     uint64_t hash) {
    if (s->bridge_cap == 0u) return NULL;
    size_t mask = s->bridge_cap - 1u;
    size_t i = (size_t)hash & mask;
    while (s->bridges[i].key != NULL) {
        if (s->bridges[i].hash == hash &&
            s->bridges[i].key_len == key_len &&
            memcmp(s->bridges[i].key, key, key_len) == 0) {
            return s->bridges[i].fn;
        }
        i = (i + 1u) & mask;
    }
    return NULL;
}

static bool bridge_map_grow_locked(stag_interop_session_t *s) {
    size_t new_cap = s->bridge_cap ? s->bridge_cap * 2u : 32u;
    bridge_entry_t *ne = calloc(new_cap, sizeof *ne);
    if (!ne) return false;
    size_t mask = new_cap - 1u;
    for (size_t i = 0; i < s->bridge_cap; ++i) {
        if (!s->bridges[i].key) continue;
        size_t pos = (size_t)s->bridges[i].hash & mask;
        while (ne[pos].key != NULL) pos = (pos + 1u) & mask;
        ne[pos] = s->bridges[i];
    }
    free(s->bridges);
    s->bridges = ne;
    s->bridge_cap = new_cap;
    return true;
}

static bool bridge_map_insert_locked(stag_interop_session_t *s,
                                     const char *key, size_t key_len,
                                     uint64_t hash,
                                     stag_interop_bridge_fn fn) {
    if ((s->bridge_count + 1u) * 10u >= s->bridge_cap * 7u) {
        if (!bridge_map_grow_locked(s)) return false;
    }
    char *copy = malloc(key_len + 1u);
    if (!copy) return false;
    memcpy(copy, key, key_len + 1u);
    size_t mask = s->bridge_cap - 1u;
    size_t i = (size_t)hash & mask;
    while (s->bridges[i].key != NULL) i = (i + 1u) & mask;
    s->bridges[i] = (bridge_entry_t){copy, key_len, hash, fn};
    s->bridge_count++;
    return true;
}

/* ============================================================================
 * LLVM IR generators (Direction A stubs & Direction B bridges)
 * ============================================================================ */

static bool emit_dispatch_stub_ir(ir_buf_t *b,
                                  uint64_t uid,
                                  const stag_interop_sig_t *sig) {
    uint32_t argc = sig->param_count;
    uint32_t reg_idx[INTEROP_MAX_REG_GPRS + INTEROP_MAX_REG_FPRS];
    uint32_t gpr = 0u, fpr = 0u, nreg = 0u;
    for (uint32_t i = 0u; i < argc; ++i) {
        if (vm_ty_is_float(sig->param_tys[i])) {
            if (fpr < INTEROP_MAX_REG_FPRS) {
                reg_idx[nreg++] = i;
                fpr++;
            }
        } else {
            if (gpr < INTEROP_MAX_REG_GPRS) {
                reg_idx[nreg++] = i;
                gpr++;
            }
        }
    }

    const char *ret_ll = llvm_ty_name(sig->ret_ty);
    ir_printf(b, "@stag_interop_slot_%" PRIu64 " = external global ptr\n", uid);
    ir_printf(b, "define tailcc %s @stag_interop_stub_%" PRIu64 "(ptr %%rt", ret_ll, uid);
    for (uint32_t j = 0; j < nreg; ++j) {
        uint32_t orig = reg_idx[j];
        ir_printf(b, ", %s %%p%" PRIu32, llvm_ty_name(sig->param_tys[orig]), orig);
    }
    ir_puts(b, ") {\nentry:\n");
    if (nreg > 0u) {
        ir_printf(b, "  %%reg_buf = alloca [%" PRIu32 " x i64], align 8\n", nreg);
    }
    if (sig->ret_ty != TY_VOID) {
        ir_puts(b, "  %ret_buf = alloca i64, align 8\n");
    }
    ir_printf(b, "  %%target = load atomic ptr, ptr @stag_interop_slot_%" PRIu64 " acquire, align 8\n", uid);
    ir_puts(b, "  %ready = icmp ne ptr %target, null\n");
    ir_puts(b, "  br i1 %ready, label %fast, label %slow\n");

    /* Fast path: zero touch to rt->call_args; direct musttail jump to compiled target. */
    ir_puts(b, "fast:\n");
    if (sig->ret_ty == TY_VOID) {
        ir_puts(b, "  musttail call tailcc void %target(ptr %rt");
        for (uint32_t j = 0; j < nreg; ++j) {
            uint32_t orig = reg_idx[j];
            ir_printf(b, ", %s %%p%" PRIu32, llvm_ty_name(sig->param_tys[orig]), orig);
        }
        ir_puts(b, ")\n  ret void\n");
    } else {
        ir_printf(b, "  %%fr = musttail call tailcc %s %%target(ptr %%rt", ret_ll);
        for (uint32_t j = 0; j < nreg; ++j) {
            uint32_t orig = reg_idx[j];
            ir_printf(b, ", %s %%p%" PRIu32, llvm_ty_name(sig->param_tys[orig]), orig);
        }
        ir_printf(b, ")\n  ret %s %%fr\n", ret_ll);
    }

    /* Slow path: pack ONLY the <= 15 register args into %reg_buf (<= 120 bytes
       constant stack frame regardless of argc) and enter Tier-0 VM; any
       overflow args stay in rt->call_args / stag_rt_call_args and are unpacked
       directly into the VM arena by stag_vm_call_split. */
    ir_puts(b, "slow:\n");
    for (uint32_t j = 0; j < nreg; ++j) {
        uint32_t orig = reg_idx[j];
        char src[32], dst[32];
        snprintf(src, sizeof src, "%%p%" PRIu32, orig);
        snprintf(dst, sizeof dst, "%%w%" PRIu32, j);
        emit_to_i64(b, sig->param_tys[orig], src, dst);
        ir_printf(b, "  %%s%" PRIu32 " = getelementptr inbounds [%" PRIu32 " x i64], ptr %%reg_buf, i64 0, i64 %" PRIu32 "\n",
                  j, nreg, j);
        ir_printf(b, "  store i64 %s, ptr %%s%" PRIu32 ", align 8\n", dst, j);
    }
    if (sig->ret_ty != TY_VOID) {
        ir_puts(b, "  store i64 0, ptr %ret_buf, align 8\n");
    }
    ir_printf(b, "  call void @stag_interop_vm_enter(ptr %%rt, ptr @stag_interop_slot_%" PRIu64 ", ptr %s, ptr %s)\n",
              uid,
              nreg > 0u ? "%reg_buf" : "null",
              sig->ret_ty != TY_VOID ? "%ret_buf" : "null");
    if (sig->ret_ty != TY_VOID) {
        ir_puts(b, "  %rw = load i64, ptr %ret_buf, align 8\n");
        emit_from_i64(b, sig->ret_ty, "%rw", "%rv");
        ir_printf(b, "  ret %s %%rv\n", ret_ll);
    } else {
        ir_puts(b, "  ret void\n");
    }
    ir_puts(b, "}\n\n");

    return !b->oom;
}

static bool emit_call_bridge_ir(ir_buf_t *b,
                                uint64_t uid,
                                uint32_t argc,
                                const uint8_t *arg_tys,
                                uint8_t ret_ty) {
    uint32_t stack_reg[16];
    uint32_t stack_ovf[64];
    uint32_t *reg_idx = stack_reg;
    uint32_t *ovf_idx = stack_ovf;
    bool heap_ovf = false;
    if (argc > 64u) {
        ovf_idx = malloc((size_t)argc * sizeof(uint32_t));
        if (!ovf_idx) return false;
        heap_ovf = true;
    }
    uint32_t nreg = 0, novf = 0;
    partition_params(argc, arg_tys, reg_idx, &nreg, ovf_idx, &novf);

    ir_puts(b, "declare zeroext i1 @stag_rt_ffi_suspend(ptr)\n");
    ir_puts(b, "declare void @stag_rt_ffi_resume(ptr, i1 zeroext)\n");
    if (novf > STAG_INLINE_CALL_ARGS) {
        ir_puts(b, "declare ptr @stag_rt_call_args(ptr, i64)\n");
    }
    ir_puts(b, "\n");
    ir_printf(b, "define void @stag_interop_bridge_%" PRIu64 "(ptr %%fn, ptr %%rt, ptr %%args, ptr %%ret_out) {\nentry:\n", uid);
    for (uint32_t i = 0; i < argc; ++i) {
        ir_printf(b, "  %%ap%" PRIu32 " = getelementptr i64, ptr %%args, i64 %" PRIu32 "\n", i, i);
        ir_printf(b, "  %%aw%" PRIu32 " = load i64, ptr %%ap%" PRIu32 ", align 8\n", i, i);
        char src[32], dst[32];
        snprintf(src, sizeof src, "%%aw%" PRIu32, i);
        snprintf(dst, sizeof dst, "%%a%" PRIu32, i);
        emit_from_i64(b, arg_tys[i], src, dst);
    }
    if (novf > 0u) {
        const char *base_reg = "%rt";
        uint64_t start_off = STAG_CALL_ARGS_OFFSET;
        if (novf > STAG_INLINE_CALL_ARGS) {
            ir_printf(b, "  %%ovf_base = call ptr @stag_rt_call_args(ptr %%rt, i64 %" PRIu32 ")\n", novf);
            base_reg = "%ovf_base";
            start_off = 0u;
        }
        for (uint32_t j = 0; j < novf; ++j) {
            uint32_t orig = ovf_idx[j];
            uint64_t off = start_off + (uint64_t)j * STAG_WORD_BYTES;
            ir_printf(b, "  %%os%" PRIu32 " = getelementptr i8, ptr %s, i64 %" PRIu64 "\n",
                      j, base_reg, off);
            ir_printf(b, "  store %s %%a%" PRIu32 ", ptr %%os%" PRIu32 ", align 8\n",
                      llvm_ty_name(arg_tys[orig]), orig, j);
        }
    }

    ir_puts(b, "  %saved_ffi = call zeroext i1 @stag_rt_ffi_suspend(ptr %rt)\n");
    if (ret_ty == TY_VOID) {
        ir_puts(b, "  call tailcc void %fn(ptr %rt");
        for (uint32_t j = 0; j < nreg; ++j) {
            uint32_t orig = reg_idx[j];
            ir_printf(b, ", %s %%a%" PRIu32, llvm_ty_name(arg_tys[orig]), orig);
        }
        ir_puts(b, ")\n  call void @stag_rt_ffi_resume(ptr %rt, i1 zeroext %saved_ffi)\n  ret void\n}\n");
    } else {
        ir_printf(b, "  %%rv = call tailcc %s %%fn(ptr %%rt", llvm_ty_name(ret_ty));
        for (uint32_t j = 0; j < nreg; ++j) {
            uint32_t orig = reg_idx[j];
            ir_printf(b, ", %s %%a%" PRIu32, llvm_ty_name(arg_tys[orig]), orig);
        }
        ir_puts(b, ")\n");
        emit_to_i64(b, ret_ty, "%rv", "%rw");
        ir_puts(b, "  store i64 %rw, ptr %ret_out, align 8\n");
        ir_puts(b, "  call void @stag_rt_ffi_resume(ptr %rt, i1 zeroext %saved_ffi)\n  ret void\n}\n");
    }

    if (heap_ovf) free(ovf_idx);
    return !b->oom;
}

/* ============================================================================
 * Public API implementation
 * ============================================================================ */

stag_interop_status_t stag_interop_create(stag_rt_t *rt,
                                          stag_orc_t *orc,
                                          stag_interop_session_t **out,
                                          char **err_out) {
    clear_err(err_out);
    if (!rt || !out) {
        set_err(err_out, "stag_interop_create: invalid arguments");
        return STAG_INTEROP_ERR_INVALID_ARG;
    }
    *out = NULL;

    stag_interop_session_t *s = calloc(1, sizeof *s);
    if (!s) {
        set_err(err_out, "stag_interop_create: out of memory");
        return STAG_INTEROP_ERR_OOM;
    }
    s->rt = rt;
    atomic_init(&s->last_vm_status, (int)STAG_VM_OK);
    if (pthread_mutex_init(&s->mu, NULL) != 0) {
        free(s);
        set_err(err_out, "stag_interop_create: mutex init failed");
        return STAG_INTEROP_ERR_OOM;
    }
    if (pthread_mutex_init(&s->bridge_mu, NULL) != 0) {
        pthread_mutex_destroy(&s->mu);
        free(s);
        set_err(err_out, "stag_interop_create: mutex init failed");
        return STAG_INTEROP_ERR_OOM;
    }

    if (orc) {
        if (stag_orc_claim_owner(orc, s) != 0) {
            set_err(err_out, "stag_interop_create: ORC instance is already owned by another interop session");
            pthread_mutex_destroy(&s->bridge_mu);
            pthread_mutex_destroy(&s->mu);
            free(s);
            return STAG_INTEROP_ERR_ALREADY_REGISTERED;
        }
        s->orc = orc;
        s->owns_orc = false;
    } else {
        char *orc_err = NULL;
        size_t rt_count = 0;
        const stag_rt_symbol_t *rt_syms = stag_rt_exported_symbols(&rt_count);
        const stag_rt_symbol_t host_syms[] = {
            {"stag_input", (void (*)(void))stag_input},
            {"stag_output", (void (*)(void))stag_output},
            {"stag_write_file", (void (*)(void))stag_write_file},
        };
        s->orc = stag_orc_create_with_symbols(2, rt_syms, rt_count,
                                              host_syms, 3, &orc_err);
        if (!s->orc) {
            set_err(err_out, "stag_interop_create: %s", orc_err ? orc_err : "failed to create ORC");
            free(orc_err);
            pthread_mutex_destroy(&s->bridge_mu);
            pthread_mutex_destroy(&s->mu);
            free(s);
            return STAG_INTEROP_ERR_ORC;
        }
        if (stag_orc_claim_owner(s->orc, s) != 0) {
            stag_orc_destroy(s->orc);
            pthread_mutex_destroy(&s->bridge_mu);
            pthread_mutex_destroy(&s->mu);
            free(s);
            set_err(err_out, "stag_interop_create: failed to claim internal ORC ownership");
            return STAG_INTEROP_ERR_ORC;
        }
        s->owns_orc = true;
    }

    /* Register stag_interop_vm_enter in ORC so stubs resolve without -rdynamic. */
    void *vm_enter_addr = NULL;
    void (*vm_enter_fn)(stag_rt_t *, stag_dispatch_slot_t *, const uint64_t *, uint64_t *) =
        stag_interop_vm_enter;
    memcpy(&vm_enter_addr, &vm_enter_fn, sizeof vm_enter_addr);
    char *sym_err = NULL;
    if (stag_orc_define_symbol(s->orc, "stag_interop_vm_enter", vm_enter_addr, &sym_err) != 0) {
        set_err(err_out, "stag_interop_create: %s", sym_err ? sym_err : "failed to register vm_enter");
        free(sym_err);
        if (s->owns_orc) {
            stag_orc_destroy(s->orc);
        } else {
            (void)stag_orc_release_owner(s->orc, s);
        }
        pthread_mutex_destroy(&s->bridge_mu);
        pthread_mutex_destroy(&s->mu);
        free(s);
        return STAG_INTEROP_ERR_ORC;
    }

    *out = s;
    return STAG_INTEROP_OK;
}

void stag_interop_destroy(stag_interop_session_t *session) {
    if (!session) return;
    global_stub_set_remove_slots(session->slot_index, session->slot_count);
    if (session->owns_orc) {
        stag_orc_destroy(session->orc);
    } else {
        (void)stag_orc_release_owner(session->orc, session);
    }
    for (uint32_t i = 0; i < session->num_slot_blocks; ++i) {
        free(session->slot_blocks[i]);
    }
    free(session->slot_blocks);
    free(session->slot_index);
    free(session->vm_mods);
    for (size_t i = 0; i < session->bridge_cap; ++i) {
        free(session->bridges[i].key);
    }
    free(session->bridges);
    pthread_mutex_destroy(&session->bridge_mu);
    pthread_mutex_destroy(&session->mu);
    free(session);
}

stag_rt_t *stag_interop_rt(const stag_interop_session_t *session) {
    return session ? session->rt : NULL;
}

stag_orc_t *stag_interop_orc(const stag_interop_session_t *session) {
    return session ? session->orc : NULL;
}

void stag_interop_set_fuel(stag_interop_session_t *session, uint64_t *fuel) {
    if (!session) return;
    session->fuel = fuel;
}

uint64_t *stag_interop_get_fuel(const stag_interop_session_t *session) {
    return session ? session->fuel : NULL;
}

stag_vm_status_t stag_interop_last_vm_status(const stag_interop_session_t *session) {
    return session ? (stag_vm_status_t)atomic_load_explicit(&((stag_interop_session_t *)session)->last_vm_status,
                                                            memory_order_relaxed)
                   : STAG_VM_ERR_INVALID_ARG;
}

void stag_interop_set_last_vm_status(stag_interop_session_t *session, stag_vm_status_t st) {
    if (!session) return;
    atomic_store_explicit(&session->last_vm_status, (int)st, memory_order_relaxed);
}

void stag_interop_clear_last_vm_status(stag_interop_session_t *session) {
    stag_interop_set_last_vm_status(session, STAG_VM_OK);
}

stag_interop_status_t stag_interop_register_vm_module(stag_interop_session_t *session,
                                                      stag_vm_module_t *vm_mod,
                                                      uint32_t *first_slot_out,
                                                      char **err_out) {
    clear_err(err_out);
    if (!session || !vm_mod) {
        set_err(err_out, "stag_interop_register_vm_module: invalid arguments");
        return STAG_INTEROP_ERR_INVALID_ARG;
    }

    pthread_mutex_lock(&session->mu);
    for (uint32_t i = 0; i < session->vm_mod_count; ++i) {
        if (session->vm_mods[i].vm_mod == vm_mod) {
            pthread_mutex_unlock(&session->mu);
            set_err(err_out, "stag_interop_register_vm_module: VM module already registered");
            return STAG_INTEROP_ERR_ALREADY_REGISTERED;
        }
    }

    stag_vm_status_t claim_st = stag_vm_claim_interop_owner(vm_mod, session, session->rt);
    if (claim_st != STAG_VM_OK) {
        pthread_mutex_unlock(&session->mu);
        if (claim_st == STAG_VM_ERR_ALREADY_INIT) {
            set_err(err_out, "stag_interop_register_vm_module: VM module must be registered before stag_vm_init");
            return STAG_INTEROP_ERR_VM;
        }
        if (claim_st == STAG_VM_ERR_BUSY) {
            set_err(err_out, "stag_interop_register_vm_module: VM module is already owned by another interop session");
            return STAG_INTEROP_ERR_ALREADY_REGISTERED;
        }
        set_err(err_out, "stag_interop_register_vm_module: failed to claim VM module ownership (%d)", (int)claim_st);
        return STAG_INTEROP_ERR_VM;
    }

    uint32_t fn_count = stag_vm_fn_count(vm_mod);
    if (fn_count == 0u || fn_count > UINT32_MAX - session->slot_count) {
        stag_vm_release_interop_owner(vm_mod, session);
        pthread_mutex_unlock(&session->mu);
        set_err(err_out, "stag_interop_register_vm_module: invalid function count");
        return STAG_INTEROP_ERR_INVALID_ARG;
    }

    /* Pre-reserve all registry arrays so commit cannot fail with OOM. */
    if (!reserve_slot_blocks_locked(session, 1u) ||
        !reserve_slot_index_locked(session, fn_count) ||
        !reserve_vm_mods_locked(session, 1u)) {
        stag_vm_release_interop_owner(vm_mod, session);
        pthread_mutex_unlock(&session->mu);
        set_err(err_out, "stag_interop_register_vm_module: out of memory");
        return STAG_INTEROP_ERR_OOM;
    }

    stag_dispatch_slot_t *mod_slots = calloc(fn_count, sizeof *mod_slots);
    uint64_t *uids = calloc(fn_count, sizeof *uids);
    void **stub_ptrs = calloc(fn_count, sizeof *stub_ptrs);
    stag_atomic_ptr_t **target_slots = calloc(fn_count, sizeof *target_slots);
    stag_atomic_u64_t **calls_slots = calloc(fn_count, sizeof *calls_slots);
    if (!mod_slots || !uids || !stub_ptrs || !target_slots || !calls_slots) {
        free(mod_slots);
        free(uids);
        free(stub_ptrs);
        free(target_slots);
        free(calls_slots);
        stag_vm_release_interop_owner(vm_mod, session);
        pthread_mutex_unlock(&session->mu);
        set_err(err_out, "stag_interop_register_vm_module: out of memory");
        return STAG_INTEROP_ERR_OOM;
    }

    uint32_t base_slot = session->slot_count;
    bool orc_defined = false;
    bool stubs_registered = false;
    stag_interop_status_t fail_st = STAG_INTEROP_OK;

    ir_buf_t ir = {0};
    ir_puts(&ir, "declare void @stag_interop_vm_enter(ptr, ptr, ptr, ptr)\n\n");

    for (uint32_t i = 0; i < fn_count; ++i) {
        uint16_t nparams = 0;
        const uint8_t *ptys = NULL;
        uint8_t rty = TY_VOID;
        if (!stag_vm_fn_sig(vm_mod, i, &nparams, &ptys, &rty)) {
            set_err(err_out, "stag_interop_register_vm_module: failed to read signature for fn %" PRIu32, i);
            fail_st = STAG_INTEROP_ERR_VM;
            goto fail;
        }
        stag_dispatch_slot_t *slot = &mod_slots[i];
        stag_atomic_ptr_init(&slot->target, NULL);
        stag_atomic_u64_init(&slot->calls, 0u);
        slot->vm_mod = vm_mod;
        slot->vm_fn_idx = i;
        slot->stub_ptr = NULL;
        slot->sig = (stag_interop_sig_t){nparams, ptys, rty};
        slot->session = session;
        slot->slot_idx = base_slot + i;
        target_slots[i] = &slot->target;
        calls_slots[i] = &slot->calls;

        uint64_t uid = atomic_fetch_add_explicit(&interop_uid_seq, 1u, memory_order_relaxed);
        uids[i] = uid;

        char sym_name[64];
        snprintf(sym_name, sizeof sym_name, "stag_interop_slot_%" PRIu64, uid);
        char *sym_err = NULL;
        if (stag_orc_define_symbol(session->orc, sym_name, (void *)slot, &sym_err) != 0) {
            set_err(err_out, "stag_interop_register_vm_module: %s", sym_err ? sym_err : "define_symbol failed");
            free(sym_err);
            fail_st = STAG_INTEROP_ERR_ORC;
            goto fail;
        }
        orc_defined = true;
        if (!emit_dispatch_stub_ir(&ir, uid, &slot->sig)) {
            set_err(err_out, "stag_interop_register_vm_module: out of memory emitting stubs");
            fail_st = STAG_INTEROP_ERR_OOM;
            goto fail;
        }
    }

    uint64_t mod_uid = atomic_fetch_add_explicit(&interop_uid_seq, 1u, memory_order_relaxed);
    char mod_name[64];
    snprintf(mod_name, sizeof mod_name, "stag_interop_stubs_%" PRIu64, mod_uid);

    char *orc_err = NULL;
    if (stag_orc_load_ir(session->orc, mod_name, ir.data, ir.len, &orc_err) != 0) {
        set_err(err_out, "stag_interop_register_vm_module: %s", orc_err ? orc_err : "ORC load failed");
        free(orc_err);
        fail_st = STAG_INTEROP_ERR_ORC;
        goto fail;
    }
    free(ir.data);
    ir.data = NULL;

    for (uint32_t i = 0; i < fn_count; ++i) {
        char stub_name[64];
        snprintf(stub_name, sizeof stub_name, "stag_interop_stub_%" PRIu64, uids[i]);
        void *stub_ptr = stag_orc_lookup(session->orc, mod_name, stub_name, &orc_err);
        if (!stub_ptr) {
            set_err(err_out, "stag_interop_register_vm_module: %s", orc_err ? orc_err : "ORC lookup failed");
            free(orc_err);
            fail_st = STAG_INTEROP_ERR_ORC;
            goto fail;
        }
        mod_slots[i].stub_ptr = stub_ptr;
        stub_ptrs[i] = stub_ptr;
    }

    if (!global_stub_set_insert_many(stub_ptrs, fn_count)) {
        set_err(err_out, "stag_interop_register_vm_module: out of memory registering stubs");
        fail_st = STAG_INTEROP_ERR_OOM;
        goto fail;
    }
    stubs_registered = true;

    /* Atomically install all stubs, atomic tier slots, and native_call_hook into vm_mod. */
    stag_vm_status_t inst_st = stag_vm_install_interop(vm_mod, session,
                                                       stub_ptrs, target_slots, calls_slots,
                                                       interop_native_call_hook, session);
    if (inst_st != STAG_VM_OK) {
        set_err(err_out, "stag_interop_register_vm_module: stag_vm_install_interop failed (%d)", (int)inst_st);
        fail_st = STAG_INTEROP_ERR_VM;
        goto fail;
    }

    /* Commit to session registry (zero fallible steps left). */
    session->slot_blocks[session->num_slot_blocks++] = mod_slots;
    for (uint32_t i = 0; i < fn_count; ++i) {
        session->slot_index[base_slot + i] = &mod_slots[i];
    }
    session->slot_count = base_slot + fn_count;
    session->vm_mods[session->vm_mod_count++] = (registered_vm_mod_t){
        .vm_mod = vm_mod,
        .slots = mod_slots,
        .first_slot = base_slot,
        .fn_count = fn_count,
        .min_allowed_revision = 0u,
        .has_published = false,
        .max_published_revision = 0u,
        .max_known_revision = 0u,
    };
    pthread_mutex_unlock(&session->mu);

    free(uids);
    free(stub_ptrs);
    free(target_slots);
    free(calls_slots);
    if (first_slot_out) *first_slot_out = base_slot;
    return STAG_INTEROP_OK;

fail:
    if (stubs_registered) {
        global_stub_set_remove_many(stub_ptrs, fn_count);
    }
    free(ir.data);
    free(uids);
    free(stub_ptrs);
    free(target_slots);
    free(calls_slots);
    if (orc_defined) {
        /* Keep mod_slots alive until stag_interop_destroy so ORC symbols never dangle
           and failed slot addresses are never reused. */
        session->slot_blocks[session->num_slot_blocks++] = mod_slots;
    } else {
        free(mod_slots);
    }
    (void)stag_vm_release_interop_owner(vm_mod, session);
    pthread_mutex_unlock(&session->mu);
    return fail_st;
}

uint32_t stag_interop_slot_count(const stag_interop_session_t *session) {
    if (!session) return 0u;
    stag_interop_session_t *s = (stag_interop_session_t *)session;
    pthread_mutex_lock(&s->mu);
    uint32_t n = s->slot_count;
    pthread_mutex_unlock(&s->mu);
    return n;
}

stag_dispatch_slot_t *stag_interop_slot(stag_interop_session_t *session, uint32_t slot_idx) {
    if (!session) return NULL;
    pthread_mutex_lock(&session->mu);
    stag_dispatch_slot_t *slot = slot_idx < session->slot_count ? session->slot_index[slot_idx] : NULL;
    pthread_mutex_unlock(&session->mu);
    return slot;
}

stag_dispatch_slot_t *stag_interop_find_vm_slot(stag_interop_session_t *session,
                                                const stag_vm_module_t *vm_mod,
                                                uint32_t vm_fn_idx) {
    if (!session || !vm_mod) return NULL;
    pthread_mutex_lock(&session->mu);
    stag_dispatch_slot_t *res = NULL;
    for (uint32_t i = 0; i < session->vm_mod_count; ++i) {
        if (session->vm_mods[i].vm_mod == vm_mod) {
            if (vm_fn_idx < session->vm_mods[i].fn_count) {
                res = session->slot_index[session->vm_mods[i].first_slot + vm_fn_idx];
            }
            break;
        }
    }
    pthread_mutex_unlock(&session->mu);
    return res;
}

stag_interop_status_t stag_interop_tier_up(stag_interop_session_t *session,
                                           stag_dispatch_slot_t *slot,
                                           void *compiled_tailcc_ptr) {
    if (!session || !slot || slot->session != session || !compiled_tailcc_ptr) {
        return STAG_INTEROP_ERR_INVALID_ARG;
    }
    pthread_mutex_lock(&session->mu);
    if (is_known_stub_or_vm_entry_locked(session, compiled_tailcc_ptr)) {
        pthread_mutex_unlock(&session->mu);
        return STAG_INTEROP_ERR_INVALID_ARG;
    }
    stag_atomic_ptr_store(&slot->target, compiled_tailcc_ptr);
    pthread_mutex_unlock(&session->mu);
    return STAG_INTEROP_OK;
}

/* Unified commit path (caller holds session->mu). Used by BOTH synchronous
   bind_or_tier_up_module and async stag_interop_commit_tiered_module. */
static stag_interop_status_t commit_tiered_module_locked(stag_interop_session_t *session,
                                                         registered_vm_mod_t *reg,
                                                         bool check_revision,
                                                         uint64_t revision,
                                                         bool publish_all,
                                                         void *bind_addr,
                                                         void *const *compiled_fns,
                                                         uint32_t fn_count,
                                                         void *const *globals_ptrs,
                                                         void *const *statics_ptrs,
                                                         const uint32_t *exn_ids,
                                                         void *const *stub_ptrs,
                                                         const char *err_prefix,
                                                         bool *stale_out,
                                                         char **err_out) {
    if (stale_out) *stale_out = false;
    const char *pfx = err_prefix ? err_prefix : "stag_interop_tier_up_module";

    if (!bind_addr || fn_count != reg->fn_count ||
        (fn_count > 0u && (!compiled_fns || !stub_ptrs))) {
        set_err(err_out, "%s: invalid commit arguments", pfx);
        return STAG_INTEROP_ERR_INVALID_ARG;
    }

    if (check_revision) {
        if (revision < reg->min_allowed_revision ||
            (reg->has_published && revision <= reg->max_published_revision)) {
            if (stale_out) *stale_out = true;
            return STAG_INTEROP_OK;
        }
    }

    for (uint32_t i = 0; i < fn_count; ++i) {
        if (!compiled_fns[i] || is_known_stub_or_vm_entry_locked(session, compiled_fns[i])) {
            set_err(err_out, "%s: invalid compiled function pointer at index %" PRIu32, pfx, i);
            return STAG_INTEROP_ERR_INVALID_ARG;
        }
    }

    if (stag_interop_claim_bind_fn(session, bind_addr) != STAG_INTEROP_OK) {
        set_err(err_out, "%s: tiered ORC module already bound", pfx);
        return STAG_INTEROP_ERR_INVALID_ARG;
    }

    /* Invoke @<prefix>_bind once (pure stores into freshly-loaded module's
       private globals; zero GC/callbacks; happens-before slot publications). */
    stag_tiered_bind_fn bind_fn = NULL;
    memcpy(&bind_fn, &bind_addr, sizeof bind_fn);
    bind_fn(globals_ptrs, statics_ptrs, exn_ids, stub_ptrs);

    if (publish_all) {
        for (uint32_t i = 0; i < fn_count; ++i) {
            stag_atomic_ptr_store(&reg->slots[i].target, compiled_fns[i]);
        }
        if (check_revision) {
            reg->has_published = true;
            reg->max_published_revision = revision;
            if (revision > reg->max_known_revision) {
                reg->max_known_revision = revision;
            }
        } else {
            uint64_t sync_rev = reg->has_published
                ? (reg->max_published_revision < UINT64_MAX
                       ? reg->max_published_revision + 1u
                       : UINT64_MAX)
                : 1u;
            if (reg->min_allowed_revision > sync_rev) sync_rev = reg->min_allowed_revision;
            if (reg->max_known_revision > sync_rev) sync_rev = reg->max_known_revision;
            reg->has_published = true;
            reg->max_published_revision = sync_rev;
            reg->max_known_revision = sync_rev;
        }
    }
    return STAG_INTEROP_OK;
}

static stag_interop_status_t bind_or_tier_up_module(stag_interop_session_t *session,
                                                    stag_vm_module_t *vm_mod,
                                                    const char *orc_module_name,
                                                    const char *prefix,
                                                    bool publish_all,
                                                    void *const **compiled_fns_out,
                                                    uint32_t *fn_count_out,
                                                    char **err_out) {
    clear_err(err_out);
    if (compiled_fns_out) *compiled_fns_out = NULL;
    if (fn_count_out) *fn_count_out = 0u;
    if (!session || !vm_mod || !orc_module_name || !orc_module_name[0] || !prefix || !prefix[0]) {
        set_err(err_out, "stag_interop_tier_up_module: invalid arguments");
        return STAG_INTEROP_ERR_INVALID_ARG;
    }

    size_t plen = strlen(prefix);
    if (plen > SIZE_MAX - 16u) {
        set_err(err_out, "stag_interop_tier_up_module: prefix too long");
        return STAG_INTEROP_ERR_INVALID_ARG;
    }
    char *sym_buf = malloc(plen + 16u);
    if (!sym_buf) {
        set_err(err_out, "stag_interop_tier_up_module: out of memory");
        return STAG_INTEROP_ERR_OOM;
    }

    char *orc_err = NULL;
    snprintf(sym_buf, plen + 16u, "%s_meta", prefix);
    const stag_tiered_meta_t *meta =
        (const stag_tiered_meta_t *)stag_orc_lookup(session->orc, orc_module_name, sym_buf, &orc_err);
    if (!meta) {
        set_err(err_out, "stag_interop_tier_up_module: missing %s (%s)",
                sym_buf, orc_err ? orc_err : "lookup failed");
        free(orc_err);
        free(sym_buf);
        return STAG_INTEROP_ERR_ORC;
    }

    snprintf(sym_buf, plen + 16u, "%s_bind", prefix);
    void *bind_addr = stag_orc_lookup(session->orc, orc_module_name, sym_buf, &orc_err);
    if (!bind_addr) {
        set_err(err_out, "stag_interop_tier_up_module: missing %s (%s)",
                sym_buf, orc_err ? orc_err : "lookup failed");
        free(orc_err);
        free(sym_buf);
        return STAG_INTEROP_ERR_ORC;
    }

    snprintf(sym_buf, plen + 16u, "%s_fns", prefix);
    void *const *compiled_fns =
        (void *const *)stag_orc_lookup(session->orc, orc_module_name, sym_buf, &orc_err);
    if (!compiled_fns) {
        set_err(err_out, "stag_interop_tier_up_module: missing %s (%s)",
                sym_buf, orc_err ? orc_err : "lookup failed");
        free(orc_err);
        free(sym_buf);
        return STAG_INTEROP_ERR_ORC;
    }
    free(sym_buf);

    pthread_mutex_lock(&session->mu);
    registered_vm_mod_t *reg = find_registered_vm_mod_locked(session, vm_mod);
    if (!reg) {
        pthread_mutex_unlock(&session->mu);
        set_err(err_out, "stag_interop_tier_up_module: VM module not registered in session");
        return STAG_INTEROP_ERR_INVALID_ARG;
    }
    if (!stag_vm_is_initialized(vm_mod)) {
        pthread_mutex_unlock(&session->mu);
        set_err(err_out, "stag_interop_tier_up_module: VM module must be initialized before binding/tier-up");
        return STAG_INTEROP_ERR_VM;
    }

    uint32_t vm_fn_count = reg->fn_count;
    uint32_t vm_global_count = stag_vm_global_count(vm_mod);
    uint32_t vm_static_count = 0u;
    void *const *statics_ptrs = stag_vm_static_ptrs(vm_mod, &vm_static_count);
    uint32_t vm_exn_count = 0u;
    const uint32_t *exn_ids = stag_vm_exn_ids(vm_mod, &vm_exn_count);
    uint32_t vm_code_count = 0u;
    void *const *stub_ptrs = stag_vm_fn_code_ptrs(vm_mod, &vm_code_count);
    uint64_t vm_sig_hash = stag_vm_module_sig_hash(vm_mod);

    if (meta->sig_hash != vm_sig_hash ||
        meta->fn_count != vm_fn_count ||
        meta->global_count != vm_global_count ||
        meta->static_count != vm_static_count ||
        meta->exn_count != vm_exn_count ||
        vm_code_count != vm_fn_count) {
        pthread_mutex_unlock(&session->mu);
        set_err(err_out,
                "stag_interop_tier_up_module: metadata mismatch "
                "(got hash=0x%" PRIx64 " fns=%" PRIu32 " g=%" PRIu32 " s=%" PRIu32 " e=%" PRIu32
                ", expected hash=0x%" PRIx64 " fns=%" PRIu32 " g=%" PRIu32 " s=%" PRIu32 " e=%" PRIu32 ")",
                meta->sig_hash, meta->fn_count, meta->global_count, meta->static_count, meta->exn_count,
                vm_sig_hash, vm_fn_count, vm_global_count, vm_static_count, vm_exn_count);
        return STAG_INTEROP_ERR_INVALID_ARG;
    }

    void **globals_ptrs = NULL;
    if (vm_global_count > 0u) {
        globals_ptrs = malloc((size_t)vm_global_count * sizeof *globals_ptrs);
        if (!globals_ptrs) {
            pthread_mutex_unlock(&session->mu);
            set_err(err_out, "stag_interop_tier_up_module: out of memory");
            return STAG_INTEROP_ERR_OOM;
        }
        for (uint32_t i = 0; i < vm_global_count; ++i) {
            globals_ptrs[i] = stag_vm_global_ptr(vm_mod, i);
            if (!globals_ptrs[i]) {
                free(globals_ptrs);
                pthread_mutex_unlock(&session->mu);
                set_err(err_out, "stag_interop_tier_up_module: missing VM global pointer %" PRIu32, i);
                return STAG_INTEROP_ERR_VM;
            }
        }
    }

    stag_interop_status_t st = commit_tiered_module_locked(
        session, reg, /*check_revision=*/false, /*revision=*/0u, publish_all,
        bind_addr, compiled_fns, vm_fn_count,
        globals_ptrs, statics_ptrs, exn_ids, stub_ptrs,
        "stag_interop_tier_up_module", NULL, err_out);
    free(globals_ptrs);
    pthread_mutex_unlock(&session->mu);

    if (st != STAG_INTEROP_OK) return st;

    if (compiled_fns_out) *compiled_fns_out = compiled_fns;
    if (fn_count_out) *fn_count_out = vm_fn_count;
    return STAG_INTEROP_OK;
}

stag_interop_status_t stag_interop_bind_tiered_module(stag_interop_session_t *session,
                                                      stag_vm_module_t *vm_mod,
                                                      const char *orc_module_name,
                                                      const char *prefix,
                                                      void *const **compiled_fns_out,
                                                      uint32_t *fn_count_out,
                                                      char **err_out) {
    return bind_or_tier_up_module(session, vm_mod, orc_module_name, prefix,
                                  /*publish_all=*/false, compiled_fns_out, fn_count_out, err_out);
}

stag_interop_status_t stag_interop_tier_up_module(stag_interop_session_t *session,
                                                  stag_vm_module_t *vm_mod,
                                                  const char *orc_module_name,
                                                  const char *prefix,
                                                  char **err_out) {
    return bind_or_tier_up_module(session, vm_mod, orc_module_name, prefix,
                                  /*publish_all=*/true, NULL, NULL, err_out);
}

stag_interop_status_t stag_interop_get_bridge(stag_interop_session_t *session,
                                              uint32_t argc,
                                              const uint8_t *arg_tys,
                                              uint8_t ret_ty,
                                              stag_interop_bridge_fn *out,
                                              char **err_out) {
    clear_err(err_out);
    if (!session || !out || argc > INTEROP_MAX_PARAMS ||
        (argc > 0u && !arg_tys) || !vm_ty_is_valid_ret(ret_ty)) {
        set_err(err_out, "stag_interop_get_bridge: invalid arguments");
        return STAG_INTEROP_ERR_INVALID_ARG;
    }
    for (uint32_t i = 0; i < argc; ++i) {
        if (!vm_ty_is_valid_param(arg_tys[i])) {
            set_err(err_out, "stag_interop_get_bridge: invalid arg type %" PRIu8 " at index %" PRIu32,
                    arg_tys[i], i);
            return STAG_INTEROP_ERR_INVALID_ARG;
        }
    }

    size_t key_len = (size_t)argc + 2u;
    char stack_key[128];
    char *key = stack_key;
    bool heap_key = false;
    if (key_len + 1u > sizeof stack_key) {
        key = malloc(key_len + 1u);
        if (!key) {
            set_err(err_out, "stag_interop_get_bridge: out of memory");
            return STAG_INTEROP_ERR_OOM;
        }
        heap_key = true;
    }
    for (uint32_t i = 0; i < argc; ++i) key[i] = sig_ty_char(arg_tys[i]);
    key[argc] = '_';
    key[argc + 1u] = sig_ty_char(ret_ty);
    key[key_len] = '\0';
    uint64_t h = hash_str(key, key_len);

    pthread_mutex_lock(&session->bridge_mu);
    stag_interop_bridge_fn cached = bridge_map_find_locked(session, key, key_len, h);
    if (cached) {
        pthread_mutex_unlock(&session->bridge_mu);
        if (heap_key) free(key);
        *out = cached;
        return STAG_INTEROP_OK;
    }

    uint64_t uid = atomic_fetch_add_explicit(&interop_uid_seq, 1u, memory_order_relaxed);
    ir_buf_t ir = {0};
    if (!emit_call_bridge_ir(&ir, uid, argc, arg_tys, ret_ty)) {
        pthread_mutex_unlock(&session->bridge_mu);
        free(ir.data);
        if (heap_key) free(key);
        set_err(err_out, "stag_interop_get_bridge: out of memory emitting bridge");
        return STAG_INTEROP_ERR_OOM;
    }

    char mod_name[64], fn_name[64];
    snprintf(mod_name, sizeof mod_name, "stag_interop_bridge_mod_%" PRIu64, uid);
    snprintf(fn_name, sizeof fn_name, "stag_interop_bridge_%" PRIu64, uid);

    char *orc_err = NULL;
    if (stag_orc_load_ir(session->orc, mod_name, ir.data, ir.len, &orc_err) != 0) {
        pthread_mutex_unlock(&session->bridge_mu);
        free(ir.data);
        if (heap_key) free(key);
        set_err(err_out, "stag_interop_get_bridge: %s", orc_err ? orc_err : "ORC load failed");
        free(orc_err);
        return STAG_INTEROP_ERR_ORC;
    }
    free(ir.data);

    void *addr = stag_orc_lookup(session->orc, mod_name, fn_name, &orc_err);
    if (!addr) {
        pthread_mutex_unlock(&session->bridge_mu);
        if (heap_key) free(key);
        set_err(err_out, "stag_interop_get_bridge: %s", orc_err ? orc_err : "ORC lookup failed");
        free(orc_err);
        return STAG_INTEROP_ERR_ORC;
    }

    stag_interop_bridge_fn fn = NULL;
    memcpy(&fn, &addr, sizeof fn);
    if (!bridge_map_insert_locked(session, key, key_len, h, fn)) {
        pthread_mutex_unlock(&session->bridge_mu);
        if (heap_key) free(key);
        set_err(err_out, "stag_interop_get_bridge: out of memory caching bridge");
        return STAG_INTEROP_ERR_OOM;
    }
    pthread_mutex_unlock(&session->bridge_mu);
    if (heap_key) free(key);

    *out = fn;
    return STAG_INTEROP_OK;
}

stag_interop_status_t stag_interop_call_native(stag_interop_session_t *session,
                                               void *tailcc_fn_ptr,
                                               uint32_t argc,
                                               const uint64_t *args,
                                               const uint8_t *arg_tys,
                                               uint8_t ret_ty,
                                               uint64_t *ret_out,
                                               char **err_out) {
    clear_err(err_out);
    if (!session || !tailcc_fn_ptr || (argc > 0u && !args)) {
        set_err(err_out, "stag_interop_call_native: invalid arguments");
        return STAG_INTEROP_ERR_INVALID_ARG;
    }
    if (stag_rt_current() != session->rt) {
        set_err(err_out, "stag_interop_call_native: must be called on session->rt's mutator thread");
        return STAG_INTEROP_ERR_INVALID_ARG;
    }
    stag_interop_bridge_fn bridge = NULL;
    stag_interop_status_t st = stag_interop_get_bridge(session, argc, arg_tys, ret_ty, &bridge, err_out);
    if (st != STAG_INTEROP_OK) return st;

    uint64_t tmp_ret = 0;
    uint64_t *dst = (ret_ty != TY_VOID) ? (ret_out ? ret_out : &tmp_ret) : NULL;
    bridge(tailcc_fn_ptr, session->rt, args, dst);
    return STAG_INTEROP_OK;
}

char *stag_interop_format_stub_ir(uint32_t argc, const uint8_t *arg_tys, uint8_t ret_ty) {
    if (argc > INTEROP_MAX_PARAMS || (argc > 0u && !arg_tys) || !vm_ty_is_valid_ret(ret_ty)) {
        return NULL;
    }
    for (uint32_t i = 0; i < argc; ++i) {
        if (!vm_ty_is_valid_param(arg_tys[i])) return NULL;
    }
    ir_buf_t ir = {0};
    ir_puts(&ir, "declare void @stag_interop_vm_enter(ptr, ptr, ptr, ptr)\n\n");
    stag_interop_sig_t sig = {(uint16_t)argc, arg_tys, ret_ty};
    if (!emit_dispatch_stub_ir(&ir, 1u, &sig)) {
        free(ir.data);
        return NULL;
    }
    return ir.data;
}

char *stag_interop_format_bridge_ir(uint32_t argc, const uint8_t *arg_tys, uint8_t ret_ty) {
    if (argc > INTEROP_MAX_PARAMS || (argc > 0u && !arg_tys) || !vm_ty_is_valid_ret(ret_ty)) {
        return NULL;
    }
    for (uint32_t i = 0; i < argc; ++i) {
        if (!vm_ty_is_valid_param(arg_tys[i])) return NULL;
    }
    ir_buf_t ir = {0};
    if (!emit_call_bridge_ir(&ir, 1u, argc, arg_tys, ret_ty)) {
        free(ir.data);
        return NULL;
    }
    return ir.data;
}

/* ============================================================================
 * Package-private helpers for Milestone I4 (stag_bg_jit.c)
 * ============================================================================ */

bool stag_interop_claim_bg_jit(stag_interop_session_t *session, void *owner) {
    if (!session || !owner) return false;
    pthread_mutex_lock(&session->mu);
    if (session->bg_jit_owner != NULL) {
        pthread_mutex_unlock(&session->mu);
        return false;
    }
    session->bg_jit_owner = owner;
    pthread_mutex_unlock(&session->mu);
    return true;
}

void stag_interop_release_bg_jit(stag_interop_session_t *session, void *owner) {
    if (!session || !owner) return;
    pthread_mutex_lock(&session->mu);
    if (session->bg_jit_owner == owner) {
        session->bg_jit_owner = NULL;
    }
    pthread_mutex_unlock(&session->mu);
}

bool stag_interop_lookup_vm_mod_slots(stag_interop_session_t *session,
                                      const stag_vm_module_t *vm_mod,
                                      stag_dispatch_slot_t **slots_out,
                                      uint32_t *fn_count_out) {
    if (slots_out) *slots_out = NULL;
    if (fn_count_out) *fn_count_out = 0u;
    if (!session || !vm_mod) return false;
    pthread_mutex_lock(&session->mu);
    bool found = false;
    for (uint32_t i = 0; i < session->vm_mod_count; ++i) {
        if (session->vm_mods[i].vm_mod == vm_mod) {
            if (slots_out) *slots_out = session->vm_mods[i].slots;
            if (fn_count_out) *fn_count_out = session->vm_mods[i].fn_count;
            found = true;
            break;
        }
    }
    pthread_mutex_unlock(&session->mu);
    return found;
}

stag_interop_status_t stag_interop_claim_bind_fn(stag_interop_session_t *session,
                                                 void *bind_addr) {
    if (!session || !bind_addr) return STAG_INTEROP_ERR_INVALID_ARG;
    return stag_orc_claim_bind_addr(session->orc, bind_addr) == 0
               ? STAG_INTEROP_OK
               : STAG_INTEROP_ERR_ALREADY_REGISTERED;
}

bool stag_interop_check_revision_stale(stag_interop_session_t *session,
                                       const stag_vm_module_t *vm_mod,
                                       uint64_t revision,
                                       bool record_if_active) {
    if (!session || !vm_mod) return true;
    pthread_mutex_lock(&session->mu);
    registered_vm_mod_t *reg = find_registered_vm_mod_locked(session, vm_mod);
    if (!reg) {
        pthread_mutex_unlock(&session->mu);
        return true;
    }
    bool stale = (revision < reg->min_allowed_revision) ||
                 (reg->has_published && revision <= reg->max_published_revision);
    if (!stale && record_if_active && revision > reg->max_known_revision) {
        reg->max_known_revision = revision;
    }
    pthread_mutex_unlock(&session->mu);
    return stale;
}

stag_interop_status_t stag_interop_supersede_vm_mod(stag_interop_session_t *session,
                                                    const stag_vm_module_t *vm_mod,
                                                    uint64_t min_revision) {
    if (!session || !vm_mod) return STAG_INTEROP_ERR_INVALID_ARG;
    pthread_mutex_lock(&session->mu);
    registered_vm_mod_t *reg = find_registered_vm_mod_locked(session, vm_mod);
    if (!reg) {
        pthread_mutex_unlock(&session->mu);
        return STAG_INTEROP_ERR_INVALID_ARG;
    }
    if (min_revision > reg->min_allowed_revision) {
        reg->min_allowed_revision = min_revision;
    }
    if (min_revision > reg->max_known_revision) {
        reg->max_known_revision = min_revision;
    }
    pthread_mutex_unlock(&session->mu);
    return STAG_INTEROP_OK;
}

stag_interop_status_t stag_interop_commit_tiered_module(
    stag_interop_session_t *session,
    const stag_vm_module_t *vm_mod,
    bool check_revision,
    uint64_t revision,
    bool publish_all,
    void *bind_addr,
    void *const *compiled_fns,
    uint32_t fn_count,
    void *const *globals_ptrs,
    void *const *statics_ptrs,
    const uint32_t *exn_ids,
    void *const *stub_ptrs,
    const char *err_prefix,
    bool *stale_out,
    char **err_out) {
    clear_err(err_out);
    if (stale_out) *stale_out = false;
    const char *pfx = err_prefix ? err_prefix : "stag_interop_commit_tiered_module";
    if (!session || !vm_mod) {
        set_err(err_out, "%s: invalid arguments", pfx);
        return STAG_INTEROP_ERR_INVALID_ARG;
    }
    pthread_mutex_lock(&session->mu);
    registered_vm_mod_t *reg = find_registered_vm_mod_locked(session, vm_mod);
    if (!reg) {
        pthread_mutex_unlock(&session->mu);
        set_err(err_out, "%s: VM module not registered in session", pfx);
        return STAG_INTEROP_ERR_INVALID_ARG;
    }
    stag_interop_status_t st = commit_tiered_module_locked(
        session, reg, check_revision, revision, publish_all,
        bind_addr, compiled_fns, fn_count,
        globals_ptrs, statics_ptrs, exn_ids, stub_ptrs,
        pfx, stale_out, err_out);
    pthread_mutex_unlock(&session->mu);
    return st;
}
