#define _GNU_SOURCE
#include "caps.h"

#include <errno.h>
#include <stdint.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001
#endif

/* HarmonyOS JIT toggle prctl option: ASCII 'jit' (0x6a6974L) */
#define STARSHELL_PRCTL_JIT 0x6a6974L

static int probe_jit_toggle(int on) {
    return prctl(STARSHELL_PRCTL_JIT, 0, on, 0, 0);
}

static bool probe_anon_mprotect(int prot, bool toggle, starshell_caps_t *caps) {
    void *r = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (r == MAP_FAILED) {
        caps->jit_errno = errno;
        return false;
    }
    if (toggle) {
        probe_jit_toggle(0);
    }
    int rc = mprotect(r, 4096, prot);
    int e = errno;
    if (toggle) {
        probe_jit_toggle(1);
    }
    munmap(r, 4096);
    if (rc != 0) {
        caps->jit_errno = e;
        return false;
    }
    caps->can_jit_rwx = true;
    caps->jit_errno = 0;
    return true;
}

starshell_caps_t starshell_probe_caps(void) {
    starshell_caps_t caps = {0};

    /* 1. Probe fork() via pipe (resilient to runtime SIGCHLD reapers) */
    int fpfd[2];
    if (pipe(fpfd) == 0) {
        pid_t pid = fork();
        if (pid == 0) {
            close(fpfd[0]);
            char b = 'f';
            (void)write(fpfd[1], &b, 1);
            close(fpfd[1]);
            _exit(0);
        } else if (pid > 0) {
            close(fpfd[1]);
            char b = 0;
            ssize_t n = read(fpfd[0], &b, 1);
            close(fpfd[0]);
            int status = 0;
            waitpid(pid, &status, 0);
            caps.can_fork = (n == 1 && b == 'f');
        } else {
            close(fpfd[0]);
            close(fpfd[1]);
        }
    }

    /* 2. Probe execve() in child */
    if (caps.can_fork) {
        int pipefd[2];
        if (pipe(pipefd) == 0) {
            pid_t epid = fork();
            if (epid == 0) {
                close(pipefd[0]);
                char *argv[] = {"sh", "-c", "exit 0", NULL};
                char *envp[] = {NULL};
                execve("/system/bin/sh", argv, envp);
                int err = errno;
                (void)write(pipefd[1], &err, sizeof(err));
                close(pipefd[1]);
                _exit(0);
            } else if (epid > 0) {
                close(pipefd[1]);
                int err = 0;
                ssize_t n = read(pipefd[0], &err, sizeof(err));
                close(pipefd[0]);
                int status = 0;
                waitpid(epid, &status, 0);
                if (n == (ssize_t)sizeof(err)) {
                    caps.can_exec = false;
                    caps.exec_errno = err;
                } else {
                    caps.can_exec = true;
                    caps.exec_errno = 0;
                }
            } else {
                close(pipefd[0]);
                close(pipefd[1]);
            }
        }
    }

    /* 3. Probe 5 executable memory paths (aligned with BetterSH caps.cpp) */
    void *mem = mmap(NULL, 4096, PROT_READ | PROT_WRITE | PROT_EXEC,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem != MAP_FAILED) {
        munmap(mem, 4096);
        caps.can_jit_rwx = true;
        return caps;
    }
    caps.jit_errno = errno;

    int mfd = (int)syscall(SYS_memfd_create, "starshell-jit", MFD_CLOEXEC);
    if (mfd >= 0) {
        if (ftruncate(mfd, 4096) == 0) {
            void *q = mmap(NULL, 4096, PROT_READ | PROT_EXEC, MAP_PRIVATE, mfd, 0);
            if (q != MAP_FAILED) {
                munmap(q, 4096);
                close(mfd);
                caps.can_jit_rwx = true;
                caps.jit_errno = 0;
                return caps;
            }
            caps.jit_errno = errno;
        }
        close(mfd);
    }

    if (probe_anon_mprotect(PROT_READ | PROT_WRITE | PROT_EXEC, false, &caps)) return caps;
    if (probe_anon_mprotect(PROT_READ | PROT_WRITE | PROT_EXEC, true, &caps)) return caps;
    if (probe_anon_mprotect(PROT_READ | PROT_EXEC, true, &caps)) return caps;

    return caps;
}
