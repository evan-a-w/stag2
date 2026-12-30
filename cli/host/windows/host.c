/* Pure Win32 + UCRT implementation of the Stag CLI host primitives.
   Zero POSIX emulation or winpthreads dependencies. */
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>
#include <winioctl.h>

#include <stag_ffi.h>
#include <inttypes.h>
#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

typedef stag_str_t Str;

/* Status is a Win32 DWORD error code, or -1 for missing / deadline_expired. */
enum { missing = -1, deadline_expired = -1 };

/* ---- UTF-8 <-> UTF-16 & path helpers ---- */

static Str string_u8(const char *s) {
  return stag_str_new((const uint8_t *)s, strlen(s));
}

static DWORD utf8_to_wide_bytes(const uint8_t *data, size_t len,
                                wchar_t **out_w, size_t *out_len) {
  if (len > 0 && memchr(data, 0, len)) return ERROR_INVALID_PARAMETER;
  if (len > (size_t)INT_MAX) return ERROR_INVALID_PARAMETER;
  if (len == 0) {
    wchar_t *w = malloc(sizeof(wchar_t));
    if (!w) return ERROR_NOT_ENOUGH_MEMORY;
    w[0] = L'\0';
    *out_w = w;
    if (out_len) *out_len = 0;
    return 0;
  }
  int need = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                 (const char *)data, (int)len, NULL, 0);
  if (need <= 0) return GetLastError();
  wchar_t *w = malloc(((size_t)need + 1) * sizeof(wchar_t));
  if (!w) return ERROR_NOT_ENOUGH_MEMORY;
  int got = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                (const char *)data, (int)len, w, need);
  if (got <= 0) {
    DWORD err = GetLastError();
    free(w);
    return err;
  }
  w[got] = L'\0';
  *out_w = w;
  if (out_len) *out_len = (size_t)got;
  return 0;
}

static DWORD utf8_to_wide_str(Str s, wchar_t **out_w, size_t *out_len) {
  return utf8_to_wide_bytes(stag_str_data(s), stag_str_len(s), out_w, out_len);
}

static DWORD wide_to_utf8(const wchar_t *src, size_t src_len,
                          char **out_u8, size_t *out_len) {
  if (src_len > (size_t)INT_MAX) return ERROR_INVALID_PARAMETER;
  if (src_len == 0) {
    char *s = malloc(1);
    if (!s) return ERROR_NOT_ENOUGH_MEMORY;
    s[0] = '\0';
    *out_u8 = s;
    if (out_len) *out_len = 0;
    return 0;
  }
  int need = WideCharToMultiByte(CP_UTF8, 0, src, (int)src_len,
                                 NULL, 0, NULL, NULL);
  if (need <= 0) return GetLastError();
  char *s = malloc((size_t)need + 1);
  if (!s) return ERROR_NOT_ENOUGH_MEMORY;
  int got = WideCharToMultiByte(CP_UTF8, 0, src, (int)src_len,
                                s, need, NULL, NULL);
  if (got <= 0) {
    DWORD err = GetLastError();
    free(s);
    return err;
  }
  s[got] = '\0';
  *out_u8 = s;
  if (out_len) *out_len = (size_t)got;
  return 0;
}

static DWORD wide_to_str(const wchar_t *src, size_t src_len, Str *out) {
  char *u8 = NULL;
  size_t len = 0;
  DWORD err = wide_to_utf8(src, src_len, &u8, &len);
  if (err) return err;
  *out = stag_str_new((const uint8_t *)u8, len);
  free(u8);
  return 0;
}

static void normalize_slashes_w(wchar_t *p) {
  for (; *p; ++p) {
    if (*p == L'\\') *p = L'/';
  }
}

static int is_missing_err(DWORD err) {
  return err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND;
}

static int is_ascii_letter_w(wchar_t c) {
  return (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z');
}

static void close_handle(HANDLE *h) {
  if (*h != NULL && *h != INVALID_HANDLE_VALUE) {
    CloseHandle(*h);
    *h = INVALID_HANDLE_VALUE;
  }
}

static DWORD random_hex_w(size_t num_bytes, wchar_t *out) {
  uint8_t buf[32];
  if (num_bytes > sizeof buf) return ERROR_INVALID_PARAMETER;
  NTSTATUS st = BCryptGenRandom(NULL, buf, (ULONG)num_bytes,
                                BCRYPT_USE_SYSTEM_PREFERRED_RNG);
  if (st < 0) return ERROR_GEN_FAILURE;
  static const wchar_t hex[] = L"0123456789abcdef";
  for (size_t i = 0; i < num_bytes; ++i) {
    out[2 * i] = hex[(buf[i] >> 4) & 0xf];
    out[2 * i + 1] = hex[buf[i] & 0xf];
  }
  out[2 * num_bytes] = L'\0';
  return 0;
}

/* ---- Error formatting, clock, CPU, PID, OS, stack ---- */

Str host_error(int64_t status) {
  DWORD code = (DWORD)status;
  LPWSTR wmsg = NULL;
  DWORD n = FormatMessageW(
      FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
          FORMAT_MESSAGE_IGNORE_INSERTS,
      NULL, code, 0, (LPWSTR)&wmsg, 0, NULL);
  if (n > 0 && wmsg) {
    while (n > 0 && (wmsg[n - 1] == L'\r' || wmsg[n - 1] == L'\n' ||
                     wmsg[n - 1] == L' ')) {
      --n;
    }
    Str out = 0;
    DWORD err = wide_to_str(wmsg, n, &out);
    LocalFree(wmsg);
    if (!err) return out;
  } else if (wmsg) {
    LocalFree(wmsg);
  }
  char fallback[64];
  snprintf(fallback, sizeof fallback, "Win32 error %lu", (unsigned long)code);
  return string_u8(fallback);
}

int64_t host_clock(void) {
  LARGE_INTEGER counter, freq;
  if (!QueryPerformanceCounter(&counter) || !QueryPerformanceFrequency(&freq) ||
      freq.QuadPart <= 0) {
    return -1;
  }
  unsigned __int128 ticks = (unsigned __int128)(uint64_t)counter.QuadPart;
  unsigned __int128 ns = (ticks * 1000000000ULL) / (uint64_t)freq.QuadPart;
  return (int64_t)ns;
}

int64_t host_cpu_count(void) {
  DWORD n = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
  return n >= 1 ? (int64_t)n : 1;
}

int64_t host_pid(void) {
  return (int64_t)GetCurrentProcessId();
}

int64_t host_os(void) {
  return 2; /* 0 = Linux, 1 = Darwin, 2 = Windows */
}

int64_t host_stack_kb(void) {
  ULONG_PTR low = 0, high = 0;
  GetCurrentThreadStackLimits(&low, &high);
  if (high <= low) return 0;
  uint64_t bytes = (uint64_t)(high - low);
  const uint64_t target = 256ULL * 1024ULL * 1024ULL;
  if (bytes > target) bytes = target;
  return (int64_t)(bytes / 1024ULL);
}

/* ---- Length-prefixed binary framing (shared with Source.Binary) ---- */

struct frame { uint8_t *data; size_t size, capacity; };

static DWORD frame_append_bytes(struct frame *f, const uint8_t *bytes, size_t n) {
  if (n > UINT32_MAX || f->size > PTRDIFF_MAX - 4 - n) return ERROR_ARITHMETIC_OVERFLOW;
  size_t needed = f->size + 4 + n;
  if (needed > f->capacity) {
    size_t cap = needed > PTRDIFF_MAX / 2 ? needed : 2 * needed;
    uint8_t *p = realloc(f->data, cap);
    if (!p) return ERROR_NOT_ENOUGH_MEMORY;
    f->data = p;
    f->capacity = cap;
  }
  for (int i = 0; i < 4; ++i) f->data[f->size++] = (uint8_t)(n >> (8 * i));
  if (n > 0) memcpy(f->data + f->size, bytes, n);
  f->size += n;
  return 0;
}

static DWORD frame_append_wide(struct frame *f, const wchar_t *w, size_t wlen) {
  char *u8 = NULL;
  size_t u8_len = 0;
  DWORD err = wide_to_utf8(w, wlen, &u8, &u8_len);
  if (err) return err;
  err = frame_append_bytes(f, (const uint8_t *)u8, u8_len);
  free(u8);
  return err;
}

static DWORD frame_finish(struct frame *f, DWORD err, Str *out) {
  if (!err) *out = stag_str_new(f->data ? f->data : (const uint8_t *)"", f->size);
  free(f->data);
  f->data = NULL;
  f->size = f->capacity = 0;
  return err;
}

struct cursor { const uint8_t *p; size_t left; };

static DWORD cursor_field_wide(struct cursor *c, wchar_t **out_w, size_t *out_len) {
  if (c->left < 4) return ERROR_INVALID_PARAMETER;
  size_t n = 0;
  for (int i = 0; i < 4; ++i) n |= (size_t)c->p[i] << (8 * i);
  if (n > c->left - 4) return ERROR_INVALID_PARAMETER;
  DWORD err = utf8_to_wide_bytes(c->p + 4, n, out_w, out_len);
  c->p += n + 4;
  c->left -= n + 4;
  return err;
}

/* ---- Environment ---- */

int64_t host_env(Str key, Str *out) {
  wchar_t *wkey = NULL;
  size_t klen = 0;
  DWORD err = utf8_to_wide_str(key, &wkey, &klen);
  if (err) return (int64_t)err;
  if (klen == 0 || wcschr(wkey, L'=')) {
    free(wkey);
    return ERROR_INVALID_PARAMETER;
  }
  DWORD cap = 256;
  wchar_t *buf = malloc(cap * sizeof(wchar_t));
  if (!buf) {
    free(wkey);
    return ERROR_NOT_ENOUGH_MEMORY;
  }
  for (;;) {
    SetLastError(0);
    DWORD got = GetEnvironmentVariableW(wkey, buf, cap);
    if (got == 0) {
      DWORD le = GetLastError();
      free(buf);
      free(wkey);
      if (le == ERROR_ENVVAR_NOT_FOUND) return missing;
      if (le == 0) {
        *out = stag_str_new((const uint8_t *)"", 0);
        return 0;
      }
      return (int64_t)le;
    }
    if (got < cap) {
      err = wide_to_str(buf, got, out);
      free(buf);
      free(wkey);
      return (int64_t)err;
    }
    wchar_t *grown = realloc(buf, (size_t)got * sizeof(wchar_t));
    if (!grown) {
      free(buf);
      free(wkey);
      return ERROR_NOT_ENOUGH_MEMORY;
    }
    buf = grown;
    cap = got;
  }
}

int64_t host_environment(Str *out) {
  LPWCH block = GetEnvironmentStringsW();
  if (!block) return (int64_t)GetLastError();
  struct frame f = {0};
  DWORD err = 0;
  for (const wchar_t *p = block; *p && !err; p += wcslen(p) + 1) {
    /* Skip hidden Windows per-drive CWD entries like "=C:=C:\dir". */
    if (p[0] == L'=') continue;
    if (!wcschr(p, L'=')) continue;
    err = frame_append_wide(&f, p, wcslen(p));
  }
  FreeEnvironmentStringsW(block);
  return (int64_t)frame_finish(&f, err, out);
}

/* ---- Filesystem metadata, directory listing, realpath, readlink ---- */

static DWORD realpath_wide(const wchar_t *wpath, wchar_t **out_w, size_t *out_len) {
  HANDLE h = CreateFileW(
      wpath, 0,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
      NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
  if (h == INVALID_HANDLE_VALUE) return GetLastError();
  DWORD cap = 512;
  wchar_t *buf = malloc(cap * sizeof(wchar_t));
  if (!buf) {
    CloseHandle(h);
    return ERROR_NOT_ENOUGH_MEMORY;
  }
  DWORD got = 0;
  for (;;) {
    got = GetFinalPathNameByHandleW(h, buf, cap,
                                    FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (got == 0) {
      DWORD err = GetLastError();
      free(buf);
      CloseHandle(h);
      return err;
    }
    if (got < cap) break;
    wchar_t *grown = realloc(buf, ((size_t)got + 1) * sizeof(wchar_t));
    if (!grown) {
      free(buf);
      CloseHandle(h);
      return ERROR_NOT_ENOUGH_MEMORY;
    }
    buf = grown;
    cap = got + 1;
  }
  CloseHandle(h);

  /* Strip \\?\ prefix when within MAX_PATH (leaving room for NUL), and
     only for DOS drive paths (\\?\X:\...) or UNC paths (\\?\UNC\...), never
     volume GUID paths (\\?\Volume{...}\...). Normalize to forward slashes. */
  wchar_t *res = NULL;
  size_t rlen = 0;
  if (got >= 8 && wcsncmp(buf, L"\\\\?\\UNC\\", 8) == 0 && (got - 6) < MAX_PATH) {
    rlen = (size_t)got - 6; /* "//" + rest after "\\?\UNC\" */
    res = malloc((rlen + 1) * sizeof(wchar_t));
    if (!res) { free(buf); return ERROR_NOT_ENOUGH_MEMORY; }
    res[0] = L'/';
    res[1] = L'/';
    wmemcpy(res + 2, buf + 8, (size_t)got - 8);
    res[rlen] = L'\0';
    normalize_slashes_w(res);
    free(buf);
  } else if (got >= 6 && wcsncmp(buf, L"\\\\?\\", 4) == 0 &&
             is_ascii_letter_w(buf[4]) && buf[5] == L':' &&
             (got - 4) < MAX_PATH) {
    rlen = (size_t)got - 4;
    res = malloc((rlen + 1) * sizeof(wchar_t));
    if (!res) { free(buf); return ERROR_NOT_ENOUGH_MEMORY; }
    wmemcpy(res, buf + 4, rlen);
    res[rlen] = L'\0';
    normalize_slashes_w(res);
    free(buf);
  } else {
    res = buf;
    rlen = (size_t)got;
    if (!(rlen >= 4 && wcsncmp(res, L"\\\\?\\", 4) == 0)) {
      normalize_slashes_w(res);
    }
  }
  *out_w = res;
  if (out_len) *out_len = rlen;
  return 0;
}

int64_t host_names(Str value, Str *out) {
  wchar_t *wpath = NULL;
  size_t plen = 0;
  DWORD err = utf8_to_wide_str(value, &wpath, &plen);
  if (err) return (int64_t)err;
  if (plen == 0) {
    free(wpath);
    return ERROR_PATH_NOT_FOUND;
  }
  /* Verify target exists and is a directory (following reparse points). */
  HANDLE dh = CreateFileW(
      wpath, FILE_LIST_DIRECTORY,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
      NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
  if (dh == INVALID_HANDLE_VALUE) {
    err = GetLastError();
    free(wpath);
    return (int64_t)err;
  }
  BY_HANDLE_FILE_INFORMATION bhfi;
  if (!GetFileInformationByHandle(dh, &bhfi)) {
    err = GetLastError();
    CloseHandle(dh);
    free(wpath);
    return (int64_t)err;
  }
  CloseHandle(dh);
  if (!(bhfi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
    free(wpath);
    return ERROR_DIRECTORY;
  }

  int has_sep = (wpath[plen - 1] == L'\\' || wpath[plen - 1] == L'/');
  wchar_t *pattern = malloc((plen + (has_sep ? 2 : 3)) * sizeof(wchar_t));
  if (!pattern) {
    free(wpath);
    return ERROR_NOT_ENOUGH_MEMORY;
  }
  wmemcpy(pattern, wpath, plen);
  size_t pos = plen;
  if (!has_sep) pattern[pos++] = L'\\';
  pattern[pos++] = L'*';
  pattern[pos] = L'\0';
  free(wpath);

  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileExW(pattern, FindExInfoBasic, &fd,
                              FindExSearchNameMatch, NULL,
                              FIND_FIRST_EX_LARGE_FETCH);
  if (h == INVALID_HANDLE_VALUE) {
    err = GetLastError();
    free(pattern);
    if (err == ERROR_FILE_NOT_FOUND) {
      *out = stag_str_new((const uint8_t *)"", 0);
      return 0;
    }
    return (int64_t)err;
  }
  free(pattern);

  struct frame f = {0};
  err = 0;
  for (;;) {
    if (wcscmp(fd.cFileName, L".") != 0 && wcscmp(fd.cFileName, L"..") != 0) {
      err = frame_append_wide(&f, fd.cFileName, wcslen(fd.cFileName));
      if (err) break;
    }
    if (!FindNextFileW(h, &fd)) {
      DWORD le = GetLastError();
      if (le != ERROR_NO_MORE_FILES) err = le;
      break;
    }
  }
  FindClose(h);
  return (int64_t)frame_finish(&f, err, out);
}

int64_t host_revision(Str value, Str *out) {
  wchar_t *wpath = NULL;
  DWORD err = utf8_to_wide_str(value, &wpath, NULL);
  if (err) return (int64_t)err;
  HANDLE h = CreateFileW(
      wpath, FILE_READ_ATTRIBUTES,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
      NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
  if (h == INVALID_HANDLE_VALUE) {
    err = GetLastError();
    free(wpath);
    return is_missing_err(err) ? missing : (int64_t)err;
  }
  free(wpath);
  BY_HANDLE_FILE_INFORMATION bhfi;
  FILE_BASIC_INFO basic;
  if (!GetFileInformationByHandle(h, &bhfi) ||
      !GetFileInformationByHandleEx(h, FileBasicInfo, &basic, sizeof basic)) {
    err = GetLastError();
    CloseHandle(h);
    return (int64_t)err;
  }
  CloseHandle(h);
  uint64_t file_idx = ((uint64_t)bhfi.nFileIndexHigh << 32) | bhfi.nFileIndexLow;
  uint64_t file_sz = ((uint64_t)bhfi.nFileSizeHigh << 32) | bhfi.nFileSizeLow;
  char stamp[160];
  snprintf(stamp, sizeof stamp, "%lu:%" PRIu64 ":%" PRIu64 ":%" PRId64 ":%" PRId64,
           (unsigned long)bhfi.dwVolumeSerialNumber,
           file_idx, file_sz,
           (int64_t)basic.LastWriteTime.QuadPart,
           (int64_t)basic.ChangeTime.QuadPart);
  *out = string_u8(stamp);
  return 0;
}

int64_t host_kind(Str value, int64_t *out) {
  wchar_t *wpath = NULL;
  DWORD err = utf8_to_wide_str(value, &wpath, NULL);
  if (err) return (int64_t)err;
  *out = 0;
  WIN32_FILE_ATTRIBUTE_DATA fad;
  if (!GetFileAttributesExW(wpath, GetFileExInfoStandard, &fad)) {
    err = GetLastError();
    free(wpath);
    return is_missing_err(err) ? 0 : (int64_t)err;
  }
  if (!(fad.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
    *out = (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? 2 : 1;
    free(wpath);
    return 0;
  }
  /* Follow reparse point: symlink to regular file -> 1; symlink/junction to dir -> 0; broken -> error. */
  HANDLE h = CreateFileW(
      wpath, FILE_READ_ATTRIBUTES,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
      NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
  if (h == INVALID_HANDLE_VALUE) {
    err = GetLastError();
    free(wpath);
    return (int64_t)err;
  }
  free(wpath);
  BY_HANDLE_FILE_INFORMATION bhfi;
  if (!GetFileInformationByHandle(h, &bhfi)) {
    err = GetLastError();
    CloseHandle(h);
    return (int64_t)err;
  }
  CloseHandle(h);
  if (!(bhfi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) *out = 1;
  return 0;
}

static int64_t stat_kind_impl(Str value, int want_dir, uint8_t *out) {
  wchar_t *wpath = NULL;
  DWORD err = utf8_to_wide_str(value, &wpath, NULL);
  if (err) return (int64_t)err;
  WIN32_FILE_ATTRIBUTE_DATA fad;
  if (!GetFileAttributesExW(wpath, GetFileExInfoStandard, &fad)) {
    err = GetLastError();
    free(wpath);
    return is_missing_err(err) ? missing : (int64_t)err;
  }
  DWORD attrs = fad.dwFileAttributes;
  if (attrs & FILE_ATTRIBUTE_REPARSE_POINT) {
    HANDLE h = CreateFileW(
        wpath, FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (h == INVALID_HANDLE_VALUE) {
      err = GetLastError();
      free(wpath);
      return is_missing_err(err) ? missing : (int64_t)err;
    }
    free(wpath);
    BY_HANDLE_FILE_INFORMATION bhfi;
    if (!GetFileInformationByHandle(h, &bhfi)) {
      err = GetLastError();
      CloseHandle(h);
      return (int64_t)err;
    }
    CloseHandle(h);
    attrs = bhfi.dwFileAttributes;
  } else {
    free(wpath);
  }
  int is_dir = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
  *out = (uint8_t)(want_dir ? is_dir : !is_dir);
  return 0;
}

int64_t host_stat(Str value, uint8_t *out) { return stat_kind_impl(value, 0, out); }
int64_t host_directory(Str value, uint8_t *out) { return stat_kind_impl(value, 1, out); }

int64_t host_size(Str value, int64_t *out) {
  wchar_t *wpath = NULL;
  DWORD err = utf8_to_wide_str(value, &wpath, NULL);
  if (err) return (int64_t)err;
  WIN32_FILE_ATTRIBUTE_DATA fad;
  if (!GetFileAttributesExW(wpath, GetFileExInfoStandard, &fad)) {
    err = GetLastError();
    free(wpath);
    return (int64_t)err;
  }
  if (fad.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
    HANDLE h = CreateFileW(
        wpath, FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (h == INVALID_HANDLE_VALUE) {
      err = GetLastError();
      free(wpath);
      return (int64_t)err;
    }
    free(wpath);
    BY_HANDLE_FILE_INFORMATION bhfi;
    if (!GetFileInformationByHandle(h, &bhfi)) {
      err = GetLastError();
      CloseHandle(h);
      return (int64_t)err;
    }
    CloseHandle(h);
    *out = (int64_t)(((uint64_t)bhfi.nFileSizeHigh << 32) | bhfi.nFileSizeLow);
    return 0;
  }
  free(wpath);
  *out = (int64_t)(((uint64_t)fad.nFileSizeHigh << 32) | fad.nFileSizeLow);
  return 0;
}

int64_t host_mkdir(Str value) {
  wchar_t *wpath = NULL;
  DWORD err = utf8_to_wide_str(value, &wpath, NULL);
  if (err) return (int64_t)err;
  if (!CreateDirectoryW(wpath, NULL)) {
    err = GetLastError();
    if (err == ERROR_ALREADY_EXISTS) {
      WIN32_FILE_ATTRIBUTE_DATA fad;
      if (GetFileAttributesExW(wpath, GetFileExInfoStandard, &fad) &&
          (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
          !(fad.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
        err = 0;
      }
    }
  }
  free(wpath);
  return (int64_t)err;
}

int64_t host_realpath(Str value, Str *out) {
  wchar_t *wpath = NULL;
  DWORD err = utf8_to_wide_str(value, &wpath, NULL);
  if (err) return (int64_t)err;
  wchar_t *real = NULL;
  size_t rlen = 0;
  err = realpath_wide(wpath, &real, &rlen);
  free(wpath);
  if (err) return is_missing_err(err) ? missing : (int64_t)err;
  err = wide_to_str(real, rlen, out);
  free(real);
  return (int64_t)err;
}

struct stag_reparse_data_buffer {
  ULONG ReparseTag;
  USHORT ReparseDataLength;
  USHORT Reserved;
  union {
    struct {
      USHORT SubstituteNameOffset;
      USHORT SubstituteNameLength;
      USHORT PrintNameOffset;
      USHORT PrintNameLength;
      ULONG Flags;
      WCHAR PathBuffer[1];
    } SymbolicLinkReparseBuffer;
    struct {
      USHORT SubstituteNameOffset;
      USHORT SubstituteNameLength;
      USHORT PrintNameOffset;
      USHORT PrintNameLength;
      WCHAR PathBuffer[1];
    } MountPointReparseBuffer;
  };
};

int64_t host_readlink(Str value, Str *out) {
  wchar_t *wpath = NULL;
  DWORD err = utf8_to_wide_str(value, &wpath, NULL);
  if (err) return (int64_t)err;
  HANDLE h = CreateFileW(
      wpath, 0,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
      NULL, OPEN_EXISTING,
      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
  if (h == INVALID_HANDLE_VALUE) {
    err = GetLastError();
    free(wpath);
    return is_missing_err(err) ? missing : (int64_t)err;
  }
  free(wpath);
  BY_HANDLE_FILE_INFORMATION bhfi;
  if (!GetFileInformationByHandle(h, &bhfi)) {
    err = GetLastError();
    CloseHandle(h);
    return (int64_t)err;
  }
  if (!(bhfi.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
    CloseHandle(h);
    return missing;
  }
  uint8_t *buf = malloc(MAXIMUM_REPARSE_DATA_BUFFER_SIZE);
  if (!buf) {
    CloseHandle(h);
    return ERROR_NOT_ENOUGH_MEMORY;
  }
  DWORD bytes_ret = 0;
  if (!DeviceIoControl(h, FSCTL_GET_REPARSE_POINT, NULL, 0,
                       buf, MAXIMUM_REPARSE_DATA_BUFFER_SIZE,
                       &bytes_ret, NULL)) {
    err = GetLastError();
    free(buf);
    CloseHandle(h);
    return (int64_t)err;
  }
  CloseHandle(h);

  if (bytes_ret < 8) {
    free(buf);
    return ERROR_INVALID_DATA;
  }
  const struct stag_reparse_data_buffer *rdb =
      (const struct stag_reparse_data_buffer *)buf;
  size_t path_buf_off = 0;
  USHORT off = 0, len = 0;
  if (rdb->ReparseTag == IO_REPARSE_TAG_SYMLINK) {
    path_buf_off = offsetof(struct stag_reparse_data_buffer,
                            SymbolicLinkReparseBuffer.PathBuffer);
    if ((size_t)bytes_ret < path_buf_off) {
      free(buf);
      return ERROR_INVALID_DATA;
    }
    off = rdb->SymbolicLinkReparseBuffer.PrintNameLength > 0
              ? rdb->SymbolicLinkReparseBuffer.PrintNameOffset
              : rdb->SymbolicLinkReparseBuffer.SubstituteNameOffset;
    len = rdb->SymbolicLinkReparseBuffer.PrintNameLength > 0
              ? rdb->SymbolicLinkReparseBuffer.PrintNameLength
              : rdb->SymbolicLinkReparseBuffer.SubstituteNameLength;
  } else if (rdb->ReparseTag == IO_REPARSE_TAG_MOUNT_POINT) {
    path_buf_off = offsetof(struct stag_reparse_data_buffer,
                            MountPointReparseBuffer.PathBuffer);
    if ((size_t)bytes_ret < path_buf_off) {
      free(buf);
      return ERROR_INVALID_DATA;
    }
    off = rdb->MountPointReparseBuffer.PrintNameLength > 0
              ? rdb->MountPointReparseBuffer.PrintNameOffset
              : rdb->MountPointReparseBuffer.SubstituteNameOffset;
    len = rdb->MountPointReparseBuffer.PrintNameLength > 0
              ? rdb->MountPointReparseBuffer.PrintNameLength
              : rdb->MountPointReparseBuffer.SubstituteNameLength;
  } else {
    free(buf);
    return missing;
  }
  size_t avail = (size_t)bytes_ret - path_buf_off;
  if ((off % sizeof(wchar_t)) != 0 || (len % sizeof(wchar_t)) != 0 ||
      (size_t)off > avail || (size_t)len > avail - (size_t)off) {
    free(buf);
    return ERROR_INVALID_DATA;
  }
  const wchar_t *target = (const wchar_t *)(buf + path_buf_off + off);
  size_t tchars = (size_t)len / sizeof(wchar_t);
  if (tchars >= 8 && wcsncmp(target, L"\\??\\UNC\\", 8) == 0) {
    size_t uchars = tchars - 6; /* "\\" + rest after "\??\UNC\" */
    wchar_t *unc = malloc((uchars + 1) * sizeof(wchar_t));
    if (!unc) {
      free(buf);
      return ERROR_NOT_ENOUGH_MEMORY;
    }
    unc[0] = L'\\';
    unc[1] = L'\\';
    wmemcpy(unc + 2, target + 8, tchars - 8);
    unc[uchars] = L'\0';
    err = wide_to_str(unc, uchars, out);
    free(unc);
    free(buf);
    return (int64_t)err;
  }
  if (tchars >= 4 && wcsncmp(target, L"\\??\\", 4) == 0) {
    target += 4;
    tchars -= 4;
  }
  err = wide_to_str(target, tchars, out);
  free(buf);
  return (int64_t)err;
}

int64_t host_executable(Str *out) {
  DWORD cap = 512;
  wchar_t *buf = malloc(cap * sizeof(wchar_t));
  if (!buf) return ERROR_NOT_ENOUGH_MEMORY;
  DWORD got = 0;
  for (;;) {
    got = GetModuleFileNameW(NULL, buf, cap);
    if (got == 0) {
      DWORD err = GetLastError();
      free(buf);
      return (int64_t)err;
    }
    if (got < cap) break;
    if (cap >= 65536) {
      free(buf);
      return ERROR_FILENAME_EXCED_RANGE;
    }
    cap *= 2;
    wchar_t *grown = realloc(buf, cap * sizeof(wchar_t));
    if (!grown) {
      free(buf);
      return ERROR_NOT_ENOUGH_MEMORY;
    }
    buf = grown;
  }
  wchar_t *real = NULL;
  size_t rlen = 0;
  DWORD err = realpath_wide(buf, &real, &rlen);
  if (!err) {
    free(buf);
    err = wide_to_str(real, rlen, out);
    free(real);
  } else {
    normalize_slashes_w(buf);
    err = wide_to_str(buf, got, out);
    free(buf);
  }
  return (int64_t)err;
}

/* ---- File locking ---- */

int64_t host_acquire_lock(Str value, int64_t *out) {
  wchar_t *wpath = NULL;
  size_t plen = 0;
  DWORD err = utf8_to_wide_str(value, &wpath, &plen);
  if (err) return (int64_t)err;
  if (plen == 0) {
    free(wpath);
    return ERROR_INVALID_PARAMETER;
  }
  int64_t start_ns = host_clock();
  if (start_ns < 0) {
    free(wpath);
    return ERROR_GEN_FAILURE;
  }
  HANDLE h = CreateFileW(
      wpath, GENERIC_READ | GENERIC_WRITE,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
      NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
  if (h == INVALID_HANDLE_VALUE) {
    err = GetLastError();
    free(wpath);
    return (int64_t)err;
  }
  free(wpath);

  DWORD delay_ms = 10;
  for (;;) {
    OVERLAPPED ov;
    memset(&ov, 0, sizeof ov);
    if (LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                   0, MAXDWORD, MAXDWORD, &ov)) {
      *out = (int64_t)(intptr_t)h;
      return 0;
    }
    err = GetLastError();
    if (err != ERROR_LOCK_VIOLATION) {
      CloseHandle(h);
      return (int64_t)err;
    }
    int64_t now_ns = host_clock();
    if (now_ns < 0 || now_ns - start_ns >= INT64_C(120000000000)) {
      CloseHandle(h);
      return WAIT_TIMEOUT;
    }
    Sleep(delay_ms);
    if (delay_ms < 100) {
      delay_ms = delay_ms * 2 > 100 ? 100 : delay_ms * 2;
    }
  }
}

int64_t host_release_lock(int64_t handle_val) {
  HANDLE h = (HANDLE)(intptr_t)handle_val;
  OVERLAPPED ov;
  memset(&ov, 0, sizeof ov);
  DWORD unlock_err = UnlockFileEx(h, 0, MAXDWORD, MAXDWORD, &ov) ? 0 : GetLastError();
  DWORD close_err = CloseHandle(h) ? 0 : GetLastError();
  return (int64_t)(unlock_err ? unlock_err : close_err);
}

/* ---- Mutations: rename, replace, remove, remove_tree, temp_* ---- */

static DWORD move_replace_retry(const wchar_t *src, const wchar_t *dst) {
  DWORD delay_ms = 5;
  for (int attempt = 0; attempt < 10; ++attempt) {
    if (MoveFileExW(src, dst, MOVEFILE_REPLACE_EXISTING)) return 0;
    DWORD err = GetLastError();
    if ((err != ERROR_ACCESS_DENIED && err != ERROR_SHARING_VIOLATION) ||
        attempt == 9) {
      return err;
    }
    Sleep(delay_ms);
    if (delay_ms < 50) delay_ms *= 2;
  }
  return ERROR_ACCESS_DENIED;
}

int64_t host_rename(Str from, Str to) {
  wchar_t *wsrc = NULL, *wdst = NULL;
  DWORD err = utf8_to_wide_str(from, &wsrc, NULL);
  if (err) return (int64_t)err;
  err = utf8_to_wide_str(to, &wdst, NULL);
  if (!err) {
    err = move_replace_retry(wsrc, wdst);
    free(wdst);
  }
  free(wsrc);
  return (int64_t)err;
}

static DWORD write_all_handle(HANDLE h, const uint8_t *data, size_t size) {
  size_t off = 0;
  while (off < size) {
    size_t rem = size - off;
    DWORD chunk = rem > (1u << 24) ? (1u << 24) : (DWORD)rem;
    DWORD wrote = 0;
    if (!WriteFile(h, data + off, chunk, &wrote, NULL)) return GetLastError();
    if (wrote == 0) return ERROR_WRITE_FAULT;
    off += wrote;
  }
  return 0;
}

int64_t host_replace(Str value, Str contents, uint8_t executable) {
  (void)executable;
  wchar_t *wpath = NULL;
  size_t plen = 0;
  DWORD err = utf8_to_wide_str(value, &wpath, &plen);
  if (err) return (int64_t)err;
  if (plen == 0 || wpath[plen - 1] == L'/' || wpath[plen - 1] == L'\\' ||
      (plen == 2 && is_ascii_letter_w(wpath[0]) && wpath[1] == L':')) {
    free(wpath);
    return ERROR_INVALID_PARAMETER;
  }

  /* Reject replacing an existing directory or reparse point. */
  WIN32_FILE_ATTRIBUTE_DATA fad;
  if (GetFileAttributesExW(wpath, GetFileExInfoStandard, &fad)) {
    if ((fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
        (fad.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
      free(wpath);
      return ERROR_INVALID_PARAMETER;
    }
  } else {
    DWORD le = GetLastError();
    if (!is_missing_err(le)) {
      free(wpath);
      return (int64_t)le;
    }
  }

  /* Locate parent directory prefix (preserving drive prefix for "C:foo"). */
  size_t dir_len = 0;
  for (size_t i = plen; i > 0; --i) {
    if (wpath[i - 1] == L'/' || wpath[i - 1] == L'\\') {
      dir_len = i;
      break;
    }
  }
  if (dir_len == 0 && plen >= 2 && is_ascii_letter_w(wpath[0]) && wpath[1] == L':') {
    dir_len = 2;
  }
  wchar_t nonce_hex[33];
  err = random_hex_w(16, nonce_hex);
  if (err) {
    free(wpath);
    return (int64_t)err;
  }
  size_t temp_len = dir_len + 6 + 32; /* ".stag-" + 32 hex */
  wchar_t *wtemp = malloc((temp_len + 1) * sizeof(wchar_t));
  if (!wtemp) {
    free(wpath);
    return ERROR_NOT_ENOUGH_MEMORY;
  }
  if (dir_len > 0) wmemcpy(wtemp, wpath, dir_len);
  wmemcpy(wtemp + dir_len, L".stag-", 6);
  wmemcpy(wtemp + dir_len + 6, nonce_hex, 33);

  HANDLE h = CreateFileW(wtemp, GENERIC_WRITE, 0, NULL, CREATE_NEW,
                         FILE_ATTRIBUTE_NORMAL, NULL);
  if (h == INVALID_HANDLE_VALUE) {
    err = GetLastError();
    free(wtemp);
    free(wpath);
    return (int64_t)err;
  }
  err = write_all_handle(h, stag_str_data(contents), stag_str_len(contents));
  if (!CloseHandle(h) && !err) err = GetLastError();
  if (!err) err = move_replace_retry(wtemp, wpath);
  if (err) DeleteFileW(wtemp);
  free(wtemp);
  free(wpath);
  return (int64_t)err;
}

int64_t host_remove(Str value) {
  wchar_t *wpath = NULL;
  DWORD err = utf8_to_wide_str(value, &wpath, NULL);
  if (err) return (int64_t)err;
  DWORD attrs = GetFileAttributesW(wpath);
  if (attrs == INVALID_FILE_ATTRIBUTES) {
    err = GetLastError();
    free(wpath);
    return is_missing_err(err) ? 0 : (int64_t)err;
  }
  if ((attrs & FILE_ATTRIBUTE_DIRECTORY) && (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) {
    if (attrs & FILE_ATTRIBUTE_READONLY) {
      SetFileAttributesW(wpath, attrs & ~FILE_ATTRIBUTE_READONLY);
    }
    if (!RemoveDirectoryW(wpath)) {
      err = GetLastError();
      if (is_missing_err(err)) err = 0;
    }
    free(wpath);
    return (int64_t)err;
  }
  if (attrs & FILE_ATTRIBUTE_READONLY && !(attrs & FILE_ATTRIBUTE_DIRECTORY)) {
    SetFileAttributesW(wpath, attrs & ~FILE_ATTRIBUTE_READONLY);
  }
  if (!DeleteFileW(wpath)) {
    err = GetLastError();
    if (is_missing_err(err)) err = 0;
  }
  free(wpath);
  return (int64_t)err;
}

static DWORD remove_tree_wide(const wchar_t *wpath) {
  DWORD attrs = GetFileAttributesW(wpath);
  if (attrs == INVALID_FILE_ATTRIBUTES) {
    DWORD err = GetLastError();
    return is_missing_err(err) ? 0 : err;
  }
  if (attrs & FILE_ATTRIBUTE_READONLY) {
    SetFileAttributesW(wpath, attrs & ~FILE_ATTRIBUTE_READONLY);
  }
  /* Never follow reparse points (symlinks / junctions). */
  if (attrs & FILE_ATTRIBUTE_REPARSE_POINT) {
    BOOL ok = (attrs & FILE_ATTRIBUTE_DIRECTORY) ? RemoveDirectoryW(wpath)
                                                 : DeleteFileW(wpath);
    if (!ok) {
      DWORD err = GetLastError();
      return is_missing_err(err) ? 0 : err;
    }
    return 0;
  }
  if (attrs & FILE_ATTRIBUTE_DIRECTORY) {
    size_t plen = wcslen(wpath);
    wchar_t *pattern = malloc((plen + 3) * sizeof(wchar_t));
    if (!pattern) return ERROR_NOT_ENOUGH_MEMORY;
    wmemcpy(pattern, wpath, plen);
    pattern[plen] = L'\\';
    pattern[plen + 1] = L'*';
    pattern[plen + 2] = L'\0';

    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW(pattern, FindExInfoBasic, &fd,
                                FindExSearchNameMatch, NULL,
                                FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) {
      DWORD err = GetLastError();
      free(pattern);
      if (!is_missing_err(err)) return err;
    } else {
      free(pattern);
      /* Snapshot child names before mutating directory. */
      wchar_t **children = NULL;
      size_t count = 0, cap = 0;
      DWORD err = 0;
      for (;;) {
        if (wcscmp(fd.cFileName, L".") != 0 && wcscmp(fd.cFileName, L"..") != 0) {
          if (count == cap) {
            size_t next = cap ? cap * 2 : 16;
            wchar_t **grown = realloc(children, next * sizeof *grown);
            if (!grown) { err = ERROR_NOT_ENOUGH_MEMORY; break; }
            children = grown;
            cap = next;
          }
          size_t clen = wcslen(fd.cFileName);
          wchar_t *full = malloc((plen + 1 + clen + 1) * sizeof(wchar_t));
          if (!full) { err = ERROR_NOT_ENOUGH_MEMORY; break; }
          wmemcpy(full, wpath, plen);
          full[plen] = L'\\';
          wmemcpy(full + plen + 1, fd.cFileName, clen + 1);
          children[count++] = full;
        }
        if (!FindNextFileW(h, &fd)) {
          DWORD le = GetLastError();
          if (le != ERROR_NO_MORE_FILES) err = le;
          break;
        }
      }
      FindClose(h);
      for (size_t i = 0; i < count; ++i) {
        if (!err) err = remove_tree_wide(children[i]);
        free(children[i]);
      }
      free(children);
      if (err) return err;
    }
    DWORD delay_ms = 5;
    for (int attempt = 0; attempt < 6; ++attempt) {
      if (RemoveDirectoryW(wpath)) return 0;
      DWORD err = GetLastError();
      if (is_missing_err(err)) return 0;
      if ((err != ERROR_SHARING_VIOLATION && err != ERROR_ACCESS_DENIED &&
           err != ERROR_DIR_NOT_EMPTY) || attempt == 5) {
        return err;
      }
      Sleep(delay_ms);
      delay_ms *= 2;
    }
    return ERROR_ACCESS_DENIED;
  }
  if (!DeleteFileW(wpath)) {
    DWORD err = GetLastError();
    return is_missing_err(err) ? 0 : err;
  }
  return 0;
}

int64_t host_remove_tree(Str value) {
  wchar_t *wpath = NULL;
  size_t n = 0;
  DWORD err = utf8_to_wide_str(value, &wpath, &n);
  if (err) return (int64_t)err;
  while (n > 0 && (wpath[n - 1] == L'/' || wpath[n - 1] == L'\\')) {
    wpath[--n] = L'\0';
  }
  /* Reject empty, drive root ("C:"), UNC share root ("//server/share"), "." or "..". */
  const wchar_t *base = wpath;
  for (size_t i = 0; i < n; ++i) {
    if (wpath[i] == L'/' || wpath[i] == L'\\') base = wpath + i + 1;
  }
  int is_unc_root = 0;
  if (n >= 2 && (wpath[0] == L'/' || wpath[0] == L'\\') &&
      (wpath[1] == L'/' || wpath[1] == L'\\')) {
    size_t segs = 0;
    size_t i = 2;
    while (i < n) {
      while (i < n && (wpath[i] == L'/' || wpath[i] == L'\\')) ++i;
      if (i < n) {
        ++segs;
        while (i < n && wpath[i] != L'/' && wpath[i] != L'\\') ++i;
      }
    }
    if (segs <= 2) is_unc_root = 1;
  }
  if (n == 0 || is_unc_root ||
      (n == 2 && is_ascii_letter_w(wpath[0]) && wpath[1] == L':') ||
      wcscmp(base, L".") == 0 || wcscmp(base, L"..") == 0) {
    free(wpath);
    return ERROR_INVALID_PARAMETER;
  }
  err = remove_tree_wide(wpath);
  free(wpath);
  return (int64_t)err;
}

static DWORD get_temp_root_wide(wchar_t **out_root, size_t *out_len) {
  DWORD cap = MAX_PATH + 2;
  wchar_t *buf = malloc(cap * sizeof(wchar_t));
  if (!buf) return ERROR_NOT_ENOUGH_MEMORY;
  DWORD got = GetTempPathW(cap, buf);
  if (got == 0) {
    DWORD err = GetLastError();
    free(buf);
    return err;
  }
  if (got >= cap) {
    wchar_t *grown = realloc(buf, ((size_t)got + 1) * sizeof(wchar_t));
    if (!grown) { free(buf); return ERROR_NOT_ENOUGH_MEMORY; }
    buf = grown;
    got = GetTempPathW(got + 1, buf);
    if (got == 0) {
      DWORD err = GetLastError();
      free(buf);
      return err;
    }
  }
  DWORD err = realpath_wide(buf, out_root, out_len);
  free(buf);
  return err;
}

static DWORD make_temp_dir_under(const wchar_t *root, size_t rlen,
                                 const wchar_t *prefix, size_t plen,
                                 Str *out) {
  for (size_t i = 0; i < plen; ++i) {
    if (prefix[i] == L'/' || prefix[i] == L'\\' || prefix[i] == L':') {
      return ERROR_INVALID_PARAMETER;
    }
  }
  int has_sep = rlen > 0 && (root[rlen - 1] == L'/' || root[rlen - 1] == L'\\');
  size_t total = rlen + (has_sep ? 0 : 1) + plen + 16;
  wchar_t *cand = malloc((total + 1) * sizeof(wchar_t));
  if (!cand) return ERROR_NOT_ENOUGH_MEMORY;
  wmemcpy(cand, root, rlen);
  size_t pos = rlen;
  if (!has_sep) cand[pos++] = L'/';
  wmemcpy(cand + pos, prefix, plen);
  pos += plen;

  for (int attempt = 0; attempt < 64; ++attempt) {
    DWORD err = random_hex_w(8, cand + pos);
    if (err) { free(cand); return err; }
    if (CreateDirectoryW(cand, NULL)) {
      err = wide_to_str(cand, pos + 16, out);
      free(cand);
      return err;
    }
    err = GetLastError();
    if (err != ERROR_ALREADY_EXISTS) {
      free(cand);
      return err;
    }
  }
  free(cand);
  return ERROR_ALREADY_EXISTS;
}

int64_t host_temp_dir(Str prefix_val, Str *out) {
  wchar_t *wprefix = NULL;
  size_t plen = 0;
  DWORD err = utf8_to_wide_str(prefix_val, &wprefix, &plen);
  if (err) return (int64_t)err;
  wchar_t *root = NULL;
  size_t rlen = 0;
  err = get_temp_root_wide(&root, &rlen);
  if (!err) {
    err = make_temp_dir_under(root, rlen, wprefix, plen, out);
    free(root);
  }
  free(wprefix);
  return (int64_t)err;
}

int64_t host_temp_dir_in(Str dir_val, Str prefix_val, Str *out) {
  wchar_t *wdir = NULL, *wprefix = NULL;
  size_t plen = 0;
  DWORD err = utf8_to_wide_str(dir_val, &wdir, NULL);
  if (err) return (int64_t)err;
  err = utf8_to_wide_str(prefix_val, &wprefix, &plen);
  if (!err) {
    wchar_t *root = NULL;
    size_t rlen = 0;
    err = realpath_wide(wdir, &root, &rlen);
    if (!err) {
      err = make_temp_dir_under(root, rlen, wprefix, plen, out);
      free(root);
    }
    free(wprefix);
  }
  free(wdir);
  return (int64_t)err;
}

int64_t host_temp_file(Str contents, Str *out) {
  wchar_t *root = NULL;
  size_t rlen = 0;
  DWORD err = get_temp_root_wide(&root, &rlen);
  if (err) return (int64_t)err;
  int has_sep = rlen > 0 && (root[rlen - 1] == L'/' || root[rlen - 1] == L'\\');
  size_t total = rlen + (has_sep ? 0 : 1) + 5 + 16; /* "stag-" + 16 hex */
  wchar_t *cand = malloc((total + 1) * sizeof(wchar_t));
  if (!cand) { free(root); return ERROR_NOT_ENOUGH_MEMORY; }
  wmemcpy(cand, root, rlen);
  free(root);
  size_t pos = rlen;
  if (!has_sep) cand[pos++] = L'/';
  wmemcpy(cand + pos, L"stag-", 5);
  pos += 5;

  for (int attempt = 0; attempt < 64; ++attempt) {
    err = random_hex_w(8, cand + pos);
    if (err) { free(cand); return (int64_t)err; }
    HANDLE h = CreateFileW(cand, GENERIC_WRITE, 0, NULL, CREATE_NEW,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    if (h != INVALID_HANDLE_VALUE) {
      err = write_all_handle(h, stag_str_data(contents), stag_str_len(contents));
      if (!CloseHandle(h) && !err) err = GetLastError();
      if (err) DeleteFileW(cand);
      else err = wide_to_str(cand, pos + 16, out);
      free(cand);
      return (int64_t)err;
    }
    err = GetLastError();
    if (err != ERROR_FILE_EXISTS) {
      free(cand);
      return (int64_t)err;
    }
  }
  free(cand);
  return ERROR_FILE_EXISTS;
}

/* ---- Process spawning, quoting, env merge, job objects & wait_any ---- */

struct wbuf { wchar_t *data; size_t len, cap; };

static DWORD wbuf_reserve(struct wbuf *b, size_t extra) {
  if (extra > SIZE_MAX / sizeof(wchar_t) - b->len - 1) return ERROR_ARITHMETIC_OVERFLOW;
  size_t need = b->len + extra + 1;
  if (need <= b->cap) return 0;
  size_t cap = b->cap ? b->cap : 128;
  while (cap < need) {
    if (cap > SIZE_MAX / 2 / sizeof(wchar_t)) { cap = need; break; }
    cap *= 2;
  }
  wchar_t *p = realloc(b->data, cap * sizeof(wchar_t));
  if (!p) return ERROR_NOT_ENOUGH_MEMORY;
  b->data = p;
  b->cap = cap;
  return 0;
}

static DWORD wbuf_push(struct wbuf *b, wchar_t c) {
  DWORD err = wbuf_reserve(b, 1);
  if (err) return err;
  b->data[b->len++] = c;
  b->data[b->len] = L'\0';
  return 0;
}

static DWORD wbuf_append(struct wbuf *b, const wchar_t *s, size_t n) {
  DWORD err = wbuf_reserve(b, n);
  if (err) return err;
  if (n > 0) wmemcpy(b->data + b->len, s, n);
  b->len += n;
  b->data[b->len] = L'\0';
  return 0;
}

/* Exact CommandLineToArgvW / Windows CRT quoting rules. */
static DWORD append_quoted_arg(struct wbuf *b, const wchar_t *arg) {
  size_t len = wcslen(arg);
  int need_quote = (len == 0);
  for (size_t i = 0; i < len && !need_quote; ++i) {
    wchar_t c = arg[i];
    if (c == L' ' || c == L'\t' || c == L'\n' || c == L'\v' || c == L'"') {
      need_quote = 1;
    }
  }
  if (!need_quote) return wbuf_append(b, arg, len);
  DWORD err = wbuf_push(b, L'"');
  if (err) return err;
  for (size_t i = 0; i < len; ) {
    size_t slashes = 0;
    while (i < len && arg[i] == L'\\') { ++slashes; ++i; }
    if (i == len) {
      for (size_t k = 0; k < slashes * 2; ++k) {
        if ((err = wbuf_push(b, L'\\')) != 0) return err;
      }
      break;
    } else if (arg[i] == L'"') {
      for (size_t k = 0; k < slashes * 2 + 1; ++k) {
        if ((err = wbuf_push(b, L'\\')) != 0) return err;
      }
      if ((err = wbuf_push(b, L'"')) != 0) return err;
      ++i;
    } else {
      for (size_t k = 0; k < slashes; ++k) {
        if ((err = wbuf_push(b, L'\\')) != 0) return err;
      }
      if ((err = wbuf_push(b, arg[i])) != 0) return err;
      ++i;
    }
  }
  return wbuf_push(b, L'"');
}

/* Quote an argument for cmd.exe /d /c "..." batch script execution.
   Inside double quotes, cmd.exe treats &, |, <, >, ^, (, ), ;, ,, =, and
   whitespace literally. Reject raw CR/LF, and break up '%' variable expansion
   by closing the quote and emitting ^% outside quotes before reopening. */
static DWORD append_cmd_batch_arg(struct wbuf *b, const wchar_t *arg) {
  size_t len = wcslen(arg);
  int need_quote = (len == 0);
  for (size_t i = 0; i < len; ++i) {
    wchar_t c = arg[i];
    if (c == L'\r' || c == L'\n') return ERROR_INVALID_PARAMETER;
    if (c == L' ' || c == L'\t' || c == L'\v' || c == L'"' ||
        c == L'&' || c == L'|' || c == L'<' || c == L'>' ||
        c == L'^' || c == L'(' || c == L')' || c == L'%' ||
        c == L'!' || c == L';' || c == L',' || c == L'=') {
      need_quote = 1;
    }
  }
  if (!need_quote) return wbuf_append(b, arg, len);
  DWORD err = wbuf_push(b, L'"');
  if (err) return err;
  for (size_t i = 0; i < len; ) {
    size_t slashes = 0;
    while (i < len && arg[i] == L'\\') { ++slashes; ++i; }
    if (i == len) {
      for (size_t k = 0; k < slashes * 2; ++k) {
        if ((err = wbuf_push(b, L'\\')) != 0) return err;
      }
      break;
    } else if (arg[i] == L'"') {
      for (size_t k = 0; k < slashes * 2 + 1; ++k) {
        if ((err = wbuf_push(b, L'\\')) != 0) return err;
      }
      if ((err = wbuf_push(b, L'"')) != 0) return err;
      ++i;
    } else if (arg[i] == L'%') {
      for (size_t k = 0; k < slashes; ++k) {
        if ((err = wbuf_push(b, L'\\')) != 0) return err;
      }
      /* Close quote, emit escaped %, reopen quote so cmd /c won't expand %VAR%. */
      if ((err = wbuf_append(b, L"\"^%\"", 4)) != 0) return err;
      ++i;
    } else {
      for (size_t k = 0; k < slashes; ++k) {
        if ((err = wbuf_push(b, L'\\')) != 0) return err;
      }
      if ((err = wbuf_push(b, arg[i])) != 0) return err;
      ++i;
    }
  }
  return wbuf_push(b, L'"');
}

static int ends_with_ci_w(const wchar_t *s, const wchar_t *suffix) {
  size_t slen = wcslen(s);
  size_t suflen = wcslen(suffix);
  if (slen < suflen) return 0;
  return CompareStringOrdinal(s + slen - suflen, (int)suflen,
                              suffix, (int)suflen, TRUE) == CSTR_EQUAL;
}

static int is_batch_script_w(const wchar_t *path) {
  return ends_with_ci_w(path, L".cmd") || ends_with_ci_w(path, L".bat");
}

static DWORD search_path_ext(const wchar_t *search_dir, const wchar_t *name,
                             const wchar_t *ext, wchar_t **out) {
  DWORD cap = 512;
  wchar_t *buf = malloc(cap * sizeof(wchar_t));
  if (!buf) return ERROR_NOT_ENOUGH_MEMORY;
  for (;;) {
    DWORD got = SearchPathW(search_dir, name, ext, cap, buf, NULL);
    if (got == 0) {
      DWORD err = GetLastError();
      free(buf);
      return err;
    }
    if (got < cap) {
      DWORD attrs = GetFileAttributesW(buf);
      if (attrs == INVALID_FILE_ATTRIBUTES) {
        DWORD err = GetLastError();
        free(buf);
        return err;
      }
      if (attrs & FILE_ATTRIBUTE_DIRECTORY) {
        free(buf);
        return ERROR_ACCESS_DENIED;
      }
      *out = buf;
      return 0;
    }
    wchar_t *grown = realloc(buf, ((size_t)got + 1) * sizeof(wchar_t));
    if (!grown) { free(buf); return ERROR_NOT_ENOUGH_MEMORY; }
    buf = grown;
    cap = got + 1;
  }
}

static DWORD check_explicit_file(const wchar_t *path, wchar_t **out) {
  DWORD attrs = GetFileAttributesW(path);
  if (attrs == INVALID_FILE_ATTRIBUTES) return GetLastError();
  if (attrs & FILE_ATTRIBUTE_DIRECTORY) return ERROR_ACCESS_DENIED;
  size_t len = wcslen(path);
  wchar_t *copy = malloc((len + 1) * sizeof(wchar_t));
  if (!copy) return ERROR_NOT_ENOUGH_MEMORY;
  wmemcpy(copy, path, len + 1);
  *out = copy;
  return 0;
}

static wchar_t *find_path_in_env_block(const wchar_t *env_block) {
  if (!env_block) return NULL;
  for (const wchar_t *p = env_block; *p; p += wcslen(p) + 1) {
    if (wcslen(p) >= 5 && p[4] == L'=' &&
        CompareStringOrdinal(p, 4, L"PATH", 4, TRUE) == CSTR_EQUAL) {
      size_t vlen = wcslen(p + 5);
      wchar_t *copy = malloc((vlen + 1) * sizeof(wchar_t));
      if (copy) wmemcpy(copy, p + 5, vlen + 1);
      return copy;
    }
  }
  return NULL;
}

static DWORD get_process_path_env(wchar_t **out) {
  *out = NULL;
  DWORD need = GetEnvironmentVariableW(L"PATH", NULL, 0);
  if (need == 0) {
    DWORD le = GetLastError();
    return le == ERROR_ENVVAR_NOT_FOUND ? 0 : le;
  }
  wchar_t *buf = malloc((size_t)need * sizeof(wchar_t));
  if (!buf) return ERROR_NOT_ENOUGH_MEMORY;
  DWORD got = GetEnvironmentVariableW(L"PATH", buf, need);
  if (got == 0 || got >= need) {
    free(buf);
    return 0;
  }
  *out = buf;
  return 0;
}

static DWORD try_dir_with_candidates(const wchar_t *dir, size_t dlen,
                                     const wchar_t *const *cands, size_t ncands,
                                     wchar_t **out) {
  int has_sep = dlen > 0 && (dir[dlen - 1] == L'/' || dir[dlen - 1] == L'\\');
  DWORD last_err = ERROR_FILE_NOT_FOUND;
  for (size_t i = 0; i < ncands; ++i) {
    size_t clen = wcslen(cands[i]);
    wchar_t *full = malloc((dlen + (has_sep ? 0 : 1) + clen + 1) * sizeof(wchar_t));
    if (!full) return ERROR_NOT_ENOUGH_MEMORY;
    wmemcpy(full, dir, dlen);
    size_t pos = dlen;
    if (!has_sep) full[pos++] = L'\\';
    wmemcpy(full + pos, cands[i], clen + 1);
    DWORD err = check_explicit_file(full, out);
    free(full);
    if (!err) return 0;
    if (err == ERROR_ACCESS_DENIED) return err;
    last_err = err;
  }
  return last_err;
}

/* Resolve executable BEFORE opening redirection targets so search failures
   never create or truncate stdout/stderr files. Handles dotted names like
   "python3.12" (where SearchPathW ignores lpExtension) and strips quotes from
   quoted PATH directory entries (e.g. "C:\Program Files\LLVM\bin"). */
static DWORD resolve_command_w(const wchar_t *name, const wchar_t *env_block,
                               wchar_t **out) {
  if (!name || !name[0]) return ERROR_INVALID_PARAMETER;
  static const wchar_t *const exts[] = {L".exe", L".cmd", L".bat"};
  size_t nlen = wcslen(name);

  if (wcschr(name, L'/') || wcschr(name, L'\\') || wcschr(name, L':')) {
    DWORD err = check_explicit_file(name, out);
    if (!err || err == ERROR_ACCESS_DENIED) return err;
    for (size_t i = 0; i < 3; ++i) {
      size_t elen = wcslen(exts[i]);
      wchar_t *with_ext = malloc((nlen + elen + 1) * sizeof(wchar_t));
      if (!with_ext) return ERROR_NOT_ENOUGH_MEMORY;
      wmemcpy(with_ext, name, nlen);
      wmemcpy(with_ext + nlen, exts[i], elen + 1);
      DWORD e2 = check_explicit_file(with_ext, out);
      free(with_ext);
      if (!e2 || e2 == ERROR_ACCESS_DENIED) return e2;
    }
    return err;
  }

  /* Build candidate filenames:
     - If already ending in .exe/.cmd/.bat: try exact name.
     - Otherwise try exact name (when dotted, e.g. tool.py) and name+{.exe,.cmd,.bat}. */
  wchar_t *owned_cands[3] = {NULL, NULL, NULL};
  const wchar_t *cands[4];
  size_t ncands = 0;
  int has_known_ext = ends_with_ci_w(name, L".exe") || is_batch_script_w(name);
  int has_dot = wcschr(name, L'.') != NULL;
  if (has_known_ext) {
    cands[ncands++] = name;
  } else {
    if (has_dot) cands[ncands++] = name;
    for (size_t i = 0; i < 3; ++i) {
      size_t elen = wcslen(exts[i]);
      owned_cands[i] = malloc((nlen + elen + 1) * sizeof(wchar_t));
      if (!owned_cands[i]) {
        for (size_t j = 0; j < i; ++j) free(owned_cands[j]);
        return ERROR_NOT_ENOUGH_MEMORY;
      }
      wmemcpy(owned_cands[i], name, nlen);
      wmemcpy(owned_cands[i] + nlen, exts[i], elen + 1);
      cands[ncands++] = owned_cands[i];
    }
  }

  wchar_t *path_env = env_block ? find_path_in_env_block(env_block) : NULL;
  if (!path_env && !env_block) {
    DWORD perr = get_process_path_env(&path_env);
    if (perr) {
      for (size_t i = 0; i < 3; ++i) free(owned_cands[i]);
      return perr;
    }
  }

  DWORD last_err = ERROR_FILE_NOT_FOUND;
  if (path_env && path_env[0]) {
    const wchar_t *p = path_env;
    while (*p) {
      const wchar_t *semi = wcschr(p, L';');
      size_t raw_len = semi ? (size_t)(semi - p) : wcslen(p);
      /* Copy segment while stripping surrounding/embedded quotes from PATH entry. */
      wchar_t *seg = malloc((raw_len + 1) * sizeof(wchar_t));
      if (!seg) { last_err = ERROR_NOT_ENOUGH_MEMORY; break; }
      size_t slen = 0;
      for (size_t i = 0; i < raw_len; ++i) {
        if (p[i] != L'"') seg[slen++] = p[i];
      }
      seg[slen] = L'\0';
      if (slen > 0) {
        DWORD err = try_dir_with_candidates(seg, slen, cands, ncands, out);
        free(seg);
        if (!err) {
          free(path_env);
          for (size_t i = 0; i < 3; ++i) free(owned_cands[i]);
          return 0;
        }
        if (err == ERROR_ACCESS_DENIED) {
          free(path_env);
          for (size_t i = 0; i < 3; ++i) free(owned_cands[i]);
          return err;
        }
        last_err = err;
      } else {
        free(seg);
      }
      if (!semi) break;
      p = semi + 1;
    }
  } else {
    for (size_t i = 0; i < ncands; ++i) {
      DWORD err = search_path_ext(NULL, cands[i], NULL, out);
      if (!err) {
        free(path_env);
        for (size_t j = 0; j < 3; ++j) free(owned_cands[j]);
        return 0;
      }
      last_err = err;
      if (err != ERROR_FILE_NOT_FOUND && err != ERROR_PATH_NOT_FOUND) break;
    }
  }

  free(path_env);
  for (size_t i = 0; i < 3; ++i) free(owned_cands[i]);
  return last_err == ERROR_PATH_NOT_FOUND ? ERROR_FILE_NOT_FOUND : last_err;
}

enum stream_kind { stream_inherit = 0, stream_null = 1, stream_file = 2 };
struct redirect_w { enum stream_kind kind; wchar_t *path; };

static DWORD parse_spawn_command_w(Str command, struct redirect_w streams[3],
                                   wchar_t ***argv_out, size_t *count_out) {
  struct cursor c = {stag_str_data(command), stag_str_len(command)};
  DWORD err = 0;
  for (int i = 0; i < 3 && !err; ++i) {
    if (!c.left || *c.p > stream_file) { err = ERROR_INVALID_PARAMETER; break; }
    streams[i].kind = (enum stream_kind)*c.p++;
    --c.left;
    if (streams[i].kind == stream_file) {
      err = cursor_field_wide(&c, &streams[i].path, NULL);
    }
  }
  wchar_t **argv = NULL;
  size_t count = 0;
  if (!err) {
    argv = calloc(c.left / 4 + 1, sizeof *argv);
    if (!argv) err = ERROR_NOT_ENOUGH_MEMORY;
  }
  while (!err && c.left) {
    err = cursor_field_wide(&c, &argv[count++], NULL);
  }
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

static void free_spawn_command_w(struct redirect_w streams[3],
                                 wchar_t **argv, size_t count) {
  for (size_t i = 0; i < count; ++i) free(argv[i]);
  free(argv);
  for (int i = 0; i < 3; ++i) free(streams[i].path);
}

static int env_entry_cmp(const void *a, const void *b) {
  const wchar_t *sa = *(const wchar_t *const *)a;
  const wchar_t *sb = *(const wchar_t *const *)b;
  const wchar_t *ea = wcschr(sa[0] == L'=' ? sa + 1 : sa, L'=');
  const wchar_t *eb = wcschr(sb[0] == L'=' ? sb + 1 : sb, L'=');
  int la = ea ? (int)(ea - sa) : (int)wcslen(sa);
  int lb = eb ? (int)(eb - sb) : (int)wcslen(sb);
  int cmp = CompareStringOrdinal(sa, la, sb, lb, TRUE);
  if (cmp == CSTR_LESS_THAN) return -1;
  if (cmp == CSTR_GREATER_THAN) return 1;
  return 0;
}

static DWORD build_child_env_w(Str overrides, wchar_t **block_out) {
  *block_out = NULL;
  struct cursor c = {stag_str_data(overrides), stag_str_len(overrides)};
  if (!c.left) return 0;

  size_t ov_cap = 8, ov_count = 0;
  wchar_t **keys = malloc(ov_cap * sizeof *keys);
  wchar_t **vals = malloc(ov_cap * sizeof *vals);
  if (!keys || !vals) { free(keys); free(vals); return ERROR_NOT_ENOUGH_MEMORY; }

  DWORD err = 0;
  while (!err && c.left) {
    if (ov_count == ov_cap) {
      size_t next = ov_cap * 2;
      wchar_t **nk = realloc(keys, next * sizeof *nk);
      wchar_t **nv = realloc(vals, next * sizeof *nv);
      if (!nk || !nv) {
        if (nk) keys = nk;
        if (nv) vals = nv;
        err = ERROR_NOT_ENOUGH_MEMORY;
        break;
      }
      keys = nk; vals = nv; ov_cap = next;
    }
    wchar_t *k = NULL, *v = NULL;
    size_t klen = 0;
    err = cursor_field_wide(&c, &k, &klen);
    if (!err) {
      /* UINT32_MAX denotes deletion. Zero remains an empty value. */
      if (c.left >= 4 && !memcmp(c.p, "\xff\xff\xff\xff", 4)) {
        c.p += 4;
        c.left -= 4;
      } else err = cursor_field_wide(&c, &v, NULL);
    }
    if (!err && (klen == 0 || wcschr(k, L'='))) err = ERROR_INVALID_PARAMETER;
    if (err) { free(k); free(v); break; }
    keys[ov_count] = k;
    vals[ov_count] = v;
    ++ov_count;
  }

  wchar_t **entries = NULL;
  size_t count = 0, cap = 0;
  if (!err) {
    LPWCH base = GetEnvironmentStringsW();
    if (!base) {
      err = GetLastError();
    } else {
      for (const wchar_t *p = base; *p && !err; p += wcslen(p) + 1) {
        if (count == cap) {
          size_t next = cap ? cap * 2 : 64;
          wchar_t **grown = realloc(entries, next * sizeof *grown);
          if (!grown) { err = ERROR_NOT_ENOUGH_MEMORY; break; }
          entries = grown;
          cap = next;
        }
        size_t len = wcslen(p);
        wchar_t *copy = malloc((len + 1) * sizeof(wchar_t));
        if (!copy) { err = ERROR_NOT_ENOUGH_MEMORY; break; }
        wmemcpy(copy, p, len + 1);
        entries[count++] = copy;
      }
      FreeEnvironmentStringsW(base);
    }
  }

  for (size_t i = 0; !err && i < ov_count; ++i) {
    size_t klen = wcslen(keys[i]);
    wchar_t *entry = NULL;
    if (vals[i]) {
      size_t vlen = wcslen(vals[i]);
      entry = malloc((klen + 1 + vlen + 1) * sizeof(wchar_t));
      if (!entry) { err = ERROR_NOT_ENOUGH_MEMORY; break; }
      wmemcpy(entry, keys[i], klen);
      entry[klen] = L'=';
      wmemcpy(entry + klen + 1, vals[i], vlen + 1);
    }
    int replaced = entry == NULL;
    for (size_t j = 0; j < count; ) {
      const wchar_t *cur = entries[j];
      const wchar_t *eq = wcschr(cur[0] == L'=' ? cur + 1 : cur, L'=');
      if (eq && (size_t)(eq - cur) == klen &&
          CompareStringOrdinal(cur, (int)klen, keys[i], (int)klen, TRUE) == CSTR_EQUAL) {
        if (!replaced) {
          free(entries[j]);
          entries[j] = entry;
          replaced = 1;
          ++j;
        } else {
          free(entries[j]);
          entries[j] = entries[--count];
        }
      } else {
        ++j;
      }
    }
    if (!replaced) {
      if (count == cap) {
        size_t next = cap ? cap * 2 : 64;
        wchar_t **grown = realloc(entries, next * sizeof *grown);
        if (!grown) { free(entry); err = ERROR_NOT_ENOUGH_MEMORY; break; }
        entries = grown;
        cap = next;
      }
      entries[count++] = entry;
    }
  }

  if (!err && count > 0) {
    qsort(entries, count, sizeof *entries, env_entry_cmp);
  }

  if (!err) {
    size_t total = count ? 1 : 2; /* double NUL even when empty */
    for (size_t i = 0; i < count; ++i) total += wcslen(entries[i]) + 1;
    wchar_t *block = calloc(total, sizeof(wchar_t));
    if (!block) {
      err = ERROR_NOT_ENOUGH_MEMORY;
    } else {
      size_t pos = 0;
      for (size_t i = 0; i < count; ++i) {
        size_t len = wcslen(entries[i]) + 1;
        wmemcpy(block + pos, entries[i], len);
        pos += len;
      }
      block[pos] = L'\0';
      *block_out = block;
    }
  }

  for (size_t i = 0; i < count; ++i) free(entries[i]);
  free(entries);
  for (size_t i = 0; i < ov_count; ++i) { free(keys[i]); free(vals[i]); }
  free(keys);
  free(vals);
  return err;
}

static DWORD open_stdio_handle(const struct redirect_w *r, int stream,
                               HANDLE *out) {
  SECURITY_ATTRIBUTES sa;
  sa.nLength = sizeof sa;
  sa.lpSecurityDescriptor = NULL;
  sa.bInheritHandle = TRUE;

  if (r->kind == stream_inherit) {
    static const DWORD std_ids[3] = {
      STD_INPUT_HANDLE, STD_OUTPUT_HANDLE, STD_ERROR_HANDLE
    };
    HANDLE cur = GetStdHandle(std_ids[stream]);
    if (cur != NULL && cur != INVALID_HANDLE_VALUE) {
      HANDLE dup = INVALID_HANDLE_VALUE;
      if (DuplicateHandle(GetCurrentProcess(), cur, GetCurrentProcess(),
                          &dup, 0, TRUE, DUPLICATE_SAME_ACCESS)) {
        *out = dup;
        return 0;
      }
    }
    /* Fall back to NUL if parent has no valid std handle (e.g. closed/detached). */
    HANDLE nul = CreateFileW(L"NUL",
                             stream == 0 ? GENERIC_READ : GENERIC_WRITE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (nul == INVALID_HANDLE_VALUE) return GetLastError();
    *out = nul;
    return 0;
  }

  if (r->kind == stream_null) {
    HANDLE nul = CreateFileW(L"NUL",
                             stream == 0 ? GENERIC_READ : GENERIC_WRITE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (nul == INVALID_HANDLE_VALUE) return GetLastError();
    *out = nul;
    return 0;
  }

  /* stream_file */
  if (!r->path || !r->path[0]) return ERROR_PATH_NOT_FOUND;
  DWORD access = stream == 0 ? GENERIC_READ : GENERIC_WRITE;
  DWORD disp = stream == 0 ? OPEN_EXISTING : CREATE_ALWAYS;
  HANDLE h = CreateFileW(r->path, access,
                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                         &sa, disp, FILE_ATTRIBUTE_NORMAL, NULL);
  if (h == INVALID_HANDLE_VALUE) return GetLastError();
  *out = h;
  return 0;
}

static DWORD launch_process_w(wchar_t **argv, size_t argc,
                              const struct redirect_w streams[3],
                              wchar_t *env_block,
                              HANDLE *proc_out, HANDLE *job_out) {
  *proc_out = INVALID_HANDLE_VALUE;
  *job_out = INVALID_HANDLE_VALUE;
  if (argc == 0 || !argv[0] || !argv[0][0]) return ERROR_INVALID_PARAMETER;

  wchar_t *resolved = NULL;
  DWORD err = resolve_command_w(argv[0], env_block, &resolved);
  if (err) return err;

  struct wbuf cmdline = {0};
  wchar_t *app_name = NULL;
  if (is_batch_script_w(resolved)) {
    /* Invoke batch scripts via COMSPEC /d /c "<quoted cmdline>". */
    wchar_t *comspec = NULL;
    DWORD cs_need = GetEnvironmentVariableW(L"COMSPEC", NULL, 0);
    if (cs_need > 0) {
      comspec = malloc((size_t)cs_need * sizeof(wchar_t));
      if (!comspec) { free(resolved); return ERROR_NOT_ENOUGH_MEMORY; }
      DWORD cs_got = GetEnvironmentVariableW(L"COMSPEC", comspec, cs_need);
      if (cs_got == 0 || cs_got >= cs_need) {
        free(comspec);
        comspec = NULL;
      }
    }
    if (!comspec) {
      err = search_path_ext(NULL, L"cmd.exe", NULL, &comspec);
      if (err) { free(resolved); return err; }
    }
    app_name = comspec;
    struct wbuf inner = {0};
    err = append_cmd_batch_arg(&inner, resolved);
    for (size_t i = 1; !err && i < argc; ++i) {
      err = wbuf_push(&inner, L' ');
      if (!err) err = append_cmd_batch_arg(&inner, argv[i]);
    }
    if (!err) err = append_quoted_arg(&cmdline, app_name);
    if (!err) err = wbuf_append(&cmdline, L" /d /c \"", 8);
    if (!err && inner.data) err = wbuf_append(&cmdline, inner.data, inner.len);
    if (!err) err = wbuf_push(&cmdline, L'"');
    free(inner.data);
  } else {
    size_t rlen = wcslen(resolved);
    app_name = malloc((rlen + 1) * sizeof(wchar_t));
    if (!app_name) { free(resolved); return ERROR_NOT_ENOUGH_MEMORY; }
    wmemcpy(app_name, resolved, rlen + 1);
    err = append_quoted_arg(&cmdline, argv[0]);
    for (size_t i = 1; !err && i < argc; ++i) {
      err = wbuf_push(&cmdline, L' ');
      if (!err) err = append_quoted_arg(&cmdline, argv[i]);
    }
  }
  free(resolved);
  if (err) {
    free(app_name);
    free(cmdline.data);
    return err;
  }

  HANDLE handles[3] = {INVALID_HANDLE_VALUE, INVALID_HANDLE_VALUE, INVALID_HANDLE_VALUE};
  int owns[3] = {0, 0, 0};
  for (int i = 0; i < 3 && !err; ++i) {
    if (i == 2 && streams[1].kind == stream_file && streams[2].kind == stream_file &&
        wcscmp(streams[1].path, streams[2].path) == 0) {
      handles[2] = handles[1];
      owns[2] = 0;
    } else {
      err = open_stdio_handle(&streams[i], i, &handles[i]);
      if (!err) owns[i] = 1;
    }
  }

  /* Hoisted past DeleteProcThreadAttributeList so pointer remains valid. */
  HANDLE inherit_list[3];
  DWORD inherit_count = 0;
  LPPROC_THREAD_ATTRIBUTE_LIST attr_list = NULL;
  HANDLE job = INVALID_HANDLE_VALUE;
  PROCESS_INFORMATION pi;
  memset(&pi, 0, sizeof pi);

  if (!err) {
    for (int i = 0; i < 3; ++i) {
      int dup = 0;
      for (DWORD j = 0; j < inherit_count; ++j) {
        if (inherit_list[j] == handles[i]) { dup = 1; break; }
      }
      if (!dup) inherit_list[inherit_count++] = handles[i];
    }

    SIZE_T attr_size = 0;
    InitializeProcThreadAttributeList(NULL, 1, 0, &attr_size);
    attr_list = malloc(attr_size);
    if (!attr_list) {
      err = ERROR_NOT_ENOUGH_MEMORY;
    } else if (!InitializeProcThreadAttributeList(attr_list, 1, 0, &attr_size)) {
      err = GetLastError();
      free(attr_list);
      attr_list = NULL;
    } else if (!UpdateProcThreadAttribute(
                   attr_list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                   inherit_list, inherit_count * sizeof(HANDLE), NULL, NULL)) {
      err = GetLastError();
    }
  }

  if (!err) {
    job = CreateJobObjectW(NULL, NULL);
    if (!job) {
      err = GetLastError();
      job = INVALID_HANDLE_VALUE;
    } else {
      JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli;
      memset(&jeli, 0, sizeof jeli);
      jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
      if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation,
                                   &jeli, sizeof jeli)) {
        err = GetLastError();
      }
    }
  }

  if (!err) {
    STARTUPINFOEXW siex;
    memset(&siex, 0, sizeof siex);
    siex.StartupInfo.cb = sizeof siex;
    siex.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    siex.StartupInfo.hStdInput = handles[0];
    siex.StartupInfo.hStdOutput = handles[1];
    siex.StartupInfo.hStdError = handles[2];
    siex.lpAttributeList = attr_list;

    DWORD flags = EXTENDED_STARTUPINFO_PRESENT | CREATE_SUSPENDED;
    if (env_block) flags |= CREATE_UNICODE_ENVIRONMENT;

    if (!CreateProcessW(app_name, cmdline.data, NULL, NULL, TRUE, flags,
                        env_block, NULL, &siex.StartupInfo, &pi)) {
      err = GetLastError();
    } else {
      if (!AssignProcessToJobObject(job, pi.hProcess)) {
        err = GetLastError();
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 5000);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        pi.hThread = NULL;
        pi.hProcess = NULL;
      } else if (ResumeThread(pi.hThread) == (DWORD)-1) {
        err = GetLastError();
        TerminateJobObject(job, 1);
        WaitForSingleObject(pi.hProcess, 5000);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        pi.hThread = NULL;
        pi.hProcess = NULL;
      } else {
        CloseHandle(pi.hThread);
        pi.hThread = NULL;
      }
    }
  }

  if (attr_list) {
    DeleteProcThreadAttributeList(attr_list);
    free(attr_list);
  }
  for (int i = 0; i < 3; ++i) {
    if (owns[i]) close_handle(&handles[i]);
  }
  free(app_name);
  free(cmdline.data);

  if (err) {
    close_handle(&job);
    return err;
  }
  *proc_out = pi.hProcess;
  *job_out = job;
  return 0;
}

int64_t host_spawn(Str command, int64_t timeout_ms, int64_t *out) {
  if (timeout_ms < 0 || timeout_ms > INT32_MAX) return ERROR_INVALID_PARAMETER;
  struct redirect_w streams[3] = {0};
  wchar_t **argv = NULL;
  size_t count = 0;
  DWORD err = parse_spawn_command_w(command, streams, &argv, &count);
  HANDLE hproc = INVALID_HANDLE_VALUE, hjob = INVALID_HANDLE_VALUE;
  if (!err) err = launch_process_w(argv, count, streams, NULL, &hproc, &hjob);
  free_spawn_command_w(streams, argv, count);
  if (err) return (int64_t)err;

  DWORD wait_ms = timeout_ms == 0 ? INFINITE : (DWORD)timeout_ms;
  DWORD wr = WaitForSingleObject(hproc, wait_ms);
  if (wr == WAIT_OBJECT_0) {
    DWORD exit_code = 0;
    if (!GetExitCodeProcess(hproc, &exit_code)) err = GetLastError();
    else *out = (int64_t)(uint32_t)exit_code;
    CloseHandle(hproc);
    CloseHandle(hjob);
    return (int64_t)err;
  }
  if (wr == WAIT_TIMEOUT) {
    TerminateJobObject(hjob, 1);
    WaitForSingleObject(hproc, 5000);
    CloseHandle(hproc);
    CloseHandle(hjob);
    return deadline_expired;
  }
  err = GetLastError();
  TerminateJobObject(hjob, 1);
  WaitForSingleObject(hproc, 5000);
  CloseHandle(hproc);
  CloseHandle(hjob);
  return (int64_t)err;
}

/* ---- Async OS process pool ---- */

struct async_proc {
  int64_t id;
  HANDLE hProcess;
  HANDLE hJob;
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

static int64_t spawn_async_impl(Str command, const Str *env_bytes, int64_t *id_out) {
  struct redirect_w streams[3] = {0};
  wchar_t **argv = NULL;
  size_t count = 0;
  wchar_t *env_block = NULL;
  DWORD err = parse_spawn_command_w(command, streams, &argv, &count);
  if (!err && (count == 0 || !argv[0] || !argv[0][0])) err = ERROR_INVALID_PARAMETER;
  if (!err && env_bytes) err = build_child_env_w(*env_bytes, &env_block);
  if (!err && async_proc_count == async_proc_cap) {
    size_t cap = async_proc_cap ? async_proc_cap * 2 : 16;
    struct async_proc *grown = realloc(async_procs, cap * sizeof *grown);
    if (!grown) err = ERROR_NOT_ENOUGH_MEMORY;
    else { async_procs = grown; async_proc_cap = cap; }
  }
  HANDLE hproc = INVALID_HANDLE_VALUE, hjob = INVALID_HANDLE_VALUE;
  if (!err) err = launch_process_w(argv, count, streams, env_block, &hproc, &hjob);
  free(env_block);
  free_spawn_command_w(streams, argv, count);
  if (err) return (int64_t)err;

  int64_t id = next_async_proc_id++;
  async_procs[async_proc_count++] = (struct async_proc){
    .id = id, .hProcess = hproc, .hJob = hjob
  };
  *id_out = id;
  return 0;
}

int64_t host_spawn_async(Str command, int64_t *id_out) {
  return spawn_async_impl(command, NULL, id_out);
}

int64_t host_spawn_async_env(Str command, Str env_bytes, int64_t *id_out) {
  return spawn_async_impl(command, &env_bytes, id_out);
}

static DWORD parse_id_list(Str bytes, int64_t **ids_out, size_t *count_out) {
  size_t n = stag_str_len(bytes);
  if (n % 8 != 0) return ERROR_INVALID_PARAMETER;
  size_t count = n / 8;
  if (count == 0) {
    *ids_out = NULL;
    *count_out = 0;
    return 0;
  }
  int64_t *ids = malloc(count * sizeof *ids);
  if (!ids) return ERROR_NOT_ENOUGH_MEMORY;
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

static DWORD reap_async_proc(size_t idx, int64_t *out_id, int64_t *out_status) {
  DWORD exit_code = 0;
  DWORD err = GetExitCodeProcess(async_procs[idx].hProcess, &exit_code)
                  ? 0
                  : GetLastError();
  CloseHandle(async_procs[idx].hProcess);
  CloseHandle(async_procs[idx].hJob);
  int64_t id = async_procs[idx].id;
  remove_async_proc_at(idx);
  if (err) return err;
  *out_id = id;
  *out_status = (int64_t)(uint32_t)exit_code;
  return 0;
}

int64_t host_wait_any(Str ids_bytes, int64_t timeout_ms,
                      int64_t *out_id, int64_t *out_status) {
  int64_t *ids = NULL;
  size_t count = 0;
  DWORD err = parse_id_list(ids_bytes, &ids, &count);
  if (err) return (int64_t)err;
  if (count == 0) return missing;

  /* Deduplicate handles while validating all IDs exist. */
  HANDLE *handles = malloc(count * sizeof *handles);
  int64_t *uniq_ids = malloc(count * sizeof *uniq_ids);
  if (!handles || !uniq_ids) {
    free(handles); free(uniq_ids); free(ids);
    return ERROR_NOT_ENOUGH_MEMORY;
  }
  size_t ucount = 0;
  for (size_t i = 0; i < count; ++i) {
    size_t idx;
    if (!find_async_proc(ids[i], &idx)) {
      free(handles); free(uniq_ids); free(ids);
      return ERROR_INVALID_PARAMETER;
    }
    int seen = 0;
    for (size_t j = 0; j < ucount; ++j) {
      if (uniq_ids[j] == ids[i]) { seen = 1; break; }
    }
    if (!seen) {
      uniq_ids[ucount] = ids[i];
      handles[ucount] = async_procs[idx].hProcess;
      ++ucount;
    }
  }
  free(ids);

  int64_t deadline_ns = 0;
  if (timeout_ms > 0) {
    int64_t now = host_clock();
    if (now < 0) { free(handles); free(uniq_ids); return ERROR_GEN_FAILURE; }
    const int64_t max_ms = (INT64_MAX - now) / INT64_C(1000000);
    deadline_ns = timeout_ms > max_ms ? INT64_MAX : now + timeout_ms * INT64_C(1000000);
  }

  /* Fast path: <= 64 handles waits directly with zero polling. */
  if (ucount <= MAXIMUM_WAIT_OBJECTS) {
    DWORD wait_ms;
    if (timeout_ms < 0) wait_ms = INFINITE;
    else if (timeout_ms == 0) wait_ms = 0;
    else wait_ms = timeout_ms > (int64_t)(INFINITE - 1) ? (INFINITE - 1) : (DWORD)timeout_ms;

    DWORD wr = WaitForMultipleObjects((DWORD)ucount, handles, FALSE, wait_ms);
    if (wr == WAIT_TIMEOUT) {
      free(handles); free(uniq_ids);
      return missing;
    }
    if (wr >= WAIT_OBJECT_0 && wr < WAIT_OBJECT_0 + ucount) {
      int64_t ready_id = uniq_ids[wr - WAIT_OBJECT_0];
      size_t idx = 0;
      find_async_proc(ready_id, &idx);
      err = reap_async_proc(idx, out_id, out_status);
      free(handles); free(uniq_ids);
      return (int64_t)err;
    }
    err = GetLastError();
    free(handles); free(uniq_ids);
    return (int64_t)err;
  }

  /* > 64 handles: chunked non-blocking scan + short wait on first chunk. */
  DWORD slice_ms = 1;
  for (;;) {
    for (size_t off = 0; off < ucount; off += MAXIMUM_WAIT_OBJECTS) {
      size_t chunk = ucount - off;
      if (chunk > MAXIMUM_WAIT_OBJECTS) chunk = MAXIMUM_WAIT_OBJECTS;
      DWORD wr = WaitForMultipleObjects((DWORD)chunk, handles + off, FALSE, 0);
      if (wr >= WAIT_OBJECT_0 && wr < WAIT_OBJECT_0 + chunk) {
        int64_t ready_id = uniq_ids[off + (wr - WAIT_OBJECT_0)];
        size_t idx = 0;
        find_async_proc(ready_id, &idx);
        err = reap_async_proc(idx, out_id, out_status);
        free(handles); free(uniq_ids);
        return (int64_t)err;
      }
      if (wr != WAIT_TIMEOUT) {
        err = GetLastError();
        free(handles); free(uniq_ids);
        return (int64_t)err;
      }
    }
    if (timeout_ms == 0) {
      free(handles); free(uniq_ids);
      return missing;
    }
    DWORD wait_ms = slice_ms;
    if (timeout_ms > 0) {
      int64_t now = host_clock();
      if (now < 0) { free(handles); free(uniq_ids); return ERROR_GEN_FAILURE; }
      if (now >= deadline_ns) {
        free(handles); free(uniq_ids);
        return missing;
      }
      uint64_t rem = (uint64_t)(deadline_ns - now);
      uint64_t left_ms = rem / 1000000ULL + (rem % 1000000ULL ? 1ULL : 0ULL);
      if (left_ms < (uint64_t)wait_ms) wait_ms = (DWORD)left_ms;
    }
    DWORD wr = WaitForMultipleObjects(MAXIMUM_WAIT_OBJECTS, handles, FALSE, wait_ms);
    if (wr >= WAIT_OBJECT_0 && wr < WAIT_OBJECT_0 + MAXIMUM_WAIT_OBJECTS) {
      int64_t ready_id = uniq_ids[wr - WAIT_OBJECT_0];
      size_t idx = 0;
      find_async_proc(ready_id, &idx);
      err = reap_async_proc(idx, out_id, out_status);
      free(handles); free(uniq_ids);
      return (int64_t)err;
    }
    if (wr != WAIT_TIMEOUT) {
      err = GetLastError();
      free(handles); free(uniq_ids);
      return (int64_t)err;
    }
    if (slice_ms < 10) slice_ms = slice_ms * 2 > 10 ? 10 : slice_ms * 2;
  }
}

int64_t host_kill_process(int64_t id) {
  size_t idx;
  if (!find_async_proc(id, &idx)) return ERROR_INVALID_HANDLE;
  if (!TerminateJobObject(async_procs[idx].hJob, 1)) {
    DWORD err = GetLastError();
    if (err != ERROR_ACCESS_DENIED) return (int64_t)err;
  }
  return 0;
}

/* ---- Binary stdio ---- */

int64_t host_read_stdin(Str *out) {
  HANDLE h = GetStdHandle(STD_INPUT_HANDLE);
  if (h == NULL || h == INVALID_HANDLE_VALUE) {
    *out = stag_str_new((const uint8_t *)"", 0);
    return 0;
  }
  uint8_t buffer[16384];
  DWORD got = 0;
  if (!ReadFile(h, buffer, sizeof buffer, &got, NULL)) {
    DWORD err = GetLastError();
    if (err == ERROR_BROKEN_PIPE || err == ERROR_HANDLE_EOF) {
      *out = stag_str_new((const uint8_t *)"", 0);
      return 0;
    }
    return (int64_t)err;
  }
  *out = stag_str_new(buffer, (size_t)got);
  return 0;
}

static int64_t write_std_handle(DWORD std_id, Str data) {
  HANDLE h = GetStdHandle(std_id);
  if (h == NULL || h == INVALID_HANDLE_VALUE) return ERROR_INVALID_HANDLE;
  return (int64_t)write_all_handle(h, stag_str_data(data), stag_str_len(data));
}

int64_t host_write_stdout(Str data) {
  return write_std_handle(STD_OUTPUT_HANDLE, data);
}

int64_t host_stderr(Str data) {
  return write_std_handle(STD_ERROR_HANDLE, data);
}
