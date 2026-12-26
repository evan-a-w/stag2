#ifndef STAG_RT_SYMBOLS_H
#define STAG_RT_SYMBOLS_H
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const char *name;
    void (*addr)(void);
} stag_rt_symbol_t;

const stag_rt_symbol_t *stag_rt_exported_symbols(size_t *count);

#ifdef __cplusplus
}
#endif
#endif
