#define _GNU_SOURCE
#include "procmgr.h"

#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <linux/types.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sys/syscall.h>
#include <stddef.h>
#include <sys/prctl.h>

#include "../elfloader/elfloader.h"
#include "../elfloader/qemu_host.h"
#include "../vsys_core.h"
#include "caps.h"

#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>

extern char **environ;

static void launcher_ensure_started(void);

static char g_files_dir[PATH_MAX] = {0};
static char g_sysroot_dir[PATH_MAX] = {0};

void starshell_set_files_dir(const char *files_dir) {
    if (!files_dir || !*files_dir) {
        return;
    }
    snprintf(g_files_dir, sizeof(g_files_dir), "%s", files_dir);
    snprintf(g_sysroot_dir, sizeof(g_sysroot_dir), "%s/sysroot", files_dir);
    launcher_ensure_started();
}

static const char *starshell_files_dir(void) {
    if (g_files_dir[0]) {
        return g_files_dir;
    }
    const char *env = getenv("STARSHELL_FILES_DIR");
    if (env && *env) {
        starshell_set_files_dir(env);
        return g_files_dir;
    }
    dprintf(STDERR_FILENO, "[procmgr] error: filesDir not injected by ArkTS\r\n");
    return NULL;
}

static const char *starshell_sysroot_dir(void) {
    if (g_sysroot_dir[0]) {
        return g_sysroot_dir;
    }
    const char *env = getenv("STARSHELL_SYSROOT");
    if (env && *env) {
        snprintf(g_sysroot_dir, sizeof(g_sysroot_dir), "%s", env);
        return g_sysroot_dir;
    }
    if (starshell_files_dir()) {
        return g_sysroot_dir;
    }
    return NULL;
}

typedef int (*starshell_entry_fn)(int argc, char **argv);

struct starshell_session {
    int master_fd;
    int event_fd;
    pid_t child_pid;
    uint16_t cols;
    uint16_t rows;
    char winsize_file[PATH_MAX];
    char tty_file[PATH_MAX];
    volatile uint16_t *ws_shm;
    volatile struct starshell_tty_state *tty_shm;
    volatile struct starshell_pty_shm *pty_shm;
    int shm_fd;
    int exit_fd;
    /* Host-side n_tty state. */
    uint8_t echo_buf[4096];
    size_t echo_len;
    uint8_t line_buf[4096];
    size_t line_len;
    uint8_t out_buf[8192];
    size_t out_len;
};


/* Guest runtimes (libuv in Node, JVM, ...) issue statx as a raw syscall, which
   bypasses the path-mapping shim. Return ENOSYS so they fall back to stat(),
   which the shim does translate.  Runs in the forked child: prctl only, no
   getenv/stdio (the debug flag is decided in the parent). */
static void install_guest_seccomp(int debug) {
    struct sock_filter filter[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_statx, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | (ENOSYS & SECCOMP_RET_DATA)),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    struct sock_fprog prog = {.len = (unsigned short)(sizeof(filter) / sizeof(filter[0])),
                              .filter = filter};
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) return;
    if (prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog) != 0 && debug) {
        static const char msg[] = "[procmgr] seccomp install failed\r\n";
        (void)write(STDERR_FILENO, msg, sizeof(msg) - 1);
    }
}

#define CHILD_ENV_MAX_OVERRIDES 48

/* Parent-only bounded formatting: returns -1 instead of truncating, so a
   path that cannot fit aborts the spawn rather than producing a broken env. */
static int build_text(char *out, size_t cap, const char *fmt, ...) {
    va_list ap;
    int n;
    va_start(ap, fmt);
    n = vsnprintf(out, cap, fmt, ap);
    va_end(ap);
    return (n > 0 && (size_t)n < cap) ? 0 : -1;
}

/* Does one environ entry use the same key as an "KEY=VALUE" override? */
static int env_entry_overridden(const char *entry, const char *const *overrides, int count) {
    for (int i = 0; i < count; i++) {
        const char *kv = overrides[i];
        size_t key_len = 0;
        while (kv[key_len] && kv[key_len] != '=') key_len++;
        if (strncmp(entry, kv, key_len) == 0 && entry[key_len] == '=') return 1;
    }
    return 0;
}

/* Everything the forked child needs, computed in the parent.  After fork()
   only async-signal-safe calls are allowed: another parent thread may hold the
   malloc/stdio/locale locks, so the child must not setenv(), format strings,
   allocate or use stdio. */
struct starshell_child_launch {
    int master_fd;
    int close_a;
    int close_b;
    int close_c;
    int global_mode;
    int seccomp_debug;
    int jit;
    int argc;
    char *const *argv;
    char **envp;
    const char *elf_path;
    const char *guest_path;
    const char *root_dir;
};

static void session_child_exec(const struct starshell_child_launch *launch) {
    char *default_argv[2];

    setsid();
    if (dup2(launch->master_fd, STDIN_FILENO) < 0 ||
        dup2(launch->master_fd, STDOUT_FILENO) < 0 ||
        dup2(launch->master_fd, STDERR_FILENO) < 0) {
        _exit(120);
    }
    if (launch->master_fd > STDERR_FILENO) close(launch->master_fd);
    if (launch->close_a >= 0) close(launch->close_a);
    if (launch->close_b >= 0) close(launch->close_b);
    if (launch->close_c >= 0) close(launch->close_c);

    /* The Guest home is /root; chdir() needs its host-side location, which
       stays internal to this process. */
    if (chdir(launch->root_dir) != 0) {
        (void)chdir("/");
    }
    /* The native path requests the sandbox JIT toggle once for the whole guest
       process tree so V8 and other JIT runtimes never race on mprotect(PROT_EXEC).
       Global QEMU (TCI) mode runs guest code in the interpreter and needs no
       executable mappings of its own. */
    if (launch->jit) syscall(SYS_prctl, 0x6a6974L, 0, 0, 0, 0);
    install_guest_seccomp(launch->seccomp_debug);

    /* elfloader and the host-side emulator helpers read the environment with
       getenv(); install the parent-built environment by plain pointer swap
       instead of setenv(). */
    environ = launch->envp;

    default_argv[0] = (char *)launch->elf_path;
    default_argv[1] = NULL;
    if (launch->global_mode) {
        (void)starshell_qemu_global_dispatch(
            launch->guest_path, launch->argc,
            launch->argc > 0 ? launch->argv : (char *const *)default_argv,
            launch->envp);
        {
            static const char msg[] = "starshell: qemu global dispatch failed\r\n";
            (void)write(STDERR_FILENO, msg, sizeof(msg) - 1);
        }
        _exit(126);
    }
    (void)starshell_elf_load_and_exec(
        launch->elf_path, launch->argc > 0 ? launch->argc : 1,
        launch->argc > 0 ? launch->argv : (char *const *)default_argv,
        launch->envp);
    {
        static const char msg[] = "starshell: elfloader failed\r\n";
        (void)write(STDERR_FILENO, msg, sizeof(msg) - 1);
    }
    _exit(126);
}

/* Global QEMU mode: no jit/prctl-rwx available (or forced for testing).
   Cached because the capability probe forks and runs a child. */
int starshell_qemu_global_mode(void) {
    const char *sysroot_dir = starshell_sysroot_dir();
    if (sysroot_dir && *sysroot_dir) {
        char flag_path[PATH_MAX];
        if (snprintf(flag_path, sizeof(flag_path),
                     "%s/tmp/.force-qemu", sysroot_dir) < (int)sizeof(flag_path) &&
            access(flag_path, F_OK) == 0) {
            return 1;
        }
    }
    static int mode = -1;
    int cached = __atomic_load_n(&mode, __ATOMIC_ACQUIRE);
    if (cached >= 0) {
        return cached;
    }
    int resolved = 0;
    {
        const char *force = getenv("STARSHELL_FORCE_QEMU");
        if (force && *force && force[0] != '0') {
            resolved = 1;
            __atomic_store_n(&mode, resolved, __ATOMIC_RELEASE);
            return resolved;
        }
    }
#if defined(__aarch64__)
    {
        starshell_caps_t caps = starshell_probe_caps();
        resolved = caps.can_jit_rwx ? 0 : 1;
    }
#else
    /* The x86_64 emulator allows file-backed exec and has no libqemu build. */
    resolved = 0;
#endif
    __atomic_store_n(&mode, resolved, __ATOMIC_RELEASE);
    return resolved;
}

/* Removes the side-channel winsize and tty flag files for a failed or closed session. */
static void cleanup_ws_files(const char *ws_file) {
    if (!ws_file || !*ws_file) return;
    unlink(ws_file);
    char tty_path[PATH_MAX];
    if (snprintf(tty_path, sizeof(tty_path), "%s.tty", ws_file) < (int)sizeof(tty_path)) {
        unlink(tty_path);
    }
}

/* Creates the shared winsize side-channel file consumed by the TTY shim's TIOCGWINSZ. */
static void make_winsize_file(const char *files_dir, char *out, size_t cap, uint16_t cols, uint16_t rows) {
    static unsigned int ws_seq = 0;
    unsigned int seq = __atomic_add_fetch(&ws_seq, 1, __ATOMIC_RELAXED);
    snprintf(out, cap, "%s/tmp/starshell_ws_%d_%u", files_dir, (int)getpid(), seq);
    int wfd = open(out, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (wfd >= 0) {
        (void)ftruncate(wfd, 4096);
        uint16_t dims[2] = {cols, rows};
        (void)write(wfd, dims, sizeof(dims));
        close(wfd);
    }
    char tty_path[PATH_MAX];
    snprintf(tty_path, sizeof(tty_path), "%s.tty", out);
    int tfd = open(tty_path, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (tfd >= 0) {
        (void)ftruncate(tfd, 4096);
        /* Default cooked mode: ICANON(1) | ECHO(2) | ISIG(4) | ICRNL(8) */
        struct starshell_tty_state def;
        starshell_tty_defaults(&def);
        (void)write(tfd, &def, sizeof(def));
        close(tfd);
    }
}

static void *map_sidecar_shm(const char *path) {
    if (!path || !*path) return NULL;
    int fd = open(path, O_RDWR | O_CLOEXEC);
    if (fd < 0) return NULL;
    void *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    return (p == MAP_FAILED) ? NULL : p;
}

#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001U
#endif

static int create_pty_shm(const char *files_dir, uint16_t cols, uint16_t rows,
                          volatile struct starshell_pty_shm **shm_out) {
    static unsigned int shm_seq = 0;
    *shm_out = NULL;
    int fd = -1;
#ifdef SYS_memfd_create
    fd = (int)syscall(SYS_memfd_create, "starshell_pty", MFD_CLOEXEC);
#endif
    if (fd < 0 && files_dir && *files_dir) {
        unsigned int seq = __atomic_add_fetch(&shm_seq, 1, __ATOMIC_RELAXED);
        char path[PATH_MAX];
        if (snprintf(path, sizeof(path), "%s/tmp/starshell_pty_%d_%u",
                     files_dir, (int)getpid(), seq) < (int)sizeof(path)) {
            fd = open(path, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
            if (fd >= 0) (void)unlink(path);
        }
    }
    if (fd < 0) return -1;
    if (ftruncate(fd, STARSHELL_PTY_SHM_SIZE) != 0) {
        close(fd);
        return -1;
    }
    void *p = mmap(NULL, STARSHELL_PTY_SHM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) {
        close(fd);
        return -1;
    }
    volatile struct starshell_pty_shm *shm = (volatile struct starshell_pty_shm *)p;
    vsys_pty_shm_init(shm, cols, rows);
    *shm_out = shm;
    return fd;
}

/* ---- Early single-threaded launcher helper process -----------------------
 * Forked once before heavy session activity so subsequent session spawns fork
 * from a clean, single-threaded address space without allocator/stdio lock
 * pollution or VA fragmentation. */

struct launcher_req_hdr {
    int global_mode;
    int seccomp_debug;
    int jit;
    int has_event_fd;
    int has_shm_fd;
    int argc;
    int nenv;
    uint32_t payload_bytes;
};

static pthread_mutex_t g_launcher_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_launcher_fd = -1;
static pid_t g_launcher_pid = -1;

static int sock_read_full(int fd, void *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = read(fd, (char *)buf + off, len - off);
        if (n > 0) {
            off += (size_t)n;
        } else if (n == 0) {
            return -1;
        } else if (errno == EINTR) {
            continue;
        } else {
            return -1;
        }
    }
    return 0;
}

static int sock_write_full(int fd, const void *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = send(fd, (const char *)buf + off, len - off, MSG_NOSIGNAL);
        if (n > 0) {
            off += (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            return -1;
        }
    }
    return 0;
}

static void child_close_extra_fds(int k1, int k2, int k3, int k4);

static void launcher_loop(int cmd_fd) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = SIG_IGN;
    sa.sa_flags = SA_NOCLDWAIT;
    (void)sigaction(SIGCHLD, &sa, NULL);

    if (starshell_qemu_global_mode() == 1) {
        (void)starshell_qemu_library_preload();
    }

    for (;;) {
        struct launcher_req_hdr hdr;
        int fds[4] = {-1, -1, -1, -1}; /* master_fd, exit_wfd, [event_fd], [shm_fd] */
        char cbuf[CMSG_SPACE(sizeof(fds))];
        struct iovec iov = { .iov_base = &hdr, .iov_len = sizeof(hdr) };
        struct msghdr msg;
        memset(&msg, 0, sizeof(msg));
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = cbuf;
        msg.msg_controllen = sizeof(cbuf);

        ssize_t got;
        do {
            got = recvmsg(cmd_fd, &msg, MSG_CMSG_CLOEXEC);
        } while (got < 0 && errno == EINTR);
        if (got <= 0) break;

        int nfds = 0;
        for (struct cmsghdr *cm = CMSG_FIRSTHDR(&msg); cm; cm = CMSG_NXTHDR(&msg, cm)) {
            if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
                size_t bytes = cm->cmsg_len - CMSG_LEN(0);
                nfds = (int)(bytes / sizeof(int));
                if (nfds > 4) nfds = 4;
                memcpy(fds, CMSG_DATA(cm), (size_t)nfds * sizeof(int));
                break;
            }
        }
        if ((size_t)got != sizeof(hdr) || nfds < 2 ||
            hdr.payload_bytes == 0 || hdr.payload_bytes > (4u << 20)) {
            for (int i = 0; i < nfds; i++) if (fds[i] >= 0) close(fds[i]);
            pid_t err_pid = -1;
            (void)sock_write_full(cmd_fd, &err_pid, sizeof(err_pid));
            continue;
        }

        char *payload = (char *)malloc(hdr.payload_bytes);
        if (!payload || sock_read_full(cmd_fd, payload, hdr.payload_bytes) != 0) {
            free(payload);
            for (int i = 0; i < nfds; i++) if (fds[i] >= 0) close(fds[i]);
            pid_t err_pid = -1;
            (void)sock_write_full(cmd_fd, &err_pid, sizeof(err_pid));
            continue;
        }

        /* Unpack strings: elf_path, guest_path, root_dir, argc*argv, nenv*envp. */
        const char *cur = payload;
        const char *end = payload + hdr.payload_bytes;
        const char *elf_path = cur;
        cur += strnlen(cur, (size_t)(end - cur)) + 1;
        const char *guest_path = (cur < end) ? cur : "";
        if (cur < end) cur += strnlen(cur, (size_t)(end - cur)) + 1;
        const char *root_dir = (cur < end) ? cur : "/";
        if (cur < end) cur += strnlen(cur, (size_t)(end - cur)) + 1;

        char **argv = (char **)calloc((size_t)hdr.argc + 1, sizeof(char *));
        char **envp = (char **)calloc((size_t)hdr.nenv + 1, sizeof(char *));
        if (!argv || !envp) {
            free(argv); free(envp); free(payload);
            for (int i = 0; i < nfds; i++) if (fds[i] >= 0) close(fds[i]);
            pid_t err_pid = -1;
            (void)sock_write_full(cmd_fd, &err_pid, sizeof(err_pid));
            continue;
        }
        for (int i = 0; i < hdr.argc && cur < end; i++) {
            argv[i] = (char *)cur;
            cur += strnlen(cur, (size_t)(end - cur)) + 1;
        }
        for (int i = 0; i < hdr.nenv && cur < end; i++) {
            envp[i] = (char *)cur;
            cur += strnlen(cur, (size_t)(end - cur)) + 1;
        }

        int master_fd = fds[0];
        int exit_wfd  = fds[1];
        int idx = 2;
        int event_fd  = (hdr.has_event_fd && idx < nfds) ? fds[idx++] : -1;
        int shm_fd    = (hdr.has_shm_fd && idx < nfds) ? fds[idx++] : -1;

        /* Ensure event_fd and shm_fd keep the exact fd numbers expected in envp,
           or update nothing if they already do; actually child inherits fds[2..3]
           at arbitrary numbers unless dup2'd to the envp numbers, so let's keep
           FD_CLOEXEC cleared and let envp match? Wait: dup2 in child! */
        if (hdr.global_mode == 1) {
            (void)starshell_qemu_library_preload();
        }
        pid_t cpid = fork();
        if (cpid == 0) {
            close(cmd_fd);
            /* Move all inherited fds above max(STDERR_FILENO, has_event_fd, has_shm_fd)
               before dup2() so target fds cannot clobber master_fd/exit_wfd/each other. */
            int safe_base = STDERR_FILENO + 1;
            if (hdr.has_event_fd >= safe_base) safe_base = hdr.has_event_fd + 1;
            if (hdr.has_shm_fd >= safe_base) safe_base = hdr.has_shm_fd + 1;
            int *move_fds[4] = { &master_fd, &exit_wfd, &event_fd, &shm_fd };
            for (int i = 0; i < 4; i++) {
                int fd = *move_fds[i];
                if (fd >= 0 && fd < safe_base) {
                    int nfd = fcntl(fd, F_DUPFD_CLOEXEC, safe_base);
                    if (nfd >= 0) {
                        close(fd);
                        *move_fds[i] = nfd;
                    }
                }
            }
            /* exit_wfd must stay open (no FD_CLOEXEC) until the guest exits. */
            (void)fcntl(exit_wfd, F_SETFD, 0);
            if (event_fd >= 0 && hdr.has_event_fd > 0) {
                (void)dup2(event_fd, hdr.has_event_fd);
                close(event_fd);
            }
            if (shm_fd >= 0 && hdr.has_shm_fd > 0) {
                (void)dup2(shm_fd, hdr.has_shm_fd);
                close(shm_fd);
            }
            /* Close inherited app fds in the child after fork() rather than in the
               long-lived launcher, so runtime/atfork fds stay intact across forks. */
            child_close_extra_fds(master_fd, exit_wfd,
                                  hdr.has_event_fd > 0 ? hdr.has_event_fd : -1,
                                  hdr.has_shm_fd > 0 ? hdr.has_shm_fd : -1);
            struct starshell_child_launch launch = {
                .master_fd = master_fd,
                .close_a = -1,
                .close_b = -1,
                .close_c = -1,
                .global_mode = hdr.global_mode,
                .seccomp_debug = hdr.seccomp_debug,
                .jit = hdr.jit,
                .argc = hdr.argc,
                .argv = argv,
                .envp = envp,
                .elf_path = elf_path,
                .guest_path = guest_path,
                .root_dir = root_dir,
            };
            session_child_exec(&launch);
            _exit(126);
        }

        for (int i = 0; i < nfds; i++) if (fds[i] >= 0) close(fds[i]);
        free(argv);
        free(envp);
        free(payload);
        (void)sock_write_full(cmd_fd, &cpid, sizeof(cpid));
    }
    _exit(0);
}

static void child_close_extra_fds(int k1, int k2, int k3, int k4) {
    DIR *dir = opendir("/proc/self/fd");
    if (dir) {
        int dfd = dirfd(dir);
        struct dirent *ent;
        while ((ent = readdir(dir)) != NULL) {
            if (ent->d_name[0] < '0' || ent->d_name[0] > '9') continue;
            int fd = atoi(ent->d_name);
            if (fd > STDERR_FILENO && fd != k1 && fd != k2 && fd != k3 && fd != k4 && fd != dfd) {
                close(fd);
            }
        }
        closedir(dir);
        return;
    }
    long max_fd = sysconf(_SC_OPEN_MAX);
    if (max_fd < 0 || max_fd > 4096) max_fd = 1024;
    for (int fd = STDERR_FILENO + 1; fd < (int)max_fd; fd++) {
        if (fd != k1 && fd != k2 && fd != k3 && fd != k4) close(fd);
    }
}

static void launcher_ensure_started(void) {
    if (__atomic_load_n(&g_launcher_fd, __ATOMIC_ACQUIRE) >= 0) return;
    pthread_mutex_lock(&g_launcher_lock);
    if (g_launcher_fd < 0) {
        int sv[2];
        if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) == 0) {
            pid_t parent_pid = getpid();
            pid_t pid = fork();
            if (pid == 0) {
                close(sv[0]);
                (void)prctl(PR_SET_PDEATHSIG, SIGKILL);
                if (getppid() != parent_pid) _exit(1);
                launcher_loop(sv[1]);
                _exit(0);
            }
            close(sv[1]);
            if (pid > 0) {
                g_launcher_pid = pid;
                __atomic_store_n(&g_launcher_fd, sv[0], __ATOMIC_RELEASE);
            } else {
                close(sv[0]);
            }
        }
    }
    pthread_mutex_unlock(&g_launcher_lock);
}

static pid_t launcher_spawn_remote(const struct starshell_child_launch *launch,
                                   int event_fd, int shm_fd, int exit_wfd) {
    pthread_mutex_lock(&g_launcher_lock);
    int lfd = g_launcher_fd;
    if (lfd < 0) {
        pthread_mutex_unlock(&g_launcher_lock);
        return -1;
    }

    int nenv = 0;
    while (launch->envp && launch->envp[nenv]) nenv++;
    size_t bytes = strlen(launch->elf_path) + 1 +
                   strlen(launch->guest_path) + 1 +
                   strlen(launch->root_dir) + 1;
    for (int i = 0; i < launch->argc; i++) {
        bytes += strlen(launch->argv[i]) + 1;
    }
    for (int i = 0; i < nenv; i++) {
        bytes += strlen(launch->envp[i]) + 1;
    }
    if (bytes > (4u << 20)) {
        pthread_mutex_unlock(&g_launcher_lock);
        return -1;
    }

    char *payload = (char *)malloc(bytes);
    if (!payload) {
        pthread_mutex_unlock(&g_launcher_lock);
        return -1;
    }
    char *p = payload;
    {
        size_t l = strlen(launch->elf_path) + 1;
        memcpy(p, launch->elf_path, l); p += l;
        l = strlen(launch->guest_path) + 1;
        memcpy(p, launch->guest_path, l); p += l;
        l = strlen(launch->root_dir) + 1;
        memcpy(p, launch->root_dir, l); p += l;
        for (int i = 0; i < launch->argc; i++) {
            l = strlen(launch->argv[i]) + 1;
            memcpy(p, launch->argv[i], l); p += l;
        }
        for (int i = 0; i < nenv; i++) {
            l = strlen(launch->envp[i]) + 1;
            memcpy(p, launch->envp[i], l); p += l;
        }
    }

    struct launcher_req_hdr hdr = {
        .global_mode = launch->global_mode,
        .seccomp_debug = launch->seccomp_debug,
        .jit = launch->jit,
        .has_event_fd = event_fd > STDERR_FILENO ? event_fd : 0,
        .has_shm_fd = shm_fd > STDERR_FILENO ? shm_fd : 0,
        .argc = launch->argc,
        .nenv = nenv,
        .payload_bytes = (uint32_t)bytes,
    };

    int fds[4];
    int nfds = 0;
    fds[nfds++] = launch->master_fd;
    fds[nfds++] = exit_wfd;
    if (event_fd > STDERR_FILENO) fds[nfds++] = event_fd;
    if (shm_fd > STDERR_FILENO) fds[nfds++] = shm_fd;

    char cbuf[CMSG_SPACE(sizeof(fds))];
    memset(cbuf, 0, sizeof(cbuf));
    struct iovec iov = { .iov_base = &hdr, .iov_len = sizeof(hdr) };
    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cbuf;
    msg.msg_controllen = CMSG_LEN((size_t)nfds * sizeof(int));
    struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
    cm->cmsg_level = SOL_SOCKET;
    cm->cmsg_type = SCM_RIGHTS;
    cm->cmsg_len = CMSG_LEN((size_t)nfds * sizeof(int));
    memcpy(CMSG_DATA(cm), fds, (size_t)nfds * sizeof(int));

    ssize_t sent;
    do {
        sent = sendmsg(lfd, &msg, MSG_NOSIGNAL);
    } while (sent < 0 && errno == EINTR);

    pid_t child_pid = -1;
    if (sent == (ssize_t)sizeof(hdr) &&
        sock_write_full(lfd, payload, bytes) == 0 &&
        sock_read_full(lfd, &child_pid, sizeof(child_pid)) == 0) {
        free(payload);
        pthread_mutex_unlock(&g_launcher_lock);
        return child_pid;
    }

    free(payload);
    close(lfd);
    __atomic_store_n(&g_launcher_fd, -1, __ATOMIC_RELEASE);
    if (g_launcher_pid > 0) {
        (void)waitpid(g_launcher_pid, NULL, WNOHANG);
        g_launcher_pid = -1;
    }
    pthread_mutex_unlock(&g_launcher_lock);
    return -1;
}

/* Parent side: make the master fd pollable and wrap it in a session handle. */
static starshell_session_t *session_parent_adopt(int master_fd, int event_fd, pid_t pid,
                                                 uint16_t cols, uint16_t rows,
                                                 const char *ws_file,
                                                 volatile struct starshell_pty_shm *pty_shm,
                                                 int exit_fd) {
    int flags = fcntl(master_fd, F_GETFL, 0);
    if (flags >= 0) {
        fcntl(master_fd, F_SETFL, flags | O_NONBLOCK);
    }

    starshell_session_t *sess = calloc(1, sizeof(*sess));
    if (!sess) {
        close(master_fd);
        if (event_fd >= 0) {
            close(event_fd);
        }
        if (exit_fd >= 0) {
            close(exit_fd);
        }
        if (pty_shm) munmap((void *)pty_shm, STARSHELL_PTY_SHM_SIZE);
        cleanup_ws_files(ws_file);
        kill(-pid, SIGKILL);
        if (exit_fd < 0) waitpid(pid, NULL, 0);
        return NULL;
    }
    sess->master_fd = master_fd;
    sess->event_fd = event_fd;
    sess->child_pid = pid;
    sess->cols = cols;
    sess->rows = rows;
    sess->shm_fd = -1;
    sess->exit_fd = exit_fd;
    sess->pty_shm = pty_shm;
    snprintf(sess->winsize_file, sizeof(sess->winsize_file), "%s", ws_file);
    snprintf(sess->tty_file, sizeof(sess->tty_file), "%s.tty", ws_file);
    if (!pty_shm) {
        sess->ws_shm = (volatile uint16_t *)map_sidecar_shm(sess->winsize_file);
        sess->tty_shm = (volatile struct starshell_tty_state *)map_sidecar_shm(sess->tty_file);
    }
    return sess;
}

starshell_session_t *starshell_session_spawn_elf(const char *elf_path,
                                                 const char *const *argv,
                                                 uint16_t cols,
                                                 uint16_t rows) {
    const char *files_dir = starshell_files_dir();
    const char *sysroot_dir = starshell_sysroot_dir();
    if (!elf_path || !*elf_path || !files_dir || !sysroot_dir) {
        return NULL;
    }

    /* Resolve the mode in the parent before fork(): the cache must not stay
       "unknown" in the parent, or every new tab repeats the capability probe. */
    int global_mode = starshell_qemu_global_mode();

    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) {
        return NULL;
    }
    int ev[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ev) != 0) {
        close(sv[0]);
        close(sv[1]);
        return NULL;
    }

    /* 4 KiB shared control page (2-fd SoftPTY: sv[1] + pty_shm). */
    volatile struct starshell_pty_shm *pty_shm = NULL;
    int shm_fd = create_pty_shm(files_dir, cols, rows, &pty_shm);
    int child_shm_fd = -1;
    char shm_env[32] = {0};
    if (shm_fd >= 0) {
        if (shm_fd > STDERR_FILENO) {
            child_shm_fd = shm_fd;
        } else {
            child_shm_fd = fcntl(shm_fd, F_DUPFD, 10);
            close(shm_fd);
            shm_fd = child_shm_fd;
        }
        if (child_shm_fd > STDERR_FILENO) {
            (void)build_text(shm_env, sizeof(shm_env),
                             "STARSHELL_PTY_SHM_FD=%d", child_shm_fd);
        }
    }

    char ws_file[PATH_MAX];
    make_winsize_file(files_dir, ws_file, sizeof(ws_file), cols, rows);

    int argc = 0;
    if (argv) {
        while (argv[argc]) {
            argc++;
        }
    }

    /* ---- Parent-side preparation -----------------------------------------
       Everything the child needs is formatted, allocated and published here.
       After fork() the child may only issue async-signal-safe system calls:
       another parent thread may hold the malloc/stdio/locale locks. */

    const int seccomp_debug = getenv("STARSHELL_SECCOMP_DBG") != NULL;

    /* SoftPTY identity: the child's stdin will be sv[1]. */
    char tty_env[64] = {0};
    {
        struct stat tty_st;
        if (fstat(sv[1], &tty_st) == 0) {
            (void)build_text(tty_env, sizeof(tty_env),
                             "STARSHELL_TTY_INODE=%llu:%llu",
                             (unsigned long long)tty_st.st_dev,
                             (unsigned long long)tty_st.st_ino);
        }
    }

    /* VEOF side channel: it must survive exec (shim read() polls it). */
    int child_event_fd = -1;
    int child_drop_ev1 = -1;
    char event_env[32] = {0};
    if (ev[1] > STDERR_FILENO) {
        child_event_fd = ev[1];
    } else {
        child_event_fd = fcntl(ev[1], F_DUPFD, 10);
        child_drop_ev1 = ev[1];
        if (child_event_fd <= STDERR_FILENO) child_event_fd = -1;
    }
    if (child_event_fd > STDERR_FILENO) {
        (void)build_text(event_env, sizeof(event_env),
                         "STARSHELL_TTY_EVENT_FD=%d", child_event_fd);
    }

    /* Publish the musl-side host bridge now: the descriptor carries a random
       startup cookie and must exist before the environment array is built. */
    starshell_host_ops_publish();

    char root_dir[PATH_MAX + 16];
    char guest_path[PATH_MAX];
    char sysroot_env[PATH_MAX + 32];
    char winsize_env[PATH_MAX + 48];
    char tty_file_env[PATH_MAX + 64];
    char cols_env[32];
    char rows_env[32];
    char glibc_dir[PATH_MAX];
    char glibc_env[PATH_MAX + 32];
    char ld_path[PATH_MAX * 4];
    char ld_path_env[PATH_MAX * 4 + 32];
    char ld_preload[PATH_MAX];
    char ld_preload_env[PATH_MAX + 32];
    int prep_ok = 1;
    size_t root_len = strlen(sysroot_dir);

    if (build_text(root_dir, sizeof(root_dir), "%s/root", sysroot_dir) != 0 ||
        build_text(sysroot_env, sizeof(sysroot_env),
                   "STARSHELL_SYSROOT=%s", sysroot_dir) != 0 ||
        build_text(winsize_env, sizeof(winsize_env),
                   "STARSHELL_WINSIZE_FILE=%s", ws_file) != 0 ||
        build_text(tty_file_env, sizeof(tty_file_env),
                   "STARSHELL_TTY_FILE=%s.tty", ws_file) != 0 ||
        build_text(cols_env, sizeof(cols_env), "COLUMNS=%u", (unsigned)cols) != 0 ||
        build_text(rows_env, sizeof(rows_env), "LINES=%u", (unsigned)rows) != 0) {
        prep_ok = 0;
    }
    if (strncmp(elf_path, sysroot_dir, root_len) == 0 && elf_path[root_len] == '/') {
        if (build_text(guest_path, sizeof(guest_path), "%s", elf_path + root_len) != 0)
            prep_ok = 0;
    } else if (build_text(guest_path, sizeof(guest_path), "%s", elf_path) != 0) {
        prep_ok = 0;
    }
#if defined(__aarch64__)
    int force_full_svc = 1;
#else
    int force_full_svc = 0;
#endif
    if (!global_mode) {
        const char *full_env = getenv("STARSHELL_FULL_SVC_REWRITE");
        if (full_env && full_env[0] == '0') {
            force_full_svc = 0;
        } else if (full_env && full_env[0] == '1') {
            force_full_svc = 1;
        } else if (sysroot_dir && *sysroot_dir) {
            char flag_path[PATH_MAX];
            if (snprintf(flag_path, sizeof(flag_path),
                         "%s/tmp/.force-full-svc", sysroot_dir) < (int)sizeof(flag_path) &&
                access(flag_path, F_OK) == 0) {
                force_full_svc = 1;
            }
        }
    }
    if (!global_mode && !force_full_svc) {
        if (build_text(glibc_dir, sizeof(glibc_dir), "%s/glibc-ohos", files_dir) != 0 ||
            build_text(glibc_env, sizeof(glibc_env),
                       "STARSHELL_GLIBC_DIR=%s", glibc_dir) != 0 ||
            build_text(ld_path, sizeof(ld_path),
                       "%s:%s/lib:%s/lib64:%s/lib/aarch64-linux-gnu:%s/lib/x86_64-linux-gnu:"
                       "%s/usr/lib:%s/usr/lib/aarch64-linux-gnu:%s/usr/lib/x86_64-linux-gnu",
                       glibc_dir, sysroot_dir, sysroot_dir, sysroot_dir, sysroot_dir,
                       sysroot_dir, sysroot_dir, sysroot_dir) != 0 ||
            build_text(ld_path_env, sizeof(ld_path_env),
                       "LD_LIBRARY_PATH=%s", ld_path) != 0 ||
            build_text(ld_preload, sizeof(ld_preload),
                       "%s/libfs_shim_glibc.so", glibc_dir) != 0 ||
            build_text(ld_preload_env, sizeof(ld_preload_env),
                       "LD_PRELOAD=%s", ld_preload) != 0) {
            prep_ok = 0;
        }
    } else if (!global_mode && force_full_svc) {
        if (build_text(ld_path, sizeof(ld_path),
                       "%s/lib:%s/lib64:%s/lib/aarch64-linux-gnu:%s/lib/x86_64-linux-gnu:"
                       "%s/usr/lib:%s/usr/lib/aarch64-linux-gnu:%s/usr/lib/x86_64-linux-gnu",
                       sysroot_dir, sysroot_dir, sysroot_dir, sysroot_dir,
                       sysroot_dir, sysroot_dir, sysroot_dir) != 0 ||
            build_text(ld_path_env, sizeof(ld_path_env),
                       "LD_LIBRARY_PATH=%s", ld_path) != 0) {
            prep_ok = 0;
        }
    }

    const char *overrides[CHILD_ENV_MAX_OVERRIDES];
    int nover = 0;
    overrides[nover++] = "PATH=/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin";
    overrides[nover++] = "HOME=/root";
    overrides[nover++] = "PWD=/root";
    overrides[nover++] = "TMPDIR=/tmp";
    overrides[nover++] = "TMUX_TMPDIR=/tmp";
    overrides[nover++] = "SHELL=/bin/bash";
    overrides[nover++] = "SSL_CERT_FILE=/etc/ssl/certs/ca-certificates.crt";
    overrides[nover++] = "LANG=C.UTF-8";
    /* HarmonyOS seals the raw rseq(2) syscall.  The patched dynamic glibc
       returns ENOSYS through the gate, but a statically linked guest libc
       issues rseq directly and would die with SIGSYS; disable it generically. */
    overrides[nover++] = "GLIBC_TUNABLES=glibc.pthread.rseq=0";
    overrides[nover++] = "TERM=xterm-256color";
    overrides[nover++] = "COLORTERM=truecolor";
    overrides[nover++] = cols_env;
    overrides[nover++] = rows_env;
    if (tty_env[0]) overrides[nover++] = tty_env;
    if (event_env[0]) overrides[nover++] = event_env;
    if (shm_env[0]) overrides[nover++] = shm_env;
    overrides[nover++] = sysroot_env;
    overrides[nover++] = "STARSHELL_FAKE_ROOT=1";
    overrides[nover++] = winsize_env;
    overrides[nover++] = tty_file_env;
    if (global_mode) {
        /* No jit/prctl-rwx: run the whole guest under the TCI emulator.
           No glibc-ohos / LD_PRELOAD injection -- Ubuntu's own ld.so and
           libc run inside qemu, and execve images stay in-process. */
        overrides[nover++] = "NODE_OPTIONS=--jitless";
    } else if (force_full_svc) {
        overrides[nover++] = ld_path_env;
        overrides[nover++] = "STARSHELL_FULL_SVC_REWRITE=1";
    } else {
        overrides[nover++] = glibc_env;
        overrides[nover++] = ld_path_env;
        overrides[nover++] = ld_preload_env;
    }
    if (nover > CHILD_ENV_MAX_OVERRIDES) prep_ok = 0;

    if (!prep_ok) {
        close(sv[0]);
        close(sv[1]);
        close(ev[0]);
        close(ev[1]);
        if (child_event_fd > STDERR_FILENO && child_event_fd != ev[1])
            close(child_event_fd);
        if (child_shm_fd >= 0) close(child_shm_fd);
        if (pty_shm) munmap((void *)pty_shm, STARSHELL_PTY_SHM_SIZE);
        cleanup_ws_files(ws_file);
        return NULL;
    }

    /* Build the complete child environment array in the parent. */
    int nenv = 0;
    for (char **e = environ; e && *e; e++) nenv++;
    char **child_envp = (char **)malloc(((size_t)nenv + (size_t)nover + 1) *
                                        sizeof(char *));
    if (!child_envp) {
        close(sv[0]);
        close(sv[1]);
        close(ev[0]);
        close(ev[1]);
        if (child_event_fd > STDERR_FILENO && child_event_fd != ev[1])
            close(child_event_fd);
        if (child_shm_fd >= 0) close(child_shm_fd);
        if (pty_shm) munmap((void *)pty_shm, STARSHELL_PTY_SHM_SIZE);
        cleanup_ws_files(ws_file);
        return NULL;
    }
    {
        int n = 0;
        for (char **e = environ; e && *e; e++) {
            if (env_entry_overridden(*e, overrides, nover)) continue;
            child_envp[n++] = *e;
        }
        for (int i = 0; i < nover; i++) child_envp[n++] = (char *)overrides[i];
        child_envp[n] = NULL;
    }

    launcher_ensure_started();

    struct starshell_child_launch launch = {
        .master_fd = sv[1],
        .close_a = sv[0] > STDERR_FILENO ? sv[0] : -1,
        .close_b = ev[0] > STDERR_FILENO ? ev[0] : -1,
        .close_c = child_drop_ev1 > STDERR_FILENO ? child_drop_ev1 : -1,
        .global_mode = global_mode,
        .seccomp_debug = seccomp_debug,
        .jit = !global_mode,
        .argc = argc,
        .argv = (char *const *)argv,
        .envp = child_envp,
        .elf_path = elf_path,
        .guest_path = guest_path,
        .root_dir = root_dir,
    };

    int exit_pipe[2] = {-1, -1};
    int exit_fd = -1;
    pid_t pid = -1;
    if (pipe2(exit_pipe, O_CLOEXEC) == 0) {
        pid = launcher_spawn_remote(&launch, child_event_fd, child_shm_fd, exit_pipe[1]);
        close(exit_pipe[1]);
        if (pid > 0) {
            exit_fd = exit_pipe[0];
        } else {
            close(exit_pipe[0]);
        }
    }

    if (pid <= 0) {
        pid = fork();
        if (pid < 0) {
            free(child_envp);
            close(sv[0]);
            close(sv[1]);
            close(ev[0]);
            close(ev[1]);
            if (child_event_fd > STDERR_FILENO && child_event_fd != ev[1])
                close(child_event_fd);
            if (child_shm_fd >= 0) close(child_shm_fd);
            if (pty_shm) munmap((void *)pty_shm, STARSHELL_PTY_SHM_SIZE);
            cleanup_ws_files(ws_file);
            return NULL;
        }
        if (pid == 0) {
            if (child_event_fd > STDERR_FILENO) (void)fcntl(child_event_fd, F_SETFD, 0);
            if (child_shm_fd > STDERR_FILENO) (void)fcntl(child_shm_fd, F_SETFD, 0);
            session_child_exec(&launch);
            _exit(126);
        }
    }

    free(child_envp);
    close(sv[1]);
    close(ev[1]);
    if (child_event_fd > STDERR_FILENO && child_event_fd != ev[1])
        close(child_event_fd);
    if (child_shm_fd >= 0) close(child_shm_fd);
    return session_parent_adopt(sv[0], ev[0], pid, cols, rows, ws_file, pty_shm, exit_fd);
}

static int tty_out_flush(starshell_session_t *sess);

ssize_t starshell_session_read(starshell_session_t *sess, uint8_t *buf, size_t cap) {
    if (!sess || sess->master_fd < 0 || !buf || cap == 0) {
        return -1;
    }
    if (tty_out_flush(sess) < 0) return -1;
    if (sess->echo_len > 0) {
        size_t n = sess->echo_len < cap ? sess->echo_len : cap;
        memcpy(buf, sess->echo_buf, n);
        memmove(sess->echo_buf, sess->echo_buf + n, sess->echo_len - n);
        sess->echo_len -= n;
        return (ssize_t)n;
    }
    ssize_t n = read(sess->master_fd, buf, cap);
    if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
            return 0;
        }
        return -1;
    }
    if (n == 0) {
        return -1; /* EOF */
    }
    return n;
}

/* Reads the tty state mirrored by the guest shim.  New shims write the full
   struct; a short legacy 4-byte file still yields valid flags. */
static void tty_read_state(starshell_session_t *sess, struct starshell_tty_state *st) {
    starshell_tty_defaults(st);
    if (!sess) return;
    if (sess->pty_shm) {
        vsys_pty_shm_read_tty(sess->pty_shm, st);
        return;
    }
    if (sess->tty_shm) {
        st->flags = __atomic_load_n(&sess->tty_shm->flags, __ATOMIC_RELAXED);
        for (size_t i = 0; i < sizeof(st->cc); i++) {
            st->cc[i] = __atomic_load_n(&sess->tty_shm->cc[i], __ATOMIC_RELAXED);
        }
        return;
    }
    if (!sess->tty_file[0]) return;
    int tfd = open(sess->tty_file, O_RDONLY | O_CLOEXEC);
    if (tfd < 0) return;
    struct starshell_tty_state v;
    ssize_t n = read(tfd, &v, sizeof(v));
    close(tfd);
    if (n == (ssize_t)sizeof(v)) {
        *st = v;
    } else if (n >= 4) {
        memcpy(&st->flags, &v.flags, sizeof(st->flags));
    }
}

static void tty_echo_append(starshell_session_t *sess, const void *data, size_t len) {
    if (!data || len == 0) return;
    if (len >= sizeof(sess->echo_buf)) {
        memcpy(sess->echo_buf, (const uint8_t *)data + len - sizeof(sess->echo_buf),
               sizeof(sess->echo_buf));
        sess->echo_len = sizeof(sess->echo_buf);
        return;
    }
    if (sess->echo_len + len > sizeof(sess->echo_buf)) {
        size_t drop = sess->echo_len + len - sizeof(sess->echo_buf);
        if (drop > sess->echo_len) drop = sess->echo_len;
        memmove(sess->echo_buf, sess->echo_buf + drop, sess->echo_len - drop);
        sess->echo_len -= drop;
    }
    memcpy(sess->echo_buf + sess->echo_len, data, len);
    sess->echo_len += len;
}

/* n_tty ECHOCTL: control bytes are echoed as "^X"; tab and newline keep their
   normal visual representation. */
static void tty_echo_char(starshell_session_t *sess, uint8_t b) {
    if (b == '\t') {
        tty_echo_append(sess, &b, 1);
    } else if (b == '\n') {
        static const uint8_t crlf[2] = {'\r', '\n'};
        tty_echo_append(sess, crlf, sizeof(crlf));
    } else if (b < 0x20 || b == 0x7f) {
        uint8_t ctl[2] = {'^', (uint8_t)(b ^ 0x40)};
        tty_echo_append(sess, ctl, sizeof(ctl));
    } else {
        tty_echo_append(sess, &b, 1);
    }
}

static int tty_out_append(starshell_session_t *sess, const void *data, size_t len) {
    if (len > sizeof(sess->out_buf) - sess->out_len) return -1;
    memcpy(sess->out_buf + sess->out_len, data, len);
    sess->out_len += len;
    return 0;
}

static int tty_out_flush(starshell_session_t *sess) {
    size_t off = 0;
    while (off < sess->out_len) {
        ssize_t n = send(sess->master_fd, sess->out_buf + off, sess->out_len - off,
                         MSG_NOSIGNAL);
        if (n > 0) {
            off += (size_t)n;
        } else if (n == 0) {
            break;
        } else if (errno == EINTR) {
            continue;
        } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
            break;
        } else {
            return -1;
        }
    }
    if (off > 0 && off < sess->out_len) {
        memmove(sess->out_buf, sess->out_buf + off, sess->out_len - off);
    }
    sess->out_len -= off;
    return 0;
}

/* Canonical-mode VEOF at an empty line is a transient zero-length read.  A
   SOCK_STREAM cannot express that, so the shim's read() polls this event fd
   and returns 0 once when a byte arrives (without closing the session). */
static void tty_event_veof(starshell_session_t *sess) {
    if (sess && sess->pty_shm) {
        (void)__atomic_add_fetch(&sess->pty_shm->veof_seq, 1, __ATOMIC_RELAXED);
    }
    if (!sess || sess->event_fd < 0) return;
    uint8_t ev = 1;
    ssize_t n;
    do {
        n = send(sess->event_fd, &ev, 1, MSG_DONTWAIT | MSG_NOSIGNAL);
    } while (n < 0 && errno == EINTR);
}

static void tty_signal_echo(starshell_session_t *sess, int sig) {
    uint8_t seq[3];
    size_t len = 0;
    switch (sig) {
    case SIGINT:  seq[0] = '^'; seq[1] = 'C'; len = 2; break;
    case SIGQUIT: seq[0] = '^'; seq[1] = '\\'; len = 2; break;
    case SIGTSTP: seq[0] = '^'; seq[1] = 'Z'; len = 2; break;
    default: return;
    }
    tty_echo_append(sess, seq, len);
    static const uint8_t crlf[2] = {'\r', '\n'};
    tty_echo_append(sess, crlf, sizeof(crlf));
}

static void tty_erase_one(starshell_session_t *sess, int quiet) {
    if (sess->line_len == 0) return;
    size_t i = sess->line_len;
    do {
        i--;
    } while (i > 0 && (sess->line_buf[i] & 0xc0) == 0x80);
    sess->line_len = i;
    if (!quiet) {
        static const uint8_t erase[3] = {'\b', ' ', '\b'};
        tty_echo_append(sess, erase, sizeof(erase));
    }
}

static int tty_signal_for_state(uint8_t b, const struct starshell_tty_state *st) {
    if (b == st->cc[2]) return SIGINT;
    if (b == st->cc[3]) return SIGQUIT;
    if (b == st->cc[4]) return SIGTSTP;
    return 0;
}

static int tty_signal_session(starshell_session_t *sess, int sig);

/* Host-side n_tty line discipline.  The guest sees a plain byte stream; the
   host performs ECHO/ECHOE, canonical line editing, VERASE/VKILL/VEOF and
   ISIG exactly where a real tty driver would.  It never rewrites arbitrary
   input bytes: 0x7f is only an erase in canonical mode, raw mode is verbatim. */
ssize_t starshell_session_write(starshell_session_t *sess, const uint8_t *buf, size_t len) {
    if (!sess || sess->master_fd < 0 || !buf) return -1;
    if (tty_out_flush(sess) < 0) return -1;
    if (sess->out_len > 0) return 0; /* previous committed output still pending */

    struct starshell_tty_state st;
    tty_read_state(sess, &st);
    int icanon = (st.flags & STARSHELL_TTY_ICANON) != 0;
    int echo = (st.flags & STARSHELL_TTY_ECHO) != 0;
    int isig = (st.flags & STARSHELL_TTY_ISIG) != 0;
    int icrnl = (st.flags & STARSHELL_TTY_ICRNL) != 0;
    size_t pos = 0;
    int fatal = 0;

    while (pos < len) {
        uint8_t b = buf[pos];
        if (isig) {
            int sig = tty_signal_for_state(b, &st);
            if (sig != 0) {
                sess->line_len = 0;
                if (echo) tty_signal_echo(sess, sig);
                (void)tty_signal_session(sess, sig);
                pos++;
                continue;
            }
        }
        if (icanon) {
            if (b == '\n' || (icrnl && b == '\r')) {
                if (tty_out_append(sess, sess->line_buf, sess->line_len) != 0 ||
                    tty_out_append(sess, "\n", 1) != 0) {
                    break;
                }
                sess->line_len = 0;
                if (echo) tty_echo_char(sess, '\n');
            } else if (b == st.cc[0] || b == 0x08) {
                tty_erase_one(sess, !echo);
            } else if (b == st.cc[5]) {
                int had = sess->line_len > 0;
                while (sess->line_len > 0) tty_erase_one(sess, !echo);
                if (echo && !had) tty_echo_append(sess, "\a", 1);
            } else if (b == st.cc[1]) {
                if (sess->line_len > 0) {
                    if (tty_out_append(sess, sess->line_buf, sess->line_len) != 0) break;
                    sess->line_len = 0;
                } else {
                    tty_event_veof(sess);
                }
            } else {
                if (sess->line_len < sizeof(sess->line_buf)) {
                    sess->line_buf[sess->line_len++] = b;
                    if (echo) tty_echo_char(sess, b);
                } else if (echo) {
                    tty_echo_append(sess, "\a", 1);
                }
            }
            pos++;
        } else {
            if (icrnl && b == '\r') b = '\n';
            if (tty_out_append(sess, &b, 1) != 0) break;
            if (echo) tty_echo_char(sess, b);
            pos++;
        }
        if (sess->out_len >= sizeof(sess->out_buf) - 512) {
            if (tty_out_flush(sess) < 0) { fatal = 1; break; }
            if (sess->out_len > 0) break;
        }
    }
    if (!fatal && tty_out_flush(sess) < 0) return -1;
    return (ssize_t)pos;
}

/* Deliver signal to every process in the shell session (because bash job control
   puts foreground children in separate process groups). */
static int signal_session(pid_t sid, int sig) {
    if (sid <= 0) return 0;
    int delivered = 0;
    if (kill(-sid, sig) == 0) delivered++;
    DIR *dir = opendir("/proc");
    if (!dir) {
        return delivered;
    }
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (ent->d_name[0] < '0' || ent->d_name[0] > '9') continue;
        char path[64];
        snprintf(path, sizeof(path), "/proc/%s/stat", ent->d_name);
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        char buf[512];
        ssize_t n = read(fd, buf, sizeof(buf) - 1);
        close(fd);
        if (n <= 0) continue;
        buf[n] = '\0';
        char *rp = strrchr(buf, ')');
        if (!rp) continue;
        char state;
        int ppid = 0, pgrp = 0, session = 0;
        if (sscanf(rp + 2, "%c %d %d %d", &state, &ppid, &pgrp, &session) != 4) continue;
        if (session != (int)sid) continue;
        int pid = atoi(ent->d_name);
        if (pid <= 1 || pid == (int)getpid()) continue;
        if (kill(pid, sig) == 0) delivered++;
    }
    closedir(dir);
    return delivered;
}


/* Line-discipline signals must stop the foreground job without stopping the
   interactive shell itself. There is no real tty/process group here, so SIGINT
   keeps the historical whole-session delivery (that is what makes long-running
   foreground children interruptible), but SIGTSTP/SIGQUIT skip the session leader:
   if bash is stopped too, nothing can run fg/bg to resume the job (no tcsetpgrp
   and no SIGCONT recovery path in the soft PTY). */
static int tty_signal_session(starshell_session_t *sess, int sig) {
    pid_t sid = sess->child_pid;
    if (sid <= 0) return 0;
    if (sig == SIGINT) return signal_session(sid, sig);
    int delivered = 0;
    DIR *dir = opendir("/proc");
    if (!dir) return 0;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (ent->d_name[0] < 48 || ent->d_name[0] > 57) continue;
        char path[64];
        snprintf(path, sizeof(path), "/proc/%s/stat", ent->d_name);
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        char buf[512];
        ssize_t n = read(fd, buf, sizeof(buf) - 1);
        close(fd);
        if (n <= 0) continue;
        buf[n] = 0;
        char *rp = strrchr(buf, 41);
        if (!rp) continue;
        char state;
        int ppid = 0, pgrp = 0, session = 0;
        if (sscanf(rp + 2, "%c %d %d %d", &state, &ppid, &pgrp, &session) != 4) continue;
        if (session != (int)sid) continue;
        int pid = atoi(ent->d_name);
        if (pid <= 1 || pid == (int)getpid() || pid == (int)sid) continue;
        if (kill(pid, sig) == 0) delivered++;
    }
    closedir(dir);
    return delivered;
}

/* Deliver SIGWINCH to every process in the shell session (the sandbox has no real pty,
   so kernel job-control signals never reach the foreground group). */
static int winch_session(pid_t sid) {
    return signal_session(sid, SIGWINCH);
}

int starshell_session_resize(starshell_session_t *sess, uint16_t cols, uint16_t rows) {
    if (!sess) {
        return -EINVAL;
    }
    sess->cols = cols;
    sess->rows = rows;
    if (sess->pty_shm) {
        vsys_pty_shm_set_dims(sess->pty_shm, cols, rows);
    } else if (sess->ws_shm) {
        __atomic_store_n(&sess->ws_shm[0], cols, __ATOMIC_RELAXED);
        __atomic_store_n(&sess->ws_shm[1], rows, __ATOMIC_RELAXED);
    } else if (sess->winsize_file[0]) {
        int wfd = open(sess->winsize_file, O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
        if (wfd >= 0) {
            uint16_t dims[2] = {cols, rows};
            (void)write(wfd, dims, sizeof(dims));
            close(wfd);
        }
    }
    if (sess->child_pid > 0) {
        int delivered = winch_session(sess->child_pid);
        dprintf(STDERR_FILENO, "[procmgr] winch %ux%u delivered=%d\r\n", cols, rows, delivered);
    }
    return 0;
}

int starshell_session_signal(starshell_session_t *sess, int sig) {
    if (!sess || sess->child_pid <= 0) {
        return -EINVAL;
    }
    return signal_session(sess->child_pid, sig) > 0 ? 0 : -errno;
}

int starshell_session_fd(starshell_session_t *sess) {
    return sess ? sess->master_fd : -1;
}

int starshell_session_reap(starshell_session_t *sess) {
    if (!sess || sess->child_pid <= 0) {
        return 0;
    }
    if (sess->exit_fd >= 0) {
        struct pollfd pfd = { .fd = sess->exit_fd, .events = POLLIN | POLLHUP };
        int pr = poll(&pfd, 1, 0);
        if (pr > 0 && (pfd.revents & (POLLHUP | POLLERR | POLLIN))) {
            close(sess->exit_fd);
            sess->exit_fd = -1;
            sess->child_pid = -1;
            return 1;
        }
        return 0;
    }
    int status = 0;
    pid_t reaped;
    do {
        reaped = waitpid(sess->child_pid, &status, WNOHANG);
    } while (reaped < 0 && errno == EINTR);
    if (reaped == sess->child_pid) {
        sess->child_pid = -1;
        return 1;
    }
    if (reaped < 0 && errno == ECHILD) {
        sess->child_pid = -1;
        return 1;
    }
    return 0;
}

void starshell_session_close(starshell_session_t *sess) {
    if (!sess) {
        return;
    }
    if (sess->master_fd >= 0) {
        close(sess->master_fd);
        sess->master_fd = -1;
    }
    if (sess->event_fd >= 0) {
        close(sess->event_fd);
        sess->event_fd = -1;
    }
    if (sess->child_pid > 0) {
        pid_t pid = sess->child_pid;
        /* Ask the entire session (including job-controlled child process groups)
           to exit, then reap within a bounded window. */
        (void)signal_session(pid, SIGTERM);
        int reaped = 0;
        for (int attempt = 0; attempt < 40; attempt++) {
            if (starshell_session_reap(sess)) {
                reaped = 1;
                break;
            }
            usleep(10 * 1000);
        }
        if (!reaped) {
            /* Escalate so we never leak a zombie or stray orphan process groups. */
            (void)signal_session(pid, SIGKILL);
            if (sess->exit_fd >= 0) {
                struct pollfd pfd = { .fd = sess->exit_fd, .events = POLLHUP };
                (void)poll(&pfd, 1, 500);
                close(sess->exit_fd);
                sess->exit_fd = -1;
            } else {
                int status = 0;
                while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
                }
            }
            sess->child_pid = -1;
        }
    }
    if (sess->exit_fd >= 0) {
        close(sess->exit_fd);
        sess->exit_fd = -1;
    }
    if (sess->pty_shm) {
        munmap((void *)sess->pty_shm, STARSHELL_PTY_SHM_SIZE);
        sess->pty_shm = NULL;
    }
    if (sess->ws_shm) {
        munmap((void *)sess->ws_shm, 4096);
        sess->ws_shm = NULL;
    }
    if (sess->tty_shm) {
        munmap((void *)sess->tty_shm, 4096);
        sess->tty_shm = NULL;
    }
    if (sess->winsize_file[0]) {
        unlink(sess->winsize_file);
    }
    if (sess->tty_file[0]) {
        unlink(sess->tty_file);
    }
    free(sess);
}
