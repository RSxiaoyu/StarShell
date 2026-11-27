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

#include <linux/types.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sys/syscall.h>
#include <stddef.h>
#include <sys/prctl.h>

#include "../elfloader/elfloader.h"

#define STARSHELL_FILES_DIR "/data/storage/el2/base/haps/entry/files"
#define STARSHELL_SYSROOT_DIR STARSHELL_FILES_DIR "/sysroot"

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
        const char *npmrc = "/data/storage/el2/base/haps/entry/files/sysroot/etc/npmrc";
        if (access(npmrc, R_OK) != 0) {
            int nfd = open(npmrc, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
            if (nfd >= 0) {
                dprintf(nfd, "foreground-scripts=true\n");
                close(nfd);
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


/* Guest runtimes (libuv in Node, JVM, ...) issue statx as a raw syscall, which
   bypasses the path-mapping shim. Return ENOSYS so they fall back to stat(),
   which the shim does translate. */
static void install_guest_seccomp(void) {
    struct sock_filter filter[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_statx, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | (ENOSYS & SECCOMP_RET_DATA)),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    struct sock_fprog prog = {.len = (unsigned short)(sizeof(filter) / sizeof(filter[0])),
                              .filter = filter};
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) return;
    if (prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog) != 0 && getenv("STARSHELL_SECCOMP_DBG")) {
        dprintf(STDERR_FILENO, "[procmgr] seccomp install failed: %d\n", errno);
    }
}

/* Shared child-process setup for every session backend: detach, wire stdio to
   the SoftPTY socketpair, prepare the sysroot and export the guest environment.
   `shell_path` is what `SHELL` points at (recovery mksh or the rootfs bash). */
static void session_child_setup(int master_fd, uint16_t cols, uint16_t rows,
                                const char *ws_file, const char *shell_path) {
    setsid();

    if (dup2(master_fd, STDIN_FILENO) < 0 ||
        dup2(master_fd, STDOUT_FILENO) < 0 ||
        dup2(master_fd, STDERR_FILENO) < 0) {
        _exit(120);
    }
    if (master_fd > STDERR_FILENO) {
        close(master_fd);
    }

    ensure_sysroot_applets();
    (void)chdir(STARSHELL_FILES_DIR "/home");

    setenv("TERM", "xterm-256color", 1);
    setenv("COLORTERM", "truecolor", 1);
    setenv("TERMINFO_DIRS", STARSHELL_SYSROOT_DIR "/lib/terminfo:" STARSHELL_SYSROOT_DIR "/usr/share/terminfo", 1);
    setenv("STARSHELL_SYSROOT", STARSHELL_SYSROOT_DIR, 1);
    setenv("SHELL", shell_path, 1);
    setenv("HOME", STARSHELL_FILES_DIR "/home", 1);
    setenv("PWD", STARSHELL_FILES_DIR "/home", 1);
    setenv("TMPDIR", STARSHELL_FILES_DIR "/tmp", 1);
    setenv("TMUX_TMPDIR", STARSHELL_FILES_DIR "/tmp", 1);
    setenv("LOCPATH", STARSHELL_SYSROOT_DIR "/usr/lib/locale", 1);
    setenv("LANG", "C.UTF-8", 1);
    setenv("GIT_EXEC_PATH", STARSHELL_SYSROOT_DIR "/usr/lib/git-core", 1);
    setenv("GIT_TEMPLATE_DIR", STARSHELL_SYSROOT_DIR "/usr/share/git-core/templates", 1);
    setenv("GIT_SSL_CAINFO", STARSHELL_SYSROOT_DIR "/etc/ssl/certs/ca-certificates.crt", 1);
    setenv("CURL_CA_BUNDLE", STARSHELL_SYSROOT_DIR "/etc/ssl/certs/ca-certificates.crt", 1);
    setenv("DPKG_PAGER", "cat", 1);
    setenv("STARSHELL_FAKE_ROOT", "1", 1);
    setenv("PATH",
           STARSHELL_SYSROOT_DIR "/usr/bin:"
           STARSHELL_SYSROOT_DIR "/bin:"
           STARSHELL_SYSROOT_DIR "/usr/sbin:"
           STARSHELL_SYSROOT_DIR "/sbin",
           1);
    char cols_buf[16], rows_buf[16];
    snprintf(cols_buf, sizeof(cols_buf), "%u", (unsigned)cols);
    snprintf(rows_buf, sizeof(rows_buf), "%u", (unsigned)rows);
    setenv("COLUMNS", cols_buf, 1);
    setenv("LINES", rows_buf, 1);
    setenv("STARSHELL_WINSIZE_FILE", ws_file, 1);
    /* Enable the sandbox JIT toggle once for the whole guest process tree so
       V8 and other JIT runtimes never race on mprotect(PROT_EXEC). */
    syscall(SYS_prctl, 0x6a6974L, 0, 0, 0, 0);
    install_guest_seccomp();
}

/* Creates the shared winsize side-channel file consumed by the TTY shim's TIOCGWINSZ. */
static void make_winsize_file(char *out, size_t cap, uint16_t cols, uint16_t rows) {
    static unsigned int ws_seq = 0;
    snprintf(out, cap, STARSHELL_FILES_DIR "/tmp/starshell_ws_%d_%u", (int)getpid(), ++ws_seq);
    int wfd = open(out, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (wfd >= 0) {
        uint16_t dims[2] = {cols, rows};
        (void)write(wfd, dims, sizeof(dims));
        close(wfd);
    }
}

/* Parent side: make the master fd pollable and wrap it in a session handle. */
static starshell_session_t *session_parent_adopt(int master_fd, pid_t pid, uint16_t cols,
                                                 uint16_t rows, const char *ws_file) {
    int flags = fcntl(master_fd, F_GETFL, 0);
    if (flags >= 0) {
        fcntl(master_fd, F_SETFL, flags | O_NONBLOCK);
    }

    starshell_session_t *sess = calloc(1, sizeof(*sess));
    if (!sess) {
        close(master_fd);
        kill(-pid, SIGKILL);
        waitpid(pid, NULL, 0);
        return NULL;
    }
    sess->master_fd = master_fd;
    sess->child_pid = pid;
    sess->cols = cols;
    sess->rows = rows;
    snprintf(sess->winsize_file, sizeof(sess->winsize_file), "%s", ws_file);
    return sess;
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
    make_winsize_file(ws_file, sizeof(ws_file), cols, rows);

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
        session_child_setup(sv[1], cols, rows, ws_file, STARSHELL_SYSROOT_DIR "/bin/sh");
        chmod(STARSHELL_SYSROOT_DIR "/bin/sh", 0755);
        setenv("STARSHELL_RECOVERY", "1", 1);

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
    return session_parent_adopt(sv[0], pid, cols, rows, ws_file);
}

starshell_session_t *starshell_session_spawn_elf(const char *elf_path,
                                                 const char *const *argv,
                                                 uint16_t cols,
                                                 uint16_t rows) {
    if (!elf_path || !*elf_path) {
        return NULL;
    }

    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) {
        return NULL;
    }

    char ws_file[128];
    make_winsize_file(ws_file, sizeof(ws_file), cols, rows);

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
        session_child_setup(sv[1], cols, rows, ws_file, elf_path);
        /* Guest rootfs binaries load through the patched glibc + fs shim. */
        setenv("LD_LIBRARY_PATH",
               STARSHELL_SYSROOT_DIR "/lib:"
               STARSHELL_SYSROOT_DIR "/lib64:"
               STARSHELL_SYSROOT_DIR "/lib/aarch64-linux-gnu:"
               STARSHELL_SYSROOT_DIR "/lib/x86_64-linux-gnu:"
               STARSHELL_SYSROOT_DIR "/usr/lib:"
               STARSHELL_SYSROOT_DIR "/usr/lib/aarch64-linux-gnu:"
               STARSHELL_SYSROOT_DIR "/usr/lib/x86_64-linux-gnu",
               1);
        setenv("LD_PRELOAD", STARSHELL_SYSROOT_DIR "/lib/libfs_shim_glibc.so", 1);

        extern char **environ;
        char *default_argv[] = {(char *)elf_path, NULL};
        int rc = starshell_elf_load_and_exec(
            elf_path, argc > 0 ? argc : 1, argc > 0 ? (char *const *)argv : default_argv, environ);
        dprintf(STDERR_FILENO, "starshell: elfloader(%s) failed: rc=%d\r\n", elf_path, rc);
        _exit(126);
    }

    close(sv[1]);
    return session_parent_adopt(sv[0], pid, cols, rows, ws_file);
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
