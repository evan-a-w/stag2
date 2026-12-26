/* Shared by the ORC worker and linked executables. Keep ABI details such
   as errno, O_CREAT and struct pollfd on the host side of the boundary. */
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

int stag_output(int fd, const unsigned char *data, size_t size, int newline) {
  stag_host_output_sink_t *sink = (fd == STDOUT_FILENO) ? get_output_sink() : NULL;
  if (sink != NULL) {
    set_output_sink(sink->prev);
    if (size > 0 && sink->fn) sink->fn(sink->ctx, data, size);
    if (newline && sink->fn) sink->fn(sink->ctx, (const unsigned char *)"\n", 1);
    set_output_sink(sink);
    return 0;
  }
  return write_fd(fd, data, size, newline);
}

int stag_write_file(const char *path, const unsigned char *data, size_t size) {
  int fd = open_file(path, O_WRONLY | O_CREAT | O_TRUNC);
  if (fd < 0) return errno;
  int err = write_fd(fd, data, size, 0);
  /* Retrying close after EINTR may close a re-used descriptor. */
  if (close(fd) < 0 && !err) err = errno;
  return err;
}

static uint64_t guest_bytes(uint64_t (*allocate_bytes)(uint64_t), const void *data, size_t size) {
  uint64_t word = allocate_bytes(sizeof(uint64_t) + size);
  if (!word) return 0;
  uint64_t *s = (uint64_t *)(uintptr_t)word;
  *s = size;
  if (size) memcpy(s + 1, data, size);
  return word;
}

/* A null path reads one line from stdin. Zero result means EOF before
   any bytes on that line. File reads always return a string on success.
   Only the exact final string enters the guest heap. */
int stag_input(const char *path, uint64_t (*allocate_bytes)(uint64_t), uint64_t *out) {
  int fd = path ? open_file(path, O_RDONLY) : STDIN_FILENO;
  if (fd < 0) return errno;
  unsigned char block[8192];
  unsigned char *data = NULL;
  size_t used = 0, capacity = 0;
  int err = 0;
  int eof = 0;
  for (;;) {
    ssize_t n = read(fd, block, path ? sizeof block : 1);
    if (n < 0) {
      if (errno == EINTR) continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK) {
        err = wait_ready(fd, POLLIN);
        if (!err) continue;
      } else {
        err = errno;
      }
      break;
    }
    if (!n) {
      eof = 1;
      break;
    }
    if (!path && block[0] == '\n') {
      if (used && data[used - 1] == '\r') --used;
      break;
    }
    if ((size_t)n > PTRDIFF_MAX - used) {
      err = EOVERFLOW;
      break;
    }
    if (used + (size_t)n > capacity) {
      capacity = capacity > PTRDIFF_MAX / 2 ? PTRDIFF_MAX : capacity ? capacity * 2 : (path ? sizeof block : 128);
      unsigned char *larger = (unsigned char *)realloc(data, capacity);
      if (!larger) {
        err = ENOMEM;
        break;
      }
      data = larger;
    }
    memcpy(data + used, block, (size_t)n);
    used += (size_t)n;
  }
  if (path && close(fd) < 0 && !err) err = errno;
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
