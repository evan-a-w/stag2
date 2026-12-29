#ifndef STAG_ORC_H
#define STAG_ORC_H

#include "stag_rt_symbols.h"
#include <stddef.h>

#if defined(_WIN32)
#  if defined(STAG_ORC_EXPORTS)
#    define STAG_ORC_API __declspec(dllexport)
#  else
#    define STAG_ORC_API
#  endif
#else
#  define STAG_ORC_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef struct stag_orc stag_orc_t;

/* Lifetime:
   Each loaded Stag module's <prefix>_init(rt) MUST be called exactly once
   before calling <prefix>_entry(rt) (re-calling <prefix>_init traps), and
   binds that loaded module to that single stag_rt_t instance for its lifetime.

   stag_rt_destroy(rt) MUST be called before stag_orc_destroy(orc) for any
   runtime initialised with modules loaded into orc. No stag_rt_* operation
   (including GC, root scanning, or exception formatting) that may reference
   JIT-mapped globals, statics, or descriptors may occur after
   stag_orc_destroy(orc).

   Thread safety:
   stag_orc_load_ir and stag_orc_lookup are thread-safe and internally
   synchronised on the same stag_orc_t instance (IR parsing and PassBuilder
   optimisation run concurrently outside the mutex on a fresh per-call
   TargetMachine). Loaded IR modules' static constructors / initialisers MUST
   NOT call back into the same stag_orc_t (re-entrant stag_orc_* calls during
   stag_orc_load_ir would deadlock). Tiered LLVM IR modules loaded concurrently
   on background threads (e.g. via stag_bg_jit, matching
   Native_llvm.Emit.tiered_module_) MUST be constructor-free (no
   @llvm.global_ctors) and callback-free so module initialisation never touches
   stag_rt_t or re-enters ORC/interop from a worker thread. stag_orc_destroy
   must only be called once no other thread is calling into orc or executing
   code owned by orc.
   Note that stag_rt_t itself remains single-mutator per thread. */

/* Create a persistent LLVM ORC LLJIT session at opt_level (0..3) using
   caller-supplied runtime and host symbol tables (so a shared libstag_orc
   never links libstag_rt.a or duplicates _Thread_local stag_rt_t *current).
   Both rt_syms[0..rt_count-1] and host_syms[0..host_count-1] are registered
   in __stag_rt__ ahead of host_jd and process symbols.
   On failure returns NULL and, if err_out is non-NULL, sets *err_out
   to a heap-allocated error string that the caller frees with free(). */
STAG_ORC_API stag_orc_t *stag_orc_create_with_symbols(int opt_level,
                                         const stag_rt_symbol_t *rt_syms,
                                         size_t rt_count,
                                         const stag_rt_symbol_t *host_syms,
                                         size_t host_count,
                                         char **err_out);

/* Create a persistent LLVM ORC LLJIT session at opt_level (0..3),
   resolving runtime symbols (stag_rt_*, stag_str_*, stag_input,
   stag_output, stag_write_file) ahead of host process symbols.
   Available when linked statically with libstag_rt.a (delegates to
   stag_orc_create_with_symbols).
   On failure returns NULL and, if err_out is non-NULL, sets *err_out
   to a heap-allocated error string that the caller frees with free(). */
STAG_ORC_API stag_orc_t *stag_orc_create(int opt_level, char **err_out);

/* Parse, verify, optionally optimise, and load LLVM IR text (of exact length
   ir_len bytes; need not be NUL-terminated) into its own JITDylib named
   module_name, linked to the host/runtime symbols.
   ir_text may be NULL only when ir_len == 0 (loads an empty module).
   Uses the default opt_level configured at stag_orc_create.
   Returns 0 on success, non-zero on failure (populating *err_out). */
STAG_ORC_API int stag_orc_load_ir(stag_orc_t *orc, const char *module_name,
                     const char *ir_text, size_t ir_len, char **err_out);

/* Same as stag_orc_load_ir, but runs the per-module LLVM IR PassBuilder
   optimisation pipeline at explicit opt_level (0..3) rather than orc's
   default opt_level (note: LLJIT's backend codegen still uses the
   CodeGenOptLevel configured at stag_orc_create).
   Returns 0 on success, non-zero on failure (populating *err_out). */
STAG_ORC_API int stag_orc_load_ir_opt(stag_orc_t *orc, const char *module_name,
                         const char *ir_text, size_t ir_len,
                         int opt_level, char **err_out);

/* Look up an exported symbol defined in module_name.
   Returns the symbol address on success, or NULL on failure
   (populating *err_out). */
STAG_ORC_API void *stag_orc_lookup(stag_orc_t *orc, const char *module_name,
                      const char *symbol, char **err_out);

/* Define an absolute host symbol visible to all modules loaded into orc
   (placed after __stag_rt__ and ahead of process symbols so it works without
   -rdynamic on Linux and macOS, and cannot shadow runtime symbols).
   Idempotent if name is already defined with the exact same addr; fails if
   name is already defined with a different addr or belongs to __stag_rt__.
   Returns 0 on success, non-zero on failure (populating *err_out). */
STAG_ORC_API int stag_orc_define_symbol(stag_orc_t *orc, const char *name,
                           void *addr, char **err_out);

/* Claim exclusive interop-session ownership of orc (thread-safe, protected by
   orc->mu). Prevents two stag_interop_session_t instances from attaching to
   the same stag_orc_t (which would cause double-bind races on @stag.bind_done
   and conflicting symbol ownership).
   Returns 0 on success, non-zero if orc or owner is NULL or already owned. */
STAG_ORC_API int stag_orc_claim_owner(stag_orc_t *orc, void *owner);

/* Release exclusive interop-session ownership of orc iff current owner == owner.
   Returns 0 on success, non-zero if orc or owner is NULL or owner does not match. */
STAG_ORC_API int stag_orc_release_owner(stag_orc_t *orc, void *owner);

/* Atomically claim a tiered module's @<prefix>_bind entry-point address
   `bind_addr` on `orc` (thread-safe, protected by orc->mu). Claims persist
   for the entire lifetime of `orc` (surviving interop session teardown when
   `orc` is borrowed) so no successor session can re-invoke @<prefix>_bind on
   an already-bound ORC module (which would trap on @stag.bind_done).
   Returns 0 if newly claimed, -1 if orc/bind_addr is NULL or already claimed. */
STAG_ORC_API int stag_orc_claim_bind_addr(stag_orc_t *orc, void *bind_addr);

/* Atomically reserve `module_name` on `orc` (thread-safe, protected by
   orc->mu) so duplicate module names are deterministically rejected upfront
   for the entire lifetime of `orc` (including across recreated `stag_bg_jit_t`
   managers or modules already loaded via `stag_orc_load_ir`).
   `stag_orc_load_ir` / `stag_orc_load_ir_opt` still permit loading a reserved
   name once (after which `orc`'s loaded-module table rejects any second load).
   Returns 0 if newly reserved, -1 if orc/module_name is NULL/empty or already
   loaded or reserved. */
STAG_ORC_API int stag_orc_reserve_module_name(stag_orc_t *orc, const char *module_name);

/* Deinitialise all loaded modules and destroy the ORC session.
   NULL is a no-op. */
STAG_ORC_API void stag_orc_destroy(stag_orc_t *orc);

#ifdef __cplusplus
}
#endif

#endif
