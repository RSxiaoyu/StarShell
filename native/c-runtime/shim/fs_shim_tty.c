#include "fs_shim_internal.h"

#ifdef STARSHELL_GLIBC_EXEC
#include <pthread.h>
#include <poll.h>
#include <stdarg.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <termios.h>

#include "../tty_state.h"

#ifndef TIOCGPTN
#define TIOCGPTN 0x80045430UL
#endif
#ifndef TIOCSPTLCK
#define TIOCSPTLCK 0x40045431UL
#endif
#ifndef FIONREAD
#define FIONREAD 0x541BUL
#endif

#define SHIM_MAX_TTY_FDS 256
#define SHIM_MAX_VPTY    32

struct vpty_slot {
    int active;
    int pts_id;
    int master_fd;
    int slave_fd;
    struct termios term;
    struct winsize ws;
};

static pthread_mutex_t g_vpty_lock = PTHREAD_MUTEX_INITIALIZER;
static struct vpty_slot g_vpty[SHIM_MAX_VPTY];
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
    .c_cc = {
        [VINTR] = STARSHELL_TTY_VINTR,
        [VQUIT] = STARSHELL_TTY_VQUIT,
        [VERASE] = STARSHELL_TTY_VERASE,
        [VKILL] = STARSHELL_TTY_VKILL,
        [VEOF] = STARSHELL_TTY_VEOF,
        [VSUSP] = STARSHELL_TTY_VSUSP,
    },
};

static void sync_tty_flags(const struct termios *t) {
    const char *tty_file = getenv("STARSHELL_TTY_FILE");
    if (!tty_file || !*tty_file || !t) return;
    struct starshell_tty_state st;
    memset(&st, 0, sizeof(st));
    if (t->c_lflag & ICANON) st.flags |= STARSHELL_TTY_ICANON;
    if (t->c_lflag & ECHO)   st.flags |= STARSHELL_TTY_ECHO;
    if (t->c_lflag & ISIG)   st.flags |= STARSHELL_TTY_ISIG;
    if (t->c_iflag & ICRNL)  st.flags |= STARSHELL_TTY_ICRNL;
    st.cc[0] = (uint8_t)t->c_cc[VERASE];
    st.cc[1] = (uint8_t)t->c_cc[VEOF];
    st.cc[2] = (uint8_t)t->c_cc[VINTR];
    st.cc[3] = (uint8_t)t->c_cc[VQUIT];
    st.cc[4] = (uint8_t)t->c_cc[VSUSP];
    st.cc[5] = (uint8_t)t->c_cc[VKILL];
    int tfd = (int)syscall(SYS_openat, AT_FDCWD, tty_file,
                           O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (tfd >= 0) {
        (void)write(tfd, &st, sizeof(st));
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

static void mark_tty_fd_with_pts(int fd, int on, int pts_id) {
    tty_fds_init();
    if (fd >= 0 && fd < SHIM_MAX_TTY_FDS) {
        g_tty_fds[fd] = on ? 1 : 0;
        g_tty_pts_id[fd] = on ? pts_id : 0;
    }
}

void starshell_mark_tty_fd(int fd, int on) {
    int pts_id = 0;
    if (on && fd > 2) {
        pts_id = __atomic_add_fetch(&g_next_pts_id, 1, __ATOMIC_RELAXED);
    }
    mark_tty_fd_with_pts(fd, on, pts_id);
}

static int pts_id_for_fd(int fd) {
    tty_fds_init();
    return (fd >= 0 && fd < SHIM_MAX_TTY_FDS) ? g_tty_pts_id[fd] : 0;
}

static struct vpty_slot *vpty_find_by_pts_locked(int pts_id) {
    if (pts_id <= 0) return NULL;
    for (int i = 0; i < SHIM_MAX_VPTY; i++) {
        if (g_vpty[i].active && g_vpty[i].pts_id == pts_id) {
            return &g_vpty[i];
        }
    }
    return NULL;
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
    struct stat st;
    if (fstat(fd, &st) != 0) return 0;
    if (S_ISCHR(st.st_mode)) return 1;
    if (!S_ISSOCK(st.st_mode)) return 0;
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
    if (fd >= 0) mark_tty_fd_with_pts(fd, 1, 0);
    return fd;
}

static int alloc_vpty_pair(int flags, int *master_out, int *slave_out,
                           const struct termios *termp, const struct winsize *winp) {
    int sv[2];
    int sock_type = SOCK_STREAM | ((flags & O_CLOEXEC) ? SOCK_CLOEXEC : 0);
    if (socketpair(AF_UNIX, sock_type, 0, sv) != 0) return -1;
    if (flags & O_NONBLOCK) {
        int fl = fcntl(sv[0], F_GETFL, 0);
        if (fl >= 0) fcntl(sv[0], F_SETFL, fl | O_NONBLOCK);
    }
    int pts_id = __atomic_add_fetch(&g_next_pts_id, 1, __ATOMIC_RELAXED);

    pthread_mutex_lock(&g_vpty_lock);
    struct vpty_slot *slot = NULL;
    for (int i = 0; i < SHIM_MAX_VPTY; i++) {
        if (!g_vpty[i].active) {
            slot = &g_vpty[i];
            break;
        }
    }
    if (slot) {
        slot->active = 1;
        slot->pts_id = pts_id;
        slot->master_fd = sv[0];
        slot->slave_fd = sv[1];
        slot->term = termp ? *termp : g_glibc_termios;
        if (winp) {
            slot->ws = *winp;
        } else {
            slot->ws.ws_col = 80;
            slot->ws.ws_row = 24;
            slot->ws.ws_xpixel = 0;
            slot->ws.ws_ypixel = 0;
        }
    }
    pthread_mutex_unlock(&g_vpty_lock);

    mark_tty_fd_with_pts(sv[0], 1, pts_id);
    mark_tty_fd_with_pts(sv[1], 1, pts_id);
    if (master_out) *master_out = sv[0];
    if (slave_out) *slave_out = sv[1];
    return pts_id;
}

__attribute__((visibility("default")))
int openpty(int *amaster, int *aslave, char *name,
            const struct termios *termp, const struct winsize *winp) {
    int pts_id = alloc_vpty_pair(0, amaster, aslave, termp, winp);
    if (pts_id < 0) return -1;
    if (name) {
        snprintf(name, 32, "/dev/pts/%d", pts_id);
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
    int master = -1, slave = -1;
    if (alloc_vpty_pair(flags, &master, &slave, NULL, NULL) < 0) return -1;
    return master;
}

__attribute__((visibility("default")))
int grantpt(int fd) {
    if (is_stdio_fd(fd)) return 0;
    errno = ENOTTY;
    return -1;
}

__attribute__((visibility("default")))
int unlockpt(int fd) {
    if (is_stdio_fd(fd)) return 0;
    errno = ENOTTY;
    return -1;
}

__attribute__((visibility("default")))
char *ptsname(int fd) {
    static _Thread_local char pts_buf[32];
    if (!is_stdio_fd(fd)) {
        errno = ENOTTY;
        return NULL;
    }
    snprintf(pts_buf, sizeof(pts_buf), "/dev/pts/%d", pts_id_for_fd(fd));
    return pts_buf;
}

__attribute__((visibility("default")))
int ptsname_r(int fd, char *buf, size_t buflen) {
    if (!buf) return EINVAL;
    if (!is_stdio_fd(fd)) return ENOTTY;
    char tmp[32];
    int n = snprintf(tmp, sizeof(tmp), "/dev/pts/%d", pts_id_for_fd(fd));
    if (n < 0 || (size_t)n + 1 > buflen) return ERANGE;
    memcpy(buf, tmp, (size_t)n + 1);
    return 0;
}

long starshell_tty_open_hook(const char *guest_path, int flags, mode_t mode, int *handled) {
    (void)mode;
    *handled = 0;
    if (!guest_path) return -ENOENT;
    if (strcmp(guest_path, "/dev/tty") == 0) {
        *handled = 1;
        int fd = starshell_open_dev_tty_fd();
        return fd >= 0 ? fd : -errno;
    }
    if (strcmp(guest_path, "/dev/ptmx") == 0) {
        *handled = 1;
        int fd = posix_openpt(flags);
        return fd >= 0 ? fd : -errno;
    }
    if (strncmp(guest_path, "/dev/pts/", 9) == 0) {
        *handled = 1;
        char *end = NULL;
        long pts_id = strtol(guest_path + 9, &end, 10);
        if (end == guest_path + 9 || *end != '\0' || pts_id < 0) {
            return -ENOENT;
        }
        if (pts_id == 0) {
            int fd = starshell_open_dev_tty_fd();
            return fd >= 0 ? fd : -errno;
        }
        pthread_mutex_lock(&g_vpty_lock);
        struct vpty_slot *slot = vpty_find_by_pts_locked((int)pts_id);
        int src = slot ? slot->slave_fd : -1;
        pthread_mutex_unlock(&g_vpty_lock);
        if (src < 0) return -ENOENT;
        int dup_cmd = (flags & O_CLOEXEC) ? F_DUPFD_CLOEXEC : F_DUPFD;
        int nfd = fcntl(src, dup_cmd, 0);
        if (nfd < 0) return -errno;
        mark_tty_fd_with_pts(nfd, 1, (int)pts_id);
        return nfd;
    }
    return -ENOENT;
}

void starshell_tty_close_hook(int fd) {
    if (fd >= 0 && fd < SHIM_MAX_TTY_FDS) {
        g_tty_fds[fd] = 0;
        g_tty_pts_id[fd] = 0;
    }
    pthread_mutex_lock(&g_vpty_lock);
    for (int i = 0; i < SHIM_MAX_VPTY; i++) {
        if (!g_vpty[i].active) continue;
        if (g_vpty[i].master_fd == fd) g_vpty[i].master_fd = -1;
        if (g_vpty[i].slave_fd == fd) g_vpty[i].slave_fd = -1;
        if (g_vpty[i].master_fd < 0 && g_vpty[i].slave_fd < 0) {
            g_vpty[i].active = 0;
        }
    }
    pthread_mutex_unlock(&g_vpty_lock);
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
    if (!is_stdio_fd(fd)) { errno = ENOTTY; return -1; }
    int pid = pts_id_for_fd(fd);
    if (pid > 0) {
        pthread_mutex_lock(&g_vpty_lock);
        struct vpty_slot *slot = vpty_find_by_pts_locked(pid);
        *termios_p = slot ? slot->term : g_glibc_termios;
        pthread_mutex_unlock(&g_vpty_lock);
        return 0;
    }
    *termios_p = g_glibc_termios;
    return 0;
}

__attribute__((visibility("default")))
int tcsetattr(int fd, int optional_actions, const struct termios *termios_p) {
    (void)optional_actions;
    if (!termios_p) { errno = EFAULT; return -1; }
    if (!is_stdio_fd(fd)) { errno = ENOTTY; return -1; }
    int pid = pts_id_for_fd(fd);
    if (pid > 0) {
        pthread_mutex_lock(&g_vpty_lock);
        struct vpty_slot *slot = vpty_find_by_pts_locked(pid);
        if (slot) slot->term = *termios_p;
        pthread_mutex_unlock(&g_vpty_lock);
        return 0;
    }
    g_glibc_termios = *termios_p;
    sync_tty_flags(&g_glibc_termios);
    return 0;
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

long starshell_tty_ioctl_hook(int fd, unsigned long req, void *arg, int *handled) {
    *handled = 0;
    if (req == FIONREAD) {
        return 0; /* Let kernel AF_UNIX FIONREAD handle it. */
    }
    if (!is_stdio_fd(fd)) {
        return 0;
    }
    int pid = pts_id_for_fd(fd);
    if (req == TIOCGWINSZ && arg) {
        *handled = 1;
        struct winsize *ws = (struct winsize *)arg;
        if (pid > 0) {
            pthread_mutex_lock(&g_vpty_lock);
            struct vpty_slot *slot = vpty_find_by_pts_locked(pid);
            if (slot) *ws = slot->ws;
            else { ws->ws_col = 80; ws->ws_row = 24; ws->ws_xpixel = 0; ws->ws_ypixel = 0; }
            pthread_mutex_unlock(&g_vpty_lock);
            return 0;
        }
        uint16_t dims[2] = {0, 0};
        const char *ws_file = getenv("STARSHELL_WINSIZE_FILE");
        if (ws_file && *ws_file) {
            int wfd = open(ws_file, O_RDONLY | O_CLOEXEC);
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
    if (req == TIOCSWINSZ) {
        *handled = 1;
        if (pid > 0 && arg) {
            pthread_mutex_lock(&g_vpty_lock);
            struct vpty_slot *slot = vpty_find_by_pts_locked(pid);
            if (slot) slot->ws = *(const struct winsize *)arg;
            pthread_mutex_unlock(&g_vpty_lock);
        }
        return 0;
    }
    if (req == TIOCGPGRP && arg) {
        *handled = 1;
        *(pid_t *)arg = getpgrp();
        return 0;
    }
    if (req == TIOCSPGRP || req == TIOCSCTTY || req == TIOCNOTTY || req == TIOCSPTLCK) {
        *handled = 1;
        return 0;
    }
    if (req == TIOCGPTN && arg) {
        *handled = 1;
        *(int *)arg = pid;
        return 0;
    }
    if (req == 0x5401 /* TCGETS */ && arg) {
        *handled = 1;
        return tcgetattr(fd, (struct termios *)arg) == 0 ? 0 : -errno;
    }
    if ((req == 0x5402 || req == 0x5403 || req == 0x5404) && arg) {
        *handled = 1;
        return tcsetattr(fd, 0, (const struct termios *)arg) == 0 ? 0 : -errno;
    }
    return 0;
}

/* ---- n_tty VEOF event bridge -------------------------------------------------
   A SOCK_STREAM cannot express the transient zero-length read of VEOF.  The
   host line discipline writes one byte to this event socketpair when VEOF is
   pressed on an empty canonical line; read() returns 0 once, then blocks for
   more input exactly like a real tty. */
typedef ssize_t (*shim_real_read_fn)(int, void *, size_t);

static shim_real_read_fn shim_real_read(void) {
    static shim_real_read_fn real;
    if (!real) real = (shim_real_read_fn)dlsym(RTLD_NEXT, "read");
    return real;
}

static int shim_tty_event_fd(void) {
    static int cached = -2;
    if (cached == -2) {
        const char *env = getenv("STARSHELL_TTY_EVENT_FD");
        cached = (env && *env) ? atoi(env) : -1;
    }
    return cached;
}

__attribute__((visibility("default")))
ssize_t read(int fd, void *buf, size_t count) {
    shim_real_read_fn real = shim_real_read();
    if (!real) { errno = EIO; return -1; }
    if (count == 0 || !is_stdio_fd(fd)) return real(fd, buf, count);
    if (pts_id_for_fd(fd) > 0) return real(fd, buf, count);
    if (!(g_glibc_termios.c_lflag & ICANON)) return real(fd, buf, count);
    int ev = shim_tty_event_fd();
    if (ev < 0) return real(fd, buf, count);

    int fl = fcntl(fd, F_GETFL);
    int timeout = (fl >= 0 && (fl & O_NONBLOCK)) ? 0 : -1;
    struct pollfd p[2];
    p[0].fd = fd; p[0].events = POLLIN; p[0].revents = 0;
    p[1].fd = ev; p[1].events = POLLIN; p[1].revents = 0;
    int rc;
    do { rc = poll(p, 2, timeout); } while (rc < 0 && errno == EINTR);
    if (rc < 0) return real(fd, buf, count);
    if (p[0].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL))
        return real(fd, buf, count);
    if (p[1].revents & POLLIN) {
        uint8_t token;
        (void)real(ev, &token, 1);
        return 0;
    }
    return real(fd, buf, count);
}

/* Some guests (GNU stty, libc internals) reach ioctl through hidden aliases
   that bypass the gate hook registration path. Interpose the public ioctl for
   tty fds as well; non-tty requests and unhandled tty requests go to the real
   implementation. */
typedef int (*shim_real_ioctl_fn)(int, unsigned long, ...);

__attribute__((visibility("default")))
int ioctl(int fd, unsigned long request, ...) {
    va_list ap;
    void *arg = NULL;
    va_start(ap, request);
    arg = va_arg(ap, void *);
    va_end(ap);
    int handled = 0;
    long rc = starshell_tty_ioctl_hook(fd, request, arg, &handled);
    if (handled) return (int)rc;
    static shim_real_ioctl_fn real;
    if (!real) real = (shim_real_ioctl_fn)dlsym(RTLD_NEXT, "ioctl");
    if (!real) { errno = EIO; return -1; }
    return real(fd, request, arg);
}
#endif
