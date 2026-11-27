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
