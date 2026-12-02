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
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <limits.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "../vsys_core.h"

_Static_assert(sizeof(struct starshell_k_termios) ==
                   sizeof(struct starshell_tty_termios),
               "qemu_host termios must match vsys_core kernel termios");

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

static int starshell_qemu_library_load(void);

/* ---- Soft-PTY ioctl emulation (QEMU global mode) --------------------------
 *
 * In global QEMU mode the guest talks to the socketpair-backed SoftPTY without
 * any guest-side tty shim, so termios/window-size ioctls must be answered by
 * the emulator.  The n_tty line discipline itself stays in procmgr, which reads
 * the same side-channel files before forwarding input. */
static volatile struct starshell_pty_shm *qemu_get_pty_shm(void)
{
    static volatile struct starshell_pty_shm *s_shm = NULL;
    static int s_inited = 0;
    if (__atomic_load_n(&s_inited, __ATOMIC_ACQUIRE)) return s_shm;
    const char *env = getenv("STARSHELL_PTY_SHM_FD");
    if (env && *env) {
        int fd = atoi(env);
        if (fd > 2) {
            void *p = mmap(NULL, STARSHELL_PTY_SHM_SIZE,
                           PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            if (p != MAP_FAILED) {
                volatile struct starshell_pty_shm *shm =
                    (volatile struct starshell_pty_shm *)p;
                if (shm->magic == STARSHELL_PTY_SHM_MAGIC &&
                    shm->version == STARSHELL_PTY_SHM_VERSION) {
                    s_shm = shm;
                } else {
                    munmap(p, STARSHELL_PTY_SHM_SIZE);
                }
            }
        }
    }
    __atomic_store_n(&s_inited, 1, __ATOMIC_RELEASE);
    return s_shm;
}

static void starshell_tty_state_load(struct starshell_tty_state *st)
{
    const char *path;
    int fd;

    starshell_tty_defaults(st);
    volatile struct starshell_pty_shm *shm = qemu_get_pty_shm();
    if (shm) {
        st->flags = __atomic_load_n(&shm->tty_flags, __ATOMIC_RELAXED);
        for (size_t i = 0; i < 6; i++) {
            st->cc[i] = __atomic_load_n(&shm->cc[i], __ATOMIC_RELAXED);
        }
        return;
    }
    path = getenv("STARSHELL_TTY_FILE");
    if (!path || !*path) return;
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    {
        struct starshell_tty_state disk;
        ssize_t n = read(fd, &disk, sizeof(disk));
        close(fd);
        if (n == (ssize_t)sizeof(disk)) *st = disk;
    }
}

static void starshell_tty_state_store(const struct starshell_tty_state *st)
{
    volatile struct starshell_pty_shm *shm = qemu_get_pty_shm();
    if (shm) {
        __atomic_store_n(&shm->tty_flags, st->flags, __ATOMIC_RELAXED);
        for (size_t i = 0; i < 6; i++) {
            __atomic_store_n(&shm->cc[i], st->cc[i], __ATOMIC_RELAXED);
        }
        return;
    }
    const char *path = getenv("STARSHELL_TTY_FILE");
    int fd;

    if (!path || !*path) return;
    fd = open(path, O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0) return;
    (void)write(fd, st, sizeof(*st));
    close(fd);
}

/* Linux kernel termios c_cc indices (the ABI struct uses kernel layout). */
#define SS_VINTR 0
#define SS_VQUIT 1
#define SS_VERASE 2
#define SS_VKILL 3
#define SS_VEOF 4
#define SS_VTIME 5
#define SS_VMIN 6
#define SS_VSUSP 10

/* The session's virtual TTY identity, published by procmgr as
   `<st_dev>:<st_ino>` of the SoftPTY socket, mirrors the gate-side vpty check:
   termios/winsize emulation applies only to that fd, everything else keeps the
   normal qemu ioctl path (which answers ENOTTY on the socket). */
static int starshell_tty_is_vpty(int fd)
{
    static int cached_state = -1;
    static unsigned long long cached_dev;
    static unsigned long long cached_ino;
    struct stat st;

    if (cached_state < 0) {
        const char *identity = getenv("STARSHELL_TTY_INODE");
        if (identity && *identity &&
            sscanf(identity, "%llu:%llu", &cached_dev, &cached_ino) == 2) {
            cached_state = 1;
        } else {
            cached_state = 0;
        }
    }
    if (cached_state == 0) return 0;
    if (fstat(fd, &st) != 0) return 0;
    return (unsigned long long)st.st_dev == cached_dev &&
           (unsigned long long)st.st_ino == cached_ino;
}

static int starshell_tty_ioctl(int fd, unsigned long request, void *arg)
{
    static int g_vpty_pgrp = 0;
    if (!starshell_tty_is_vpty(fd)) {
        return -ENOTTY;
    }
    switch (request) {
    case 0x5401: { /* TCGETS */
        if (!arg) return -EFAULT;
        struct starshell_tty_state st;
        starshell_tty_state_load(&st);
        vsys_tty_state_to_k_termios(&st, (struct starshell_k_termios *)arg);
        return 0;
    }
    case 0x5402: /* TCSETS */
    case 0x5403: /* TCSETSW */
    case 0x5404: /* TCSETSF */
    {
        if (!arg) return -EFAULT;
        struct starshell_tty_state st;
        vsys_k_termios_to_tty_state((const struct starshell_k_termios *)arg, &st);
        starshell_tty_state_store(&st);
        return 0;
    }
    case 0x5413: { /* TIOCGWINSZ */
        if (!arg) return -EFAULT;
        struct starshell_tty_winsize *ws = arg;
        volatile struct starshell_pty_shm *shm = qemu_get_pty_shm();
        memset(ws, 0, sizeof(*ws));
        if (shm) {
            ws->ws_col = __atomic_load_n(&shm->cols, __ATOMIC_RELAXED);
            ws->ws_row = __atomic_load_n(&shm->rows, __ATOMIC_RELAXED);
            return 0;
        }
        const char *path = getenv("STARSHELL_WINSIZE_FILE");
        int wfd;
        if (!path || !*path) return -1;
        wfd = open(path, O_RDONLY | O_CLOEXEC);
        if (wfd < 0) return -1;
        {
            unsigned short dims[2] = {0, 0};
            ssize_t n = read(wfd, dims, sizeof(dims));
            close(wfd);
            if (n != (ssize_t)sizeof(dims)) return -1;
            ws->ws_col = dims[0];
            ws->ws_row = dims[1];
        }
        return 0;
    }
    case 0x5414: { /* TIOCSWINSZ */
        if (!arg) return -EFAULT;
        const struct starshell_tty_winsize *ws = arg;
        volatile struct starshell_pty_shm *shm = qemu_get_pty_shm();
        if (shm) {
            __atomic_store_n(&shm->cols, ws->ws_col, __ATOMIC_RELAXED);
            __atomic_store_n(&shm->rows, ws->ws_row, __ATOMIC_RELAXED);
        }
        return 0;
    }
    case 0x540F: { /* TIOCGPGRP */
        if (!arg) return -EFAULT;
        int pgrp = __atomic_load_n(&g_vpty_pgrp, __ATOMIC_RELAXED);
        if (pgrp <= 0) {
            pgrp = (int)getpgrp();
            __atomic_store_n(&g_vpty_pgrp, pgrp, __ATOMIC_RELAXED);
        }
        *(int *)arg = pgrp;
        return 0;
    }
    case 0x5410: { /* TIOCSPGRP */
        if (!arg) return -EFAULT;
        int pgrp = *(const int *)arg;
        if (pgrp <= 0) return -EINVAL;
        __atomic_store_n(&g_vpty_pgrp, pgrp, __ATOMIC_RELAXED);
        return 0;
    }
    case 0x540E: /* TIOCSCTTY */
    case 0x5422: /* TIOCNOTTY */
    case 0x540B: /* TCFLSH */
        return 0;
    default:
        return -ENOTTY;
    }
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
    if (starshell_qemu_library_load() != 0) {
        return -ENOENT;
    }
    return g_qemu_entry(guest_path, argv, envp, &self->qemu_ops);
}

/* ---- Global QEMU mode (no JIT / no native loader) ----------------------- */

static starshell_qemu_host_ops g_global_ops;

int starshell_qemu_global_dispatch(const char *guest_path, int argc,
                                   char *const argv[], char *const envp[])
{
    (void)argc;
    if (starshell_qemu_library_load() != 0) {
        return -ENOENT;
    }
    g_global_ops.exec_native = NULL;
    g_global_ops.log = starshell_log_cb;
    g_global_ops.tty_ioctl = starshell_tty_ioctl;
    return g_qemu_entry(guest_path, argv, envp, &g_global_ops);
}

static int starshell_qemu_library_load(void)
{
    if (g_qemu_entry) {
        return 0;
    }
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
    return 0;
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

/* One startup capability value per process.  Replaces the former compile-time
   magic constant: the environment descriptor alone must not be enough to
   forge a host ops pointer. */
static uint64_t starshell_host_ops_new_cookie(void)
{
    uint64_t cookie = 0;

    if (syscall(SYS_getrandom, &cookie, sizeof(cookie), 0) ==
            (long)sizeof(cookie) && cookie != 0)
        return cookie;
    {
        struct timespec ts;
        uint64_t seed = 0;

        if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
            seed = (uint64_t)ts.tv_sec * 1000000007ULL ^ (uint64_t)ts.tv_nsec;
        seed ^= ((uint64_t)getpid() << 32) ^ (uint64_t)(uintptr_t)&cookie;
        seed += 0x9e3779b97f4a7c15ULL;
        seed = (seed ^ (seed >> 30)) * 0xbf58476d1ce4e5b9ULL;
        seed = (seed ^ (seed >> 27)) * 0x94d049bb133111ebULL;
        seed ^= seed >> 31;
        return seed ? seed : 1;
    }
}

static int g_host_ops_published;

void starshell_host_ops_publish(void)
{
    char value[64];
    uint64_t cookie;

    if (g_host_ops_published) return;
    cookie = starshell_host_ops_new_cookie();
    g_host_ops.magic = cookie;
    g_host_ops.musl_tp = starshell_read_tp();
    g_host_ops.run_static = starshell_host_run_static;
    g_host_ops.qemu_ops.exec_native = starshell_host_exec_native;
    g_host_ops.qemu_ops.log = starshell_log_cb;
    g_host_ops.qemu_ops.tty_ioctl = starshell_tty_ioctl;
    snprintf(value, sizeof(value), "%llx:%llx",
             (unsigned long long)(uintptr_t)&g_host_ops,
             (unsigned long long)cookie);
    setenv(STARSHELL_HOST_OPS_ENV, value, 1);
    g_host_ops_published = 1;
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

/* Startup snapshot: parse the musl-side descriptor once, validate the random
   cookie and drop the variable so no guest program can see the host pointer.
   The bridge must survive exec: starshell_rt_env_snapshot() captured the
   variable first and starshell_env_merge() re-adds it for the next image. */
static const starshell_host_ops *g_guest_host_ops;
static int g_guest_host_ops_ready;

const starshell_host_ops *starshell_host_ops_get(void)
{
    if (!g_guest_host_ops_ready) {
        const char *published = getenv(STARSHELL_HOST_OPS_ENV);

        if (published && *published) {
            char *end = NULL;
            unsigned long long ptr = strtoull(published, &end, 16);
            uint64_t cookie = 0;

            if (end && *end == ':')
                cookie = strtoull(end + 1, NULL, 16);
            if (ptr != 0 && cookie != 0) {
                const starshell_host_ops *ops =
                    (const starshell_host_ops *)(uintptr_t)ptr;
                if (ops->magic == cookie && ops->run_static)
                    g_guest_host_ops = ops;
            }
        }
        unsetenv(STARSHELL_HOST_OPS_ENV);
        g_guest_host_ops_ready = 1;
    }
    return g_guest_host_ops;
}

int starshell_qemu_guest_dispatch(const char *host_elf_path, int argc,
                                  char *const argv[], char *const envp[])
{
    const starshell_host_ops *ops = starshell_host_ops_get();
    char guest_path[PATH_MAX];

    (void)argc;
    if (!ops) {
        starshell_diag_write("[starshell] pure static ELF: host bridge "
                             "unavailable (STARSHELL_HOST_OPS not set)");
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