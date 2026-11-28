#include "fs_shim_internal.h"

#ifdef STARSHELL_GLIBC_EXEC
#include <stdarg.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <termios.h>

#define SHIM_MAX_TTY_FDS 256
static unsigned char g_tty_fds[SHIM_MAX_TTY_FDS];
static int g_tty_pts_id[SHIM_MAX_TTY_FDS];
static int g_next_pts_id = 0;
static int g_tty_inited = 0;
static int g_has_tty_inode = 0;
static dev_t g_tty_dev = 0;
static ino_t g_tty_ino = 0;

static struct termios g_glibc_termios = {
    .c_iflag = ICRNL | IXON,
    .c_oflag = OPOST | ONLCR,
    .c_cflag = CS8 | CREAD | CLOCAL,
    .c_lflag = ISIG | ICANON | ECHO | ECHOE | ECHOK | IEXTEN,
};

static void sync_tty_flags(const struct termios *t) {
    const char *tty_file = getenv("STARSHELL_TTY_FILE");
    if (!tty_file || !*tty_file || !t) return;
    uint32_t flags = 0;
    if (t->c_lflag & ICANON) flags |= 1u;
    if (t->c_lflag & ECHO)   flags |= 2u;
    if (t->c_lflag & ISIG)   flags |= 4u;
    if (t->c_iflag & ICRNL)  flags |= 8u;
    int tfd = (int)syscall(SYS_openat, AT_FDCWD, tty_file,
                           O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (tfd >= 0) {
        (void)write(tfd, &flags, sizeof(flags));
        close(tfd);
    }
}

static void tty_fds_init(void) {
    if (g_tty_inited) return;
    g_tty_inited = 1;
    const char *env = getenv("STARSHELL_TTY_INODE");
    if (env && *env) {
        unsigned long long d = 0, i = 0;
        if (sscanf(env, "%llu:%llu", &d, &i) == 2) {
            g_tty_dev = (dev_t)d;
            g_tty_ino = (ino_t)i;
            g_has_tty_inode = 1;
        }
    }
}

void starshell_mark_tty_fd(int fd, int on) {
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
    return (fd >= 0 && fd < SHIM_MAX_TTY_FDS) ? g_tty_pts_id[fd] : 0;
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
    struct stat st;
    if (fstat(fd, &st) != 0) return 0;
    if (S_ISCHR(st.st_mode)) return 1;
    if (!S_ISSOCK(st.st_mode)) return 0;
    if (fd < SHIM_MAX_TTY_FDS && g_tty_fds[fd]) return 1;
    if (g_has_tty_inode && st.st_dev == g_tty_dev && st.st_ino == g_tty_ino) return 1;
    if (!g_has_tty_inode && fd <= 2 && is_anon_unix_socketpair(fd)) return 1;
    return 0;
}

int starshell_open_dev_tty_fd(void) {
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
    if (fd >= 0) starshell_mark_tty_fd(fd, 1);
    return fd;
}

__attribute__((visibility("default")))
int openpty(int *amaster, int *aslave, char *name,
            const struct termios *termp, const struct winsize *winp) {
    (void)termp;
    (void)winp;
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) return -1;
    if (amaster) *amaster = sv[0];
    if (aslave) *aslave = sv[1];
    starshell_mark_tty_fd(sv[0], 1);
    starshell_mark_tty_fd(sv[1], 1);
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

__attribute__((visibility("default")))
int posix_openpt(int flags) {
    (void)flags;
    return starshell_open_dev_tty_fd();
}

__attribute__((visibility("default")))
int grantpt(int fd) { (void)fd; return 0; }

__attribute__((visibility("default")))
int unlockpt(int fd) { (void)fd; return 0; }

__attribute__((visibility("default")))
char *ptsname(int fd) { (void)fd; return (char *)"/dev/pts/0"; }

__attribute__((visibility("default")))
int ptsname_r(int fd, char *buf, size_t buflen) {
    (void)fd;
    if (buflen < 11) return ERANGE;
    strcpy(buf, "/dev/pts/0");
    return 0;
}

__attribute__((visibility("default")))
int isatty(int fd) {
    if (is_stdio_fd(fd)) return 1;
    static int (*real_isatty)(int);
    if (!real_isatty) real_isatty = (int (*)(int))dlsym(RTLD_NEXT, "isatty");
    if (real_isatty) return real_isatty(fd);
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
    if (is_stdio_fd(fd)) {
        g_glibc_termios = *termios_p;
        sync_tty_flags(&g_glibc_termios);
        return 0;
    }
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
        } else if (req == TIOCSCTTY || req == TIOCNOTTY) {
            return 0;
        } else if (req == 0x5401 /* TCGETS */ && arg) {
            memcpy(arg, &g_glibc_termios, 36);
            return 0;
        } else if ((req == 0x5402 || req == 0x5403 || req == 0x5404) && arg) {
            memcpy(&g_glibc_termios, arg, 36);
            sync_tty_flags(&g_glibc_termios);
            return 0;
        }
    }
    long rc = syscall(SYS_ioctl, fd, req, arg);
    if (rc < 0) return -1;
    return (int)rc;
}
#endif
