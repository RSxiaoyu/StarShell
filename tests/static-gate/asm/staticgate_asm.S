    // Minimal static (no libc) AArch64 probe for the in-process syscall gate.
    // Exercises: plain syscalls, register preservation (x19), clone(CLONE_VM)
    // child-stack return, gettid in the child, nanosleep, exit.
    .text
    .global _start
_start:
    mov     x8, #64
    mov     x0, #1
    adr     x1, msg_begin
    mov     x2, #3
    svc     #0
    // mmap(0, 128 KiB, RW, PRIVATE|ANON, -1, 0) for the child stack
    mov     x8, #222
    mov     x0, #0
    mov     x1, #131072
    mov     x2, #3
    mov     x3, #0x22
    mov     x4, #-1
    mov     x5, #0
    svc     #0
    cbz     x0, fail
    mov     x19, x0
    add     x1, x0, #131072
    // clone(CLONE_VM|FS|FILES|SIGHAND|THREAD, stack, 0, 0, 0)
    movz    x0, #0x10f
    lsl     x0, x0, #8
    mov     x2, #0
    mov     x3, #0
    mov     x4, #0
    mov     x8, #220
    svc     #0
    cbnz    x0, parent
child:
    mov     x8, #178
    svc     #0
    mov     x20, x0
    mov     x8, #64
    mov     x0, #1
    adr     x1, msg_child
    mov     x2, #2
    svc     #0
    mov     x8, #93
    mov     x0, #0
    svc     #0
parent:
    cbz     x19, fail
    adr     x0, ts
    mov     x1, #0
    mov     x8, #115
    svc     #0
    mov     x8, #64
    mov     x0, #1
    adr     x1, msg_parent
    mov     x2, #2
    svc     #0
    mov     x8, #93
    mov     x0, #0
    svc     #0
fail:
    mov     x8, #94
    mov     x0, #1
    svc     #0

    .section .rodata
msg_begin:
    .ascii "B\n"
msg_child:
    .ascii "C\n"
msg_parent:
    .ascii "P\n"
    .align 3
ts:
    .quad 0
    .quad 200000000
