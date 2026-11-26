#ifndef STARSHELL_CAPS_H
#define STARSHELL_CAPS_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool can_fork;
    bool can_exec;
    int exec_errno;
    bool can_jit_rwx;
    int jit_errno;
} starshell_caps_t;

/** Probes fork, execve(/system/bin/true), and prctl('jit') + RWX mmap capabilities. */
starshell_caps_t starshell_probe_caps(void);

#ifdef __cplusplus
}
#endif

#endif /* STARSHELL_CAPS_H */
