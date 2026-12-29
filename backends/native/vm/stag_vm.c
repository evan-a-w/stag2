#ifndef _WIN32
#define _GNU_SOURCE
#endif
#include "stag_vm.h"
#include "stag_rt_internal.h"
#include "stag_sync.h"
#include "stag_tailcc_abi.h"
#include "stag_vm_format.h"

#ifdef _WIN32
#ifndef PSAPI_VERSION
#define PSAPI_VERSION 2
#endif
#include <psapi.h>
#else
#include <dlfcn.h>
#endif
#include <inttypes.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__GNUC__) || defined(__clang__)
#define VM_NOINLINE __attribute__((noinline))
#else
#define VM_NOINLINE
#endif

#define VM_FN_MAGIC UINT64_C(0x53544147564d464e) /* "STAGVMFN" */
/* Matches payload_size() in stag_rt_internal.h (PAGE = 65536). */
#define VM_MAX_TYPE_DESC_WORDS (((size_t)PTRDIFF_MAX - 65536u - 8u) / 8u)
/* Hard cap on non-tail VM call recursion depth to prevent runaway recursion. */
#define VM_MAX_CALL_DEPTH 16384u
/* Hard cap on nested C-stack stag_vm_call re-entries (e.g. alternating
   mixed-tier VM <-> Native tail bounces) to prevent OS stack overflow. */
#define VM_MAX_REENTRY_DEPTH 256u

_Static_assert(sizeof(stag_atomic_ptr_t) == sizeof(void *),
               "stag_atomic_ptr_t must match pointer size");
_Static_assert(_Alignof(stag_atomic_ptr_t) == _Alignof(void *),
               "stag_atomic_ptr_t must match pointer alignment");
_Static_assert(sizeof(stag_atomic_u64_t) == sizeof(uint64_t),
               "stag_atomic_u64_t must match uint64_t size");
_Static_assert(_Alignof(stag_atomic_u64_t) == _Alignof(uint64_t),
               "stag_atomic_u64_t must match uint64_t alignment");

void stag_atomic_ptr_init(stag_atomic_ptr_t *slot, void *val) {
    atomic_init(&slot->raw, val);
}
void *stag_atomic_ptr_load(const stag_atomic_ptr_t *slot) {
    return atomic_load_explicit(&((stag_atomic_ptr_t *)slot)->raw, memory_order_acquire);
}
void stag_atomic_ptr_store(stag_atomic_ptr_t *slot, void *val) {
    atomic_store_explicit(&slot->raw, val, memory_order_release);
}
void stag_atomic_u64_init(stag_atomic_u64_t *slot, uint64_t val) {
    atomic_init(&slot->raw, val);
}
uint64_t stag_atomic_u64_load(const stag_atomic_u64_t *slot) {
    return atomic_load_explicit(&((stag_atomic_u64_t *)slot)->raw, memory_order_relaxed);
}

/* Arch-specific non-variadic C ABI trampoline (backends/native/vm/stag_vm_abi.S). */
_Static_assert(VM_MAX_EXTERN_GPRS == 8u, "stag_vm_abi.S expects 8 GPR argument slots");
_Static_assert(VM_MAX_EXTERN_FPRS == 8u, "stag_vm_abi.S expects 8 FPR argument slots");
#if defined(_WIN32) && defined(__x86_64__)
_Static_assert(VM_MAX_EXTERN_GPRS + VM_MAX_EXTERN_FPRS == 16u,
               "Win64 stag_vm_abi.S expects 16 positional argument slots");
extern void stag_vm_abi_call(void *fn,
                             const uint64_t *slots,
                             uint64_t *ret_gpr,
                             uint64_t *ret_fpr);
#else
extern void stag_vm_abi_call(void *fn,
                             const uint64_t *gprs,
                             const uint64_t *fprs,
                             uint64_t *ret_gpr,
                             uint64_t *ret_fpr);
#endif

/* ============================================================================
 * Module data structures
 * ============================================================================ */

typedef struct {
    uint8_t op;
    uint8_t sub;
    uint16_t aux;
    uint32_t dst;
    uint32_t a;
    uint32_t b;
} vm_instr_t;

typedef struct {
    uint32_t word_offset;
    uint32_t align;
} vm_stack_slot_t;

typedef struct {
    uint64_t key;
    uint32_t target_pc;
} vm_switch_case_t;

typedef struct {
    uint32_t num_cases;
    uint32_t default_pc;
    uint8_t width;
    vm_switch_case_t *cases;
} vm_switch_t;

typedef struct {
    uint32_t num_regs;
    uint16_t num_params;
    uint8_t ret_ty;
    uint8_t uses_caller_region;
    uint8_t *param_tys;
    uint32_t shadow_desc_idx;
    uint32_t *reg_to_shadow; /* length num_regs; VM_NO_SHADOW_DESC if untraced */
    uint32_t num_stack_slots;
    vm_stack_slot_t *stack_slots;
    uint32_t num_exn_slots;
    uint32_t num_consts;
    uint64_t *consts;
    uint32_t arg_pool_len;
    uint32_t *arg_pool;
    uint8_t *arg_ty_pool;
    uint32_t num_switches;
    vm_switch_t *switches;
    uint32_t code_len;
    vm_instr_t *code;
} vm_func_t;

typedef struct {
    uint8_t kind; /* 0 = Bytes, 1 = Closure */
    uint32_t len_or_fn;
    uint8_t *bytes; /* owned raw bytes for kind == 0 */
    void *raw_alloc; /* 8-byte aligned [header | payload] block allocated on init */
} vm_static_t;

typedef struct {
    uint32_t size;
    uint32_t num_ptrs;
    uint32_t *ptr_words;
    void *mem; /* zeroed storage allocated on init, or externally bound */
    bool external_mem;
} vm_global_t;

typedef struct {
    char *name;
    uint8_t num_params;
    uint8_t ret_abi;
    bool noalloc;
    uint8_t *param_abis;
    void *resolved_ptr;
} vm_extern_t;

typedef struct vm_extern_override {
    char *name;
    void *fn_ptr;
} vm_extern_override_t;

/* O(1) open-addressed pointer hash table mapping custom VM entry stub pointers
   (installed via stag_vm_set_fn_code_ptr) to their Tier-0 fn_idx.
   Tiered-up native functions are excluded from this table. */
typedef struct {
    uintptr_t key; /* 0 = empty */
    uint32_t fn_idx;
} vm_ptr_slot_t;

typedef struct {
    vm_ptr_slot_t *slots;
    size_t cap;
    size_t count;
    unsigned bits;
} vm_ptr_map_t;

/* Stable per-function dispatch descriptor:
   In Tier-0, fn_code_ptrs[i] points to &fn_entries[i].
   In Milestone I3, stag_vm_set_fn_code_ptr can replace fn_code_ptrs[i] with a
   VM-owned tailcc dispatch stub (still routing to Tier-0), while
   stag_vm_tier_up_fn marks is_native[i] = true and installs a native code
   pointer that routes to native_call_hook. */
typedef struct {
    uint64_t magic;
    stag_vm_module_t *mod;
    uint32_t fn_idx;
    uint32_t reserved;
} vm_fn_entry_t;

typedef enum {
    VM_MOD_UNINIT = 0,
    VM_MOD_INITIALIZING = 1,
    VM_MOD_INITIALIZED = 2,
    VM_MOD_UNLINKED = 3
} vm_mod_state_t;

typedef enum {
    VM_INTEROP_NONE = 0,
    VM_INTEROP_PENDING = 1,
    VM_INTEROP_INSTALLED = 2
} vm_interop_state_t;

struct stag_vm_module {
    uint32_t entry_fn;
    uint8_t entry_ret_kind;

    uint32_t num_type_descs;
    stag_type_desc_t **type_descs;

    uint32_t num_array_descs;
    stag_array_desc_t **array_descs;

    uint32_t num_statics;
    vm_static_t *statics;
    void **static_ptrs; /* payload pointers registered with stag_rt */

    uint32_t num_globals;
    vm_global_t *globals;

    uint32_t num_exns;
    char **exn_names;
    uint32_t *exn_tags;

    uint32_t num_externs;
    vm_extern_t *externs;

    vm_extern_override_t *overrides;
    size_t num_overrides;
    size_t cap_overrides;

    uint32_t num_fns;
    vm_func_t *fns;
    vm_fn_entry_t *fn_entries;
    void **fn_code_ptrs;
    bool *is_native;
    stag_atomic_ptr_t **tier_targets;
    stag_atomic_u64_t **tier_calls;
    vm_ptr_map_t custom_ptrs;
    /* Previously-published custom stubs / native targets retired when replaced
       or tiered up; reserved for mod's lifetime so stale dynamic closures
       cannot silently alias a newly-registered function. */
    vm_ptr_map_t retired_ptrs;

    vm_mod_state_t state;
    stag_rt_t *rt;
    vm_interop_state_t interop_state;
    void *interop_owner;
    stag_rt_t *interop_expected_rt;

    stag_vm_native_call_fn native_call_hook;
    void *native_call_ctx;
    stag_vm_checkpoint_fn checkpoint_hook;
    void *checkpoint_ctx;

    /* Intrusive linked list of initialised modules for cross-module VM indirect calls */
    struct stag_vm_module *list_prev;
    struct stag_vm_module *list_next;
};

static stag_mutex_t vm_modules_mu = STAG_MUTEX_INITIALIZER;

/* The directory expires with the runtime. Ordinary module destruction
   after teardown never follows links into other retired modules. */
static void vm_module_list_add_locked(stag_vm_module_t *mod) {
    stag_rt_t *rt = mod->rt;
    mod->list_prev = NULL;
    mod->list_next = rt->vm_modules;
    if (mod->list_next) mod->list_next->list_prev = mod;
    rt->vm_modules = mod;
}

static inline size_t vm_ptr_hash(uintptr_t key, unsigned bits) {
    uint64_t x = (uint64_t)key;
    x ^= x >> 3;
    return (size_t)((x * UINT64_C(0x9e3779b97f4a7c15)) >> (64u - bits));
}

static bool vm_ptr_map_find(const vm_ptr_map_t *map, uintptr_t key, uint32_t *fn_idx_out) {
    if (map->count == 0 || key == 0) return false;
    size_t mask = map->cap - 1u;
    size_t i = vm_ptr_hash(key, map->bits);
    while (map->slots[i].key != 0u) {
        if (map->slots[i].key == key) {
            *fn_idx_out = map->slots[i].fn_idx;
            return true;
        }
        i = (i + 1u) & mask;
    }
    return false;
}

static bool vm_ptr_map_grow(vm_ptr_map_t *map) {
    size_t new_cap = map->cap ? map->cap * 2u : 16u;
    unsigned new_bits = map->cap ? map->bits + 1u : 4u;
    vm_ptr_slot_t *ns = calloc(new_cap, sizeof *ns);
    if (!ns) return false;
    size_t mask = new_cap - 1u;
    for (size_t i = 0; i < map->cap; ++i) {
        if (map->slots[i].key != 0u) {
            size_t j = vm_ptr_hash(map->slots[i].key, new_bits);
            while (ns[j].key != 0u) j = (j + 1u) & mask;
            ns[j] = map->slots[i];
        }
    }
    free(map->slots);
    map->slots = ns;
    map->cap = new_cap;
    map->bits = new_bits;
    return true;
}

static stag_vm_status_t vm_ptr_map_insert(vm_ptr_map_t *map, uintptr_t key, uint32_t fn_idx) {
    if (key == 0u) return STAG_VM_ERR_INVALID_ARG;
    if (map->cap == 0 || (map->count + 1u) * 2u > map->cap) {
        if (!vm_ptr_map_grow(map)) return STAG_VM_ERR_OOM;
    }
    size_t mask = map->cap - 1u;
    size_t i = vm_ptr_hash(key, map->bits);
    while (map->slots[i].key != 0u) {
        if (map->slots[i].key == key) {
            if (map->slots[i].fn_idx == fn_idx) return STAG_VM_OK;
            return STAG_VM_ERR_INVALID_ARG;
        }
        i = (i + 1u) & mask;
    }
    map->slots[i].key = key;
    map->slots[i].fn_idx = fn_idx;
    map->count++;
    return STAG_VM_OK;
}

static void vm_ptr_map_remove(vm_ptr_map_t *map, uintptr_t key) {
    if (map->count == 0 || key == 0u) return;
    size_t mask = map->cap - 1u;
    size_t i = vm_ptr_hash(key, map->bits);
    while (map->slots[i].key != 0u && map->slots[i].key != key) {
        i = (i + 1u) & mask;
    }
    if (map->slots[i].key == 0u) return;
    map->count--;
    size_t gap = i;
    size_t cur = (gap + 1u) & mask;
    while (map->slots[cur].key != 0u) {
        size_t home = vm_ptr_hash(map->slots[cur].key, map->bits);
        if (((gap - home) & mask) < ((cur - home) & mask)) {
            map->slots[gap] = map->slots[cur];
            gap = cur;
        }
        cur = (cur + 1u) & mask;
    }
    map->slots[gap].key = 0u;
    map->slots[gap].fn_idx = 0u;
}

/* ============================================================================
 * Error & checked arithmetic helpers
 * ============================================================================ */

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

static bool checked_mul_size(size_t a, size_t b, size_t *out) {
    if (a != 0 && b > SIZE_MAX / a) return false;
    *out = a * b;
    return true;
}

static bool checked_add_size(size_t a, size_t b, size_t *out) {
    if (b > SIZE_MAX - a) return false;
    *out = a + b;
    return true;
}

static bool valid_bitmap_words(uint64_t size_words, uint64_t ptrdata_words,
                               uint32_t n_words, const uint64_t *words) {
    if (ptrdata_words > size_words) return false;
    uint64_t req = (ptrdata_words / 64u) + ((ptrdata_words % 64u) != 0u ? 1u : 0u);
    if ((uint64_t)n_words != req) return false;
    if (ptrdata_words % 64u != 0u) {
        if ((words[ptrdata_words / 64u] >> (ptrdata_words % 64u)) != 0u) return false;
    }
    return true;
}

/* ============================================================================
 * Bytecode reader
 * ============================================================================ */

typedef struct {
    const uint8_t *data;
    size_t len;
    size_t pos;
} vm_reader_t;

static size_t rd_rem(const vm_reader_t *r) { return r->len - r->pos; }

static bool rd_u8(vm_reader_t *r, uint8_t *out) {
    if (rd_rem(r) < 1u) return false;
    *out = r->data[r->pos++];
    return true;
}

static bool rd_u16(vm_reader_t *r, uint16_t *out) {
    if (rd_rem(r) < 2u) return false;
    const uint8_t *p = r->data + r->pos;
    *out = (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
    r->pos += 2u;
    return true;
}

static bool rd_u32(vm_reader_t *r, uint32_t *out) {
    if (rd_rem(r) < 4u) return false;
    const uint8_t *p = r->data + r->pos;
    *out = (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
    r->pos += 4u;
    return true;
}

static bool rd_u64(vm_reader_t *r, uint64_t *out) {
    uint32_t lo = 0, hi = 0;
    if (!rd_u32(r, &lo) || !rd_u32(r, &hi)) return false;
    *out = (uint64_t)lo | ((uint64_t)hi << 32);
    return true;
}

static bool rd_bytes(vm_reader_t *r, void *dst, size_t n) {
    if (rd_rem(r) < n) return false;
    if (n > 0) memcpy(dst, r->data + r->pos, n);
    r->pos += n;
    return true;
}

/* ============================================================================
 * Validation helpers
 * ============================================================================ */

static bool valid_int_width(uint16_t w) {
    return w == 1u || w == 2u || w == 4u || w == 8u;
}

static bool valid_fp_width(uint16_t w) {
    return w == 4u || w == 8u;
}

static bool desc_bitmap_bit(const stag_type_desc_t *d, uint64_t word) {
    if (word >= d->ptrdata_words) return false;
    return ((d->bitmap[word / 64u] >> (word % 64u)) & UINT64_C(1)) != 0u;
}

static int cmp_u32(const void *a, const void *b) {
    uint32_t x = *(const uint32_t *)a;
    uint32_t y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}

static bool valid_c_ident(const char *name) {
    if (!name || !name[0]) return false;
    unsigned char c0 = (unsigned char)name[0];
    if (!((c0 >= 'A' && c0 <= 'Z') || (c0 >= 'a' && c0 <= 'z') || c0 == '_')) {
        return false;
    }
    for (const unsigned char *p = (const unsigned char *)name + 1; *p; ++p) {
        unsigned char c = *p;
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '_')) {
            return false;
        }
    }
    return true;
}

static bool str_starts_with(const char *s, const char *prefix) {
    return strncmp(s, prefix, strlen(prefix)) == 0;
}

static bool reserved_extern_symbol(const char *name) {
    static const char *const exact[] = {
        "main", "setjmp", "longjmp", "_setjmp", "_longjmp",
        "stag_input", "stag_output", "stag_write_file",
        "__stag_live_host_slot"
    };
    static const char *const prefixes[] = {
        "stag_rt_", "stag_str_", "stag_orc_", "stag2_",
        "stag_vm_", "stag_interop_", "stag_live_", "stag_bg_jit_",
        "stag_host_", "native_embed_"
    };
    for (size_t i = 0; i < sizeof exact / sizeof *exact; ++i) {
        if (strcmp(name, exact[i]) == 0) return true;
    }
    for (size_t i = 0; i < sizeof prefixes / sizeof *prefixes; ++i) {
        if (str_starts_with(name, prefixes[i])) return true;
    }
    return false;
}

static bool valid_extern_name_and_sig(const char *name, uint8_t num_params,
                                      uint8_t ret_abi, bool noalloc,
                                      const uint8_t *param_abis,
                                      bool allow_live_host_slot) {
    if (!valid_c_ident(name)) return false;
    if (allow_live_host_slot && strcmp(name, "__stag_live_host_slot") == 0) {
        return !noalloc &&
               num_params == 2u &&
               param_abis != NULL &&
               param_abis[0] == ABI_PLAIN_I64 &&
               param_abis[1] == ABI_PLAIN_I64 &&
               ret_abi == ABI_PLAIN_PTR_GC;
    }
    if (strcmp(name, "malloc") == 0) {
        return num_params == 1u &&
               param_abis[0] == ABI_PLAIN_I64 &&
               ret_abi == ABI_PLAIN_PTR_RAW;
    }
    if (strcmp(name, "free") == 0) {
        return num_params == 1u &&
               param_abis[0] == ABI_PLAIN_PTR_RAW &&
               ret_abi == ABI_NONE;
    }
    return !reserved_extern_symbol(name);
}

/* Load-time ABI support predicate matching stag_vm_abi_call exactly:
   up to VM_MAX_EXTERN_GPRS (8) integer/pointer/bool parameters and up to
   VM_MAX_EXTERN_FPRS (8) float/double parameters in any interleaving. */
static bool vm_extern_sig_supported(uint8_t num_params, uint8_t ret_abi,
                                    const uint8_t *param_abis) {
    if (ret_abi > ABI_BOOL) return false;
    uint8_t n_gpr = 0, n_fpr = 0;
    for (uint8_t i = 0; i < num_params; ++i) {
        uint8_t a = param_abis[i];
        if (a == ABI_NONE || a > ABI_BOOL) return false;
        if (a == ABI_PLAIN_F32 || a == ABI_PLAIN_F64) {
            n_fpr++;
        } else {
            n_gpr++;
        }
    }
    return n_gpr <= VM_MAX_EXTERN_GPRS && n_fpr <= VM_MAX_EXTERN_FPRS;
}

static bool valid_cast_widths(uint8_t cast_kind, uint8_t src_w, uint8_t dst_w) {
    switch (cast_kind) {
    case CAST_TRUNC:
        return valid_int_width(src_w) && valid_int_width(dst_w) && src_w > dst_w;
    case CAST_ZEXT:
    case CAST_SEXT:
        return valid_int_width(src_w) && valid_int_width(dst_w) && src_w < dst_w;
    case CAST_FPTOSI:
    case CAST_FPTOUI:
        return valid_fp_width(src_w) && valid_int_width(dst_w);
    case CAST_SITOFP:
    case CAST_UITOFP:
        return valid_int_width(src_w) && valid_fp_width(dst_w);
    case CAST_FPEXT:
        return src_w == 4u && dst_w == 8u;
    case CAST_FPTRUNC:
        return src_w == 8u && dst_w == 4u;
    case CAST_BITCAST:
        return valid_int_width(src_w) && src_w == dst_w;
    case CAST_PTR_TO_INT:
    case CAST_INT_TO_PTR:
    case CAST_ADDR_SPACE_CAST:
        return src_w == 8u && dst_w == 8u;
    default:
        return false;
    }
}

static bool is_terminator_op(uint8_t op) {
    switch (op) {
    case OP_JMP:
    case OP_BR:
    case OP_SWITCH:
    case OP_RET:
    case OP_TAIL_CALL_DIRECT:
    case OP_TAIL_CALL_INDIRECT:
    case OP_RAISE:
    case OP_UNREACHABLE:
        return true;
    default:
        return false;
    }
}

static stag_vm_status_t validate_module(const stag_vm_module_t *mod, char **err_out) {
    if (mod->num_fns == 0) {
        set_err(err_out, "module has no functions");
        return STAG_VM_ERR_FORMAT;
    }
    if (mod->entry_fn >= mod->num_fns) {
        set_err(err_out, "entry function index %" PRIu32 " out of bounds", mod->entry_fn);
        return STAG_VM_ERR_FORMAT;
    }
    const vm_func_t *entry = &mod->fns[mod->entry_fn];
    if (entry->num_params != 0) {
        set_err(err_out, "entry function must take 0 parameters");
        return STAG_VM_ERR_FORMAT;
    }
    if (entry->uses_caller_region != 0) {
        set_err(err_out, "entry function must not use caller region");
        return STAG_VM_ERR_FORMAT;
    }
    if (mod->entry_ret_kind == 0 && entry->ret_ty != TY_VOID) {
        set_err(err_out, "entry return kind mismatch (expected void)");
        return STAG_VM_ERR_FORMAT;
    }
    if (mod->entry_ret_kind == 1 && entry->ret_ty != TY_I32) {
        set_err(err_out, "entry return kind mismatch (expected i32)");
        return STAG_VM_ERR_FORMAT;
    }

    for (uint32_t i = 0; i < mod->num_statics; ++i) {
        if (mod->statics[i].kind == 1u) {
            uint32_t fn_idx = mod->statics[i].len_or_fn;
            if (fn_idx >= mod->num_fns) {
                set_err(err_out, "static closure %" PRIu32 " references invalid function %" PRIu32, i, fn_idx);
                return STAG_VM_ERR_FORMAT;
            }
            const vm_func_t *cf = &mod->fns[fn_idx];
            if (cf->num_params < 1u || cf->param_tys[0] != TY_PTR_GC) {
                set_err(err_out, "static closure %" PRIu32 " target function missing GC env param", i);
                return STAG_VM_ERR_FORMAT;
            }
        }
    }

    for (uint32_t fi = 0; fi < mod->num_fns; ++fi) {
        const vm_func_t *fn = &mod->fns[fi];
        if (fn->code_len == 0) {
            set_err(err_out, "function %" PRIu32 " has empty code", fi);
            return STAG_VM_ERR_FORMAT;
        }
        if (!is_terminator_op(fn->code[fn->code_len - 1u].op)) {
            set_err(err_out, "function %" PRIu32 " does not end with a terminator", fi);
            return STAG_VM_ERR_FORMAT;
        }

        for (uint32_t si = 0; si < fn->num_switches; ++si) {
            const vm_switch_t *sw = &fn->switches[si];
            if (sw->default_pc >= fn->code_len ||
                fn->code[sw->default_pc].op == OP_EXN_SETJMP) {
                set_err(err_out, "fn %" PRIu32 " switch %" PRIu32 " invalid default_pc", fi, si);
                return STAG_VM_ERR_FORMAT;
            }
            for (uint32_t ci = 0; ci < sw->num_cases; ++ci) {
                uint32_t tpc = sw->cases[ci].target_pc;
                if (tpc >= fn->code_len || fn->code[tpc].op == OP_EXN_SETJMP) {
                    set_err(err_out, "fn %" PRIu32 " switch %" PRIu32 " invalid case target", fi, si);
                    return STAG_VM_ERR_FORMAT;
                }
            }
        }

        for (uint32_t pc = 0; pc < fn->code_len; ++pc) {
            const vm_instr_t *ins = &fn->code[pc];
            uint32_t nregs = fn->num_regs;
            switch (ins->op) {
            case OP_MOV:
                if (ins->dst >= nregs || ins->a >= nregs) goto bad_ins;
                break;
            case OP_CONST32:
                if (!valid_int_width(ins->sub) || ins->dst >= nregs) goto bad_ins;
                break;
            case OP_CONST64:
                if (ins->dst >= nregs || ins->a >= fn->num_consts) goto bad_ins;
                break;
            case OP_STATIC_ADDR:
                if (ins->dst >= nregs || ins->a >= mod->num_statics) goto bad_ins;
                break;
            case OP_FN_ADDR:
                if (ins->dst >= nregs || ins->a >= mod->num_fns) goto bad_ins;
                break;
            case OP_GLOBAL_ADDR:
                if (ins->dst >= nregs || ins->a >= mod->num_globals) goto bad_ins;
                break;
            case OP_EXN_TAG:
                if (ins->dst >= nregs || ins->a >= mod->num_exns) goto bad_ins;
                break;
            case OP_STACK_SLOT_ADDR:
                if (ins->dst >= nregs || ins->a >= fn->num_stack_slots) goto bad_ins;
                break;
            case OP_EXN_SLOT_ADDR:
                if (ins->dst >= nregs || ins->a >= fn->num_exn_slots) goto bad_ins;
                break;
            case OP_BINOP:
                if (ins->sub > BIN_ASHR || !valid_int_width(ins->aux) ||
                    ins->dst >= nregs || ins->a >= nregs || ins->b >= nregs)
                    goto bad_ins;
                break;
            case OP_FBINOP:
                if (ins->sub > FBIN_DIV || !valid_fp_width(ins->aux) ||
                    ins->dst >= nregs || ins->a >= nregs || ins->b >= nregs)
                    goto bad_ins;
                break;
            case OP_ICMP:
                if (ins->sub > ICMP_UGE || !valid_int_width(ins->aux) ||
                    ins->dst >= nregs || ins->a >= nregs || ins->b >= nregs)
                    goto bad_ins;
                break;
            case OP_FCMP:
                if (ins->sub > FCMP_ORD || !valid_fp_width(ins->aux) ||
                    ins->dst >= nregs || ins->a >= nregs || ins->b >= nregs)
                    goto bad_ins;
                break;
            case OP_UNARY:
                if (ins->sub == UNARY_NEG || ins->sub == UNARY_NOT) {
                    if (!valid_int_width(ins->aux)) goto bad_ins;
                } else if (ins->sub == UNARY_FNEG) {
                    if (!valid_fp_width(ins->aux)) goto bad_ins;
                } else {
                    goto bad_ins;
                }
                if (ins->dst >= nregs || ins->a >= nregs) goto bad_ins;
                break;
            case OP_CAST: {
                uint8_t src_w = (uint8_t)(ins->aux >> 8);
                uint8_t dst_w = (uint8_t)(ins->aux & 0xffu);
                if (!valid_cast_widths(ins->sub, src_w, dst_w) ||
                    ins->dst >= nregs || ins->a >= nregs)
                    goto bad_ins;
                break;
            }
            case OP_PTR_ADD:
                if (ins->dst >= nregs || ins->a >= nregs || ins->b >= nregs) goto bad_ins;
                break;
            case OP_LOAD:
                if (!valid_int_width(ins->sub) || ins->aux > 1u ||
                    ins->dst >= nregs || ins->a >= nregs)
                    goto bad_ins;
                if (ins->aux == 1u && ins->b >= fn->num_consts) goto bad_ins;
                break;
            case OP_STORE:
                if (!valid_int_width(ins->sub) || ins->aux > 1u ||
                    ins->dst >= nregs || ins->a >= nregs)
                    goto bad_ins;
                if (ins->aux == 1u && ins->b >= fn->num_consts) goto bad_ins;
                break;
            case OP_MEMCPY:
                if (ins->dst >= nregs || ins->a >= nregs || ins->b >= nregs) goto bad_ins;
                break;
            case OP_MEMZERO:
                if (ins->a >= nregs || ins->b >= nregs) goto bad_ins;
                break;
            case OP_GC_ALLOC:
                if (ins->dst >= nregs || ins->a >= nregs) goto bad_ins;
                break;
            case OP_GC_ALLOC_FIXED:
                if (ins->dst >= nregs || ins->a >= mod->num_type_descs) goto bad_ins;
                break;
            case OP_GC_ALLOC_ARRAY:
                if (ins->dst >= nregs || ins->a >= mod->num_array_descs || ins->b >= nregs)
                    goto bad_ins;
                break;
            case OP_REGION_ENTER:
            case OP_REGION_CURRENT:
            case OP_TAKE_PENDING_EXN:
                if (ins->dst >= nregs) goto bad_ins;
                break;
            case OP_REGION_EXIT:
            case OP_CHECKPOINT:
            case OP_OPAQUE:
            case OP_RAISE:
                if (ins->a >= nregs) goto bad_ins;
                break;
            case OP_REGION_SET:
                if (ins->dst >= nregs || ins->a >= nregs) goto bad_ins;
                break;
            case OP_REGION_ALLOC:
                if (ins->dst >= nregs || ins->a >= nregs || ins->b >= nregs) goto bad_ins;
                break;
            case OP_REGION_ALLOC_FIXED:
                if (ins->dst >= nregs || ins->a >= nregs || ins->b >= mod->num_type_descs)
                    goto bad_ins;
                break;
            case OP_REGION_ALLOC_ARRAY:
                if (ins->dst >= nregs || ins->b >= mod->num_array_descs ||
                    ins->a > fn->arg_pool_len || fn->arg_pool_len - ins->a < 2u)
                    goto bad_ins;
                break;
            case OP_DIRECT_CALL: {
                if (ins->sub > 1u || ins->a >= mod->num_fns) goto bad_ins;
                const vm_func_t *callee = &mod->fns[ins->a];
                uint8_t expect_ret = callee->ret_ty != TY_VOID ? 1u : 0u;
                if (ins->sub != expect_ret || ins->aux != callee->num_params) goto bad_ins;
                if (ins->sub == 1u && ins->dst >= nregs) goto bad_ins;
                if (ins->b > fn->arg_pool_len || fn->arg_pool_len - ins->b < ins->aux)
                    goto bad_ins;
                if (ins->aux > 0u &&
                    memcmp(&fn->arg_ty_pool[ins->b], callee->param_tys, ins->aux) != 0)
                    goto bad_ins;
                break;
            }
            case OP_INDIRECT_CALL: {
                if ((ins->sub & (uint8_t)~(VM_INDIRECT_HAS_DST_BIT | VM_INDIRECT_RET_TY_MASK)) != 0u)
                    goto bad_ins;
                bool has_dst = (ins->sub & VM_INDIRECT_HAS_DST_BIT) != 0u;
                uint8_t ret_ty = (uint8_t)(ins->sub & VM_INDIRECT_RET_TY_MASK);
                if (ret_ty > TY_PTR_GC || ins->a >= nregs) goto bad_ins;
                if (has_dst) {
                    if (ret_ty == TY_VOID || ins->dst >= nregs) goto bad_ins;
                } else {
                    if (ins->dst != 0u) goto bad_ins;
                }
                if (ins->b > fn->arg_pool_len || fn->arg_pool_len - ins->b < ins->aux)
                    goto bad_ins;
                break;
            }
            case OP_RUNTIME_CALL: {
                uint8_t has_dst = (uint8_t)(ins->aux >> 8);
                uint8_t argc = (uint8_t)(ins->aux & 0xffu);
                if (ins->sub >= RT_COUNT || has_dst > 1u) goto bad_ins;
                if (argc != vm_rt_expected_argc(ins->sub) ||
                    has_dst != vm_rt_expected_has_ret(ins->sub))
                    goto bad_ins;
                if (has_dst == 1u && ins->dst >= nregs) goto bad_ins;
                if (ins->a > fn->arg_pool_len || fn->arg_pool_len - ins->a < argc)
                    goto bad_ins;
                break;
            }
            case OP_EXTERN_C_CALL: {
                if (ins->sub > 1u || ins->a >= mod->num_externs) goto bad_ins;
                const vm_extern_t *ex = &mod->externs[ins->a];
                uint8_t expect_ret = ex->ret_abi != ABI_NONE ? 1u : 0u;
                if (ins->sub != expect_ret || ins->aux != ex->num_params) goto bad_ins;
                if (ins->sub == 1u && ins->dst >= nregs) goto bad_ins;
                if (ins->b > fn->arg_pool_len || fn->arg_pool_len - ins->b < ins->aux)
                    goto bad_ins;
                break;
            }
            case OP_EXN_PUSH:
                if (ins->a >= fn->num_exn_slots) goto bad_ins;
                if (pc + 1u >= fn->code_len ||
                    fn->code[pc + 1u].op != OP_EXN_SETJMP ||
                    fn->code[pc + 1u].a != ins->a)
                    goto bad_ins;
                break;
            case OP_EXN_POP:
                if (ins->a >= fn->num_exn_slots) goto bad_ins;
                break;
            case OP_EXN_SETJMP:
                if (ins->dst >= nregs || ins->a >= fn->num_exn_slots) goto bad_ins;
                if (pc == 0u ||
                    fn->code[pc - 1u].op != OP_EXN_PUSH ||
                    fn->code[pc - 1u].a != ins->a)
                    goto bad_ins;
                break;
            case OP_JMP:
                if (ins->a >= fn->code_len || fn->code[ins->a].op == OP_EXN_SETJMP)
                    goto bad_ins;
                break;
            case OP_BR:
                if (ins->dst >= nregs ||
                    ins->a >= fn->code_len || fn->code[ins->a].op == OP_EXN_SETJMP ||
                    ins->b >= fn->code_len || fn->code[ins->b].op == OP_EXN_SETJMP)
                    goto bad_ins;
                break;
            case OP_SWITCH:
                if (ins->a >= nregs || ins->b >= fn->num_switches) goto bad_ins;
                break;
            case OP_RET: {
                uint8_t expect_ret = fn->ret_ty != TY_VOID ? 1u : 0u;
                if (ins->sub != expect_ret) goto bad_ins;
                if (ins->sub == 1u && ins->a >= nregs) goto bad_ins;
                break;
            }
            case OP_TAIL_CALL_DIRECT: {
                if (ins->a >= mod->num_fns) goto bad_ins;
                const vm_func_t *callee = &mod->fns[ins->a];
                if (ins->aux != callee->num_params || callee->ret_ty != fn->ret_ty) goto bad_ins;
                if (ins->b > fn->arg_pool_len || fn->arg_pool_len - ins->b < ins->aux)
                    goto bad_ins;
                if (ins->aux > 0u &&
                    memcmp(&fn->arg_ty_pool[ins->b], callee->param_tys, ins->aux) != 0)
                    goto bad_ins;
                break;
            }
            case OP_TAIL_CALL_INDIRECT:
                if (ins->a >= nregs) goto bad_ins;
                if (ins->b > fn->arg_pool_len || fn->arg_pool_len - ins->b < ins->aux)
                    goto bad_ins;
                break;
            case OP_UNREACHABLE:
                break;
            default:
                goto bad_ins;
            }
            continue;
        bad_ins:
            set_err(err_out, "invalid instruction in fn %" PRIu32 " at pc %" PRIu32 " (op=%" PRIu8 ")",
                    fi, pc, ins->op);
            return STAG_VM_ERR_FORMAT;
        }
    }

    return STAG_VM_OK;
}

/* ============================================================================
 * Module loading & destruction
 * ============================================================================ */

static void free_module_contents(stag_vm_module_t *mod) {
    if (!mod) return;
    if (mod->type_descs) {
        for (uint32_t i = 0; i < mod->num_type_descs; ++i) free(mod->type_descs[i]);
        free(mod->type_descs);
    }
    if (mod->array_descs) {
        for (uint32_t i = 0; i < mod->num_array_descs; ++i) free(mod->array_descs[i]);
        free(mod->array_descs);
    }
    if (mod->statics) {
        for (uint32_t i = 0; i < mod->num_statics; ++i) {
            free(mod->statics[i].bytes);
            free(mod->statics[i].raw_alloc);
        }
        free(mod->statics);
    }
    free(mod->static_ptrs);
    if (mod->globals) {
        for (uint32_t i = 0; i < mod->num_globals; ++i) {
            free(mod->globals[i].ptr_words);
            if (!mod->globals[i].external_mem) free(mod->globals[i].mem);
        }
        free(mod->globals);
    }
    if (mod->exn_names) {
        for (uint32_t i = 0; i < mod->num_exns; ++i) free(mod->exn_names[i]);
        free(mod->exn_names);
    }
    free(mod->exn_tags);
    if (mod->externs) {
        for (uint32_t i = 0; i < mod->num_externs; ++i) {
            free(mod->externs[i].name);
            free(mod->externs[i].param_abis);
        }
        free(mod->externs);
    }
    if (mod->overrides) {
        for (size_t i = 0; i < mod->num_overrides; ++i) free(mod->overrides[i].name);
        free(mod->overrides);
    }
    if (mod->fns) {
        for (uint32_t i = 0; i < mod->num_fns; ++i) {
            vm_func_t *fn = &mod->fns[i];
            free(fn->param_tys);
            free(fn->reg_to_shadow);
            free(fn->stack_slots);
            free(fn->consts);
            free(fn->arg_pool);
            free(fn->arg_ty_pool);
            if (fn->switches) {
                for (uint32_t j = 0; j < fn->num_switches; ++j) free(fn->switches[j].cases);
                free(fn->switches);
            }
            free(fn->code);
        }
        free(mod->fns);
    }
    free(mod->fn_entries);
    free(mod->fn_code_ptrs);
    free(mod->is_native);
    free(mod->tier_targets);
    free(mod->tier_calls);
    free(mod->custom_ptrs.slots);
    free(mod->retired_ptrs.slots);
    free(mod);
}

static stag_vm_status_t vm_load_impl(const uint8_t *bytes, size_t len,
                                     bool allow_live_host_slot,
                                     stag_vm_module_t **out, char **err_out) {
    if (err_out) *err_out = NULL;
    if (!out || (len > 0 && !bytes)) {
        set_err(err_out, "invalid argument");
        return STAG_VM_ERR_INVALID_ARG;
    }
    *out = NULL;

    vm_reader_t r = {bytes, len, 0};
    uint8_t magic[VM_MAGIC_LEN];
    if (!rd_bytes(&r, magic, VM_MAGIC_LEN) || memcmp(magic, VM_MAGIC, VM_MAGIC_LEN) != 0) {
        set_err(err_out, "invalid bytecode magic");
        return STAG_VM_ERR_FORMAT;
    }

    uint32_t version = 0, entry_fn = 0, num_type_descs = 0;
    uint8_t entry_ret_kind = 0, flags = 0;
    uint16_t reserved = 0;
    if (!rd_u32(&r, &version) || !rd_u32(&r, &entry_fn) ||
        !rd_u8(&r, &entry_ret_kind) || !rd_u8(&r, &flags) ||
        !rd_u16(&r, &reserved) || !rd_u32(&r, &num_type_descs)) {
        set_err(err_out, "truncated bytecode header");
        return STAG_VM_ERR_FORMAT;
    }
    if (version != VM_VERSION) {
        set_err(err_out, "unsupported bytecode version %" PRIu32, version);
        return STAG_VM_ERR_FORMAT;
    }
    if (entry_ret_kind > 1u || flags != 0u || reserved != 0u) {
        set_err(err_out, "invalid header fields");
        return STAG_VM_ERR_FORMAT;
    }

    stag_vm_module_t *mod = calloc(1, sizeof *mod);
    if (!mod) {
        set_err(err_out, "out of memory");
        return STAG_VM_ERR_OOM;
    }
    mod->entry_fn = entry_fn;
    mod->entry_ret_kind = entry_ret_kind;

    stag_vm_status_t status = STAG_VM_ERR_FORMAT;
    uint32_t *extern_seen = NULL;

    /* Section 1: Fixed / shadow type descriptors (min 20 bytes each) */
    if (num_type_descs > rd_rem(&r) / 20u) {
        set_err(err_out, "truncated type descriptor section");
        goto fail;
    }
    mod->num_type_descs = num_type_descs;
    if (num_type_descs > 0) {
        mod->type_descs = calloc(num_type_descs, sizeof *mod->type_descs);
        if (!mod->type_descs) { status = STAG_VM_ERR_OOM; goto fail_oom; }
    }
    for (uint32_t i = 0; i < num_type_descs; ++i) {
        uint64_t size_words = 0, ptrdata_words = 0;
        uint32_t n_words = 0;
        if (!rd_u64(&r, &size_words) || !rd_u64(&r, &ptrdata_words) || !rd_u32(&r, &n_words)) {
            set_err(err_out, "truncated type descriptor %" PRIu32, i);
            goto fail;
        }
        if (size_words > VM_MAX_TYPE_DESC_WORDS) {
            set_err(err_out, "type descriptor %" PRIu32 " size overflow", i);
            goto fail;
        }
        if (n_words > rd_rem(&r) / 8u) {
            set_err(err_out, "truncated type descriptor bitmap %" PRIu32, i);
            goto fail;
        }
        size_t alloc_words = n_words ? n_words : 1u;
        size_t alloc_bytes = 0;
        if (!checked_mul_size(alloc_words, sizeof(uint64_t), &alloc_bytes) ||
            !checked_add_size(sizeof(stag_type_desc_t), alloc_bytes, &alloc_bytes)) {
            set_err(err_out, "type descriptor allocation overflow");
            goto fail;
        }
        stag_type_desc_t *d = calloc(1, alloc_bytes);
        if (!d) { status = STAG_VM_ERR_OOM; goto fail_oom; }
        d->size_words = size_words;
        d->ptrdata_words = ptrdata_words;
        for (uint32_t w = 0; w < n_words; ++w) {
            if (!rd_u64(&r, &d->bitmap[w])) {
                free(d);
                set_err(err_out, "truncated type descriptor bitmap word");
                goto fail;
            }
        }
        if (!valid_bitmap_words(size_words, ptrdata_words, n_words, d->bitmap)) {
            free(d);
            set_err(err_out, "invalid type descriptor bitmap %" PRIu32, i);
            goto fail;
        }
        mod->type_descs[i] = d;
    }

    /* Section 2: Array descriptors (min 28 bytes each) */
    uint32_t num_array_descs = 0;
    if (!rd_u32(&r, &num_array_descs) || num_array_descs > rd_rem(&r) / 28u) {
        set_err(err_out, "truncated array descriptor section");
        goto fail;
    }
    mod->num_array_descs = num_array_descs;
    if (num_array_descs > 0) {
        mod->array_descs = calloc(num_array_descs, sizeof *mod->array_descs);
        if (!mod->array_descs) { status = STAG_VM_ERR_OOM; goto fail_oom; }
    }
    for (uint32_t i = 0; i < num_array_descs; ++i) {
        uint64_t elem_size = 0, elem_words = 0, ptrdata_words = 0;
        uint32_t n_words = 0;
        if (!rd_u64(&r, &elem_size) || !rd_u64(&r, &elem_words) ||
            !rd_u64(&r, &ptrdata_words) || !rd_u32(&r, &n_words)) {
            set_err(err_out, "truncated array descriptor %" PRIu32, i);
            goto fail;
        }
        if (elem_size == 0 || elem_size > (uint64_t)PTRDIFF_MAX ||
            elem_words != stag_words_for_bytes(elem_size) ||
            (ptrdata_words > 0 && (elem_size % 8u) != 0)) {
            set_err(err_out, "invalid array descriptor %" PRIu32, i);
            goto fail;
        }
        if (n_words > rd_rem(&r) / 8u) {
            set_err(err_out, "truncated array descriptor bitmap %" PRIu32, i);
            goto fail;
        }
        size_t alloc_words = n_words ? n_words : 1u;
        size_t alloc_bytes = 0;
        if (!checked_mul_size(alloc_words, sizeof(uint64_t), &alloc_bytes) ||
            !checked_add_size(sizeof(stag_array_desc_t), alloc_bytes, &alloc_bytes)) {
            set_err(err_out, "array descriptor allocation overflow");
            goto fail;
        }
        stag_array_desc_t *d = calloc(1, alloc_bytes);
        if (!d) { status = STAG_VM_ERR_OOM; goto fail_oom; }
        d->elem_size = elem_size;
        d->elem_words = elem_words;
        d->ptrdata_words = ptrdata_words;
        for (uint32_t w = 0; w < n_words; ++w) {
            if (!rd_u64(&r, &d->bitmap[w])) {
                free(d);
                set_err(err_out, "truncated array descriptor bitmap word");
                goto fail;
            }
        }
        if (!valid_bitmap_words(elem_words, ptrdata_words, n_words, d->bitmap)) {
            free(d);
            set_err(err_out, "invalid array descriptor bitmap %" PRIu32, i);
            goto fail;
        }
        mod->array_descs[i] = d;
    }

    /* Section 3: Static blocks (min 5 bytes each) */
    uint32_t num_statics = 0;
    if (!rd_u32(&r, &num_statics) || num_statics > rd_rem(&r) / 5u) {
        set_err(err_out, "truncated statics section");
        goto fail;
    }
    mod->num_statics = num_statics;
    if (num_statics > 0) {
        mod->statics = calloc(num_statics, sizeof *mod->statics);
        if (!mod->statics) { status = STAG_VM_ERR_OOM; goto fail_oom; }
    }
    for (uint32_t i = 0; i < num_statics; ++i) {
        uint8_t kind = 0;
        uint32_t val = 0;
        if (!rd_u8(&r, &kind) || !rd_u32(&r, &val)) {
            set_err(err_out, "truncated static entry %" PRIu32, i);
            goto fail;
        }
        mod->statics[i].kind = kind;
        mod->statics[i].len_or_fn = val;
        if (kind == 0u) {
            if (val > rd_rem(&r) || (uint64_t)val > STAG_MAX_PAYLOAD) {
                set_err(err_out, "truncated or oversized static bytes %" PRIu32, i);
                goto fail;
            }
            if (val > 0) {
                mod->statics[i].bytes = malloc(val);
                if (!mod->statics[i].bytes) { status = STAG_VM_ERR_OOM; goto fail_oom; }
                if (!rd_bytes(&r, mod->statics[i].bytes, val)) {
                    set_err(err_out, "truncated static bytes %" PRIu32, i);
                    goto fail;
                }
            }
        } else if (kind == 1u) {
            /* fn_idx validated after Section 7 */
        } else {
            set_err(err_out, "unknown static kind %" PRIu8, kind);
            goto fail;
        }
    }

    /* Section 4: Globals (min 8 bytes each) */
    uint32_t num_globals = 0;
    if (!rd_u32(&r, &num_globals) || num_globals > rd_rem(&r) / 8u) {
        set_err(err_out, "truncated globals section");
        goto fail;
    }
    mod->num_globals = num_globals;
    if (num_globals > 0) {
        mod->globals = calloc(num_globals, sizeof *mod->globals);
        if (!mod->globals) { status = STAG_VM_ERR_OOM; goto fail_oom; }
    }
    for (uint32_t i = 0; i < num_globals; ++i) {
        uint32_t gsize = 0, nptrs = 0;
        if (!rd_u32(&r, &gsize) || !rd_u32(&r, &nptrs)) {
            set_err(err_out, "truncated global %" PRIu32, i);
            goto fail;
        }
        if (gsize == 0 || nptrs > rd_rem(&r) / 4u) {
            set_err(err_out, "invalid global %" PRIu32, i);
            goto fail;
        }
        mod->globals[i].size = gsize;
        mod->globals[i].num_ptrs = nptrs;
        if (nptrs > 0) {
            mod->globals[i].ptr_words = calloc(nptrs, sizeof(uint32_t));
            if (!mod->globals[i].ptr_words) { status = STAG_VM_ERR_OOM; goto fail_oom; }
            uint32_t max_word = gsize / 8u;
            for (uint32_t j = 0; j < nptrs; ++j) {
                uint32_t w = 0;
                if (!rd_u32(&r, &w) || w >= max_word) {
                    set_err(err_out, "global %" PRIu32 " pointer word out of bounds", i);
                    goto fail;
                }
                mod->globals[i].ptr_words[j] = w;
            }
        }
    }

    /* Section 5: User exceptions (min 4 bytes each) */
    uint32_t num_exns = 0;
    if (!rd_u32(&r, &num_exns) || num_exns > rd_rem(&r) / 4u) {
        set_err(err_out, "truncated exceptions section");
        goto fail;
    }
    mod->num_exns = num_exns;
    if (num_exns > 0) {
        mod->exn_names = calloc(num_exns, sizeof *mod->exn_names);
        mod->exn_tags = calloc(num_exns, sizeof *mod->exn_tags);
        if (!mod->exn_names || !mod->exn_tags) { status = STAG_VM_ERR_OOM; goto fail_oom; }
    }
    for (uint32_t i = 0; i < num_exns; ++i) {
        uint32_t nlen = 0;
        if (!rd_u32(&r, &nlen) || nlen > rd_rem(&r)) {
            set_err(err_out, "truncated exception name %" PRIu32, i);
            goto fail;
        }
        char *s = malloc((size_t)nlen + 1u);
        if (!s) { status = STAG_VM_ERR_OOM; goto fail_oom; }
        if (!rd_bytes(&r, s, nlen)) {
            free(s);
            set_err(err_out, "truncated exception name bytes");
            goto fail;
        }
        if (nlen > 0 && memchr(s, 0, nlen) != NULL) {
            free(s);
            set_err(err_out, "embedded NUL in exception name");
            goto fail;
        }
        s[nlen] = '\0';
        mod->exn_names[i] = s;
    }

    /* Section 6: External C signatures (min 8 bytes each: nlen + name>=1 + np + ret_abi + flags) */
    uint32_t num_externs = 0;
    if (!rd_u32(&r, &num_externs) || num_externs > rd_rem(&r) / 8u) {
        set_err(err_out, "truncated externs section");
        goto fail;
    }
    mod->num_externs = num_externs;
    size_t extern_seen_cap = 0;
    if (num_externs > 0) {
        mod->externs = calloc(num_externs, sizeof *mod->externs);
        if (!mod->externs) { status = STAG_VM_ERR_OOM; goto fail_oom; }
        extern_seen_cap = 16u;
        while (extern_seen_cap < (size_t)num_externs * 2u) {
            if (extern_seen_cap > SIZE_MAX / 2u) {
                status = STAG_VM_ERR_OOM;
                goto fail_oom;
            }
            extern_seen_cap <<= 1u;
        }
        extern_seen = calloc(extern_seen_cap, sizeof *extern_seen);
        if (!extern_seen) { status = STAG_VM_ERR_OOM; goto fail_oom; }
    }
    for (uint32_t i = 0; i < num_externs; ++i) {
        uint32_t nlen = 0;
        if (!rd_u32(&r, &nlen) || nlen == 0 || nlen > rd_rem(&r)) {
            set_err(err_out, "invalid extern name %" PRIu32, i);
            goto fail;
        }
        char *s = malloc((size_t)nlen + 1u);
        if (!s) { status = STAG_VM_ERR_OOM; goto fail_oom; }
        if (!rd_bytes(&r, s, nlen)) {
            free(s);
            goto fail;
        }
        if (memchr(s, 0, nlen) != NULL) {
            free(s);
            set_err(err_out, "embedded NUL in extern name");
            goto fail;
        }
        s[nlen] = '\0';
        uint64_t h = 14695981039346656037ULL;
        for (uint32_t k = 0; k < nlen; ++k) {
            h ^= (uint8_t)s[k];
            h *= 1099511628211ULL;
        }
        size_t mask = extern_seen_cap - 1u;
        size_t slot = (size_t)h & mask;
        while (extern_seen[slot] != 0u) {
            uint32_t prev = extern_seen[slot] - 1u;
            if (strcmp(mod->externs[prev].name, s) == 0) {
                free(s);
                set_err(err_out, "duplicate extern symbol '%s'", mod->externs[prev].name);
                goto fail;
            }
            slot = (slot + 1u) & mask;
        }
        extern_seen[slot] = i + 1u;
        mod->externs[i].name = s;

        uint8_t np = 0, ret_abi = 0, flags = 0;
        if (!rd_u8(&r, &np) || !rd_u8(&r, &ret_abi) || !rd_u8(&r, &flags)) {
            set_err(err_out, "truncated extern signature %" PRIu32, i);
            goto fail;
        }
        if (ret_abi > ABI_BOOL || (flags & ~VM_EXTERN_NOALLOC) != 0u || np > rd_rem(&r)) {
            set_err(err_out, "invalid extern signature %" PRIu32, i);
            goto fail;
        }
        mod->externs[i].num_params = np;
        mod->externs[i].ret_abi = ret_abi;
        mod->externs[i].noalloc = (flags & VM_EXTERN_NOALLOC) != 0u;
        if (np > 0) {
            mod->externs[i].param_abis = malloc(np);
            if (!mod->externs[i].param_abis) { status = STAG_VM_ERR_OOM; goto fail_oom; }
            if (!rd_bytes(&r, mod->externs[i].param_abis, np)) goto fail;
            for (uint8_t j = 0; j < np; ++j) {
                uint8_t a = mod->externs[i].param_abis[j];
                if (a == ABI_NONE || a > ABI_BOOL) {
                    set_err(err_out, "invalid extern param ABI %" PRIu8, a);
                    goto fail;
                }
            }
        }
        if (!valid_extern_name_and_sig(s, np, ret_abi, mod->externs[i].noalloc,
                                       mod->externs[i].param_abis,
                                       allow_live_host_slot)) {
            set_err(err_out, "invalid or forbidden extern symbol '%s'", s);
            goto fail;
        }
        if (!vm_extern_sig_supported(np, ret_abi, mod->externs[i].param_abis)) {
            set_err(err_out, "unsupported extern C ABI signature for '%s'", s);
            goto fail;
        }
    }
    free(extern_seen);
    extern_seen = NULL;

    /* Section 7: Functions (min 40 bytes header + at least 16 bytes code) */
    uint32_t num_fns = 0;
    if (!rd_u32(&r, &num_fns) || num_fns == 0 || num_fns > rd_rem(&r) / 40u) {
        set_err(err_out, "invalid or truncated functions section");
        goto fail;
    }
    mod->num_fns = num_fns;
    mod->fns = calloc(num_fns, sizeof *mod->fns);
    mod->fn_entries = calloc(num_fns, sizeof *mod->fn_entries);
    mod->fn_code_ptrs = calloc(num_fns, sizeof *mod->fn_code_ptrs);
    mod->is_native = calloc(num_fns, sizeof *mod->is_native);
    if (!mod->fns || !mod->fn_entries || !mod->fn_code_ptrs || !mod->is_native) {
        status = STAG_VM_ERR_OOM;
        goto fail_oom;
    }

    for (uint32_t fi = 0; fi < num_fns; ++fi) {
        vm_func_t *fn = &mod->fns[fi];
        mod->fn_entries[fi].magic = VM_FN_MAGIC;
        mod->fn_entries[fi].mod = mod;
        mod->fn_entries[fi].fn_idx = fi;
        mod->fn_entries[fi].reserved = 0;
        mod->fn_code_ptrs[fi] = &mod->fn_entries[fi];
        mod->is_native[fi] = false;

        if (!rd_u32(&r, &fn->num_regs) || !rd_u16(&r, &fn->num_params) ||
            !rd_u8(&r, &fn->ret_ty) || !rd_u8(&r, &fn->uses_caller_region)) {
            set_err(err_out, "truncated function header %" PRIu32, fi);
            goto fail;
        }
        if (fn->num_params > fn->num_regs || fn->ret_ty > TY_PTR_GC ||
            fn->uses_caller_region > 1u || fn->num_params > rd_rem(&r)) {
            set_err(err_out, "invalid function header %" PRIu32, fi);
            goto fail;
        }
        /* Bound num_regs proportionally to remaining bytecode before allocating. */
        {
            uint64_t max_possible_code = rd_rem(&r) / 16u;
            uint64_t max_possible_regs = (uint64_t)fn->num_params + max_possible_code + 1u;
            if ((uint64_t)fn->num_regs > max_possible_regs) {
                set_err(err_out, "function %" PRIu32 " register count exceeds bytecode size", fi);
                goto fail;
            }
        }
        if (fn->num_params > 0) {
            fn->param_tys = malloc(fn->num_params);
            if (!fn->param_tys) { status = STAG_VM_ERR_OOM; goto fail_oom; }
            if (!rd_bytes(&r, fn->param_tys, fn->num_params)) goto fail;
            for (uint16_t p = 0; p < fn->num_params; ++p) {
                if (fn->param_tys[p] == TY_VOID || fn->param_tys[p] > TY_PTR_GC) {
                    set_err(err_out, "invalid param type in fn %" PRIu32, fi);
                    goto fail;
                }
            }
        }

        uint32_t num_rooted = 0;
        if (!rd_u32(&r, &fn->shadow_desc_idx) || !rd_u32(&r, &num_rooted)) {
            set_err(err_out, "truncated shadow metadata in fn %" PRIu32, fi);
            goto fail;
        }
        const stag_type_desc_t *sdesc = NULL;
        if (fn->shadow_desc_idx != VM_NO_SHADOW_DESC) {
            if (fn->shadow_desc_idx >= mod->num_type_descs) {
                set_err(err_out, "fn %" PRIu32 " shadow_desc_idx out of bounds", fi);
                goto fail;
            }
            sdesc = mod->type_descs[fn->shadow_desc_idx];
            if (sdesc->size_words == 0u || sdesc->size_words > VM_MAX_SHADOW_FRAME_WORDS) {
                set_err(err_out, "fn %" PRIu32 " shadow descriptor size %" PRIu64 " exceeds limit",
                        fi, sdesc->size_words);
                goto fail;
            }
        }
        if (num_rooted > rd_rem(&r) / 8u) {
            set_err(err_out, "truncated rooted_regs in fn %" PRIu32, fi);
            goto fail;
        }
        if (num_rooted > 0 && !sdesc) {
            set_err(err_out, "fn %" PRIu32 " has rooted regs without shadow descriptor", fi);
            goto fail;
        }
        if (fn->num_regs > 0) {
            fn->reg_to_shadow = malloc((size_t)fn->num_regs * sizeof(uint32_t));
            if (!fn->reg_to_shadow) { status = STAG_VM_ERR_OOM; goto fail_oom; }
            for (uint32_t k = 0; k < fn->num_regs; ++k) fn->reg_to_shadow[k] = VM_NO_SHADOW_DESC;
        }
        uint32_t *seen_shadow_words = NULL;
        if (num_rooted > 0) {
            seen_shadow_words = malloc((size_t)num_rooted * sizeof(uint32_t));
            if (!seen_shadow_words) { status = STAG_VM_ERR_OOM; goto fail_oom; }
        }
        for (uint32_t k = 0; k < num_rooted; ++k) {
            uint32_t reg = 0, word = 0;
            if (!rd_u32(&r, &reg) || !rd_u32(&r, &word)) {
                free(seen_shadow_words);
                set_err(err_out, "truncated rooted_reg pair");
                goto fail;
            }
            if (reg >= fn->num_regs || (uint64_t)word >= sdesc->size_words ||
                !desc_bitmap_bit(sdesc, (uint64_t)word) ||
                fn->reg_to_shadow[reg] != VM_NO_SHADOW_DESC) {
                free(seen_shadow_words);
                set_err(err_out, "invalid rooted_reg in fn %" PRIu32, fi);
                goto fail;
            }
            fn->reg_to_shadow[reg] = word;
            seen_shadow_words[k] = word;
        }
        if (num_rooted > 1u) {
            qsort(seen_shadow_words, num_rooted, sizeof(uint32_t), cmp_u32);
            for (uint32_t k = 1u; k < num_rooted; ++k) {
                if (seen_shadow_words[k] == seen_shadow_words[k - 1u]) {
                    free(seen_shadow_words);
                    set_err(err_out, "duplicate rooted_reg shadow word in fn %" PRIu32, fi);
                    goto fail;
                }
            }
        }
        free(seen_shadow_words);

        if (!rd_u32(&r, &fn->num_stack_slots) || fn->num_stack_slots > rd_rem(&r) / 8u) {
            set_err(err_out, "truncated stack_slots in fn %" PRIu32, fi);
            goto fail;
        }
        if (fn->num_stack_slots > 0 && !sdesc) {
            set_err(err_out, "fn %" PRIu32 " has stack slots without shadow descriptor", fi);
            goto fail;
        }
        if (fn->num_stack_slots > 0) {
            fn->stack_slots = calloc(fn->num_stack_slots, sizeof *fn->stack_slots);
            if (!fn->stack_slots) { status = STAG_VM_ERR_OOM; goto fail_oom; }
        }
        for (uint32_t k = 0; k < fn->num_stack_slots; ++k) {
            uint32_t w = 0, align = 0;
            if (!rd_u32(&r, &w) || !rd_u32(&r, &align)) {
                set_err(err_out, "truncated stack_slot");
                goto fail;
            }
            if (align == 0 || (align & (align - 1u)) != 0 || align > 536870912u) {
                set_err(err_out, "invalid stack_slot alignment %" PRIu32, align);
                goto fail;
            }
            uint64_t pad = align > 8u ? ((uint64_t)align / 8u - 1u) : 0u;
            if ((uint64_t)w >= sdesc->size_words || pad >= sdesc->size_words - (uint64_t)w) {
                set_err(err_out, "stack_slot word offset out of bounds in fn %" PRIu32, fi);
                goto fail;
            }
            /* Aligned (> 8 byte) slots must be pointer-free across their alignment window. */
            if (align > 8u && (uint64_t)w < sdesc->ptrdata_words) {
                uint64_t end = (uint64_t)w + pad + 1u;
                if (end > sdesc->ptrdata_words) end = sdesc->ptrdata_words;
                for (uint64_t bw = (uint64_t)w; bw < end; ) {
                    uint64_t idx = bw / 64u;
                    unsigned lo = (unsigned)(bw % 64u);
                    uint64_t hi_in_word = end - idx * 64u;
                    unsigned count = hi_in_word >= 64u ? (64u - lo) : (unsigned)(hi_in_word - lo);
                    uint64_t mask = (count == 64u) ? UINT64_MAX : (((UINT64_C(1) << count) - 1u) << lo);
                    if ((sdesc->bitmap[idx] & mask) != 0u) {
                        set_err(err_out, "aligned stack_slot overlaps traced shadow bitmap in fn %" PRIu32, fi);
                        goto fail;
                    }
                    bw += count;
                }
            }
            fn->stack_slots[k].word_offset = w;
            fn->stack_slots[k].align = align;
        }

        if (!rd_u32(&r, &fn->num_exn_slots)) {
            set_err(err_out, "truncated num_exn_slots in fn %" PRIu32, fi);
            goto fail;
        }
        if (fn->num_exn_slots > 65536u) {
            set_err(err_out, "excessive num_exn_slots in fn %" PRIu32, fi);
            goto fail;
        }

        if (!rd_u32(&r, &fn->num_consts) || fn->num_consts > rd_rem(&r) / 8u) {
            set_err(err_out, "truncated consts in fn %" PRIu32, fi);
            goto fail;
        }
        if (fn->num_consts > 0) {
            fn->consts = calloc(fn->num_consts, sizeof(uint64_t));
            if (!fn->consts) { status = STAG_VM_ERR_OOM; goto fail_oom; }
            for (uint32_t k = 0; k < fn->num_consts; ++k) {
                if (!rd_u64(&r, &fn->consts[k])) goto fail;
            }
        }

        if (!rd_u32(&r, &fn->arg_pool_len) || fn->arg_pool_len > rd_rem(&r) / 5u) {
            set_err(err_out, "truncated arg_pool in fn %" PRIu32, fi);
            goto fail;
        }
        if (fn->arg_pool_len > 0) {
            fn->arg_pool = calloc(fn->arg_pool_len, sizeof(uint32_t));
            fn->arg_ty_pool = malloc(fn->arg_pool_len);
            if (!fn->arg_pool || !fn->arg_ty_pool) { status = STAG_VM_ERR_OOM; goto fail_oom; }
            for (uint32_t k = 0; k < fn->arg_pool_len; ++k) {
                uint32_t arg_reg = 0;
                if (!rd_u32(&r, &arg_reg) || arg_reg >= fn->num_regs) {
                    set_err(err_out, "arg_pool register out of bounds in fn %" PRIu32, fi);
                    goto fail;
                }
                fn->arg_pool[k] = arg_reg;
            }
            if (!rd_bytes(&r, fn->arg_ty_pool, fn->arg_pool_len)) {
                set_err(err_out, "truncated arg_ty_pool in fn %" PRIu32, fi);
                goto fail;
            }
            for (uint32_t k = 0; k < fn->arg_pool_len; ++k) {
                if (fn->arg_ty_pool[k] == TY_VOID || fn->arg_ty_pool[k] > TY_PTR_GC) {
                    set_err(err_out, "invalid arg_ty_pool entry in fn %" PRIu32, fi);
                    goto fail;
                }
            }
        }

        if (!rd_u32(&r, &fn->num_switches) || fn->num_switches > rd_rem(&r) / 9u) {
            set_err(err_out, "truncated switches in fn %" PRIu32, fi);
            goto fail;
        }
        if (fn->num_switches > 0) {
            fn->switches = calloc(fn->num_switches, sizeof *fn->switches);
            if (!fn->switches) { status = STAG_VM_ERR_OOM; goto fail_oom; }
        }
        for (uint32_t si = 0; si < fn->num_switches; ++si) {
            vm_switch_t *sw = &fn->switches[si];
            if (!rd_u32(&r, &sw->num_cases) || !rd_u32(&r, &sw->default_pc) ||
                !rd_u8(&r, &sw->width)) {
                set_err(err_out, "truncated switch header");
                goto fail;
            }
            if (!valid_int_width(sw->width) || sw->num_cases > rd_rem(&r) / 12u) {
                set_err(err_out, "invalid switch table");
                goto fail;
            }
            if (sw->num_cases > 0) {
                sw->cases = calloc(sw->num_cases, sizeof *sw->cases);
                if (!sw->cases) { status = STAG_VM_ERR_OOM; goto fail_oom; }
                for (uint32_t ci = 0; ci < sw->num_cases; ++ci) {
                    if (!rd_u64(&r, &sw->cases[ci].key) ||
                        !rd_u32(&r, &sw->cases[ci].target_pc)) {
                        set_err(err_out, "truncated switch case");
                        goto fail;
                    }
                }
            }
        }

        if (!rd_u32(&r, &fn->code_len) || fn->code_len == 0 || fn->code_len > rd_rem(&r) / 16u) {
            set_err(err_out, "invalid or truncated code in fn %" PRIu32, fi);
            goto fail;
        }
        if ((uint64_t)fn->num_regs > (uint64_t)fn->num_params + (uint64_t)fn->code_len + 1u) {
            set_err(err_out, "function %" PRIu32 " register count exceeds code bound", fi);
            goto fail;
        }
        fn->code = calloc(fn->code_len, sizeof *fn->code);
        if (!fn->code) { status = STAG_VM_ERR_OOM; goto fail_oom; }
        for (uint32_t pc = 0; pc < fn->code_len; ++pc) {
            vm_instr_t *ins = &fn->code[pc];
            if (!rd_u8(&r, &ins->op) || !rd_u8(&r, &ins->sub) ||
                !rd_u16(&r, &ins->aux) || !rd_u32(&r, &ins->dst) ||
                !rd_u32(&r, &ins->a) || !rd_u32(&r, &ins->b)) {
                set_err(err_out, "truncated instruction");
                goto fail;
            }
        }
    }

    if (r.pos != r.len) {
        set_err(err_out, "trailing bytes after bytecode (%zu extra)", r.len - r.pos);
        goto fail;
    }

    status = validate_module(mod, err_out);
    if (status != STAG_VM_OK) goto fail;

    *out = mod;
    return STAG_VM_OK;

fail_oom:
    set_err(err_out, "out of memory");
fail:
    free(extern_seen);
    free_module_contents(mod);
    return status;
}

void stag_vm_destroy(stag_vm_module_t *mod) {
    if (!mod) return;
    /* The runtime has already disposed of its roots. Its address may
       belong to a different runtime by now. */
    free_module_contents(mod);
}

void stag_vm_unlink(stag_vm_module_t *mod, stag_rt_t *owner) {
    if (!mod) return;
    stag_mutex_lock(&vm_modules_mu);
    if (mod->state != VM_MOD_INITIALIZED) {
        stag_mutex_unlock(&vm_modules_mu);
        return;
    }
    if (!owner || owner != stag_rt_current() || owner != mod->rt) {
        stag_mutex_unlock(&vm_modules_mu);
        abort();
    }
    if (mod->list_prev) mod->list_prev->list_next = mod->list_next;
    else owner->vm_modules = mod->list_next;
    if (mod->list_next) mod->list_next->list_prev = mod->list_prev;
    mod->list_prev = NULL;
    mod->list_next = NULL;
    mod->rt = NULL;
    mod->state = VM_MOD_UNLINKED;
    stag_mutex_unlock(&vm_modules_mu);
    for (uint32_t i = 0; i < mod->num_globals; ++i) {
        vm_global_t *g = &mod->globals[i];
        if (g->external_mem || !g->mem) continue;
        for (uint32_t j = 0; j < g->num_ptrs; ++j) {
            void *slot = (unsigned char *)g->mem + (size_t)g->ptr_words[j] * STAG_WORD_BYTES;
            stag_rt_unregister_roots(owner, slot);
        }
    }
}

/* ============================================================================
 * Module configuration & inspection (for Milestone I3 & FFI)
 * ============================================================================ */

static stag_vm_status_t vm_register_extern_impl(stag_vm_module_t *mod,
                                                const char *name, void *fn_ptr,
                                                bool allow_internal) {
    if (!mod || !name || !name[0] || !fn_ptr) return STAG_VM_ERR_INVALID_ARG;
    if (!allow_internal && reserved_extern_symbol(name)) {
        return STAG_VM_ERR_INVALID_ARG;
    }
    if (allow_internal && strcmp(name, "__stag_live_host_slot") != 0) {
        return STAG_VM_ERR_INVALID_ARG;
    }
    for (size_t i = 0; i < mod->num_overrides; ++i) {
        if (strcmp(mod->overrides[i].name, name) == 0) {
            mod->overrides[i].fn_ptr = fn_ptr;
            for (uint32_t j = 0; j < mod->num_externs; ++j) {
                if (strcmp(mod->externs[j].name, name) == 0)
                    mod->externs[j].resolved_ptr = fn_ptr;
            }
            return STAG_VM_OK;
        }
    }
    if (mod->num_overrides == mod->cap_overrides) {
        size_t new_cap = mod->cap_overrides ? mod->cap_overrides * 2u : 8u;
        vm_extern_override_t *nv = realloc(mod->overrides, new_cap * sizeof *nv);
        if (!nv) return STAG_VM_ERR_OOM;
        mod->overrides = nv;
        mod->cap_overrides = new_cap;
    }
    size_t nlen = strlen(name) + 1u;
    char *copy = malloc(nlen);
    if (!copy) return STAG_VM_ERR_OOM;
    memcpy(copy, name, nlen);
    mod->overrides[mod->num_overrides++] = (vm_extern_override_t){copy, fn_ptr};
    for (uint32_t j = 0; j < mod->num_externs; ++j) {
        if (strcmp(mod->externs[j].name, name) == 0)
            mod->externs[j].resolved_ptr = fn_ptr;
    }
    return STAG_VM_OK;
}

stag_vm_status_t stag_vm_load(const uint8_t *bytes, size_t len,
                              stag_vm_module_t **out, char **err_out) {
    return vm_load_impl(bytes, len, false, out, err_out);
}

stag_vm_status_t stag_vm_load_live(const uint8_t *bytes, size_t len,
                                   stag_vm_module_t **out, char **err_out) {
    return vm_load_impl(bytes, len, true, out, err_out);
}

stag_vm_status_t stag_vm_register_extern(stag_vm_module_t *mod,
                                         const char *name, void *fn_ptr) {
    return vm_register_extern_impl(mod, name, fn_ptr, false);
}

stag_vm_status_t stag_vm_register_internal_extern(stag_vm_module_t *mod,
                                                  const char *name, void *fn_ptr) {
    return vm_register_extern_impl(mod, name, fn_ptr, true);
}

void stag_vm_set_native_call_hook(stag_vm_module_t *mod,
                                  stag_vm_native_call_fn fn, void *ctx) {
    if (!mod) return;
    mod->native_call_hook = fn;
    mod->native_call_ctx = ctx;
}

void stag_vm_set_checkpoint_hook(stag_vm_module_t *mod,
                                 stag_vm_checkpoint_fn fn, void *ctx) {
    if (!mod) return;
    mod->checkpoint_hook = fn;
    mod->checkpoint_ctx = ctx;
}

uint32_t stag_vm_fn_count(const stag_vm_module_t *mod) {
    return mod ? mod->num_fns : 0u;
}

uint32_t stag_vm_entry_fn(const stag_vm_module_t *mod) {
    return mod ? mod->entry_fn : 0u;
}

bool stag_vm_is_initialized(const stag_vm_module_t *mod) {
    if (!mod) return false;
    stag_mutex_lock(&vm_modules_mu);
    bool init = (mod->state == VM_MOD_INITIALIZED);
    stag_mutex_unlock(&vm_modules_mu);
    return init;
}

bool stag_vm_is_executing(void) {
    stag_rt_t *rt = stag_rt_current();
    return rt && rt->vm_exec_depth > 0u;
}

bool stag_vm_fn_sig(const stag_vm_module_t *mod, uint32_t fn_idx,
                    uint16_t *num_params_out,
                    const uint8_t **param_tys_out,
                    uint8_t *ret_ty_out) {
    if (!mod || fn_idx >= mod->num_fns) return false;
    const vm_func_t *fn = &mod->fns[fn_idx];
    if (num_params_out) *num_params_out = fn->num_params;
    if (param_tys_out) *param_tys_out = fn->param_tys;
    if (ret_ty_out) *ret_ty_out = fn->ret_ty;
    return true;
}

void *stag_vm_fn_code_ptr(const stag_vm_module_t *mod, uint32_t fn_idx) {
    if (!mod || fn_idx >= mod->num_fns) return NULL;
    return mod->fn_code_ptrs[fn_idx];
}

void *const *stag_vm_fn_code_ptrs(const stag_vm_module_t *mod, uint32_t *count_out) {
    if (!mod) {
        if (count_out) *count_out = 0u;
        return NULL;
    }
    if (count_out) *count_out = mod->num_fns;
    return mod->num_fns > 0u ? (void *const *)mod->fn_code_ptrs : NULL;
}

uint32_t stag_vm_global_count(const stag_vm_module_t *mod) {
    return mod ? mod->num_globals : 0u;
}

void *stag_vm_global_ptr(const stag_vm_module_t *mod, uint32_t idx) {
    if (!mod || mod->state != VM_MOD_INITIALIZED || idx >= mod->num_globals) return NULL;
    return mod->globals[idx].mem;
}

uint32_t stag_vm_global_size(const stag_vm_module_t *mod, uint32_t idx) {
    if (!mod || idx >= mod->num_globals) return 0u;
    return mod->globals[idx].size;
}

const uint32_t *stag_vm_global_ptr_words(const stag_vm_module_t *mod,
                                         uint32_t idx,
                                         uint32_t *count_out) {
    if (!mod || idx >= mod->num_globals) {
        if (count_out) *count_out = 0u;
        return NULL;
    }
    if (count_out) *count_out = mod->globals[idx].num_ptrs;
    return mod->globals[idx].num_ptrs > 0u ? mod->globals[idx].ptr_words : NULL;
}

stag_vm_status_t stag_vm_bind_external_global(stag_vm_module_t *mod,
                                              uint32_t idx,
                                              void *external_mem,
                                              size_t expected_size) {
    if (!mod || !external_mem || idx >= mod->num_globals) return STAG_VM_ERR_INVALID_ARG;
    if (mod->state != VM_MOD_UNINIT) return STAG_VM_ERR_ALREADY_INIT;
    vm_global_t *g = &mod->globals[idx];
    if (expected_size < (size_t)g->size) return STAG_VM_ERR_INVALID_ARG;
    g->mem = external_mem;
    g->external_mem = true;
    return STAG_VM_OK;
}

uint32_t stag_vm_exn_count(const stag_vm_module_t *mod) {
    return mod ? mod->num_exns : 0u;
}

const char *stag_vm_exn_name(const stag_vm_module_t *mod, uint32_t idx) {
    if (!mod || idx >= mod->num_exns) return NULL;
    return mod->exn_names[idx];
}

stag_vm_status_t stag_vm_bind_external_exn_tag(stag_vm_module_t *mod,
                                               uint32_t idx,
                                               uint32_t tag) {
    if (!mod || idx >= mod->num_exns || tag <= STAG_SYS_ERROR) return STAG_VM_ERR_INVALID_ARG;
    if (mod->state != VM_MOD_UNINIT) return STAG_VM_ERR_ALREADY_INIT;
    mod->exn_tags[idx] = tag;
    return STAG_VM_OK;
}

void *const *stag_vm_static_ptrs(const stag_vm_module_t *mod, uint32_t *count_out) {
    if (!mod || mod->state != VM_MOD_INITIALIZED) {
        if (count_out) *count_out = 0u;
        return NULL;
    }
    if (count_out) *count_out = mod->num_statics;
    return mod->num_statics > 0u ? (void *const *)mod->static_ptrs : NULL;
}

const uint32_t *stag_vm_exn_ids(const stag_vm_module_t *mod, uint32_t *count_out) {
    if (!mod || mod->state != VM_MOD_INITIALIZED) {
        if (count_out) *count_out = 0u;
        return NULL;
    }
    if (count_out) *count_out = mod->num_exns;
    return mod->num_exns > 0u ? mod->exn_tags : NULL;
}

static inline uint64_t vm_fnv1a_byte(uint64_t h, uint8_t b) {
    h ^= (uint64_t)b;
    h *= UINT64_C(1099511628211);
    return h;
}

static inline uint64_t vm_fnv1a_u32(uint64_t h, uint32_t v) {
    h = vm_fnv1a_byte(h, (uint8_t)(v & 0xffu));
    h = vm_fnv1a_byte(h, (uint8_t)((v >> 8) & 0xffu));
    h = vm_fnv1a_byte(h, (uint8_t)((v >> 16) & 0xffu));
    h = vm_fnv1a_byte(h, (uint8_t)((v >> 24) & 0xffu));
    return h;
}

static inline uint64_t vm_fnv1a_bytes(uint64_t h, const uint8_t *data, uint32_t len) {
    h = vm_fnv1a_u32(h, len);
    for (uint32_t i = 0; i < len; ++i) {
        h = vm_fnv1a_byte(h, data[i]);
    }
    return h;
}

uint64_t stag_vm_module_sig_hash(const stag_vm_module_t *mod) {
    if (!mod) return 0u;
    uint64_t h = UINT64_C(14695981039346656037);
    h = vm_fnv1a_u32(h, mod->num_fns);
    h = vm_fnv1a_u32(h, mod->entry_fn);
    h = vm_fnv1a_u32(h, mod->num_globals);
    h = vm_fnv1a_u32(h, mod->num_statics);
    h = vm_fnv1a_u32(h, mod->num_exns);
    for (uint32_t i = 0; i < mod->num_globals; ++i) {
        const vm_global_t *g = &mod->globals[i];
        h = vm_fnv1a_u32(h, g->size);
        h = vm_fnv1a_u32(h, g->num_ptrs);
        for (uint32_t j = 0; j < g->num_ptrs; ++j) {
            h = vm_fnv1a_u32(h, g->ptr_words[j]);
        }
    }
    for (uint32_t i = 0; i < mod->num_statics; ++i) {
        const vm_static_t *st = &mod->statics[i];
        h = vm_fnv1a_byte(h, st->kind);
        if (st->kind == 0u) {
            h = vm_fnv1a_bytes(h, st->bytes, st->len_or_fn);
        } else {
            h = vm_fnv1a_u32(h, st->len_or_fn);
        }
    }
    for (uint32_t i = 0; i < mod->num_exns; ++i) {
        const char *name = mod->exn_names[i];
        uint32_t nlen = name ? (uint32_t)strlen(name) : 0u;
        h = vm_fnv1a_bytes(h, (const uint8_t *)name, nlen);
    }
    for (uint32_t i = 0; i < mod->num_fns; ++i) {
        const vm_func_t *fn = &mod->fns[i];
        h = vm_fnv1a_u32(h, fn->num_params);
        for (uint16_t j = 0; j < fn->num_params; ++j) {
            h = vm_fnv1a_byte(h, fn->param_tys[j]);
        }
        h = vm_fnv1a_byte(h, fn->ret_ty);
        h = vm_fnv1a_byte(h, fn->uses_caller_region);
    }
    return h;
}

stag_vm_status_t stag_vm_bind_tier_slot(stag_vm_module_t *mod,
                                        uint32_t fn_idx,
                                        stag_atomic_ptr_t *target_slot,
                                        stag_atomic_u64_t *calls_slot) {
    if (!mod || fn_idx >= mod->num_fns) return STAG_VM_ERR_INVALID_ARG;
    stag_mutex_lock(&vm_modules_mu);
    if (mod->state == VM_MOD_UNLINKED) {
        stag_mutex_unlock(&vm_modules_mu);
        return STAG_VM_ERR_INVALID_ARG;
    }
    if (mod->state == VM_MOD_INITIALIZING || mod->interop_state != VM_INTEROP_NONE) {
        stag_mutex_unlock(&vm_modules_mu);
        return STAG_VM_ERR_BUSY;
    }
    if (mod->state == VM_MOD_INITIALIZED) {
        if (stag_rt_current() != mod->rt) {
            stag_mutex_unlock(&vm_modules_mu);
            return STAG_VM_ERR_INVALID_ARG;
        }
        if (stag_vm_is_executing()) {
            stag_mutex_unlock(&vm_modules_mu);
            return STAG_VM_ERR_BUSY;
        }
    }
    if (!mod->tier_targets && target_slot) {
        mod->tier_targets = calloc(mod->num_fns, sizeof *mod->tier_targets);
        if (!mod->tier_targets) {
            stag_mutex_unlock(&vm_modules_mu);
            return STAG_VM_ERR_OOM;
        }
    }
    if (!mod->tier_calls && calls_slot) {
        mod->tier_calls = calloc(mod->num_fns, sizeof *mod->tier_calls);
        if (!mod->tier_calls) {
            stag_mutex_unlock(&vm_modules_mu);
            return STAG_VM_ERR_OOM;
        }
    }
    if (mod->tier_targets) mod->tier_targets[fn_idx] = target_slot;
    if (mod->tier_calls) mod->tier_calls[fn_idx] = calls_slot;
    stag_mutex_unlock(&vm_modules_mu);
    return STAG_VM_OK;
}

static bool vm_ptr_in_fn_entries_range(const stag_vm_module_t *mod, void *ptr) {
    uintptr_t p = (uintptr_t)ptr;
    uintptr_t lo = (uintptr_t)mod->fn_entries;
    uintptr_t hi = (uintptr_t)(mod->fn_entries + mod->num_fns);
    return p >= lo && p < hi;
}

static bool vm_ptr_in_fn_entries(const stag_vm_module_t *mod, void *ptr, uint32_t *idx_out) {
    uintptr_t p = (uintptr_t)ptr;
    uintptr_t lo = (uintptr_t)mod->fn_entries;
    uintptr_t hi = (uintptr_t)(mod->fn_entries + mod->num_fns);
    if (p >= lo && p < hi) {
        size_t diff = (size_t)(p - lo);
        if (diff % sizeof(vm_fn_entry_t) == 0u) {
            if (idx_out) *idx_out = (uint32_t)(diff / sizeof(vm_fn_entry_t));
            return true;
        }
    }
    return false;
}

/* Check whether `ptr` is owned or reserved by module `m` (excluding
   `(skip_mod, skip_fn)` for active entries when `skip_mod != NULL`).
   Retired pointers stay reserved for `m`'s entire lifetime for all functions.
   When `check_native_targets` is true, active tiered-up native code pointers
   in `m->fn_code_ptrs` also count as owned. */
static bool vm_module_owns_ptr(const stag_vm_module_t *m, void *ptr,
                               const stag_vm_module_t *skip_mod, uint32_t skip_fn,
                               bool check_native_targets) {
    if (vm_ptr_in_fn_entries_range(m, ptr)) {
        uint32_t idx = 0;
        if (!(m == skip_mod && vm_ptr_in_fn_entries(m, ptr, &idx) && idx == skip_fn)) {
            return true;
        }
    }
    uint32_t cidx = 0;
    if (vm_ptr_map_find(&m->custom_ptrs, (uintptr_t)ptr, &cidx)) {
        if (!(m == skip_mod && cidx == skip_fn)) return true;
    }
    uint32_t ridx = 0;
    if (vm_ptr_map_find(&m->retired_ptrs, (uintptr_t)ptr, &ridx)) {
        return true;
    }
    if (check_native_targets) {
        for (uint32_t k = 0; k < m->num_fns; ++k) {
            if (m == skip_mod && k == skip_fn) continue;
            if (m->is_native[k] && m->fn_code_ptrs[k] == ptr) return true;
        }
    }
    return false;
}

/* Check `ptr` for conflicts in `mod` and all peer modules sharing `rt` (when
   `rt != NULL`). Must be called with `vm_modules_mu` held. */
static bool vm_rt_ptr_conflict_locked(const stag_vm_module_t *mod, stag_rt_t *rt, void *ptr,
                                      const stag_vm_module_t *skip_mod, uint32_t skip_fn,
                                      bool check_native_targets) {
    if (vm_module_owns_ptr(mod, ptr, skip_mod, skip_fn, check_native_targets)) return true;
    if (!rt) return false;
    for (const stag_vm_module_t *m = rt->vm_modules; m; m = m->list_next) {
        if (m == mod) continue;
        if (vm_module_owns_ptr(m, ptr, skip_mod, skip_fn, check_native_targets)) return true;
    }
    return false;
}

static void vm_update_static_closures_locked(stag_vm_module_t *mod, uint32_t fn_idx, void *code_ptr) {
    if (mod->state != VM_MOD_INITIALIZED) return;
    for (uint32_t i = 0; i < mod->num_statics; ++i) {
        if (mod->statics[i].kind == 1u && mod->statics[i].len_or_fn == fn_idx) {
            void *payload = (unsigned char *)mod->statics[i].raw_alloc + STAG_HEADER_BYTES;
            stag_store_word(payload, (uintptr_t)code_ptr);
        }
    }
}

bool stag_vm_owns_entry_ptr(const stag_vm_module_t *mod, void *ptr) {
    if (!mod || !ptr) return false;
    stag_mutex_lock(&vm_modules_mu);
    bool owned = vm_module_owns_ptr(mod, ptr, NULL, 0u, /*check_native_targets=*/false);
    stag_mutex_unlock(&vm_modules_mu);
    return owned;
}

stag_vm_status_t stag_vm_claim_interop_owner(stag_vm_module_t *mod,
                                             void *owner,
                                             stag_rt_t *expected_rt) {
    if (!mod || !owner || !expected_rt) return STAG_VM_ERR_INVALID_ARG;
    stag_mutex_lock(&vm_modules_mu);
    if (mod->state == VM_MOD_INITIALIZED || mod->state == VM_MOD_UNLINKED) {
        stag_mutex_unlock(&vm_modules_mu);
        return STAG_VM_ERR_ALREADY_INIT;
    }
    if (mod->state == VM_MOD_INITIALIZING || mod->interop_state != VM_INTEROP_NONE) {
        stag_mutex_unlock(&vm_modules_mu);
        return STAG_VM_ERR_BUSY;
    }
    mod->interop_state = VM_INTEROP_PENDING;
    mod->interop_owner = owner;
    mod->interop_expected_rt = expected_rt;
    stag_mutex_unlock(&vm_modules_mu);
    return STAG_VM_OK;
}

stag_vm_status_t stag_vm_release_interop_owner(stag_vm_module_t *mod, void *owner) {
    if (!mod || !owner) return STAG_VM_ERR_INVALID_ARG;
    stag_mutex_lock(&vm_modules_mu);
    if (mod->interop_state == VM_INTEROP_INSTALLED) {
        stag_mutex_unlock(&vm_modules_mu);
        return STAG_VM_ERR_BUSY;
    }
    if (mod->interop_state != VM_INTEROP_PENDING ||
        mod->interop_owner != owner ||
        mod->state != VM_MOD_UNINIT) {
        stag_mutex_unlock(&vm_modules_mu);
        return STAG_VM_ERR_INVALID_ARG;
    }
    mod->interop_state = VM_INTEROP_NONE;
    mod->interop_owner = NULL;
    mod->interop_expected_rt = NULL;
    stag_mutex_unlock(&vm_modules_mu);
    return STAG_VM_OK;
}

stag_vm_status_t stag_vm_install_interop(stag_vm_module_t *mod,
                                         void *owner,
                                         void *const *stub_ptrs,
                                         stag_atomic_ptr_t *const *target_slots,
                                         stag_atomic_u64_t *const *calls_slots,
                                         stag_vm_native_call_fn hook,
                                         void *hook_ctx) {
    if (!mod || !owner || !stub_ptrs || !target_slots || !calls_slots || !hook) {
        return STAG_VM_ERR_INVALID_ARG;
    }
    stag_mutex_lock(&vm_modules_mu);
    if (mod->state == VM_MOD_INITIALIZED) {
        stag_mutex_unlock(&vm_modules_mu);
        return STAG_VM_ERR_ALREADY_INIT;
    }
    if (mod->interop_state == VM_INTEROP_INSTALLED) {
        stag_mutex_unlock(&vm_modules_mu);
        return STAG_VM_ERR_BUSY;
    }
    if (mod->state != VM_MOD_UNINIT ||
        mod->interop_state != VM_INTEROP_PENDING ||
        mod->interop_owner != owner) {
        stag_mutex_unlock(&vm_modules_mu);
        return STAG_VM_ERR_INVALID_ARG;
    }
    /* Require a clean freshly-loaded VM module with no pre-installed custom stubs. */
    if (mod->custom_ptrs.count != 0u || mod->retired_ptrs.count != 0u) {
        stag_mutex_unlock(&vm_modules_mu);
        return STAG_VM_ERR_INVALID_ARG;
    }
    for (uint32_t i = 0; i < mod->num_fns; ++i) {
        if (mod->is_native[i] || mod->fn_code_ptrs[i] != &mod->fn_entries[i]) {
            stag_mutex_unlock(&vm_modules_mu);
            return STAG_VM_ERR_INVALID_ARG;
        }
    }

    /* Validate all stub pointers and build new tables off-line before mutating mod. */
    vm_ptr_map_t new_custom = {0};
    stag_atomic_ptr_t **new_targets = calloc(mod->num_fns, sizeof *new_targets);
    stag_atomic_u64_t **new_calls = calloc(mod->num_fns, sizeof *new_calls);
    if (!new_targets || !new_calls) {
        free(new_targets);
        free(new_calls);
        stag_mutex_unlock(&vm_modules_mu);
        return STAG_VM_ERR_OOM;
    }

    stag_vm_status_t st = STAG_VM_OK;
    for (uint32_t i = 0; i < mod->num_fns; ++i) {
        void *sp = stub_ptrs[i];
        if (!sp || !target_slots[i] || !calls_slots[i] ||
            vm_rt_ptr_conflict_locked(mod, mod->interop_expected_rt, sp, NULL, 0u, /*check_native_targets=*/true)) {
            st = STAG_VM_ERR_INVALID_ARG;
            break;
        }
        st = vm_ptr_map_insert(&new_custom, (uintptr_t)sp, i);
        if (st != STAG_VM_OK) break;
        new_targets[i] = target_slots[i];
        new_calls[i] = calls_slots[i];
    }

    if (st != STAG_VM_OK) {
        free(new_custom.slots);
        free(new_targets);
        free(new_calls);
        stag_mutex_unlock(&vm_modules_mu);
        return st;
    }

    /* Commit atomically: zero fallible operations past this point. */
    free(mod->custom_ptrs.slots);
    mod->custom_ptrs = new_custom;
    free(mod->tier_targets);
    mod->tier_targets = new_targets;
    free(mod->tier_calls);
    mod->tier_calls = new_calls;
    for (uint32_t i = 0; i < mod->num_fns; ++i) {
        mod->fn_code_ptrs[i] = stub_ptrs[i];
        mod->is_native[i] = false;
    }
    mod->native_call_hook = hook;
    mod->native_call_ctx = hook_ctx;
    mod->interop_state = VM_INTEROP_INSTALLED;
    stag_mutex_unlock(&vm_modules_mu);
    return STAG_VM_OK;
}

stag_vm_status_t stag_vm_set_fn_code_ptr(stag_vm_module_t *mod,
                                         uint32_t fn_idx, void *code_ptr) {
    if (!mod || fn_idx >= mod->num_fns || !code_ptr) return STAG_VM_ERR_INVALID_ARG;

    stag_mutex_lock(&vm_modules_mu);
    if (mod->state == VM_MOD_UNLINKED) {
        stag_mutex_unlock(&vm_modules_mu);
        return STAG_VM_ERR_INVALID_ARG;
    }
    if (mod->state == VM_MOD_INITIALIZING || mod->interop_state != VM_INTEROP_NONE) {
        stag_mutex_unlock(&vm_modules_mu);
        return STAG_VM_ERR_BUSY;
    }
    if (mod->state == VM_MOD_INITIALIZED) {
        if (stag_rt_current() != mod->rt) {
            stag_mutex_unlock(&vm_modules_mu);
            return STAG_VM_ERR_INVALID_ARG;
        }
        if (stag_vm_is_executing()) {
            stag_mutex_unlock(&vm_modules_mu);
            return STAG_VM_ERR_BUSY;
        }
    }
    if (vm_rt_ptr_conflict_locked(mod, mod->state == VM_MOD_INITIALIZED ? mod->rt : NULL, code_ptr,
                                  mod, fn_idx, /*check_native_targets=*/true)) {
        stag_mutex_unlock(&vm_modules_mu);
        return STAG_VM_ERR_INVALID_ARG;
    }

    void *old_ptr = mod->fn_code_ptrs[fn_idx];
    bool was_native = mod->is_native[fn_idx];
    bool is_default = (code_ptr == &mod->fn_entries[fn_idx]);
    bool inserted_new = false;

    if (!is_default && (was_native || old_ptr != code_ptr)) {
        stag_vm_status_t ist = vm_ptr_map_insert(&mod->custom_ptrs, (uintptr_t)code_ptr, fn_idx);
        if (ist != STAG_VM_OK) {
            stag_mutex_unlock(&vm_modules_mu);
            return ist;
        }
        inserted_new = true;
    }
    if (old_ptr != &mod->fn_entries[fn_idx] && old_ptr != code_ptr) {
        stag_vm_status_t rst = vm_ptr_map_insert(&mod->retired_ptrs, (uintptr_t)old_ptr, 0u);
        if (rst != STAG_VM_OK) {
            if (inserted_new) vm_ptr_map_remove(&mod->custom_ptrs, (uintptr_t)code_ptr);
            stag_mutex_unlock(&vm_modules_mu);
            return rst;
        }
        if (!was_native) {
            vm_ptr_map_remove(&mod->custom_ptrs, (uintptr_t)old_ptr);
        }
    }
    mod->fn_code_ptrs[fn_idx] = code_ptr;
    mod->is_native[fn_idx] = false;
    vm_update_static_closures_locked(mod, fn_idx, code_ptr);
    stag_mutex_unlock(&vm_modules_mu);
    return STAG_VM_OK;
}

stag_vm_status_t stag_vm_tier_up_fn(stag_vm_module_t *mod,
                                    uint32_t fn_idx, void *native_code_ptr) {
    if (!mod || fn_idx >= mod->num_fns || !native_code_ptr) return STAG_VM_ERR_INVALID_ARG;

    stag_mutex_lock(&vm_modules_mu);
    if (mod->state == VM_MOD_UNLINKED) {
        stag_mutex_unlock(&vm_modules_mu);
        return STAG_VM_ERR_INVALID_ARG;
    }
    if (mod->state == VM_MOD_INITIALIZING || mod->interop_state != VM_INTEROP_NONE) {
        stag_mutex_unlock(&vm_modules_mu);
        return STAG_VM_ERR_BUSY;
    }
    if (mod->state == VM_MOD_INITIALIZED) {
        if (stag_rt_current() != mod->rt) {
            stag_mutex_unlock(&vm_modules_mu);
            return STAG_VM_ERR_INVALID_ARG;
        }
        if (stag_vm_is_executing()) {
            stag_mutex_unlock(&vm_modules_mu);
            return STAG_VM_ERR_BUSY;
        }
    }
    /* Reject if ANY function on mod->rt (including fn_idx itself) owns or
       retired native_code_ptr as a VM entry, custom stub, or retired target. */
    if (vm_rt_ptr_conflict_locked(mod, mod->state == VM_MOD_INITIALIZED ? mod->rt : NULL,
                                  native_code_ptr, NULL, 0u, /*check_native_targets=*/false)) {
        stag_mutex_unlock(&vm_modules_mu);
        return STAG_VM_ERR_INVALID_ARG;
    }

    void *old_ptr = mod->fn_code_ptrs[fn_idx];
    if (old_ptr != &mod->fn_entries[fn_idx] && old_ptr != native_code_ptr) {
        stag_vm_status_t rst = vm_ptr_map_insert(&mod->retired_ptrs, (uintptr_t)old_ptr, 0u);
        if (rst != STAG_VM_OK) {
            stag_mutex_unlock(&vm_modules_mu);
            return rst;
        }
        if (!mod->is_native[fn_idx]) {
            vm_ptr_map_remove(&mod->custom_ptrs, (uintptr_t)old_ptr);
        }
    }
    mod->fn_code_ptrs[fn_idx] = native_code_ptr;
    mod->is_native[fn_idx] = true;
    vm_update_static_closures_locked(mod, fn_idx, native_code_ptr);
    stag_mutex_unlock(&vm_modules_mu);
    return STAG_VM_OK;
}

/* ============================================================================
 * Module initialisation against stag_rt_t
 * ============================================================================ */

stag_vm_status_t stag_vm_init(stag_vm_module_t *mod, stag_rt_t *rt) {
    if (!mod || !rt) return STAG_VM_ERR_INVALID_ARG;

    /* 0. Atomically verify state, mutator ownership, quiescence, and pre-init
          pointer conflicts with peer modules on rt, then transition to
          VM_MOD_INITIALIZING before mutating mod or rt. */
    stag_mutex_lock(&vm_modules_mu);
    if (mod->state == VM_MOD_INITIALIZED || mod->state == VM_MOD_UNLINKED) {
        stag_mutex_unlock(&vm_modules_mu);
        return STAG_VM_ERR_ALREADY_INIT;
    }
    if (mod->state == VM_MOD_INITIALIZING || mod->interop_state == VM_INTEROP_PENDING) {
        stag_mutex_unlock(&vm_modules_mu);
        return STAG_VM_ERR_BUSY;
    }
    if (stag_rt_current() != rt) {
        stag_mutex_unlock(&vm_modules_mu);
        return STAG_VM_ERR_INVALID_ARG;
    }
    if (mod->interop_state == VM_INTEROP_INSTALLED && mod->interop_expected_rt != rt) {
        stag_mutex_unlock(&vm_modules_mu);
        return STAG_VM_ERR_INVALID_ARG;
    }
    if (stag_vm_is_executing()) {
        stag_mutex_unlock(&vm_modules_mu);
        return STAG_VM_ERR_BUSY;
    }
    for (const stag_vm_module_t *m = rt->vm_modules; m; m = m->list_next) {
        for (uint32_t i = 0; i < mod->num_fns; ++i) {
            if (vm_module_owns_ptr(m, &mod->fn_entries[i], NULL, 0u, true)) {
                stag_mutex_unlock(&vm_modules_mu);
                return STAG_VM_ERR_INVALID_ARG;
            }
            void *cp = mod->fn_code_ptrs[i];
            if (!mod->is_native[i]) {
                if (cp != &mod->fn_entries[i] && vm_module_owns_ptr(m, cp, NULL, 0u, true)) {
                    stag_mutex_unlock(&vm_modules_mu);
                    return STAG_VM_ERR_INVALID_ARG;
                }
            } else {
                if (vm_module_owns_ptr(m, cp, NULL, 0u, false)) {
                    stag_mutex_unlock(&vm_modules_mu);
                    return STAG_VM_ERR_INVALID_ARG;
                }
            }
        }
        for (size_t s = 0; s < mod->retired_ptrs.cap; ++s) {
            uintptr_t k = mod->retired_ptrs.slots[s].key;
            if (k != 0u && vm_module_owns_ptr(m, (void *)k, NULL, 0u, true)) {
                stag_mutex_unlock(&vm_modules_mu);
                return STAG_VM_ERR_INVALID_ARG;
            }
        }
    }
    mod->state = VM_MOD_INITIALIZING;
    stag_mutex_unlock(&vm_modules_mu);

    /* 1. Allocate all static blocks and global storage up front so any OOM
          leaves both mod and rt completely untouched. */
    if (mod->num_statics > 0) {
        mod->static_ptrs = calloc(mod->num_statics, sizeof *mod->static_ptrs);
        if (!mod->static_ptrs) goto oom;

        for (uint32_t i = 0; i < mod->num_statics; ++i) {
            vm_static_t *st = &mod->statics[i];
            if (st->kind == 0u) {
                uint32_t blen = st->len_or_fn;
                size_t words = (size_t)stag_words_for_bytes(blen);
                size_t payload_bytes = words > 0 ? words * STAG_WORD_BYTES : STAG_WORD_BYTES;
                size_t total = 0;
                if (!checked_add_size(STAG_HEADER_BYTES, payload_bytes, &total)) {
                    goto oom;
                }
                unsigned char *raw = calloc(1, total);
                if (!raw) goto oom;
                st->raw_alloc = raw;
                unsigned char *payload = raw + STAG_HEADER_BYTES;
                uint64_t hdr = stag_header_recolor(stag_header_bytes(blen), STAG_COLOR_IMMORTAL);
                stag_header_store(payload, hdr);
                if (blen > 0) memcpy(payload, st->bytes, blen);
                mod->static_ptrs[i] = payload;
            } else {
                /* Static closure: 1 word, 0 traced pointers (word 0 is raw code ptr). */
                unsigned char *raw = calloc(1, STAG_HEADER_BYTES + STAG_WORD_BYTES);
                if (!raw) goto oom;
                st->raw_alloc = raw;
                unsigned char *payload = raw + STAG_HEADER_BYTES;
                uint64_t hdr = stag_header_recolor(stag_header_inline(1, 0), STAG_COLOR_IMMORTAL);
                stag_header_store(payload, hdr);
                stag_store_word(payload, (uintptr_t)mod->fn_code_ptrs[st->len_or_fn]);
                mod->static_ptrs[i] = payload;
            }
        }
    }

    for (uint32_t i = 0; i < mod->num_globals; ++i) {
        vm_global_t *g = &mod->globals[i];
        if (g->external_mem) continue;
        size_t alloc_size = (size_t)stag_words_for_bytes(g->size) * STAG_WORD_BYTES;
        if (alloc_size < STAG_WORD_BYTES) alloc_size = STAG_WORD_BYTES;
        g->mem = calloc(1, alloc_size);
        if (!g->mem) goto oom;
    }

    /* 2. Register static blocks, global GC roots, and dynamic exception tags. */
    if (mod->num_statics > 0) {
        stag_rt_register_static_blocks(rt, (const void *const *)mod->static_ptrs, mod->num_statics);
    }
    for (uint32_t i = 0; i < mod->num_globals; ++i) {
        vm_global_t *g = &mod->globals[i];
        if (g->external_mem) continue;
        for (uint32_t j = 0; j < g->num_ptrs; ++j) {
            void *slot = (unsigned char *)g->mem + (size_t)g->ptr_words[j] * STAG_WORD_BYTES;
            stag_rt_register_roots(rt, slot, 1u);
        }
    }
    for (uint32_t i = 0; i < mod->num_exns; ++i) {
        if (mod->exn_tags[i] == 0u) {
            mod->exn_tags[i] = stag_rt_alloc_exn_tag(rt, mod->exn_names[i]);
        }
    }

    /* 3. Publish module to runtime list ONLY after rt & state are ready. */
    stag_mutex_lock(&vm_modules_mu);
    mod->rt = rt;
    mod->state = VM_MOD_INITIALIZED;
    vm_module_list_add_locked(mod);
    stag_mutex_unlock(&vm_modules_mu);
    return STAG_VM_OK;

oom:
    for (uint32_t i = 0; i < mod->num_statics; ++i) {
        free(mod->statics[i].raw_alloc);
        mod->statics[i].raw_alloc = NULL;
    }
    free(mod->static_ptrs);
    mod->static_ptrs = NULL;
    for (uint32_t i = 0; i < mod->num_globals; ++i) {
        if (!mod->globals[i].external_mem) {
            free(mod->globals[i].mem);
            mod->globals[i].mem = NULL;
        }
    }
    stag_mutex_lock(&vm_modules_mu);
    mod->state = VM_MOD_UNINIT;
    stag_mutex_unlock(&vm_modules_mu);
    return STAG_VM_ERR_OOM;
}

/* ============================================================================
 * Arena allocator for VM activation frames (non-moving, leak-free on longjmp)
 * ============================================================================ */

#define VM_ARENA_DEFAULT_CHUNK 65536u

typedef struct vm_arena_chunk {
    struct vm_arena_chunk *next;
    size_t cap;
    size_t used;
    _Alignas(16) unsigned char data[];
} vm_arena_chunk_t;

typedef struct {
    vm_arena_chunk_t *chunk;
    size_t used;
} vm_arena_mark_t;

typedef struct {
    vm_arena_chunk_t *head;
    vm_arena_chunk_t *cur;
} vm_arena_t;

static vm_arena_chunk_t *vm_arena_new_chunk(size_t min_cap) {
    size_t cap = min_cap > VM_ARENA_DEFAULT_CHUNK ? min_cap : VM_ARENA_DEFAULT_CHUNK;
    size_t total = 0;
    if (!checked_add_size(sizeof(vm_arena_chunk_t), cap, &total)) return NULL;
    vm_arena_chunk_t *c = malloc(total);
    if (!c) return NULL;
    c->next = NULL;
    c->cap = cap;
    c->used = 0;
    return c;
}

static void vm_arena_free_all(vm_arena_chunk_t *head) {
    while (head) {
        vm_arena_chunk_t *next = head->next;
        free(head);
        head = next;
    }
}

static vm_arena_mark_t vm_arena_mark(const vm_arena_t *a) {
    return (vm_arena_mark_t){a->cur, a->cur->used};
}

static void vm_arena_restore(vm_arena_t *a, vm_arena_mark_t m) {
    a->cur = m.chunk;
    a->cur->used = m.used;
    for (vm_arena_chunk_t *c = m.chunk->next; c; c = c->next) c->used = 0;
}

static void *vm_arena_alloc(vm_arena_t *a, size_t size, size_t align) {
    if (size == 0) return NULL;
    if (align < 8u) align = 8u;
    vm_arena_chunk_t *c = a->cur;
    for (;;) {
        size_t aligned = (c->used + (align - 1u)) & ~(align - 1u);
        if (aligned <= c->cap && size <= c->cap - aligned) {
            void *p = c->data + aligned;
            c->used = aligned + size;
            return p;
        }
        if (c->next) {
            c = c->next;
            c->used = 0;
            a->cur = c;
            continue;
        }
        size_t need = 0;
        if (!checked_add_size(size, align, &need)) return NULL;
        vm_arena_chunk_t *nc = vm_arena_new_chunk(need);
        if (!nc) return NULL;
        c->next = nc;
        a->cur = nc;
        c = nc;
    }
}

/* ============================================================================
 * Execution state & frame layout (allocated storage duration for setjmp safety)
 * ============================================================================ */

typedef struct vm_frame vm_frame_t;

typedef struct {
    stag_rt_t *rt;
    uint64_t *fuel;
    vm_arena_t arena;
    stag_region_mark_t *region_stack;
    size_t region_top;
    size_t region_cap;
    uint64_t tail_args_inline[8];
    uint64_t *tail_args;
    size_t tail_args_cap;
    vm_frame_t *cur_frame;
    uint32_t call_depth;
    uint32_t base_total_call_depth;
} vm_exec_ctx_t;

typedef struct {
    uint32_t setjmp_pc;
    uint32_t setjmp_dst;
    uint32_t saved_call_depth;
    size_t saved_region_top;
    vm_arena_mark_t saved_arena;
    bool armed;
} vm_exn_meta_t;

struct vm_frame {
    vm_frame_t *parent;
    vm_arena_mark_t entry_arena_mark;
    stag_vm_module_t *mod;
    const vm_func_t *fn;
    uint64_t *regs;
    uint64_t *shadow_slots;
    bool has_shadow;
    stag_exn_frame_t *exn_frames;
    vm_exn_meta_t *exn_meta;
    uint32_t *active_exns;
    uint32_t active_exn_count;
    size_t region_base;
    uint32_t resume_pc;
    uint32_t ret_dst;
    uint8_t has_ret_dst;
};

static bool vm_copy_call_args(vm_exec_ctx_t *ctx, const uint64_t *regs,
                              const uint32_t *arg_pool, uint32_t pool_off,
                              uint32_t argc, uint64_t **out) {
    uint64_t *buf = ctx->tail_args_inline;
    if (argc > 8u) {
        if (argc > ctx->tail_args_cap) {
            size_t abytes = 0;
            if (!checked_mul_size(argc, sizeof(uint64_t), &abytes)) return false;
            uint64_t *nb = realloc(ctx->tail_args, abytes);
            if (!nb) return false;
            ctx->tail_args = nb;
            ctx->tail_args_cap = argc;
        }
        buf = ctx->tail_args;
    }
    for (uint32_t k = 0; k < argc; ++k) {
        buf[k] = regs[arg_pool[pool_off + k]];
    }
    *out = buf;
    return true;
}

static inline bool vm_consume_fuel(vm_exec_ctx_t *ctx) {
    if (!ctx->fuel) return true;
    if (*ctx->fuel == 0) return false;
    --(*ctx->fuel);
    return true;
}

static bool vm_region_push(vm_exec_ctx_t *ctx, stag_region_mark_t mark) {
    if (ctx->region_top == ctx->region_cap) {
        size_t new_cap = ctx->region_cap ? ctx->region_cap * 2u : 16u;
        size_t bytes = 0;
        if (!checked_mul_size(new_cap, sizeof(stag_region_mark_t), &bytes)) return false;
        stag_region_mark_t *ns = realloc(ctx->region_stack, bytes);
        if (!ns) return false;
        ctx->region_stack = ns;
        ctx->region_cap = new_cap;
    }
    ctx->region_stack[ctx->region_top++] = mark;
    return true;
}

static inline void vm_set_reg(vm_frame_t *f, uint32_t r, uint64_t val) {
    f->regs[r] = val;
    uint32_t sw = f->fn->reg_to_shadow[r];
    if (sw != VM_NO_SHADOW_DESC) f->shadow_slots[sw] = val;
}

/* ============================================================================
 * Arithmetic, float & comparison helpers (zero UB under UBSan)
 * ============================================================================ */

static inline uint64_t width_mask(unsigned bytes) {
    switch (bytes) {
    case 1u: return UINT64_C(0xff);
    case 2u: return UINT64_C(0xffff);
    case 4u: return UINT64_C(0xffffffff);
    default: return UINT64_MAX;
    }
}

static inline int64_t sign_extend(uint64_t v, unsigned bytes) {
    switch (bytes) {
    case 1u: return (int64_t)(int8_t)(uint8_t)v;
    case 2u: return (int64_t)(int16_t)(uint16_t)v;
    case 4u: return (int64_t)(int32_t)(uint32_t)v;
    default: return (int64_t)v;
    }
}

static inline float bits_to_f32(uint64_t v) {
    uint32_t u = (uint32_t)v;
    float f = 0.0f;
    memcpy(&f, &u, sizeof f);
    return f;
}

static inline uint64_t f32_to_bits(float f) {
    uint32_t u = 0;
    memcpy(&u, &f, sizeof u);
    return (uint64_t)u;
}

static inline double bits_to_f64(uint64_t v) {
    double d = 0.0;
    memcpy(&d, &v, sizeof d);
    return d;
}

static inline uint64_t f64_to_bits(double d) {
    uint64_t u = 0;
    memcpy(&u, &d, sizeof u);
    return u;
}

static bool eval_binop(uint8_t op, unsigned bytes, uint64_t a, uint64_t b, uint64_t *out) {
    uint64_t mask = width_mask(bytes);
    uint64_t ua = a & mask;
    uint64_t ub = b & mask;
    unsigned bits = bytes * 8u;

    switch (op) {
    case BIN_ADD: *out = (ua + ub) & mask; return true;
    case BIN_SUB: *out = (ua - ub) & mask; return true;
    case BIN_MUL: *out = (ua * ub) & mask; return true;
    case BIN_SDIV: {
        int64_t sa = sign_extend(ua, bytes);
        int64_t sb = sign_extend(ub, bytes);
        if (sb == 0) return false;
        int64_t min_v = (bytes == 8u) ? INT64_MIN : -((int64_t)1 << (bits - 1u));
        if (sa == min_v && sb == -1) {
            *out = (uint64_t)sa & mask;
        } else {
            *out = (uint64_t)(sa / sb) & mask;
        }
        return true;
    }
    case BIN_SREM: {
        int64_t sa = sign_extend(ua, bytes);
        int64_t sb = sign_extend(ub, bytes);
        if (sb == 0) return false;
        if (sb == -1) {
            *out = 0u;
        } else {
            *out = (uint64_t)(sa % sb) & mask;
        }
        return true;
    }
    case BIN_UDIV:
        if (ub == 0) return false;
        *out = (ua / ub) & mask;
        return true;
    case BIN_UREM:
        if (ub == 0) return false;
        *out = (ua % ub) & mask;
        return true;
    case BIN_AND: *out = (ua & ub) & mask; return true;
    case BIN_OR:  *out = (ua | ub) & mask; return true;
    case BIN_XOR: *out = (ua ^ ub) & mask; return true;
    case BIN_SHL:
        *out = (ub >= bits) ? 0u : ((ua << (unsigned)ub) & mask);
        return true;
    case BIN_LSHR:
        *out = (ub >= bits) ? 0u : (ua >> (unsigned)ub);
        return true;
    case BIN_ASHR: {
        int64_t sa = sign_extend(ua, bytes);
        if (ub >= bits) {
            *out = sa < 0 ? mask : 0u;
        } else {
            unsigned sh = (unsigned)ub;
            uint64_t sbits = (uint64_t)sa;
            uint64_t r = (sa < 0 && sh > 0u)
                ? ((sbits >> sh) | (~UINT64_C(0) << (64u - sh)))
                : (sbits >> sh);
            *out = r & mask;
        }
        return true;
    }
    default:
        return false;
    }
}

static uint64_t eval_fbinop(uint8_t op, unsigned bytes, uint64_t a, uint64_t b) {
    if (bytes == 4u) {
        float fa = bits_to_f32(a), fb = bits_to_f32(b), fr = 0.0f;
        switch (op) {
        case FBIN_ADD: fr = fa + fb; break;
        case FBIN_SUB: fr = fa - fb; break;
        case FBIN_MUL: fr = fa * fb; break;
        case FBIN_DIV: fr = fa / fb; break;
        default: break;
        }
        return f32_to_bits(fr);
    } else {
        double da = bits_to_f64(a), db = bits_to_f64(b), dr = 0.0;
        switch (op) {
        case FBIN_ADD: dr = da + db; break;
        case FBIN_SUB: dr = da - db; break;
        case FBIN_MUL: dr = da * db; break;
        case FBIN_DIV: dr = da / db; break;
        default: break;
        }
        return f64_to_bits(dr);
    }
}

static uint64_t eval_icmp(uint8_t op, unsigned bytes, uint64_t a, uint64_t b) {
    uint64_t mask = width_mask(bytes);
    uint64_t ua = a & mask, ub = b & mask;
    switch (op) {
    case ICMP_EQ:  return ua == ub ? 1u : 0u;
    case ICMP_NE:  return ua != ub ? 1u : 0u;
    case ICMP_SLT: return sign_extend(ua, bytes) <  sign_extend(ub, bytes) ? 1u : 0u;
    case ICMP_SLE: return sign_extend(ua, bytes) <= sign_extend(ub, bytes) ? 1u : 0u;
    case ICMP_SGT: return sign_extend(ua, bytes) >  sign_extend(ub, bytes) ? 1u : 0u;
    case ICMP_SGE: return sign_extend(ua, bytes) >= sign_extend(ub, bytes) ? 1u : 0u;
    case ICMP_ULT: return ua <  ub ? 1u : 0u;
    case ICMP_ULE: return ua <= ub ? 1u : 0u;
    case ICMP_UGT: return ua >  ub ? 1u : 0u;
    case ICMP_UGE: return ua >= ub ? 1u : 0u;
    default: return 0u;
    }
}

static uint64_t eval_fcmp(uint8_t op, unsigned bytes, uint64_t a, uint64_t b) {
    double da = bytes == 4u ? (double)bits_to_f32(a) : bits_to_f64(a);
    double db = bytes == 4u ? (double)bits_to_f32(b) : bits_to_f64(b);
    bool ord = !isnan(da) && !isnan(db);
    switch (op) {
    case FCMP_OEQ: return ord && (da == db) ? 1u : 0u;
    case FCMP_ONE: return ord && (da != db) ? 1u : 0u;
    case FCMP_OLT: return ord && (da <  db) ? 1u : 0u;
    case FCMP_OLE: return ord && (da <= db) ? 1u : 0u;
    case FCMP_OGT: return ord && (da >  db) ? 1u : 0u;
    case FCMP_OGE: return ord && (da >= db) ? 1u : 0u;
    case FCMP_UNO: return !ord ? 1u : 0u;
    case FCMP_ORD: return ord ? 1u : 0u;
    default: return 0u;
    }
}

static uint64_t eval_cast(uint8_t op, uint8_t src_w, uint8_t dst_w, uint64_t a) {
    switch (op) {
    case CAST_TRUNC:
        return a & width_mask(dst_w);
    case CAST_ZEXT:
        return (a & width_mask(src_w)) & width_mask(dst_w);
    case CAST_SEXT:
        return (uint64_t)sign_extend(a, src_w) & width_mask(dst_w);
    case CAST_FPTOSI: {
        double d = src_w == 4u ? (double)bits_to_f32(a) : bits_to_f64(a);
        int64_t r;
        if (isnan(d)) r = 0;
        else if (d >= 9223372036854775808.0) r = INT64_MAX;
        else if (d < -9223372036854775808.0) r = INT64_MIN;
        else r = (int64_t)d;
        return (uint64_t)r & width_mask(dst_w);
    }
    case CAST_FPTOUI: {
        double d = src_w == 4u ? (double)bits_to_f32(a) : bits_to_f64(a);
        uint64_t r;
        if (isnan(d) || d < 0.0) r = 0u;
        else if (d >= 18446744073709551616.0) r = UINT64_MAX;
        else r = (uint64_t)d;
        return r & width_mask(dst_w);
    }
    case CAST_SITOFP: {
        int64_t s = sign_extend(a, src_w);
        return dst_w == 4u ? f32_to_bits((float)s) : f64_to_bits((double)s);
    }
    case CAST_UITOFP: {
        uint64_t u = a & width_mask(src_w);
        return dst_w == 4u ? f32_to_bits((float)u) : f64_to_bits((double)u);
    }
    case CAST_FPEXT:
        return f64_to_bits((double)bits_to_f32(a));
    case CAST_FPTRUNC:
        return f32_to_bits((float)bits_to_f64(a));
    case CAST_BITCAST:
        return a & width_mask(dst_w);
    case CAST_PTR_TO_INT:
    case CAST_INT_TO_PTR:
    case CAST_ADDR_SPACE_CAST:
        return a;
    default:
        return 0u;
    }
}

/* ============================================================================
 * External C FFI symbol resolution & exact-signature ABI dispatch
 * ============================================================================ */

static uint64_t vm_builtin_malloc(uint64_t n) {
    return (uint64_t)(uintptr_t)malloc((size_t)n);
}

static void vm_builtin_free(uint64_t p) {
    free((void *)(uintptr_t)p);
}

static void *vm_lookup_process_symbol(const char *name) {
#ifdef _WIN32
    HMODULE exe = GetModuleHandleW(NULL);
    if (exe) {
        FARPROC p = GetProcAddress(exe, name);
        if (p) {
            void *res = NULL;
            memcpy(&res, &p, sizeof res);
            return res;
        }
    }
    HANDLE proc = GetCurrentProcess();
    HMODULE stack_mods[128];
    HMODULE *mods = stack_mods;
    DWORD cap = (DWORD)sizeof(stack_mods);
    DWORD needed = 0;
    for (int attempt = 0; attempt < 4; ++attempt) {
        if (!K32EnumProcessModules(proc, mods, cap, &needed)) {
            if (mods != stack_mods) free(mods);
            return NULL;
        }
        if (needed <= cap || attempt == 3) break;
        HMODULE *grown = (HMODULE *)malloc(needed);
        if (!grown) {
            if (mods != stack_mods) free(mods);
            return NULL;
        }
        if (mods != stack_mods) free(mods);
        mods = grown;
        cap = needed;
    }
    DWORD used = needed < cap ? needed : cap;
    size_t count = (size_t)used / sizeof(HMODULE);
    void *found = NULL;
    for (size_t i = 0; i < count; ++i) {
        if (mods[i] == exe) continue;
        FARPROC p = GetProcAddress(mods[i], name);
        if (p) {
            memcpy(&found, &p, sizeof found);
            break;
        }
    }
    if (mods != stack_mods) free(mods);
    return found;
#else
    return dlsym(RTLD_DEFAULT, name);
#endif
}

static void *resolve_extern(stag_vm_module_t *mod, vm_extern_t *ex) {
    if (ex->resolved_ptr) return ex->resolved_ptr;
    for (size_t i = 0; i < mod->num_overrides; ++i) {
        if (strcmp(mod->overrides[i].name, ex->name) == 0) {
            ex->resolved_ptr = mod->overrides[i].fn_ptr;
            return ex->resolved_ptr;
        }
    }
    if (strcmp(ex->name, "malloc") == 0) {
        uint64_t (*fn)(uint64_t) = vm_builtin_malloc;
        memcpy(&ex->resolved_ptr, &fn, sizeof ex->resolved_ptr);
        return ex->resolved_ptr;
    }
    if (strcmp(ex->name, "free") == 0) {
        void (*fn)(uint64_t) = vm_builtin_free;
        memcpy(&ex->resolved_ptr, &fn, sizeof ex->resolved_ptr);
        return ex->resolved_ptr;
    }
    void *sym = vm_lookup_process_symbol(ex->name);
    if (sym) ex->resolved_ptr = sym;
    return sym;
}

/* Exact-ABI C FFI dispatch via explicit assembly trampoline (stag_vm_abi_call).
   Supports up to 8 GPR and 8 FPR arguments (up to 16 total) in any interleaving
   with zero C UB, matching Native_llvm parameter extension (Signed -> signext,
   Unsigned/Bool -> zeroext, Plain -> zero-extended narrow / full-width 64-bit). */
static stag_vm_status_t vm_invoke_c_abi(void *fn_ptr,
                                        const vm_extern_t *ex,
                                        const uint64_t *raw_args,
                                        uint64_t *ret_out) {
#if defined(_WIN32) && defined(__x86_64__)
    uint64_t slots[VM_MAX_EXTERN_GPRS + VM_MAX_EXTERN_FPRS] = {0};
#else
    uint64_t gprs[VM_MAX_EXTERN_GPRS] = {0};
    uint64_t fprs[VM_MAX_EXTERN_FPRS] = {0};
    uint8_t n_gpr = 0, n_fpr = 0;
#endif

    for (uint8_t i = 0; i < ex->num_params; ++i) {
        uint8_t abi = ex->param_abis[i];
        uint64_t v = raw_args[i];
        uint64_t val = 0u;
        bool is_fp = false;
        switch (abi) {
        case ABI_PLAIN_F32:
            val = (uint64_t)(uint32_t)v;
            is_fp = true;
            break;
        case ABI_PLAIN_F64:
            val = v;
            is_fp = true;
            break;
        case ABI_SIGNED_I8:
            val = (uint64_t)(int64_t)(int8_t)(uint8_t)v;
            break;
        case ABI_PLAIN_I8:
        case ABI_UNSIGNED_I8:
            val = (uint64_t)(uint8_t)v;
            break;
        case ABI_BOOL:
            val = (v & 0xffu) != 0u ? 1u : 0u;
            break;
        case ABI_SIGNED_I16:
            val = (uint64_t)(int64_t)(int16_t)(uint16_t)v;
            break;
        case ABI_PLAIN_I16:
        case ABI_UNSIGNED_I16:
            val = (uint64_t)(uint16_t)v;
            break;
        case ABI_PLAIN_I32:
            val = (uint64_t)(uint32_t)v;
            break;
        case ABI_PLAIN_I64:
        case ABI_PLAIN_PTR_RAW:
        case ABI_PLAIN_PTR_GC:
            val = v;
            break;
        default:
            return STAG_VM_ERR_RUNTIME;
        }
#if defined(_WIN32) && defined(__x86_64__)
        (void)is_fp;
        if (i >= VM_MAX_EXTERN_GPRS + VM_MAX_EXTERN_FPRS) return STAG_VM_ERR_RUNTIME;
        slots[i] = val;
#else
        if (is_fp) {
            if (n_fpr >= VM_MAX_EXTERN_FPRS) return STAG_VM_ERR_RUNTIME;
            fprs[n_fpr++] = val;
        } else {
            if (n_gpr >= VM_MAX_EXTERN_GPRS) return STAG_VM_ERR_RUNTIME;
            gprs[n_gpr++] = val;
        }
#endif
    }

    uint64_t ret_gpr = 0u;
    uint64_t ret_fpr = 0u;
#if defined(_WIN32) && defined(__x86_64__)
    stag_vm_abi_call(fn_ptr, slots, &ret_gpr, &ret_fpr);
#else
    stag_vm_abi_call(fn_ptr, gprs, fprs, &ret_gpr, &ret_fpr);
#endif

    switch (ex->ret_abi) {
    case ABI_NONE:
        *ret_out = 0u;
        return STAG_VM_OK;
    case ABI_PLAIN_F32:
        *ret_out = (uint64_t)(uint32_t)ret_fpr;
        return STAG_VM_OK;
    case ABI_PLAIN_F64:
        *ret_out = ret_fpr;
        return STAG_VM_OK;
    case ABI_PLAIN_I8:
    case ABI_UNSIGNED_I8:
    case ABI_SIGNED_I8:
        *ret_out = (uint64_t)(uint8_t)ret_gpr;
        return STAG_VM_OK;
    case ABI_BOOL:
        *ret_out = ((uint8_t)ret_gpr) != 0u ? 1u : 0u;
        return STAG_VM_OK;
    case ABI_PLAIN_I16:
    case ABI_UNSIGNED_I16:
    case ABI_SIGNED_I16:
        *ret_out = (uint64_t)(uint16_t)ret_gpr;
        return STAG_VM_OK;
    case ABI_PLAIN_I32:
        *ret_out = (uint64_t)(uint32_t)ret_gpr;
        return STAG_VM_OK;
    case ABI_PLAIN_I64:
    case ABI_PLAIN_PTR_RAW:
    case ABI_PLAIN_PTR_GC:
        *ret_out = ret_gpr;
        return STAG_VM_OK;
    default:
        return STAG_VM_ERR_RUNTIME;
    }
}

static VM_NOINLINE stag_vm_status_t vm_exec_extern_c_call(stag_vm_module_t *cur_mod,
                                                          stag_rt_t *rt,
                                                          vm_frame_t *f,
                                                          const vm_func_t *cur_fn,
                                                          vm_instr_t ins) {
    vm_extern_t *ex = &cur_mod->externs[ins.a];
    /* Validated at load time: <= VM_MAX_EXTERN_GPRS + VM_MAX_EXTERN_FPRS params. */
    uint64_t raw_args[VM_MAX_EXTERN_GPRS + VM_MAX_EXTERN_FPRS];
    for (uint32_t k = 0; k < ins.aux; ++k) {
        raw_args[k] = f->regs[cur_fn->arg_pool[ins.b + k]];
    }
    uint64_t rv = 0;
    if (ex->noalloc) {
        void *sym = resolve_extern(cur_mod, ex);
        if (!sym) return STAG_VM_ERR_UNRESOLVED_EXTERN;
        stag_vm_status_t est = vm_invoke_c_abi(sym, ex, raw_args, &rv);
        if (est == STAG_VM_OK && ins.sub == 1u) {
            vm_set_reg(f, ins.dst, rv);
        }
        return est;
    }
    /* Bracket with stag_rt_ffi_enter / stag_rt_ffi_leave, and store any
       returned GC pointer into its shadow slot BEFORE leaving FFI. */
    size_t ffi_mark = stag_rt_ffi_enter(rt);
    void *sym = resolve_extern(cur_mod, ex);
    if (!sym) {
        stag_rt_ffi_leave(rt, ffi_mark);
        return STAG_VM_ERR_UNRESOLVED_EXTERN;
    }
    stag_vm_status_t est = vm_invoke_c_abi(sym, ex, raw_args, &rv);
    if (est == STAG_VM_OK && ins.sub == 1u) {
        vm_set_reg(f, ins.dst, rv);
    }
    stag_rt_ffi_leave(rt, ffi_mark);
    return est;
}

/* ============================================================================
 * Indirect callee resolution (O(1) intra-module fast path + cross-module VM)
 * ============================================================================ */

typedef enum {
    VM_MATCH_NONE = 0,
    VM_MATCH_TIER0 = 1,
    VM_MATCH_TIERED_UP = 2
} vm_match_kind_t;

static inline void *vm_fn_native_target(const stag_vm_module_t *m, uint32_t fn_idx) {
    if (m->tier_targets && m->tier_targets[fn_idx]) {
        void *t = atomic_load_explicit(&m->tier_targets[fn_idx]->raw, memory_order_acquire);
        if (t) return t;
    }
    if (m->is_native[fn_idx]) return m->fn_code_ptrs[fn_idx];
    return NULL;
}

static vm_match_kind_t vm_match_in_module(stag_vm_module_t *m, void **callee_ptr_io,
                                          uint32_t *fn_idx_out) {
    void *callee_ptr = *callee_ptr_io;
    uint32_t idx = 0;
    if (vm_ptr_in_fn_entries(m, callee_ptr, &idx)) {
        *fn_idx_out = idx;
        void *nt = vm_fn_native_target(m, idx);
        if (nt) {
            *callee_ptr_io = nt;
            return VM_MATCH_TIERED_UP;
        }
        return VM_MATCH_TIER0;
    }
    if (vm_ptr_map_find(&m->custom_ptrs, (uintptr_t)callee_ptr, &idx)) {
        *fn_idx_out = idx;
        void *nt = vm_fn_native_target(m, idx);
        if (nt) {
            *callee_ptr_io = nt;
            return VM_MATCH_TIERED_UP;
        }
        return VM_MATCH_TIER0;
    }
    return VM_MATCH_NONE;
}

static VM_NOINLINE stag_vm_status_t vm_exec_runtime_call(stag_rt_t *rt,
                                                         vm_frame_t *f,
                                                         const vm_func_t *cur_fn,
                                                         vm_instr_t ins) {
    uint8_t has_dst = (uint8_t)(ins.aux >> 8);
    uint32_t s = ins.a;
    uint64_t a0 = 0, a1 = 0, a2 = 0;
    uint8_t argc = (uint8_t)(ins.aux & 0xffu);
    if (argc >= 1u) a0 = f->regs[cur_fn->arg_pool[s]];
    if (argc >= 2u) a1 = f->regs[cur_fn->arg_pool[s + 1u]];
    if (argc >= 3u) a2 = f->regs[cur_fn->arg_pool[s + 2u]];
    uint64_t rv = 0;
    switch (ins.sub) {
    case RT_MONOTONIC_NS:     rv = stag_rt_monotonic_ns(rt); break;
    case RT_SUITE_DIAGNOSTIC: stag_rt_suite_diagnostic(rt, (const void *)(uintptr_t)a0); break;
    case RT_COLLECT:          stag_rt_collect(rt); break;
    case RT_LIVE_WORDS:       rv = (uint64_t)stag_rt_live_words(rt); break;
    case RT_FRESH_TAG:        rv = (uint64_t)stag_rt_fresh_tag(rt); break;
    case RT_STRING_LEN:       rv = (uint64_t)stag_str_len((stag_str_t)a0); break;
    case RT_STRING_DATA:      rv = (uintptr_t)stag_str_data((stag_str_t)a0); break;
    case RT_STRING_NEW:       rv = (uint64_t)stag_rt_str_new(rt, (const uint8_t *)(uintptr_t)a0, (size_t)a1); break;
    case RT_PRINT_STRING:     stag_rt_print_string(rt, (stag_str_t)a0); break;
    case RT_PRINT_ENDLINE:    stag_rt_print_endline(rt, (stag_str_t)a0); break;
    case RT_PRERR_ENDLINE:    stag_rt_prerr_endline(rt, (stag_str_t)a0); break;
    case RT_PRINT_INT:        stag_rt_print_int(rt, (int64_t)a0); break;
    case RT_PRINT_CHAR:       stag_rt_print_char(rt, (uint8_t)a0); break;
    case RT_FLUSH:            stag_rt_flush(rt); break;
    case RT_READ_LINE:        rv = (uint64_t)stag_rt_read_line(rt); break;
    case RT_READ_FILE:        rv = (uint64_t)stag_rt_read_file(rt, (stag_str_t)a0); break;
    case RT_WRITE_FILE:       stag_rt_write_file(rt, (stag_str_t)a0, (stag_str_t)a1); break;
    case RT_ARGV:             rv = (uint64_t)stag_rt_argv(rt); break;
    case RT_EXIT:             stag_rt_exit(rt, (int64_t)a0);
    case RT_STRING_EQUAL:     rv = (uint64_t)stag_rt_string_equal(rt, (stag_str_t)a0, (stag_str_t)a1); break;
    case RT_STRING_COMPARE:   rv = (uint64_t)stag_rt_string_compare(rt, (stag_str_t)a0, (stag_str_t)a1); break;
    case RT_STRING_APPEND:    rv = (uint64_t)stag_rt_string_append(rt, (stag_str_t)a0, (stag_str_t)a1); break;
    case RT_STRING_SUB:       rv = (uint64_t)stag_rt_string_sub(rt, (stag_str_t)a0, (int64_t)a1, (int64_t)a2); break;
    case RT_STRING_CONCAT:    rv = (uint64_t)stag_rt_string_concat(rt, (stag_str_t)a0, (stag_str_t)a1); break;
    case RT_INT_TO_STRING:    rv = (uint64_t)stag_rt_int_to_string(rt, (int64_t)a0); break;
    case RT_CHAR_TO_STRING:   rv = (uint64_t)stag_rt_char_to_string(rt, (uint8_t)a0); break;
    case RT_CHAR_OF_CODE:     rv = (uint64_t)stag_rt_char_of_code(rt, (int64_t)a0); break;
    case RT_INT_DIV:          rv = (uint64_t)stag_rt_int_div(rt, (int64_t)a0, (int64_t)a1); break;
    case RT_INT_REM:          rv = (uint64_t)stag_rt_int_rem(rt, (int64_t)a0, (int64_t)a1); break;
    case RT_INVALID:          stag_rt_invalid(rt, (stag_str_t)a0);
    case RT_STRING_OF_CHAR_ARRAY: rv = (uint64_t)stag_rt_string_of_char_array(rt, a0, (int64_t)a1, (int64_t)a2); break;
    case RT_STRING_TO_CHAR_ARRAY: rv = stag_rt_string_to_char_array(rt, (stag_str_t)a0); break;
    default:
        return STAG_VM_ERR_RUNTIME;
    }
    if (has_dst) vm_set_reg(f, ins.dst, rv);
    return STAG_VM_OK;
}

static VM_NOINLINE vm_match_kind_t vm_resolve_callee(stag_vm_module_t *cur_mod, void **callee_ptr_io,
                                                     stag_vm_module_t **mod_out, uint32_t *fn_idx_out) {
    if (!callee_ptr_io || !*callee_ptr_io) return VM_MATCH_NONE;
    vm_match_kind_t mk = vm_match_in_module(cur_mod, callee_ptr_io, fn_idx_out);
    if (mk != VM_MATCH_NONE) {
        *mod_out = cur_mod;
        return mk;
    }
    stag_mutex_lock(&vm_modules_mu);
    for (stag_vm_module_t *m = cur_mod->rt->vm_modules; m; m = m->list_next) {
        if (m == cur_mod) continue;
        mk = vm_match_in_module(m, callee_ptr_io, fn_idx_out);
        if (mk != VM_MATCH_NONE) {
            *mod_out = m;
            break;
        }
    }
    stag_mutex_unlock(&vm_modules_mu);
    return mk;
}

static inline bool vm_exn_top_armed(const vm_frame_t *f) {
    if (f->active_exn_count == 0u) return true;
    uint32_t top_slot = f->active_exns[f->active_exn_count - 1u];
    return f->exn_meta[top_slot].armed;
}

/* ============================================================================
 * Core bytecode interpreter loop (fully iterative calls & tail calls, O(1) C stack)
 * ============================================================================ */

static stag_vm_status_t vm_exec(vm_exec_ctx_t *const ctx,
                                stag_vm_module_t *init_mod,
                                uint32_t init_fn_idx,
                                uint32_t init_argc,
                                const uint64_t *init_args,
                                uint64_t *const ret_out) {
    vm_frame_t *next_parent = NULL;
    vm_arena_mark_t next_entry_mark = vm_arena_mark(&ctx->arena);
    stag_vm_module_t *next_mod = init_mod;
    uint32_t next_fn_idx = init_fn_idx;
    uint32_t next_argc = init_argc;
    const uint64_t *next_args = init_args;

    ctx->cur_frame = NULL;
    ctx->call_depth = 1u;
    ctx->rt->vm_total_call_depth = ctx->base_total_call_depth + 1u;

    stag_vm_status_t status = STAG_VM_OK;
    stag_rt_t *rt = ctx->rt;
    vm_frame_t *f = NULL;
    stag_vm_module_t *cur_mod = NULL;
    const vm_func_t *cur_fn = NULL;
    const vm_instr_t *code = NULL;
    uint32_t code_len = 0;
    uint64_t *regs = NULL;
    const uint32_t *reg_to_shadow = NULL;
    uint64_t *shadow_slots = NULL;
    uint32_t pc = 0;

enter_frame:
    cur_mod = next_mod;
    cur_fn = &cur_mod->fns[next_fn_idx];
    rt = ctx->rt;

    if (next_argc != cur_fn->num_params) {
        status = STAG_VM_ERR_RUNTIME;
        vm_arena_restore(&ctx->arena, next_entry_mark);
        goto unwind;
    }

    if (cur_mod->tier_calls && cur_mod->tier_calls[next_fn_idx]) {
        atomic_fetch_add_explicit(&cur_mod->tier_calls[next_fn_idx]->raw, 1u, memory_order_relaxed);
    }

    f = vm_arena_alloc(&ctx->arena, sizeof *f, 16u);
    if (!f) {
        status = STAG_VM_ERR_OOM;
        vm_arena_restore(&ctx->arena, next_entry_mark);
        goto unwind;
    }
    memset(f, 0, sizeof *f);
    f->parent = next_parent;
    f->entry_arena_mark = next_entry_mark;
    f->mod = cur_mod;
    f->fn = cur_fn;
    f->region_base = ctx->region_top;

    if (cur_fn->num_regs > 0) {
        size_t rbytes = 0;
        if (!checked_mul_size(cur_fn->num_regs, sizeof(uint64_t), &rbytes)) {
            status = STAG_VM_ERR_OOM;
            vm_arena_restore(&ctx->arena, next_entry_mark);
            goto unwind;
        }
        f->regs = vm_arena_alloc(&ctx->arena, rbytes, 8u);
        if (!f->regs) {
            status = STAG_VM_ERR_OOM;
            vm_arena_restore(&ctx->arena, next_entry_mark);
            goto unwind;
        }
        memset(f->regs, 0, rbytes);
    }
    if (cur_fn->num_exn_slots > 0) {
        size_t ebytes = 0, mbytes = 0, abytes = 0;
        if (!checked_mul_size(cur_fn->num_exn_slots, sizeof(stag_exn_frame_t), &ebytes) ||
            !checked_mul_size(cur_fn->num_exn_slots, sizeof(vm_exn_meta_t), &mbytes) ||
            !checked_mul_size(cur_fn->num_exn_slots, sizeof(uint32_t), &abytes)) {
            status = STAG_VM_ERR_OOM;
            vm_arena_restore(&ctx->arena, next_entry_mark);
            goto unwind;
        }
        f->exn_frames = vm_arena_alloc(&ctx->arena, ebytes, STAG_EXN_FRAME_ALIGN);
        f->exn_meta = vm_arena_alloc(&ctx->arena, mbytes, 8u);
        f->active_exns = vm_arena_alloc(&ctx->arena, abytes, 4u);
        if (!f->exn_frames || !f->exn_meta || !f->active_exns) {
            status = STAG_VM_ERR_OOM;
            vm_arena_restore(&ctx->arena, next_entry_mark);
            goto unwind;
        }
        memset(f->exn_meta, 0, mbytes);
    }

    /* Shadow frame lifetime invariant: push BEFORE any instruction (and hence
       before any Region_enter) and populate rooted parameters immediately. */
    if (cur_fn->shadow_desc_idx != VM_NO_SHADOW_DESC) {
        f->shadow_slots = stag_rt_shadow_push(rt, cur_mod->type_descs[cur_fn->shadow_desc_idx]);
        f->has_shadow = true;
    }
    for (uint32_t p = 0; p < next_argc; ++p) {
        vm_set_reg(f, p, next_args[p]);
    }

    ctx->cur_frame = f;
    code = cur_fn->code;
    code_len = cur_fn->code_len;
    regs = f->regs;
    reg_to_shadow = cur_fn->reg_to_shadow;
    shadow_slots = f->shadow_slots;
    pc = 0;

#define SET_REG(R, V) \
    do { \
        uint32_t r__ = (R); \
        uint64_t v__ = (V); \
        regs[r__] = v__; \
        uint32_t sw__ = reg_to_shadow[r__]; \
        if (sw__ != VM_NO_SHADOW_DESC) shadow_slots[sw__] = v__; \
    } while (0)

    for (;;) {
        if (pc >= code_len) {
            status = STAG_VM_ERR_RUNTIME;
            goto unwind;
        }
        const vm_instr_t ins = code[pc];
        switch (ins.op) {
            case OP_MOV:
                SET_REG(ins.dst, regs[ins.a]);
                pc++;
                break;

            case OP_CONST32:
                SET_REG(ins.dst, (uint64_t)ins.a);
                pc++;
                break;

            case OP_CONST64:
                SET_REG(ins.dst, cur_fn->consts[ins.a]);
                pc++;
                break;

            case OP_STATIC_ADDR:
                SET_REG(ins.dst, (uintptr_t)cur_mod->static_ptrs[ins.a]);
                pc++;
                break;

            case OP_FN_ADDR:
                SET_REG(ins.dst, (uintptr_t)cur_mod->fn_code_ptrs[ins.a]);
                pc++;
                break;

            case OP_GLOBAL_ADDR:
                SET_REG(ins.dst, (uintptr_t)cur_mod->globals[ins.a].mem);
                pc++;
                break;

            case OP_EXN_TAG:
                SET_REG(ins.dst, (uint64_t)cur_mod->exn_tags[ins.a]);
                pc++;
                break;

            case OP_STACK_SLOT_ADDR: {
                const vm_stack_slot_t *sl = &cur_fn->stack_slots[ins.a];
                uintptr_t addr = (uintptr_t)&shadow_slots[sl->word_offset];
                if (sl->align > 8u) {
                    uintptr_t al = (uintptr_t)sl->align;
                    addr = (addr + (al - 1u)) & ~(al - 1u);
                }
                SET_REG(ins.dst, (uint64_t)addr);
                pc++;
                break;
            }

            case OP_EXN_SLOT_ADDR:
                SET_REG(ins.dst, (uintptr_t)&f->exn_frames[ins.a]);
                pc++;
                break;

            case OP_BINOP: {
                uint64_t res = 0;
                if (!eval_binop(ins.sub, ins.aux, regs[ins.a], regs[ins.b], &res)) {
                    status = STAG_VM_ERR_RUNTIME;
                    goto unwind;
                }
                SET_REG(ins.dst, res);
                pc++;
                break;
            }

            case OP_FBINOP:
                SET_REG(ins.dst, eval_fbinop(ins.sub, ins.aux, regs[ins.a], regs[ins.b]));
                pc++;
                break;

            case OP_ICMP:
                SET_REG(ins.dst, eval_icmp(ins.sub, ins.aux, regs[ins.a], regs[ins.b]));
                pc++;
                break;

            case OP_FCMP:
                SET_REG(ins.dst, eval_fcmp(ins.sub, ins.aux, regs[ins.a], regs[ins.b]));
                pc++;
                break;

            case OP_UNARY: {
                uint64_t va = regs[ins.a];
                uint64_t res = 0;
                if (ins.sub == UNARY_NEG) {
                    res = (UINT64_C(0) - va) & width_mask(ins.aux);
                } else if (ins.sub == UNARY_NOT) {
                    res = (~va) & width_mask(ins.aux);
                } else {
                    res = ins.aux == 4u
                        ? ((va ^ UINT64_C(0x80000000)) & UINT64_C(0xffffffff))
                        : (va ^ UINT64_C(0x8000000000000000));
                }
                SET_REG(ins.dst, res);
                pc++;
                break;
            }

            case OP_CAST: {
                uint8_t src_w = (uint8_t)(ins.aux >> 8);
                uint8_t dst_w = (uint8_t)(ins.aux & 0xffu);
                SET_REG(ins.dst, eval_cast(ins.sub, src_w, dst_w, regs[ins.a]));
                pc++;
                break;
            }

            case OP_PTR_ADD:
                SET_REG(ins.dst, (uint64_t)((uintptr_t)regs[ins.a] + (uintptr_t)regs[ins.b]));
                pc++;
                break;

            case OP_LOAD: {
                int64_t off = ins.aux == 0u ? (int64_t)(int32_t)ins.b : (int64_t)cur_fn->consts[ins.b];
                uintptr_t addr = (uintptr_t)regs[ins.a] + (uintptr_t)(intptr_t)off;
                const void *p = (const void *)addr;
                uint64_t val = 0;
                if (ins.sub == 1u) {
                    uint8_t x = 0; memcpy(&x, p, 1u); val = x;
                } else if (ins.sub == 2u) {
                    uint16_t x = 0; memcpy(&x, p, 2u); val = x;
                } else if (ins.sub == 4u) {
                    uint32_t x = 0; memcpy(&x, p, 4u); val = x;
                } else {
                    uint64_t x = 0; memcpy(&x, p, 8u); val = x;
                }
                SET_REG(ins.dst, val);
                pc++;
                break;
            }

            case OP_STORE: {
                int64_t off = ins.aux == 0u ? (int64_t)(int32_t)ins.b : (int64_t)cur_fn->consts[ins.b];
                uintptr_t addr = (uintptr_t)regs[ins.a] + (uintptr_t)(intptr_t)off;
                void *p = (void *)addr;
                uint64_t val = regs[ins.dst];
                if (ins.sub == 1u) {
                    uint8_t x = (uint8_t)val; memcpy(p, &x, 1u);
                } else if (ins.sub == 2u) {
                    uint16_t x = (uint16_t)val; memcpy(p, &x, 2u);
                } else if (ins.sub == 4u) {
                    uint32_t x = (uint32_t)val; memcpy(p, &x, 4u);
                } else {
                    memcpy(p, &val, 8u);
                }
                pc++;
                break;
            }

            case OP_MEMCPY: {
                size_t n = (size_t)regs[ins.b];
                if (n > 0) {
                    memmove((void *)(uintptr_t)regs[ins.dst],
                            (const void *)(uintptr_t)regs[ins.a], n);
                }
                pc++;
                break;
            }

            case OP_MEMZERO: {
                size_t n = (size_t)regs[ins.b];
                if (n > 0) memset((void *)(uintptr_t)regs[ins.a], 0, n);
                pc++;
                break;
            }

            case OP_GC_ALLOC:
                SET_REG(ins.dst, (uintptr_t)stag_rt_gc_alloc(rt, regs[ins.a]));
                pc++;
                break;

            case OP_GC_ALLOC_FIXED: {
                uint64_t h = stag_header_fixed(cur_mod->type_descs[ins.a]);
                SET_REG(ins.dst, (uintptr_t)stag_rt_gc_alloc(rt, h));
                pc++;
                break;
            }

            case OP_GC_ALLOC_ARRAY: {
                const stag_array_desc_t *d = cur_mod->array_descs[ins.a];
                SET_REG(ins.dst, (uintptr_t)stag_rt_gc_alloc_array(rt, d, (size_t)regs[ins.b]));
                pc++;
                break;
            }

            case OP_REGION_ENTER: {
                stag_region_mark_t m = stag_rt_region_enter(rt);
                if (!vm_region_push(ctx, m)) {
                    stag_rt_region_exit(rt, m);
                    status = STAG_VM_ERR_OOM;
                    goto unwind;
                }
                SET_REG(ins.dst, m);
                pc++;
                break;
            }

            case OP_REGION_EXIT: {
                stag_region_mark_t m = regs[ins.a];
                size_t min_top = f->region_base;
                if (f->active_exn_count > 0u) {
                    uint32_t top_slot = f->active_exns[f->active_exn_count - 1u];
                    if (f->exn_meta[top_slot].saved_region_top > min_top) {
                        min_top = f->exn_meta[top_slot].saved_region_top;
                    }
                }
                if (ctx->region_top <= min_top ||
                    ctx->region_stack[ctx->region_top - 1u] != m) {
                    status = STAG_VM_ERR_RUNTIME;
                    goto unwind;
                }
                --ctx->region_top;
                stag_rt_region_exit(rt, m);
                pc++;
                break;
            }

            case OP_REGION_CURRENT:
                SET_REG(ins.dst, stag_rt_region_current(rt));
                pc++;
                break;

            case OP_REGION_SET:
                SET_REG(ins.dst, stag_rt_region_set(rt, regs[ins.a]));
                pc++;
                break;

            case OP_REGION_ALLOC:
                SET_REG(ins.dst, (uintptr_t)stag_rt_region_alloc_in(rt, regs[ins.a], regs[ins.b], 0u));
                pc++;
                break;

            case OP_REGION_ALLOC_FIXED: {
                uint64_t h = stag_header_fixed(cur_mod->type_descs[ins.b]);
                SET_REG(ins.dst, (uintptr_t)stag_rt_region_alloc_in(rt, regs[ins.a], h, 0u));
                pc++;
                break;
            }

            case OP_REGION_ALLOC_ARRAY: {
                uint32_t m_reg = cur_fn->arg_pool[ins.a];
                uint32_t cap_reg = cur_fn->arg_pool[ins.a + 1u];
                uint64_t h = stag_header_array(cur_mod->array_descs[ins.b]);
                void *p = stag_rt_region_alloc_in(rt, regs[m_reg], h, (size_t)regs[cap_reg]);
                SET_REG(ins.dst, (uintptr_t)p);
                pc++;
                break;
            }

            case OP_CHECKPOINT:
                if (cur_mod->checkpoint_hook) {
                    cur_mod->checkpoint_hook(cur_mod->checkpoint_ctx, (int64_t)regs[ins.a]);
                }
                pc++;
                break;

            case OP_DIRECT_CALL: {
                if (!vm_consume_fuel(ctx)) { status = STAG_VM_OUT_OF_FUEL; goto unwind; }
                if (!vm_exn_top_armed(f)) { status = STAG_VM_ERR_RUNTIME; goto unwind; }
                uint32_t argc = ins.aux;
                uint64_t *call_args = NULL;
                if (!vm_copy_call_args(ctx, regs, cur_fn->arg_pool, ins.b, argc, &call_args)) {
                    status = STAG_VM_ERR_OOM;
                    goto unwind;
                }
                void *native_target = vm_fn_native_target(cur_mod, ins.a);
                if (native_target) {
                    const vm_func_t *cf = &cur_mod->fns[ins.a];
                    uint64_t rv = 0;
                    stag_vm_status_t cst;
                    if (cur_mod->native_call_hook) {
                        cst = cur_mod->native_call_hook(cur_mod->native_call_ctx, rt,
                                                        native_target,
                                                        argc, call_args,
                                                        cf->param_tys, cf->ret_ty, &rv);
                    } else {
                        cst = STAG_VM_ERR_RUNTIME;
                    }
                    if (cst != STAG_VM_OK) { status = cst; goto unwind; }
                    if (ins.sub == 1u) SET_REG(ins.dst, rv);
                    pc++;
                    break;
                }
                if (rt->vm_total_call_depth >= VM_MAX_CALL_DEPTH) {
                    status = STAG_VM_ERR_STACK_OVERFLOW;
                    goto unwind;
                }
                f->resume_pc = pc + 1u;
                f->has_ret_dst = ins.sub;
                f->ret_dst = ins.dst;
                next_parent = f;
                next_entry_mark = vm_arena_mark(&ctx->arena);
                next_mod = cur_mod;
                next_fn_idx = ins.a;
                next_argc = argc;
                next_args = call_args;
                ctx->call_depth++;
                rt->vm_total_call_depth = ctx->base_total_call_depth + ctx->call_depth;
                goto enter_frame;
            }

            case OP_INDIRECT_CALL: {
                if (!vm_consume_fuel(ctx)) { status = STAG_VM_OUT_OF_FUEL; goto unwind; }
                if (!vm_exn_top_armed(f)) { status = STAG_VM_ERR_RUNTIME; goto unwind; }
                void *callee_ptr = (void *)(uintptr_t)regs[ins.a];
                if (!callee_ptr) { status = STAG_VM_ERR_RUNTIME; goto unwind; }
                uint32_t argc = ins.aux;
                bool has_dst = (ins.sub & VM_INDIRECT_HAS_DST_BIT) != 0u;
                uint8_t ret_ty = (uint8_t)(ins.sub & VM_INDIRECT_RET_TY_MASK);
                const uint8_t *arg_tys = argc > 0u ? &cur_fn->arg_ty_pool[ins.b] : NULL;
                uint64_t *call_args = NULL;
                if (!vm_copy_call_args(ctx, regs, cur_fn->arg_pool, ins.b, argc, &call_args)) {
                    status = STAG_VM_ERR_OOM;
                    goto unwind;
                }
                stag_vm_module_t *target_mod = NULL;
                uint32_t target_fn_idx = 0;
                vm_match_kind_t mk = vm_resolve_callee(cur_mod, &callee_ptr, &target_mod, &target_fn_idx);
                if (mk != VM_MATCH_NONE) {
                    const vm_func_t *tf = &target_mod->fns[target_fn_idx];
                    if (argc != tf->num_params || ret_ty != tf->ret_ty ||
                        (argc > 0u && memcmp(arg_tys, tf->param_tys, argc) != 0)) {
                        status = STAG_VM_ERR_RUNTIME;
                        goto unwind;
                    }
                }
                if (mk == VM_MATCH_TIER0) {
                    if (rt->vm_total_call_depth >= VM_MAX_CALL_DEPTH) {
                        status = STAG_VM_ERR_STACK_OVERFLOW;
                        goto unwind;
                    }
                    f->resume_pc = pc + 1u;
                    f->has_ret_dst = has_dst ? 1u : 0u;
                    f->ret_dst = ins.dst;
                    next_parent = f;
                    next_entry_mark = vm_arena_mark(&ctx->arena);
                    next_mod = target_mod;
                    next_fn_idx = target_fn_idx;
                    next_argc = argc;
                    next_args = call_args;
                    ctx->call_depth++;
                    rt->vm_total_call_depth = ctx->base_total_call_depth + ctx->call_depth;
                    goto enter_frame;
                }
                uint64_t rv = 0;
                stag_vm_status_t cst;
                if (cur_mod->native_call_hook) {
                    cst = cur_mod->native_call_hook(cur_mod->native_call_ctx, rt, callee_ptr,
                                                    argc, call_args, arg_tys, ret_ty, &rv);
                } else {
                    cst = STAG_VM_ERR_RUNTIME;
                }
                if (cst != STAG_VM_OK) { status = cst; goto unwind; }
                if (has_dst) SET_REG(ins.dst, rv);
                pc++;
                break;
            }

            case OP_RUNTIME_CALL: {
                if (!vm_exn_top_armed(f)) { status = STAG_VM_ERR_RUNTIME; goto unwind; }
                stag_vm_status_t rst = vm_exec_runtime_call(rt, f, cur_fn, ins);
                if (rst != STAG_VM_OK) { status = rst; goto unwind; }
                pc++;
                break;
            }

            case OP_EXTERN_C_CALL: {
                if (!vm_exn_top_armed(f)) { status = STAG_VM_ERR_RUNTIME; goto unwind; }
                stag_vm_status_t est = vm_exec_extern_c_call(cur_mod, rt, f, cur_fn, ins);
                if (est != STAG_VM_OK) { status = est; goto unwind; }
                pc++;
                break;
            }

            case OP_EXN_PUSH: {
                uint32_t slot = ins.a;
                for (uint32_t k = 0; k < f->active_exn_count; ++k) {
                    if (f->active_exns[k] == slot) {
                        status = STAG_VM_ERR_RUNTIME;
                        goto unwind;
                    }
                }
                if (f->active_exn_count >= cur_fn->num_exn_slots) {
                    status = STAG_VM_ERR_RUNTIME;
                    goto unwind;
                }
                f->exn_meta[slot].armed = false;
                f->exn_meta[slot].saved_region_top = ctx->region_top;
                f->active_exns[f->active_exn_count++] = slot;
                stag_rt_exn_push(rt, &f->exn_frames[slot]);
                pc++;
                break;
            }

            case OP_EXN_POP: {
                uint32_t slot = ins.a;
                if (f->active_exn_count == 0 ||
                    f->active_exns[f->active_exn_count - 1u] != slot ||
                    !f->exn_meta[slot].armed) {
                    status = STAG_VM_ERR_RUNTIME;
                    goto unwind;
                }
                f->exn_meta[slot].armed = false;
                --f->active_exn_count;
                stag_rt_exn_pop(rt, &f->exn_frames[slot]);
                pc++;
                break;
            }

            case OP_EXN_SETJMP: {
                uint32_t slot = ins.a;
                if (f->active_exn_count == 0 ||
                    f->active_exns[f->active_exn_count - 1u] != slot ||
                    f->exn_meta[slot].armed) {
                    status = STAG_VM_ERR_RUNTIME;
                    goto unwind;
                }
                f->exn_meta[slot].setjmp_pc = pc;
                f->exn_meta[slot].setjmp_dst = ins.dst;
                f->exn_meta[slot].saved_call_depth = ctx->call_depth;
                f->exn_meta[slot].saved_arena = vm_arena_mark(&ctx->arena);
                f->exn_meta[slot].armed = true;
                int sj = STAG_SETJMP(f->exn_frames[slot].state.env);
                if (sj == 0) {
                    SET_REG(ins.dst, 0u);
                    pc++;
                } else {
                    /* Reload all locals strictly from heap-allocated ctx->cur_frame
                       so nothing modified between _setjmp and _longjmp is read.
                       Walk down from ctx->cur_frame to the innermost frame with an
                       active handler (which owns the frame popped by stag_rt_raise). */
                    vm_frame_t *cf = ctx->cur_frame;
                    while (cf && cf->active_exn_count == 0u) cf = cf->parent;
                    if (!cf) {
                        status = STAG_VM_ERR_RUNTIME;
                        goto unwind;
                    }
                    ctx->cur_frame = cf;
                    f = cf;
                    rt = ctx->rt;
                    cur_mod = f->mod;
                    cur_fn = f->fn;
                    code = cur_fn->code;
                    code_len = cur_fn->code_len;
                    regs = f->regs;
                    reg_to_shadow = cur_fn->reg_to_shadow;
                    shadow_slots = f->shadow_slots;
                    uint32_t caught_slot = f->active_exns[--f->active_exn_count];
                    vm_exn_meta_t *meta = &f->exn_meta[caught_slot];
                    meta->armed = false;
                    vm_arena_restore(&ctx->arena, meta->saved_arena);
                    ctx->region_top = meta->saved_region_top;
                    ctx->call_depth = meta->saved_call_depth;
                    rt->vm_total_call_depth = ctx->base_total_call_depth + ctx->call_depth;
                    SET_REG(meta->setjmp_dst, (uint64_t)(uint32_t)sj);
                    pc = meta->setjmp_pc + 1u;
                }
                break;
            }

            case OP_TAKE_PENDING_EXN:
                SET_REG(ins.dst, (uintptr_t)stag_rt_take_exn(rt));
                pc++;
                break;

            case OP_OPAQUE:
                pc++;
                break;

            case OP_JMP:
                if (!vm_consume_fuel(ctx)) { status = STAG_VM_OUT_OF_FUEL; goto unwind; }
                pc = ins.a;
                break;

            case OP_BR:
                if (!vm_consume_fuel(ctx)) { status = STAG_VM_OUT_OF_FUEL; goto unwind; }
                pc = ((regs[ins.dst] & 0xffu) != 0u) ? ins.a : ins.b;
                break;

            case OP_SWITCH: {
                if (!vm_consume_fuel(ctx)) { status = STAG_VM_OUT_OF_FUEL; goto unwind; }
                const vm_switch_t *sw = &cur_fn->switches[ins.b];
                uint64_t key = regs[ins.a] & width_mask(sw->width);
                uint32_t target = sw->default_pc;
                for (uint32_t ci = 0; ci < sw->num_cases; ++ci) {
                    if (sw->cases[ci].key == key) {
                        target = sw->cases[ci].target_pc;
                        break;
                    }
                }
                pc = target;
                break;
            }

            case OP_RET: {
                if (f->active_exn_count != 0 || ctx->region_top != f->region_base) {
                    status = STAG_VM_ERR_RUNTIME;
                    goto unwind;
                }
                uint64_t rv = ins.sub == 1u ? regs[ins.a] : 0u;
                if (f->has_shadow) {
                    stag_rt_shadow_pop(rt);
                    f->has_shadow = false;
                }
                vm_frame_t *parent = f->parent;
                vm_arena_mark_t emark = f->entry_arena_mark;
                ctx->cur_frame = parent;
                vm_arena_restore(&ctx->arena, emark);
                --ctx->call_depth;
                rt->vm_total_call_depth = ctx->base_total_call_depth + ctx->call_depth;
                if (!parent) {
                    if (ret_out) *ret_out = rv;
                    return STAG_VM_OK;
                }
                f = parent;
                cur_mod = f->mod;
                cur_fn = f->fn;
                code = cur_fn->code;
                code_len = cur_fn->code_len;
                regs = f->regs;
                reg_to_shadow = cur_fn->reg_to_shadow;
                shadow_slots = f->shadow_slots;
                if (f->has_ret_dst) SET_REG(f->ret_dst, rv);
                pc = f->resume_pc;
                break;
            }

            case OP_TAIL_CALL_DIRECT:
            case OP_TAIL_CALL_INDIRECT: {
                if (!vm_consume_fuel(ctx)) { status = STAG_VM_OUT_OF_FUEL; goto unwind; }
                if (f->active_exn_count != 0 || ctx->region_top != f->region_base) {
                    status = STAG_VM_ERR_RUNTIME;
                    goto unwind;
                }
                uint32_t argc = ins.aux;
                uint64_t *targs = NULL;
                if (!vm_copy_call_args(ctx, regs, cur_fn->arg_pool, ins.b, argc, &targs)) {
                    status = STAG_VM_ERR_OOM;
                    goto unwind;
                }

                stag_vm_module_t *target_mod = cur_mod;
                uint32_t target_fn_idx = ins.a;
                bool call_native = false;
                void *native_callee_ptr = NULL;
                const uint8_t *t_arg_tys = argc > 0u ? &cur_fn->arg_ty_pool[ins.b] : NULL;
                if (ins.op == OP_TAIL_CALL_DIRECT) {
                    void *nt = vm_fn_native_target(cur_mod, ins.a);
                    if (nt) {
                        call_native = true;
                        native_callee_ptr = nt;
                        t_arg_tys = cur_mod->fns[ins.a].param_tys;
                    }
                } else {
                    void *callee_ptr = (void *)(uintptr_t)regs[ins.a];
                    if (!callee_ptr) {
                        status = STAG_VM_ERR_RUNTIME;
                        goto unwind;
                    }
                    vm_match_kind_t mk = vm_resolve_callee(cur_mod, &callee_ptr, &target_mod, &target_fn_idx);
                    if (mk != VM_MATCH_NONE) {
                        const vm_func_t *tf = &target_mod->fns[target_fn_idx];
                        if (argc != tf->num_params || tf->ret_ty != cur_fn->ret_ty ||
                            (argc > 0u && memcmp(t_arg_tys, tf->param_tys, argc) != 0)) {
                            status = STAG_VM_ERR_RUNTIME;
                            goto unwind;
                        }
                    }
                    if (mk != VM_MATCH_TIER0) {
                        call_native = true;
                        native_callee_ptr = callee_ptr;
                    }
                }

                if (call_native) {
                    if (cur_mod->native_call_hook) {
                        /* Pop current shadow frame before tail-calling native hook.
                           Keep rt->vm_total_call_depth live across hook(...) so
                           alternating VM <-> Native tail recursion is strictly bounded. */
                        uint8_t t_ret_ty = cur_fn->ret_ty;
                        stag_vm_native_call_fn hook = cur_mod->native_call_hook;
                        void *hctx = cur_mod->native_call_ctx;
                        if (f->has_shadow) {
                            stag_rt_shadow_pop(rt);
                            f->has_shadow = false;
                        }
                        vm_frame_t *parent = f->parent;
                        vm_arena_mark_t emark = f->entry_arena_mark;
                        ctx->cur_frame = parent;
                        vm_arena_restore(&ctx->arena, emark);
                        uint64_t rv = 0;
                        stag_vm_status_t nst = hook(hctx, rt, native_callee_ptr,
                                                    argc, targs, t_arg_tys, t_ret_ty, &rv);
                        --ctx->call_depth;
                        rt->vm_total_call_depth = ctx->base_total_call_depth + ctx->call_depth;
                        if (nst != STAG_VM_OK) {
                            status = nst;
                            goto unwind;
                        }
                        if (!parent) {
                            if (ret_out) *ret_out = rv;
                            return STAG_VM_OK;
                        }
                        f = parent;
                        cur_mod = f->mod;
                        cur_fn = f->fn;
                        code = cur_fn->code;
                        code_len = cur_fn->code_len;
                        regs = f->regs;
                        reg_to_shadow = cur_fn->reg_to_shadow;
                        shadow_slots = f->shadow_slots;
                        if (f->has_ret_dst) SET_REG(f->ret_dst, rv);
                        pc = f->resume_pc;
                        break;
                    }
                    status = STAG_VM_ERR_RUNTIME;
                    goto unwind;
                }

                /* Pop current shadow frame BEFORE transitioning to tail callee. */
                if (f->has_shadow) {
                    stag_rt_shadow_pop(rt);
                    f->has_shadow = false;
                }
                next_parent = f->parent;
                next_entry_mark = f->entry_arena_mark;
                ctx->cur_frame = next_parent;
                vm_arena_restore(&ctx->arena, next_entry_mark);
                next_mod = target_mod;
                next_fn_idx = target_fn_idx;
                next_argc = argc;
                next_args = targs;
                goto enter_frame;
            }

            case OP_RAISE:
                if (!vm_exn_top_armed(f)) { status = STAG_VM_ERR_RUNTIME; goto unwind; }
                stag_rt_raise(rt, (void *)(uintptr_t)regs[ins.a]);

            case OP_UNREACHABLE:
                status = STAG_VM_ERR_RUNTIME;
                goto unwind;

            default:
                status = STAG_VM_ERR_RUNTIME;
                goto unwind;
            }
        }

#undef SET_REG

unwind:
    /* Clean unwind order across all active frames (LIFO):
       Exn_pop (LIFO) -> Region_exit (LIFO) -> Shadow_pop -> Arena restore. */
    while (ctx->cur_frame != NULL) {
        vm_frame_t *uf = ctx->cur_frame;
        while (uf->active_exn_count > 0u) {
            uint32_t s = uf->active_exns[--uf->active_exn_count];
            uf->exn_meta[s].armed = false;
            stag_rt_exn_pop(ctx->rt, &uf->exn_frames[s]);
        }
        while (ctx->region_top > uf->region_base) {
            stag_region_mark_t m = ctx->region_stack[--ctx->region_top];
            stag_rt_region_exit(ctx->rt, m);
        }
        if (uf->has_shadow) {
            stag_rt_shadow_pop(ctx->rt);
            uf->has_shadow = false;
        }
        vm_arena_mark_t emark = uf->entry_arena_mark;
        ctx->cur_frame = uf->parent;
        vm_arena_restore(&ctx->arena, emark);
    }
    ctx->call_depth = 0u;
    return status;
}

/* ============================================================================
 * Public entry points
 * ============================================================================ */

static inline uint64_t vm_read_overflow_arg(const uint64_t *slot, uint8_t ty) {
    switch (ty) {
    case TY_I8: {
        uint8_t v = 0;
        memcpy(&v, slot, sizeof v);
        return (uint64_t)v;
    }
    case TY_I16: {
        uint16_t v = 0;
        memcpy(&v, slot, sizeof v);
        return (uint64_t)v;
    }
    case TY_I32:
    case TY_F32: {
        uint32_t v = 0;
        memcpy(&v, slot, sizeof v);
        return (uint64_t)v;
    }
    default:
        return *slot;
    }
}

static stag_vm_status_t vm_call_internal(stag_vm_module_t *mod,
                                         uint32_t fn_idx,
                                         uint32_t argc,
                                         const uint64_t *flat_args,
                                         uint32_t reg_count,
                                         const uint64_t *reg_args,
                                         uint32_t ovf_count,
                                         const uint64_t *ovf_args,
                                         uint64_t *fuel,
                                         uint64_t *ret_out) {
    if (!mod || fn_idx >= mod->num_fns) {
        return STAG_VM_ERR_INVALID_ARG;
    }
    if (mod->state != VM_MOD_INITIALIZED || !mod->rt) return STAG_VM_ERR_NOT_INIT;
    if (stag_rt_current() != mod->rt) return STAG_VM_ERR_INVALID_ARG;
    const vm_func_t *fn = &mod->fns[fn_idx];
    if (argc != fn->num_params) return STAG_VM_ERR_INVALID_ARG;
    if (flat_args != NULL) {
        /* Flat mode: flat_args[0..argc-1] already assembled. */
    } else if (argc > 0u) {
        if ((reg_count > 0u && !reg_args) || (ovf_count > 0u && !ovf_args)) {
            return STAG_VM_ERR_INVALID_ARG;
        }
        uint32_t exp_reg = 0u, exp_ovf = 0u;
        stag_tailcc_partition_params(argc, fn->param_tys, NULL, &exp_reg, NULL, &exp_ovf);
        if (reg_count != exp_reg || ovf_count != exp_ovf) {
            return STAG_VM_ERR_INVALID_ARG;
        }
    }
    if (fuel && *fuel == 0) return STAG_VM_OUT_OF_FUEL;
    stag_rt_t *const rt = mod->rt;
    if (rt->vm_exec_depth >= VM_MAX_REENTRY_DEPTH ||
        rt->vm_total_call_depth >= VM_MAX_CALL_DEPTH) {
        return STAG_VM_ERR_STACK_OVERFLOW;
    }

    const stag_region_mark_t entry_region_mark = stag_rt_region_current(rt);
    const uint32_t prev_exec_depth = rt->vm_exec_depth;
    const uint32_t prev_total_depth = rt->vm_total_call_depth;

    /* Allocate execution context & initial arena chunk BEFORE _setjmp so
       nothing modified between _setjmp and _longjmp is an automatic local. */
    vm_exec_ctx_t *const ctx = calloc(1, sizeof *ctx);
    if (!ctx) return STAG_VM_ERR_OOM;
    ctx->rt = rt;
    ctx->fuel = fuel;
    ctx->base_total_call_depth = prev_total_depth;
    ctx->arena.head = vm_arena_new_chunk(VM_ARENA_DEFAULT_CHUNK);
    if (!ctx->arena.head) {
        free(ctx);
        return STAG_VM_ERR_OOM;
    }
    ctx->arena.cur = ctx->arena.head;

    const uint64_t *init_args = flat_args;
    if (!flat_args && argc > 0u) {
        if (ovf_count == 0u) {
            init_args = reg_args;
        } else {
            size_t abytes = 0u;
            if (!checked_mul_size(argc, sizeof(uint64_t), &abytes)) {
                vm_arena_free_all(ctx->arena.head);
                free(ctx);
                return STAG_VM_ERR_OOM;
            }
            uint64_t *assembled = vm_arena_alloc(&ctx->arena, abytes, 8u);
            if (!assembled) {
                vm_arena_free_all(ctx->arena.head);
                free(ctx);
                return STAG_VM_ERR_OOM;
            }
            uint32_t gpr = 0u, fpr = 0u, r_i = 0u, o_i = 0u;
            for (uint32_t i = 0u; i < argc; ++i) {
                uint8_t t = fn->param_tys[i];
                if (stag_tailcc_take_reg(i, t, &gpr, &fpr)) {
                    assembled[i] = reg_args[r_i++];
                } else {
                    assembled[i] = vm_read_overflow_arg(&ovf_args[o_i++], t);
                }
            }
            init_args = assembled;
        }
    }

    rt->vm_exec_depth = prev_exec_depth + 1u;
    stag_exn_frame_t run_guard;
    stag_rt_exn_push(rt, &run_guard);
    if (STAG_SETJMP(run_guard.state.env) != 0) {
        /* Uncaught Stag exception escaped this VM run: free all VM-owned
           execution buffers cleanly before re-raising to any outer handler. */
        rt->vm_exec_depth = prev_exec_depth;
        rt->vm_total_call_depth = prev_total_depth;
        void *exn = stag_rt_take_exn(rt);
        vm_arena_free_all(ctx->arena.head);
        free(ctx->region_stack);
        free(ctx->tail_args);
        free(ctx);
        stag_rt_raise(rt, exn);
    }

    bool saved_ffi_alloc = stag_rt_ffi_suspend(rt);
    uint64_t rv = 0;
    stag_vm_status_t st = vm_exec(ctx, mod, fn_idx, argc, init_args, &rv);
    stag_rt_ffi_resume(rt, saved_ffi_alloc);
    stag_rt_exn_pop(rt, &run_guard);
    rt->vm_exec_depth = prev_exec_depth;
    rt->vm_total_call_depth = prev_total_depth;

    if (st != STAG_VM_OK) {
        stag_rt_region_set(rt, entry_region_mark);
    }
    vm_arena_free_all(ctx->arena.head);
    free(ctx->region_stack);
    free(ctx->tail_args);
    free(ctx);

    if (st == STAG_VM_OK && ret_out) *ret_out = rv;
    return st;
}

stag_vm_status_t stag_vm_call(stag_vm_module_t *mod,
                              uint32_t fn_idx,
                              uint32_t argc,
                              const uint64_t *args,
                              uint64_t *fuel,
                              uint64_t *ret_out) {
    if (argc > 0u && !args) return STAG_VM_ERR_INVALID_ARG;
    return vm_call_internal(mod, fn_idx, argc, args, 0u, NULL, 0u, NULL, fuel, ret_out);
}

stag_vm_status_t stag_vm_call_split(stag_vm_module_t *mod,
                                    uint32_t fn_idx,
                                    uint32_t reg_count,
                                    const uint64_t *reg_args,
                                    uint32_t ovf_count,
                                    const uint64_t *ovf_args,
                                    uint64_t *fuel,
                                    uint64_t *ret_out) {
    if (reg_count > UINT32_MAX - ovf_count) return STAG_VM_ERR_INVALID_ARG;
    uint32_t argc = reg_count + ovf_count;
    return vm_call_internal(mod, fn_idx, argc, NULL,
                            reg_count, reg_args, ovf_count, ovf_args,
                            fuel, ret_out);
}

stag_vm_status_t stag_vm_run_entry(stag_vm_module_t *mod,
                                   uint64_t *fuel,
                                   int32_t *exit_code_out) {
    if (!mod) return STAG_VM_ERR_INVALID_ARG;
    if (mod->state != VM_MOD_INITIALIZED || !mod->rt) return STAG_VM_ERR_NOT_INIT;

    uint64_t rv = 0;
    stag_vm_status_t st = stag_vm_call(mod, mod->entry_fn, 0u, NULL, fuel, &rv);
    if (st == STAG_VM_OK && exit_code_out) {
        *exit_code_out = mod->entry_ret_kind == 1u ? (int32_t)(uint32_t)rv : 0;
    }
    return st;
}
