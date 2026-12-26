#ifndef STAG_BG_JIT_H
#define STAG_BG_JIT_H

#include "stag_interop.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct stag_bg_jit stag_bg_jit_t;

/* Unique monotonic non-zero job handle (0 is invalid). */
typedef uint64_t stag_bg_jit_handle_t;

typedef enum {
    STAG_BG_JIT_PENDING_HOT = 0,
    STAG_BG_JIT_QUEUED,
    STAG_BG_JIT_COMPILING,
    STAG_BG_JIT_READY,
    STAG_BG_JIT_FAILED,
    STAG_BG_JIT_CANCELLED,
} stag_bg_jit_status_t;

/* Create a background ORC JIT manager attached exclusively to `session`.
   - `num_workers == 0` defaults to 1 worker thread (clamped to an internal
     upper bound of 64 workers).
   - Claims exclusive background-JIT ownership on `session`: creating a second
     `stag_bg_jit_t` on the same session fails cleanly until the first is
     destroyed.
   - Thread isolation invariant (single-mutator N5): background worker threads
     NEVER access `stag_rt_t`, `stag_rt_current()`, or `stag_vm_module_t`
     execution state. All authoritative module metadata is snapshotted on the
     mutator thread at submission/registration time; workers compile LLVM IR
     via `stag_orc_load_ir_opt` and commit through `session`'s serialised
     tier-up commit path (validating pointers, binding the freshly-loaded
     module's private globals, and publishing compiled targets to pointer-stable
     dispatch slots via `memory_order_release`).
   - Tiered LLVM IR requirement: LLVM IR passed to background JIT MUST be
     constructor-free (no `@llvm.global_ctors` / module initialisers) and
     callback-free (matching `Native_llvm.Emit.tiered_module_`), because
     `stag_orc_load_ir_opt` runs on background worker threads that must never
     touch `stag_rt_t` or re-enter ORC/interop.
   - Lifetime: `stag_bg_jit_destroy(bg)` MUST be called BEFORE
     `stag_interop_destroy(session)`, `stag_vm_destroy(...)`, and
     `stag_rt_destroy(rt)`.
   On failure returns NULL and, if `err_out != NULL`, sets `*err_out` to a
   malloc-allocated error string (caller frees). */
stag_bg_jit_t *stag_bg_jit_create(stag_interop_session_t *session,
                                  uint32_t num_workers,
                                  char **err_out);

/* Two-phase shutdown & teardown contract:
   1. Call `stag_bg_jit_shutdown(bg)` to cancel all unstarted (`PENDING_HOT` /
      `QUEUED`) and in-flight (`COMPILING`) jobs, wake all threads currently
      blocked in `stag_bg_jit_wait`, and join all background worker threads.
      Idempotent and thread-safe (multiple calls wait until workers finish
      joining). NULL is a no-op.
   2. Join / quiesce ALL external caller threads (including any threads
      calling `stag_bg_jit_wait`, `stag_bg_jit_status`, or
      `stag_bg_jit_shutdown`) before calling `stag_bg_jit_destroy(bg)`. */
void stag_bg_jit_shutdown(stag_bg_jit_t *bg);

/* Destroy `bg`, releasing exclusive ownership on `session` and freeing all
   owned job records, buffers, and synchronisation primitives. NULL is a no-op.
   - Exclusive-ownership contract: callers MUST call `stag_bg_jit_shutdown(bg)`
     and join/quiesce ALL external caller threads (including any
     `stag_bg_jit_wait` / `stag_bg_jit_shutdown` callers) before calling
     `stag_bg_jit_destroy(bg)` (internally calls `stag_bg_jit_shutdown(bg)` and
     drains `active_waiters` as defence-in-depth, but concurrent external calls
     during destroy are not permitted).
   - MUST precede `stag_interop_destroy`, `stag_vm_destroy`, and
     `stag_rt_destroy`. */
void stag_bg_jit_destroy(stag_bg_jit_t *bg);

/* Submit a tiered LLVM IR module (emitted by `Native_llvm.Emit.tiered_module_`,
   constructor-free with no `@llvm.global_ctors` and callback-free) for
   immediate background compilation at `opt_level` (0..3) and serialised
   atomic tier-up of `vm_mod`.
   - Must be called on `session`'s mutator thread (`stag_rt_current() ==
     stag_interop_rt(session)`) after `stag_interop_register_vm_module` and
     `stag_vm_init(vm_mod, rt)`.
   - `orc_module_name` uniqueness: each submission MUST use a unique
     `orc_module_name` per `stag_orc_t` lifetime. Names are reserved upfront on
     `stag_orc_t` at submission time (persisting across `stag_bg_jit`
     destroy/recreate and checking modules already loaded into `orc`); reusing
     any previously loaded or reserved name (including one whose job failed or
     was cancelled) is rejected deterministically with
     `STAG_INTEROP_ERR_ALREADY_REGISTERED`. Failed or cancelled jobs that
     already loaded into ORC leave their JITDylib in `orc` until
     `stag_orc_destroy`.
   - `revision` enforces monotonic publication order per `vm_mod` (tracked on
     `session`, so history persists across `stag_bg_jit` destroy/recreate and
     coordinates with synchronous `stag_interop_tier_up_module`, which advances
     the revision floor monotonically; submitting `UINT64_MAX` saturates the
     revision space): a slower job whose `revision <= max_published_revision`
     (or `< superseded min_revision`) is cleanly discarded as
     `STAG_BG_JIT_CANCELLED` without binding or overwriting newer code.
   - Copies `orc_module_name`, `prefix`, and `ir_text[0..ir_len)` immediately;
     the caller may free those buffers as soon as this call returns.
   - On success returns `STAG_INTEROP_OK` and stores the new handle in
     `*handle_out` (if non-NULL). */
stag_interop_status_t stag_bg_jit_submit(stag_bg_jit_t *bg,
                                         stag_vm_module_t *vm_mod,
                                         uint64_t revision,
                                         int opt_level,
                                         const char *orc_module_name,
                                         const char *prefix,
                                         const char *ir_text,
                                         size_t ir_len,
                                         stag_bg_jit_handle_t *handle_out,
                                         char **err_out);

/* Register a tiered LLVM IR module in `STAG_BG_JIT_PENDING_HOT` state until
   the sum of Tier-0 VM call counters across `vm_mod`'s dispatch slots reaches
   `hot_threshold` (observed when `stag_bg_jit_poll_hot` is called), at which
   point it is enqueued for background compilation.
   Same mutator-thread, snapshot, revision, and buffer-copy rules as
   `stag_bg_jit_submit`. */
stag_interop_status_t stag_bg_jit_register_threshold(stag_bg_jit_t *bg,
                                                     stag_vm_module_t *vm_mod,
                                                     uint64_t revision,
                                                     int opt_level,
                                                     uint64_t hot_threshold,
                                                     const char *orc_module_name,
                                                     const char *prefix,
                                                     const char *ir_text,
                                                     size_t ir_len,
                                                     stag_bg_jit_handle_t *handle_out,
                                                     char **err_out);

/* Scan all `STAG_BG_JIT_PENDING_HOT` jobs; for any whose cumulative Tier-0
   dispatch-slot call count (`sum(stag_atomic_u64_load(&slots[i].calls))`) is
   `>= hot_threshold`, enqueue it immediately for background compilation (or
   mark it `STAG_BG_JIT_CANCELLED` if already superseded).
   Returns the number of jobs enqueued to workers. */
uint32_t stag_bg_jit_poll_hot(stag_bg_jit_t *bg);

/* Cancel a pending, queued, or in-flight job by handle.
   - `PENDING_HOT` and `QUEUED` jobs transition immediately to
     `STAG_BG_JIT_CANCELLED`.
   - `COMPILING` jobs are marked cancelled and transition to
     `STAG_BG_JIT_CANCELLED` without binding or publishing once compilation
     finishes.
   - Terminal jobs (`READY`, `FAILED`, `CANCELLED`) and invalid handles are
     no-ops. */
void stag_bg_jit_cancel(stag_bg_jit_t *bg, stag_bg_jit_handle_t handle);

/* Supersede all jobs for `vm_mod` with `revision < min_revision` (both
   existing `PENDING_HOT`/`QUEUED`/`COMPILING` jobs and any future submissions
   with `revision < min_revision`), preventing stale revisions from publishing.
   Revision floors are stored on `session` (zero allocation; persists across
   `stag_bg_jit` destroy/recreate).
   Returns `STAG_INTEROP_OK` on success, or `STAG_INTEROP_ERR_INVALID_ARG` if
   `bg`/`vm_mod` is NULL or `vm_mod` is not registered in `session`. */
stag_interop_status_t stag_bg_jit_supersede(stag_bg_jit_t *bg,
                                            stag_vm_module_t *vm_mod,
                                            uint64_t min_revision);

/* Query the current status of `handle`.
   If `err_copy_out != NULL`: sets `*err_copy_out` to a malloc-allocated copy
   of the error string (caller frees) when returning `STAG_BG_JIT_FAILED`, or
   NULL otherwise.
   For NULL `bg` or unknown/invalid `handle`, returns `STAG_BG_JIT_FAILED`
   (with an error copy if `err_copy_out != NULL`). */
stag_bg_jit_status_t stag_bg_jit_status(stag_bg_jit_t *bg,
                                        stag_bg_jit_handle_t handle,
                                        char **err_copy_out);

/* Wait for `handle` to reach a terminal state (`READY`, `FAILED`, or
   `CANCELLED`) or until `timeout_ms` milliseconds elapse.
   - `timeout_ms == 0`: wait indefinitely until terminal or shutdown.
   - `timeout_ms > 0`: wait up to `timeout_ms` ms; if still non-terminal on
     timeout, returns the current non-terminal status.
   - If `err_copy_out != NULL`: receives a caller-freed copy of the error
     string when the returned status is `STAG_BG_JIT_FAILED`, else NULL. */
stag_bg_jit_status_t stag_bg_jit_wait(stag_bg_jit_t *bg,
                                      stag_bg_jit_handle_t handle,
                                      uint64_t timeout_ms,
                                      char **err_copy_out);

#ifdef __cplusplus
}
#endif

#endif
