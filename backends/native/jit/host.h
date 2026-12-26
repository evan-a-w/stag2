#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Return zero or a POSIX error number. No adapter may exit the process. */
int stag_output(int fd, const unsigned char *data, size_t size, int newline);
int stag_write_file(const char *path, const unsigned char *data, size_t size);
int stag_input(const char *path, uint64_t (*allocate_bytes)(uint64_t), uint64_t *out);

/* Scoped per-runtime stdout output sink hook (intercepts stag_output(1, ...)
   ONLY; does not affect stderr or stag_write_file). While invoking fn, the
   sink is temporarily popped to prev so callbacks printing to host stdout do
   not recurse. Must be popped in LIFO order (including on exception unwind). */
typedef void (*stag_host_output_fn)(void *ctx, const unsigned char *data, size_t size);
typedef struct stag_host_output_sink {
  stag_host_output_fn fn;
  void *ctx;
  struct stag_host_output_sink *prev;
} stag_host_output_sink_t;

void stag_host_push_output_sink(stag_host_output_sink_t *sink,
                                stag_host_output_fn fn, void *ctx);
void stag_host_pop_output_sink(stag_host_output_sink_t *sink);
stag_host_output_sink_t *stag_host_current_output_sink(void);
void stag_host_restore_output_sink(stag_host_output_sink_t *sink);

#ifdef __cplusplus
}
#endif
