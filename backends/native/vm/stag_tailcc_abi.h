#ifndef STAG_TAILCC_ABI_H
#define STAG_TAILCC_ABI_H

#include "stag_vm_format.h"
#include <stdbool.h>
#include <stdint.h>

/* Single C source of truth mirroring Native_llvm.Frame.partition_for
   (backends/native_llvm/frame.stag):
   - Windows (_WIN32): strictly the first 3 user args (4 total with ptr %rt)
     pass in Win64 positional registers (RDX/XMM1..R9/XMM3) regardless of type;
     args 3..argc-1 overflow via rt->call_args / stag_rt_call_args.
   - Unix (Linux/macOS): up to 7 non-float user args (GPRs) and up to 8 float
     user args (FPRs) pass in registers, preserving relative order; remaining
     args overflow via rt->call_args / stag_rt_call_args. */
#ifdef _WIN32
#define STAG_TAILCC_MAX_WIN_REG_ARGS 3u
#define STAG_TAILCC_MAX_REG_ARGS     STAG_TAILCC_MAX_WIN_REG_ARGS
#else
#define STAG_TAILCC_MAX_REG_GPRS     7u
#define STAG_TAILCC_MAX_REG_FPRS     8u
#define STAG_TAILCC_MAX_REG_ARGS     (STAG_TAILCC_MAX_REG_GPRS + STAG_TAILCC_MAX_REG_FPRS)
#endif

static inline bool stag_tailcc_ty_is_float(uint8_t t) {
    return t == TY_F32 || t == TY_F64;
}

static inline bool stag_tailcc_take_reg(uint32_t param_idx,
                                        uint8_t ty,
                                        uint32_t *gpr_io,
                                        uint32_t *fpr_io) {
#ifdef _WIN32
    (void)ty;
    (void)gpr_io;
    (void)fpr_io;
    return param_idx < STAG_TAILCC_MAX_WIN_REG_ARGS;
#else
    (void)param_idx;
    if (stag_tailcc_ty_is_float(ty)) {
        if (*fpr_io < STAG_TAILCC_MAX_REG_FPRS) {
            (*fpr_io)++;
            return true;
        }
        return false;
    }
    if (*gpr_io < STAG_TAILCC_MAX_REG_GPRS) {
        (*gpr_io)++;
        return true;
    }
    return false;
#endif
}

static inline void stag_tailcc_partition_params(uint32_t argc,
                                                const uint8_t *param_tys,
                                                uint32_t *reg_indices,
                                                uint32_t *reg_count_out,
                                                uint32_t *ovf_indices,
                                                uint32_t *ovf_count_out) {
    uint32_t gpr = 0u, fpr = 0u, nreg = 0u, novf = 0u;
    for (uint32_t i = 0u; i < argc; ++i) {
        if (stag_tailcc_take_reg(i, param_tys[i], &gpr, &fpr)) {
            if (reg_indices) reg_indices[nreg] = i;
            nreg++;
        } else {
            if (ovf_indices) ovf_indices[novf] = i;
            novf++;
        }
    }
    if (reg_count_out) *reg_count_out = nreg;
    if (ovf_count_out) *ovf_count_out = novf;
}

#endif /* STAG_TAILCC_ABI_H */
