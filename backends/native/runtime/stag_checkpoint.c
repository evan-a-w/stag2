#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

static int events_fd = -1;

__attribute__((constructor))
static void stag_checkpoint_init(void) {
  const char *path = getenv("STAG_EVENTS_FILE");
  if (!path || !*path) return;
  int fd;
  do fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  while (fd < 0 && errno == EINTR);
  if (fd < 0) {
    perror("stag2_checkpoint: cannot open STAG_EVENTS_FILE");
    _exit(1);
  }
  unsetenv("STAG_EVENTS_FILE");
  events_fd = fd;
}

void stag2_checkpoint(int64_t marker) {
  if (events_fd < 0) {
    fputs("stag2_checkpoint: STAG_EVENTS_FILE is not set\n", stderr);
    _exit(1);
  }
  if (fflush(stdout) != 0) {
    perror("stag2_checkpoint: fflush(stdout)");
    _exit(1);
  }
  off_t offset = lseek(STDOUT_FILENO, 0, SEEK_CUR);
  if (offset < 0) {
    perror("stag2_checkpoint: cannot read guest stdout offset");
    _exit(1);
  }
  char buf[64];
  int len = snprintf(buf, sizeof buf, "checkpoint %" PRId64 " %" PRId64 "\n",
                     marker, (int64_t)offset);
  if (len < 0 || (size_t)len >= sizeof buf) {
    fputs("stag2_checkpoint: formatting error\n", stderr);
    _exit(1);
  }
  size_t written = 0;
  while (written < (size_t)len) {
    ssize_t n = write(events_fd, buf + written, (size_t)len - written);
    if (n <= 0) {
      if (n < 0 && errno == EINTR) continue;
      if (n < 0) perror("stag2_checkpoint: write");
      else fputs("stag2_checkpoint: short write\n", stderr);
      _exit(1);
    }
    written += (size_t)n;
  }
}
