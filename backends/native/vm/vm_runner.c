#define _GNU_SOURCE
#include "stag_vm.h"

#include <dlfcn.h>
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint8_t *read_file_bytes(const char *path, size_t *len_out) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "stag-vm: failed to open %s: %s\n", path, strerror(errno));
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    long sz = ftell(f);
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
    void *dl_handles[16];
    int n_dl = 0;
    uint64_t fuel_val = 0;
    bool use_fuel = false;

    int i = 1;
    while (i < argc) {
        if (strcmp(argv[i], "--dlopen") == 0 && i + 1 < argc) {
            if (n_dl >= 16) {
                fprintf(stderr, "stag-vm: too many --dlopen libraries\n");
                return 2;
            }
            void *h = dlopen(argv[i + 1], RTLD_NOW | RTLD_GLOBAL);
            if (!h) {
                fprintf(stderr, "stag-vm: dlopen(%s) failed: %s\n", argv[i + 1], dlerror());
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
        return 2;
    }

    const char *bc_path = argv[i];
    size_t bc_len = 0;
    uint8_t *bc = read_file_bytes(bc_path, &bc_len);
    if (!bc) return 2;

    stag_vm_module_t *mod = NULL;
    char *err = NULL;
    stag_vm_status_t st = stag_vm_load(bc, bc_len, &mod, &err);
    free(bc);
    if (st != STAG_VM_OK) {
        fprintf(stderr, "stag-vm: load error (%d): %s\n", (int)st, err ? err : "(null)");
        free(err);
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
        return 2;
    }

    int32_t exit_code = 0;
    st = stag_vm_run_entry(mod, use_fuel ? &fuel_val : NULL, &exit_code);
    if (st == STAG_VM_OUT_OF_FUEL) {
        fprintf(stderr, "stag-vm: out of fuel\n");
        stag_rt_destroy(rt);
        stag_vm_destroy(mod);
        for (int k = 0; k < n_dl; ++k) dlclose(dl_handles[k]);
        return 124;
    }
    if (st != STAG_VM_OK) {
        fprintf(stderr, "stag-vm: runtime error (%d)\n", (int)st);
        stag_rt_destroy(rt);
        stag_vm_destroy(mod);
        for (int k = 0; k < n_dl; ++k) dlclose(dl_handles[k]);
        return 2;
    }

    stag_rt_destroy(rt);
    stag_vm_destroy(mod);
    for (int k = 0; k < n_dl; ++k) dlclose(dl_handles[k]);
    return exit_code;
}
