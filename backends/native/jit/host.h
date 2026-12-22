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

#ifdef __cplusplus
}
#endif
