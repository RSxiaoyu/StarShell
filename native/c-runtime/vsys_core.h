#ifndef STARSHELL_VSYS_CORE_H
#define STARSHELL_VSYS_CORE_H

/* Single Source of Truth for StarShell's user-space virtualization ABI:
 *   1. 36-byte Linux kernel termios ABI (`struct starshell_k_termios`, NCCS=19)
 *      and conversions to/from `struct termios` and `struct starshell_tty_state`.
 *   2. 4 KiB lock-free atomic SoftPTY shared control page (`struct starshell_pty_shm`).
 *
 * Freestanding-safe: requires only <stdint.h> and <stddef.h>. */

#include <stddef.h>
#include <stdint.h>
#include "tty_state.h"

#define STARSHELL_K_NCCS 19

/* Linux kernel ABI layout of struct termios (linux/termios.h, NCCS == 19): 36 bytes. */
struct starshell_k_termios {
    uint32_t c_iflag;
    uint32_t c_oflag;
    uint32_t c_cflag;
    uint32_t c_lflag;
    uint8_t  c_line;
    uint8_t  c_cc[STARSHELL_K_NCCS];
};

_Static_assert(sizeof(struct starshell_k_termios) == 36,
               "kernel termios ABI is 36 bytes");

/* Linux kernel ABI layout of struct termios2 (asm-generic/termbits.h): 44 bytes. */
struct starshell_k_termios2 {
    uint32_t c_iflag;
    uint32_t c_oflag;
    uint32_t c_cflag;
    uint32_t c_lflag;
    uint8_t  c_line;
    uint8_t  c_cc[STARSHELL_K_NCCS];
    uint32_t c_ispeed;
    uint32_t c_ospeed;
};

_Static_assert(sizeof(struct starshell_k_termios2) == 44,
               "kernel termios2 ABI is 44 bytes");

/* Kernel termios c_cc indices (asm-generic/termbits.h). */
#define VSYS_VINTR  0
#define VSYS_VQUIT  1
#define VSYS_VERASE 2
#define VSYS_VKILL  3
#define VSYS_VEOF   4
#define VSYS_VTIME  5
#define VSYS_VMIN   6
#define VSYS_VSUSP  10

/* Kernel termios flag bits (asm-generic/termbits.h). */
#define VSYS_ICRNL  0x00100u
#define VSYS_OPOST  0x00001u
#define VSYS_ONLCR  0x00004u
#define VSYS_B38400 0x0000fu
#define VSYS_CS8    0x00030u
#define VSYS_CREAD  0x00080u
#define VSYS_HUPCL  0x00400u
#define VSYS_ISIG   0x00001u
#define VSYS_ICANON 0x00002u
#define VSYS_ECHO   0x00008u
#define VSYS_ECHOE  0x00010u
#define VSYS_ECHOK  0x00020u
#define VSYS_ECHOCTL 0x00200u
#define VSYS_IEXTEN 0x08000u

static inline void vsys_zero(void *dst, size_t n) {
    unsigned char *p = (unsigned char *)dst;
    for (size_t i = 0; i < n; i++) p[i] = 0;
}

static inline void vsys_tty_state_to_k_termios(const struct starshell_tty_state *st,
                                               struct starshell_k_termios *k) {
    vsys_zero(k, sizeof(*k));
    if (st->flags & STARSHELL_TTY_ICRNL) k->c_iflag |= VSYS_ICRNL;
    k->c_oflag = VSYS_OPOST | VSYS_ONLCR;
    k->c_cflag = VSYS_B38400 | VSYS_CS8 | VSYS_CREAD | VSYS_HUPCL;
    k->c_lflag = VSYS_IEXTEN;
    if (st->flags & STARSHELL_TTY_ICANON) k->c_lflag |= VSYS_ICANON | VSYS_ECHOE | VSYS_ECHOK;
    if (st->flags & STARSHELL_TTY_ECHO)   k->c_lflag |= VSYS_ECHO | VSYS_ECHOCTL;
    if (st->flags & STARSHELL_TTY_ISIG)   k->c_lflag |= VSYS_ISIG;
    k->c_cc[VSYS_VINTR]  = st->cc[2];
    k->c_cc[VSYS_VQUIT]  = st->cc[3];
    k->c_cc[VSYS_VERASE] = st->cc[0];
    k->c_cc[VSYS_VKILL]  = st->cc[5];
    k->c_cc[VSYS_VEOF]   = st->cc[1];
    k->c_cc[VSYS_VMIN]   = 1;
    k->c_cc[VSYS_VTIME]  = 0;
    k->c_cc[VSYS_VSUSP]  = st->cc[4];
}

static inline void vsys_k_termios_to_tty_state(const struct starshell_k_termios *k,
                                               struct starshell_tty_state *st) {
    starshell_tty_defaults(st);
    st->flags = 0;
    if (k->c_lflag & VSYS_ICANON) st->flags |= STARSHELL_TTY_ICANON;
    if (k->c_lflag & VSYS_ECHO)   st->flags |= STARSHELL_TTY_ECHO;
    if (k->c_lflag & VSYS_ISIG)   st->flags |= STARSHELL_TTY_ISIG;
    if (k->c_iflag & VSYS_ICRNL)  st->flags |= STARSHELL_TTY_ICRNL;
    st->cc[0] = k->c_cc[VSYS_VERASE];
    st->cc[1] = k->c_cc[VSYS_VEOF];
    st->cc[2] = k->c_cc[VSYS_VINTR];
    st->cc[3] = k->c_cc[VSYS_VQUIT];
    st->cc[4] = k->c_cc[VSYS_VSUSP];
    st->cc[5] = k->c_cc[VSYS_VKILL];
}

#ifdef NCCS
_Static_assert(NCCS >= STARSHELL_K_NCCS,
               "libc termios must expose at least 19 kernel c_cc slots");

static inline void vsys_termios_to_k(const struct termios *g,
                                     struct starshell_k_termios *k) {
    vsys_zero(k, sizeof(*k));
    k->c_iflag = (uint32_t)g->c_iflag;
    k->c_oflag = (uint32_t)g->c_oflag;
    k->c_cflag = (uint32_t)g->c_cflag;
    k->c_lflag = (uint32_t)g->c_lflag;
    k->c_line  = (uint8_t)g->c_line;
    for (size_t i = 0; i < STARSHELL_K_NCCS; i++) {
        k->c_cc[i] = (uint8_t)g->c_cc[i];
    }
}

static inline void vsys_k_to_termios(const struct starshell_k_termios *k,
                                     struct termios *g) {
    vsys_zero(g, sizeof(*g));
    g->c_iflag = k->c_iflag;
    g->c_oflag = k->c_oflag;
    g->c_cflag = k->c_cflag;
    g->c_lflag = k->c_lflag;
    g->c_line  = (cc_t)k->c_line;
    for (size_t i = 0; i < STARSHELL_K_NCCS; i++) {
        g->c_cc[i] = (cc_t)k->c_cc[i];
    }
}
#endif /* NCCS */

/* ---- SoftPTY 2-fd shared control page (4 KiB) ---------------------------- */
#define STARSHELL_PTY_SHM_MAGIC   0x53505459u /* "SPTY" */
#define STARSHELL_PTY_SHM_VERSION 1u
#define STARSHELL_PTY_SHM_SIZE    4096u

struct starshell_pty_shm {
    uint32_t magic;
    uint32_t version;
    uint32_t tty_seq;     /* seqlock (odd = write in progress) for tty_flags + cc */
    uint32_t tty_flags;   /* STARSHELL_TTY_ICANON | ECHO | ISIG | ICRNL */
    uint8_t  cc[6];       /* VERASE, VEOF, VINTR, VQUIT, VSUSP, VKILL */
    uint8_t  _pad0[2];
    uint32_t dims;        /* packed ((uint32_t)rows << 16) | (uint32_t)cols */
    uint16_t xpixel;
    uint16_t ypixel;
    uint32_t veof_seq;    /* atomic counter incremented on VEOF */
    int32_t  fg_pgrp;     /* foreground process group */
};

_Static_assert(sizeof(struct starshell_pty_shm) <= STARSHELL_PTY_SHM_SIZE,
               "SoftPTY shm control block must fit within one 4 KiB page");

static inline int vsys_pty_shm_is_valid(const volatile struct starshell_pty_shm *shm) {
    return shm &&
           __atomic_load_n(&shm->magic, __ATOMIC_ACQUIRE) == STARSHELL_PTY_SHM_MAGIC &&
           __atomic_load_n(&shm->version, __ATOMIC_RELAXED) == STARSHELL_PTY_SHM_VERSION;
}

static inline void vsys_pty_shm_set_dims(volatile struct starshell_pty_shm *shm,
                                         uint16_t cols, uint16_t rows) {
    uint32_t packed = ((uint32_t)rows << 16) | (uint32_t)cols;
    __atomic_store_n(&shm->dims, packed, __ATOMIC_RELEASE);
}

static inline void vsys_pty_shm_get_dims(const volatile struct starshell_pty_shm *shm,
                                         uint16_t *cols_out, uint16_t *rows_out) {
    uint32_t packed = __atomic_load_n(&shm->dims, __ATOMIC_ACQUIRE);
    *cols_out = (uint16_t)(packed & 0xffffu);
    *rows_out = (uint16_t)(packed >> 16);
}

static inline void vsys_pty_shm_write_tty(volatile struct starshell_pty_shm *shm,
                                          uint32_t flags, const uint8_t cc[6]) {
    uint32_t seq = __atomic_load_n(&shm->tty_seq, __ATOMIC_RELAXED);
    if (seq & 1u) seq++;
    __atomic_store_n(&shm->tty_seq, seq + 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&shm->tty_flags, flags, __ATOMIC_RELAXED);
    for (size_t i = 0; i < 6; i++) {
        __atomic_store_n(&shm->cc[i], cc[i], __ATOMIC_RELAXED);
    }
    __atomic_store_n(&shm->tty_seq, seq + 2u, __ATOMIC_RELEASE);
}

static inline void vsys_pty_shm_read_tty(const volatile struct starshell_pty_shm *shm,
                                         struct starshell_tty_state *st) {
    for (int tries = 0; tries < 64; tries++) {
        uint32_t s1 = __atomic_load_n(&shm->tty_seq, __ATOMIC_ACQUIRE);
        if (s1 & 1u) continue;
        uint32_t flags = __atomic_load_n(&shm->tty_flags, __ATOMIC_RELAXED);
        uint8_t cc[6];
        for (size_t i = 0; i < 6; i++) {
            cc[i] = __atomic_load_n(&shm->cc[i], __ATOMIC_RELAXED);
        }
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        uint32_t s2 = __atomic_load_n(&shm->tty_seq, __ATOMIC_RELAXED);
        if (s1 == s2) {
            st->flags = flags;
            for (size_t i = 0; i < 6; i++) st->cc[i] = cc[i];
            return;
        }
    }
    st->flags = __atomic_load_n(&shm->tty_flags, __ATOMIC_RELAXED);
    for (size_t i = 0; i < 6; i++) {
        st->cc[i] = __atomic_load_n(&shm->cc[i], __ATOMIC_RELAXED);
    }
}

static inline void vsys_pty_shm_init(volatile struct starshell_pty_shm *shm,
                                     uint16_t cols, uint16_t rows) {
    struct starshell_tty_state def;
    starshell_tty_defaults(&def);
    shm->version   = STARSHELL_PTY_SHM_VERSION;
    shm->tty_seq   = 0;
    shm->tty_flags = def.flags;
    for (size_t i = 0; i < 6; i++) shm->cc[i] = def.cc[i];
    shm->_pad0[0]  = 0;
    shm->_pad0[1]  = 0;
    shm->dims      = ((uint32_t)rows << 16) | (uint32_t)cols;
    shm->xpixel    = 0;
    shm->ypixel    = 0;
    shm->veof_seq  = 0;
    shm->fg_pgrp   = 0;
    __atomic_store_n(&shm->magic, STARSHELL_PTY_SHM_MAGIC, __ATOMIC_RELEASE);
}

#endif /* STARSHELL_VSYS_CORE_H */
