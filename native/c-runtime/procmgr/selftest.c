/* StarShell static-gate device self-test (experiment exp/static-svc-rewrite).
 *
 * Debug-only scaffolding: fork a detached child, run the staged guest bash on
 * /usr/local/bin/starcheck.sh, stream its stdout+stderr into hilog (and a log
 * file in filesDir) and report the exit status.  Guest commands therefore run
 * exactly like the interactive session (patched glibc + shim for dynamic
 * binaries, the rewritten svc stubs for static ones). */
#define _GNU_SOURCE
#include "procmgr.h"
#include "../elfloader/elfloader.h"
#include "../elfloader/qemu_host.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <linux/filter.h>
#include <linux/seccomp.h>
#include <stddef.h>
#include <sys/prctl.h>

extern int OH_LOG_Print(int log_type, int level, unsigned int domain,
                        const char *tag, const char *fmt, ...);

static void selftest_log(const char *fmt, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if ((size_t)n >= sizeof(buf)) buf[sizeof(buf) - 1] = '\0';
    OH_LOG_Print(0, 4, 0, "StarShellSelfTest", "%{public}s", buf);
}

/* Same statx->ENOSYS fallback filter installed for interactive sessions. */
static void selftest_install_seccomp(void) {
    struct sock_filter filter[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_statx, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | (ENOSYS & SECCOMP_RET_DATA)),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    struct sock_fprog prog = {.len = (unsigned short)(sizeof(filter) / sizeof(filter[0])),
                              .filter = filter};
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) return;
    (void)prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog);
}

/* Child: identical guest environment to a normal session, stdio on the pipe.
 * Runs in a post-fork child of a multi-threaded process: async-signal-safe
 * calls only (no setenv, malloc, stdio, or snprintf). */
static void selftest_child(const char *sysroot, const char *bash_host,
                           const char *script_guest, int wfd,
                           char *const envp[], int use_qemu) {
    (void)setsid();
    if (dup2(wfd, STDOUT_FILENO) < 0 || dup2(wfd, STDERR_FILENO) < 0) _exit(120);
    if (wfd > STDERR_FILENO) close(wfd);

    (void)chdir(sysroot);
    (void)signal(SIGPIPE, SIG_DFL);
    {
        sigset_t empty;
        sigemptyset(&empty);
        (void)sigprocmask(SIG_SETMASK, &empty, NULL);
    }
    if (!use_qemu) {
        syscall(SYS_prctl, 0x6a6974L, 0, 0, 0, 0);
    }
    selftest_install_seccomp();

    char *argv[] = {"/bin/bash", (char *)script_guest, NULL};
    if (use_qemu) {
        (void)starshell_qemu_global_dispatch("/bin/bash", 2, argv, envp);
        static const char qfail_msg[] = "[selftest] qemu global dispatch failed\n";
        (void)write(STDERR_FILENO, qfail_msg, sizeof(qfail_msg) - 1);
        _exit(126);
    }
    (void)starshell_elf_load_and_exec(bash_host, 2, argv, envp);
    static const char fail_msg[] = "[selftest] ELF loader failed\n";
    (void)write(STDERR_FILENO, fail_msg, sizeof(fail_msg) - 1);
    _exit(126);
}

int starshell_selftest_run(const char *files_dir, const char *sysroot) {
    if (!files_dir || !*files_dir || !sysroot || !*sysroot) return -EINVAL;
    char bash_host[PATH_MAX];
    char script_host[PATH_MAX];
    char go_host[PATH_MAX];
    char log_path[PATH_MAX];
    snprintf(bash_host, sizeof(bash_host), "%s/usr/bin/bash", sysroot);
    snprintf(script_host, sizeof(script_host), "%s/usr/local/bin/starcheck.sh", sysroot);
    snprintf(go_host, sizeof(go_host), "%s/usr/local/bin/staticgate-go", sysroot);
    snprintf(log_path, sizeof(log_path), "%s/static-selftest.log", files_dir);
    if (access(script_host, R_OK) != 0) {
        selftest_log("[selftest] script missing: %s", script_host);
        return -ENOENT;
    }
    (void)chmod(script_host, 0755);
    (void)chmod(go_host, 0755);

    /* Build guest envp in the parent before fork() to keep child async-signal-safe. */
    char env_sysroot[PATH_MAX + 32];
    char env_glibc[PATH_MAX + 32];
    char env_ld[PATH_MAX * 4 + 32];
    char env_preload[PATH_MAX + 48];
    snprintf(env_sysroot, sizeof(env_sysroot), "STARSHELL_SYSROOT=%s", sysroot);
    snprintf(env_glibc, sizeof(env_glibc), "STARSHELL_GLIBC_DIR=%s/glibc-ohos", files_dir);
    snprintf(env_ld, sizeof(env_ld),
             "LD_LIBRARY_PATH=%s/glibc-ohos:%s/lib:%s/lib64:%s/lib/aarch64-linux-gnu:%s/usr/lib:%s/usr/lib/aarch64-linux-gnu",
             files_dir, sysroot, sysroot, sysroot, sysroot, sysroot);
    snprintf(env_preload, sizeof(env_preload), "LD_PRELOAD=%s/glibc-ohos/libfs_shim_glibc.so", files_dir);

    char *const envp[] = {
        "PATH=/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin",
        "HOME=/root",
        "PWD=/root",
        "TMPDIR=/tmp",
        "SHELL=/bin/bash",
        "SSL_CERT_FILE=/etc/ssl/certs/ca-certificates.crt",
        "LANG=C.UTF-8",
        "GLIBC_TUNABLES=glibc.pthread.rseq=0",
        "TERM=xterm-256color",
        "COLUMNS=120",
        "LINES=30",
        "STARSHELL_FAKE_ROOT=1",
        "STARSHELL_FULL_SVC_REWRITE=1",
        "STARSHELL_STATIC_GATE_DBG=1",
        env_sysroot,
        NULL,
    };

    const char *qemu_env = getenv("STARSHELL_SELFTEST_QEMU");
    char qemu_flag_path[PATH_MAX];
    snprintf(qemu_flag_path, sizeof(qemu_flag_path), "%s/.selftest-qemu", files_dir);
    int use_qemu = ((qemu_env && qemu_env[0] == '1') || access(qemu_flag_path, F_OK) == 0) ? 1 : 0;

    char *const envp_qemu[] = {
        "PATH=/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin",
        "HOME=/root",
        "PWD=/root",
        "TMPDIR=/tmp",
        "SHELL=/bin/bash",
        "SSL_CERT_FILE=/etc/ssl/certs/ca-certificates.crt",
        "LANG=C.UTF-8",
        "GLIBC_TUNABLES=glibc.pthread.rseq=0",
        "TERM=xterm-256color",
        "COLUMNS=120",
        "LINES=30",
        "STARSHELL_FAKE_ROOT=1",
        "STARSHELL_FULL_SVC_REWRITE=1",
        "STARSHELL_STATIC_GATE_DBG=1",
        "STARSHELL_FAST_STATS=1",
        env_sysroot,
        NULL,
    };

    int pfd[2];
    if (pipe(pfd) != 0) return -errno;
    pid_t pid = fork();
    if (pid < 0) {
        int err = errno;
        close(pfd[0]);
        close(pfd[1]);
        return -err;
    }
    if (pid == 0) {
        close(pfd[0]);
        selftest_child(sysroot, bash_host, "/usr/local/bin/starcheck.sh", pfd[1],
                       use_qemu ? envp_qemu : envp, use_qemu);
    }
    close(pfd[1]);

    FILE *logf = fopen(log_path, "w");
    char buf[4096];
    for (;;) {
        ssize_t n = read(pfd[0], buf, sizeof(buf) - 1);
        if (n > 0) {
            buf[n] = '\0';
            selftest_log("%s", buf);
            if (logf) { fwrite(buf, 1, (size_t)n, logf); fflush(logf); }
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        break;
    }
    close(pfd[0]);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    int code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    selftest_log("[selftest] guest exited code=%d", code);
    if (logf) {
        fprintf(logf, "[selftest] guest exited code=%d\n", code);
        fclose(logf);
    }
    return code;
}
