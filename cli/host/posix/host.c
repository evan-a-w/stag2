#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stag_ffi.h>
#include "../../../backends/native/jit/host.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#include <sys/random.h>
#endif

extern char **environ;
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

uint8_t host_darwin(void) {
#ifdef __APPLE__
  return 1;
#else
  return 0;
#endif
}

int64_t host_stack_kb(void) {
  struct rlimit lim;
  const rlim_t target = 256 * 1024 * 1024;
  if (getrlimit(RLIMIT_STACK, &lim)) return 1024;
  if (lim.rlim_cur < target) {
    struct rlimit next = {lim.rlim_max < target ? lim.rlim_max : target, lim.rlim_max};
    if (!setrlimit(RLIMIT_STACK, &next)) lim = next;
  }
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
  for (char **s = environ; *s && !err; ++s) {
    if (!strncmp(*s, "NIX_", 4) || !strncmp(*s, "CLANG_", 6) ||
        !strncmp(*s, "MACOSX_DEPLOYMENT_TARGET=", 25) ||
        !strncmp(*s, "SDKROOT=", 8) || !strncmp(*s, "LIBRARY_PATH=", 13))
      err = append(&f, *s);
  }
  return finish(&f, err, out);
}

int64_t host_names(Str value, Str *out) {
  char *path;
  int err = text(value, &path);
  if (err) return err;
  DIR *dir = opendir(path);
  if (!dir) err = errno;
  free(path);
  if (err) return err;
  struct frame f = {0};
  while (!err) {
    errno = 0;
    struct dirent *entry = readdir(dir);
    if (!entry) { err = errno; break; }
    const char *s = entry->d_name;
    if (strcmp(s, ".") && strcmp(s, "..")) err = append(&f, s);
  }
  if (closedir(dir) && !err) err = errno;
  return finish(&f, err, out);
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

int64_t host_stat(Str value, uint8_t *out) {
  char *path;
  int err = text(value, &path);
  if (err) return err;
  struct stat st;
  if (stat(path, &st)) err = errno == ENOENT ? missing : errno;
  else *out = S_ISREG(st.st_mode);
  free(path);
  return err;
}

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

int64_t host_remove(Str value) {
  char *path;
  int err = text(value, &path);
  if (err) return err;
  if (unlink(path) && errno != ENOENT) err = errno;
  free(path);
  return err;
}

static int remove_at(int parent, const char *name) {
  struct stat st;
  if (fstatat(parent, name, &st, AT_SYMLINK_NOFOLLOW))
    return errno == ENOENT ? 0 : errno;
  int directory = S_ISDIR(st.st_mode);
  if (directory) {
    int fd = openat(parent, name, O_RDONLY | O_NOFOLLOW | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return errno == ENOENT ? 0 : errno;
    DIR *dir = fdopendir(fd);
    if (!dir) { int err = errno; close(fd); return err; }
    int err = 0;
    while (!err) {
      errno = 0;
      struct dirent *entry = readdir(dir);
      if (!entry) { err = errno; break; }
      const char *s = entry->d_name;
      if (strcmp(s, ".") && strcmp(s, "..")) err = remove_at(fd, s);
    }
    closedir(dir);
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
  struct stat st;
  if (stat("/proc/self/exe", &st)) return errno;
  return st.st_nlink ? 0 : ENOENT;
#endif
}

static int publish_bytes(int parent, const char *name, const unsigned char *data, size_t size) {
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
  do fd = openat(parent, temp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, existing ? 0600 : 0666);
  while (fd < 0 && errno == EINTR);
  if (fd < 0) return errno;
  int err = stag_output(fd, data, size, 0);
  if (!err && existing && fchmod(fd, info.st_mode & 0777) < 0) err = errno;
  if (close(fd) < 0 && !err) err = errno;
  if (!err && renameat(parent, temp, parent, name) < 0) err = errno;
  if (err) (void)unlinkat(parent, temp, 0);
  return err;
}

static int replace_file(const char *path, const unsigned char *data, size_t size) {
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
  int err = parent < 0 ? errno : publish_bytes(parent, name, data, size);
  if (parent >= 0) (void)close(parent);
  free(dir);
  return err;
}


int64_t host_replace(Str value, Str contents) {
  char *path;
  int err = text(value, &path);
  if (err) return err;
  err = replace_file(path, stag_str_data(contents), stag_str_len(contents));
  free(path);
  return err;
}

static int temp_path(const char *prefix, char **out) {
  if (strchr(prefix, '/')) return EINVAL;
  const char *dir = getenv("TMPDIR");
  if (!dir || !*dir) dir = "/tmp";
  char *root = realpath(dir, NULL);
  if (!root) return errno;
  size_t n = strlen(root) + strlen(prefix) + sizeof "/XXXXXX";
  *out = malloc(n);
  if (*out) snprintf(*out, n, "%s/%sXXXXXX", root, prefix);
  free(root);
  return *out ? 0 : ENOMEM;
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

int64_t host_temp_file(Str contents, Str *out) {
  char *path;
  int err = temp_path("stag-", &path);
  if (err) return err;
  int fd = mkstemp(path);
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

struct deadline {
  posix_spawn_file_actions_t actions;
  struct timespec start;
  int64_t timeout_ms;
};

static int remaining(const struct deadline *d, int64_t *left) {
  struct timespec now;
  if (clock_gettime(CLOCK_MONOTONIC, &now) < 0) return errno;
  int64_t elapsed = (now.tv_sec - d->start.tv_sec) * INT64_C(1000000000)
                    + now.tv_nsec - d->start.tv_nsec;
  *left = d->timeout_ms * INT64_C(1000000) - elapsed;
  return *left > 0 ? 0 : ETIMEDOUT;
}

/* Bound only the requested child. Never install a process-wide SIGALRM
   handler or consume another worker's SIGCHLD. */
static int wait_child(pid_t child, const struct deadline *d, int *status) {
  if (!d->timeout_ms) return reap_child(child, status);
  int err = 0;
  while (!err) {
    pid_t result = waitpid(child, status, WNOHANG);
    if (result == child) return 0;
    if (result < 0 && errno != EINTR) return errno;
    int64_t left;
    err = remaining(d, &left);
    if (err) break;
    struct timespec delay = {0, left < 10000000 ? left : 10000000};
    if (nanosleep(&delay, NULL) < 0 && errno != EINTR) err = errno;
  }
  /* Give coordinators a chance to terminate detached workers. Keep
     the leader unreaped until the entire group has been signalled. */
  kill(-child, SIGTERM);
  struct timespec grace = {0, 100000000};
  while (nanosleep(&grace, &grace) && errno == EINTR) {}
  if (kill(-child, SIGKILL) < 0 && errno != ESRCH) err = errno;
  int failure = reap_child(child, status);
  return failure ? failure : err;
}

/* Spawn a file directly. Do not allow command lookup to fall back to a
   shell on ENOEXEC. Empty PATH entries denote the working directory. */
static int search_path(pid_t *, char **, posix_spawnattr_t *, const char *,
                       const struct deadline *);

static int spawn_file(pid_t *child, const char *file, char **argv,
                      posix_spawnattr_t *attr, const struct deadline *d) {
  if (d->timeout_ms) {
    int64_t left;
    int err = remaining(d, &left);
    if (err) return err;
  }
  return posix_spawn(child, file, &d->actions, attr, argv, environ);
}

static int launch(pid_t *child, char **argv, posix_spawnattr_t *attr,
                  const struct deadline *d) {
  if (strchr(argv[0], '/'))
    return spawn_file(child, argv[0], argv, attr, d);
  const char *path = getenv("PATH");
  if (!path) {
    size_t size = confstr(_CS_PATH, NULL, 0);
    if (!size) return ENOENT;
    char *fallback = malloc(size);
    if (!fallback) return ENOMEM;
    int err = confstr(_CS_PATH, fallback, size) == size
        ? search_path(child, argv, attr, fallback, d) : ENOENT;
    free(fallback);
    return err;
  }
  return search_path(child, argv, attr, path, d);
}

static int search_path(pid_t *child, char **argv, posix_spawnattr_t *attr,
                       const char *path, const struct deadline *d) {
  size_t name = strlen(argv[0]);
  size_t length = strlen(path);
  if (length > SIZE_MAX - name - 2) return EOVERFLOW;
  char *file = malloc(length + name + 2);
  if (!file) return ENOMEM;
  int err, denied = 0;
  for (;;) {
    size_t n = strcspn(path, ":");
    memcpy(file, path, n);
    if (n) file[n] = '/';
    memcpy(file + n + (n != 0), argv[0], name + 1);
    err = spawn_file(child, file, argv, attr, d);
    if (err == EACCES) denied = 1;
    else if (err != ENOENT && err != ENOTDIR && err != ENAMETOOLONG) break;
    if (!path[n]) {
      if (denied) err = EACCES;
      break;
    }
    path += n + 1;
  }
  free(file);
  return err;
}

static int spawn_argv(char **argv, int64_t timeout_ms, struct deadline *d, int64_t *out) {
  if (!argv[0] || !argv[0][0] || timeout_ms < 0 || timeout_ms > INT32_MAX) return EINVAL;
  pid_t child;
  d->timeout_ms = timeout_ms;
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
    if (!err && timeout_ms) {
      err = posix_spawnattr_setpgroup(&attr, 0);
      flags |= POSIX_SPAWN_SETPGROUP;
    }
    if (!err) err = posix_spawnattr_setflags(&attr, flags);
    if (!err && timeout_ms && clock_gettime(CLOCK_MONOTONIC, &d->start) < 0) err = errno;
    if (!err) err = launch(&child, argv, &attr, d);
    posix_spawnattr_destroy(&attr);
  }
  if (err) return err;
  int status;
  err = wait_child(child, d, &status);
  if (err) return err;
  *out = WIFSIGNALED(status) ? -WTERMSIG(status) : WEXITSTATUS(status);
  return 0;
}

/* The first three frames are redirections. Empty means inherit,
   otherwise the bytes name the file (including /dev/null). */
int64_t host_spawn(Str command, int64_t timeout, int64_t *out) {
  const uint8_t *p = stag_str_data(command);
  size_t left = stag_str_len(command), count = 0;
  char **args = calloc(left / 4 + 1, sizeof *args);
  if (!args) return ENOMEM;
  int err = 0;
  while (left && !err) {
    if (left < 4) { err = EINVAL; break; }
    size_t n = 0;
    for (int i = 0; i < 4; ++i) n |= (size_t)p[i] << (8*i);
    p += 4;
    left -= 4;
    if (n > left) { err = EINVAL; break; }
    err = copy_text(p, n, &args[count++]);
    p += n;
    left -= n;
  }
  if (count < 4 && !err) err = EINVAL;
  struct deadline d;
  if (!err && !(err = posix_spawn_file_actions_init(&d.actions))) {
    for (int i = 0; i < 3 && !err; ++i)
      if (*args[i]) err = posix_spawn_file_actions_addopen(&d.actions, i, args[i],
          i ? O_WRONLY | O_CREAT | O_TRUNC : O_RDONLY, 0666);
    if (!err) err = spawn_argv(args + 3, timeout, &d, out);
    posix_spawn_file_actions_destroy(&d.actions);
  }
  for (size_t i = 0; i < count; ++i) free(args[i]);
  free(args);
  return err == ETIMEDOUT ? missing : err;
}
