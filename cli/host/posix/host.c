#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stag_ffi.h>
#include "../../../backends/native/jit/host.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <crt_externs.h>
#include <mach-o/dyld.h>
#include <sys/random.h>
#endif

static char **environment(void) {
#ifdef __APPLE__
  return *_NSGetEnviron();
#else
  extern char **environ;
  return environ;
#endif
}
typedef stag_str_t Str;

/* Status is errno, or missing for an absent optional result. */
enum { missing = -1 };

static Str string(const char *s) {
  return stag_str_new((const uint8_t *)s, strlen(s));
}

static int copy_text(const uint8_t *data, size_t n, char **out) {
  if (memchr(data, 0, n)) return EINVAL;
  char *s = malloc(n + 1);
  if (!s) return ENOMEM;
  memcpy(s, data, n);
  s[n] = 0;
  *out = s;
  return 0;
}

static int text(Str value, char **out) {
  return copy_text(stag_str_data(value), stag_str_len(value), out);
}

Str host_error(int64_t status) { return string(strerror((int)status)); }

int64_t host_env(Str key, Str *out) {
  char *name;
  int err = text(key, &name);
  if (err) return err;
  if (!*name || strchr(name, '=')) err = EINVAL;
  else {
    const char *v = getenv(name);
    if (v) *out = string(v);
    else err = missing;
  }
  free(name);
  return err;
}

int64_t host_clock(void) {
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts)) return -1;
  return ts.tv_sec * INT64_C(1000000000) + ts.tv_nsec;
}

int64_t host_cpu_count(void) {
  long n = sysconf(_SC_NPROCESSORS_ONLN);
  return n >= 1 ? (int64_t)n : 1;
}

int64_t host_pid(void) {
  return (int64_t)getpid();
}

int64_t host_os(void) {
#ifdef __APPLE__
  return 1;
#else
  return 0;
#endif
}

int64_t host_stack_kb(void) {
  struct rlimit lim;
  const rlim_t target = 256 * 1024 * 1024;
  if (getrlimit(RLIMIT_STACK, &lim)) return 0;
  struct rlimit next = {lim.rlim_max < target ? lim.rlim_max : target, lim.rlim_max};
  int rc = setrlimit(RLIMIT_STACK, &next);
#ifdef __APPLE__
  if (rc && errno == EINVAL && next.rlim_cur > 65532 * 1024) {
    next.rlim_cur = 65532 * 1024;
    rc = setrlimit(RLIMIT_STACK, &next);
  }
#endif
  if (!rc) lim = next;
  return (lim.rlim_cur > target ? target : lim.rlim_cur) / 1024;
}

/* A sequence of u32le byte lengths and raw bytes, shared with Source.Binary. */
struct frame { uint8_t *data; size_t size, capacity; };

static int append(struct frame *f, const char *s) {
  size_t n = strlen(s);
  if (n > UINT32_MAX || f->size > PTRDIFF_MAX - 4 - n) return EOVERFLOW;
  size_t needed = f->size + 4 + n;
  if (needed > f->capacity) {
    size_t cap = needed > PTRDIFF_MAX / 2 ? needed : 2 * needed;
    uint8_t *p = realloc(f->data, cap);
    if (!p) return ENOMEM;
    f->data = p;
    f->capacity = cap;
  }
  for (int i = 0; i < 4; ++i) f->data[f->size++] = n >> (8 * i);
  memcpy(f->data + f->size, s, n);
  f->size += n;
  return 0;
}

static int finish(struct frame *f, int err, Str *out) {
  if (!err) *out = stag_str_new(f->data, f->size);
  free(f->data);
  return err;
}

int64_t host_environment(Str *out) {
  struct frame f = {0};
  int err = 0;
  char **env = environment();
  if (env)
    for (char **s = env; *s && !err; ++s)
      if (strchr(*s, '=')) err = append(&f, *s);
  return finish(&f, err, out);
}

static int open_directory(int parent, const char *name, int flags, DIR **out) {
  int fd;
  do fd = openat(parent, name, O_RDONLY | O_DIRECTORY | O_CLOEXEC | flags);
  while (fd < 0 && errno == EINTR);
  if (fd < 0) return errno;
  *out = fdopendir(fd);
  if (*out) return 0;
  int err = errno;
  close(fd);
  return err;
}

static int entries(DIR *dir, struct frame *names) {
  for (;;) {
    errno = 0;
    struct dirent *entry = readdir(dir);
    if (!entry) {
      if (errno == EINTR) continue;
      return errno;
    }
    const char *s = entry->d_name;
    if (!strcmp(s, ".") || !strcmp(s, "..")) continue;
    int err = append(names, s);
    if (err) return err;
  }
}

int64_t host_names(Str value, Str *out) {
  char *path;
  int err = text(value, &path);
  if (err) return err;
  DIR *dir;
  err = open_directory(AT_FDCWD, path, 0, &dir);
  free(path);
  if (err) return err;
  struct frame f = {0};
  err = entries(dir, &f);
  if (closedir(dir) && !err) err = errno;
  return finish(&f, err, out);
}

int64_t host_revision(Str value, Str *out) {
  char *path;
  int err = text(value, &path);
  if (err) return err;
  struct stat st;
  if (stat(path, &st)) {
    err = errno == ENOENT || errno == ENOTDIR ? missing : errno;
  } else {
#ifdef __APPLE__
    struct timespec mt = st.st_mtimespec, ct = st.st_ctimespec;
#else
    struct timespec mt = st.st_mtim, ct = st.st_ctim;
#endif
    char stamp[160];
    snprintf(stamp, sizeof stamp, "%ju:%ju:%jd:%jd:%ld:%jd:%ld",
             (uintmax_t)st.st_dev, (uintmax_t)st.st_ino, (intmax_t)st.st_size,
             (intmax_t)mt.tv_sec, mt.tv_nsec, (intmax_t)ct.tv_sec, ct.tv_nsec);
    *out = string(stamp);
  }
  free(path);
  return err;
}

int64_t host_kind(Str value, int64_t *out) {
  char *path;
  int err = text(value, &path);
  if (err) return err;
  struct stat st;
  *out = 0;
  if (lstat(path, &st)) {
    if (errno != ENOENT) err = errno;
  } else if (S_ISDIR(st.st_mode)) *out = 2;
  else if (S_ISLNK(st.st_mode) && stat(path, &st)) err = errno;
  else if (S_ISREG(st.st_mode)) *out = 1;
  free(path);
  return err;
}

static int stat_kind(Str value, int directory, uint8_t *out) {
  char *path;
  int err = text(value, &path);
  if (err) return err;
  struct stat st;
  if (stat(path, &st)) err = errno == ENOENT ? missing : errno;
  else *out = directory ? S_ISDIR(st.st_mode) : S_ISREG(st.st_mode);
  free(path);
  return err;
}

int64_t host_stat(Str value, uint8_t *out) { return stat_kind(value, 0, out); }
int64_t host_directory(Str value, uint8_t *out) { return stat_kind(value, 1, out); }

int64_t host_size(Str value, int64_t *out) {
  char *path;
  int err = text(value, &path);
  if (err) return err;
  struct stat st;
  if (stat(path, &st)) err = errno;
  else *out = st.st_size;
  free(path);
  return err;
}

int64_t host_mkdir(Str value) {
  char *path;
  int err = text(value, &path);
  if (err) return err;
  if (mkdir(path, 0777)) {
    err = errno;
    struct stat st;
    if (err == EEXIST && !lstat(path, &st) && S_ISDIR(st.st_mode)) err = 0;
  }
  free(path);
  return err;
}

int64_t host_acquire_lock(Str value, int64_t *fd_out) {
  char *path;
  int err = text(value, &path);
  if (err) return err;
  if (!*path) { free(path); return EINVAL; }
  struct timespec start;
  if (clock_gettime(CLOCK_MONOTONIC, &start) < 0) {
    err = errno;
    free(path);
    return err;
  }
  int fd;
  do fd = open(path, O_CREAT | O_RDWR | O_CLOEXEC, 0644);
  while (fd < 0 && errno == EINTR);
  free(path);
  if (fd < 0) return errno;
  int64_t delay_ms = 10;
  for (;;) {
    if (flock(fd, LOCK_EX | LOCK_NB) == 0) {
      *fd_out = (int64_t)fd;
      return 0;
    }
    if (errno == EINTR) continue;
    if (errno != EWOULDBLOCK && errno != EAGAIN) {
      err = errno;
      close(fd);
      return err;
    }
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) < 0) {
      err = errno;
      close(fd);
      return err;
    }
    int64_t elapsed_ms = (now.tv_sec - start.tv_sec) * 1000
                       + (now.tv_nsec - start.tv_nsec) / 1000000;
    if (elapsed_ms >= 120000) {
      close(fd);
      return ETIMEDOUT;
    }
    struct timespec req = {delay_ms / 1000, (delay_ms % 1000) * 1000000L}, rem;
    while (nanosleep(&req, &rem) < 0 && errno == EINTR) req = rem;
    if (delay_ms < 100) delay_ms = delay_ms * 2 > 100 ? 100 : delay_ms * 2;
  }
}

int64_t host_release_lock(int64_t fd_val) {
  int fd = (int)fd_val;
  int unlock_err = 0;
  while (flock(fd, LOCK_UN) < 0) {
    if (errno != EINTR) { unlock_err = errno; break; }
  }
  int close_err = close(fd) < 0 ? errno : 0;
  return unlock_err ? unlock_err : close_err;
}

int64_t host_rename(Str from, Str to) {
  char *src, *dst;
  int err = text(from, &src);
  if (err) return err;
  err = text(to, &dst);
  if (!err) {
    if (rename(src, dst)) err = errno;
    free(dst);
  }
  free(src);
  return err;
}

int64_t host_remove(Str value) {
  char *path;
  int err = text(value, &path);
  if (err) return err;
  if (unlink(path) && errno != ENOENT) err = errno;
  free(path);
  return err;
}

struct cursor { const uint8_t *p; size_t left; };

static int field(struct cursor *c, char **out) {
  if (c->left < 4) return EINVAL;
  size_t n = 0;
  for (int i = 0; i < 4; ++i) n |= (size_t)c->p[i] << (8*i);
  if (n > c->left - 4) return EINVAL;
  int err = copy_text(c->p + 4, n, out);
  c->p += n + 4;
  c->left -= n + 4;
  return err;
}

static int remove_at(int parent, const char *name) {
  struct stat st;
  if (fstatat(parent, name, &st, AT_SYMLINK_NOFOLLOW))
    return errno == ENOENT ? 0 : errno;
  int directory = S_ISDIR(st.st_mode);
  if (directory) {
    DIR *dir;
    int err = open_directory(parent, name, O_NOFOLLOW, &dir);
    if (err) return err == ENOENT ? 0 : err;
    /* Snapshot before mutating the directory. Some filesystems invalidate
       readdir offsets on unlink. Keep the descriptor as the lookup root. */
    struct frame names = {0};
    err = entries(dir, &names);
    struct cursor c = {names.data, names.size};
    while (!err && c.left) {
      char *child;
      err = field(&c, &child);
      if (!err) {
        err = remove_at(dirfd(dir), child);
        free(child);
      }
    }
    free(names.data);
    if (closedir(dir) && !err) err = errno;
    if (err) return err;
  }
  return unlinkat(parent, name, directory ? AT_REMOVEDIR : 0) && errno != ENOENT ? errno : 0;
}

int64_t host_remove_tree(Str value) {
  char *path;
  int err = text(value, &path);
  if (err) return err;
  size_t n = strlen(path);
  while (n && path[n-1] == '/') path[--n] = 0;
  const char *base = strrchr(path, '/');
  base = base ? base + 1 : path;
  err = !n || !strcmp(base, ".") || !strcmp(base, "..") ? EINVAL : remove_at(AT_FDCWD, path);
  free(path);
  return err;
}

static int canonical(const char *path, Str *out) {
  char *p = realpath(path, NULL);
  if (!p) return errno;
  *out = string(p);
  free(p);
  return 0;
}

int64_t host_realpath(Str value, Str *out) {
  char *path;
  int err = text(value, &path);
  if (err) return err;
  err = canonical(path, out);
  free(path);
  return err == ENOENT ? missing : err;
}

static int link_target(const char *path, Str *out) {
  for (size_t n = 256; n <= PTRDIFF_MAX; n *= 2) {
    char *buf = malloc(n);
    if (!buf) return ENOMEM;
    ssize_t len = readlink(path, buf, n);
    int err = len < 0 ? errno : 0;
    if (!err && (size_t)len < n) *out = stag_str_new((uint8_t *)buf, len);
    free(buf);
    if (err || (size_t)len < n) return err;
  }
  return EOVERFLOW;
}

int64_t host_readlink(Str value, Str *out) {
  char *path;
  int err = text(value, &path);
  if (err) return err;
  err = link_target(path, out);
  free(path);
  return err == ENOENT || err == EINVAL ? missing : err;
}

int64_t host_executable(Str *out) {
#ifdef __APPLE__
  uint32_t n = 0;
  _NSGetExecutablePath(NULL, &n);
  char *path = malloc(n);
  if (!path) return ENOMEM;
  int err = _NSGetExecutablePath(path, &n) ? EIO : canonical(path, out);
  free(path);
  return err;
#else
  int err = link_target("/proc/self/exe", out);
  if (err) return err;
  struct stat exe, file;
  if (stat("/proc/self/exe", &exe)) return errno;
  char *path;
  err = text(*out, &path);
  if (err) return err;
  if (stat(path, &file)) err = errno;
  else if (exe.st_dev != file.st_dev || exe.st_ino != file.st_ino) err = ENOENT;
  free(path);
  return err;
#endif
}

static int publish_bytes(int parent, const char *name, const unsigned char *data, size_t size, int executable) {
  struct stat info;
  int existing = fstatat(parent, name, &info, AT_SYMLINK_NOFOLLOW) == 0;
  if (!existing && errno != ENOENT) return errno;
  if (existing && !S_ISREG(info.st_mode)) return EINVAL;

  unsigned char nonce[16];
  if (getentropy(nonce, sizeof nonce)) return errno;
  char temp[sizeof ".stag-" + 2 * sizeof nonce] = ".stag-";
  for (size_t i = 0; i < sizeof nonce; ++i)
    snprintf(temp + sizeof ".stag-" - 1 + 2 * i, 3, "%02x", (unsigned)nonce[i]);
  if (!strcmp(temp, name)) return EEXIST;
  int fd;
  mode_t mode = executable ? 0777 : (existing ? 0600 : 0666);
  do fd = openat(parent, temp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, mode);
  while (fd < 0 && errno == EINTR);
  if (fd < 0) return errno;
  int err = stag_output(fd, data, size, 0);
  if (!err && existing && !executable) {
    int rc;
    do rc = fchmod(fd, info.st_mode & 0777);
    while (rc < 0 && errno == EINTR);
    if (rc < 0) err = errno;
  }
  if (close(fd) < 0 && !err) err = errno;
  if (!err && renameat(parent, temp, parent, name) < 0) err = errno;
  if (err) (void)unlinkat(parent, temp, 0);
  return err;
}

static int replace_file(const char *path, const unsigned char *data, size_t size, int executable) {
  /* Let the filesystem resolve the original parent including symlinks
     and .., then anchor every operation to the same directory. */
  const char *slash = strrchr(path, '/');
  const char *name = slash ? slash + 1 : path;
  if (!*name) return EINVAL;
  char *dir = slash ? strndup(path, (size_t)(name - path)) : strdup(".");
  if (!dir) return ENOMEM;
#if defined(O_PATH)
  int flags = O_PATH;
#elif defined(O_SEARCH)
  int flags = O_SEARCH;
#else
  int flags = O_RDONLY;
#endif
  int parent;
  do parent = open(dir, flags | O_DIRECTORY | O_CLOEXEC); while (parent < 0 && errno == EINTR);
  int err = parent < 0 ? errno : publish_bytes(parent, name, data, size, executable);
  if (parent >= 0) (void)close(parent);
  free(dir);
  return err;
}


int64_t host_replace(Str value, Str contents, uint8_t executable) {
  char *path;
  int err = text(value, &path);
  if (err) return err;
  err = replace_file(path, stag_str_data(contents), stag_str_len(contents), executable);
  free(path);
  return err;
}

static int temp_path_in(const char *dir, const char *prefix, char **out) {
  if (strchr(prefix, '/')) return EINVAL;
  char *root = realpath(dir, NULL);
  if (!root) return errno;
  size_t n = strlen(root) + strlen(prefix) + sizeof "/XXXXXX";
  *out = malloc(n);
  if (*out) snprintf(*out, n, "%s%s%sXXXXXX", root, !strcmp(root, "/") ? "" : "/", prefix);
  free(root);
  return *out ? 0 : ENOMEM;
}

static int temp_path(const char *prefix, char **out) {
  const char *dir = getenv("TMPDIR");
  if (!dir || !*dir) dir = "/tmp";
  return temp_path_in(dir, prefix, out);
}

int64_t host_temp_dir(Str value, Str *out) {
  char *prefix, *path;
  int err = text(value, &prefix);
  if (err) return err;
  err = temp_path(prefix, &path);
  free(prefix);
  if (err) return err;
  if (!mkdtemp(path)) err = errno;
  else *out = string(path);
  free(path);
  return err;
}

int64_t host_temp_dir_in(Str dir_val, Str prefix_val, Str *out) {
  char *dir, *prefix, *path = NULL;
  int err = text(dir_val, &dir);
  if (err) return err;
  err = text(prefix_val, &prefix);
  if (!err) {
    err = temp_path_in(dir, prefix, &path);
    free(prefix);
  }
  free(dir);
  if (err) return err;
  if (!mkdtemp(path)) err = errno;
  else *out = string(path);
  free(path);
  return err;
}

int64_t host_temp_file(Str contents, Str *out) {
  char *path;
  int err = temp_path("stag-", &path);
  if (err) return err;
  int fd = mkostemp(path, O_CLOEXEC);
  if (fd < 0) err = errno;
  else {
    err = stag_output(fd, stag_str_data(contents), stag_str_len(contents), 0);
    if (close(fd) && !err) err = errno;
    if (err) unlink(path);
    else *out = string(path);
  }
  free(path);
  return err;
}

static int reap_child(pid_t child, int *status) {
  pid_t result;
  do {
    result = waitpid(child, status, 0);
  } while (result < 0 && errno == EINTR);
  return result < 0 ? errno : 0;
}

/* A deadline expiry has its own negative ABI status. Positive errno
   values, including ETIMEDOUT from a filesystem, remain errors. */
enum { deadline_expired = -1 };

struct deadline {
  int group;
  struct timespec start;
  int64_t timeout_ms;
};

static int remaining(const struct deadline *d, int64_t *left) {
  struct timespec now;
  if (clock_gettime(CLOCK_MONOTONIC, &now) < 0) return errno;
  const int64_t max_ms = INT64_MAX / INT64_C(1000000);
  const int64_t max_sec = INT64_MAX / INT64_C(1000000000) - 1;
  int64_t limit_ns = (d->timeout_ms > max_ms ? max_ms : d->timeout_ms) * INT64_C(1000000);
  int64_t dsec = (int64_t)now.tv_sec - (int64_t)d->start.tv_sec;
  if (dsec > max_sec) { *left = 0; return deadline_expired; }
  int64_t elapsed = dsec < 0 ? 0 : dsec * INT64_C(1000000000) + ((int64_t)now.tv_nsec - (int64_t)d->start.tv_nsec);
  if (elapsed < 0) elapsed = 0;
  *left = limit_ns - elapsed;
  return *left > 0 ? 0 : deadline_expired;
}

/* Bound only the requested child. Never install a process-wide SIGALRM
   handler or consume another worker's SIGCHLD. */
static int poll_child(pid_t child, const struct deadline *d, int *status) {
  for (;;) {
    pid_t result = waitpid(child, status, WNOHANG);
    if (result == child) return 0;
    if (result < 0 && errno != EINTR) return errno;
    int64_t left;
    int err = remaining(d, &left);
    if (err) return err;
    struct timespec delay = {0, left < 10000000 ? left : 10000000};
    if (nanosleep(&delay, NULL) < 0 && errno != EINTR) return errno;
  }
}

static int wait_child(pid_t child, const struct deadline *d, int *status) {
  if (!d->timeout_ms) return reap_child(child, status);
  int err = poll_child(child, d, status);
  if (!err || err == ECHILD) return err;
  pid_t target = d->group ? -child : child;
  kill(target, SIGTERM);
  struct deadline grace = {.timeout_ms = 500};
  if (!clock_gettime(CLOCK_MONOTONIC, &grace.start) && !poll_child(child, &grace, status)) {
    if (d->group) kill(target, SIGKILL);
    return err;
  }
  if (kill(target, SIGKILL) < 0 && errno != ESRCH) err = errno;
  int failure = reap_child(child, status);
  return failure ? failure : err;
}

/* Spawn a file directly. Do not allow command lookup to fall back to a
   shell on ENOEXEC. Empty PATH entries denote the working directory. */
static int executable(const char *path) {
  if (access(path, X_OK)) return errno;
  struct stat st;
  if (stat(path, &st)) return errno;
  return S_ISREG(st.st_mode) ? 0 : EACCES;
}

static int resolve_command(const char *name, char **out) {
  if (strchr(name, '/')) {
    int err = executable(name);
    if (err) return err;
    *out = strdup(name);
    return *out ? 0 : ENOMEM;
  }
  const char *path = getenv("PATH");
  char *fallback = NULL;
  if (!path) {
    size_t size = confstr(_CS_PATH, NULL, 0);
    if (!size) return ENOENT;
    fallback = malloc(size);
    if (!fallback) return ENOMEM;
    if (confstr(_CS_PATH, fallback, size) != size) { free(fallback); return ENOENT; }
    path = fallback;
  }
  size_t len = strlen(name);
  char *file = malloc(strlen(path) + len + 2);
  if (!file) { free(fallback); return ENOMEM; }
  int err, denied = 0;
  for (;;) {
    size_t n = strcspn(path, ":");
    memcpy(file, path, n);
    size_t slash = n && path[n-1] != '/';
    if (slash) file[n] = '/';
    memcpy(file + n + slash, name, len + 1);
    err = executable(file);
    if (err == EACCES) denied = 1;
    else if (err != ENOENT && err != ENOTDIR && err != ENAMETOOLONG) break;
    if (!path[n]) {
      if (denied) err = EACCES;
      break;
    }
    path += n + 1;
  }
  free(fallback);
  if (err) free(file);
  else *out = file;
  return err;
}

enum stream { inherit, null_device, file_path };
struct redirect { enum stream kind; char *path; };

static int redirect_fd(const struct redirect *r, int stream, int *fd) {
  const char *path = r->kind == null_device ? "/dev/null" : r->path;
  int flags = stream ? O_WRONLY | O_CREAT | O_TRUNC : O_RDONLY;
  int f;
  do f = open(path, flags | O_CLOEXEC, 0666); while (f < 0 && errno == EINTR);
  if (f < 0) return errno;
  if (f <= STDERR_FILENO) {
    int copy;
    do copy = fcntl(f, F_DUPFD_CLOEXEC, 3); while (copy < 0 && errno == EINTR);
    int err = copy < 0 ? errno : 0;
    close(f);
    if (err) return err;
    f = copy;
  }
  *fd = f;
  return 0;
}

/* Resolve before opening output files. Search failures cannot truncate a
   destination and redirection failures cannot trigger a second PATH search. */
static int launch(pid_t *child, char **argv, char **envp, posix_spawnattr_t *attr,
                  const struct redirect streams[3], const struct deadline *d) {
  char *file;
  int err = resolve_command(argv[0], &file);
  if (err) return err;
  posix_spawn_file_actions_t actions;
  err = posix_spawn_file_actions_init(&actions);
  if (err) { free(file); return err; }
  int fds[] = {-1, -1, -1};
  for (int i = 0; i < 3 && !err; ++i) {
    if (streams[i].kind == inherit) continue;
    int same = i == 2 && streams[1].kind == file_path && streams[2].kind == file_path
               && !strcmp(streams[1].path, streams[2].path);
    if (!same) err = redirect_fd(&streams[i], i, &fds[i]);
    if (!err) err = posix_spawn_file_actions_adddup2(&actions, fds[same ? 1 : i], i);
  }
  if (!err && d->timeout_ms) {
    int64_t left;
    err = remaining(d, &left);
  }
  if (!err) {
    static char *empty_env[] = {NULL};
    char **env = envp ? envp : environment();
    err = posix_spawn(child, file, &actions, attr, argv, env ? env : empty_env);
  }
  for (int i = 0; i < 3; ++i) if (fds[i] >= 0) close(fds[i]);
  posix_spawn_file_actions_destroy(&actions);
  free(file);
  return err;
}

static int spawn_argv(char **argv, int64_t timeout_ms, const struct redirect streams[3], int64_t *out) {
  if (!argv[0] || !argv[0][0] || timeout_ms < 0 || timeout_ms > INT32_MAX) return EINVAL;
  pid_t child;
  /* Background writers can receive SIGTTOU even with redirected stdin. */
  int tty = 0;
  for (int i = 0; i < 3; ++i)
    if (streams[i].kind == inherit && isatty(i)) tty = 1;
  struct deadline d = {.timeout_ms = timeout_ms, .group = timeout_ms && !tty};
  int err = 0;
  struct sigaction disposition;
  if (!err && sigaction(SIGCHLD, NULL, &disposition) < 0) err = errno;
  if (!err && (disposition.sa_handler != SIG_DFL ||
               (disposition.sa_flags & SA_NOCLDWAIT))) err = ECHILD;
  posix_spawnattr_t attr;
  if (!err && !(err = posix_spawnattr_init(&attr))) {
    sigset_t mask;
    sigemptyset(&mask);
    err = posix_spawnattr_setsigmask(&attr, &mask);
    sigaddset(&mask, SIGTERM);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGPIPE);
    if (!err) err = posix_spawnattr_setsigdefault(&attr, &mask);
    short flags = POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF;
    if (!err && d.group) {
      err = posix_spawnattr_setpgroup(&attr, 0);
      flags |= POSIX_SPAWN_SETPGROUP;
    }
    if (!err) err = posix_spawnattr_setflags(&attr, flags);
    if (!err && timeout_ms && clock_gettime(CLOCK_MONOTONIC, &d.start) < 0) err = errno;
    if (!err) err = launch(&child, argv, NULL, &attr, streams, &d);
    posix_spawnattr_destroy(&attr);
  }
  if (err) return err;
  int status;
  err = wait_child(child, &d, &status);
  if (err) return err;
  *out = WIFSIGNALED(status) ? -WTERMSIG(status) : WEXITSTATUS(status);
  return 0;
}

static int parse_spawn_command(Str command, struct redirect streams[3],
                               char ***argv_out, size_t *count_out) {
  struct cursor c = {stag_str_data(command), stag_str_len(command)};
  int err = 0;
  for (int i = 0; i < 3 && !err; ++i) {
    if (!c.left || *c.p > file_path) { err = EINVAL; break; }
    streams[i].kind = *c.p++;
    --c.left;
    if (streams[i].kind == file_path) err = field(&c, &streams[i].path);
  }
  char **argv = NULL;
  size_t count = 0;
  if (!err && !(argv = calloc(c.left / 4 + 1, sizeof *argv))) err = ENOMEM;
  while (!err && c.left) err = field(&c, &argv[count++]);
  if (err) {
    for (size_t i = 0; i < count; ++i) free(argv[i]);
    free(argv);
    for (int i = 0; i < 3; ++i) { free(streams[i].path); streams[i].path = NULL; }
    return err;
  }
  *argv_out = argv;
  *count_out = count;
  return 0;
}

static void free_spawn_command(struct redirect streams[3], char **argv, size_t count) {
  for (size_t i = 0; i < count; ++i) free(argv[i]);
  free(argv);
  for (int i = 0; i < 3; ++i) free(streams[i].path);
}

int64_t host_spawn(Str command, int64_t timeout, int64_t *out) {
  struct redirect streams[3] = {0};
  char **argv = NULL;
  size_t count = 0;
  int err = parse_spawn_command(command, streams, &argv, &count);
  if (!err) err = spawn_argv(argv, timeout, streams, out);
  free_spawn_command(streams, argv, count);
  return err;
}

/* ---- Async OS process pool ---- */

struct async_proc {
  int64_t id;
  pid_t pid;
};

static struct async_proc *async_procs = NULL;
static size_t async_proc_count = 0;
static size_t async_proc_cap = 0;
static int64_t next_async_proc_id = 1;

static int find_async_proc(int64_t id, size_t *index_out) {
  for (size_t i = 0; i < async_proc_count; ++i) {
    if (async_procs[i].id == id) {
      *index_out = i;
      return 1;
    }
  }
  return 0;
}

static void remove_async_proc_at(size_t index) {
  if (index + 1 < async_proc_count) {
    async_procs[index] = async_procs[async_proc_count - 1];
  }
  --async_proc_count;
}

static void free_env_list(char **envp, size_t count) {
  if (!envp) return;
  for (size_t i = 0; i < count; ++i) free(envp[i]);
  free(envp);
}

static int build_child_env(Str overrides, char ***envp_out, size_t *count_out) {
  *envp_out = NULL;
  *count_out = 0;
  struct cursor c = {stag_str_data(overrides), stag_str_len(overrides)};
  if (!c.left) return 0;

  size_t ov_cap = 8, ov_count = 0;
  char **keys = malloc(ov_cap * sizeof *keys);
  char **vals = malloc(ov_cap * sizeof *vals);
  if (!keys || !vals) { free(keys); free(vals); return ENOMEM; }

  int err = 0;
  while (!err && c.left) {
    if (ov_count == ov_cap) {
      size_t next = ov_cap * 2;
      char **nk = realloc(keys, next * sizeof *nk);
      char **nv = realloc(vals, next * sizeof *nv);
      if (!nk || !nv) {
        if (nk) keys = nk;
        if (nv) vals = nv;
        err = ENOMEM;
        break;
      }
      keys = nk; vals = nv; ov_cap = next;
    }
    char *k = NULL, *v = NULL;
    err = field(&c, &k);
    if (!err) {
      /* UINT32_MAX denotes deletion. Zero remains an empty value. */
      if (c.left >= 4 && !memcmp(c.p, "\xff\xff\xff\xff", 4)) {
        c.p += 4;
        c.left -= 4;
      } else err = field(&c, &v);
    }
    if (!err && (!k[0] || strchr(k, '='))) err = EINVAL;
    if (err) { free(k); free(v); break; }
    keys[ov_count] = k;
    vals[ov_count] = v;
    ++ov_count;
  }

  char **out = NULL;
  size_t len = 0;
  if (!err) {
    char **base = environment();
    size_t base_count = 0;
    if (base) while (base[base_count]) ++base_count;
    out = calloc(base_count + ov_count + 1, sizeof *out);
    if (!out) err = ENOMEM;
    for (size_t i = 0; !err && i < base_count; ++i) {
      out[len] = strdup(base[i]);
      if (!out[len]) err = ENOMEM;
      else ++len;
    }
    for (size_t i = 0; !err && i < ov_count; ++i) {
      size_t klen = strlen(keys[i]);
      char *entry = NULL;
      if (vals[i]) {
        size_t vlen = strlen(vals[i]);
        entry = malloc(klen + 1 + vlen + 1);
        if (!entry) { err = ENOMEM; break; }
        memcpy(entry, keys[i], klen);
        entry[klen] = '=';
        memcpy(entry + klen + 1, vals[i], vlen + 1);
      }
      int replaced = entry == NULL;
      for (size_t j = 0; j < len; ) {
        if (strncmp(out[j], keys[i], klen) == 0 && out[j][klen] == '=') {
          if (!replaced) {
            free(out[j]);
            out[j] = entry;
            replaced = 1;
            ++j;
          } else {
            free(out[j]);
            out[j] = out[--len];
            out[len] = NULL;
          }
        } else {
          ++j;
        }
      }
      if (!replaced) out[len++] = entry;
    }
    if (!err) out[len] = NULL;
  }

  for (size_t i = 0; i < ov_count; ++i) { free(keys[i]); free(vals[i]); }
  free(keys);
  free(vals);
  if (err) {
    free_env_list(out, len);
    return err;
  }
  *envp_out = out;
  *count_out = len;
  return 0;
}

static int64_t spawn_async_impl(Str command, const Str *env_bytes, int64_t *id_out) {
  struct redirect streams[3] = {0};
  char **argv = NULL;
  size_t count = 0;
  char **envp = NULL;
  size_t env_count = 0;
  int err = parse_spawn_command(command, streams, &argv, &count);
  if (!err && (!argv[0] || !argv[0][0])) err = EINVAL;
  if (!err && env_bytes) err = build_child_env(*env_bytes, &envp, &env_count);
  struct sigaction disposition;
  if (!err && sigaction(SIGCHLD, NULL, &disposition) < 0) err = errno;
  if (!err && (disposition.sa_handler != SIG_DFL ||
               (disposition.sa_flags & SA_NOCLDWAIT))) err = ECHILD;
  if (!err && async_proc_count == async_proc_cap) {
    size_t cap = async_proc_cap ? async_proc_cap * 2 : 16;
    struct async_proc *grown = realloc(async_procs, cap * sizeof *grown);
    if (!grown) err = ENOMEM;
    else { async_procs = grown; async_proc_cap = cap; }
  }
  pid_t child = -1;
  if (!err) {
    posix_spawnattr_t attr;
    err = posix_spawnattr_init(&attr);
    if (!err) {
      sigset_t mask;
      sigemptyset(&mask);
      err = posix_spawnattr_setsigmask(&attr, &mask);
      sigaddset(&mask, SIGTERM);
      sigaddset(&mask, SIGINT);
      sigaddset(&mask, SIGPIPE);
      if (!err) err = posix_spawnattr_setsigdefault(&attr, &mask);
      if (!err) err = posix_spawnattr_setpgroup(&attr, 0);
      if (!err) err = posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGMASK |
                                                  POSIX_SPAWN_SETSIGDEF |
                                                  POSIX_SPAWN_SETPGROUP);
      struct deadline none = {0};
      if (!err) err = launch(&child, argv, envp, &attr, streams, &none);
      posix_spawnattr_destroy(&attr);
    }
  }
  free_env_list(envp, env_count);
  free_spawn_command(streams, argv, count);
  if (err) return err;
  int64_t id = next_async_proc_id++;
  async_procs[async_proc_count++] = (struct async_proc){.id = id, .pid = child};
  *id_out = id;
  return 0;
}

int64_t host_spawn_async(Str command, int64_t *id_out) {
  return spawn_async_impl(command, NULL, id_out);
}

int64_t host_spawn_async_env(Str command, Str env_bytes, int64_t *id_out) {
  return spawn_async_impl(command, &env_bytes, id_out);
}

static int parse_id_list(Str bytes, int64_t **ids_out, size_t *count_out) {
  size_t n = stag_str_len(bytes);
  if (n % 8 != 0) return EINVAL;
  size_t count = n / 8;
  if (count == 0) {
    *ids_out = NULL;
    *count_out = 0;
    return 0;
  }
  int64_t *ids = malloc(count * sizeof *ids);
  if (!ids) return ENOMEM;
  const uint8_t *p = stag_str_data(bytes);
  for (size_t i = 0; i < count; ++i) {
    uint64_t v = 0;
    for (int b = 0; b < 8; ++b) v |= (uint64_t)p[i * 8 + (size_t)b] << (8 * b);
    ids[i] = (int64_t)v;
  }
  *ids_out = ids;
  *count_out = count;
  return 0;
}

int64_t host_wait_any(Str ids_bytes, int64_t timeout_ms, int64_t *out_id, int64_t *out_status) {
  int64_t *ids = NULL;
  size_t count = 0;
  int err = parse_id_list(ids_bytes, &ids, &count);
  if (err) return err;
  if (count == 0) return missing;
  for (size_t i = 0; i < count; ++i) {
    size_t idx;
    if (!find_async_proc(ids[i], &idx)) {
      free(ids);
      return EINVAL;
    }
  }
  struct deadline d = {.timeout_ms = timeout_ms > 0 ? timeout_ms : 0};
  if (timeout_ms > 0 && clock_gettime(CLOCK_MONOTONIC, &d.start) < 0) {
    err = errno;
    free(ids);
    return err;
  }
  int64_t sleep_ns = 200000; /* 0.2 ms initial backoff, capped at 5 ms */
  for (;;) {
    for (size_t i = 0; i < count; ++i) {
      size_t idx;
      if (!find_async_proc(ids[i], &idx)) { free(ids); return EINVAL; }
      int status = 0;
      pid_t r = waitpid(async_procs[idx].pid, &status, WNOHANG);
      if (r == async_procs[idx].pid) {
        *out_id = ids[i];
        *out_status = WIFSIGNALED(status) ? -WTERMSIG(status) : WEXITSTATUS(status);
        remove_async_proc_at(idx);
        free(ids);
        return 0;
      }
      if (r < 0 && errno != EINTR) {
        err = errno;
        free(ids);
        return err;
      }
    }
    if (timeout_ms == 0) {
      free(ids);
      return missing;
    }
    int64_t wait_ns = sleep_ns;
    if (timeout_ms > 0) {
      int64_t left = 0;
      int rem_err = remaining(&d, &left);
      if (rem_err) {
        free(ids);
        return rem_err == deadline_expired ? missing : rem_err;
      }
      if (left < wait_ns) wait_ns = left;
    }
    struct timespec req = {wait_ns / 1000000000, wait_ns % 1000000000};
    if (nanosleep(&req, NULL) < 0 && errno != EINTR) {
      err = errno;
      free(ids);
      return err;
    }
    if (sleep_ns < 5000000) {
      sleep_ns *= 2;
      if (sleep_ns > 5000000) sleep_ns = 5000000;
    }
  }
}

int64_t host_kill_process(int64_t id) {
  size_t idx;
  if (!find_async_proc(id, &idx)) return ESRCH;
  /* Only signal groups whose leader we still own and have not reaped. */
  if (kill(-async_procs[idx].pid, SIGKILL) < 0 && errno != ESRCH) return errno;
  return 0;
}


int64_t host_read_stdin(Str *out) {
  uint8_t buffer[16384];
  ssize_t n;
  for (;;) {
    n = read(STDIN_FILENO, buffer, sizeof buffer);
    if (n >= 0) break;
    if (errno == EINTR) continue;
    if (errno != EAGAIN && errno != EWOULDBLOCK) return errno;
    struct pollfd input = {.fd = STDIN_FILENO, .events = POLLIN};
    if (poll(&input, 1, -1) < 0 && errno != EINTR) return errno;
  }
  *out = stag_str_new(buffer, (size_t)n);
  return 0;
}

int64_t host_write_stdout(Str data) {
  return stag_output(STDOUT_FILENO, stag_str_data(data), stag_str_len(data), 0);
}

int64_t host_stderr(Str data) {
  return stag_output(STDERR_FILENO, stag_str_data(data), stag_str_len(data), 0);
}
