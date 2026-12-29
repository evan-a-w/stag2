/* Shared by the ORC worker and linked executables. Keep ABI details such
   as errno, O_CREAT and struct pollfd on the host side of the boundary. */
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <io.h>
#include "host.h"
#ifdef STAG_HOST_WITH_RT
#include "stag_rt.h"
#endif
#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#else
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "host.h"
#ifdef STAG_HOST_WITH_RT
#include "stag_rt.h"
#endif
#include <time.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#endif

#ifdef STAG_HOST_WITH_RT
static stag_host_output_sink_t *get_output_sink(void) {
  stag_rt_t *rt = stag_rt_current();
  return rt ? (stag_host_output_sink_t *)stag_rt_get_output_sink(rt) : NULL;
}

static void set_output_sink(stag_host_output_sink_t *sink) {
  stag_rt_t *rt = stag_rt_current();
  if (rt) stag_rt_set_output_sink(rt, sink);
}
#else
static _Thread_local stag_host_output_sink_t *current_output_sink = NULL;

static stag_host_output_sink_t *get_output_sink(void) {
  return current_output_sink;
}

static void set_output_sink(stag_host_output_sink_t *sink) {
  current_output_sink = sink;
}
#endif

void stag_host_push_output_sink(stag_host_output_sink_t *sink,
                                stag_host_output_fn fn, void *ctx) {
  sink->fn = fn;
  sink->ctx = ctx;
  sink->prev = get_output_sink();
  set_output_sink(sink);
}

void stag_host_pop_output_sink(stag_host_output_sink_t *sink) {
  if (get_output_sink() == sink) {
    set_output_sink(sink->prev);
  }
}

stag_host_output_sink_t *stag_host_current_output_sink(void) {
  return get_output_sink();
}

void stag_host_restore_output_sink(stag_host_output_sink_t *sink) {
  set_output_sink(sink);
}

static uint64_t guest_bytes(uint64_t (*allocate_bytes)(uint64_t), const void *data, size_t size) {
  uint64_t word = allocate_bytes(sizeof(uint64_t) + size);
  if (!word) return 0;
  uint64_t *s = (uint64_t *)(uintptr_t)word;
  *s = size;
  if (size) memcpy(s + 1, data, size);
  return word;
}

#ifdef _WIN32

static int win32_err_to_errno(DWORD err) {
  switch (err) {
  case ERROR_FILE_NOT_FOUND:
  case ERROR_PATH_NOT_FOUND:
  case ERROR_INVALID_DRIVE:
  case ERROR_BAD_NETPATH:
  case ERROR_BAD_PATHNAME:
    return ENOENT;
  case ERROR_ACCESS_DENIED:
  case ERROR_SHARING_VIOLATION:
  case ERROR_LOCK_VIOLATION:
  case ERROR_WRITE_PROTECT:
    return EACCES;
  case ERROR_ALREADY_EXISTS:
  case ERROR_FILE_EXISTS:
    return EEXIST;
  case ERROR_INVALID_HANDLE:
    return EBADF;
  case ERROR_NOT_ENOUGH_MEMORY:
  case ERROR_OUTOFMEMORY:
    return ENOMEM;
  case ERROR_FILENAME_EXCED_RANGE:
    return ENAMETOOLONG;
  case ERROR_INVALID_PARAMETER:
  case ERROR_INVALID_NAME:
    return EINVAL;
  case ERROR_BROKEN_PIPE:
  case ERROR_NO_DATA:
    return EPIPE;
  case ERROR_DISK_FULL:
  case ERROR_HANDLE_DISK_FULL:
    return ENOSPC;
  case ERROR_DIRECTORY:
    return ENOTDIR;
  case ERROR_DIR_NOT_EMPTY:
    return ENOTEMPTY;
  default:
    return EIO;
  }
}

static wchar_t *utf8_to_wide(const char *path, int *err_out) {
  if (!path || !*path) {
    *err_out = ENOENT;
    return NULL;
  }
  int wlen = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, NULL, 0);
  if (wlen <= 0) {
    DWORD werr = GetLastError();
    *err_out = (werr == ERROR_NO_UNICODE_TRANSLATION) ? EILSEQ : win32_err_to_errno(werr);
    return NULL;
  }
  wchar_t *wpath = (wchar_t *)malloc((size_t)wlen * sizeof(wchar_t));
  if (!wpath) {
    *err_out = ENOMEM;
    return NULL;
  }
  if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wpath, wlen) <= 0) {
    DWORD werr = GetLastError();
    free(wpath);
    *err_out = (werr == ERROR_NO_UNICODE_TRANSLATION) ? EILSEQ : win32_err_to_errno(werr);
    return NULL;
  }
  return wpath;
}

static HANDLE open_file_win(const char *path, DWORD access, DWORD disposition, int *err_out) {
  wchar_t *wpath = utf8_to_wide(path, err_out);
  if (!wpath) return INVALID_HANDLE_VALUE;
  HANDLE h = CreateFileW(wpath, access,
                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                         NULL, disposition, FILE_ATTRIBUTE_NORMAL, NULL);
  if (h == INVALID_HANDLE_VALUE) *err_out = win32_err_to_errno(GetLastError());
  free(wpath);
  return h;
}

static HANDLE fd_to_handle(int fd) {
  if (fd < 0) return INVALID_HANDLE_VALUE;
  intptr_t osf = _get_osfhandle(fd);
  if (osf == -1) return INVALID_HANDLE_VALUE;
  if (osf == -2) {
    if (fd == 0) return GetStdHandle(STD_INPUT_HANDLE);
    if (fd == 1) return GetStdHandle(STD_OUTPUT_HANDLE);
    if (fd == 2) return GetStdHandle(STD_ERROR_HANDLE);
    return INVALID_HANDLE_VALUE;
  }
  return (HANDLE)osf;
}

static int write_handle(HANDLE h, const unsigned char *data, size_t size) {
  if (h == INVALID_HANDLE_VALUE || h == NULL) return EBADF;
  while (size) {
    DWORD chunk = size > 0x40000000u ? 0x40000000u : (DWORD)size;
    DWORD n = 0;
    if (!WriteFile(h, data, chunk, &n, NULL)) return win32_err_to_errno(GetLastError());
    if (n == 0) return EIO;
    data += n;
    size -= (size_t)n;
  }
  return 0;
}

static int write_fd(int fd, const unsigned char *data, size_t size, int newline) {
  HANDLE h = fd_to_handle(fd);
  int err = write_handle(h, data, size);
  if (!err && newline) err = write_handle(h, (const unsigned char *)"\n", 1);
  return err;
}

int stag_write_file(const char *path, const unsigned char *data, size_t size) {
  int err = 0;
  HANDLE h = open_file_win(path, GENERIC_WRITE, CREATE_ALWAYS, &err);
  if (h == INVALID_HANDLE_VALUE) return err;
  err = write_handle(h, data, size);
  if (!CloseHandle(h) && !err) err = win32_err_to_errno(GetLastError());
  return err;
}

typedef HANDLE stag_input_handle_t;

static int input_open(const char *path, stag_input_handle_t *out_h) {
  int err = 0;
  HANDLE h = path ? open_file_win(path, GENERIC_READ, OPEN_EXISTING, &err) : fd_to_handle(0);
  if (h == INVALID_HANDLE_VALUE || h == NULL) return path ? err : EBADF;
  *out_h = h;
  return 0;
}

static int input_read(stag_input_handle_t h, unsigned char *buf, size_t max_len,
                      size_t *got, int *eof) {
  DWORD n = 0;
  if (!ReadFile(h, buf, (DWORD)max_len, &n, NULL)) {
    DWORD werr = GetLastError();
    if (werr == ERROR_BROKEN_PIPE || werr == ERROR_HANDLE_EOF) {
      *got = 0;
      *eof = 1;
      return 0;
    }
    return win32_err_to_errno(werr);
  }
  *got = (size_t)n;
  *eof = (n == 0);
  return 0;
}

static int input_close(stag_input_handle_t h) {
  return CloseHandle(h) ? 0 : win32_err_to_errno(GetLastError());
}

#else

static int wait_ready(int fd, short events) {
  struct pollfd p = {fd, events, 0};
  while (poll(&p, 1, -1) < 0)
    if (errno != EINTR) return errno;
  return 0;
}

static int open_file(const char *path, int flags) {
  int fd;
  do {
    fd = open(path, flags | O_CLOEXEC, 0666);
  } while (fd < 0 && errno == EINTR);
  return fd;
}

static int write_bytes(int fd, const unsigned char *data, size_t size) {
  while (size) {
    /* Darwin rejects individual requests larger than INT_MAX. */
    ssize_t n = write(fd, data, size > INT_MAX ? INT_MAX : size);
    if (n > 0) {
      data += n;
      size -= (size_t)n;
    } else if (!n) {
      return EIO;
    } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
      int err = wait_ready(fd, POLLOUT);
      if (err) return err;
    } else if (errno != EINTR) {
      return errno;
    }
  }
  return 0;
}

/* Preserve signals pending before this write. Ignored signals may
   leave nothing pending even if the write failed. */
static void consume_write_signal(const sigset_t *before, int signo) {
  sigset_t pending, one;
  if (sigismember(before, signo) || sigpending(&pending) < 0 ||
      !sigismember(&pending, signo)) return;
  sigemptyset(&one);
  sigaddset(&one, signo);
#ifdef __APPLE__
  /* Darwin lacks sigtimedwait. The host contract gives this thread
     exclusive ownership of synchronous write signals. */
  int received;
  while (sigwait(&one, &received) == EINTR) {}
#else
  struct timespec zero = {0, 0};
  while (sigtimedwait(&one, NULL, &zero) < 0 && errno == EINTR) {}
#endif
}

static int write_fd(int fd, const unsigned char *data, size_t size, int newline) {
  sigset_t mask, old, pending;
  sigemptyset(&mask);
  sigaddset(&mask, SIGPIPE);
  sigaddset(&mask, SIGXFSZ);
  int err = pthread_sigmask(SIG_BLOCK, &mask, &old);
  if (err) return err;
  if (sigpending(&pending) < 0) {
    err = errno;
  } else {
    err = write_bytes(fd, data, size);
    if (!err && newline) err = write_bytes(fd, (const unsigned char *)"\n", 1);
    if (err == EPIPE) consume_write_signal(&pending, SIGPIPE);
    if (err == EFBIG) consume_write_signal(&pending, SIGXFSZ);
  }
  int restore = pthread_sigmask(SIG_SETMASK, &old, NULL);
  return err ? err : restore;
}

int stag_write_file(const char *path, const unsigned char *data, size_t size) {
  int fd = open_file(path, O_WRONLY | O_CREAT | O_TRUNC);
  if (fd < 0) return errno;
  int err = write_fd(fd, data, size, 0);
  /* Retrying close after EINTR may close a re-used descriptor. */
  if (close(fd) < 0 && !err) err = errno;
  return err;
}

typedef int stag_input_handle_t;

static int input_open(const char *path, stag_input_handle_t *out_h) {
  int fd = path ? open_file(path, O_RDONLY) : STDIN_FILENO;
  if (fd < 0) return errno;
  *out_h = fd;
  return 0;
}

static int input_read(stag_input_handle_t fd, unsigned char *buf, size_t max_len,
                      size_t *got, int *eof) {
  for (;;) {
    ssize_t n = read(fd, buf, max_len);
    if (n < 0) {
      if (errno == EINTR) continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK) {
        int err = wait_ready(fd, POLLIN);
        if (!err) continue;
        return err;
      }
      return errno;
    }
    *got = (size_t)n;
    *eof = (n == 0);
    return 0;
  }
}

static int input_close(stag_input_handle_t fd) {
  return close(fd) < 0 ? errno : 0;
}

#endif

int stag_output(int fd, const unsigned char *data, size_t size, int newline) {
  stag_host_output_sink_t *sink = (fd == 1) ? get_output_sink() : NULL;
  if (sink != NULL) {
    set_output_sink(sink->prev);
    if (size > 0 && sink->fn) sink->fn(sink->ctx, data, size);
    if (newline && sink->fn) sink->fn(sink->ctx, (const unsigned char *)"\n", 1);
    set_output_sink(sink);
    return 0;
  }
  return write_fd(fd, data, size, newline);
}

/* A null path reads one line from stdin. Zero result means EOF before
   any bytes on that line. File reads always return a string on success.
   Only the exact final string enters the guest heap. */
int stag_input(const char *path, uint64_t (*allocate_bytes)(uint64_t), uint64_t *out) {
  stag_input_handle_t h;
  int err = input_open(path, &h);
  if (err) return err;
  unsigned char block[8192];
  unsigned char *data = NULL;
  size_t used = 0, capacity = 0;
  int eof = 0;
  for (;;) {
    size_t n = 0;
    err = input_read(h, block, path ? sizeof block : 1u, &n, &eof);
    if (err || eof) break;
    if (!path && block[0] == '\n') {
      if (used && data[used - 1] == '\r') --used;
      break;
    }
    if (n > PTRDIFF_MAX - used) {
      err = EOVERFLOW;
      break;
    }
    if (used + n > capacity) {
      capacity = capacity > PTRDIFF_MAX / 2 ? PTRDIFF_MAX : capacity ? capacity * 2 : (path ? sizeof block : 128);
      unsigned char *larger = (unsigned char *)realloc(data, capacity);
      if (!larger) {
        err = ENOMEM;
        break;
      }
      data = larger;
    }
    memcpy(data + used, block, n);
    used += n;
  }
  if (path) {
    int close_err = input_close(h);
    if (close_err && !err) err = close_err;
  }
  if (!err) {
    if (!path && eof && !used) {
      *out = 0;
    } else {
      *out = guest_bytes(allocate_bytes, data, used);
      if (!*out) err = ENOMEM;
    }
  }
  free(data);
  return err;
}
