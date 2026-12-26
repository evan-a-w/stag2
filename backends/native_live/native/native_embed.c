/* Link-only Stag FFI adapters. Keep the VM runtime namespace private and
 * convert C's machine words to the pointer ABI used by traced box values. */
#include "../../native/interop/stag_live.h"

#pragma GCC visibility push(hidden)
int64_t native_embed_host_table_create(int64_t n) {
    return stag_live_host_table_create(n);
}
int64_t native_embed_host_table_set_ptr(int64_t table, int64_t slot, void *box) {
    return stag_live_host_table_set_ptr(table, slot, (uintptr_t)box);
}
int64_t native_embed_instance_create(int64_t kind, int64_t opt, int64_t hot,
                                    int64_t table, void *output) {
    return stag_live_instance_create(kind, opt, hot, table, (uintptr_t)output);
}
int64_t native_embed_instance_create_revised(int64_t old, int64_t table) {
    return stag_live_instance_create_revised(old, table);
}
int64_t native_embed_instance_is_busy(int64_t id) {
    return stag_live_instance_is_busy(id);
}
int64_t native_embed_instance_global_state(int64_t id, stag_str_t key) {
    return stag_live_instance_global_state(id, key);
}
int64_t native_embed_instance_copy_shared_global(int64_t old, stag_str_t from,
                                               int64_t next, stag_str_t to) {
    return stag_live_instance_copy_shared_global(old, from, next, to);
}
int64_t native_embed_instance_copy_exn_tag(int64_t old, int64_t next, stag_str_t key) {
    return stag_live_instance_copy_exn_tag(old, next, key);
}
void native_embed_supersede(int64_t id) { stag_live_supersede(id); }
void native_embed_destroy_instance(int64_t id) { stag_live_destroy_instance(id); }
int64_t native_embed_load_expr(int64_t id, stag_str_t bytes, stag_str_t ir,
                               stag_str_t prefix, int64_t result, stag_str_t shared, stag_str_t *err) {
    return stag_live_load_expr(id, bytes, ir, prefix, result, shared, err);
}
void *native_embed_eval_box_ret(int64_t expr, int64_t fuel, int64_t *status, stag_str_t *err) {
    return (void *)(uintptr_t)stag_live_eval_box_ret(expr, fuel, status, err);
}
int64_t native_embed_status(int64_t expr, stag_str_t *err) {
    return stag_live_status(expr, err);
}
int64_t native_embed_wait(int64_t expr, int64_t timeout, stag_str_t *err) {
    return stag_live_wait(expr, timeout, err);
}
int64_t native_embed_run_program(stag_str_t bytes, stag_str_t ir, stag_str_t prefix,
                                 int64_t bg, int64_t opt, stag_str_t args, int64_t *code, stag_str_t *err) {
    return stag_live_run_program(bytes, ir, prefix, bg, opt, args, code, err);
}
#pragma GCC visibility pop
