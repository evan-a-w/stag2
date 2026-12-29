/* Explicit machine ABI trampoline for Tier-0 VM Extern_c_call.
 *
 * Signature on Unix (SysV AMD64 & AAPCS64):
 *   void stag_vm_abi_call(
 *       void *fn,
 *       const uint64_t *gprs,   // 8 slots: gprs[0..7]
 *       const uint64_t *fprs,   // 8 slots: fprs[0..7] (f32 in low 32 bits, f64 in 64 bits)
 *       uint64_t *ret_gpr,
 *       uint64_t *ret_fpr);
 *
 * Signature on Windows x64 (Win64 ABI):
 *   void stag_vm_abi_call(
 *       void *fn,
 *       const uint64_t *slots,  // 16 positional slots: slots[0..15]
 *       uint64_t *ret_gpr,
 *       uint64_t *ret_fpr);
 *
 * Supports up to 8 GPR and 8 FPR non-variadic arguments (up to 16 total) in
 * any interleaving on x86_64 (Win64 & SysV AMD64) and aarch64 (AAPCS64).
 */

#if defined(__APPLE__)
#define VM_SYM(name) _##name
#else
#define VM_SYM(name) name
#endif

.text
.globl VM_SYM(stag_vm_abi_call)
#if defined(__ELF__)
.type VM_SYM(stag_vm_abi_call), @function
#endif
.p2align 4
VM_SYM(stag_vm_abi_call):

#if defined(_WIN32) && defined(__x86_64__)
    .seh_proc VM_SYM(stag_vm_abi_call)
    /* Win64 x64 entry: %rsp is 8 mod 16.
       Args: %rcx=fn, %rdx=slots (16 positional uint64_t), %r8=ret_gpr, %r9=ret_fpr.
       Preserve Win64 callee-saved registers (%rbx, %rbp, %rdi, %rsi, %r12-%r15, %xmm6-%xmm15). */
    pushq %r12
    .seh_pushreg %r12
    pushq %r13
    .seh_pushreg %r13
    /* 8 (ret addr) + 16 (2 pushes) + 136 = 160 -> %rsp is 0 mod 16 before call.
       Stack layout:
         0(%rsp)  .. 31(%rsp):  32-byte mandatory Win64 shadow/home space
         32(%rsp) .. 127(%rsp): 12 positional stack argument slots (slots[4..15])
         128(%rsp).. 135(%rsp): 8-byte alignment padding */
    subq $136, %rsp
    .seh_stackalloc 136
    .seh_endprologue

    movq %rcx, %r11          /* fn */
    movq %rdx, %r10          /* slots */
    movq %r8,  %r12          /* ret_gpr (callee-saved) */
    movq %r9,  %r13          /* ret_fpr (callee-saved) */

    /* Copy positional stack arguments slots[4..15] above shadow space. */
    movq  32(%r10), %rax
    movq %rax,  32(%rsp)
    movq  40(%r10), %rax
    movq %rax,  40(%rsp)
    movq  48(%r10), %rax
    movq %rax,  48(%rsp)
    movq  56(%r10), %rax
    movq %rax,  56(%rsp)
    movq  64(%r10), %rax
    movq %rax,  64(%rsp)
    movq  72(%r10), %rax
    movq %rax,  72(%rsp)
    movq  80(%r10), %rax
    movq %rax,  80(%rsp)
    movq  88(%r10), %rax
    movq %rax,  88(%rsp)
    movq  96(%r10), %rax
    movq %rax,  96(%rsp)
    movq 104(%r10), %rax
    movq %rax, 104(%rsp)
    movq 112(%r10), %rax
    movq %rax, 112(%rsp)
    movq 120(%r10), %rax
    movq %rax, 120(%rsp)

    /* Load positional slots 0..3 into both GPR (%rcx/%rdx/%r8/%r9) and XMM (%xmm0..%xmm3). */
    movq  0(%r10), %rcx
    movq  0(%r10), %xmm0
    movq  8(%r10), %rdx
    movq  8(%r10), %xmm1
    movq 16(%r10), %r8
    movq 16(%r10), %xmm2
    movq 24(%r10), %r9
    movq 24(%r10), %xmm3

    call *%r11

    movq %rax, (%r12)        /* *ret_gpr = %rax */
    movq %xmm0, (%r13)       /* *ret_fpr = low 64 bits of %xmm0 */

    addq $136, %rsp
    popq %r13
    popq %r12
    ret
    .seh_endproc

#elif defined(__x86_64__)
    .cfi_startproc
    /* SysV AMD64 entry: %rsp is 8 mod 16.
       Args: %rdi=fn, %rsi=gprs, %rdx=fprs, %rcx=ret_gpr, %r8=ret_fpr. */
    pushq %rbp
    .cfi_def_cfa_offset 16
    .cfi_offset %rbp, -16
    movq %rsp, %rbp
    .cfi_def_cfa_register %rbp
    pushq %r12
    .cfi_offset %r12, -24
    pushq %r13
    .cfi_offset %r13, -32
    /* %rsp is now 0 mod 16. */

    movq %rdi, %r11          /* fn */
    movq %rsi, %r10          /* gprs */
    movq %rcx, %r12          /* ret_gpr (callee-saved) */
    movq %r8,  %r13          /* ret_fpr (callee-saved) */

    /* Load all 8 FPR slots into %xmm0..%xmm7. */
    movq  0(%rdx), %xmm0
    movq  8(%rdx), %xmm1
    movq 16(%rdx), %xmm2
    movq 24(%rdx), %xmm3
    movq 32(%rdx), %xmm4
    movq 40(%rdx), %xmm5
    movq 48(%rdx), %xmm6
    movq 56(%rdx), %xmm7

    /* Push 7th & 8th GPR slots onto the stack (16 bytes -> %rsp stays 0 mod 16). */
    pushq 56(%r10)           /* gprs[7] at 8(%rsp) */
    pushq 48(%r10)           /* gprs[6] at 0(%rsp) */

    /* Load 1st..6th GPR slots into SysV AMD64 integer argument registers. */
    movq  0(%r10), %rdi
    movq  8(%r10), %rsi
    movq 16(%r10), %rdx
    movq 24(%r10), %rcx
    movq 32(%r10), %r8
    movq 40(%r10), %r9

    xorl %eax, %eax          /* non-variadic call */
    call *%r11

    addq $16, %rsp
    movq %rax, (%r12)        /* *ret_gpr = %rax */
    movq %xmm0, (%r13)       /* *ret_fpr = low 64 bits of %xmm0 */

    popq %r13
    popq %r12
    popq %rbp
    .cfi_def_cfa %rsp, 8
    ret
    .cfi_endproc

#elif defined(__aarch64__)
    .cfi_startproc
    /* AAPCS64 entry: sp is 0 mod 16.
       Args: x0=fn, x1=gprs, x2=fprs, x3=ret_gpr, x4=ret_fpr. */
    stp x29, x30, [sp, #-32]!
    .cfi_def_cfa_offset 32
    .cfi_offset x29, -32
    .cfi_offset x30, -24
    mov x29, sp
    .cfi_def_cfa_register x29
    stp x19, x20, [sp, #16]
    .cfi_offset x19, -16
    .cfi_offset x20, -8

    mov x9,  x0              /* fn */
    mov x10, x1              /* gprs */
    mov x19, x3              /* ret_gpr (callee-saved) */
    mov x20, x4              /* ret_fpr (callee-saved) */

    /* Load all 8 FPR slots into d0..d7 (sN is the low 32 bits of dN). */
    ldp d0, d1, [x2, #0]
    ldp d2, d3, [x2, #16]
    ldp d4, d5, [x2, #32]
    ldp d6, d7, [x2, #48]

    /* Load all 8 GPR slots into x0..x7 (zero stack arguments on Linux & macOS). */
    ldp x0, x1, [x10, #0]
    ldp x2, x3, [x10, #16]
    ldp x4, x5, [x10, #32]
    ldp x6, x7, [x10, #48]

    blr x9

    str x0, [x19]            /* *ret_gpr = x0 */
    str d0, [x20]            /* *ret_fpr = d0 */

    ldp x19, x20, [sp, #16]
    ldp x29, x30, [sp], #32
    .cfi_def_cfa sp, 0
    .cfi_restore x29
    .cfi_restore x30
    .cfi_restore x19
    .cfi_restore x20
    ret
    .cfi_endproc

#else
#error "Unsupported architecture for stag_vm_abi_call (requires x86_64 or aarch64)"
#endif

#if defined(__ELF__)
.size VM_SYM(stag_vm_abi_call), . - VM_SYM(stag_vm_abi_call)
.section .note.GNU-stack,"",@progbits
#endif
