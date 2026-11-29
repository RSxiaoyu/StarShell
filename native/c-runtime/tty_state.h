#ifndef STARSHELL_TTY_STATE_H
#define STARSHELL_TTY_STATE_H

#include <stdint.h>

/* Flags shared with the guest tty shim; bit values are stable side-channel ABI. */
#define STARSHELL_TTY_ICANON 0x1u
#define STARSHELL_TTY_ECHO   0x2u
#define STARSHELL_TTY_ISIG   0x4u
#define STARSHELL_TTY_ICRNL  0x8u

/* Linux/glibc termios c_cc defaults for the SoftPTY line discipline. */
#define STARSHELL_TTY_VERASE 0x7f
#define STARSHELL_TTY_VEOF   0x04
#define STARSHELL_TTY_VINTR  0x03
#define STARSHELL_TTY_VQUIT  0x1c
#define STARSHELL_TTY_VSUSP  0x1a
#define STARSHELL_TTY_VKILL  0x15

struct starshell_tty_state {
    uint32_t flags;
    uint8_t cc[6]; /* VERASE, VEOF, VINTR, VQUIT, VSUSP, VKILL */
    uint8_t reserved[2];
};

static inline void starshell_tty_defaults(struct starshell_tty_state *st) {
    st->flags = STARSHELL_TTY_ICANON | STARSHELL_TTY_ECHO | STARSHELL_TTY_ISIG | STARSHELL_TTY_ICRNL;
    st->cc[0] = STARSHELL_TTY_VERASE;
    st->cc[1] = STARSHELL_TTY_VEOF;
    st->cc[2] = STARSHELL_TTY_VINTR;
    st->cc[3] = STARSHELL_TTY_VQUIT;
    st->cc[4] = STARSHELL_TTY_VSUSP;
    st->cc[5] = STARSHELL_TTY_VKILL;
    st->reserved[0] = 0;
    st->reserved[1] = 0;
}

#endif /* STARSHELL_TTY_STATE_H */
