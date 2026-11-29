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

#include <limits.h>

static char g_files_dir[PATH_MAX] = {0};
static char g_sysroot_dir[PATH_MAX] = {0};

void starshell_set_files_dir(const char *files_dir) {
    if (!files_dir || !*files_dir) {
        return;
    }
    snprintf(g_files_dir, sizeof(g_files_dir), "%s", files_dir);
    snprintf(g_sysroot_dir, sizeof(g_sysroot_dir), "%s/sysroot", files_dir);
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

static void ensure_sysroot_applets(const char *files_dir, const char *sysroot_dir) {
    char home_dir[PATH_MAX];
    char tmp_dir[PATH_MAX];
    char bin_dir[PATH_MAX];
    char usr_dir[PATH_MAX];
    char usr_bin[PATH_MAX];
    char sys_tmp[PATH_MAX];
    char etc_dir[PATH_MAX];
    snprintf(home_dir, sizeof(home_dir), "%s/home", files_dir);
    snprintf(tmp_dir, sizeof(tmp_dir), "%s/tmp", files_dir);
    snprintf(bin_dir, sizeof(bin_dir), "%s/bin", sysroot_dir);
    snprintf(usr_dir, sizeof(usr_dir), "%s/usr", sysroot_dir);
    snprintf(usr_bin, sizeof(usr_bin), "%s/usr/bin", sysroot_dir);
    snprintf(sys_tmp, sizeof(sys_tmp), "%s/tmp", sysroot_dir);
    snprintf(etc_dir, sizeof(etc_dir), "%s/etc", sysroot_dir);

    mkdir(home_dir, 0700);
    chmod(home_dir, 0700);
    mkdir(tmp_dir, 0700);
    chmod(tmp_dir, 0700);
    mkdir(sysroot_dir, 0755);
    mkdir(bin_dir, 0755);
    mkdir(usr_dir, 0755);
    mkdir(usr_bin, 0755);
    mkdir(sys_tmp, 0777);
    mkdir(etc_dir, 0755);
    {
        /* apt/dpkg expect these state directories to exist (normally created by postinst). */
        static const char *const subdirs[] = {
            "var",
            "var/lib",
            "var/lib/apt",
            "var/lib/apt/lists",
            "var/lib/apt/lists/partial",
            "var/cache",
            "var/cache/apt",
            "var/cache/apt/archives",
            "var/cache/apt/archives/partial",
            "var/lib/dpkg",
            "var/lib/dpkg/updates",
            "var/log",
            "var/log/apt",
            "var/tmp",
            NULL,
        };
        char dir_buf[PATH_MAX];
        for (int i = 0; subdirs[i]; i++) {
            snprintf(dir_buf, sizeof(dir_buf), "%s/%s", sysroot_dir, subdirs[i]);
            mkdir(dir_buf, 0755);
        }
    }
    {
        char cfg_path[PATH_MAX];
        snprintf(cfg_path, sizeof(cfg_path), "%s/etc/resolv.conf", sysroot_dir);
        if (access(cfg_path, R_OK) != 0) {
            int rfd = open(cfg_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
            if (rfd >= 0) {
                dprintf(rfd, "nameserver 223.5.5.5\nnameserver 8.8.8.8\n");
                close(rfd);
            }
        }
        snprintf(cfg_path, sizeof(cfg_path), "%s/etc/hosts", sysroot_dir);
        if (access(cfg_path, R_OK) != 0) {
            int hfd = open(cfg_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
            if (hfd >= 0) {
                dprintf(hfd, "127.0.0.1 localhost\n::1 localhost\n");
                close(hfd);
            }
        }
        snprintf(cfg_path, sizeof(cfg_path), "%s/etc/npmrc", sysroot_dir);
        if (access(cfg_path, R_OK) != 0) {
            int nfd = open(cfg_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
            if (nfd >= 0) {
                dprintf(nfd, "foreground-scripts=true\n");
                close(nfd);
            }
        }
        {
            char sbin_dir[PATH_MAX];
            snprintf(sbin_dir, sizeof(sbin_dir), "%s/usr/sbin", sysroot_dir);
            mkdir(sbin_dir, 0755);
            snprintf(cfg_path, sizeof(cfg_path), "%s/usr/sbin/policy-rc.d", sysroot_dir);
            if (access(cfg_path, X_OK) != 0) {
                int pfd = open(cfg_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0755);
                if (pfd >= 0) {
                    dprintf(pfd, "#!/bin/sh\nexit 101\n");
                    close(pfd);
                }
                chmod(cfg_path, 0755);
            }
        }
        char bashrc_path[PATH_MAX];
        snprintf(bashrc_path, sizeof(bashrc_path), "%s/home/.bashrc", files_dir);
        int need_osc133 = 1;
        int bfd_r = open(bashrc_path, O_RDONLY | O_CLOEXEC);
        if (bfd_r >= 0) {
            char rbuf[4096];
            ssize_t rn = read(bfd_r, rbuf, sizeof(rbuf) - 1);
            close(bfd_r);
            if (rn > 0) {
                rbuf[rn] = '\0';
                if (strstr(rbuf, "133;A") != NULL) {
                    need_osc133 = 0;
                }
            }
        }
        if (need_osc133) {
            int bfd_w = open(bashrc_path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
            if (bfd_w >= 0) {
                dprintf(bfd_w,
                        "\n# StarShell OSC 133 semantic prompt integration\n"
                        "__starshell_osc133_precmd() {\n"
                        "  printf '\\033]133;D;%%d\\007\\033]133;A\\007' \"$?\"\n"
                        "}\n"
                        "if [[ \"${PROMPT_COMMAND:-}\" != *\"__starshell_osc133_precmd\"* ]]; then\n"
                        "  PROMPT_COMMAND=\"__starshell_osc133_precmd${PROMPT_COMMAND:+; $PROMPT_COMMAND}\"\n"
                        "fi\n"
                        "if [[ \"${PS1:-}\" != *\"133;B\"* ]]; then\n"
                        "  PS1=\"${PS1:-}\\[\\033]133;B\\007\\]\"\n"
                        "fi\n"
                        "if [[ \"${PS0:-}\" != *\"133;C\"* ]]; then\n"
                        "  PS0=\"${PS0:-}\\[\\033]133;C\\007\\]\"\n"
                        "fi\n");
                close(bfd_w);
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
    char path[PATH_MAX];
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
    char tty_file[140];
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
                                const char *ws_file, const char *shell_path,
                                const char *files_dir, const char *sysroot_dir) {
    setsid();

    if (dup2(master_fd, STDIN_FILENO) < 0 ||
        dup2(master_fd, STDOUT_FILENO) < 0 ||
        dup2(master_fd, STDERR_FILENO) < 0) {
        _exit(120);
    }
    if (master_fd > STDERR_FILENO) {
        close(master_fd);
    }
    {
        struct stat tty_st;
        if (fstat(STDIN_FILENO, &tty_st) == 0) {
            char tty_id[64];
            snprintf(tty_id, sizeof(tty_id), "%llu:%llu",
                     (unsigned long long)tty_st.st_dev,
                     (unsigned long long)tty_st.st_ino);
            setenv("STARSHELL_TTY_INODE", tty_id, 1);
        }
    }

    ensure_sysroot_applets(files_dir, sysroot_dir);
    char home_buf[PATH_MAX];
    char tmp_buf[PATH_MAX];
    char buf[PATH_MAX * 2];
    snprintf(home_buf, sizeof(home_buf), "%s/home", files_dir);
    snprintf(tmp_buf, sizeof(tmp_buf), "%s/tmp", files_dir);
    (void)chdir(home_buf);

    setenv("TERM", "xterm-256color", 1);
    setenv("COLORTERM", "truecolor", 1);
    snprintf(buf, sizeof(buf), "%s/lib/terminfo:%s/usr/share/terminfo", sysroot_dir, sysroot_dir);
    setenv("TERMINFO_DIRS", buf, 1);
    setenv("STARSHELL_SYSROOT", sysroot_dir, 1);
    setenv("SHELL", shell_path, 1);
    setenv("HOME", home_buf, 1);
    setenv("PWD", home_buf, 1);
    setenv("TMPDIR", tmp_buf, 1);
    setenv("TMUX_TMPDIR", tmp_buf, 1);
    snprintf(buf, sizeof(buf), "%s/usr/lib/locale", sysroot_dir);
    setenv("LOCPATH", buf, 1);
    setenv("LANG", "C.UTF-8", 1);
    snprintf(buf, sizeof(buf), "%s/usr/lib/git-core", sysroot_dir);
    setenv("GIT_EXEC_PATH", buf, 1);
    snprintf(buf, sizeof(buf), "%s/usr/share/git-core/templates", sysroot_dir);
    setenv("GIT_TEMPLATE_DIR", buf, 1);
    snprintf(buf, sizeof(buf), "%s/etc/ssl/certs/ca-certificates.crt", sysroot_dir);
    setenv("GIT_SSL_CAINFO", buf, 1);
    setenv("CURL_CA_BUNDLE", buf, 1);
    setenv("SSL_CERT_FILE", buf, 1);
    setenv("DPKG_PAGER", "cat", 1);
    setenv("STARSHELL_FAKE_ROOT", "1", 1);
    snprintf(buf, sizeof(buf), "%s/usr/local/bin:%s/usr/bin:%s/bin:%s/usr/sbin:%s/sbin",
             sysroot_dir, sysroot_dir, sysroot_dir, sysroot_dir, sysroot_dir);
    setenv("PATH", buf, 1);
    char cols_buf[16], rows_buf[16];
    snprintf(cols_buf, sizeof(cols_buf), "%u", (unsigned)cols);
    snprintf(rows_buf, sizeof(rows_buf), "%u", (unsigned)rows);
    setenv("COLUMNS", cols_buf, 1);
    setenv("LINES", rows_buf, 1);
    setenv("STARSHELL_WINSIZE_FILE", ws_file, 1);
    {
        char tty_file[PATH_MAX];
        snprintf(tty_file, sizeof(tty_file), "%s.tty", ws_file);
        setenv("STARSHELL_TTY_FILE", tty_file, 1);
    }
    /* Enable the sandbox JIT toggle once for the whole guest process tree so
       V8 and other JIT runtimes never race on mprotect(PROT_EXEC). */
    syscall(SYS_prctl, 0x6a6974L, 0, 0, 0, 0);
    install_guest_seccomp();
}

/* Creates the shared winsize side-channel file consumed by the TTY shim's TIOCGWINSZ. */
static void make_winsize_file(const char *files_dir, char *out, size_t cap, uint16_t cols, uint16_t rows) {
    static unsigned int ws_seq = 0;
    snprintf(out, cap, "%s/tmp/starshell_ws_%d_%u", files_dir, (int)getpid(), ++ws_seq);
    int wfd = open(out, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (wfd >= 0) {
        uint16_t dims[2] = {cols, rows};
        (void)write(wfd, dims, sizeof(dims));
        close(wfd);
    }
    char tty_path[PATH_MAX];
    snprintf(tty_path, sizeof(tty_path), "%s.tty", out);
    int tfd = open(tty_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (tfd >= 0) {
        /* Default cooked mode: ICANON(1) | ECHO(2) | ISIG(4) | ICRNL(8) */
        uint32_t default_flags = 1u | 2u | 4u | 8u;
        (void)write(tfd, &default_flags, sizeof(default_flags));
        close(tfd);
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
    snprintf(sess->tty_file, sizeof(sess->tty_file), "%s.tty", ws_file);
    return sess;
}

starshell_session_t *starshell_session_spawn(const char *so_path,
                                             const char *symbol_name,
                                             const char *const *argv,
                                             uint16_t cols,
                                             uint16_t rows) {
    const char *files_dir = starshell_files_dir();
    const char *sysroot_dir = starshell_sysroot_dir();
    if (!so_path || !symbol_name || !files_dir || !sysroot_dir) {
        return NULL;
    }

    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) {
        return NULL;
    }

    char ws_file[PATH_MAX];
    make_winsize_file(files_dir, ws_file, sizeof(ws_file), cols, rows);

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
        char sh_path[PATH_MAX];
        snprintf(sh_path, sizeof(sh_path), "%s/bin/sh", sysroot_dir);
        session_child_setup(sv[1], cols, rows, ws_file, sh_path, files_dir, sysroot_dir);
        chmod(sh_path, 0755);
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
    const char *files_dir = starshell_files_dir();
    const char *sysroot_dir = starshell_sysroot_dir();
    if (!elf_path || !*elf_path || !files_dir || !sysroot_dir) {
        return NULL;
    }

    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) {
        return NULL;
    }

    char ws_file[PATH_MAX];
    make_winsize_file(files_dir, ws_file, sizeof(ws_file), cols, rows);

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
        session_child_setup(sv[1], cols, rows, ws_file, elf_path, files_dir, sysroot_dir);
        /* Guest rootfs binaries load through the isolated patched glibc + fs shim. */
        char glibc_dir[PATH_MAX];
        char ld_path[PATH_MAX * 4];
        char ld_preload[PATH_MAX];
        snprintf(glibc_dir, sizeof(glibc_dir), "%s/glibc-ohos", files_dir);
        setenv("STARSHELL_GLIBC_DIR", glibc_dir, 1);
        snprintf(ld_path, sizeof(ld_path),
                 "%s:%s/lib:%s/lib64:%s/lib/aarch64-linux-gnu:%s/lib/x86_64-linux-gnu:"
                 "%s/usr/lib:%s/usr/lib/aarch64-linux-gnu:%s/usr/lib/x86_64-linux-gnu",
                 glibc_dir, sysroot_dir, sysroot_dir, sysroot_dir, sysroot_dir,
                 sysroot_dir, sysroot_dir, sysroot_dir);
        setenv("LD_LIBRARY_PATH", ld_path, 1);
        snprintf(ld_preload, sizeof(ld_preload), "%s/libfs_shim_glibc.so", glibc_dir);
        setenv("LD_PRELOAD", ld_preload, 1);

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

static uint32_t read_tty_flags(starshell_session_t *sess) {
    uint32_t flags = 1u | 2u | 4u | 8u;
    if (!sess || !sess->tty_file[0]) return flags;
    int tfd = open(sess->tty_file, O_RDONLY | O_CLOEXEC);
    if (tfd >= 0) {
        uint32_t v = 0;
        if (read(tfd, &v, sizeof(v)) == (ssize_t)sizeof(v)) {
            flags = v;
        }
        close(tfd);
    }
    return flags;
}

/* Line-discipline control characters of the SoftPTY, using the Linux/glibc
   defaults: VINTR=0x03 (^C), VQUIT=0x1c (^\), VSUSP=0x1a (^Z), VEOF=0x04 (^D).
   The guest's termios c_cc[] lives in the guest glibc/tty shims, which only
   mirror the iflag/lflag bits into sess->tty_file; per-session custom values
   (e.g. `stty intr ^X`) are not observable here, so the standard defaults are
   what the parent side can honour.
   With ISIG set, VINTR/VQUIT/VSUSP deliver SIGINT/SIGQUIT/SIGTSTP and are
   dropped from the forwarded byte stream (they produce no output byte, yet
   still count as consumed input -- see in_after below).
   VEOF (^D) is deliberately NOT a signal and is never swallowed: bash/readline,
   the python REPL and vim/tmux implement ^D EOF handling themselves on the
   forwarded bytes. A real canonical tty turns VEOF into a zero-length read
   (temporary EOF) without closing anything; a socketpair-backed soft PTY
   cannot express that, and faking it by closing/half-closing the socket would
   kill the whole session instead of ending the current line, so the byte is
   always passed through verbatim in every mode. */
#define STARSHELL_VINTR 0x03 /* ^C  -> SIGINT when ISIG */
#define STARSHELL_VQUIT 0x1c /* ^\  -> SIGQUIT when ISIG */
#define STARSHELL_VSUSP 0x1a /* ^Z  -> SIGTSTP when ISIG */

/* Maps a line-discipline byte to the signal it triggers under ISIG, or 0 when
   the byte must be forwarded to the guest untouched (VEOF included). */
static int tty_signal_for_byte(uint8_t b) {
    switch (b) {
    case STARSHELL_VINTR:
        return SIGINT;
    case STARSHELL_VQUIT:
        return SIGQUIT;
    case STARSHELL_VSUSP:
        return SIGTSTP;
    default:
        /* VEOF (0x04) and everything else: pass through to the guest. */
        return 0;
    }
}

static int tty_signal_session(starshell_session_t *sess, int sig);

/* The contract is "never block": the master fd is O_NONBLOCK and this function
   makes at most one forward pass over the input, stopping as soon as the socket
   buffer is full. It returns the number of *input* bytes consumed (0..len), so
   the caller can keep the unconsumed tail queued and retry after POLLOUT. A
   negative return is fatal with errno set (EPIPE/ECONNRESET/EBADF/...).
   MSG_NOSIGNAL suppresses SIGPIPE when the guest side has already closed. */
ssize_t starshell_session_write(starshell_session_t *sess, const uint8_t *buf, size_t len) {
    if (!sess || sess->master_fd < 0 || !buf) {
        return -1;
    }

    uint32_t tty_flags = read_tty_flags(sess);
    int isig = (tty_flags & 4u) != 0;
    /* ICRNL is an iflag independent of ICANON (lflag): raw-mode shells such as
       readline leave ISIG on but clear ICRNL, and canonical mode must not be
       required for CR->NL translation. */
    int icrnl = (tty_flags & 8u) != 0;

    size_t pos = 0;
    size_t consumed = 0;
    if (!isig && !icrnl) {
        /* Raw mode: verbatim write, one input byte per output byte. */
        while (pos < len) {
            ssize_t n = send(sess->master_fd, buf + pos, len - pos, MSG_NOSIGNAL);
            if (n > 0) {
                pos += (size_t)n;
                consumed = pos;
            } else if (n == 0) {
                return (ssize_t)consumed; /* no progress: retry on POLLOUT */
            } else if (errno == EINTR) {
                continue;
            } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return (ssize_t)consumed;
            } else {
                return -1;
            }
        }
        return (ssize_t)consumed;
    }

    /* Cooked mode: translate a bounded chunk, flush it, repeat. Translation is
       stateless across calls, so any unconsumed tail is re-translated
       identically on the next attempt. in_after[i] is the 1-based input offset
       that produced chunk[i]: a partial write still reports exactly the input
       bytes whose translated form reached the socket. */
    uint8_t chunk[256];
    size_t in_after[256];
    while (pos < len) {
        size_t n_out = 0;
        while (pos < len && n_out < sizeof(chunk)) {
            uint8_t b = buf[pos];
            if (isig) {
                int sig = tty_signal_for_byte(b);
                if (sig != 0) {
                    tty_signal_session(sess, sig);
                    pos++;
                    continue;
                }
            }
            if (icrnl && b == '\r') {
                b = '\n';
            }
            chunk[n_out] = b;
            in_after[n_out] = pos + 1;
            n_out++;
            pos++;
        }
        size_t off = 0;
        while (off < n_out) {
            ssize_t n = send(sess->master_fd, chunk + off, n_out - off, MSG_NOSIGNAL);
            if (n > 0) {
                off += (size_t)n;
                consumed = in_after[off - 1];
            } else if (n == 0) {
                return (ssize_t)consumed;
            } else if (errno == EINTR) {
                continue;
            } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return (ssize_t)consumed;
            } else {
                return -1;
            }
        }
        consumed = pos;
    }
    return (ssize_t)consumed;
}

/* Deliver signal to every process in the shell session (because bash job control
   puts foreground children like apt/dpkg in separate process groups). */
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
   keeps the historical whole-session delivery (that is what makes apt/dpkg
   children interruptible), but SIGTSTP/SIGQUIT skip the session leader: if bash
   is stopped too, nothing can run fg/bg to resume the job (no tcsetpgrp and no
   SIGCONT recovery path in the soft PTY). */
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
    return signal_session(sess->child_pid, sig) > 0 ? 0 : -errno;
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
    if (sess->tty_file[0]) {
        unlink(sess->tty_file);
    }
    free(sess);
}
