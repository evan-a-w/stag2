#ifndef STAG_INTEROP_INTERNAL_H
#define STAG_INTEROP_INTERNAL_H

#include "stag_interop.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint64_t sig_hash;
    uint32_t fn_count;
    uint32_t global_count;
    uint32_t static_count;
    uint32_t exn_count;
} stag_tiered_meta_t;

_Static_assert(sizeof(stag_tiered_meta_t) == 24u, "stag_tiered_meta_t layout mismatch");
_Static_assert(offsetof(stag_tiered_meta_t, sig_hash) == 0u, "sig_hash offset");
_Static_assert(offsetof(stag_tiered_meta_t, fn_count) == 8u, "fn_count offset");
_Static_assert(offsetof(stag_tiered_meta_t, global_count) == 12u, "global_count offset");
_Static_assert(offsetof(stag_tiered_meta_t, static_count) == 16u, "static_count offset");
_Static_assert(offsetof(stag_tiered_meta_t, exn_count) == 20u, "exn_count offset");

typedef void (*stag_tiered_bind_fn)(void *const *globals_ptrs,
                                    void *const *statics_ptrs,
                                    const uint32_t *exn_ids,
                                    void *const *stub_ptrs);

/* Exclusive background-JIT ownership on a session (thread-safe, session->mu).
   Prevents two stag_bg_jit_t instances from attaching to the same session. */
bool stag_interop_claim_bg_jit(stag_interop_session_t *session, void *owner);
void stag_interop_release_bg_jit(stag_interop_session_t *session, void *owner);

/* Look up a registered VM module's pointer-stable dispatch slot array and
   function count. Safe to call under mutator thread; does NOT dereference
   vm_mod internals. Returns false if vm_mod is not registered in session. */
bool stag_interop_lookup_vm_mod_slots(stag_interop_session_t *session,
                                      const stag_vm_module_t *vm_mod,
                                      stag_dispatch_slot_t **slots_out,
                                      uint32_t *fn_count_out);

/* Atomically claim `bind_addr` on `session->orc` (persists for the lifetime of
   the underlying `stag_orc_t`, surviving session teardown when `orc` is
   borrowed) so neither synchronous tier-up, background JIT, nor a successor
   session can double-bind the same ORC module (which would trap on
   @stag.bind_done). Never touches stag_rt_t or stag_vm_module_t.
   Returns STAG_INTEROP_OK if newly recorded, STAG_INTEROP_ERR_ALREADY_REGISTERED
   if already bound, or STAG_INTEROP_ERR_INVALID_ARG on NULL arguments. */
stag_interop_status_t stag_interop_claim_bind_fn(stag_interop_session_t *session,
                                                 void *bind_addr);

/* Check whether `revision` is stale for `vm_mod` in `session`
   (`revision < min_allowed_revision` or `has_published && revision <= max_published_revision`).
   When not stale and `record_if_active` is true, records `revision` in
   `max_known_revision` so a subsequent synchronous tier-up advances past it.
   Never dereferences `vm_mod` internals. Returns true if stale or unregistered. */
bool stag_interop_check_revision_stale(stag_interop_session_t *session,
                                       const stag_vm_module_t *vm_mod,
                                       uint64_t revision,
                                       bool record_if_active);

/* Raise `vm_mod`'s `min_allowed_revision` to at least `min_revision` inside
   `session` (zero allocation; persists across stag_bg_jit destroy/recreate).
   Returns STAG_INTEROP_OK on success, or STAG_INTEROP_ERR_INVALID_ARG if
   `session`/`vm_mod` is NULL or `vm_mod` is not registered in `session`. */
stag_interop_status_t stag_interop_supersede_vm_mod(stag_interop_session_t *session,
                                                    const stag_vm_module_t *vm_mod,
                                                    uint64_t min_revision);

/* Single serialised commit path (protected by `session->mu`) used by BOTH
   synchronous `stag_interop_tier_up_module` and async `stag_bg_jit` workers:
   - Checks revision monotonicity (when `check_revision` is true); if stale,
     sets `*stale_out = true` and returns STAG_INTEROP_OK without binding or
     publishing.
   - Validates ALL `compiled_fns[0..fn_count-1]` against BOTH `g_stub_set` AND
     all registered VM entry ranges (`is_known_stub_or_vm_entry_locked`).
   - Claims `bind_addr` on `session->orc` (persists for `orc`'s lifetime).
   - Invokes `@<prefix>_bind(globals_ptrs, statics_ptrs, exn_ids, stub_ptrs)`.
   - When `publish_all` is true, publishes all `slots[i].target` via
     `memory_order_release` while holding `session->mu` and advances
     `has_published` / `max_published_revision`.
   Lock ordering: callers may hold `bg->mu` before calling (`bg->mu -> session->mu
   -> orc->mu | g_stub_registry_mu | vm_modules_mu`). Never dereferences
   `stag_rt_t` or `vm_mod` execution state. */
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
    char **err_out);

/* Test-only diagnostic accessor for deterministic waiter-drain tests. */
struct stag_bg_jit;
size_t stag_bg_jit_active_waiters_for_test(struct stag_bg_jit *bg);

#endif
