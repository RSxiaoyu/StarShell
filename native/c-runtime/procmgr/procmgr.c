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
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

static void ensure_sysroot_applets(void) {
    const char *base = "/data/storage/el2/base/haps/entry/files/sysroot";
    const char *bin_dir = "/data/storage/el2/base/haps/entry/files/sysroot/bin";
    const char *usr_bin = "/data/storage/el2/base/haps/entry/files/sysroot/usr/bin";
    const char *home_dir = "/data/storage/el2/base/haps/entry/files/home";
    const char *tmp_dir = "/data/storage/el2/base/haps/entry/files/tmp";
    mkdir(home_dir, 0700);
    chmod(home_dir, 0700);
    mkdir(tmp_dir, 0700);
    chmod(tmp_dir, 0700);
    mkdir(base, 0755);
    mkdir(bin_dir, 0755);
    mkdir("/data/storage/el2/base/haps/entry/files/sysroot/usr", 0755);
    mkdir(usr_bin, 0755);
    mkdir("/data/storage/el2/base/haps/entry/files/sysroot/tmp", 0777);
    mkdir("/data/storage/el2/base/haps/entry/files/sysroot/etc", 0755);
    {
        /* apt/dpkg expect these state directories to exist (normally created by postinst). */
        static const char *const dirs[] = {
            "/data/storage/el2/base/haps/entry/files/sysroot/var",
            "/data/storage/el2/base/haps/entry/files/sysroot/var/lib",
            "/data/storage/el2/base/haps/entry/files/sysroot/var/lib/apt",
            "/data/storage/el2/base/haps/entry/files/sysroot/var/lib/apt/lists",
            "/data/storage/el2/base/haps/entry/files/sysroot/var/lib/apt/lists/partial",
            "/data/storage/el2/base/haps/entry/files/sysroot/var/cache",
            "/data/storage/el2/base/haps/entry/files/sysroot/var/cache/apt",
            "/data/storage/el2/base/haps/entry/files/sysroot/var/cache/apt/archives",
            "/data/storage/el2/base/haps/entry/files/sysroot/var/cache/apt/archives/partial",
            "/data/storage/el2/base/haps/entry/files/sysroot/var/lib/dpkg",
            "/data/storage/el2/base/haps/entry/files/sysroot/var/lib/dpkg/updates",
            "/data/storage/el2/base/haps/entry/files/sysroot/var/log",
            "/data/storage/el2/base/haps/entry/files/sysroot/var/log/apt",
            "/data/storage/el2/base/haps/entry/files/sysroot/var/tmp",
            NULL,
        };
        for (int i = 0; dirs[i]; i++) mkdir(dirs[i], 0755);
    }
    {
        const char *resolv = "/data/storage/el2/base/haps/entry/files/sysroot/etc/resolv.conf";
        if (access(resolv, R_OK) != 0) {
            int rfd = open(resolv, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
            if (rfd >= 0) {
                dprintf(rfd, "nameserver 223.5.5.5\nnameserver 8.8.8.8\n");
                close(rfd);
            }
        }
        const char *hosts = "/data/storage/el2/base/haps/entry/files/sysroot/etc/hosts";
        if (access(hosts, R_OK) != 0) {
            int hfd = open(hosts, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
            if (hfd >= 0) {
                dprintf(hfd, "127.0.0.1 localhost\n::1 localhost\n");
                close(hfd);
            }
        }
    }

    static const char *const applets[] = {
        "apt", "apt-get", "ssh", "dbclient", "ls", "cat", "grep", "ps", "env",
        "mkdir", "rm", "cp", "mv", "ln", "chmod", "touch", "head", "tail", "wc",
        "sort", "uniq", "cut", "tr", "sed", "find", "which", "uname", "id",
        "date", "sleep", "clear", "reset", "stat", "readlink", "tar", "gzip",
        "base64", "free", "df", "du", "kill", "seq", "hostname",
        "printf", "awk", "tee", "test", "[", "expr", NULL
    };
    /* P0-6: stale zero-byte applet stubs shadowed the real rootfs binaries and broke PATH
       lookups inside the guest (e.g. cat/dpkg). Remove them; toybox dispatch happens by
       basename in exec_shim and does not need placeholder files. */
    char path[256];
    struct stat st;
    for (int i = 0; applets[i]; i++) {
        snprintf(path, sizeof(path), "%s/%s", bin_dir, applets[i]);
        if (stat(path, &st) == 0 && S_ISREG(st.st_mode) && st.st_size == 0) {
            unlink(path);
        }
    }
}

typedef int (*starshell_entry_fn)(int argc, char **argv);

struct starshell_session {
    int master_fd;
    pid_t child_pid;
    uint16_t cols;
    uint16_t rows;
    char winsize_file[128];
};

int starshell_probe_fork_dlopen(const char *so_path,
                                const char *symbol_name,
                                char *out_buf,
                                size_t out_cap) {
    if (!so_path || !symbol_name || !out_buf || out_cap == 0) {
        return -EINVAL;
    }

    int pipefd[2];
    if (pipe(pipefd) != 0) {
        return -errno;
    }

    pid_t pid = fork();
    if (pid < 0) {
        int err = errno;
        close(pipefd[0]);
        close(pipefd[1]);
        return -err;
    }

    if (pid == 0) {
        close(pipefd[0]);
        if (dup2(pipefd[1], STDOUT_FILENO) < 0 || dup2(pipefd[1], STDERR_FILENO) < 0) {
            _exit(120);
        }
        close(pipefd[1]);

        void *handle = dlopen(so_path, RTLD_NOW | RTLD_LOCAL);
        if (!handle) {
            const char *dl_err = dlerror();
            dprintf(STDOUT_FILENO, "dlopen_err:%s", dl_err ? dl_err : "unknown");
            _exit(121);
        }

        dlerror();
        starshell_entry_fn entry = (starshell_entry_fn)dlsym(handle, symbol_name);
        if (!entry) {
            const char *dl_err = dlerror();
            dprintf(STDOUT_FILENO, "dlsym_err:%s", dl_err ? dl_err : "unknown");
            dlclose(handle);
            _exit(122);
        }

        char arg0[] = "starshell_hello";
        char arg1[] = "fork-dlopen-ok";
        char *argv[] = {arg0, arg1, NULL};
        int rc = entry(2, argv);
        fflush(NULL);
        _exit(rc);
    }

    close(pipefd[1]);
    size_t total = 0;
    while (total + 1 < out_cap) {
        ssize_t n = read(pipefd[0], out_buf + total, out_cap - 1 - total);
        if (n > 0) {
            total += (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            break;
        }
    }
    out_buf[total] = '\0';
    close(pipefd[0]);

    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            return -errno;
        }
    }

    if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
    }
    return -ECHILD;
}

starshell_session_t *starshell_session_spawn(const char *so_path,
                                             const char *symbol_name,
                                             const char *const *argv,
                                             uint16_t cols,
                                             uint16_t rows) {
    if (!so_path || !symbol_name) {
        return NULL;
    }

    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) {
        return NULL;
    }

    char ws_file[128];
    static unsigned int ws_seq = 0;
    snprintf(ws_file, sizeof(ws_file),
             "/data/storage/el2/base/haps/entry/files/tmp/starshell_ws_%d_%u",
             (int)getpid(), ++ws_seq);
    {
        int wfd = open(ws_file, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (wfd >= 0) {
            uint16_t dims[2] = {cols, rows};
            (void)write(wfd, dims, sizeof(dims));
            close(wfd);
        }
    }

    int argc = 0;
    if (argv) {
        while (argv[argc]) {
            argc++;
        }
    }

    pid_t pid = fork();
    if (pid < 0) {
        close(sv[0]);
        close(sv[1]);
        return NULL;
    }

    if (pid == 0) {
        close(sv[0]);
        setsid();

        if (dup2(sv[1], STDIN_FILENO) < 0 ||
            dup2(sv[1], STDOUT_FILENO) < 0 ||
            dup2(sv[1], STDERR_FILENO) < 0) {
            _exit(120);
        }
        if (sv[1] > STDERR_FILENO) {
            close(sv[1]);
        }

        ensure_sysroot_applets();
        (void)chdir("/data/storage/el2/base/haps/entry/files/home");

        setenv("TERM", "xterm-256color", 1);
        setenv("COLORTERM", "truecolor", 1);
        setenv("TERMINFO_DIRS",
               "/data/storage/el2/base/haps/entry/files/sysroot/lib/terminfo:/data/storage/el2/base/haps/entry/files/sysroot/usr/share/terminfo",
               1);
        setenv("STARSHELL_SYSROOT", "/data/storage/el2/base/haps/entry/files/sysroot", 1);
        setenv("SHELL", "/data/storage/el2/base/haps/entry/files/sysroot/bin/sh", 1);
        chmod("/data/storage/el2/base/haps/entry/files/sysroot/bin/sh", 0755);
        setenv("HOME", "/data/storage/el2/base/haps/entry/files/home", 1);
        setenv("PWD", "/data/storage/el2/base/haps/entry/files/home", 1);
        setenv("TMPDIR", "/data/storage/el2/base/haps/entry/files/tmp", 1);
        setenv("TMUX_TMPDIR", "/data/storage/el2/base/haps/entry/files/tmp", 1);
        setenv("LOCPATH", "/data/storage/el2/base/haps/entry/files/sysroot/usr/lib/locale", 1);
        setenv("LANG", "C.UTF-8", 1);
        setenv("GIT_EXEC_PATH", "/data/storage/el2/base/haps/entry/files/sysroot/usr/lib/git-core", 1);
        setenv("GIT_TEMPLATE_DIR", "/data/storage/el2/base/haps/entry/files/sysroot/usr/share/git-core/templates", 1);
        setenv("GIT_SSL_CAINFO", "/data/storage/el2/base/haps/entry/files/sysroot/etc/ssl/certs/ca-certificates.crt", 1);
        setenv("CURL_CA_BUNDLE", "/data/storage/el2/base/haps/entry/files/sysroot/etc/ssl/certs/ca-certificates.crt", 1);
        setenv("DPKG_PAGER", "cat", 1);
        setenv("STARSHELL_FAKE_ROOT", "1", 1);
        setenv("PATH",
               "/data/storage/el2/base/haps/entry/files/sysroot/usr/bin:"
               "/data/storage/el2/base/haps/entry/files/sysroot/bin:"
               "/data/storage/el2/base/haps/entry/files/sysroot/usr/sbin:"
               "/data/storage/el2/base/haps/entry/files/sysroot/sbin",
               1);
        char cols_buf[16], rows_buf[16];
        snprintf(cols_buf, sizeof(cols_buf), "%u", (unsigned)cols);
        snprintf(rows_buf, sizeof(rows_buf), "%u", (unsigned)rows);
        setenv("COLUMNS", cols_buf, 1);
        setenv("LINES", rows_buf, 1);
        setenv("STARSHELL_WINSIZE_FILE", ws_file, 1);

        void *handle = dlopen(so_path, RTLD_NOW | RTLD_LOCAL);
        if (!handle) {
            dprintf(STDERR_FILENO, "starshell: dlopen(%s) failed: %s\r\n", so_path, dlerror());
            _exit(121);
        }

        dlerror();
        starshell_entry_fn entry = (starshell_entry_fn)dlsym(handle, symbol_name);
        if (!entry) {
            dprintf(STDERR_FILENO, "starshell: dlsym(%s) failed: %s\r\n", symbol_name, dlerror());
            _exit(122);
        }

        char *default_argv[] = {(char *)symbol_name, NULL};
        int rc = entry(argc > 0 ? argc : 1, argc > 0 ? (char **)argv : default_argv);
        fflush(NULL);
        _exit(rc);
    }

    close(sv[1]);
    int flags = fcntl(sv[0], F_GETFL, 0);
    if (flags >= 0) {
        fcntl(sv[0], F_SETFL, flags | O_NONBLOCK);
    }

    starshell_session_t *sess = calloc(1, sizeof(*sess));
    if (!sess) {
        close(sv[0]);
        kill(-pid, SIGKILL);
        waitpid(pid, NULL, 0);
        return NULL;
    }
    sess->master_fd = sv[0];
    sess->child_pid = pid;
    sess->cols = cols;
    sess->rows = rows;
    snprintf(sess->winsize_file, sizeof(sess->winsize_file), "%s", ws_file);
    return sess;
}

ssize_t starshell_session_read(starshell_session_t *sess, uint8_t *buf, size_t cap) {
    if (!sess || sess->master_fd < 0 || !buf || cap == 0) {
        return -1;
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

ssize_t starshell_session_write(starshell_session_t *sess, const uint8_t *buf, size_t len) {
    if (!sess || sess->master_fd < 0 || !buf) {
        return -1;
    }
    size_t written = 0;
    while (written < len) {
        ssize_t n = write(sess->master_fd, buf + written, len - written);
        if (n > 0) {
            written += (size_t)n;
        } else if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
            continue;
        } else {
            return -1;
        }
    }
    return (ssize_t)written;
}

/* Deliver SIGWINCH to every process in the shell session (the sandbox has no real pty,
   so kernel job-control signals never reach the foreground group). */
static int winch_session(pid_t sid) {
    if (sid <= 0) return 0;
    DIR *dir = opendir("/proc");
    if (!dir) {
        kill(-sid, SIGWINCH);
        return 1;
    }
    int delivered = 0;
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
        if (kill(pid, SIGWINCH) == 0) delivered++;
    }
    closedir(dir);
    return delivered;
}

int starshell_session_resize(starshell_session_t *sess, uint16_t cols, uint16_t rows) {
    if (!sess) {
        return -EINVAL;
    }
    sess->cols = cols;
    sess->rows = rows;
    if (sess->winsize_file[0]) {
        int wfd = open(sess->winsize_file, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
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
    return kill(-sess->child_pid, sig) == 0 ? 0 : -errno;
}

int starshell_session_fd(starshell_session_t *sess) {
    return sess ? sess->master_fd : -1;
}

int starshell_session_reap(starshell_session_t *sess) {
    if (!sess || sess->child_pid <= 0) {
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
    if (sess->child_pid > 0) {
        pid_t pid = sess->child_pid;
        /* Ask the process group to exit, then reap within a bounded window. */
        kill(-pid, SIGTERM);
        int reaped = 0;
        for (int attempt = 0; attempt < 40; attempt++) {
            if (starshell_session_reap(sess)) {
                reaped = 1;
                break;
            }
            usleep(10 * 1000);
        }
        if (!reaped) {
            /* Escalate so we never leak a zombie or a stray process group. */
            kill(-pid, SIGKILL);
            int status = 0;
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
            }
            sess->child_pid = -1;
        }
    }
    if (sess->winsize_file[0]) {
        unlink(sess->winsize_file);
    }
    free(sess);
}
