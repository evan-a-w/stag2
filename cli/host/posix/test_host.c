/* Standalone FFI harness. The opaque strings below are owned by this test. */
#include "host.c"
#include <assert.h>

Str host_digest(Str input);

struct bytes { size_t size; uint8_t data[]; };
static struct bytes *allocated[512];
static size_t used;
Str stag_str_new(const uint8_t *p, size_t n) {
  struct bytes *b = malloc(sizeof *b + n + 1);
  assert(b && used < sizeof allocated / sizeof *allocated);
  allocated[used++] = b;
  b->size = n;
  if (n) memcpy(b->data, p, n);
  b->data[n] = 0;
  return (uintptr_t)b;
}
const uint8_t *stag_str_data(Str s) { return ((struct bytes *)(uintptr_t)s)->data; }
size_t stag_str_len(Str s) { return ((struct bytes *)(uintptr_t)s)->size; }
static const char *chars(Str s) { return (const char *)stag_str_data(s); }

static void hashes(void) {
  assert(!strcmp(chars(host_digest(string(""))),
      "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
  assert(!strcmp(chars(host_digest(string("abc"))),
      "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
  assert(!strcmp(chars(host_digest(string("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"))),
      "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"));
  uint8_t *data = malloc(1000000);
  memset(data, 'a', 1000000);
  assert(!strcmp(chars(host_digest(stag_str_new(data, 1000000))),
      "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"));
  free(data);
}

static void files(void) {
  Str dir = string("dir"), path = string("dir/file"), link = string("sym"), out;
  Str binary = stag_str_new((const uint8_t *)"x\0z", 3);
  int64_t n;
  uint8_t regular;
  assert(!host_mkdir(dir) && !host_mkdir(dir));
  assert(!host_kind(dir, &n) && n == 2);
  assert(!host_stat(dir, &regular) && !regular);
  assert(!host_kind(path, &n) && !n);
  assert(host_stat(path, &regular) == missing);
  assert(!host_replace(path, string("old"), 0));
  assert(!chmod(chars(path), 0640));
  int old = open(chars(path), O_RDONLY);
  assert(old >= 0 && !host_replace(path, binary, 0));
  char buf[4] = {0};
  assert(read(old, buf, 3) == 3 && !strcmp(buf, "old"));
  close(old);
  struct stat st;
  assert(!stat(chars(path), &st) && (st.st_mode & 0777) == 0640);
  assert(!host_stat(path, &regular) && regular);
  assert(!host_kind(path, &n) && n == 1);
  assert(!host_size(path, &n) && n == 3);
  assert(!host_names(dir, &out) && stag_str_len(out) == 8);
  assert(!memcmp(chars(out), "\4\0\0\0file", 8));
  assert(!symlink(chars(path), chars(link)));
  assert(host_replace(link, string("bad"), 0) == EINVAL);
  assert(!host_kind(link, &n) && n == 1);
  assert(!host_realpath(link, &out) && chars(out)[0] == '/');
  assert(!host_readlink(link, &out) && !strcmp(chars(out), chars(path)));
  assert(host_readlink(path, &out) == missing);
  assert(!host_remove(path) && !host_remove(path));
  assert(host_kind(link, &n) == ENOENT && host_realpath(link, &out) == missing);
  assert(!host_remove(link) && !symlink("sym", "sym"));
  assert(host_stat(link, &regular) == ELOOP);
  assert(!host_remove(link) && !symlink("dir", "sym"));
  assert(host_mkdir(link) == EEXIST);
  assert(!host_directory(link, &regular) && regular);
  mode_t previous = umask(0077);
  assert(!host_replace(path, binary, 1));
  assert(!stat(chars(path), &st) && (st.st_mode & 0777) == 0700);
  umask(previous);
  assert(!host_remove(path));
  assert(!mkdir("dir/nested", 0700));
  for (int i = 0; i < 200; ++i) {
    char name[64];
    snprintf(name, sizeof name, "dir/nested/%d", i);
    assert(!host_replace(string(name), binary, 0));
  }
  assert(!host_remove_tree(string("dir/nested")));
  assert(!host_remove_tree(link) && !stat("dir", &st));
  assert(!host_temp_file(binary, &out));
  assert(!stat(chars(out), &st) && (st.st_mode & 0777) == 0600 && st.st_size == 3);
  assert(!host_remove(out));
  int64_t lock_fd = -1;
  assert(!host_acquire_lock(string("stable.lock"), &lock_fd) && lock_fd >= 0);
  struct stat st_lock1, st_lock2;
  assert(!stat("stable.lock", &st_lock1));
  /* Verify kernel flock is actually held: another fd cannot flock(LOCK_EX|LOCK_NB). */
  int probe = open("stable.lock", O_RDWR);
  assert(probe >= 0);
  assert(flock(probe, LOCK_EX | LOCK_NB) < 0 && (errno == EWOULDBLOCK || errno == EAGAIN));
  assert(!host_release_lock(lock_fd));
  /* Stable inode remains on disk and kernel flock is now free. */
  assert(!stat("stable.lock", &st_lock2) && st_lock1.st_ino == st_lock2.st_ino);
  assert(flock(probe, LOCK_EX | LOCK_NB) == 0);
  close(probe);
  /* SIGKILL on a child holding host_acquire_lock immediately frees the kernel flock. */
  pid_t holder = fork();
  assert(holder >= 0);
  if (holder == 0) {
    int64_t child_fd = -1;
    if (host_acquire_lock(string("kill.lock"), &child_fd) != 0) _exit(2);
    if (host_replace(string("kill.ready"), string("1"), 0) != 0) _exit(3);
    for (;;) pause();
  }
  while (access("kill.ready", F_OK) != 0) {
    struct timespec req = {0, 5000000L};
    nanosleep(&req, NULL);
  }
  assert(kill(holder, SIGKILL) == 0);
  int wstatus = 0;
  assert(waitpid(holder, &wstatus, 0) == holder);
  assert(!host_acquire_lock(string("kill.lock"), &lock_fd) && lock_fd >= 0);
  assert(!host_release_lock(lock_fd));
  assert(!host_remove(string("kill.ready")));
  assert(!host_remove(string("kill.lock")));
  assert(!host_remove(string("stable.lock")));
  /* Missing parent directory fails immediately without spinning. */
  assert(host_acquire_lock(string("no-such-dir/x.lock"), &lock_fd) == ENOENT);
  assert(!host_mkdir(string("src-dir")));
  assert(!host_rename(string("src-dir"), string("dst-dir")));
  assert(!host_directory(string("dst-dir"), &regular) && regular);
  assert(!host_remove_tree(string("dst-dir")));
  assert(!host_temp_dir_in(dir, string("sib-"), &out));
  assert(!host_directory(out, &regular) && regular);
  assert(!host_remove_tree(out));
  assert(host_temp_dir_in(dir, string("a/b"), &out) == EINVAL);
  assert(host_env(binary, &out) == EINVAL && host_kind(binary, &n) == EINVAL);
  assert(host_readlink(binary, &out) == EINVAL && host_remove_tree(binary) == EINVAL);
  assert(host_replace(binary, path, 0) == EINVAL && host_temp_dir(binary, &out) == EINVAL);
  struct rlimit saved;
  assert(!getrlimit(RLIMIT_FSIZE, &saved));
  struct rlimit limited = {0, saved.rlim_max};
  assert(!setrlimit(RLIMIT_FSIZE, &limited));
  out = 0;
  assert(host_temp_file(binary, &out) == EFBIG && !out);
  assert(host_replace(path, binary, 0) == EFBIG && access(chars(path), F_OK));
  assert(!setrlimit(RLIMIT_FSIZE, &saved));
  assert(!setenv("TMPDIR", "/no/such/directory", 1));
  out = 0;
  assert(host_temp_file(binary, &out) && !out);
}

static Str redirected(const char *file, const char *arg, const char *in,
                      const char *out, const char *err) {
  const char *paths[] = {in, out, err};
  size_t size = 3 + 3 * 4 + strlen(in) + strlen(out) + strlen(err);
  struct frame f = {.data = malloc(size), .capacity = size};
  assert(f.data);
  for (unsigned i = 0; i < 3; ++i) {
    f.data[f.size++] = file_path;
    assert(!append(&f, paths[i]));
  }
  assert(!append(&f, file) && !append(&f, arg));
  Str s;
  assert(!finish(&f, 0, &s));
  return s;
}

static Str command(const char *file, const char *arg) {
  return redirected(file, arg, "input", "output", "errors");
}

static void interactive(Str exe) {
  for (int tty = 0; tty < 3; ++tty) {
    if (!isatty(tty)) continue;
    struct frame f = {.data = malloc(3), .size = 3, .capacity = 3};
    assert(f.data);
    memset(f.data, null_device, 3);
    f.data[tty] = inherit;
    assert(!append(&f, chars(exe)) && !append(&f, "terminal"));
    Str cmd;
    assert(!finish(&f, 0, &cmd));
    int64_t result;
    assert(!host_spawn(cmd, 2000, &result) && !result);
  }
}

static void processes(void) {
  Str exe;
  assert(!host_executable(&exe) && !access(chars(exe), X_OK));
  interactive(exe);
  assert(!host_replace(string("input"), string("x"), 0));
  int64_t result;
  Str cmd = command(chars(exe), "one arg *");
  assert(!host_spawn(cmd, 0, &result) && result == 42);
  int64_t n;
  assert(!host_size(string("output"), &n) && n == 1);
  assert(!host_size(string("errors"), &n) && n == 2);
  assert(!host_spawn(redirected(chars(exe), "one arg *", "input", "both", "both"), 0, &result));
  assert(result == 42 && !host_size(string("both"), &n) && n == 3);
  assert(host_spawn(redirected("missing-command", "", "input", "absent", "both"), 0, &result) == ENOENT);
  assert(access("absent", F_OK) && !host_size(string("both"), &n) && n == 3);
  assert(!symlink(chars(exe), "tool"));
  assert(!setenv("PATH", ".:/no-such-directory:.", 1));
  assert(host_spawn(redirected("tool", "", "", "both", "both"), 0, &result) == ENOENT);
  assert(!host_size(string("both"), &n) && n == 3);
  assert(host_spawn(redirected("tool", "", "input", "dir", "both"), 0, &result) == EISDIR);
  int saved = dup(STDIN_FILENO);
  assert(saved > 2 && !close(STDIN_FILENO));
  assert(!host_spawn(cmd, 0, &result) && result == 42);
  assert(dup2(saved, STDIN_FILENO) == STDIN_FILENO);
  close(saved);
  assert(!host_spawn(command(chars(exe), "signal"), 5000, &result) && result == -SIGTERM);
  assert(host_spawn(command(chars(exe), "block"), 50, &result) == deadline_expired);
  assert(waitpid(-1, NULL, WNOHANG) < 0 && errno == ECHILD);
  assert(host_spawn(cmd, -1, &result) == EINVAL);
  ((uint8_t *)stag_str_data(cmd))[stag_str_len(cmd)-1] = 0;
  assert(host_spawn(cmd, 0, &result) == EINVAL);
  assert(!setenv("PATH", ":/nonexistent", 1));
  assert(!host_replace(string("bad"), string("exit 0\n"), 0));
  assert(!chmod("bad", 0700));
  assert(host_spawn(command("bad", ""), 0, &result) == ENOEXEC);
  assert(!chmod("bad", 0600));
  assert(host_spawn(command("bad", ""), 0, &result) == EACCES);
}

int main(int argc, char **argv) {
  if (argc == 2) {
    if (!strcmp(argv[1], "terminal")) {
      for (int i = 0; i < 3; ++i)
        if (isatty(i)) return tcgetpgrp(i) != getpgrp();
      return 1;
    }
    if (!strcmp(argv[1], "block")) { alarm(5); for (;;) pause(); }
    if (!strcmp(argv[1], "signal")) raise(SIGTERM);
    assert(getchar() == 'x');
    putchar('y');
    fputs("ok", stderr);
    return !strcmp(argv[1], "one arg *") ? 42 : 1;
  }
  hashes();
  Str root;
  assert(!host_temp_dir(string("stag-test-"), &root));
  assert(!chdir(chars(root)));
  files();
  processes();
  assert(!chdir("/"));
  assert(!host_remove_tree(root) && !host_remove_tree(root));
  while (used) free(allocated[--used]);
  return 0;
}
