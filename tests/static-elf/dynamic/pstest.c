/*
 * posix_spawn -> pure static ELF regression probe.
 *
 * glibc's posix_spawn keeps the SIGABRT rwlock read-locked across clone while
 * the child runs; a static child is dispatched to libqemu_aarch64.so from that
 * vfork child, so any libc signal()/sigaction() call there would try to take
 * the abort write lock and deadlock forever.  The emulator bridge resets
 * signals with the raw rt_sigaction syscall instead; this probe exercises it:
 *   - posix_spawn of the static /usr/sbin/ldconfig (-p)
 *   - posix_spawnp of the dynamic /bin/echo (control)
 *   - waitpid status of both children
 * It is built as a normal dynamically linked glibc AArch64 binary.
 */
#define _GNU_SOURCE
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

static int run_spawn(const char *what, int use_path, const char *file,
                     char *const argv[])
{
    pid_t pid = -1;
    int rc = use_path ? posix_spawnp(&pid, file, NULL, NULL, argv, environ)
                      : posix_spawn(&pid, file, NULL, NULL, argv, environ);
    printf("SPAWN_%s rc=%d pid=%d\n", what, rc, (int)pid);
    if (rc != 0) return rc;
    int status = 0;
    pid_t waited = waitpid(pid, &status, 0);
    if (waited < 0) { perror("waitpid"); return 2; }
    int exited = WIFEXITED(status);
    printf("SPAWN_%s wait=%d exited=%d code=%d sig=%d\n", what, (int)waited,
           exited, exited ? WEXITSTATUS(status) : -1,
           WIFSIGNALED(status) ? WTERMSIG(status) : 0);
    return exited && WEXITSTATUS(status) == 0 ? 0 : 3;
}

int main(void)
{
    int fail = 0;

    char *static_argv[] = { "/usr/sbin/ldconfig", "-p", NULL };
    fail |= run_spawn("STATIC", 0, "/usr/sbin/ldconfig", static_argv);

    char *dynamic_argv[] = { "/bin/echo", "spawn-dynamic-ok", NULL };
    fail |= run_spawn("DYNAMIC", 0, "/bin/echo", dynamic_argv);

    char *path_argv[] = { "/usr/sbin/ldconfig", "-p", NULL };
    fail |= run_spawn("STATIC_PATH", 1, "/usr/sbin/ldconfig", path_argv);

    if (fail) {
        printf("PSTEST_FAIL mask=%d\n", fail);
        return 1;
    }
    printf("PSTEST_OK\n");
    return 0;
}