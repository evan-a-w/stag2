/* Standalone native Win32 FFI test harness for cli/host/windows/host.c + sha256.c. */
#include "host.c"
#include <assert.h>

Str host_digest(Str input);

struct bytes { size_t size; uint8_t data[]; };
static struct bytes *allocated[16384];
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

static Str encode_frame_strings(const char *const *items, size_t n) {
  struct frame f = {0};
  for (size_t i = 0; i < n; ++i) {
    assert(!frame_append_bytes(&f, (const uint8_t *)items[i], strlen(items[i])));
  }
  Str s = 0;
  assert(!frame_finish(&f, 0, &s));
  return s;
}

static Str build_cmd(enum stream_kind in_k, const char *in_p,
                     enum stream_kind out_k, const char *out_p,
                     enum stream_kind err_k, const char *err_p,
                     const char *const *argv, size_t argc) {
  struct frame f = {0};
  const enum stream_kind ks[3] = {in_k, out_k, err_k};
  const char *ps[3] = {in_p, out_p, err_p};
  size_t init_cap = 256;
  f.data = malloc(init_cap);
  assert(f.data);
  f.capacity = init_cap;
  for (int i = 0; i < 3; ++i) {
    if (f.size + 1 > f.capacity) {
      f.capacity *= 2;
      f.data = realloc(f.data, f.capacity);
      assert(f.data);
    }
    f.data[f.size++] = (uint8_t)ks[i];
    if (ks[i] == stream_file) {
      assert(!frame_append_bytes(&f, (const uint8_t *)ps[i], strlen(ps[i])));
    }
  }
  for (size_t i = 0; i < argc; ++i) {
    assert(!frame_append_bytes(&f, (const uint8_t *)argv[i], strlen(argv[i])));
  }
  Str s = 0;
  assert(!frame_finish(&f, 0, &s));
  return s;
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

static Str read_all_u8(const char *path) {
  wchar_t *wpath = NULL;
  assert(!utf8_to_wide_bytes((const uint8_t *)path, strlen(path), &wpath, NULL));
  HANDLE h = CreateFileW(wpath, GENERIC_READ,
                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                         NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
  free(wpath);
  assert(h != INVALID_HANDLE_VALUE);
  LARGE_INTEGER sz;
  assert(GetFileSizeEx(h, &sz));
  uint8_t *buf = malloc((size_t)sz.QuadPart + 1);
  assert(buf);
  DWORD got = 0;
  if (sz.QuadPart > 0) assert(ReadFile(h, buf, (DWORD)sz.QuadPart, &got, NULL));
  CloseHandle(h);
  Str out = stag_str_new(buf, (size_t)got);
  free(buf);
  return out;
}

static void test_hashes(void) {
  assert(!strcmp(chars(host_digest(string_u8(""))),
      "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
  assert(!strcmp(chars(host_digest(string_u8("abc"))),
      "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
  assert(!strcmp(chars(host_digest(string_u8("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"))),
      "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"));
  uint8_t *data = malloc(1000000);
  assert(data);
  memset(data, 'a', 1000000);
  assert(!strcmp(chars(host_digest(stag_str_new(data, 1000000))),
      "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"));
  free(data);
}

static void test_basics_and_env(void) {
  assert(host_os() == 2);
  assert(host_cpu_count() >= 1);
  assert(host_pid() == (int64_t)GetCurrentProcessId());
  assert(host_stack_kb() >= 64);

  int64_t t1 = host_clock();
  Sleep(5);
  int64_t t2 = host_clock();
  assert(t1 > 0 && t2 >= t1);

  Str err_msg = host_error(ERROR_FILE_NOT_FOUND);
  assert(stag_str_len(err_msg) > 0);

  assert(SetEnvironmentVariableW(L"STAG_WIN_HOST_TEST", L"hello_\x03B1\x03B2"));
  Str out = 0;
  assert(!host_env(string_u8("STAG_WIN_HOST_TEST"), &out));
  assert(!strcmp(chars(out), "hello_\xCE\xB1\xCE\xB2"));
  assert(host_env(string_u8("STAG_WIN_HOST_MISSING_999"), &out) == missing);
  assert(host_env(string_u8(""), &out) == ERROR_INVALID_PARAMETER);
  assert(host_env(string_u8("A=B"), &out) == ERROR_INVALID_PARAMETER);
  Str bad_nul = stag_str_new((const uint8_t *)"A\0B", 3);
  assert(host_env(bad_nul, &out) == ERROR_INVALID_PARAMETER);

  Str env_blob = 0;
  assert(!host_environment(&env_blob));
  /* Verify our key is in environment and no hidden "=C:..." entry leaked. */
  struct cursor c = {stag_str_data(env_blob), stag_str_len(env_blob)};
  int found = 0;
  while (c.left > 0) {
    assert(c.left >= 4);
    size_t n = (size_t)c.p[0] | ((size_t)c.p[1] << 8) |
               ((size_t)c.p[2] << 16) | ((size_t)c.p[3] << 24);
    assert(n <= c.left - 4);
    const char *s = (const char *)(c.p + 4);
    assert(n > 0 && s[0] != '=');
    if (n == strlen("STAG_WIN_HOST_TEST=hello_\xCE\xB1\xCE\xB2") &&
        memcmp(s, "STAG_WIN_HOST_TEST=hello_\xCE\xB1\xCE\xB2", n) == 0) {
      found = 1;
    }
    c.p += 4 + n;
    c.left -= 4 + n;
  }
  assert(found);
  /* Delete a differently cased key in the child only. */
  const uint8_t delta[] = "\x12\0\0\0stag_win_host_test\xff\xff\xff\xff";
  wchar_t *block = NULL;
  assert(!build_child_env_w(stag_str_new(delta, sizeof delta - 1), &block));
  for (const wchar_t *p = block; *p; p += wcslen(p) + 1)
    assert(_wcsnicmp(p, L"STAG_WIN_HOST_TEST=", 19) != 0);
  free(block);
  assert(!host_env(string_u8("STAG_WIN_HOST_TEST"), &out));
  SetEnvironmentVariableW(L"STAG_WIN_HOST_TEST", NULL);
}

static void test_files_and_locks(const char *root) {
  char buf[512];
  Str out = 0;
  int64_t n = 0;
  uint8_t flag = 0;
  Str binary = stag_str_new((const uint8_t *)"x\0z", 3);

  /* Unicode directory and file. */
  snprintf(buf, sizeof buf, "%s/dir_\xCE\xB1\xCE\xB2", root);
  Str udir = string_u8(buf);
  snprintf(buf, sizeof buf, "%s/dir_\xCE\xB1\xCE\xB2/file_\xE6\x97\xA5.bin", root);
  Str ufile = string_u8(buf);

  assert(!host_mkdir(udir));
  assert(!host_mkdir(udir)); /* idempotent */
  assert(!host_kind(udir, &n) && n == 2);
  assert(!host_directory(udir, &flag) && flag == 1);
  assert(!host_stat(udir, &flag) && flag == 0);
  assert(!host_kind(ufile, &n) && n == 0);
  assert(host_stat(ufile, &flag) == missing);
  assert(host_revision(ufile, &out) == missing);

  /* Atomic replace + overwrite + binary contents. */
  assert(!host_replace(ufile, string_u8("old"), 0));
  Str rev1 = 0, rev2 = 0;
  assert(!host_revision(ufile, &rev1) && stag_str_len(rev1) > 0);
  assert(!host_replace(ufile, binary, 1));
  assert(!host_stat(ufile, &flag) && flag == 1);
  assert(!host_kind(ufile, &n) && n == 1);
  assert(!host_size(ufile, &n) && n == 3);
  Str got = read_all_u8(chars(ufile));
  assert(stag_str_len(got) == 3 && memcmp(stag_str_data(got), "x\0z", 3) == 0);
  assert(!host_revision(ufile, &rev2) && stag_str_len(rev2) > 0);

  /* Cannot replace a directory or invalid path. */
  assert(host_replace(udir, binary, 0) == ERROR_INVALID_PARAMETER);
  assert(host_replace(binary, string_u8("a"), 0) == ERROR_INVALID_PARAMETER);

  /* host_names */
  assert(!host_names(udir, &out));
  const char *expected_name = "file_\xE6\x97\xA5.bin";
  assert(stag_str_len(out) == 4 + strlen(expected_name));
  assert(!memcmp(stag_str_data(out) + 4, expected_name, strlen(expected_name)));

  /* host_realpath & host_readlink */
  Str real = 0;
  assert(!host_realpath(ufile, &real));
  assert(strchr(chars(real), '\\') == NULL); /* normalized forward slashes */
  assert(strncmp(chars(real), "\\\\?\\", 4) != 0);
  assert(host_readlink(ufile, &out) == missing);
  assert(host_realpath(string_u8("no_such_file_987654"), &real) == missing);

  /* host_rename */
  snprintf(buf, sizeof buf, "%s/dir_\xCE\xB1\xCE\xB2/renamed.bin", root);
  Str ufile2 = string_u8(buf);
  assert(!host_rename(ufile, ufile2));
  assert(host_stat(ufile, &flag) == missing);
  assert(!host_stat(ufile2, &flag) && flag == 1);

  /* host_remove on read-only file + idempotency */
  wchar_t *wufile2 = NULL;
  assert(!utf8_to_wide_str(ufile2, &wufile2, NULL));
  assert(SetFileAttributesW(wufile2, FILE_ATTRIBUTE_READONLY));
  free(wufile2);
  assert(!host_remove(ufile2));
  assert(!host_remove(ufile2)); /* idempotent */

  /* host_remove_tree with nested read-only files (Git objects scenario). */
  snprintf(buf, sizeof buf, "%s/tree", root);
  Str tree = string_u8(buf);
  assert(!host_mkdir(tree));
  snprintf(buf, sizeof buf, "%s/tree/sub", root);
  assert(!host_mkdir(string_u8(buf)));
  for (int i = 0; i < 40; ++i) {
    snprintf(buf, sizeof buf, "%s/tree/sub/obj_%d", root, i);
    Str f = string_u8(buf);
    assert(!host_replace(f, binary, 0));
    if (i % 2 == 0) {
      wchar_t *wf = NULL;
      assert(!utf8_to_wide_str(f, &wf, NULL));
      assert(SetFileAttributesW(wf, FILE_ATTRIBUTE_READONLY));
      free(wf);
    }
  }
  assert(!host_remove_tree(tree));
  assert(host_directory(tree, &flag) == missing);
  assert(host_remove_tree(string_u8("")) == ERROR_INVALID_PARAMETER);
  assert(host_remove_tree(string_u8(".")) == ERROR_INVALID_PARAMETER);
  assert(host_remove_tree(string_u8("..")) == ERROR_INVALID_PARAMETER);
  assert(host_remove_tree(string_u8("C:/")) == ERROR_INVALID_PARAMETER);
  assert(host_remove_tree(string_u8("//server/share")) == ERROR_INVALID_PARAMETER);
  assert(host_remove_tree(string_u8("\\\\server\\share\\")) == ERROR_INVALID_PARAMETER);
  assert(host_remove_tree(string_u8("//server")) == ERROR_INVALID_PARAMETER);

  /* host_temp_dir, host_temp_dir_in, host_temp_file */
  Str td = 0, td_in = 0, tf = 0;
  assert(!host_temp_dir(string_u8("stag-win-"), &td));
  assert(!host_directory(td, &flag) && flag == 1);
  assert(!host_temp_dir_in(td, string_u8("sub-"), &td_in));
  assert(!host_directory(td_in, &flag) && flag == 1);
  assert(host_temp_dir_in(td, string_u8("a/b"), &out) == ERROR_INVALID_PARAMETER);
  assert(host_temp_dir_in(td, string_u8("a\\b"), &out) == ERROR_INVALID_PARAMETER);
  assert(!host_remove_tree(td));
  assert(!host_temp_file(binary, &tf));
  assert(!host_size(tf, &n) && n == 3);
  assert(!host_remove(tf));

  /* Directory junction (no elevation needed on NTFS): tests readlink, kind, mkdir, remove_tree. */
  char jtarget[512], jmarker[512], jlink[512];
  snprintf(jtarget, sizeof jtarget, "%s/jtarget", root);
  snprintf(jmarker, sizeof jmarker, "%s/jtarget/keep.txt", root);
  snprintf(jlink, sizeof jlink, "%s/jlink", root);
  assert(!host_mkdir(string_u8(jtarget)));
  assert(!host_replace(string_u8(jmarker), string_u8("keep"), 0));
  /* Convert slashes to backslashes for cmd.exe mklink /J. */
  char jlink_bs[512], jtarget_bs[512];
  snprintf(jlink_bs, sizeof jlink_bs, "%s", jlink);
  snprintf(jtarget_bs, sizeof jtarget_bs, "%s", jtarget);
  for (char *p = jlink_bs; *p; ++p) if (*p == '/') *p = '\\';
  for (char *p = jtarget_bs; *p; ++p) if (*p == '/') *p = '\\';
  const char *mklink_argv[] = {"cmd.exe", "/d", "/c", "mklink", "/J", jlink_bs, jtarget_bs};
  int64_t mkrc = 0;
  Str mkcmd = build_cmd(stream_null, NULL, stream_null, NULL, stream_null, NULL, mklink_argv, 7);
  assert(!host_spawn(mkcmd, 10000, &mkrc) && mkrc == 0);
  /* Junction to dir: host_kind returns 0 (Other, not traversed), host_directory follows -> 1,
     host_mkdir rejects reparse point, host_readlink returns target, host_remove_tree does NOT delete jtarget! */
  assert(!host_kind(string_u8(jlink), &n) && n == 0);
  assert(!host_directory(string_u8(jlink), &flag) && flag == 1);
  assert(host_mkdir(string_u8(jlink)) == ERROR_ALREADY_EXISTS);
  Str jread = 0;
  assert(!host_readlink(string_u8(jlink), &jread) && stag_str_len(jread) > 0);
  assert(strstr(chars(jread), "jtarget") != NULL);
  assert(!host_remove_tree(string_u8(jlink)));
  assert(host_directory(string_u8(jlink), &flag) == missing);
  assert(!host_stat(string_u8(jmarker), &flag) && flag == 1);

  /* host_acquire_lock / host_release_lock */
  snprintf(buf, sizeof buf, "%s/stable.lock", root);
  Str lock_path = string_u8(buf);
  int64_t lhandle = 0;
  assert(!host_acquire_lock(lock_path, &lhandle));
  wchar_t *wlock = NULL;
  assert(!utf8_to_wide_str(lock_path, &wlock, NULL));
  HANDLE probe = CreateFileW(wlock, GENERIC_READ | GENERIC_WRITE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
  free(wlock);
  assert(probe != INVALID_HANDLE_VALUE);
  OVERLAPPED ov;
  memset(&ov, 0, sizeof ov);
  assert(!LockFileEx(probe, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                     0, MAXDWORD, MAXDWORD, &ov));
  assert(GetLastError() == ERROR_LOCK_VIOLATION);
  assert(!host_release_lock(lhandle));
  memset(&ov, 0, sizeof ov);
  assert(LockFileEx(probe, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                    0, MAXDWORD, MAXDWORD, &ov));
  UnlockFileEx(probe, 0, MAXDWORD, MAXDWORD, &ov);
  CloseHandle(probe);
}

static void test_processes(const char *root) {
  Str exe = 0;
  assert(!host_executable(&exe));
  assert(strchr(chars(exe), '\\') == NULL);

  char in_path[512], out_path[512], err_path[512], both_path[512], absent_path[512];
  snprintf(in_path, sizeof in_path, "%s/in.bin", root);
  snprintf(out_path, sizeof out_path, "%s/out.bin", root);
  snprintf(err_path, sizeof err_path, "%s/err.bin", root);
  snprintf(both_path, sizeof both_path, "%s/both.bin", root);
  snprintf(absent_path, sizeof absent_path, "%s/absent.bin", root);

  /* Binary stdin with NUL + LF (must not get CRLF mangled!). */
  Str bin_in = stag_str_new((const uint8_t *)"a\0b\nc\r\n", 7);
  assert(!host_replace(string_u8(in_path), bin_in, 0));

  /* 1. Quoting + binary stdio + exit 42 */
  const char *argv_echo[] = {
    chars(exe), "--child-echo",
    "", "one arg *", "a\\b", "a\\\"b", "trailing\\", "quote \"here\"", "uni_\xCE\xB1\xCE\xB2"
  };
  int64_t code = 0;
  Str cmd = build_cmd(stream_file, in_path, stream_file, out_path, stream_file, err_path,
                      argv_echo, sizeof argv_echo / sizeof *argv_echo);
  assert(!host_spawn(cmd, 10000, &code) && code == 42);
  Str out_data = read_all_u8(out_path);
  Str err_data = read_all_u8(err_path);
  /* stdout has exact binary stdin echoed back, stderr has "OK" */
  assert(stag_str_len(out_data) == 7 && memcmp(stag_str_data(out_data), "a\0b\nc\r\n", 7) == 0);
  assert(stag_str_len(err_data) == 2 && memcmp(stag_str_data(err_data), "OK", 2) == 0);

  /* 2. stdout + stderr redirected to same file */
  const char *argv_both[] = {chars(exe), "--child-both"};
  cmd = build_cmd(stream_null, NULL, stream_file, both_path, stream_file, both_path, argv_both, 2);
  assert(!host_spawn(cmd, 10000, &code) && code == 0);
  int64_t sz = 0;
  assert(!host_size(string_u8(both_path), &sz) && sz == 6);

  /* 3. Missing command must NOT create output file! */
  const char *argv_missing[] = {"no_such_command_xyz_999", "arg"};
  cmd = build_cmd(stream_null, NULL, stream_file, absent_path, stream_null, NULL, argv_missing, 2);
  assert(host_spawn(cmd, 5000, &code) == ERROR_FILE_NOT_FOUND);
  uint8_t flag = 0;
  assert(host_stat(string_u8(absent_path), &flag) == missing);

  /* 4. 32-bit NTSTATUS exit code must NOT truncate to 0 or turn negative! */
  const char *argv_ntstatus[] = {chars(exe), "--child-ntstatus"};
  cmd = build_cmd(stream_null, NULL, stream_null, NULL, stream_null, NULL, argv_ntstatus, 2);
  assert(!host_spawn(cmd, 10000, &code));
  assert(code == (int64_t)0xC0000005u);

  /* 5. Timeout kills process and returns deadline_expired (-1). */
  const char *argv_sleep[] = {chars(exe), "--child-sleep"};
  cmd = build_cmd(stream_null, NULL, stream_null, NULL, stream_null, NULL, argv_sleep, 2);
  assert(host_spawn(cmd, 80, &code) == deadline_expired);

  /* 6. Invalid timeout */
  assert(host_spawn(cmd, -1, &code) == ERROR_INVALID_PARAMETER);

  /* 6b. Batch script (.cmd) execution + metacharacter quoting (no command injection!). */
  char bat_path[512], bat_out[512], meta_out[512];
  snprintf(bat_path, sizeof bat_path, "%s/hello script.cmd", root);
  snprintf(bat_out, sizeof bat_out, "%s/bat_out.txt", root);
  snprintf(meta_out, sizeof meta_out, "%s/meta_out.txt", root);
  assert(!host_replace(string_u8(bat_path), string_u8("@echo off\r\nsetlocal enabledelayedexpansion\r\nset \"A=%~1\"\r\necho [!A!]\r\n"), 0));
  const char *bat_argv[] = {bat_path, "from batch"};
  cmd = build_cmd(stream_null, NULL, stream_file, bat_out, stream_null, NULL, bat_argv, 2);
  assert(!host_spawn(cmd, 10000, &code) && code == 0);
  Str bat_got = read_all_u8(bat_out);
  assert(strstr(chars(bat_got), "[from batch]") != NULL);

  /* Pass cmd metacharacters including '&' without triggering command execution. */
  const char *meta_argv[] = {bat_path, "a&echo_injected"};
  cmd = build_cmd(stream_null, NULL, stream_file, meta_out, stream_null, NULL, meta_argv, 2);
  assert(!host_spawn(cmd, 10000, &code) && code == 0);
  Str meta_got = read_all_u8(meta_out);
  assert(strstr(chars(meta_got), "[a&echo_injected]") != NULL);

  /* 6c. Dotted command name resolved from a quoted PATH entry with spaces. */
  char qdir[512], dotted_bat[512], dotted_out[512], qpath_val[600];
  snprintf(qdir, sizeof qdir, "%s/quoted dir", root);
  assert(!host_mkdir(string_u8(qdir)));
  snprintf(dotted_bat, sizeof dotted_bat, "%s/tool.3.12.cmd", qdir);
  snprintf(dotted_out, sizeof dotted_out, "%s/dotted_out.txt", root);
  assert(!host_replace(string_u8(dotted_bat), string_u8("@echo off\r\necho DOTTED_OK\r\n"), 0));
  snprintf(qpath_val, sizeof qpath_val, "\"%s\"", qdir);
  const char *dotted_argv[] = {"tool.3.12"};
  const char *dotted_env_pairs[] = {"PATH", qpath_val};
  Str dotted_env = encode_frame_strings(dotted_env_pairs, 2);
  cmd = build_cmd(stream_null, NULL, stream_file, dotted_out, stream_null, NULL, dotted_argv, 1);
  int64_t p_dot = 0, dot_id = 0, dot_st = 0;
  assert(!host_spawn_async_env(cmd, dotted_env, &p_dot));
  assert(!host_wait_any(encode_ids(&p_dot, 1), 10000, &dot_id, &dot_st));
  assert(dot_id == p_dot && dot_st == 0);
  Str dot_got = read_all_u8(dotted_out);
  assert(strstr(chars(dot_got), "DOTTED_OK") != NULL);

  /* 7. Async spawn + env override (case-insensitive) + wait_any */
  int64_t out_id = 0, out_status = 0;
  assert(host_wait_any(string_u8(""), 0, &out_id, &out_status) == missing);
  int64_t bogus = 999999;
  assert(host_wait_any(encode_ids(&bogus, 1), 0, &out_id, &out_status) == ERROR_INVALID_PARAMETER);

  assert(SetEnvironmentVariableW(L"Stag_Case_Key", L"old_value"));
  const char *argv_env[] = {chars(exe), "--child-env"};
  const char *env_pairs[] = {"STAG_CASE_KEY", "new_value", "STAG_EXTRA_UNI", "val_\xCE\xB1"};
  Str env_bytes = encode_frame_strings(env_pairs, 4);
  char env_out[512];
  snprintf(env_out, sizeof env_out, "%s/env.txt", root);
  cmd = build_cmd(stream_null, NULL, stream_file, env_out, stream_null, NULL, argv_env, 2);
  int64_t p_env = 0;
  assert(!host_spawn_async_env(cmd, env_bytes, &p_env));
  assert(!host_wait_any(encode_ids(&p_env, 1), 10000, &out_id, &out_status));
  assert(out_id == p_env && out_status == 0);
  Str env_got = read_all_u8(env_out);
  assert(!strcmp(chars(env_got), "new_value|val_\xCE\xB1"));
  SetEnvironmentVariableW(L"Stag_Case_Key", NULL);

  /* 8. host_kill_process kills child + grandchild process tree (Job Object). */
  char ready_path[512], lock_path[512];
  snprintf(ready_path, sizeof ready_path, "%s/grandchild.ready", root);
  snprintf(lock_path, sizeof lock_path, "%s/grandchild.lock", root);
  const char *argv_tree[] = {chars(exe), "--child-spawn-grandchild", ready_path, lock_path};
  cmd = build_cmd(stream_null, NULL, stream_null, NULL, stream_null, NULL, argv_tree, 4);
  int64_t p_tree = 0;
  assert(!host_spawn_async(cmd, &p_tree));
  /* Wait until grandchild has acquired lock_path and created ready_path. */
  for (int i = 0; i < 200; ++i) {
    if (!host_stat(string_u8(ready_path), &flag) && flag == 1) break;
    Sleep(15);
  }
  assert(!host_stat(string_u8(ready_path), &flag) && flag == 1);
  /* Confirm grandchild actually holds lock_path right now. */
  wchar_t *wlock = NULL;
  assert(!utf8_to_wide_str(string_u8(lock_path), &wlock, NULL));
  HANDLE probe = CreateFileW(wlock, GENERIC_READ | GENERIC_WRITE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
  assert(probe != INVALID_HANDLE_VALUE);
  OVERLAPPED ov;
  memset(&ov, 0, sizeof ov);
  assert(!LockFileEx(probe, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                     0, MAXDWORD, MAXDWORD, &ov) &&
         GetLastError() == ERROR_LOCK_VIOLATION);

  /* Now kill parent process -> Job Object MUST terminate BOTH child and grandchild! */
  assert(!host_kill_process(p_tree));
  assert(!host_wait_any(encode_ids(&p_tree, 1), 10000, &out_id, &out_status));
  assert(out_id == p_tree);

  /* Grandchild's lock MUST now be released immediately! */
  int acquired = 0;
  for (int i = 0; i < 50; ++i) {
    memset(&ov, 0, sizeof ov);
    if (LockFileEx(probe, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                   0, MAXDWORD, MAXDWORD, &ov)) {
      UnlockFileEx(probe, 0, MAXDWORD, MAXDWORD, &ov);
      acquired = 1;
      break;
    }
    Sleep(10);
  }
  CloseHandle(probe);
  free(wlock);
  assert(acquired);
}

static int run_child_mode(int argc, char **argv) {
  if (strcmp(argv[1], "--child-echo") == 0) {
    /* Verify exact CommandLineToArgvW round-trip of tricky args. */
    LPWSTR wcmd = GetCommandLineW();
    (void)wcmd;
    /* Use wchar argv via GetEnvironmentVariableW? No, check argv directly via wmain/UTF-8?
       Note CRT main argv uses ANSI codepage for non-ASCII, so verify ASCII tricky args
       and use GetCommandLineW + CommandLineToArgvW? Actually let's check ASCII args
       with main's argv and also verify stdin/stdout binary round-trip via host_read_stdin / host_write_stdout! */
    assert(argc == 9);
    assert(strcmp(argv[2], "") == 0);
    assert(strcmp(argv[3], "one arg *") == 0);
    assert(strcmp(argv[4], "a\\b") == 0);
    assert(strcmp(argv[5], "a\\\"b") == 0);
    assert(strcmp(argv[6], "trailing\\") == 0);
    assert(strcmp(argv[7], "quote \"here\"") == 0);
    /* Verify Unicode arg via raw GetCommandLineW! */
    assert(wcsstr(GetCommandLineW(), L"uni_\x03B1\x03B2") != NULL);
    /* Echo binary stdin to stdout using host_read_stdin / host_write_stdout. */
    for (;;) {
      Str chunk = 0;
      if (host_read_stdin(&chunk) != 0) return 90;
      if (stag_str_len(chunk) == 0) break;
      if (host_write_stdout(chunk) != 0) return 91;
    }
    if (host_stderr(string_u8("OK")) != 0) return 92;
    return 42;
  }
  if (strcmp(argv[1], "--child-both") == 0) {
    if (host_write_stdout(string_u8("out")) != 0) return 1;
    if (host_stderr(string_u8("err")) != 0) return 2;
    return 0;
  }
  if (strcmp(argv[1], "--child-ntstatus") == 0) {
    ExitProcess(0xC0000005u);
  }
  if (strcmp(argv[1], "--child-sleep") == 0) {
    Sleep(30000);
    return 0;
  }
  if (strcmp(argv[1], "--child-env") == 0) {
    Str v1 = 0, v2 = 0;
    if (host_env(string_u8("STAG_CASE_KEY"), &v1) != 0) return 10;
    if (host_env(string_u8("STAG_EXTRA_UNI"), &v2) != 0) return 11;
    if (host_write_stdout(v1) != 0) return 12;
    if (host_write_stdout(string_u8("|")) != 0) return 13;
    if (host_write_stdout(v2) != 0) return 14;
    return 0;
  }
  if (strcmp(argv[1], "--child-spawn-grandchild") == 0) {
    assert(argc == 4);
    Str exe = 0;
    assert(!host_executable(&exe));
    const char *gargv[] = {chars(exe), "--grandchild-hold", argv[2], argv[3]};
    Str cmd = build_cmd(stream_null, NULL, stream_null, NULL, stream_null, NULL, gargv, 4);
    /* Spawn grandchild directly (inherits parent's Job Object!). */
    wchar_t *wexe = NULL;
    assert(!utf8_to_wide_str(exe, &wexe, NULL));
    struct redirect_w streams[3] = {0};
    wchar_t **wargv = NULL;
    size_t wargc = 0;
    assert(!parse_spawn_command_w(cmd, streams, &wargv, &wargc));
    struct wbuf cl = {0};
    for (size_t i = 0; i < wargc; ++i) {
      if (i > 0) assert(!wbuf_push(&cl, L' '));
      assert(!append_quoted_arg(&cl, wargv[i]));
    }
    STARTUPINFOW si;
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    PROCESS_INFORMATION pi;
    memset(&pi, 0, sizeof pi);
    assert(CreateProcessW(wexe, cl.data, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi));
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    Sleep(30000);
    return 0;
  }
  if (strcmp(argv[1], "--grandchild-hold") == 0) {
    assert(argc == 4);
    int64_t lhandle = 0;
    if (host_acquire_lock(string_u8(argv[3]), &lhandle) != 0) return 20;
    if (host_replace(string_u8(argv[2]), string_u8("ready"), 0) != 0) return 21;
    Sleep(30000);
    return 0;
  }
  return -1;
}

int main(int argc, char **argv) {
  if (argc >= 2 && strncmp(argv[1], "--", 2) == 0) {
    int rc = run_child_mode(argc, argv);
    if (rc >= 0) return rc;
  }
  test_hashes();
  test_basics_and_env();
  Str root = 0;
  assert(!host_temp_dir(string_u8("stag-host-test-"), &root));
  test_files_and_locks(chars(root));
  test_processes(chars(root));
  assert(!host_remove_tree(root));
  for (size_t i = 0; i < used; ++i) free(allocated[i]);
  printf("cli/host/windows/test_host: ALL PASS\n");
  return 0;
}
