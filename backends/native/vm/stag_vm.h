#ifndef STAG_VM_H
#define STAG_VM_H

#include "stag_rt.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
/* Opaque C11-ABI atomic slot wrappers: C++ callers access these via the
   extern "C" helpers below without assuming std::atomic layout compatibility. */
typedef struct { void *opaque_; } stag_atomic_ptr_t;
typedef struct { uint64_t opaque_; } stag_atomic_u64_t;
#else
#include <stdatomic.h>
typedef struct { _Atomic(void *) raw; } stag_atomic_ptr_t;
typedef struct { _Atomic(uint64_t) raw; } stag_atomic_u64_t;
#endif

void stag_atomic_ptr_init(stag_atomic_ptr_t *slot, void *val);
void *stag_atomic_ptr_load(const stag_atomic_ptr_t *slot);
void stag_atomic_ptr_store(stag_atomic_ptr_t *slot, void *val);
void stag_atomic_u64_init(stag_atomic_u64_t *slot, uint64_t val);
uint64_t stag_atomic_u64_load(const stag_atomic_u64_t *slot);

typedef struct stag_vm_module stag_vm_module_t;

typedef enum stag_vm_status {
    STAG_VM_OK = 0,
    STAG_VM_OUT_OF_FUEL = 1,
    STAG_VM_ERR_INVALID_ARG = -1,
    STAG_VM_ERR_FORMAT = -2,
    STAG_VM_ERR_ALREADY_INIT = -3,
    STAG_VM_ERR_NOT_INIT = -4,
    STAG_VM_ERR_RUNTIME = -5,
    STAG_VM_ERR_UNRESOLVED_EXTERN = -6,
    STAG_VM_ERR_OOM = -7,
    STAG_VM_ERR_BUSY = -8,
    STAG_VM_ERR_STACK_OVERFLOW = -9,
} stag_vm_status_t;

/* Optional Milestone I3 hook for invoking non-VM (native tailcc) code pointers
   encountered by Indirect_call, Tail_call (Indirect), or tiered-up direct calls.
   GC-safety & re-entrancy invariant (BOTH ordinary and tail calls):
   - On ordinary calls, last-use GC arguments in `args` may not be rooted in the
     caller's shadow frame.
   - On tail calls, the VM pops its own shadow frame before invoking this hook so
     tail-call stack space remains O(1), leaving GC arguments in `args` unrooted
     until the native callee's prologue roots them.
   Therefore, this hook MUST NOT trigger Stag GC or re-enter `stag_vm` before
   transferring control to the native callee (once the native callee has rooted
   its parameters, it may freely trigger GC or re-enter the VM). */
typedef stag_vm_status_t (*stag_vm_native_call_fn)(
    void *ctx,
    stag_rt_t *rt,
    void *callee_code_ptr,
    uint32_t argc,
    const uint64_t *args,
    const uint8_t *arg_tys,
    uint8_t ret_ty,
    uint64_t *ret_out);

/* Optional hook for Native_ir Checkpoint instructions.
   Checkpoints are NOT GC safepoints: this hook MUST NOT trigger Stag GC or
   re-enter `stag_vm`. */
typedef void (*stag_vm_checkpoint_fn)(void *ctx, int64_t id);

/* Parse and strictly validate a STAGVM01 bytecode module.
   On failure returns a negative stag_vm_status_t and, if err_out != NULL,
   sets *err_out to a malloc-allocated NUL-terminated error message (caller frees). */
stag_vm_status_t stag_vm_load(const uint8_t *bytes, size_t len,
                              stag_vm_module_t **out, char **err_out);

/* Internal loader for stag_live: identical to stag_vm_load except it also
   accepts the private host-slot lookup symbol "__stag_live_host_slot" with
   the exact ABI (i64, i64) -> ptr(gc). */
stag_vm_status_t stag_vm_load_live(const uint8_t *bytes, size_t len,
                                   stag_vm_module_t **out, char **err_out);

/* Register a host C function pointer for Extern_c_call resolution.
   Registered symbols are checked ahead of dlsym(RTLD_DEFAULT, name). */
stag_vm_status_t stag_vm_register_extern(stag_vm_module_t *mod,
                                         const char *name, void *fn_ptr);

/* Private internal binding for "__stag_live_host_slot" (used by stag_live). */
stag_vm_status_t stag_vm_register_internal_extern(stag_vm_module_t *mod,
                                                  const char *name, void *fn_ptr);

/* Configure optional native-call / checkpoint hooks (for Milestone I3 / tests). */
void stag_vm_set_native_call_hook(stag_vm_module_t *mod,
                                  stag_vm_native_call_fn fn, void *ctx);
void stag_vm_set_checkpoint_hook(stag_vm_module_t *mod,
                                 stag_vm_checkpoint_fn fn, void *ctx);

/* Function dispatch table inspection, VM stub installation & tier-up for Milestone I3:
   Each VM function i in [0, stag_vm_fn_count(mod)) has a stable default entry
   address returned initially by Fn_addr and materialized in static Closure blocks.
   Threading & quiescence contract (matching stag_rt_t's single-mutator rule):
   - Once mod is initialized against rt, stag_vm_set_fn_code_ptr and
     stag_vm_tier_up_fn MUST only be called on rt's mutator thread
     (stag_rt_current() == rt) at a quiescent point (no active VM execution on
     rt; otherwise they fail with STAG_VM_ERR_INVALID_ARG or STAG_VM_ERR_BUSY).
     Milestone I4 background compilation threads publish compiled code via
     lock-free atomic dispatch slots rather than mutating VM tables concurrently.
   - Pointer registrations are validated conflict-free across mod and all peer
     modules sharing rt:
     * stag_vm_set_fn_code_ptr installs a VM-owned entry stub (e.g. a native
       tailcc trampoline that calls stag_vm_call) so indirect calls to it from VM
       code still resolve directly to Tier-0 bytecode execution (O(1) lookup).
       Rejects code_ptr if already owned by any other function (VM entry, custom
       stub, or tiered-up native target) in mod or any peer module on rt.
     * stag_vm_tier_up_fn marks fn_idx as native-compiled, replaces its code
       pointer with native_code_ptr (updating static Closure blocks if
       initialized), removes any previous custom stub from the VM-entry map, and
       excludes fn_idx from Tier-0 VM dispatch so calls route to native_call_hook
       (including calls via mod's default entry or an earlier removed custom stub;
       dynamic closures captured before tier-up hold either the stable I3 stub or
       fn_code_ptrs[fn_idx]). Rejects native_code_ptr if any function on rt
       already owns it as a VM entry or custom stub. */
uint32_t stag_vm_fn_count(const stag_vm_module_t *mod);
uint32_t stag_vm_entry_fn(const stag_vm_module_t *mod);
bool stag_vm_is_initialized(const stag_vm_module_t *mod);
/* Returns true if the current thread is currently inside stag_vm execution. */
bool stag_vm_is_executing(void);
bool stag_vm_fn_sig(const stag_vm_module_t *mod, uint32_t fn_idx,
                    uint16_t *num_params_out,
                    const uint8_t **param_tys_out,
                    uint8_t *ret_ty_out);
void *stag_vm_fn_code_ptr(const stag_vm_module_t *mod, uint32_t fn_idx);
void *const *stag_vm_fn_code_ptrs(const stag_vm_module_t *mod, uint32_t *count_out);

/* Read-only authoritative module state accessors for Tier-1 ORC upgrades
   (globals, immortal static blocks, and dynamic user exception tags are valid
   once stag_vm_init(mod, rt) has succeeded). */
uint32_t stag_vm_global_count(const stag_vm_module_t *mod);
void *stag_vm_global_ptr(const stag_vm_module_t *mod, uint32_t idx);
uint32_t stag_vm_global_size(const stag_vm_module_t *mod, uint32_t idx);
const uint32_t *stag_vm_global_ptr_words(const stag_vm_module_t *mod,
                                         uint32_t idx,
                                         uint32_t *count_out);
/* Bind global `idx` (STRICTLY BEFORE `stag_vm_init`) to an external,
   caller-owned, already-GC-rooted buffer `external_mem` of at least
   `expected_size` bytes. `stag_vm_init` reuses `external_mem` directly
   without double-registering GC roots, and `stag_vm_destroy` does not free it. */
stag_vm_status_t stag_vm_bind_external_global(stag_vm_module_t *mod,
                                              uint32_t idx,
                                              void *external_mem,
                                              size_t expected_size);
uint32_t stag_vm_exn_count(const stag_vm_module_t *mod);
const char *stag_vm_exn_name(const stag_vm_module_t *mod, uint32_t idx);
/* Bind user exception `idx` (STRICTLY BEFORE `stag_vm_init`) to an already-
   allocated dynamic exception tag (must be > STAG_SYS_ERROR) so multiple live
   modules in the same instance share identical exception identity. */
stag_vm_status_t stag_vm_bind_external_exn_tag(stag_vm_module_t *mod,
                                               uint32_t idx,
                                               uint32_t tag);
void *const *stag_vm_static_ptrs(const stag_vm_module_t *mod, uint32_t *count_out);
const uint32_t *stag_vm_exn_ids(const stag_vm_module_t *mod, uint32_t *count_out);
/* Canonical 64-bit FNV-1a signature hash matching Native_ir.Program.sig_hash. */
uint64_t stag_vm_module_sig_hash(const stag_vm_module_t *mod);
/* True if ptr is owned/reserved as a VM entry, custom stub, or retired pointer in mod. */
bool stag_vm_owns_entry_ptr(const stag_vm_module_t *mod, void *ptr);

/* Unique interop-session ownership & transactional stub installation.
   3-state lifecycle: NONE -> PENDING (claim) -> INSTALLED (install).
   - Must be claimed & installed STRICTLY BEFORE stag_vm_init(mod, rt) so no
     default VM entry pointer can escape into heap closures before executable
     tailcc stubs are installed.
   - stag_vm_release_interop_owner is ONLY permitted while PENDING (rollback
     on failed registration); it fails with STAG_VM_ERR_BUSY once INSTALLED.
   - Once claimed (PENDING or INSTALLED), legacy setters
     (stag_vm_set_fn_code_ptr, stag_vm_tier_up_fn, stag_vm_bind_tier_slot) are
     rejected with STAG_VM_ERR_BUSY, and stag_vm_init requires
     INSTALLED + rt == expected_rt. */
stag_vm_status_t stag_vm_claim_interop_owner(stag_vm_module_t *mod,
                                             void *owner,
                                             stag_rt_t *expected_rt);
stag_vm_status_t stag_vm_release_interop_owner(stag_vm_module_t *mod, void *owner);
stag_vm_status_t stag_vm_install_interop(stag_vm_module_t *mod,
                                         void *owner,
                                         void *const *stub_ptrs,
                                         stag_atomic_ptr_t *const *target_slots,
                                         stag_atomic_u64_t *const *calls_slots,
                                         stag_vm_native_call_fn hook,
                                         void *hook_ctx);

stag_vm_status_t stag_vm_set_fn_code_ptr(stag_vm_module_t *mod,
                                         uint32_t fn_idx, void *code_ptr);
stag_vm_status_t stag_vm_tier_up_fn(stag_vm_module_t *mod,
                                    uint32_t fn_idx, void *native_code_ptr);
/* Bind optional lock-free atomic dispatch/counter slots for fn_idx (installed
   quiescently during interop registration). Once bound:
   - Storing a non-NULL compiled tailcc pointer into *target_slot with
     memory_order_release atomically redirects subsequent direct and indirect
     VM calls for fn_idx straight to native_call_hook even while vm_exec runs.
   - Each Tier-0 invocation of fn_idx increments *calls_slot with
     memory_order_relaxed.
   Target/counter pointers must outlive execution on mod. */
stag_vm_status_t stag_vm_bind_tier_slot(stag_vm_module_t *mod,
                                        uint32_t fn_idx,
                                        stag_atomic_ptr_t *target_slot,
                                        stag_atomic_u64_t *calls_slot);

/* Initialise module against rt:
   - Materializes static blocks into immortal blocks and registers them via
     stag_rt_register_static_blocks.
   - Allocates zeroed global slots and registers GC-pointer words via
     stag_rt_register_roots.
   - Allocates dynamic user exception tags via stag_rt_alloc_exn_tag.
   - Binds this module to rt for its lifetime; calling stag_vm_init a second
     time returns STAG_VM_ERR_ALREADY_INIT without modifying rt.
   Lifetime: stag_rt_destroy(rt) MUST be called before stag_vm_destroy(mod),
   consistent with Milestone I1 (stag_orc_destroy). */
stag_vm_status_t stag_vm_init(stag_vm_module_t *mod, stag_rt_t *rt);

/* Execute the module's entry function on its initialised stag_rt_t.
   - fuel: optional pointer to remaining execution budget (NULL = unlimited).
     Decremented on calls and control-flow transfers (jumps/branches/switches).
     When *fuel reaches 0, cleanly unwinds all VM shadow frames, regions, and
     exception frames entered by this run, leaves rt valid and leak-free, and
     returns STAG_VM_OUT_OF_FUEL.
   - exit_code_out: if non-NULL, receives the entry function's i32 return value
     (or 0 when the entry function returns void). */
stag_vm_status_t stag_vm_run_entry(stag_vm_module_t *mod,
                                   uint64_t *fuel,
                                   int32_t *exit_code_out);

/* Execute a specific function in mod directly (for Milestone I3 dispatch stubs
   and unit tests). */
stag_vm_status_t stag_vm_call(stag_vm_module_t *mod,
                              uint32_t fn_idx,
                              uint32_t argc,
                              const uint64_t *args,
                              uint64_t *fuel,
                              uint64_t *ret_out);

/* Execute a specific function in mod with arguments split into PR #30 tailcc
   register-order words (reg_args[0..reg_count-1], <= 7 GPRs + <= 8 FPRs) and
   overflow-buffer words (ovf_args[0..ovf_count-1], from rt->call_args /
   stag_rt_call_args). Unpacks directly into the VM's execution arena under its
   exception unwind guard so callers hold zero heap buffers across execution. */
stag_vm_status_t stag_vm_call_split(stag_vm_module_t *mod,
                                    uint32_t fn_idx,
                                    uint32_t reg_count,
                                    const uint64_t *reg_args,
                                    uint32_t ovf_count,
                                    const uint64_t *ovf_args,
                                    uint64_t *fuel,
                                    uint64_t *ret_out);

/* Destroy a loaded module and free all VM-owned memory. NULL is a no-op.
   If initialized, stag_rt_destroy(rt) MUST have been called first. */
void stag_vm_destroy(stag_vm_module_t *mod);

/* Unlink an initialised module from its owning runtime's registry and
   unregister its owned GC global roots without freeing static blocks or
   descriptors (which may still be referenced by rt->constants or surviving
   heap objects until stag_rt_destroy(owner)). Call stag_vm_destroy(mod)
   only after stag_rt_destroy(owner). Idempotent and safe on uninitialised
   modules. */
void stag_vm_unlink(stag_vm_module_t *mod, stag_rt_t *owner);

#ifdef __cplusplus
}
#endif

#endif
