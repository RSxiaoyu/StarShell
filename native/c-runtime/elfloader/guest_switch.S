    .text
    .global starshell_guest_switch
    .type starshell_guest_switch, %function
    .align 4
starshell_guest_switch:
#if defined(__x86_64__)
    // SysV x86_64: rdi = guest entry, rsi = prepared initial stack pointer.
    // rdx is rtld_fini for the dynamic loader entry; clear it like the aarch64 path.
    mov     %rsi, %rsp
    xor     %ebp, %ebp
    xor     %edx, %edx
    jmp     *%rdi
#else
    // x0 = guest entry address, x1 = prepared initial stack pointer
    mov     sp, x1
    mov     x2, x0
    mov     x0, #0          // rtld_fini = NULL
    br      x2
#endif
    .size starshell_guest_switch, .-starshell_guest_switch

#if !defined(__x86_64__)
    /*
     * long starshell_call_musl(void *fn, long a0, long a1, long a2, long a3,
     *                          unsigned long musl_tp)
     *
     * Runs a musl-side function from guest-glibc code.  The guest glibc owns
     * TPIDR_EL0 at this point; musl code needs its own thread pointer for TLS
     * (errno, stack canary, pthread state), so switch it around the call and
     * restore the guest pointer before returning.  A real AAPCS function keeps
     * this out of the C compiler's register model: no inline-asm clobber
     * assumptions (a blr clobbers x0-x18/lr and the FP/SIMD caller-saved
     * registers) can hide a bug here.
     *
     * x0 = fn, x1..x4 = arguments, x5 = musl thread pointer.
     */
    .global starshell_call_musl
    .type starshell_call_musl, %function
    .align 4
starshell_call_musl:
    stp     x29, x30, [sp, #-32]!
    mov     x29, sp
    stp     x19, x20, [sp, #16]
    mrs     x19, tpidr_el0
    mov     x10, x0
    mov     x11, x5
    mov     x0, x1
    mov     x1, x2
    mov     x2, x3
    mov     x3, x4
    msr     tpidr_el0, x11
    blr     x10
    msr     tpidr_el0, x19
    ldp     x19, x20, [sp, #16]
    ldp     x29, x30, [sp], #32
    ret
    .size starshell_call_musl, .-starshell_call_musl
#endif
