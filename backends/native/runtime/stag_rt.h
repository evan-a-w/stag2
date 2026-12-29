#ifndef STAG_RT_H
#define STAG_RT_H
#include "stag_abi.h"
#include "stag_ffi.h"
#include <stdbool.h>
#include <stdio.h>

/* Single mutator. Descriptors and registered ranges must outlive the
   registration. All traced words must be initialised at every safepoint. */
typedef struct stag_rt stag_rt_t;
stag_rt_t *stag_rt_init(void);
stag_rt_t *stag_rt_current(void);
/* ABI v2 entry point emitted by generated LLVM IR: requires the inline
   call_args prefix at offset STAG_CALL_ARGS_OFFSET in struct stag_rt. */
stag_rt_t *stag_rt_init_v2(void);
/* Bracket calls to C. Store returned strings in traced slots before leaving.
   Marks are nested and must be released in reverse order. */
size_t stag_rt_ffi_enter(stag_rt_t *rt);
void stag_rt_ffi_leave(stag_rt_t *rt, size_t mark);
/* Suspend and resume FFI stag_str_new permission across C -> Stag re-entry
   while keeping outer FFI pins intact for the enclosing C frame. */
bool stag_rt_ffi_suspend(stag_rt_t *rt);
void stag_rt_ffi_resume(stag_rt_t *rt, bool saved);
void stag_rt_destroy(stag_rt_t *rt);
/* Scratch buffer for tailcc overflow arguments. Not traced by GC and
   overwritten by the next wide call; callers and callees must transfer
   overflow words immediately with no intervening GC, allocation, or
   re-entrant wide call. */
uint64_t *stag_rt_call_args(stag_rt_t *rt, size_t count);
void *stag_rt_empty_block(void);
void *stag_rt_empty_bytes(void);
void *stag_rt_gc_alloc(stag_rt_t *rt, uint64_t header);
void *stag_rt_gc_alloc_array(stag_rt_t *rt, const stag_array_desc_t *desc, size_t capacity);
void *stag_rt_heap_block_start(const stag_rt_t *rt, const void *address);
size_t stag_rt_live_words(const stag_rt_t *rt);
size_t stag_rt_arena_count(const stag_rt_t *rt);
void stag_rt_collect(stag_rt_t *rt);
bool stag_rt_gc_check_invariants(const stag_rt_t *rt);
void stag_rt_register_roots(stag_rt_t *rt, void *slots, size_t words);
void stag_rt_unregister_roots(stag_rt_t *rt, void *slots);
/* Immortal blocks may refer only to immortal blocks. */
void *stag_rt_static_alloc(stag_rt_t *rt, uint64_t header, size_t capacity);
void stag_rt_register_static_blocks(stag_rt_t *rt, const void *const *blocks, size_t count);

/* Regions close in LIFO order. Keep the shadow frame current at entry
   linked until normal exit. Only that frame and its descendants may hold
   pointers into this region. Exception unwinding restores the saved chain
   and clears all surviving frames for each discarded region. */
stag_region_mark_t stag_rt_region_enter(stag_rt_t *rt);
void stag_rt_region_exit(stag_rt_t *rt, stag_region_mark_t mark);
stag_region_mark_t stag_rt_region_current(const stag_rt_t *rt);
stag_region_mark_t stag_rt_region_set(stag_rt_t *rt, stag_region_mark_t mark);
void *stag_rt_region_alloc_in(stag_rt_t *rt, stag_region_mark_t mark, uint64_t header, size_t capacity);
void *stag_rt_region_alloc(stag_rt_t *rt, uint64_t header, size_t capacity);
bool stag_rt_data_stack_contains(const stag_rt_t *rt, const void *p);
stag_shadow_stack_abi_t *stag_rt_shadow(stag_rt_t *rt);
void stag_rt_shadow_enter_chunk(stag_rt_t *rt, size_t bytes);
void stag_rt_shadow_leave_chunk(stag_rt_t *rt);
uint64_t *stag_rt_shadow_push(stag_rt_t *rt, const stag_shadow_frame_desc_t *desc);
void stag_rt_shadow_pop(stag_rt_t *rt);

enum stag_exn_id { STAG_DIVISION_BY_ZERO, STAG_INVALID_ARGUMENT, STAG_FAILURE, STAG_SYS_ERROR };
void stag_rt_register_exn(stag_rt_t *rt, uint32_t id, const char *name);
uint32_t stag_rt_alloc_exn_tag(stag_rt_t *rt, const char *name);
int64_t stag_rt_fresh_tag(stag_rt_t *rt);
/* Push before calling STAG_SETJMP(frame.state.env) in the handler's own
   activation. Pair normal return with pop. A raise pops before STAG_LONGJMP.
   Keep locals modified after STAG_SETJMP volatile if used by the handler. */
void stag_rt_exn_push(stag_rt_t *rt, stag_exn_frame_t *frame);
void stag_rt_exn_pop(stag_rt_t *rt, stag_exn_frame_t *frame);
_Noreturn void stag_rt_raise(stag_rt_t *rt, void *exn);
void *stag_rt_take_exn(stag_rt_t *rt);
void stag_rt_write_exn(const stag_rt_t *rt, FILE *out, const void *exn, bool newline);
void stag_rt_print_exn(const stag_rt_t *rt, FILE *out, const void *exn);
uint64_t stag_rt_monotonic_ns(stag_rt_t *rt);
void stag_rt_suite_diagnostic(stag_rt_t *rt, const void *exn);
void stag_rt_print_string(stag_rt_t *rt, stag_str_t x);
stag_str_t stag_rt_str_new(stag_rt_t *rt, const uint8_t *data, size_t len);
void stag_rt_print_endline(stag_rt_t *rt, stag_str_t x);
void stag_rt_prerr_endline(stag_rt_t *rt, stag_str_t x);
void stag_rt_print_int(stag_rt_t *rt, int64_t x);
void stag_rt_print_char(stag_rt_t *rt, uint8_t x);
void stag_rt_flush(stag_rt_t *rt);
stag_str_t stag_rt_read_line(stag_rt_t *rt);
stag_str_t stag_rt_read_file(stag_rt_t *rt, stag_str_t x);
void stag_rt_write_file(stag_rt_t *rt, stag_str_t x, stag_str_t y);
stag_str_t stag_rt_argv(stag_rt_t *rt);
_Noreturn void stag_rt_exit(stag_rt_t *rt, int64_t x);
uint8_t stag_rt_string_equal(stag_rt_t *rt, stag_str_t x, stag_str_t y);
int64_t stag_rt_string_compare(stag_rt_t *rt, stag_str_t x, stag_str_t y);
stag_str_t stag_rt_string_append(stag_rt_t *rt, stag_str_t x, stag_str_t y);
stag_str_t stag_rt_string_sub(stag_rt_t *rt, stag_str_t x, int64_t y, int64_t z);
stag_str_t stag_rt_string_concat(stag_rt_t *rt, stag_str_t x, stag_str_t y);
stag_str_t stag_rt_string_of_char_array(stag_rt_t *rt, uint64_t arr, int64_t pos, int64_t len);
uint64_t stag_rt_string_to_char_array(stag_rt_t *rt, stag_str_t s);
stag_str_t stag_rt_int_to_string(stag_rt_t *rt, int64_t x);
stag_str_t stag_rt_char_to_string(stag_rt_t *rt, uint8_t x);
uint8_t stag_rt_char_of_code(stag_rt_t *rt, int64_t x);
int64_t stag_rt_int_div(stag_rt_t *rt, int64_t x, int64_t y);
int64_t stag_rt_int_rem(stag_rt_t *rt, int64_t x, int64_t y);
_Noreturn void stag_rt_invalid(stag_rt_t *rt, stag_str_t x);
/* stag_rt_set_args registers OS main(argc, argv) startup arguments (on Windows
   it upgrades to lossless UTF-8 via GetCommandLineW/CommandLineToArgvW, owned
   by the runtime until stag_rt_destroy). stag_rt_set_args_utf8 installs a
   caller-supplied UTF-8 slice directly without taking ownership (for runners,
   live-engine overrides, and tests). */
void stag_rt_set_args(stag_rt_t *rt, int32_t x, char ** y);
void stag_rt_set_args_utf8(stag_rt_t *rt, int32_t x, char ** y);
void stag_rt_get_args(const stag_rt_t *rt, int32_t *argc_out, char ***argv_out);
/* Per-stag_rt_t live-engine state, two-phase teardown hooks, and scoped output
   sink. Kept strictly per-rt (never process-global) so independent stag_rt_t
   instances on different threads never interfere or race on teardown. */
void *stag_rt_get_live_state(const stag_rt_t *rt);
void stag_rt_set_live_state(stag_rt_t *rt, void *state,
                            void (*pre_destroy)(stag_rt_t *, void *),
                            void (*post_destroy)(void *));
void *stag_rt_get_output_sink(const stag_rt_t *rt);
void stag_rt_set_output_sink(stag_rt_t *rt, void *sink);
#endif
