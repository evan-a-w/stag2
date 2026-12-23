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
/* Bracket calls to C. Store returned strings in traced slots before leaving.
   Marks are nested and must be released in reverse order. */
size_t stag_rt_ffi_enter(stag_rt_t *rt);
void stag_rt_ffi_leave(stag_rt_t *rt, size_t mark);
void stag_rt_destroy(stag_rt_t *rt);
void *stag_empty_block(void);
void *stag_empty_bytes(void);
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

stag_region_mark_t stag_rt_region_enter(stag_rt_t *rt);
void stag_rt_region_exit(stag_rt_t *rt, stag_region_mark_t mark);
void *stag_rt_region_alloc(stag_rt_t *rt, uint64_t header, size_t capacity);
bool stag_rt_data_stack_contains(const stag_rt_t *rt, const void *p);
stag_shadow_stack_abi_t *stag_rt_shadow(stag_rt_t *rt);
void stag_rt_shadow_enter_chunk(stag_rt_t *rt, size_t bytes);
void stag_rt_shadow_leave_chunk(stag_rt_t *rt);
uint64_t *stag_rt_shadow_push(stag_rt_t *rt, const stag_shadow_frame_desc_t *desc);
void stag_rt_shadow_pop(stag_rt_t *rt);

enum stag_exn_id { STAG_DIVISION_BY_ZERO, STAG_INVALID_ARGUMENT, STAG_FAILURE, STAG_SYS_ERROR };
void stag_rt_register_exn(stag_rt_t *rt, unsigned id, const char *name);
/* Push before calling _setjmp(frame.state.env) in the handler's own
   activation. Pair normal return with pop. A raise pops before _longjmp.
   Keep locals modified after _setjmp volatile if used by the handler. */
void stag_rt_exn_push(stag_rt_t *rt, stag_exn_frame_t *frame);
void stag_rt_exn_pop(stag_rt_t *rt, stag_exn_frame_t *frame);
_Noreturn void stag_rt_raise(stag_rt_t *rt, void *exn);
void *stag_rt_take_exn(stag_rt_t *rt);
void stag_rt_print_exn(const stag_rt_t *rt, FILE *out, const void *exn);
#endif
