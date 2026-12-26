#ifndef STAG_LIVE_H
#define STAG_LIVE_H

#include "stag_ffi.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Engine kinds for stag_live_instance_create (mirrors Session.Engine.t). */
typedef enum {
    STAG_LIVE_ENGINE_VM = 0,
    STAG_LIVE_ENGINE_BACKGROUND_JIT = 1,
    STAG_LIVE_ENGINE_NATIVE_JIT = 2,
} stag_live_engine_t;

/* JIT status codes returned by stag_live_status / stag_live_wait
   (mirrors Session.Engine.jit_status). */
typedef enum {
    STAG_LIVE_JIT_PENDING_HOT = 0,
    STAG_LIVE_JIT_QUEUED = 1,
    STAG_LIVE_JIT_COMPILING = 2,
    STAG_LIVE_JIT_READY = 3,
    STAG_LIVE_JIT_FAILED = 4,
    STAG_LIVE_JIT_CANCELLED = 5,
    STAG_LIVE_JIT_NOT_APPLICABLE = 6,
} stag_live_jit_status_t;

/* Evaluation result codes returned by stag_live_eval_box / stag_live_eval_box_ret. */
typedef enum {
    STAG_LIVE_EVAL_OK = 0,
    STAG_LIVE_EVAL_BUSY = 1,
    STAG_LIVE_EVAL_ERROR = 2,
} stag_live_eval_status_t;

/* --------------------------------------------------------------------------
 * Host -> Guest zero-copy root table (scoped to stag_rt_current())
 *
 * Holds GC-rooted box[T] pointers (registered with stag_rt_register_roots)
 * and optional untraced scalar words. Bound privately to "__stag_live_host_slot"
 * inside ORC and stag_vm_load_live modules with exact ABI (i64, i64) -> ptr(gc).
 * -------------------------------------------------------------------------- */
int64_t stag_live_host_table_create(int64_t count);
int64_t stag_live_host_table_set_ptr(int64_t table_id, int64_t slot, uint64_t gc_box_ptr);
int64_t stag_live_host_table_set_word(int64_t table_id, int64_t slot, uint64_t word);
uint64_t stag_live_host_get_ptr(int64_t table_id, int64_t slot);
uint64_t stag_live_host_get_word(int64_t table_id, int64_t slot);

/* --------------------------------------------------------------------------
 * Live instance lifecycle & shared globals / revise retention
 * -------------------------------------------------------------------------- */
int64_t stag_live_instance_create(int64_t engine_kind,
                                  int64_t opt_level,
                                  int64_t hot_threshold,
                                  int64_t host_table_id,
                                  uint64_t output_closure_box);
int64_t stag_live_instance_create_revised(int64_t parent_inst_id,
                                          int64_t host_table_id);
int64_t stag_live_instance_is_busy(int64_t inst_id);
int64_t stag_live_instance_global_state(int64_t inst_id, stag_str_t key);
/* Copies between distinct instances in the current runtime only. */
int64_t stag_live_instance_copy_shared_global(int64_t old_inst_id,
                                              stag_str_t old_key,
                                              int64_t new_inst_id,
                                              stag_str_t new_key);
/* Copy a single verified-compatible user exception tag from old_inst to new_inst.
   Returns 0 on success (including if not yet allocated in old_inst), -1 on error. */
int64_t stag_live_instance_copy_exn_tag(int64_t old_inst_id,
                                        int64_t new_inst_id,
                                        stag_str_t exn_name);

void stag_live_supersede(int64_t inst_id);
void stag_live_destroy_instance(int64_t inst_id);

/* --------------------------------------------------------------------------
 * Live expression loading, execution & JIT status/wait
 * -------------------------------------------------------------------------- */
int64_t stag_live_load_expr(int64_t inst_id,
                            stag_str_t vm_bytes,
                            stag_str_t tiered_ir,
                            stag_str_t prefix,
                            int64_t result_global_idx,
                            stag_str_t shared_globals_desc,
                            stag_str_t *err_out);

int64_t stag_live_eval_box(int64_t expr_id,
                           int64_t fuel,
                           uint64_t *box_out,
                           stag_str_t *err_out);

/* Typed return-value wrapper around stag_live_eval_box for polymorphic box['a]
   C FFI. Stores status (STAG_LIVE_EVAL_*) in *status_out and returns the GC
   box['a] pointer on OK, or stag_rt_empty_block() on BUSY/ERROR. */
uint64_t stag_live_eval_box_ret(int64_t expr_id,
                                int64_t fuel,
                                int64_t *status_out,
                                stag_str_t *err_out);

int64_t stag_live_status(int64_t expr_id, stag_str_t *err_out);
int64_t stag_live_wait(int64_t expr_id, int64_t timeout_ms, stag_str_t *err_out);

/* --------------------------------------------------------------------------
 * In-process CLI program execution (--vm and --background-jit)
 * -------------------------------------------------------------------------- */
int64_t stag_live_run_program(stag_str_t vm_bytes,
                              stag_str_t tiered_ir,
                              stag_str_t prefix,
                              int64_t use_bg_jit,
                              int64_t opt_level,
                              stag_str_t argv_packed,
                              int64_t *exit_code_out,
                              stag_str_t *err_out);

/* Live code, including closures returned to the host, remains valid until
   stag_rt_destroy. Only destroy the runtime after guest execution unwinds. */

#ifdef __cplusplus
}
#endif

#endif
