#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <io.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

static HANDLE events_handle = INVALID_HANDLE_VALUE;

__attribute__((constructor))
static void stag_checkpoint_init(void) {
  DWORD needed = GetEnvironmentVariableW(L"STAG_EVENTS_FILE", NULL, 0);
  if (needed == 0) return;
  wchar_t *wpath = malloc((size_t)needed * sizeof(wchar_t));
  if (!wpath) {
    fputs("stag2_checkpoint: out of memory\n", stderr);
    _exit(1);
  }
  DWORD len = GetEnvironmentVariableW(L"STAG_EVENTS_FILE", wpath, needed);
  if (len == 0) {
    free(wpath);
    return;
  }
  if (len >= needed) {
    free(wpath);
    fputs("stag2_checkpoint: STAG_EVENTS_FILE changed during init\n", stderr);
    _exit(1);
  }
  HANDLE h = CreateFileW(wpath, GENERIC_WRITE,
                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                         NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
  DWORD err = (h == INVALID_HANDLE_VALUE) ? GetLastError() : 0;
  free(wpath);
  if (h == INVALID_HANDLE_VALUE) {
    fprintf(stderr, "stag2_checkpoint: cannot open STAG_EVENTS_FILE (error %lu)\n",
            (unsigned long)err);
    _exit(1);
  }
  (void)_wputenv_s(L"STAG_EVENTS_FILE", L"");
  events_handle = h;
}

void stag2_checkpoint(int64_t marker) {
  if (events_handle == INVALID_HANDLE_VALUE) {
    fputs("stag2_checkpoint: STAG_EVENTS_FILE is not set\n", stderr);
    _exit(1);
  }
  if (fflush(stdout) != 0) {
    perror("stag2_checkpoint: fflush(stdout)");
    _exit(1);
  }
  intptr_t osf = _get_osfhandle(1);
  HANDLE out_h = (osf == -2) ? GetStdHandle(STD_OUTPUT_HANDLE)
               : (osf == -1) ? INVALID_HANDLE_VALUE
               : (HANDLE)osf;
  LARGE_INTEGER zero;
  LARGE_INTEGER pos;
  zero.QuadPart = 0;
  pos.QuadPart = 0;
  if (out_h == INVALID_HANDLE_VALUE || out_h == NULL ||
      !SetFilePointerEx(out_h, zero, &pos, FILE_CURRENT)) {
    fprintf(stderr, "stag2_checkpoint: cannot read guest stdout offset (error %lu)\n",
            (unsigned long)GetLastError());
    _exit(1);
  }
  char buf[64];
  int len = snprintf(buf, sizeof buf, "checkpoint %" PRId64 " %" PRId64 "\n",
                     marker, (int64_t)pos.QuadPart);
  if (len < 0 || (size_t)len >= sizeof buf) {
    fputs("stag2_checkpoint: formatting error\n", stderr);
    _exit(1);
  }
  size_t written = 0;
  while (written < (size_t)len) {
    DWORD n = 0;
    if (!WriteFile(events_handle, buf + written, (DWORD)((size_t)len - written), &n, NULL)) {
      fprintf(stderr, "stag2_checkpoint: write (error %lu)\n", (unsigned long)GetLastError());
      _exit(1);
    }
    if (n == 0) {
      fputs("stag2_checkpoint: short write\n", stderr);
      _exit(1);
    }
    written += (size_t)n;
  }
}
#else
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
#endif
