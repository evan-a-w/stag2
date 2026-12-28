/* Standalone FFI harness. The opaque strings below are owned by this test. */
#include "host.c"
#include <assert.h>

Str host_digest(Str input);

struct bytes { size_t size; uint8_t data[]; };
static struct bytes *allocated[4096];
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

static Str encode_ids(const int64_t *ids, size_t n) {
  uint8_t *buf = malloc(n * 8 + 1);
  assert(buf);
  for (size_t i = 0; i < n; ++i) {
    uint64_t v = (uint64_t)ids[i];
    for (int b = 0; b < 8; ++b) buf[i * 8 + (size_t)b] = (uint8_t)((v >> (8 * b)) & 0xffu);
  }
  Str s = stag_str_new(buf, n * 8);
  free(buf);
  return s;
}

static void async_processes(void) {
  assert(host_cpu_count() >= 1);
  assert(host_pid() == (int64_t)getpid());
  Str exe;
  assert(!host_executable(&exe));

  /* Empty wait_any returns missing (None). */
  int64_t out_id = 0, out_status = 0;
  assert(host_wait_any(string(""), 0, &out_id, &out_status) == missing);

  /* Missing binary fails immediately on spawn_async. */
  int64_t bad_p = 0;
  assert(host_spawn_async(redirected("no-such-binary-xyz", "", "input", "output", "errors"), &bad_p) == ENOENT);

  /* The grandchild ignores TERM and inherits the output pipe. HUP proves
     it exited even on a host that has not yet reaped orphaned zombies. */
  assert(!mkfifo("tree.pipe", 0600));
  int reader = open("tree.pipe", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
  assert(reader >= 0);
  int64_t tree;
  assert(!host_spawn_async(redirected(chars(exe), "tree", "/dev/null", "tree.pipe", "/dev/null"), &tree));
  for (int tries = 0; access("tree.ready", F_OK); ++tries) {
    assert(tries < 200);
    assert(host_wait_any(encode_ids(&tree, 1), 10, &out_id, &out_status) == missing);
  }
  assert(!host_kill_process(tree));
  assert(!host_wait_any(encode_ids(&tree, 1), 2000, &out_id, &out_status));
  assert(out_id == tree && out_status == -SIGKILL);
  struct pollfd watch = {.fd = reader, .events = POLLIN};
  assert(poll(&watch, 1, 2000) == 1 && (watch.revents & POLLHUP));
  assert(!close(reader));

  /* Parallel spawn_async + wait_any + non-blocking poll + bounded timeout + kill_process. */
  int64_t p1 = 0, p2 = 0, p3 = 0;
  assert(!host_spawn_async(redirected(chars(exe), "sleep80", "/dev/null", "/dev/null", "/dev/null"), &p1));
  assert(!host_spawn_async(redirected(chars(exe), "sleep80", "/dev/null", "/dev/null", "/dev/null"), &p2));
  assert(!host_spawn_async(redirected(chars(exe), "block", "/dev/null", "/dev/null", "/dev/null"), &p3));
  assert(p1 != p2 && p2 != p3);

  /* Non-blocking poll on blocker returns missing. */
  assert(host_wait_any(encode_ids(&p3, 1), 0, &out_id, &out_status) == missing);
  /* Short bounded timeout on blocker returns missing. */
  assert(host_wait_any(encode_ids(&p3, 1), 20, &out_id, &out_status) == missing);

  /* Wait for p1 and p2 via wait_any. */
  int64_t pair[2] = {p1, p2};
  int got1 = 0, got2 = 0;
  for (int k = 0; k < 2; ++k) {
    int64_t active[2];
    size_t n = 0;
    if (!got1) active[n++] = pair[0];
    if (!got2) active[n++] = pair[1];
    assert(!host_wait_any(encode_ids(active, n), 5000, &out_id, &out_status));
    assert(out_status == 0);
    if (out_id == p1) got1 = 1;
    else if (out_id == p2) got2 = 1;
    else assert(0);
  }
  assert(got1 && got2);

  /* Kill p3 and reap via wait_any -> Signaled SIGKILL (-SIGKILL). */
  assert(!host_kill_process(p3));
  assert(!host_wait_any(encode_ids(&p3, 1), 5000, &out_id, &out_status));
  assert(out_id == p3 && out_status == -SIGKILL);

  /* Stale handle kill returns ESRCH. */
  assert(host_kill_process(p3) == ESRCH);

  /* Huge timeout (INT64_MAX) must not signed-overflow or expire early. */
  int64_t p4 = 0;
  assert(!host_spawn_async(redirected(chars(exe), "sleep80", "/dev/null", "/dev/null", "/dev/null"), &p4));
  assert(!host_wait_any(encode_ids(&p4, 1), INT64_MAX, &out_id, &out_status));
  assert(out_id == p4 && out_status == 0);

  /* host_spawn_async_env overrides and adds env vars without mutating parent. */
  {
    assert(!setenv("STAG_TEST_ENV_A", "parent", 1));
    unsetenv("STAG_TEST_ENV_B");
    struct frame ef = {0};
    assert(!append(&ef, "STAG_TEST_ENV_A"));
    assert(!append(&ef, "childA"));
    assert(!append(&ef, "STAG_TEST_ENV_B"));
    assert(!append(&ef, "childB"));
    Str env_bytes = stag_str_new(ef.data, ef.size);
    free(ef.data);
    int64_t p5 = 0;
    assert(!host_spawn_async_env(
        redirected(chars(exe), "check_env", "/dev/null", "env.out", "/dev/null"),
        env_bytes, &p5));
    assert(!host_wait_any(encode_ids(&p5, 1), 5000, &out_id, &out_status));
    assert(out_id == p5 && out_status == 0);
    assert(!strcmp(getenv("STAG_TEST_ENV_A"), "parent"));
    assert(!getenv("STAG_TEST_ENV_B"));
    /* Invalid env key with '=' rejected with EINVAL. */
    struct frame bad = {0};
    assert(!append(&bad, "A=B"));
    assert(!append(&bad, "v"));
    Str bad_bytes = stag_str_new(bad.data, bad.size);
    free(bad.data);
    assert(host_spawn_async_env(
        redirected(chars(exe), "check_env", "/dev/null", "/dev/null", "/dev/null"),
        bad_bytes, &p5) == EINVAL);
  }

  /* Zero zombies left behind. */
  assert(waitpid(-1, NULL, WNOHANG) < 0 && errno == ECHILD);
}

int main(int argc, char **argv) {
  if (argc == 2) {
    if (!strcmp(argv[1], "check_env")) {
      const char *a = getenv("STAG_TEST_ENV_A");
      const char *b = getenv("STAG_TEST_ENV_B");
      return (a && !strcmp(a, "childA") && b && !strcmp(b, "childB")) ? 0 : 1;
    }
    if (!strcmp(argv[1], "terminal")) {
      for (int i = 0; i < 3; ++i)
        if (isatty(i)) return tcgetpgrp(i) != getpgrp();
      return 1;
    }
    if (!strcmp(argv[1], "tree")) {
      pid_t child = fork();
      assert(child >= 0);
      if (!child) {
        assert(signal(SIGTERM, SIG_IGN) != SIG_ERR);
        assert(!close(open("tree.ready", O_CREAT | O_WRONLY, 0600)));
      }
      alarm(5);
      for (;;) pause();
    }
    if (!strcmp(argv[1], "block")) { alarm(5); for (;;) pause(); }
    if (!strcmp(argv[1], "sleep80")) {
      struct timespec ts = {0, 80000000L};
      nanosleep(&ts, NULL);
      return 0;
    }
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
  async_processes();
  assert(!chdir("/"));
  assert(!host_remove_tree(root) && !host_remove_tree(root));
  while (used) free(allocated[--used]);
  return 0;
}
