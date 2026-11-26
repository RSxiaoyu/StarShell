#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/*
 * Filesystem symlink compensation shim for HarmonyOS sandbox (symlink=EACCES).
 * Stores symlink target in `<linkpath>.starshell_sym` sidecar file when kernel
 * symlink() returns EACCES/EPERM, and resolves it in readlink() / readlinkat().
 */

#define SYM_SUFFIX ".starshell_sym"
#define SYM_MAGIC  "STARSHELL_SYM:"

typedef int (*orig_symlink_fn)(const char *, const char *);
typedef int (*orig_symlinkat_fn)(const char *, int, const char *);
typedef ssize_t (*orig_readlink_fn)(const char *, char *, size_t);
typedef ssize_t (*orig_readlinkat_fn)(int, const char *, char *, size_t);

static int make_sidecar_path(const char *linkpath, char *out, size_t cap) {
    int n = snprintf(out, cap, "%s%s", linkpath, SYM_SUFFIX);
    return (n > 0 && (size_t)n < cap) ? 0 : -ENAMETOOLONG;
}

static int write_sidecar(const char *target, const char *linkpath) {
    char sidecar[PATH_MAX];
    if (make_sidecar_path(linkpath, sidecar, sizeof(sidecar)) != 0) {
        errno = ENAMETOOLONG;
        return -1;
    }
    int fd = open(sidecar, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        return -1;
    }
    dprintf(fd, "%s%s", SYM_MAGIC, target);
    close(fd);
    return 0;
}

static ssize_t read_sidecar(const char *pathname, char *buf, size_t bufsiz) {
    char sidecar[PATH_MAX];
    if (make_sidecar_path(pathname, sidecar, sizeof(sidecar)) != 0) {
        return -1;
    }
    int fd = open(sidecar, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    char tmp[PATH_MAX + 32];
    ssize_t n = read(fd, tmp, sizeof(tmp) - 1);
    close(fd);
    if (n <= (ssize_t)strlen(SYM_MAGIC)) {
        return -1;
    }
    tmp[n] = '\0';
    if (strncmp(tmp, SYM_MAGIC, strlen(SYM_MAGIC)) != 0) {
        return -1;
    }
    const char *target = tmp + strlen(SYM_MAGIC);
    size_t tlen = strlen(target);
    size_t copy_len = tlen < bufsiz ? tlen : bufsiz;
    memcpy(buf, target, copy_len);
    return (ssize_t)copy_len;
}

__attribute__((visibility("default")))
int symlink(const char *target, const char *linkpath) {
    orig_symlink_fn real_symlink = (orig_symlink_fn)dlsym(RTLD_NEXT, "symlink");
    if (real_symlink && real_symlink(target, linkpath) == 0) {
        return 0;
    }
    if (errno == EACCES || errno == EPERM || errno == ENOSYS) {
        return write_sidecar(target, linkpath);
    }
    return -1;
}

__attribute__((visibility("default")))
int symlinkat(const char *target, int newdirfd, const char *linkpath) {
    orig_symlinkat_fn real_symlinkat = (orig_symlinkat_fn)dlsym(RTLD_NEXT, "symlinkat");
    if (real_symlinkat && real_symlinkat(target, newdirfd, linkpath) == 0) {
        return 0;
    }
    if ((errno == EACCES || errno == EPERM || errno == ENOSYS) && newdirfd == AT_FDCWD) {
        return write_sidecar(target, linkpath);
    }
    return -1;
}

__attribute__((visibility("default")))
ssize_t readlink(const char *pathname, char *buf, size_t bufsiz) {
    orig_readlink_fn real_readlink = (orig_readlink_fn)dlsym(RTLD_NEXT, "readlink");
    if (real_readlink) {
        ssize_t n = real_readlink(pathname, buf, bufsiz);
        if (n >= 0) {
            return n;
        }
    }
    ssize_t sn = read_sidecar(pathname, buf, bufsiz);
    if (sn >= 0) {
        return sn;
    }
    errno = EINVAL;
    return -1;
}

__attribute__((visibility("default")))
ssize_t readlinkat(int dirfd, const char *pathname, char *buf, size_t bufsiz) {
    orig_readlinkat_fn real_readlinkat = (orig_readlinkat_fn)dlsym(RTLD_NEXT, "readlinkat");
    if (real_readlinkat) {
        ssize_t n = real_readlinkat(dirfd, pathname, buf, bufsiz);
        if (n >= 0) {
            return n;
        }
    }
    if (dirfd == AT_FDCWD) {
        ssize_t sn = read_sidecar(pathname, buf, bufsiz);
        if (sn >= 0) {
            return sn;
        }
    }
    errno = EINVAL;
    return -1;
}

#ifdef STARSHELL_GLIBC_EXEC
#include <dirent.h>
#include <link.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <termios.h>
#include <ucontext.h>
#include "../elfloader/elfloader.h"

extern char **environ;
typedef int (*orig_execve_fn)(const char *, char *const *, char *const *);
typedef int (*orig_open_fn)(const char *, int, ...);
typedef int (*orig_openat_fn)(int, const char *, int, ...);
typedef int (*orig_ioctl_fn)(int, unsigned long, ...);

static const char *remap_shell_path(const char *path) {
    if (path && (strcmp(path, "/bin/sh") == 0 || strcmp(path, "/usr/bin/sh") == 0)) {
        const char *sh = getenv("SHELL");
        if (sh && *sh) return sh;
        const char *sysroot = getenv("STARSHELL_SYSROOT");
        if (!sysroot || !*sysroot) sysroot = "/data/storage/el2/base/haps/entry/files/sysroot";
        static char sh_buf[PATH_MAX];
        snprintf(sh_buf, sizeof(sh_buf), "%s/bin/sh", sysroot);
        return sh_buf;
    }
    return path;
}

static int is_elf_file(const char *path, char *resolved_out, size_t cap) {
    if (!path) return 0;
    const char *use_path = path;
    int fd = (int)syscall(SYS_openat, AT_FDCWD, use_path, O_RDONLY | O_CLOEXEC, 0);
    if (fd < 0) {
        char target[PATH_MAX];
        ssize_t tn = read_sidecar(path, target, sizeof(target) - 1);
        if (tn > 0) {
            target[tn] = '\0';
            if (target[0] == '/') {
                const char *sysroot = getenv("STARSHELL_SYSROOT");
                if (!sysroot || !*sysroot) sysroot = "/data/storage/el2/base/haps/entry/files/sysroot";
                snprintf(resolved_out, cap, "%s%s", sysroot, target);
            } else {
                const char *slash = strrchr(path, '/');
                if (slash) {
                    snprintf(resolved_out, cap, "%.*s/%s", (int)(slash - path), path, target);
                } else {
                    snprintf(resolved_out, cap, "%s", target);
                }
            }
            use_path = resolved_out;
            fd = (int)syscall(SYS_openat, AT_FDCWD, use_path, O_RDONLY | O_CLOEXEC, 0);
        }
    } else {
        snprintf(resolved_out, cap, "%s", path);
    }
    if (fd < 0) return 0;
    unsigned char magic[4] = {0};
    ssize_t n = read(fd, magic, 4);
    close(fd);
    return (n == 4 && magic[0] == 0x7f && magic[1] == 'E' && magic[2] == 'L' && magic[3] == 'F');
}

__attribute__((visibility("default")))
int execve(const char *pathname, char *const argv[], char *const envp[]) {
    pathname = remap_shell_path(pathname);
    char resolved[PATH_MAX];
    if (is_elf_file(pathname, resolved, sizeof(resolved))) {
        int argc = 0;
        while (argv && argv[argc]) argc++;
        (void)starshell_elf_load_and_exec(resolved, argc, argv, envp ? envp : environ);
    }
    orig_execve_fn real_execve = (orig_execve_fn)dlsym(RTLD_NEXT, "execve");
    return real_execve ? real_execve(pathname, argv, envp) : -1;
}

__attribute__((visibility("default")))
int execv(const char *pathname, char *const argv[]) {
    return execve(pathname, argv, environ);
}

__attribute__((visibility("default")))
int execvp(const char *file, char *const argv[]) {
    if (!file) { errno = ENOENT; return -1; }
    if (strchr(file, '/')) return execve(file, argv, environ);
    const char *path_env = getenv("PATH");
    if (!path_env) path_env = "/bin:/usr/bin";
    char *copy = strdup(path_env);
    if (!copy) { errno = ENOMEM; return -1; }
    char cand[PATH_MAX];
    char resolved[PATH_MAX];
    for (char *p = strtok(copy, ":"); p; p = strtok(NULL, ":")) {
        snprintf(cand, sizeof(cand), "%s/%s", p, file);
        if (is_elf_file(cand, resolved, sizeof(resolved))) {
            free(copy);
            return execve(resolved, argv, environ);
        }
    }
    free(copy);
    errno = ENOENT;
    return -1;
}

__attribute__((visibility("default")))
int execvpe(const char *file, char *const argv[], char *const envp[]) {
    if (!file) { errno = ENOENT; return -1; }
    if (strchr(file, '/')) return execve(file, argv, envp);
    const char *path_env = getenv("PATH");
    if (!path_env) path_env = "/bin:/usr/bin";
    char *copy = strdup(path_env);
    if (!copy) { errno = ENOMEM; return -1; }
    char cand[PATH_MAX];
    char resolved[PATH_MAX];
    for (char *p = strtok(copy, ":"); p; p = strtok(NULL, ":")) {
        snprintf(cand, sizeof(cand), "%s/%s", p, file);
        if (is_elf_file(cand, resolved, sizeof(resolved))) {
            free(copy);
            return execve(resolved, argv, envp);
        }
    }
    free(copy);
    errno = ENOENT;
    return -1;
}

static int build_va_argv(const char *arg0, va_list ap, char ***argv_out, char ***envp_out, int has_envp) {
    size_t cap = 16, n = 0;
    char **argv = (char **)malloc(cap * sizeof(char *));
    if (!argv) { errno = ENOMEM; return -1; }
    argv[n++] = (char *)arg0;
    while (1) {
        char *a = va_arg(ap, char *);
        if (n + 1 >= cap) {
            cap *= 2;
            char **tmp = (char **)realloc(argv, cap * sizeof(char *));
            if (!tmp) { free(argv); errno = ENOMEM; return -1; }
            argv = tmp;
        }
        argv[n++] = a;
        if (!a) break;
    }
    *argv_out = argv;
    if (has_envp && envp_out) {
        *envp_out = va_arg(ap, char **);
    }
    return 0;
}

__attribute__((visibility("default")))
int execl(const char *pathname, const char *arg, ...) {
    char **argv = NULL;
    va_list ap;
    va_start(ap, arg);
    int rc = build_va_argv(arg, ap, &argv, NULL, 0);
    va_end(ap);
    if (rc != 0) return -1;
    int ret = execve(pathname, argv, environ);
    int saved = errno;
    free(argv);
    errno = saved;
    return ret;
}

__attribute__((visibility("default")))
int execlp(const char *file, const char *arg, ...) {
    char **argv = NULL;
    va_list ap;
    va_start(ap, arg);
    int rc = build_va_argv(arg, ap, &argv, NULL, 0);
    va_end(ap);
    if (rc != 0) return -1;
    int ret = execvp(file, argv);
    int saved = errno;
    free(argv);
    errno = saved;
    return ret;
}

__attribute__((visibility("default")))
int execle(const char *pathname, const char *arg, ...) {
    char **argv = NULL;
    char **envp = NULL;
    va_list ap;
    va_start(ap, arg);
    int rc = build_va_argv(arg, ap, &argv, &envp, 1);
    va_end(ap);
    if (rc != 0) return -1;
    int ret = execve(pathname, argv, envp ? envp : environ);
    int saved = errno;
    free(argv);
    errno = saved;
    return ret;
}

__attribute__((visibility("default")))
int posix_spawn(pid_t *pid, const char *path,
                const posix_spawn_file_actions_t *file_actions,
                const posix_spawnattr_t *attrp,
                char *const argv[], char *const envp[]) {
    (void)file_actions;
    (void)attrp;
    pid_t child = fork();
    if (child < 0) return errno;
    if (child == 0) {
        execve(path, argv, envp ? envp : environ);
        _exit(127);
    }
    if (pid) *pid = child;
    return 0;
}

__attribute__((visibility("default")))
int posix_spawnp(pid_t *pid, const char *file,
                 const posix_spawn_file_actions_t *file_actions,
                 const posix_spawnattr_t *attrp,
                 char *const argv[], char *const envp[]) {
    (void)file_actions;
    (void)attrp;
    pid_t child = fork();
    if (child < 0) return errno;
    if (child == 0) {
        execvpe(file, argv, envp ? envp : environ);
        _exit(127);
    }
    if (pid) *pid = child;
    return 0;
}

static void mark_tty_fd(int fd, int on);

__attribute__((visibility("default")))
int openpty(int *amaster, int *aslave, char *name,
            const struct termios *termp, const struct winsize *winp) {
    (void)termp;
    (void)winp;
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) return -1;
    if (amaster) *amaster = sv[0];
    if (aslave) *aslave = sv[1];
    mark_tty_fd(sv[0], 1);
    mark_tty_fd(sv[1], 1);
    if (name) {
        static int g_next_pts = 1;
        snprintf(name, 32, "/dev/pts/%d", g_next_pts++);
    }
    return 0;
}

__attribute__((visibility("default")))
pid_t forkpty(int *amaster, char *name,
              const struct termios *termp, const struct winsize *winp) {
    int master = -1, slave = -1;
    if (openpty(&master, &slave, name, termp, winp) != 0) return -1;
    pid_t pid = fork();
    if (pid < 0) {
        close(master);
        close(slave);
        return -1;
    }
    if (pid == 0) {
        close(master);
        setsid();
        dup2(slave, STDIN_FILENO);
        dup2(slave, STDOUT_FILENO);
        dup2(slave, STDERR_FILENO);
        if (slave > STDERR_FILENO) close(slave);
        return 0;
    }
    close(slave);
    if (amaster) *amaster = master;
    return pid;
}

/*
 * Minimal TTY shim for glibc guests (e.g. tmux) running over SoftPTY socketpairs.
 */
#define SHIM_MAX_TTY_FDS 256
static unsigned char g_tty_fds[SHIM_MAX_TTY_FDS];
static int g_tty_pts_id[SHIM_MAX_TTY_FDS];
static int g_next_pts_id = 0;
static int g_tty_inited = 0;

static void tty_fds_init(void) {
    if (g_tty_inited) return;
    g_tty_inited = 1;
    g_tty_fds[0] = g_tty_fds[1] = g_tty_fds[2] = 1;
    g_tty_pts_id[0] = g_tty_pts_id[1] = g_tty_pts_id[2] = 0;
}

static void mark_tty_fd(int fd, int on) {
    tty_fds_init();
    if (fd >= 0 && fd < SHIM_MAX_TTY_FDS) {
        g_tty_fds[fd] = on ? 1 : 0;
        if (!on) {
            g_tty_pts_id[fd] = 0;
        } else if (fd > 2 && g_tty_pts_id[fd] == 0) {
            g_tty_pts_id[fd] = __atomic_add_fetch(&g_next_pts_id, 1, __ATOMIC_RELAXED);
        }
    }
}

static int pts_id_for_fd(int fd) {
    tty_fds_init();
    if (fd >= 0 && fd < SHIM_MAX_TTY_FDS) {
        return g_tty_pts_id[fd];
    }
    return 0;
}

static int is_anon_unix_socketpair(int fd) {
    if (fd < 0) return 0;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISSOCK(st.st_mode)) return 0;
    struct sockaddr_un local, peer;
    socklen_t llen = sizeof(local), plen = sizeof(peer);
    if (getsockname(fd, (struct sockaddr *)&local, &llen) != 0) return 0;
    if (local.sun_family != AF_UNIX || llen > sizeof(sa_family_t)) return 0;
    if (getpeername(fd, (struct sockaddr *)&peer, &plen) != 0) return 0;
    if (peer.sun_family != AF_UNIX || plen > sizeof(sa_family_t)) return 0;
    return 1;
}

static int is_stdio_fd(int fd) {
    tty_fds_init();
    if (fd < 0) return 0;
    if (fd < SHIM_MAX_TTY_FDS && g_tty_fds[fd]) return 1;
    if (is_anon_unix_socketpair(fd)) {
        if (fd < SHIM_MAX_TTY_FDS) g_tty_fds[fd] = 1;
        return 1;
    }
    return 0;
}

static struct termios g_glibc_termios = {
    .c_iflag = ICRNL | IXON,
    .c_oflag = OPOST | ONLCR,
    .c_cflag = CS8 | CREAD | CLOCAL,
    .c_lflag = ISIG | ICANON | ECHO | ECHOE | ECHOK | IEXTEN,
};

static const char *remap_sys_path(const char *path, char *buf, size_t cap) {
    if (!path) return NULL;
    if (strcmp(path, "/etc/resolv.conf") == 0 || strcmp(path, "/etc/hosts") == 0 ||
        strcmp(path, "/etc/ssl/certs/ca-certificates.crt") == 0) {
        const char *sysroot = getenv("STARSHELL_SYSROOT");
        if (!sysroot || !*sysroot) sysroot = "/data/storage/el2/base/haps/entry/files/sysroot";
        snprintf(buf, cap, "%s%s", sysroot, path);
        return buf;
    }
    return path;
}

static int open_dev_tty_fd(void) {
    int src = -1;
    if (is_anon_unix_socketpair(STDERR_FILENO)) {
        src = STDERR_FILENO;
    } else {
        for (int i = 3; i < SHIM_MAX_TTY_FDS; i++) {
            if (is_anon_unix_socketpair(i)) {
                src = i;
                break;
            }
        }
        if (src < 0 && is_stdio_fd(STDERR_FILENO)) src = STDERR_FILENO;
    }
    if (src < 0) src = STDERR_FILENO;
    int fd = (int)syscall(SYS_fcntl, src, F_DUPFD_CLOEXEC, 0);
    if (fd >= 0) mark_tty_fd(fd, 1);
    return fd;
}

static int shim_openat_impl(int dirfd, const char *pathname, int flags, mode_t mode) {
    if (pathname && (strcmp(pathname, "/dev/tty") == 0 || strncmp(pathname, "/dev/pts/", 9) == 0)) {
        return open_dev_tty_fd();
    }
    char mapped[PATH_MAX];
    pathname = remap_sys_path(pathname, mapped, sizeof(mapped));
    long rc = syscall(SYS_openat, dirfd, pathname, flags, mode);
    if (rc < 0) { errno = (int)-rc; return -1; }
    return (int)rc;
}

__attribute__((visibility("default")))
int open(const char *pathname, int flags, ...) {
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = (mode_t)va_arg(ap, int);
        va_end(ap);
    }
    return shim_openat_impl(AT_FDCWD, pathname, flags, mode);
}

__attribute__((visibility("default")))
int open64(const char *pathname, int flags, ...) {
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = (mode_t)va_arg(ap, int);
        va_end(ap);
    }
    return shim_openat_impl(AT_FDCWD, pathname, flags, mode);
}

__attribute__((visibility("default")))
int __open_2(const char *pathname, int flags) {
    return shim_openat_impl(AT_FDCWD, pathname, flags, 0);
}

__attribute__((visibility("default")))
int __open64_2(const char *pathname, int flags) {
    return shim_openat_impl(AT_FDCWD, pathname, flags, 0);
}

__attribute__((visibility("default")))
int openat(int dirfd, const char *pathname, int flags, ...) {
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = (mode_t)va_arg(ap, int);
        va_end(ap);
    }
    return shim_openat_impl(dirfd, pathname, flags, mode);
}

__attribute__((visibility("default")))
int openat64(int dirfd, const char *pathname, int flags, ...) {
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = (mode_t)va_arg(ap, int);
        va_end(ap);
    }
    return shim_openat_impl(dirfd, pathname, flags, mode);
}

__attribute__((visibility("default")))
int __openat_2(int dirfd, const char *pathname, int flags) {
    return shim_openat_impl(dirfd, pathname, flags, 0);
}

__attribute__((visibility("default")))
int __openat64_2(int dirfd, const char *pathname, int flags) {
    return shim_openat_impl(dirfd, pathname, flags, 0);
}

__attribute__((visibility("default")))
int isatty(int fd) {
    if (is_stdio_fd(fd)) return 1;
    errno = ENOTTY;
    return 0;
}

__attribute__((visibility("default")))
int tcgetattr(int fd, struct termios *termios_p) {
    if (!termios_p) { errno = EFAULT; return -1; }
    if (is_stdio_fd(fd)) { *termios_p = g_glibc_termios; return 0; }
    errno = ENOTTY;
    return -1;
}

__attribute__((visibility("default")))
int tcsetattr(int fd, int optional_actions, const struct termios *termios_p) {
    (void)optional_actions;
    if (!termios_p) { errno = EFAULT; return -1; }
    if (is_stdio_fd(fd)) { g_glibc_termios = *termios_p; return 0; }
    errno = ENOTTY;
    return -1;
}

__attribute__((visibility("default")))
pid_t tcgetpgrp(int fd) {
    if (is_stdio_fd(fd)) return getpgrp();
    errno = ENOTTY;
    return -1;
}

__attribute__((visibility("default")))
int tcsetpgrp(int fd, pid_t pgrp) {
    (void)pgrp;
    if (is_stdio_fd(fd)) return 0;
    errno = ENOTTY;
    return -1;
}

__attribute__((visibility("default")))
char *ttyname(int fd) {
    static _Thread_local char pts_buf[32];
    if (is_stdio_fd(fd)) {
        snprintf(pts_buf, sizeof(pts_buf), "/dev/pts/%d", pts_id_for_fd(fd));
        return pts_buf;
    }
    errno = ENOTTY;
    return NULL;
}

__attribute__((visibility("default")))
int ttyname_r(int fd, char *buf, size_t buflen) {
    if (!buf) return ERANGE;
    if (is_stdio_fd(fd)) {
        char tmp[32];
        int n = snprintf(tmp, sizeof(tmp), "/dev/pts/%d", pts_id_for_fd(fd));
        if (n < 0 || (size_t)n + 1 > buflen) return ERANGE;
        memcpy(buf, tmp, (size_t)n + 1);
        return 0;
    }
    return ENOTTY;
}

__attribute__((visibility("default")))
int ioctl(int fd, unsigned long req, ...) {
    va_list ap;
    va_start(ap, req);
    void *arg = va_arg(ap, void *);
    va_end(ap);

    if (is_stdio_fd(fd)) {
        if (req == TIOCGWINSZ) {
            struct winsize *ws = (struct winsize *)arg;
            if (ws) {
                uint16_t dims[2] = {0, 0};
                const char *ws_file = getenv("STARSHELL_WINSIZE_FILE");
                if (ws_file && *ws_file) {
                    int wfd = (int)syscall(SYS_openat, AT_FDCWD, ws_file, O_RDONLY | O_CLOEXEC, 0);
                    if (wfd >= 0) {
                        if (read(wfd, dims, sizeof(dims)) != (ssize_t)sizeof(dims)) {
                            dims[0] = 0;
                            dims[1] = 0;
                        }
                        close(wfd);
                    }
                }
                const char *cols = getenv("COLUMNS");
                const char *rows = getenv("LINES");
                ws->ws_col = dims[0] ? dims[0] : (cols ? (unsigned short)atoi(cols) : 80);
                ws->ws_row = dims[1] ? dims[1] : (rows ? (unsigned short)atoi(rows) : 24);
                ws->ws_xpixel = 0;
                ws->ws_ypixel = 0;
                return 0;
            }
        } else if (req == TIOCSWINSZ) {
            return 0;
        } else if (req == TIOCGPGRP && arg) {
            *(pid_t *)arg = getpgrp();
            return 0;
        } else if (req == TIOCSPGRP) {
            return 0;
        } else if (req == 0x5401 /* TCGETS */ && arg) {
            memcpy(arg, &g_glibc_termios, 36);
            return 0;
        } else if ((req == 0x5402 /* TCSETS */ || req == 0x5403 /* TCSETSW */ ||
                    req == 0x5404 /* TCSETSF */) && arg) {
            memcpy(&g_glibc_termios, arg, 36);
            return 0;
        }
    }
    long rc = syscall(SYS_ioctl, fd, req, arg);
    if (rc < 0) { errno = (int)-rc; return -1; }
    return (int)rc;
}

__attribute__((visibility("default")))
int setfsuid(uid_t fsuid) { (void)fsuid; return (int)getuid(); }

__attribute__((visibility("default")))
int setfsgid(gid_t fsgid) { (void)fsgid; return (int)getgid(); }

__attribute__((visibility("default")))
int setuid(uid_t uid) { (void)uid; return 0; }

__attribute__((visibility("default")))
int seteuid(uid_t euid) { (void)euid; return 0; }

__attribute__((visibility("default")))
int setreuid(uid_t ruid, uid_t euid) { (void)ruid; (void)euid; return 0; }

__attribute__((visibility("default")))
int setresuid(uid_t ruid, uid_t euid, uid_t suid) { (void)ruid; (void)euid; (void)suid; return 0; }

__attribute__((visibility("default")))
int setgid(gid_t gid) { (void)gid; return 0; }

__attribute__((visibility("default")))
int setegid(gid_t egid) { (void)egid; return 0; }

__attribute__((visibility("default")))
int setregid(gid_t rgid, gid_t egid) { (void)rgid; (void)egid; return 0; }

__attribute__((visibility("default")))
int setresgid(gid_t rgid, gid_t egid, gid_t sgid) { (void)rgid; (void)egid; (void)sgid; return 0; }

#ifndef CLOSE_RANGE_CLOEXEC
#define CLOSE_RANGE_CLOEXEC (1U << 2)
#endif

__attribute__((visibility("default")))
int close_range(unsigned int first, unsigned int last, int flags) {
    DIR *d = opendir("/proc/self/fd");
    if (d) {
        int dfd = dirfd(d);
        int fds[1024];
        int nfds = 0;
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (de->d_name[0] < '0' || de->d_name[0] > '9') continue;
            unsigned int fd = (unsigned int)atoi(de->d_name);
            if ((int)fd != dfd && fd >= first && fd <= last && nfds < 1024) {
                fds[nfds++] = (int)fd;
            }
        }
        closedir(d);
        for (int i = 0; i < nfds; i++) {
            if (flags & CLOSE_RANGE_CLOEXEC) {
                int fl = fcntl(fds[i], F_GETFD);
                if (fl >= 0) fcntl(fds[i], F_SETFD, fl | FD_CLOEXEC);
            } else {
                close(fds[i]);
            }
        }
        return 0;
    }
    unsigned int hi = last < 1024 ? last : 1023;
    for (unsigned int fd = first; fd <= hi; fd++) {
        if (flags & CLOSE_RANGE_CLOEXEC) {
            int fl = fcntl((int)fd, F_GETFD);
            if (fl >= 0) fcntl((int)fd, F_SETFD, fl | FD_CLOEXEC);
        } else {
            close((int)fd);
        }
    }
    return 0;
}

__attribute__((visibility("default")))
void closefrom(int lowfd) {
    if (lowfd < 0) lowfd = 0;
    (void)close_range((unsigned int)lowfd, ~0U, 0);
}

struct crash_lookup {
    uintptr_t pc;
    uintptr_t lr;
    const char *pc_mod;
    uintptr_t pc_off;
    const char *lr_mod;
    uintptr_t lr_off;
};

static int crash_phdr_cb(struct dl_phdr_info *info, size_t size, void *data) {
    (void)size;
    struct crash_lookup *cl = (struct crash_lookup *)data;
    const char *name = (info->dlpi_name && info->dlpi_name[0]) ? info->dlpi_name : "main(tmux)";
    for (ElfW(Half) i = 0; i < info->dlpi_phnum; i++) {
        if (info->dlpi_phdr[i].p_type != PT_LOAD) continue;
        uintptr_t start = (uintptr_t)info->dlpi_addr + info->dlpi_phdr[i].p_vaddr;
        uintptr_t end = start + info->dlpi_phdr[i].p_memsz;
        if (!cl->pc_mod && cl->pc >= start && cl->pc < end) {
            cl->pc_mod = name;
            cl->pc_off = cl->pc - (uintptr_t)info->dlpi_addr;
        }
        if (!cl->lr_mod && cl->lr >= start && cl->lr < end) {
            cl->lr_mod = name;
            cl->lr_off = cl->lr - (uintptr_t)info->dlpi_addr;
        }
    }
    return (cl->pc_mod && cl->lr_mod) ? 1 : 0;
}

static void starshell_segv_handler(int sig, siginfo_t *si, void *uctx) {
    ucontext_t *uc = (ucontext_t *)uctx;
    uintptr_t pc = uc ? (uintptr_t)uc->uc_mcontext.pc : 0;
    uintptr_t lr = uc ? (uintptr_t)uc->uc_mcontext.regs[30] : 0;
    struct crash_lookup cl = { .pc = pc, .lr = lr };
    dl_iterate_phdr(crash_phdr_cb, &cl);
    dprintf(STDERR_FILENO,
            "[SIGSEGV] addr=%p pc=0x%lx(%s+0x%lx) lr=0x%lx(%s+0x%lx)\n",
            si ? si->si_addr : NULL,
            (unsigned long)pc, cl.pc_mod ? cl.pc_mod : "?", (unsigned long)cl.pc_off,
            (unsigned long)lr, cl.lr_mod ? cl.lr_mod : "?", (unsigned long)cl.lr_off);
    signal(sig, SIG_DFL);
    raise(sig);
}

static void starshell_sigsys_handler(int sig, siginfo_t *si, void *uctx) {
    ucontext_t *uc = (ucontext_t *)uctx;
    unsigned long long x8 = uc ? (unsigned long long)uc->uc_mcontext.regs[8] : 0ULL;
    unsigned long long x0 = uc ? (unsigned long long)uc->uc_mcontext.regs[0] : 0ULL;
    unsigned long long pc = uc ? (unsigned long long)uc->uc_mcontext.pc : 0ULL;
    unsigned long long lr = uc ? (unsigned long long)uc->uc_mcontext.regs[30] : 0ULL;
    int sysno = si ? si->si_syscall : -1;
    dprintf(STDERR_FILENO,
            "[SIGSYS] syscall=%d x8=%llu x0=0x%llx pc=0x%llx lr=0x%llx\n",
            sysno, x8, x0, pc, lr);
    signal(sig, SIG_DFL);
    raise(sig);
}

__attribute__((constructor))
static void starshell_crash_dbg_init(void) {
    if (!getenv("STARSHELL_CRASH_DBG")) return;
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = starshell_segv_handler;
    sa.sa_flags = SA_SIGINFO | SA_RESETHAND;
    sigaction(SIGSEGV, &sa, NULL);

    struct sigaction sys_sa;
    memset(&sys_sa, 0, sizeof(sys_sa));
    sys_sa.sa_sigaction = starshell_sigsys_handler;
    sys_sa.sa_flags = SA_SIGINFO | SA_RESETHAND;
    sigaction(SIGSYS, &sys_sa, NULL);
}
#endif
