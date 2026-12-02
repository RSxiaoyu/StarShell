/* StarShell static-ELF syscall gate entry (experiment exp/static-svc-rewrite).
 *
 * Called from per-site stubs which replaced `svc #0` in a pure static ELF:
 *   x8  = syscall number        (guest, untouched)
 *   x0..x5 = syscall arguments  (guest, untouched)
 *   x17 = address of the stub's normal register-restore sequence
 *   sp  = G = guest sp - 64; [G]   = saved guest x16
 *                            [G+8] = saved guest x17
 *                            [G+16]= saved guest x18
 *                            [G+24]= saved guest x30
 *   ([sp-32, sp) is deliberately left untouched: Go's clone wrapper keeps its
 *    child arguments there and a raw syscall must not disturb them).
 *
 * The stub has already spilled x16/x17/x18/x30 (and nothing else) to the
 * guest stack, so this entry may freely use those four registers.  The C
 * half runs on a per-call stack taken from a bitmap pool (ARMv8.1 LSE
 * LDCLR/LDSET), never on the guest stack, and only uses general-purpose
 * registers so no NEON state is touched.
 *
 * The node is reclaimed only after every guest register is back in place, so
 * another thread can never reuse (and overwrite) the frame mid-restore. */

#define SG_GATE_BITMAP_WORDS 32        /* 2048 stacks / 64 bits */

#define GF_X0    0
#define GF_X2    16
#define GF_X4    32
#define GF_X6    48
#define GF_X8    64
#define GF_X10   80
#define GF_X12   96
#define GF_X14   112
#define GF_X19   128
#define GF_X21   144
#define GF_X23   160
#define GF_X25   176
#define GF_X27   192
#define GF_X29   208
#define GF_NZCV  216
#define GF_G     224
#define GF_RET   232
#define GF_NODE  240
#define GF_SIZE  256

#if defined(__aarch64__)

    .text
    .arch armv8.2-a
    .arch_extension lse
    .p2align 4
    .globl  starshell_static_gate_entry
    .hidden starshell_static_gate_entry
    .type   starshell_static_gate_entry, %function
starshell_static_gate_entry:
    /* Preserve the guest condition flags first: every cmp below clobbers them. */
    mrs     x16, nzcv
    /* Zero-stack-switch fast-path bypass whitelist: pure pass-through and
     * blocking syscalls that need no path/SoftPTY virtualisation execute a
     * raw svc #0 before touching the gate stack pool or [sp, #-48]. */
    cmp     x8, #139                   /* rt_sigreturn */
    b.eq    .Lgate_sigreturn
    cmp     x8, #98                    /* futex */
    b.eq    .Lgate_raw_bypass
    cmp     x8, #101                   /* nanosleep */
    b.eq    .Lgate_raw_bypass
    cmp     x8, #115                   /* clock_nanosleep */
    b.eq    .Lgate_raw_bypass
    cmp     x8, #22                    /* epoll_pwait */
    b.eq    .Lgate_raw_bypass
    cmp     x8, #135                   /* rt_sigprocmask */
    b.eq    .Lgate_raw_bypass
    cmp     x8, #124                   /* sched_yield */
    b.eq    .Lgate_raw_bypass
    cmp     x8, #113                   /* clock_gettime */
    b.eq    .Lgate_raw_bypass
    cmp     x8, #178                   /* gettid */
    b.eq    .Lgate_raw_bypass
    cmp     x8, #233                   /* madvise */
    b.eq    .Lgate_raw_bypass
    cmp     x8, #21                    /* epoll_ctl */
    b.eq    .Lgate_raw_bypass
    /* clone(220): the child comes back with sp = child stack and x0 = 0.  It
     * must not pop anything that belongs to the parent, so handle it before
     * touching any gate stack. */
    cmp     x8, #220
    b.eq    .Lgate_clone

    /* Carry ret + guest NZCV in the 16 bytes below the stub spill. */
    stp     x17, x16, [sp, #-16]!      /* G3 = G-16; [G3]=ret, [G3+8]=nzcv */

    /* ---- claim a gate stack: clear one bit of the free bitmap ---- */
    mov     x17, #0
.Lgate_pop_word:
    cmp     x17, #SG_GATE_BITMAP_WORDS
    b.hs    .Lgate_nostack
    adrp    x16, starshell_static_gate_bitmap
    add     x16, x16, :lo12:starshell_static_gate_bitmap
    add     x16, x16, x17, lsl #3
    ldr     x30, [x16]                 /* snapshot */
    cbz     x30, .Lgate_pop_next
    rbit    x30, x30
    clz     x30, x30                   /* lowest free bit */
    mov     x18, #1
    lsl     x18, x18, x30              /* mask (LDCLR Xs=operand) */
    ldclra  x18, x30, [x16]            /* clear mask (acquire), old word -> x30 */
    tst     x30, x18
    b.eq    .Lgate_pop_next            /* lost the race */
    rbit    x18, x18
    clz     x18, x18                   /* bit */
    lsl     x30, x17, #6
    orr     x30, x30, x18              /* stack index */
    adrp    x17, starshell_static_gate_pool_base
    add     x17, x17, :lo12:starshell_static_gate_pool_base
    ldr     x17, [x17]
    lsl     x30, x30, #17              /* 128 KiB stacks */
    add     x16, x17, x30              /* node base */
    mov     x18, sp                    /* G3 */
    movz    x17, #0xfef0
    movk    x17, #1, lsl #16           /* TOP - GF_SIZE = 0x1fef0 */
    add     sp, x16, x17
    str     x16, [sp, #GF_NODE]
    str     x18, [sp, #GF_G]
    ldr     x30, [x18]                 /* ret */
    str     x30, [sp, #GF_RET]
    ldr     x30, [x18, #8]             /* guest NZCV */
    str     x30, [sp, #GF_NZCV]
    stp     x0, x1, [sp, #GF_X0]
    stp     x2, x3, [sp, #GF_X2]
    stp     x4, x5, [sp, #GF_X4]
    stp     x6, x7, [sp, #GF_X6]
    stp     x8, x9, [sp, #GF_X8]
    stp     x10, x11, [sp, #GF_X10]
    stp     x12, x13, [sp, #GF_X12]
    stp     x14, x15, [sp, #GF_X14]
    stp     x19, x20, [sp, #GF_X19]
    stp     x21, x22, [sp, #GF_X21]
    stp     x23, x24, [sp, #GF_X23]
    stp     x25, x26, [sp, #GF_X25]
    stp     x27, x28, [sp, #GF_X27]
    str     x29, [sp, #GF_X29]
    mov     x19, sp                    /* callee-saved frame base */
    ldr     x0, [x19, #GF_X8]          /* nr */
    ldr     x1, [x19, #GF_X0]
    ldr     x2, [x19, #GF_X0 + 8]
    ldr     x3, [x19, #GF_X2]
    ldr     x4, [x19, #GF_X2 + 8]
    ldr     x5, [x19, #GF_X4]
    ldr     x6, [x19, #GF_X4 + 8]
    mov     x7, x19
    bl      starshell_static_gate_c
    str     x0, [x19, #GF_X0]

    /* Reload every guest register BEFORE the node is returned to the pool. */
    ldr     x16, [x19, #GF_NODE]
    ldr     x17, [x19, #GF_RET]
    ldp     x0, x1, [x19, #GF_X0]
    ldp     x2, x3, [x19, #GF_X2]
    ldp     x4, x5, [x19, #GF_X4]
    ldp     x6, x7, [x19, #GF_X6]
    ldp     x8, x9, [x19, #GF_X8]
    ldp     x10, x11, [x19, #GF_X10]
    ldp     x12, x13, [x19, #GF_X12]
    ldp     x14, x15, [x19, #GF_X14]
    mov     x18, x19
    ldp     x19, x20, [x18, #GF_X19]
    ldp     x21, x22, [x18, #GF_X21]
    ldp     x23, x24, [x18, #GF_X23]
    ldp     x25, x26, [x18, #GF_X25]
    ldp     x27, x28, [x18, #GF_X27]
    ldr     x29, [x18, #GF_X29]
    ldr     x30, [x18, #GF_NZCV]
    msr     nzcv, x30
    ldr     x30, [x18, #GF_G]
    add     sp, x30, #16               /* sp = G3 + 16 = G */

    /* ---- return the node: set its bitmap bit (x16=node, x17=ret) ---- */
    adrp    x18, starshell_static_gate_pool_base
    add     x18, x18, :lo12:starshell_static_gate_pool_base
    ldr     x18, [x18]
    sub     x30, x16, x18              /* byte offset */
    lsr     x30, x30, #17              /* stack index */
    lsr     x18, x30, #6               /* word index = stack_index / 64 */
    lsl     x18, x18, #3               /* word byte offset = word_index * 8 */
    adrp    x16, starshell_static_gate_bitmap
    add     x16, x16, :lo12:starshell_static_gate_bitmap
    add     x18, x16, x18              /* word address */
    and     x30, x30, #63              /* bit */
    mov     x16, #1
    lsl     x16, x16, x30              /* mask */
    ldsetl  x16, x30, [x18]            /* set mask (release), old word -> x30 */
    br      x17

.Lgate_pop_next:
    add     x17, x17, #1
    b       .Lgate_pop_word

.Lgate_nostack:
    /* Pool exhausted: fall back to the raw syscall rather than deadlock.
     * Semantics degrade to unvirtualised for this one call. */
    ldr     x16, [sp, #8]
    ldr     x17, [sp]
    msr     nzcv, x16
    add     sp, sp, #16
    svc     #0
    br      x17

.Lgate_sigreturn:
    msr     nzcv, x16
    ldp     x16, x17, [sp]
    ldp     x18, x30, [sp, #16]
    add     sp, sp, #64
    svc     #0
    ret

.Lgate_raw_bypass:
    msr     nzcv, x16
    svc     #0
    br      x17

.Lgate_clone:
    mov     x30, x16                   /* guest NZCV -> scratch x30 */
    mov     x16, sp                    /* G */
    tst     w0, #0x100                 /* CLONE_VM */
    cset    w18, ne
    b.eq    .Lgate_clone_do
    tst     x0, #0x10000               /* CLONE_THREAD */
    b.ne    .Lgate_clone_do            /* pthread_create: keep CLONE_VM */
    bic     x0, x0, #0x100               /* posix_spawn / vfork: strip CLONE_VM */
    bic     x0, x0, #0x4000              /* ... and CLONE_VFORK */
.Lgate_clone_do:
    msr     nzcv, x30
    svc     #0
    cbz     x0, .Lgate_clone_child
    mov     sp, x16
    br      x17
.Lgate_clone_child:
    mov     sp, x16
    cbnz    x18, .Lgate_clone_child_vm
    br      x17                        /* fork-style child: normal restore */
.Lgate_clone_child_vm:
    sub     x17, x17, #16              /* stub's CLONE_VM restore variant */
    br      x17
    .size   starshell_static_gate_entry, .-starshell_static_gate_entry

    .p2align 4
    .globl  starshell_call_on_stack
    .hidden starshell_call_on_stack
    .type   starshell_call_on_stack, %function
starshell_call_on_stack:
    mov     x9, sp
    stp     x29, x30, [x0, #-32]!
    str     x9, [x0, #16]
    mov     x29, x0
    mov     sp, x0
    mov     x8, x1
    mov     x0, x2
    mov     x1, x3
    mov     x2, x4
    mov     x3, x5
    blr     x8
    ldr     x9, [x29, #16]
    ldp     x29, x30, [x29]
    mov     sp, x9
    ret
    .size   starshell_call_on_stack, .-starshell_call_on_stack

#endif /* __aarch64__ */
