#ifndef STAG_INTEROP_H
#define STAG_INTEROP_H

#include "stag_orc.h"
#include "stag_rt.h"
#include "stag_vm.h"
#include "stag_vm_format.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct stag_interop_session stag_interop_session_t;

typedef enum {
    STAG_INTEROP_OK = 0,
    STAG_INTEROP_ERR_INVALID_ARG = -1,
    STAG_INTEROP_ERR_OOM = -2,
    STAG_INTEROP_ERR_ORC = -3,
    STAG_INTEROP_ERR_VM = -4,
    STAG_INTEROP_ERR_ALREADY_REGISTERED = -5,
} stag_interop_status_t;

typedef struct {
    uint16_t param_count;
    const uint8_t *param_tys; /* enum vm_ty[param_count]; NULL when param_count == 0 */
    uint8_t ret_ty;           /* enum vm_ty (TY_VOID .. TY_PTR_GC) */
} stag_interop_sig_t;

/* Cross-tier dispatch slot for a registered Tier-0 VM function.
   `target` MUST remain at offset 0 so generated LLVM IR dispatch stubs can
   atomically load `slot->target` directly from the slot's stable address.
   - target == NULL: execute Tier-0 bytecode (incrementing `calls`).
   - target != NULL: compiled `tailcc` function pointer; stubs `musttail`
     jump straight to it and Tier-0 VM calls route directly to it via the
     `ccc -> tailcc` bridge without touching closures or VM tables. */
typedef struct stag_dispatch_slot {
    stag_atomic_ptr_t target;
    stag_atomic_u64_t calls;
    stag_vm_module_t *vm_mod;
    uint32_t vm_fn_idx;
    void *stub_ptr;
    stag_interop_sig_t sig;
    stag_interop_session_t *session;
    uint32_t slot_idx;
} stag_dispatch_slot_t;

/* C-callable (`ccc`) bridge invoking a Stag `tailcc` function pointer using
   the target `Native_llvm.Frame.partition_for` ABI (<= 7 user GPRs + <= 8 FPRs
   on Unix; <= 3 positional user args on Win64; remaining args in
   `rt->call_args` / `stag_rt_call_args`). */
typedef void (*stag_interop_bridge_fn)(void *fn,
                                       stag_rt_t *rt,
                                       const uint64_t *args,
                                       uint64_t *ret_out);

/* Create a cross-tier interop session bound to `rt`.
   - If `orc != NULL`, the session borrows `orc` and claims exclusive interop
     ownership via `stag_orc_claim_owner` (preventing two sessions from
     sharing one `stag_orc_t` and racing on `@stag.bind_done` or symbol
     ownership; released in `stag_interop_destroy`). Caller retains lifetime
     ownership and must destroy `orc` AFTER `stag_rt_destroy(rt)` and
     `stag_interop_destroy(session)`.
   - If `orc == NULL`, the session creates and owns an internal `stag_orc_t`
     (at -O2) solely for portable LLVM-IR dispatch stubs and call bridges,
     supporting AOT-compiled `tailcc` code with zero hand-written assembly.
   Lifetime: `stag_rt_destroy(rt)` MUST be called before destroying the
   session, any registered VM modules, or `orc`. */
stag_interop_status_t stag_interop_create(stag_rt_t *rt,
                                          stag_orc_t *orc,
                                          stag_interop_session_t **out,
                                          char **err_out);

/* Destroy an interop session and free all session-owned memory (including an
   internally-created `stag_orc_t`, if any). Does NOT destroy `rt`, registered
   `stag_vm_module_t`s, or a caller-supplied `orc`. NULL is a no-op. */
void stag_interop_destroy(stag_interop_session_t *session);

stag_rt_t *stag_interop_rt(const stag_interop_session_t *session);
stag_orc_t *stag_interop_orc(const stag_interop_session_t *session);

/* Optional fuel pointer forwarded to `stag_vm_call` on Compiled -> VM entries
   (NULL = unlimited, the default). */
void stag_interop_set_fuel(stag_interop_session_t *session, uint64_t *fuel);
uint64_t *stag_interop_get_fuel(const stag_interop_session_t *session);

/* Last non-OK VM status observed on a Compiled -> VM dispatch stub entry. */
stag_vm_status_t stag_interop_last_vm_status(const stag_interop_session_t *session);
void stag_interop_set_last_vm_status(stag_interop_session_t *session, stag_vm_status_t st);
void stag_interop_clear_last_vm_status(stag_interop_session_t *session);

/* Register all functions of `vm_mod` in `session`:
   - MUST be called STRICTLY BEFORE `stag_vm_init(vm_mod, rt)` so no default
     VM entry address can escape into heap closures before executable `tailcc`
     dispatch stubs are installed.
   - Claims exclusive ownership of `vm_mod` bound to `session->rt`: a module
     cannot be registered in a second session, and `stag_vm_init(vm_mod, rt)`
     enforces `rt == session->rt`.
   - Transactional: compiles & resolves ALL stubs before mutating `vm_mod`;
     on any failure, `vm_mod` is left untouched and its owner claim released.
   - Allocates one pointer-stable `stag_dispatch_slot_t` per VM function,
     installs each `stub_ptr` and atomic `(target, calls)` slot, and binds
     `vm_mod`'s `native_call_hook` to dispatch through `session`.
   Lifecycle:
     stag_vm_load -> stag_interop_register_vm_module -> stag_vm_init -> run.
   If `first_slot_out != NULL`, receives the slot index of function 0
   (functions `i` occupy `first_slot + i`). */
stag_interop_status_t stag_interop_register_vm_module(stag_interop_session_t *session,
                                                      stag_vm_module_t *vm_mod,
                                                      uint32_t *first_slot_out,
                                                      char **err_out);

uint32_t stag_interop_slot_count(const stag_interop_session_t *session);
stag_dispatch_slot_t *stag_interop_slot(stag_interop_session_t *session, uint32_t slot_idx);
stag_dispatch_slot_t *stag_interop_find_vm_slot(stag_interop_session_t *session,
                                                const stag_vm_module_t *vm_mod,
                                                uint32_t vm_fn_idx);

/* Lock-free atomic tier-up of a registered slot to a compiled `tailcc`
   function pointer (ORC-compiled or AOT-compiled). Safe to call even while
   VM or compiled code is executing (uses `memory_order_release`).
   Rejects `compiled_tailcc_ptr` if NULL or equal to any live dispatch stub
   in ANY interop session (checked in O(1) via the process-global stub
   registry) or any VM entry pointer in `session` (preventing cross-session
   or intra-session `musttail` stub cycles).
   Already-captured closures/coroutines holding `slot->stub_ptr` immediately
   take the stub's `musttail` fast path; Tier-0 VM direct and indirect calls
   immediately dispatch to `compiled_tailcc_ptr` via the call bridge. */
stag_interop_status_t stag_interop_tier_up(stag_interop_session_t *session,
                                           stag_dispatch_slot_t *slot,
                                           void *compiled_tailcc_ptr);

/* Validate and bind a whole-module Tier-1 ORC upgrade (emitted by
   `Native_llvm.Emit.tiered_module_ prefix program` and loaded into
   `session->orc` under `orc_module_name`) to an already-initialized `vm_mod`
   WITHOUT publishing slots yet (for staged/partial per-function tier-up):
   - Whole-module Tier-1 direct-call semantics: `Emit.tiered_module_` shares
     `vm_mod`'s authoritative globals, immortal statics, dynamic exception
     tags, and stable dispatch stubs. Intra-module direct calls in Tier-1
     invoke compiled `@stag.fn.<id>` directly for full `-O2` inlining (even
     if the callee's slot has not yet been published), while indirect calls,
     closures, and coroutines use the shared stable `stub_ptr`s so captured
     function pointers work seamlessly across mixed-tier calls and tier-ups.
   - Looks up `@<prefix>_meta`, `@<prefix>_bind`, and `@<prefix>_fns` in `orc`.
   - Validates `meta.sig_hash == stag_vm_module_sig_hash(vm_mod)` and exact
     `(fn_count, global_count, static_count, exn_count)` match BEFORE calling
     `@<prefix>_bind`.
   - Rejects if any compiled function pointer aliases any live stub/VM entry
     or if this ORC module was already bound.
   - Calls `@<prefix>_bind(globals_ptrs, statics_ptrs, exn_ids, stub_ptrs)`
     once so Tier-1 shares `vm_mod`'s single authoritative globals, immortal
     statics, dynamic exception tags, and stable dispatch stubs.
   On success, returns the validated `@<prefix>_fns` table and count. */
stag_interop_status_t stag_interop_bind_tiered_module(stag_interop_session_t *session,
                                                      stag_vm_module_t *vm_mod,
                                                      const char *orc_module_name,
                                                      const char *prefix,
                                                      void *const **compiled_fns_out,
                                                      uint32_t *fn_count_out,
                                                      char **err_out);

/* Whole-module Tier-1 upgrade of an already-initialized `vm_mod` from a
   `Native_llvm.Emit.tiered_module_` ORC module loaded under `orc_module_name`:
   - Validates `@<prefix>_meta` against `vm_mod` and calls `@<prefix>_bind`
     once (same checks and whole-module direct-call semantics as
     `stag_interop_bind_tiered_module`: intra-module direct calls target
     compiled `@stag.fn.<id>` directly for full `-O2` inlining, while
     indirect calls, closures, and coroutines use shared stable `stub_ptr`s).
   - Publishes every function slot's target via `memory_order_release` while
     holding `session->mu`, and monotonically advances `vm_mod`'s per-module
     revision floor (clamped at `UINT64_MAX`, so submitting `UINT64_MAX`
     saturates the revision space) so stale background JIT jobs cannot
     overwrite synchronous tier-ups.
     Note on publication semantics: individual slots publish sequentially, and
     because Tier-0 and Tier-1 share identical globals, immortal statics,
     dynamic exception tags, and stable dispatch stubs, any transitional
     mixed-tier execution during publication is 100% semantically consistent. */
stag_interop_status_t stag_interop_tier_up_module(stag_interop_session_t *session,
                                                  stag_vm_module_t *vm_mod,
                                                  const char *orc_module_name,
                                                  const char *prefix,
                                                  char **err_out);

/* Look up or compile & cache a `ccc -> tailcc` bridge for `(arg_tys[0..argc-1], ret_ty)`.
   Each distinct normalized signature is compiled at most once per session. */
stag_interop_status_t stag_interop_get_bridge(stag_interop_session_t *session,
                                              uint32_t argc,
                                              const uint8_t *arg_tys,
                                              uint8_t ret_ty,
                                              stag_interop_bridge_fn *out,
                                              char **err_out);

/* Invoke any Stag `tailcc` function pointer (ORC-compiled, AOT-compiled, or a
   `stag_dispatch_slot_t.stub_ptr`) from C using the cached `ccc -> tailcc` bridge.
   Must be called on `session->rt`'s mutator thread (`stag_rt_current() == session->rt`). */
stag_interop_status_t stag_interop_call_native(stag_interop_session_t *session,
                                               void *tailcc_fn_ptr,
                                               uint32_t argc,
                                               const uint64_t *args,
                                               const uint8_t *arg_tys,
                                               uint8_t ret_ty,
                                               uint64_t *ret_out,
                                               char **err_out);

/* Emit the exact LLVM IR generated by stag_interop for a dispatch stub or
   `ccc -> tailcc` bridge of the given signature (malloc-allocated string,
   caller frees; returns NULL on invalid args or OOM). */
char *stag_interop_format_stub_ir(uint32_t argc, const uint8_t *arg_tys, uint8_t ret_ty);
char *stag_interop_format_bridge_ir(uint32_t argc, const uint8_t *arg_tys, uint8_t ret_ty);

#ifdef __cplusplus
}
#endif

#endif
