#ifndef STAG_FFI_H
#define STAG_FFI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Strings and data pointers are borrowed until the call returns. Bytes
   may contain zeros and have no terminator. Use stag_str_new for results
   and out parameters. The input may be NULL when len is zero.
   Functions declared [@@noalloc] run without an FFI frame or GC rooting:
   they must not call stag_str_new, trigger Stag GC/allocations, re-enter
   Stag code, or retain borrowed stag_str_t pointers past return. */
typedef uint64_t stag_str_t;
const uint8_t *stag_str_data(stag_str_t s);
size_t stag_str_len(stag_str_t s);
stag_str_t stag_str_new(const uint8_t *data, size_t len);

#ifdef __cplusplus
}
#endif
#endif
