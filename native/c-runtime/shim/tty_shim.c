#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <termios.h>
#include <unistd.h>

static int raw_openat_retry(int dirfd, const char *pathname, int flags, mode_t mode) {
    long rc;
    do {
        rc = syscall(SYS_openat, dirfd, pathname, flags, mode);
    } while (rc == -EINTR);
    if (rc < 0) {
        errno = (int)-rc;
        return -1;
    }
    return (int)rc;
}

__attribute__((visibility("default")))
int open(const char *pathname, int flags, ...) {
    if (pathname && strcmp(pathname, "/dev/tty") == 0) {
        return dup(STDERR_FILENO);
    }
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = (mode_t)va_arg(ap, int);
        va_end(ap);
    }
    return raw_openat_retry(AT_FDCWD, pathname, flags, mode);
}

__attribute__((visibility("default")))
int openat(int dirfd, const char *pathname, int flags, ...) {
    if (pathname && strcmp(pathname, "/dev/tty") == 0) {
        return dup(STDERR_FILENO);
    }
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = (mode_t)va_arg(ap, int);
        va_end(ap);
    }
    return raw_openat_retry(dirfd, pathname, flags, mode);
}

/*
 * Minimal TTY shim for bundled SoftPTY applets (mksh/toybox/dropbear).
 * Eliminates `can't find tty fd: Permission denied` when stdin/stdout/stderr
 * are backed by a SoftPTY socketpair instead of /dev/ptmx.
 */

static struct termios g_shim_termios = {
    .c_iflag = ICRNL | IXON,
    .c_oflag = OPOST | ONLCR,
    .c_cflag = CS8 | CREAD | CLOCAL,
    .c_lflag = ISIG | ICANON | ECHO | ECHOE | ECHOK | IEXTEN,
};

static int is_stdio_fd(int fd) {
    if (fd < 0) {
        return 0;
    }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        return 0;
    }
    if (S_ISCHR(st.st_mode)) {
        return 1;
    }
    if (!S_ISSOCK(st.st_mode)) {
        return 0;
    }
    return 1;
}

__attribute__((visibility("default")))
int isatty(int fd) {
    if (is_stdio_fd(fd)) {
        return 1;
    }
    errno = ENOTTY;
    return 0;
}

__attribute__((visibility("default")))
int tcgetattr(int fd, struct termios *termios_p) {
    if (!termios_p) {
        errno = EFAULT;
        return -1;
    }
    if (is_stdio_fd(fd)) {
        *termios_p = g_shim_termios;
        return 0;
    }
    errno = ENOTTY;
    return -1;
}

__attribute__((visibility("default")))
int tcsetattr(int fd, int optional_actions, const struct termios *termios_p) {
    (void)optional_actions;
    if (!termios_p) {
        errno = EFAULT;
        return -1;
    }
    if (is_stdio_fd(fd)) {
        g_shim_termios = *termios_p;
        return 0;
    }
    errno = ENOTTY;
    return -1;
}

__attribute__((visibility("default")))
pid_t tcgetpgrp(int fd) {
    if (is_stdio_fd(fd)) {
        return getpgrp();
    }
    errno = ENOTTY;
    return -1;
}

__attribute__((visibility("default")))
int tcsetpgrp(int fd, pid_t pgrp) {
    (void)pgrp;
    if (is_stdio_fd(fd)) {
        return 0;
    }
    errno = ENOTTY;
    return -1;
}

__attribute__((visibility("default")))
char *ttyname(int fd) {
    if (is_stdio_fd(fd)) {
        return "/dev/pts/0";
    }
    errno = ENOTTY;
    return NULL;
}

__attribute__((visibility("default")))
int ttyname_r(int fd, char *buf, size_t buflen) {
    if (!buf || buflen < 11) {
        return ERANGE;
    }
    if (is_stdio_fd(fd)) {
        memcpy(buf, "/dev/pts/0", 11);
        return 0;
    }
    return ENOTTY;
}

__attribute__((visibility("default")))
int ioctl(int fd, int req, ...) {
    if (is_stdio_fd(fd) && (unsigned long)req == TIOCGWINSZ) {
        va_list ap;
        va_start(ap, req);
        struct winsize *ws = va_arg(ap, struct winsize *);
        va_end(ap);
        if (ws) {
            uint16_t dims[2] = {0, 0};
            const char *ws_file = getenv("STARSHELL_WINSIZE_FILE");
            if (ws_file && *ws_file) {
                int wfd = raw_openat_retry(AT_FDCWD, ws_file, O_RDONLY | O_CLOEXEC, 0);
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
    }
    errno = ENOTTY;
    return -1;
}
