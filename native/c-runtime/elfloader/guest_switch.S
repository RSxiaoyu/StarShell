    .text
    .global starshell_guest_switch
    .type starshell_guest_switch, %function
    .align 4
starshell_guest_switch:
    // x0 = guest entry address, x1 = prepared initial stack pointer
    mov     sp, x1
    mov     x2, x0
    mov     x0, #0          // rtld_fini = NULL
    br      x2
    .size starshell_guest_switch, .-starshell_guest_switch
