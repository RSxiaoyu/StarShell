/*
 * StarShell pure-static ELF dispatch to libqemu_aarch64.so.
 *
 * Two personalities:
 *   - musl build (procmgr / libterm_native): owns the dlopen()able library and
 *     publishes starshell_host_ops through the environment.
 *   - guest glibc shim build (-DSTARSHELL_GLIBC_EXEC): cannot load the OHOS
 *     library itself, so it switches to the musl thread pointer and calls the
 *     published musl runtime.
 */
#define _GNU_SOURCE
#include "qemu_host.h"
#include "elfloader.h"
#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Runs inside a posix_spawn/vfork child, so it must stay lock-free: plain
   write(2) instead of stdio (a parent thread may hold the stdio lock). */
static void starshell_diag_write(const char *msg)
{
    size_t len;

    if (!msg) return;
    len = strlen(msg);
    if (len != 0) {
        ssize_t ignored = write(STDERR_FILENO, msg, len);
        (void)ignored;
    }
}

#ifndef STARSHELL_GLIBC_EXEC

/* ---------------- musl side: own the emulator library ---------------- */

static void *g_qemu_handle;
static starshell_qemu_main_fn g_qemu_entry;
static starshell_host_ops g_host_ops;

/* Several consecutive writes instead of printf() keeps the vfork child free of
   stdio/locale locks.  NULL parts terminate the list. */
static void starshell_diag_parts(const char *a, const char *b,
                                 const char *c, const char *d)
{
    const char *parts[4] = { a, b, c, d };

    for (int i = 0; i < 4; i++) {
        starshell_diag_write(parts[i]);
    }
}

static void starshell_log_cb(const char *msg)
{
    starshell_diag_parts("[starshell] ", msg, "\n", NULL);
}

static int starshell_host_exec_native(const char *guest_path,
                                      char *const argv[],
                                      char *const envp[])
{
    int argc = 0;
    while (argv && argv[argc]) argc++;
    return starshell_elf_load_and_exec(guest_path, argc, argv, envp);
}

static int starshell_host_run_static(const starshell_host_ops *self,
                                     const char *guest_path,
                                     char *const argv[],
                                     char *const envp[])
{
    /*
     * libqemu_aarch64.so initializes process-global emulator state on entry
     * (TCG buffers, CPU list, module registry).  A process that already ran the
     * emulator and then handed a dynamic image back to the native loader cannot
     * safely enter it a second time; fail cleanly instead of corrupting state.
     */
    static int already_invoked;

    if (already_invoked) {
        starshell_diag_parts("[starshell] static ELF ", guest_path,
                             ": emulator re-entry after a native exec handoff "
                             "is not supported\n", NULL);
        return -ENOSYS;
    }
    already_invoked = 1;
    if (!g_qemu_handle) {
        g_qemu_handle = dlopen(STARSHELL_QEMU_LIB, RTLD_NOW | RTLD_LOCAL);
        if (!g_qemu_handle) {
            starshell_diag_parts("[starshell] ", STARSHELL_QEMU_LIB,
                                 " unavailable: ", dlerror());
            starshell_diag_write("\n");
            return -ENOENT;
        }
        dlerror();
        g_qemu_entry = (starshell_qemu_main_fn)dlsym(g_qemu_handle,
                                                     STARSHELL_QEMU_ENTRY);
        if (!g_qemu_entry) {
            starshell_diag_parts("[starshell] ", STARSHELL_QEMU_LIB,
                                 " lacks ", STARSHELL_QEMU_ENTRY);
            starshell_diag_parts(": ", dlerror(), "\n", NULL);
            dlclose(g_qemu_handle);
            g_qemu_handle = NULL;
            return -ENOENT;
        }
    }
    return g_qemu_entry(guest_path, argv, envp, &self->qemu_ops);
}

static unsigned long starshell_read_tp(void)
{
#if defined(__aarch64__)
    unsigned long tp;
    __asm__ volatile("mrs %0, tpidr_el0" : "=r"(tp));
    return tp;
#else
    return 0;
#endif
}

int starshell_qemu_host_dispatch(const char *guest_path, int argc,
                               char *const argv[], char *const envp[]);

void starshell_host_ops_publish(void)
{
    char value[64];

    if (g_host_ops.magic == STARSHELL_HOST_OPS_MAGIC) return;
    g_host_ops.magic = STARSHELL_HOST_OPS_MAGIC;
    g_host_ops.musl_tp = starshell_read_tp();
    g_host_ops.run_static = starshell_host_run_static;
    g_host_ops.qemu_ops.exec_native = starshell_host_exec_native;
    g_host_ops.qemu_ops.log = starshell_log_cb;
    snprintf(value, sizeof(value), "%p", (void *)&g_host_ops);
    setenv(STARSHELL_HOST_OPS_ENV, value, 1);
}

int starshell_qemu_host_dispatch(const char *guest_path, int argc,
                                 char *const argv[], char *const envp[])
{
    (void)argc;
    starshell_host_ops_publish();
    return g_host_ops.run_static(&g_host_ops, guest_path, argv, envp);
}

#else /* STARSHELL_GLIBC_EXEC */

/* ---------------- guest glibc side: cross-namespace bridge ---------------- */

#if defined(__aarch64__)
/* guest_switch.S: calls fn(a0..a3) with TPIDR_EL0 switched to @musl_tp (and
   restored afterwards).  Implemented in assembly so the compiler's register
   model never has to reason about a manual blr inside inline asm. */
long starshell_call_musl(void *fn, long a0, long a1, long a2, long a3,
                         unsigned long musl_tp);
#endif

/* Strip the sysroot prefix to obtain the guest-visible program path. */
static void starshell_guest_program_path(const char *host_path, char *out,
                                         size_t cap)
{
    const char *root = getenv("STARSHELL_SYSROOT");
    size_t rlen = root ? strlen(root) : 0;

    if (root && root[0] == '/' && rlen > 1 &&
        strncmp(host_path, root, rlen) == 0 && host_path[rlen] == '/') {
        snprintf(out, cap, "%s", host_path + rlen);
    } else {
        snprintf(out, cap, "%s", host_path);
    }
}

int starshell_qemu_guest_dispatch(const char *host_elf_path, int argc,
                                  char *const argv[], char *const envp[])
{
    const char *published = getenv(STARSHELL_HOST_OPS_ENV);
    const starshell_host_ops *ops;
    char guest_path[PATH_MAX];

    (void)argc;
    if (!published || !*published) {
        starshell_diag_write("[starshell] pure static ELF: host bridge "
                             "unavailable (STARSHELL_HOST_OPS not set)");
        return -ENOENT;
    }
    ops = (const starshell_host_ops *)(uintptr_t)strtoull(published, NULL, 0);
    if (!ops || ops->magic != STARSHELL_HOST_OPS_MAGIC || !ops->run_static) {
        starshell_diag_write("[starshell] pure static ELF: host bridge "
                             "descriptor invalid");
        return -ENOENT;
    }
#if !defined(__aarch64__)
    starshell_diag_write("[starshell] pure static ELF: emulator bridge is "
                         "arm64-only");
    return -ENOSYS;
#else
    starshell_guest_program_path(host_elf_path, guest_path, sizeof(guest_path));
    starshell_reset_signal_state_for_exec();
    return (int)starshell_call_musl((void *)ops->run_static,
                                    (long)ops, (long)guest_path,
                                    (long)argv, (long)envp, ops->musl_tp);
#endif
}

#endif /* STARSHELL_GLIBC_EXEC */
