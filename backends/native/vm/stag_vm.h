#ifndef STAG_VM_H
#define STAG_VM_H

#include "stag_rt.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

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
    bool has_ret,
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

/* Register a host C function pointer for Extern_c_call resolution.
   Registered symbols are checked ahead of dlsym(RTLD_DEFAULT, name). */
stag_vm_status_t stag_vm_register_extern(stag_vm_module_t *mod,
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
void *stag_vm_fn_code_ptr(const stag_vm_module_t *mod, uint32_t fn_idx);
stag_vm_status_t stag_vm_set_fn_code_ptr(stag_vm_module_t *mod,
                                         uint32_t fn_idx, void *code_ptr);
stag_vm_status_t stag_vm_tier_up_fn(stag_vm_module_t *mod,
                                    uint32_t fn_idx, void *native_code_ptr);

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

/* Destroy a loaded module and free all VM-owned memory. NULL is a no-op.
   If initialized, stag_rt_destroy(rt) MUST have been called first. */
void stag_vm_destroy(stag_vm_module_t *mod);

#ifdef __cplusplus
}
#endif

#endif
