#ifndef _WIN32
#define _GNU_SOURCE
#endif
#include "stag_vm.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
typedef HMODULE vm_dl_handle_t;
#else
#include <dlfcn.h>
typedef void *vm_dl_handle_t;
#endif
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
static wchar_t *utf8_to_wide(const char *s) {
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, NULL, 0);
    UINT cp = CP_UTF8;
    DWORD flags = MB_ERR_INVALID_CHARS;
    if (n <= 0) {
        cp = CP_ACP;
        flags = 0;
        n = MultiByteToWideChar(cp, flags, s, -1, NULL, 0);
    }
    if (n <= 0) return NULL;
    wchar_t *w = (wchar_t *)malloc((size_t)n * sizeof(wchar_t));
    if (!w) return NULL;
    if (MultiByteToWideChar(cp, flags, s, -1, w, n) <= 0) {
        free(w);
        return NULL;
    }
    return w;
}

static vm_dl_handle_t vm_dl_open(const char *path) {
    wchar_t *wpath = utf8_to_wide(path);
    if (!wpath) {
        fprintf(stderr, "stag-vm: LoadLibraryW(%s) failed: invalid path encoding\n", path);
        return NULL;
    }
    HMODULE h = LoadLibraryW(wpath);
    DWORD err = h ? 0 : GetLastError();
    free(wpath);
    if (!h) {
        wchar_t *wmsg = NULL;
        DWORD wlen = FormatMessageW(
            FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
            FORMAT_MESSAGE_IGNORE_INSERTS,
            NULL, err, 0, (LPWSTR)&wmsg, 0, NULL);
        if (wlen > 0 && wmsg) {
            while (wlen > 0 && (wmsg[wlen - 1] == L'\r' || wmsg[wlen - 1] == L'\n')) {
                wmsg[--wlen] = L'\0';
            }
            int u8len = WideCharToMultiByte(CP_UTF8, 0, wmsg, -1, NULL, 0, NULL, NULL);
            char *u8 = u8len > 0 ? (char *)malloc((size_t)u8len) : NULL;
            if (u8 && WideCharToMultiByte(CP_UTF8, 0, wmsg, -1, u8, u8len, NULL, NULL) > 0) {
                fprintf(stderr, "stag-vm: LoadLibraryW(%s) failed (%lu): %s\n",
                        path, (unsigned long)err, u8);
            } else {
                fprintf(stderr, "stag-vm: LoadLibraryW(%s) failed (error %lu)\n",
                        path, (unsigned long)err);
            }
            free(u8);
            LocalFree(wmsg);
        } else {
            fprintf(stderr, "stag-vm: LoadLibraryW(%s) failed (error %lu)\n",
                    path, (unsigned long)err);
        }
    }
    return h;
}

static void vm_dl_close(vm_dl_handle_t h) {
    if (h) FreeLibrary(h);
}
#else
static vm_dl_handle_t vm_dl_open(const char *path) {
    void *h = dlopen(path, RTLD_NOW | RTLD_GLOBAL);
    if (!h) {
        fprintf(stderr, "stag-vm: dlopen(%s) failed: %s\n", path, dlerror());
    }
    return h;
}

static void vm_dl_close(vm_dl_handle_t h) {
    if (h) dlclose(h);
}
#endif

static uint8_t *read_file_bytes(const char *path, size_t *len_out) {
#ifdef _WIN32
    wchar_t *wpath = utf8_to_wide(path);
    FILE *f = NULL;
    if (!wpath) {
        errno = EINVAL;
    } else {
        f = _wfopen(wpath, L"rb");
        free(wpath);
    }
#else
    FILE *f = fopen(path, "rb");
#endif
    if (!f) {
        fprintf(stderr, "stag-vm: failed to open %s: %s\n", path, strerror(errno));
        return NULL;
    }
#ifdef _WIN32
    if (_fseeki64(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    int64_t sz = _ftelli64(f);
#else
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    long sz = ftell(f);
#endif
    if (sz < 0) {
        fclose(f);
        return NULL;
    }
    rewind(f);
    uint8_t *buf = malloc((size_t)sz + 1u);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    size_t got = sz > 0 ? fread(buf, 1, (size_t)sz, f) : 0u;
    fclose(f);
    if (got != (size_t)sz) {
        free(buf);
        return NULL;
    }
    *len_out = got;
    return buf;
}

int main(int argc, char **argv) {
    vm_dl_handle_t dl_handles[16];
    int n_dl = 0;
    uint64_t fuel_val = 0;
    bool use_fuel = false;

    int i = 1;
    while (i < argc) {
        if (strcmp(argv[i], "--dlopen") == 0 && i + 1 < argc) {
            if (n_dl >= 16) {
                fprintf(stderr, "stag-vm: too many --dlopen libraries\n");
                for (int k = 0; k < n_dl; ++k) vm_dl_close(dl_handles[k]);
                return 2;
            }
            vm_dl_handle_t h = vm_dl_open(argv[i + 1]);
            if (!h) {
                for (int k = 0; k < n_dl; ++k) vm_dl_close(dl_handles[k]);
                return 2;
            }
            dl_handles[n_dl++] = h;
            i += 2;
        } else if (strcmp(argv[i], "--fuel") == 0 && i + 1 < argc) {
            char *end = NULL;
            errno = 0;
            unsigned long long v = strtoull(argv[i + 1], &end, 10);
            if (errno || !end || *end != '\0') {
                fprintf(stderr, "stag-vm: invalid --fuel value: %s\n", argv[i + 1]);
                for (int k = 0; k < n_dl; ++k) vm_dl_close(dl_handles[k]);
                return 2;
            }
            fuel_val = (uint64_t)v;
            use_fuel = true;
            i += 2;
        } else if (strcmp(argv[i], "--") == 0) {
            ++i;
            break;
        } else {
            break;
        }
    }

    if (i >= argc) {
        fprintf(stderr, "usage: %s [--dlopen LIB]... [--fuel N] MODULE.svm [ARGS...]\n", argv[0]);
        for (int k = 0; k < n_dl; ++k) vm_dl_close(dl_handles[k]);
        return 2;
    }

    const char *bc_path = argv[i];
    size_t bc_len = 0;
    uint8_t *bc = read_file_bytes(bc_path, &bc_len);
    if (!bc) {
        for (int k = 0; k < n_dl; ++k) vm_dl_close(dl_handles[k]);
        return 2;
    }

    stag_vm_module_t *mod = NULL;
    char *err = NULL;
    stag_vm_status_t st = stag_vm_load(bc, bc_len, &mod, &err);
    free(bc);
    if (st != STAG_VM_OK) {
        fprintf(stderr, "stag-vm: load error (%d): %s\n", (int)st, err ? err : "(null)");
        free(err);
        for (int k = 0; k < n_dl; ++k) vm_dl_close(dl_handles[k]);
        return 2;
    }

    stag_rt_t *rt = stag_rt_init();
    int prog_argc = argc - i;
    char **prog_argv = argv + i;
    stag_rt_set_args_utf8(rt, (int32_t)prog_argc, prog_argv);

    st = stag_vm_init(mod, rt);
    if (st != STAG_VM_OK) {
        fprintf(stderr, "stag-vm: init error (%d)\n", (int)st);
        stag_rt_destroy(rt);
        stag_vm_destroy(mod);
        for (int k = 0; k < n_dl; ++k) vm_dl_close(dl_handles[k]);
        return 2;
    }

    int32_t exit_code = 0;
    st = stag_vm_run_entry(mod, use_fuel ? &fuel_val : NULL, &exit_code);
    if (st == STAG_VM_OUT_OF_FUEL) {
        fprintf(stderr, "stag-vm: out of fuel\n");
        stag_rt_destroy(rt);
        stag_vm_destroy(mod);
        for (int k = 0; k < n_dl; ++k) vm_dl_close(dl_handles[k]);
        return 124;
    }
    if (st != STAG_VM_OK) {
        fprintf(stderr, "stag-vm: runtime error (%d)\n", (int)st);
        stag_rt_destroy(rt);
        stag_vm_destroy(mod);
        for (int k = 0; k < n_dl; ++k) vm_dl_close(dl_handles[k]);
        return 2;
    }

    stag_rt_destroy(rt);
    stag_vm_destroy(mod);
    for (int k = 0; k < n_dl; ++k) vm_dl_close(dl_handles[k]);
    return exit_code;
}
