#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

/*
 * Filesystem symlink compensation shim for HarmonyOS sandbox (symlink=EACCES).
 * Stores symlink target in `<linkpath>.starshell_sym` sidecar file when kernel
 * symlink() returns EACCES/EPERM, and resolves it in readlink() / readlinkat().
 */

#define SYM_SUFFIX ".starshell_sym"
#define SYM_MAGIC  "STARSHELL_SYM:"

static void ensure_parent_dirs(const char *host_path);
static void normalize_path_inplace(char *path);
static int read_sidecar_host(const char *host, char *target, size_t cap);


static const char *guest_root(void);
static const char *remap_sys_path(const char *path, char *buf, size_t cap);
static void strip_guest_root(char *path);

static const char *guest_root(void);
static int make_sidecar_path(const char *linkpath, char *out, size_t cap);
static int host_path_for_dirfd(int dirfd, const char *path, char *out, size_t cap);
static const char *guest_to_host_raw(const char *path, char *buf, size_t cap);
static int sidecar_at_host_path(const char *host, char *target, size_t cap);

static int link_create_host_path(int dirfd, const char *linkpath, char *out, size_t cap) {
    if (!linkpath) return -1;
    if (linkpath[0] == '/') {
        char mapped[PATH_MAX];
        snprintf(out, cap, "%s", remap_sys_path(linkpath, mapped, sizeof(mapped)));
        return 0;
    }
    if (dirfd != AT_FDCWD) {
        char proc[64];
        snprintf(proc, sizeof(proc), "/proc/self/fd/%d", dirfd);
        char dir[PATH_MAX];
        ssize_t n = syscall(SYS_readlinkat, AT_FDCWD, proc, dir, sizeof(dir) - 1);
        if (n > 0) {
            dir[n] = '\0';
            snprintf(out, cap, "%s/%s", dir, linkpath);
            normalize_path_inplace(out);
            return 0;
        }
    }
    char cwd[PATH_MAX];
    if (getcwd(cwd, sizeof(cwd))) {
        snprintf(out, cap, "%s/%s", cwd, linkpath);
        normalize_path_inplace(out);
        return 0;
    }
    snprintf(out, cap, "%s/%s", guest_root(), linkpath);
    normalize_path_inplace(out);
    return 0;
}

static int write_sidecar_host(const char *target, const char *host_link) {
    char sidecar[PATH_MAX];
    if (make_sidecar_path(host_link, sidecar, sizeof(sidecar)) != 0) return -1;
    ensure_parent_dirs(sidecar);
    int fd = (int)syscall(SYS_openat, AT_FDCWD, sidecar,
                          O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return -1;
    dprintf(fd, "%s%s", SYM_MAGIC, target);
    close(fd);
    return 0;
}

typedef int (*orig_symlink_fn)(const char *, const char *);
typedef int (*orig_symlinkat_fn)(const char *, int, const char *);
typedef ssize_t (*orig_readlink_fn)(const char *, char *, size_t);
typedef ssize_t (*orig_readlinkat_fn)(int, const char *, char *, size_t);

static int make_sidecar_path(const char *linkpath, char *out, size_t cap) {
    int n = snprintf(out, cap, "%s%s", linkpath, SYM_SUFFIX);
    return (n > 0 && (size_t)n < cap) ? 0 : -ENAMETOOLONG;
}

/* Build the host path of a guest path's sidecar; returns 1 when it exists. */
static int sidecar_guest_path(const char *guest, char *out, size_t cap) {
    if (!guest || !*guest) return 0;
    char host[PATH_MAX];
    const char *mapped = guest;
    if (guest[0] == '/') {
        mapped = remap_sys_path(guest, host, sizeof(host));
    } else {
        char cwd[PATH_MAX];
        if (!getcwd(cwd, sizeof(cwd))) return 0;
        snprintf(host, sizeof(host), "%s/%s", cwd, guest);
        normalize_path_inplace(host);
        mapped = host;
    }
    if (make_sidecar_path(mapped, out, cap) != 0) return 0;
    int fd = (int)syscall(SYS_openat, AT_FDCWD, out, O_RDONLY | O_CLOEXEC, 0);
    if (fd < 0) return 0;
    close(fd);
    return 1;
}

/* Read the target of a guest path's sidecar; returns 1 on success. */
static int sidecar_guest_target(const char *guest, char *target, size_t cap) {
    char sidecar[PATH_MAX];
    if (!sidecar_guest_path(guest, sidecar, sizeof(sidecar))) return 0;
    int fd = (int)syscall(SYS_openat, AT_FDCWD, sidecar, O_RDONLY | O_CLOEXEC, 0);
    if (fd < 0) return 0;
    char tmp[PATH_MAX + 32];
    ssize_t n = read(fd, tmp, sizeof(tmp) - 1);
    close(fd);
    if (n <= (ssize_t)strlen(SYM_MAGIC)) return 0;
    tmp[n] = '\0';
    if (strncmp(tmp, SYM_MAGIC, strlen(SYM_MAGIC)) != 0) return 0;
    snprintf(target, cap, "%s", tmp + strlen(SYM_MAGIC));
    return 1;
}

/* Returns 1 when guest_path refers to a sidecar symlink. */
static uint64_t sidecar_inode_for(const char *path) {
    uint64_t h = 1469598103934665603ULL;
    const char *p = path ? path : "";
    while (*p) { h ^= (uint64_t)(unsigned char)*p++; h *= 1099511628211ULL; }
    return h ? h : 1;
}

static int sidecar_guest_exists(const char *guest_path) {
    if (!guest_path || !*guest_path) return 0;
    char host[PATH_MAX];
    const char *mapped = guest_path;
    if (guest_path[0] == '/') {
        mapped = guest_to_host_raw(guest_path, host, sizeof(host));
    } else {
        char cwd[PATH_MAX];
        if (!getcwd(cwd, sizeof(cwd))) return 0;
        snprintf(host, sizeof(host), "%s/%s", cwd, guest_path);
        normalize_path_inplace(host);
        mapped = host;
    }
    char sidecar[PATH_MAX];
    if (make_sidecar_path(mapped, sidecar, sizeof(sidecar)) != 0) return 0;
    int fd = (int)syscall(SYS_openat, AT_FDCWD, sidecar, O_RDONLY | O_CLOEXEC, 0);
    if (fd < 0) return 0;
    close(fd);
    return 1;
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

static void ensure_parent_dirs(const char *host_path);
static int copy_file_host(const char *src, const char *dst);
static void normalize_path_inplace(char *path);



/* Materialize a symlink whose target is a complete regular file: the sandbox
   denies symlink(2), and some tools only accept real files (dpkg --recursive).
   Sidecars remain the only representation when the target is not there yet
   (the patched ld.so follows those). */
static int materialize_complete_link(int dirfd, const char *target,
                                     const char *linkpath) {
    char link_host[PATH_MAX];
    if (link_create_host_path(dirfd, linkpath, link_host, sizeof(link_host)) != 0) return -1;
    if (!target) return -1;
    char target_host[PATH_MAX];
    if (target[0] == '/') {
        char tmp[PATH_MAX];
        snprintf(target_host, sizeof(target_host), "%s", remap_sys_path(target, tmp, sizeof(tmp)));
    } else {
        char dir[PATH_MAX];
        snprintf(dir, sizeof(dir), "%s", link_host);
        char *slash = strrchr(dir, '/');
        if (slash) *slash = '\0';
        snprintf(target_host, sizeof(target_host), "%s/%s", dir, target);
        normalize_path_inplace(target_host);
    }
    struct stat st;
    if (syscall(SYS_newfstatat, AT_FDCWD, target_host, &st, 0) < 0) return -1;
    if (!S_ISREG(st.st_mode) || st.st_size == 0) return -1;
#if defined(__aarch64__)
    /* $SYSROOT/lib holds the patched glibc/ld.so; package-created /lib links
       must never be materialized there or they would overwrite it. */
    {
        const char *root = guest_root();
        size_t rlen = strlen(root);
        if (strncmp(link_host, root, rlen) == 0 && strncmp(link_host + rlen, "/lib/", 5) == 0) {
            return -1;
        }
    }
#endif
    long rc = syscall(SYS_linkat, AT_FDCWD, target_host, AT_FDCWD, link_host, 0);
    if (rc == 0) return 0;
    return copy_file_host(target_host, link_host) == 0 ? 0 : -1;
}

/* Lazily materialize a sidecar whose target is now complete: this keeps tools
   that only accept real files (dpkg --recursive, update-alternatives) working
   without copying half-written targets. */
static void materialize_sidecar_if_complete(int dirfd, const char *guest_path) {
    char mapped[PATH_MAX];
    const char *host = remap_sys_path(guest_path, mapped, sizeof(mapped));
    char target[PATH_MAX];
    if (read_sidecar_host(host, target, sizeof(target)) != 0) return;
    materialize_complete_link(dirfd, target, guest_path);
}

__attribute__((visibility("default")))
int symlink(const char *target, const char *linkpath) {
    orig_symlink_fn real_symlink = (orig_symlink_fn)dlsym(RTLD_NEXT, "symlink");
    if (real_symlink && real_symlink(target, linkpath) == 0) {
        return 0;
    }
    int sym_errno = errno;
    if (materialize_complete_link(AT_FDCWD, target, linkpath) == 0) return 0;
    char host_link[PATH_MAX];
    if (link_create_host_path(AT_FDCWD, linkpath, host_link, sizeof(host_link)) == 0 &&
        write_sidecar_host(target, host_link) == 0) {
        return 0;
    }
    errno = sym_errno;
    return -1;
}

__attribute__((visibility("default")))
int symlinkat(const char *target, int newdirfd, const char *linkpath) {
    orig_symlinkat_fn real_symlinkat = (orig_symlinkat_fn)dlsym(RTLD_NEXT, "symlinkat");
    if (real_symlinkat && real_symlinkat(target, newdirfd, linkpath) == 0) {
        return 0;
    }
    int sym_errno = errno;
    if (materialize_complete_link(newdirfd, target, linkpath) == 0) return 0;
    char host_link[PATH_MAX];
    if (link_create_host_path(newdirfd, linkpath, host_link, sizeof(host_link)) == 0 &&
        write_sidecar_host(target, host_link) == 0) {
        return 0;
    }
    errno = sym_errno;
    return -1;
}

__attribute__((visibility("default")))
ssize_t readlink(const char *pathname, char *buf, size_t bufsiz) {
    char mapped[PATH_MAX];
    pathname = remap_sys_path(pathname, mapped, sizeof(mapped));
    orig_readlink_fn real_readlink = (orig_readlink_fn)dlsym(RTLD_NEXT, "readlink");
    if (real_readlink) {
        ssize_t n = real_readlink(pathname, buf, bufsiz);
        if (n >= 0) {
            buf[n] = '\0';
            strip_guest_root(buf);
            return (ssize_t)strlen(buf);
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
    char mapped[PATH_MAX];
    if (dirfd == AT_FDCWD) pathname = remap_sys_path(pathname, mapped, sizeof(mapped));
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
#include <sys/statvfs.h>
#include <sys/vfs.h>
#include <sys/wait.h>
#include <sys/mman.h>
#include <termios.h>
#include <ucontext.h>
#include <sys/ucontext.h>
#include "../elfloader/elfloader.h"

extern char **environ;
static int env_has(const char *const envp[], const char *key);
static void rt_env_snapshot(void);
char **starshell_env_merge(const char *const envp[]);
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

/* Execute a #! script by loading its interpreter through the guest ELF loader. */
static int exec_script(const char *host_path, int argc, char *const argv[], char *const envp[]) {
    int fd = (int)syscall(SYS_openat, AT_FDCWD, host_path, O_RDONLY | O_CLOEXEC, 0);
    if (fd < 0) return -1;
    char line[256];
    ssize_t n = read(fd, line, sizeof(line) - 1);
    close(fd);
    if (n < 3 || line[0] != '#' || line[1] != '!') return -1;
    line[n] = '\0';
    char *p = line + 2;
    while (*p == ' ' || *p == '\t') p++;
    char *interp = p;
    while (*p && *p != ' ' && *p != '\t' && *p != '\n') p++;
    /* Remember where the interpreter token ends before terminating it: the
       optional shebang argument (e.g. "node" in "#!/usr/bin/env node") lives
       after this delimiter. */
    char *rest = p;
    int has_nl = (*rest == '\n');
    *rest = '\0';
    p = rest + 1;
    char interp_arg[256] = {0};
    if (!has_nl) {
        while (*p == ' ' || *p == '\t') p++;
        if (*p && *p != '\n') {
            char *arg_start = p;
            while (*p && *p != '\n' && *p != ' ' && *p != '\t') p++;
            int saved = *p;
            *p = '\0';
            snprintf(interp_arg, sizeof(interp_arg), "%s", arg_start);
            (void)saved;
        }
    }
    if (!interp[0]) return -1;
    char host_interp[PATH_MAX];
    const char *mapped = remap_sys_path(interp, host_interp, sizeof(host_interp));
    if (syscall(SYS_faccessat, AT_FDCWD, mapped, R_OK, 0) != 0) {
        const char *slash = strrchr(interp, '/');
        snprintf(host_interp, sizeof(host_interp), "%s/usr/bin/%s", guest_root(),
                 slash ? slash + 1 : interp);
        mapped = host_interp;
        if (syscall(SYS_faccessat, AT_FDCWD, mapped, R_OK, 0) != 0) return -1;
    }
    int new_argc = 0;
    char **new_argv = (char **)malloc(sizeof(char *) * (size_t)(argc + 4));
    if (!new_argv) return -1;
    new_argv[new_argc++] = (char *)mapped;
    if (interp_arg[0]) new_argv[new_argc++] = interp_arg;
    /* Hand the interpreter a guest path, not the host staging path: the child
       remaps guest paths itself and would otherwise double-prefix the sysroot. */
    char script_guest[PATH_MAX];
    snprintf(script_guest, sizeof(script_guest), "%s", host_path);
    strip_guest_root(script_guest);
    new_argv[new_argc++] = script_guest;
    for (int i = 1; i < argc; i++) new_argv[new_argc++] = argv[i];
    new_argv[new_argc] = NULL;
    int rc = starshell_elf_load_and_exec(mapped, new_argc, new_argv, envp);
    free(new_argv);
    return rc;
}

struct shim_dirent64 {
    uint64_t d_ino;
    int64_t d_off;
    unsigned short d_reclen;
    unsigned char d_type;
    char d_name[];
};

static void remove_tree_host(const char *path) {
    struct stat st;
    if (syscall(SYS_newfstatat, AT_FDCWD, path, &st, AT_SYMLINK_NOFOLLOW) < 0) return;
    if (S_ISDIR(st.st_mode)) {
        int fd = (int)syscall(SYS_openat, AT_FDCWD, path, O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
        if (fd >= 0) {
            char buf[8192];
            for (;;) {
                long n = syscall(SYS_getdents64, fd, buf, sizeof(buf));
                if (n <= 0) break;
                for (long off = 0; off < n;) {
                    struct shim_dirent64 *d = (struct shim_dirent64 *)(buf + off);
                    off += d->d_reclen;
                    if (strcmp(d->d_name, ".") == 0 || strcmp(d->d_name, "..") == 0) continue;
                    char child[PATH_MAX];
                    snprintf(child, sizeof(child), "%s/%s", path, d->d_name);
                    remove_tree_host(child);
                }
            }
            close(fd);
        }
        syscall(SYS_unlinkat, AT_FDCWD, path, AT_REMOVEDIR);
    } else {
        syscall(SYS_unlinkat, AT_FDCWD, path, 0);
    }
    char sidecar[PATH_MAX];
    if (make_sidecar_path(path, sidecar, sizeof(sidecar)) == 0) {
        syscall(SYS_unlinkat, AT_FDCWD, sidecar, 0);
    }
}

/* dpkg cleanup shells out to rm for .dpkg-new leftovers; directories that are really
   symlink sidecars confuse rm. Best-effort remove them and report success. */
static int dpkg_cleanup_rm(int argc, char *const argv[]) {
    if (argc < 2) return 0;
    const char *base = strrchr(argv[0] ? argv[0] : "", '/');
    base = base ? base + 1 : (argv[0] ? argv[0] : "");
    if (strcmp(base, "rm") != 0) return 0;
    int has_dpkg_new = 0;
    for (int i = 1; i < argc; i++) {
        if (argv[i] && strstr(argv[i], ".dpkg-new")) { has_dpkg_new = 1; break; }
    }
    if (!has_dpkg_new) return 0;
    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (!arg || arg[0] == '-') continue;
        if (!strstr(arg, ".dpkg-new")) continue;
        char host[PATH_MAX];
        const char *mapped = guest_to_host_raw(arg, host, sizeof(host));
        char sidecar[PATH_MAX];
        (void)sidecar;
        remove_tree_host(mapped);
    }
    return 1;
}

static int is_fake_ok_tool(const char *p) {
    if (!p) return 0;
    if (strstr(p, "/debconf/frontend") != NULL) return 1;
    const char *base = strrchr(p, '/');
    base = base ? base + 1 : p;
    static const char *const tools[] = {
        "ldconfig", "ldconfig.real", "groupadd", "useradd", "groupdel", "userdel",
        "groupmod", "usermod", "chgrp", "chown", "update-ca-certificates", "install-info",
        "addgroup", "adduser", "delgroup", "deluser",
        /* Byte-code precompilation hangs when stdout is not a TTY (see M3 notes);
           Python compiles on import, so treat the maintainer-script helpers as
           successful no-ops. */
        "py3compile", "pycompile", "py3clean", "pypy3compile",
        /* alternatives are represented by .starshell_sym sidecars; the C tool
           cannot see them, and the package real paths already exist. */
        "update-alternatives",
    };
    for (size_t i = 0; i < sizeof(tools) / sizeof(tools[0]); i++) {
        if (strcmp(base, tools[i]) == 0) return 1;
    }
    return 0;
}

__attribute__((visibility("default")))
int execve(const char *pathname, char *const argv[], char *const envp[]) {
    /* ldconfig is killed by the sandbox seccomp policy; the runtime uses LD_LIBRARY_PATH,
       so treat it as a successful no-op no matter which package (re)installed it. */
    if (is_fake_ok_tool(pathname)) _exit(0);
    {
        int argc0 = 0;
        while (argv && argv[argc0]) argc0++;
        if (dpkg_cleanup_rm(argc0, argv)) _exit(0);
    }
    pathname = remap_shell_path(pathname);
    char mapped[PATH_MAX];
    pathname = remap_sys_path(pathname, mapped, sizeof(mapped));
    char resolved[PATH_MAX];
    resolved[0] = '\0';
    int argc = 0;
    while (argv && argv[argc]) argc++;
    char *const *use_env = starshell_env_merge(envp ? envp : environ);
    if (getenv("STARSHELL_EXEC_DBG")) {
        char cwd_dbg[PATH_MAX] = {0};
        getcwd(cwd_dbg, sizeof(cwd_dbg));
        dprintf(2, "[exec cwd=%s]", cwd_dbg);
        for (int i = 0; argv && argv[i]; i++) dprintf(2, " %s", argv[i]);
        dprintf(2, "\n");
    }
    if (is_elf_file(pathname, resolved, sizeof(resolved))) {
        int rc = starshell_elf_load_and_exec(resolved, argc, argv, use_env);
        dprintf(2, "[shim] loader rc=%d errno=%d path=%s\n", rc, errno, resolved);
    } else {
        /* is_elf_file leaves resolved empty when the path is neither ELF nor a
           sidecar; executing that uninitialized path previously ran a random
           guest binary (e.g. a maintainer script with dpkg-deb arguments). */
        const char *script_path = resolved[0] ? resolved : pathname;
        int src = exec_script(script_path, argc, argv, use_env);
        if (src == 0) return 0;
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
    for (char *p = strtok(copy, ":"); p; p = strtok(NULL, ":")) {
        if (*p == '\0') continue;
        snprintf(cand, sizeof(cand), "%s/%s", p, file);
        execve(cand, argv, environ);
        if (errno != ENOENT && errno != ENOTDIR && errno != EPERM) break;
    }
    free(copy);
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
    for (char *p = strtok(copy, ":"); p; p = strtok(NULL, ":")) {
        if (*p == '\0') continue;
        snprintf(cand, sizeof(cand), "%s/%s", p, file);
        execve(cand, argv, envp);
        if (errno != ENOENT && errno != ENOTDIR && errno != EPERM) break;
    }
    free(copy);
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

struct shim_popen_entry {
    FILE *fp;
    pid_t pid;
    struct shim_popen_entry *next;
};
static struct shim_popen_entry *g_popen_list = NULL;

__attribute__((visibility("default")))
int system(const char *command) {
    if (!command) return 1;
    struct sigaction ign, old_int, old_quit;
    memset(&ign, 0, sizeof(ign));
    ign.sa_handler = SIG_IGN;
    sigaction(SIGINT, &ign, &old_int);
    sigaction(SIGQUIT, &ign, &old_quit);

    pid_t pid = fork();
    if (pid < 0) {
        sigaction(SIGINT, &old_int, NULL);
        sigaction(SIGQUIT, &old_quit, NULL);
        return -1;
    }
    if (pid == 0) {
        sigaction(SIGINT, &old_int, NULL);
        sigaction(SIGQUIT, &old_quit, NULL);
        execl("/bin/sh", "sh", "-c", command, (char *)NULL);
        _exit(127);
    }
    int status = -1;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            status = -1;
            break;
        }
    }
    sigaction(SIGINT, &old_int, NULL);
    sigaction(SIGQUIT, &old_quit, NULL);
    return status;
}

__attribute__((visibility("default")))
FILE *popen(const char *command, const char *type) {
    int reading = (type && type[0] == 'r');
    int pipefd[2];
    if (pipe(pipefd) != 0) return NULL;
    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return NULL;
    }
    if (pid == 0) {
        if (reading) {
            close(pipefd[0]);
            dup2(pipefd[1], STDOUT_FILENO);
        } else {
            close(pipefd[1]);
            dup2(pipefd[0], STDIN_FILENO);
        }
        close(pipefd[0]);
        close(pipefd[1]);
        execl("/bin/sh", "sh", "-c", command, (char *)NULL);
        _exit(127);
    }
    int keep = reading ? pipefd[0] : pipefd[1];
    close(reading ? pipefd[1] : pipefd[0]);
    FILE *fp = fdopen(keep, (type && type[0]) ? type : "r");
    if (!fp) {
        close(keep);
        return NULL;
    }
    struct shim_popen_entry *entry =
        (struct shim_popen_entry *)malloc(sizeof(struct shim_popen_entry));
    if (!entry) {
        fclose(fp);
        return NULL;
    }
    entry->fp = fp;
    entry->pid = pid;
    entry->next = g_popen_list;
    g_popen_list = entry;
    return fp;
}

__attribute__((visibility("default")))
int pclose(FILE *fp) {
    struct shim_popen_entry *prev = NULL;
    struct shim_popen_entry *cur = g_popen_list;
    pid_t pid = -1;
    while (cur) {
        if (cur->fp == fp) {
            pid = cur->pid;
            if (prev) {
                prev->next = cur->next;
            } else {
                g_popen_list = cur->next;
            }
            free(cur);
            break;
        }
        prev = cur;
        cur = cur->next;
    }
    fclose(fp);
    if (pid < 0) {
        errno = ECHILD;
        return -1;
    }
    int status = -1;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return -1;
    }
    return status;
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

/* Virtual root: guest absolute paths are rebased onto the staged Ubuntu sysroot. */
static const char *guest_root(void) {
    static char cached[PATH_MAX];
    static int ready = 0;
    if (!ready) {
        const char *sysroot = getenv("STARSHELL_SYSROOT");
        if (!sysroot || !*sysroot) sysroot = "/data/storage/el2/base/haps/entry/files/sysroot";
        snprintf(cached, sizeof(cached), "%s", sysroot);
        ready = 1;
    }
    return cached;
}

#if defined(__aarch64__)
#define GUEST_LIB_ARCH "aarch64-linux-gnu"
#else
#define GUEST_LIB_ARCH "x86_64-linux-gnu"
#endif

/* Every guest process gets the runtime environment it needs even when a package
   maintainer script is started with a sanitized environment. */
__attribute__((constructor))
static void starshell_guest_env_init(void) {
    const char *root = guest_root();
    if (!getenv("STARSHELL_SYSROOT")) setenv("STARSHELL_SYSROOT", root, 0);
    if (!getenv("PATH")) {
        setenv("PATH", "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin", 0);
    }
    if (!getenv("LD_LIBRARY_PATH")) {
        char libs[PATH_MAX * 4];
        snprintf(libs, sizeof(libs),
                 "%s/lib:%s/lib64:%s/lib/" GUEST_LIB_ARCH ":%s/usr/lib:%s/usr/lib/" GUEST_LIB_ARCH,
                 root, root, root, root, root);
        setenv("LD_LIBRARY_PATH", libs, 0);
    }
    if (!getenv("LD_PRELOAD")) {
        char preload[PATH_MAX];
        snprintf(preload, sizeof(preload), "%s/lib/libfs_shim_glibc.so", root);
        setenv("LD_PRELOAD", preload, 0);
    }
    rt_env_snapshot();
}

static int env_has(const char *const envp[], const char *key) {
    if (!envp) return 0;
    size_t key_len = strlen(key);
    for (int i = 0; envp[i]; i++) {
        if (strncmp(envp[i], key, key_len) == 0) return 1;
    }
    return 0;
}

/* Runtime-environment baseline, snapshotted once in the constructor. Guest
   programs may call clearenv() or exec with a hand-built envp (dpkg maintainer
   scripts, env -i, subprocess(env=...), npm lifecycle scripts); the snapshot
   lets every exec entry point merge these back in. */
#define RT_ENV_COUNT 6
static const char *const RT_ENV_KEYS[RT_ENV_COUNT] = {
    "STARSHELL_SYSROOT=",
    "LD_PRELOAD=",
    "LD_LIBRARY_PATH=",
    "LOCPATH=",
    "TMPDIR=",
    "SSL_CERT_FILE=",
};
static char g_rt_env[RT_ENV_COUNT][PATH_MAX * 4];
static int g_rt_env_have[RT_ENV_COUNT];

static void rt_env_snapshot(void) {
    for (int i = 0; i < RT_ENV_COUNT; i++) {
        const char *key = RT_ENV_KEYS[i];
        size_t key_len = strlen(key);
        char name[64];
        snprintf(name, sizeof(name), "%s", key);
        name[key_len - 1] = '\0';
        const char *value = getenv(name);
        g_rt_env_have[i] = (value && *value) ? 1 : 0;
        if (g_rt_env_have[i]) {
            snprintf(g_rt_env[i], sizeof(g_rt_env[i]), "%s%s", key, value);
        }
    }
}

/* Returns envp unchanged when every snapshotted variable is present, otherwise
   a new array = envp + the missing snapshotted entries. The array is leaked on
   purpose: exec consumes it and the process image is replaced. */
char **starshell_env_merge(const char *const envp[]) {
    int n = 0;
    if (envp) {
        while (envp[n]) n++;
    }
    int missing[RT_ENV_COUNT];
    int extra = 0;
    for (int i = 0; i < RT_ENV_COUNT; i++) {
        missing[i] = g_rt_env_have[i] && !env_has(envp, RT_ENV_KEYS[i]);
        extra += missing[i];
    }
    if (extra == 0) return (char **)envp;

    char **out = (char **)calloc((size_t)n + (size_t)extra + 1, sizeof(char *));
    if (!out) return (char **)envp;
    for (int i = 0; i < n; i++) out[i] = envp[i];
    int j = n;
    for (int i = 0; i < RT_ENV_COUNT; i++) {
        if (!missing[i]) continue;
        char *item = (char *)malloc(strlen(g_rt_env[i]) + 1);
        if (!item) continue;
        strcpy(item, g_rt_env[i]);
        out[j++] = item;
    }
    out[j] = NULL;
    return out;
}

static int is_passthrough_prefix(const char *path) {
    static const char *const prefixes[] = {
        "/proc", "/dev", "/sys", "/data", "/storage", "/mnt", "/system", "/vendor",
    };
    for (size_t i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); i++) {
        const char *prefix = prefixes[i];
        size_t len = strlen(prefix);
        if (strncmp(path, prefix, len) == 0) return 1;
    }
    return 0;
}

/* Read a symlink sidecar for an already host-mapped path. */
static int read_sidecar_host(const char *host_path, char *target, size_t cap) {
    char sidecar[PATH_MAX];
    if (make_sidecar_path(host_path, sidecar, sizeof(sidecar)) != 0) return -1;
    int fd = (int)syscall(SYS_openat, AT_FDCWD, sidecar, O_RDONLY | O_CLOEXEC, 0);
    if (fd < 0) return -1;
    char tmp[PATH_MAX + 32];
    ssize_t n = read(fd, tmp, sizeof(tmp) - 1);
    close(fd);
    if (n <= (ssize_t)strlen(SYM_MAGIC)) return -1;
    tmp[n] = '\0';
    if (strncmp(tmp, SYM_MAGIC, strlen(SYM_MAGIC)) != 0) return -1;
    snprintf(target, cap, "%s", tmp + strlen(SYM_MAGIC));
    return 0;
}

static void normalize_path_inplace(char *p) {
    char out[PATH_MAX];
    size_t used = 0;
    const char *s = p;
    out[0] = '\0';
    while (*s) {
        while (*s == '/') s++;
        if (!*s) break;
        const char *st = s;
        while (*s && *s != '/') s++;
        size_t len = (size_t)(s - st);
        if (len == 1 && st[0] == '.') continue;
        if (len == 2 && st[0] == '.' && st[1] == '.') {
            while (used > 0 && out[used - 1] != '/') used--;
            if (used > 0) used--;
            out[used] = '\0';
            continue;
        }
        if (used + len + 2 >= sizeof(out)) break;
        if (used == 0 || out[used - 1] != '/') out[used++] = '/';
        memcpy(out + used, st, len);
        used += len;
        out[used] = '\0';
    }
    if (used == 0) { out[0] = '/'; out[1] = '\0'; }
    snprintf(p, PATH_MAX, "%s", out);
}

/* Expand every intermediate sidecar symlink component (e.g. perl/5.38 -> 5.38.2). */
static int resolve_components_host(const char *host_abs, char *out, size_t cap) {
    if (!host_abs || host_abs[0] != '/') {
        snprintf(out, cap, "%s", host_abs ? host_abs : "");
        return 0;
    }
    char acc[PATH_MAX];
    acc[0] = '\0';
    const char *p = host_abs;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        const char *st = p;
        while (*p && *p != '/') p++;
        size_t len = (size_t)(p - st);
        if (len >= NAME_MAX) len = NAME_MAX - 1;
        char comp[NAME_MAX];
        memcpy(comp, st, len);
        comp[len] = '\0';
        char cand[PATH_MAX];
        snprintf(cand, sizeof(cand), "%s/%s", acc, comp);
        char target[PATH_MAX];
        if (read_sidecar_host(cand, target, sizeof(target)) == 0) {
            if (target[0] == '/') {
                snprintf(acc, sizeof(acc), "%s%s", guest_root(), target);
            } else {
                char dir[PATH_MAX];
                snprintf(dir, sizeof(dir), "%s", cand);
                char *slash = strrchr(dir, '/');
                if (slash) *slash = '\0';
                snprintf(acc, sizeof(acc), "%s/%s", dir, target);
            }
            normalize_path_inplace(acc);
        } else {
            snprintf(acc, sizeof(acc), "%s", cand);
            normalize_path_inplace(acc);
        }
    }
    if (acc[0] == '\0') snprintf(acc, sizeof(acc), "/");
    snprintf(out, cap, "%s", acc);
    return 0;
}

/* Prefix-only mapping (no sidecar component resolution), used for sidecar checks. */
static const char *guest_to_host_raw(const char *path, char *buf, size_t cap) {
    if (!path || path[0] != '/') return path;
    const char *root = guest_root();
    size_t root_len = strlen(root);
    if (root_len > 0 && strncmp(path, root, root_len) == 0 &&
        (path[root_len] == '/' || path[root_len] == '\0')) {
        return path;
    }
    if (is_passthrough_prefix(path)) return path;
    if (strcmp(path, "/") == 0) return root;
    snprintf(buf, cap, "%s%s", root, path);
    return buf;
}

static const char *remap_sys_path(const char *path, char *buf, size_t cap) {
    if (!path || path[0] != '/') return path;
    const char *root = guest_root();
    size_t root_len = strlen(root);
    if (root_len > 0 && strncmp(path, root, root_len) == 0 &&
        (path[root_len] == '/' || path[root_len] == '\0')) {
        return resolve_components_host(path, buf, cap) == 0 ? buf : path;
    }
    if (is_passthrough_prefix(path)) return path;
    if (strcmp(path, "/") == 0) return root;
    /* Merged-/usr compatibility: the rootfs ships /bin,/sbin,/lib,/lib64 as symlinks which
       cannot be created in the sandbox, so redirect them into /usr. */
    static const struct { const char *from; const char *to; } merged[] = {
        {"/bin/", "/usr/bin/"}, {"/sbin/", "/usr/sbin/"},
        {"/lib/", "/usr/lib/"}, {"/lib64/", "/usr/lib64/"},
    };
    char host[PATH_MAX];
    snprintf(host, sizeof(host), "%s%s", root, path);
    for (size_t i = 0; i < sizeof(merged) / sizeof(merged[0]); i++) {
        size_t from_len = strlen(merged[i].from);
        if (strncmp(path, merged[i].from, from_len) == 0) {
            snprintf(host, sizeof(host), "%s%s%s", root, merged[i].to, path + from_len);
            break;
        }
    }
    resolve_components_host(host, buf, cap);
    return buf;
}

/* Strip the host sysroot prefix when handing a path back to the guest. */
static void strip_guest_root(char *path) {
    if (!path) return;
    const char *root = guest_root();
    size_t root_len = strlen(root);
    if (root_len > 0 && strncmp(path, root, root_len) == 0 &&
        (path[root_len] == '/' || path[root_len] == '\0')) {
        memmove(path, path + root_len, strlen(path + root_len) + 1);
        if (path[0] == '\0') strcpy(path, "/");
    }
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
    if ((flags & O_CREAT) && pathname && pathname[0] == '/') {
        ensure_parent_dirs(pathname);
    }
    long rc = syscall(SYS_openat, dirfd, pathname, flags, mode);
    if (rc < 0) return -1;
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

typedef int (*mkstemp_fn)(char *);
typedef int (*mkostemp_fn)(char *, int);
typedef int (*mkstemps_fn)(char *, int);
typedef char *(*mkdtemp_fn)(char *);

/* libc-internal temp-file helpers open the path directly and bypass open(); rebase them. */
static void copy_back_template(char *guest_tmpl, const char *host_tmpl) {
    char *slash = strrchr(guest_tmpl, '/');
    const char *host_slash = strrchr(host_tmpl, '/');
    if (slash && host_slash) strcpy(slash + 1, host_slash + 1);
}

__attribute__((visibility("default")))
int mkstemp(char *tmpl) {
    char host[PATH_MAX];
    char tmp[PATH_MAX];
    snprintf(host, sizeof(host), "%s", remap_sys_path(tmpl, tmp, sizeof(tmp)));
    static mkstemp_fn real;
    if (!real) real = (mkstemp_fn)dlsym(RTLD_NEXT, "mkstemp");
    int fd = real ? real(host) : -1;
    if (fd < 0) return fd;
    copy_back_template(tmpl, host);
    return fd;
}

__attribute__((visibility("default")))
int mkostemp(char *tmpl, int flags) {
    char host[PATH_MAX];
    char tmp[PATH_MAX];
    snprintf(host, sizeof(host), "%s", remap_sys_path(tmpl, tmp, sizeof(tmp)));
    static mkostemp_fn real;
    if (!real) real = (mkostemp_fn)dlsym(RTLD_NEXT, "mkostemp");
    int fd = real ? real(host, flags) : -1;
    if (fd < 0) return fd;
    copy_back_template(tmpl, host);
    return fd;
}

__attribute__((visibility("default")))
int mkstemps(char *tmpl, int suffixlen) {
    char host[PATH_MAX];
    char tmp[PATH_MAX];
    snprintf(host, sizeof(host), "%s", remap_sys_path(tmpl, tmp, sizeof(tmp)));
    static mkstemps_fn real;
    if (!real) real = (mkstemps_fn)dlsym(RTLD_NEXT, "mkstemps");
    int fd = real ? real(host, suffixlen) : -1;
    if (fd < 0) return fd;
    copy_back_template(tmpl, host);
    return fd;
}

__attribute__((visibility("default")))
char *mkdtemp(char *tmpl) {
    char host[PATH_MAX];
    char tmp[PATH_MAX];
    snprintf(host, sizeof(host), "%s", remap_sys_path(tmpl, tmp, sizeof(tmp)));
    static mkdtemp_fn real;
    if (!real) real = (mkdtemp_fn)dlsym(RTLD_NEXT, "mkdtemp");
    if (!real || !real(host)) return NULL;
    copy_back_template(tmpl, host);
    return tmpl;
}

typedef int (*statvfs_fn)(const char *, struct statvfs *);
typedef int (*statfs_fn)(const char *, struct statfs *);

__attribute__((visibility("default")))
int statvfs(const char *path, struct statvfs *buf) {
    static statvfs_fn real;
    if (!real) real = (statvfs_fn)dlsym(RTLD_NEXT, "statvfs");
    char mapped[PATH_MAX];
    path = remap_sys_path(path, mapped, sizeof(mapped));
    return real ? real(path, buf) : -1;
}

__attribute__((visibility("default")))
int statfs(const char *path, struct statfs *buf) {
    static statfs_fn real;
    if (!real) real = (statfs_fn)dlsym(RTLD_NEXT, "statfs");
    char mapped[PATH_MAX];
    path = remap_sys_path(path, mapped, sizeof(mapped));
    return real ? real(path, buf) : -1;
}

/* ---- Fake root identity + pty/chmod shims for dpkg/apt ---- */
static int starshell_fake_root(void) {
    const char *v = getenv("STARSHELL_FAKE_ROOT");
    return v && *v && strcmp(v, "0") != 0;
}

__attribute__((visibility("default")))
uid_t getuid(void) {
    if (starshell_fake_root()) return 0;
    static uid_t (*real)(void);
    if (!real) real = (uid_t (*)(void))dlsym(RTLD_NEXT, "getuid");
    return real ? real() : (uid_t)2000;
}

__attribute__((visibility("default")))
uid_t geteuid(void) {
    if (starshell_fake_root()) return 0;
    static uid_t (*real)(void);
    if (!real) real = (uid_t (*)(void))dlsym(RTLD_NEXT, "geteuid");
    return real ? real() : (uid_t)2000;
}

__attribute__((visibility("default")))
gid_t getgid(void) {
    if (starshell_fake_root()) return 0;
    static gid_t (*real)(void);
    if (!real) real = (gid_t (*)(void))dlsym(RTLD_NEXT, "getgid");
    return real ? real() : (gid_t)2000;
}

__attribute__((visibility("default")))
gid_t getegid(void) {
    if (starshell_fake_root()) return 0;
    static gid_t (*real)(void);
    if (!real) real = (gid_t (*)(void))dlsym(RTLD_NEXT, "getegid");
    return real ? real() : (gid_t)2000;
}

static void fake_stat_owner(struct stat *st) {
    if (st && starshell_fake_root()) {
        st->st_uid = 0;
        st->st_gid = 0;
    }
}

typedef int (*chmod_fn)(const char *, mode_t);
typedef int (*fchmod_fn)(int, mode_t);
typedef int (*fchmodat_fn)(int, const char *, mode_t, int);

__attribute__((visibility("default")))
int chmod(const char *pathname, mode_t mode) {
    if (sidecar_guest_exists(pathname)) return 0;
    static chmod_fn real;
    if (!real) real = (chmod_fn)dlsym(RTLD_NEXT, "chmod");
    char mapped[PATH_MAX];
    pathname = remap_sys_path(pathname, mapped, sizeof(mapped));
    return real ? real(pathname, mode) : -1;
}

__attribute__((visibility("default")))
int fchmod(int fd, mode_t mode) {
    static fchmod_fn real;
    if (!real) real = (fchmod_fn)dlsym(RTLD_NEXT, "fchmod");
    return real ? real(fd, mode) : -1;
}

__attribute__((visibility("default")))
int fchmodat(int dirfd, const char *pathname, mode_t mode, int flags) {
    if (dirfd == AT_FDCWD && sidecar_guest_exists(pathname)) return 0;
    if (dirfd != AT_FDCWD) {
        char host[PATH_MAX], target[PATH_MAX];
        if (host_path_for_dirfd(dirfd, pathname, host, sizeof(host)) == 0 &&
            sidecar_at_host_path(host, target, sizeof(target))) {
            return 0;
        }
    }
    static fchmodat_fn real;
    if (!real) real = (fchmodat_fn)dlsym(RTLD_NEXT, "fchmodat");
    char mapped[PATH_MAX];
    if (dirfd == AT_FDCWD) pathname = remap_sys_path(pathname, mapped, sizeof(mapped));
    return real ? real(dirfd, pathname, mode, flags) : -1;
}

__attribute__((visibility("default")))
int chown(const char *pathname, uid_t owner, gid_t group) {
    (void)pathname; (void)owner; (void)group;
    return starshell_fake_root() ? 0 : -1;
}

__attribute__((visibility("default")))
int lchown(const char *pathname, uid_t owner, gid_t group) {
    (void)pathname; (void)owner; (void)group;
    return starshell_fake_root() ? 0 : -1;
}

__attribute__((visibility("default")))
int fchown(int fd, uid_t owner, gid_t group) {
    (void)fd; (void)owner; (void)group;
    return starshell_fake_root() ? 0 : -1;
}

__attribute__((visibility("default")))
int fchownat(int dirfd, const char *pathname, uid_t owner, gid_t group, int flags) {
    (void)dirfd; (void)pathname; (void)owner; (void)group; (void)flags;
    return starshell_fake_root() ? 0 : -1;
}

__attribute__((visibility("default")))
int posix_openpt(int flags) {
    (void)flags;
    return open_dev_tty_fd();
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
typedef int (*statx_fn)(int, const char *, int, unsigned int, struct statx *);

__attribute__((visibility("default")))


/* Resolve a (dirfd, path) pair to a host path for sidecar checks. */
static int host_path_for_dirfd(int dirfd, const char *path, char *out, size_t cap) {
    if (!path) return -1;
    if (path[0] == '/') {
        char tmp[PATH_MAX];
        snprintf(out, cap, "%s", guest_to_host_raw(path, tmp, sizeof(tmp)));
        return 0;
    }
    if (dirfd == AT_FDCWD) {
        char cwd[PATH_MAX];
        if (!getcwd(cwd, sizeof(cwd))) return -1;
        snprintf(out, cap, "%s/%s", cwd, path);
        normalize_path_inplace(out);
        return 0;
    }
    char proc[64];
    snprintf(proc, sizeof(proc), "/proc/self/fd/%d", dirfd);
    char dir[PATH_MAX];
    ssize_t n = readlink(proc, dir, sizeof(dir) - 1);
    if (n <= 0) return -1;
    dir[n] = '\0';
    snprintf(out, cap, "%s/%s", dir, path);
    normalize_path_inplace(out);
    return 0;
}

static int sidecar_at_host_path(const char *host, char *target, size_t cap) {
    return read_sidecar_host(host, target, cap) == 0;
}

typedef int (*utimensat_fn)(int, const char *, const struct timespec[2], int);
typedef int (*utimes_fn)(const char *, const struct timeval[2]);
typedef int (*futimens_fn)(int, const struct timespec[2]);

__attribute__((visibility("default")))
int utimensat(int dirfd, const char *pathname, const struct timespec times[2], int flags) {
    if (dirfd == AT_FDCWD && sidecar_guest_exists(pathname)) return 0;
    if (dirfd != AT_FDCWD) {
        char host[PATH_MAX], target[PATH_MAX];
        if (host_path_for_dirfd(dirfd, pathname, host, sizeof(host)) == 0 &&
            sidecar_at_host_path(host, target, sizeof(target))) {
            return 0;
        }
    }
    static utimensat_fn real;
    if (!real) real = (utimensat_fn)dlsym(RTLD_NEXT, "utimensat");
    char mapped[PATH_MAX];
    if (dirfd == AT_FDCWD) pathname = remap_sys_path(pathname, mapped, sizeof(mapped));
    return real ? real(dirfd, pathname, times, flags) : -1;
}

__attribute__((visibility("default")))
int utimes(const char *pathname, const struct timeval times[2]) {
    if (sidecar_guest_exists(pathname)) return 0;
    static utimes_fn real;
    if (!real) real = (utimes_fn)dlsym(RTLD_NEXT, "utimes");
    char mapped[PATH_MAX];
    pathname = remap_sys_path(pathname, mapped, sizeof(mapped));
    return real ? real(pathname, times) : -1;
}

__attribute__((visibility("default")))
int lutimes(const char *pathname, const struct timeval times[2]) {
    if (sidecar_guest_exists(pathname)) return 0;
    static utimes_fn real;
    if (!real) real = (utimes_fn)dlsym(RTLD_NEXT, "lutimes");
    char mapped[PATH_MAX];
    pathname = remap_sys_path(pathname, mapped, sizeof(mapped));
    return real ? real(pathname, times) : -1;
}

__attribute__((visibility("default")))
int futimens(int fd, const struct timespec times[2]) {
    static futimens_fn real;
    if (!real) real = (futimens_fn)dlsym(RTLD_NEXT, "futimens");
    return real ? real(fd, times) : -1;
}

static int link_operand_host(const char *path, char *out, size_t cap) {
    if (!path) return -1;
    if (path[0] == '/') {
        char tmp[PATH_MAX];
        snprintf(out, cap, "%s", remap_sys_path(path, tmp, sizeof(tmp)));
        return 0;
    }
    char cwd[PATH_MAX];
    if (!getcwd(cwd, sizeof(cwd))) return -1;
    snprintf(out, cap, "%s/%s", cwd, path);
    return 0;
}

/* Create missing parent directories for a host path (raw syscalls). */
static void ensure_parent_dirs(const char *host_path) {
    if (!host_path || host_path[0] != '/') return;
    char buf[PATH_MAX];
    snprintf(buf, sizeof(buf), "%s", host_path);
    for (char *p = buf + 1; *p; p++) {
        if (*p != '/') continue;
        *p = '\0';
        syscall(SYS_mkdirat, AT_FDCWD, buf, 0755);
        *p = '/';
    }
}

static int copy_file_host(const char *src, const char *dst) {
    int in = (int)syscall(SYS_openat, AT_FDCWD, src, O_RDONLY | O_CLOEXEC, 0);
    if (in < 0) return -1;
    ensure_parent_dirs(dst);
    int out = (int)syscall(SYS_openat, AT_FDCWD, dst, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (out < 0) { close(in); return -1; }
    char buf[65536];
    ssize_t n;
    while ((n = read(in, buf, sizeof(buf))) > 0) {
        ssize_t off = 0;
        while (off < n) {
            ssize_t w = write(out, buf + off, (size_t)(n - off));
            if (w <= 0) { close(in); close(out); errno = EIO; return -1; }
            off += w;
        }
    }
    struct stat st;
    if (fstat(in, &st) == 0) fchmod(out, st.st_mode & 07777);
    close(in);
    close(out);
    return 0;
}

__attribute__((visibility("default")))
int link(const char *oldpath, const char *newpath) {
    char src[PATH_MAX], dst[PATH_MAX];
    if (link_operand_host(oldpath, src, sizeof(src)) != 0 ||
        link_operand_host(newpath, dst, sizeof(dst)) != 0) {
        errno = ENOENT;
        return -1;
    }
    char side_target[PATH_MAX];
    if (read_sidecar_host(src, side_target, sizeof(side_target)) == 0) {
        char src_sc[PATH_MAX], dst_sc[PATH_MAX];
        if (make_sidecar_path(src, src_sc, sizeof(src_sc)) != 0 ||
            make_sidecar_path(dst, dst_sc, sizeof(dst_sc)) != 0) {
            errno = ENAMETOOLONG;
            return -1;
        }
        return copy_file_host(src_sc, dst_sc);
    }
    long rc = syscall(SYS_linkat, AT_FDCWD, src, AT_FDCWD, dst, 0);
    if (rc == 0) return 0;
    int e = errno;
    if (e == EACCES || e == EPERM || e == EXDEV || e == EOPNOTSUPP || e == EMLINK || e == ENOENT) {
        if (copy_file_host(src, dst) == 0) return 0;
    }
    errno = e;
    return -1;
}

__attribute__((visibility("default")))
int linkat(int olddirfd, const char *oldpath, int newdirfd, const char *newpath, int flags) {
    if (flags != 0) {
        static int (*real_linkat)(int, const char *, int, const char *, int);
        if (!real_linkat) real_linkat = (int (*)(int, const char *, int, const char *, int))dlsym(RTLD_NEXT, "linkat");
        return real_linkat ? real_linkat(olddirfd, oldpath, newdirfd, newpath, flags) : -1;
    }
    char src[PATH_MAX], dst[PATH_MAX];
    if (host_path_for_dirfd(olddirfd, oldpath, src, sizeof(src)) != 0 ||
        host_path_for_dirfd(newdirfd, newpath, dst, sizeof(dst)) != 0) {
        errno = ENOENT;
        return -1;
    }
    char side_target[PATH_MAX];
    if (read_sidecar_host(src, side_target, sizeof(side_target)) == 0) {
        char src_sc[PATH_MAX], dst_sc[PATH_MAX];
        if (make_sidecar_path(src, src_sc, sizeof(src_sc)) != 0 ||
            make_sidecar_path(dst, dst_sc, sizeof(dst_sc)) != 0) {
            errno = ENAMETOOLONG;
            return -1;
        }
        return copy_file_host(src_sc, dst_sc);
    }
    long rc = syscall(SYS_linkat, AT_FDCWD, src, AT_FDCWD, dst, 0);
    if (rc == 0) return 0;
    int e = errno;
    if (e == EACCES || e == EPERM || e == EXDEV || e == EOPNOTSUPP || e == EMLINK || e == ENOENT) {
        if (copy_file_host(src, dst) == 0) return 0;
    }
    errno = e;
    return -1;
}


/* HarmonyOS W^X: file-backed PROT_EXEC mappings and mprotect(PROT_EXEC) are
   denied unless the JIT toggle prctl(0x6a6974) is active. Wrap the first
   failure with the toggle and retry, so every guest JIT (V8, JVM, ...) works. */
#define STARSHELL_PRCTL_JIT 0x6a6974L

/* Enable the sandbox JIT toggle once per process and keep it on: guest runtimes
   have multiple threads, so toggling around every mprotect races with V8's
   concurrent code-space management (intermittent SIGSEGV). */
static volatile int g_jit_enabled = 0;

static void starshell_jit_enable(void) {
    if (g_jit_enabled) return;
    syscall(SYS_prctl, STARSHELL_PRCTL_JIT, 0, 0, 0, 0);
    g_jit_enabled = 1;
}

typedef void *(*shim_mmap_fn)(void *, size_t, int, int, int, off_t);
typedef int (*shim_mprotect_fn)(void *, size_t, int);

__attribute__((visibility("default")))
void *mmap(void *addr, size_t length, int prot, int flags, int fd, off_t offset) {
    static shim_mmap_fn real;
    if (!real) real = (shim_mmap_fn)dlsym(RTLD_NEXT, "mmap");
    void *p = real ? real(addr, length, prot, flags, fd, offset)
                   : (void *)syscall(SYS_mmap, addr, length, prot, flags, fd, offset);
    if (p != MAP_FAILED || (prot & PROT_EXEC) == 0) return p;
    int saved = errno;
    if (getenv("STARSHELL_JIT_DBG")) dprintf(2, "[jit] mmap prot=%x errno=%d\n", prot, saved);
    if (saved != EACCES && saved != EPERM && saved != ENOMEM && saved != EINVAL) { errno = saved; return p; }
    starshell_jit_enable();
    p = real ? real(addr, length, prot, flags, fd, offset)
             : (void *)syscall(SYS_mmap, addr, length, prot, flags, fd, offset);
    int retry_errno = errno;
    errno = (p == MAP_FAILED) ? retry_errno : saved;
    return p;
}

__attribute__((visibility("default")))
void *mmap64(void *addr, size_t length, int prot, int flags, int fd, off64_t offset) {
    return mmap(addr, length, prot, flags, fd, (off_t)offset);
}

__attribute__((visibility("default")))
int mprotect(void *addr, size_t len, int prot) {
    static shim_mprotect_fn real;
    if (!real) real = (shim_mprotect_fn)dlsym(RTLD_NEXT, "mprotect");
    int rc = real ? real(addr, len, prot)
                  : (int)syscall(SYS_mprotect, addr, len, prot);
    if (rc == 0 || (prot & PROT_EXEC) == 0) return rc;
    int saved = errno;
    if (getenv("STARSHELL_JIT_DBG")) dprintf(2, "[jit] mprotect prot=%x errno=%d\n", prot, saved);
    if (saved != EACCES && saved != EPERM && saved != ENOMEM && saved != EINVAL) { errno = saved; return rc; }
    starshell_jit_enable();
    rc = real ? real(addr, len, prot) : (int)syscall(SYS_mprotect, addr, len, prot);
    int retry_errno = errno;
    errno = rc == 0 ? saved : retry_errno;
    return rc;
}

typedef void *(*dlopen_fn)(const char *, int);

__attribute__((visibility("default")))
void *dlopen(const char *filename, int flags) {
    static dlopen_fn real;
    if (!real) real = (dlopen_fn)dlsym(RTLD_NEXT, "dlopen");
    if (!filename || filename[0] != '/') return real ? real(filename, flags) : NULL;
    char mapped[PATH_MAX];
    const char *path = remap_sys_path(filename, mapped, sizeof(mapped));
    return real ? real(path, flags) : NULL;
}

typedef int (*fstat_fn2)(int, struct stat *);

__attribute__((visibility("default")))
int stat64(const char *pathname, struct stat64 *buf) {
    return stat(pathname, (struct stat *)buf);
}

__attribute__((visibility("default")))
int lstat64(const char *pathname, struct stat64 *buf) {
    return lstat(pathname, (struct stat *)buf);
}

__attribute__((visibility("default")))
int fstatat64(int dirfd, const char *pathname, struct stat64 *buf, int flags) {
    return fstatat(dirfd, pathname, (struct stat *)buf, flags);
}

__attribute__((visibility("default")))
int fstat64(int fd, struct stat64 *buf) {
    static fstat_fn2 real;
    if (!real) real = (fstat_fn2)dlsym(RTLD_NEXT, "fstat64");
    if (!real) real = (fstat_fn2)dlsym(RTLD_NEXT, "fstat");
    return real ? real(fd, (struct stat *)buf) : -1;
}

/* Follow a chain of sidecar symlinks; fills final guest path (no sidecar). */
static int sidecar_follow(const char *guest, char *final_guest, size_t cap) {
    char cur[PATH_MAX];
    snprintf(cur, sizeof(cur), "%s", guest);
    for (int depth = 0; depth < 16; depth++) {
        char host[PATH_MAX];
        char target[PATH_MAX];
        const char *mapped = guest_to_host_raw(cur, host, sizeof(host));
        if (read_sidecar_host(mapped, target, sizeof(target)) != 0) {
            snprintf(final_guest, cap, "%s", cur);
            return 1;
        }
        char parent[PATH_MAX];
        snprintf(parent, sizeof(parent), "%s", cur);
        char *slash = strrchr(parent, '/');
        if (slash && slash != parent) *slash = '\0';
        else snprintf(parent, sizeof(parent), "/");
        if (target[0] == '/') snprintf(cur, sizeof(cur), "%s", target);
        else snprintf(cur, sizeof(cur), "%s/%s", parent, target);
        normalize_path_inplace(cur);
    }
    errno = ELOOP;
    return 0;
}

static int guest_path_to_host(const char *guest, char *host, size_t cap) {
    if (!guest) return -1;
    if (guest[0] == '/') {
        char tmp[PATH_MAX];
        const char *mapped = guest_to_host_raw(guest, tmp, sizeof(tmp));
        snprintf(host, cap, "%s", mapped);
        return 0;
    }
    char cwd[PATH_MAX];
    if (!getcwd(cwd, sizeof(cwd))) return -1;
    snprintf(host, cap, "%s/%s", cwd, guest);
    normalize_path_inplace(host);
    return 0;
}

static int host_entry_exists(const char *host) {
    struct stat st;
    return syscall(SYS_newfstatat, AT_FDCWD, host, &st, AT_SYMLINK_NOFOLLOW) == 0;
}

static int host_is_dir(const char *host) {
    struct stat st;
    if (!host_entry_exists(host)) return 0;
    if (syscall(SYS_newfstatat, AT_FDCWD, host, &st, AT_SYMLINK_NOFOLLOW) < 0) return 0;
    return S_ISDIR(st.st_mode);
}

/* Linux rename(2) semantics over host paths, sidecar symlinks included. */
static int rename_host(const char *old_host, const char *new_host) {
    char old_sc[PATH_MAX], new_sc[PATH_MAX];
    int old_side = make_sidecar_path(old_host, old_sc, sizeof(old_sc)) == 0 && host_entry_exists(old_sc);
    int new_side = make_sidecar_path(new_host, new_sc, sizeof(new_sc)) == 0 && host_entry_exists(new_sc);
    int new_real = host_entry_exists(new_host);
    int old_real = host_entry_exists(old_host);
    if (!old_side && !old_real) { errno = ENOENT; return -1; }
    if (old_side) {
        if (new_side) {
            syscall(SYS_unlinkat, AT_FDCWD, new_sc, 0);
        } else if (new_real) {
            if (host_is_dir(new_host)) { errno = EISDIR; return -1; }
            syscall(SYS_unlinkat, AT_FDCWD, new_host, 0);
        }
        ensure_parent_dirs(new_host);
        long rc = syscall(SYS_renameat, AT_FDCWD, old_sc, AT_FDCWD, new_sc);
        if (rc < 0) return -1;
        return 0;
    }
    if (new_side) {
        if (host_is_dir(old_host)) { errno = ENOTDIR; return -1; }
        syscall(SYS_unlinkat, AT_FDCWD, new_sc, 0);
    }
    long rc = syscall(SYS_renameat, AT_FDCWD, old_host, AT_FDCWD, new_host);
    if (rc < 0) return -1;
    return 0;
}

__attribute__((visibility("default")))
int renameat2(int olddirfd, const char *oldpath, int newdirfd, const char *newpath, unsigned int flags) {
    if (flags == 0) return renameat(olddirfd, oldpath, newdirfd, newpath);
    char old_host[PATH_MAX], new_host[PATH_MAX];
    if (host_path_for_dirfd(olddirfd, oldpath, old_host, sizeof(old_host)) != 0 ||
        host_path_for_dirfd(newdirfd, newpath, new_host, sizeof(new_host)) != 0) {
        errno = ENOENT;
        return -1;
    }
    if (flags == 1 /* RENAME_NOREPLACE */) {
        char sc[PATH_MAX];
        if (host_entry_exists(new_host) ||
            (make_sidecar_path(new_host, sc, sizeof(sc)) == 0 && host_entry_exists(sc))) {
            errno = EEXIST;
            return -1;
        }
        return rename_host(old_host, new_host);
    }
    static int (*real)(int, const char *, int, const char *, unsigned int);
    if (!real) real = (int (*)(int, const char *, int, const char *, unsigned int))dlsym(RTLD_NEXT, "renameat2");
    return real ? real(olddirfd, oldpath, newdirfd, newpath, flags) : -1;
}

__attribute__((visibility("default")))


__attribute__((visibility("default")))
int statx(int dirfd, const char *pathname, int flags, unsigned int mask, struct statx *buf) {
    char host[PATH_MAX];
    if (dirfd == AT_FDCWD && sidecar_guest_exists(pathname)) {
        if (flags & AT_SYMLINK_NOFOLLOW) {
            char target[PATH_MAX];
            memset(buf, 0, sizeof(*buf));
            if (sidecar_guest_target(pathname, target, sizeof(target))) {
                buf->stx_mode = S_IFLNK | 0777;
                buf->stx_size = (uint64_t)strlen(target);
                buf->stx_nlink = 1;
                buf->stx_dev_major = 0;
                buf->stx_ino = sidecar_inode_for(pathname);
            }
            return 0;
        }
        char final_guest[PATH_MAX];
        if (!sidecar_follow(pathname, final_guest, sizeof(final_guest))) return -1;
        pathname = guest_to_host_raw(final_guest, host, sizeof(host));
    } else {
        char mapped[PATH_MAX];
        if (dirfd == AT_FDCWD) pathname = remap_sys_path(pathname, mapped, sizeof(mapped));
    }
    long rc = syscall(SYS_statx, dirfd, pathname, flags, mask, buf);
    if (rc == 0) return 0;
    /* The guest seccomp filter turns statx into ENOSYS so libuv falls back to
       glibc stat(); glibc's own statx() caller (ls, etc.) needs the same
       fallback here, otherwise raw statx users see ENOSYS. */
    if (errno != ENOSYS) return -1;
    struct stat st;
    int fat_flags = (flags & AT_SYMLINK_NOFOLLOW) ? AT_SYMLINK_NOFOLLOW : 0;
    if (syscall(SYS_newfstatat, dirfd, pathname, &st, fat_flags) < 0) return -1;
    memset(buf, 0, sizeof(*buf));
    buf->stx_mask = 0x7ff; /* STATX_BASIC_STATS */
    buf->stx_blksize = (uint32_t)st.st_blksize;
    buf->stx_nlink = (uint32_t)st.st_nlink;
    buf->stx_uid = st.st_uid;
    buf->stx_gid = st.st_gid;
    buf->stx_mode = (uint16_t)st.st_mode;
    buf->stx_ino = st.st_ino;
    buf->stx_size = (uint64_t)st.st_size;
    buf->stx_blocks = (uint64_t)st.st_blocks;
    buf->stx_atime.tv_sec = st.st_atim.tv_sec;
    buf->stx_atime.tv_nsec = (uint32_t)st.st_atim.tv_nsec;
    buf->stx_mtime.tv_sec = st.st_mtim.tv_sec;
    buf->stx_mtime.tv_nsec = (uint32_t)st.st_mtim.tv_nsec;
    buf->stx_ctime.tv_sec = st.st_ctim.tv_sec;
    buf->stx_ctime.tv_nsec = (uint32_t)st.st_ctim.tv_nsec;
    buf->stx_dev_major = (uint32_t)((st.st_dev >> 8) & 0xfff);
    buf->stx_dev_minor = (uint32_t)((st.st_dev & 0xff) | ((st.st_dev >> 12) & 0xfff00));
    buf->stx_rdev_major = (uint32_t)((st.st_rdev >> 8) & 0xfff);
    buf->stx_rdev_minor = (uint32_t)((st.st_rdev & 0xff) | ((st.st_rdev >> 12) & 0xfff00));
    return 0;
}

typedef int (*stat_fn)(const char *, struct stat *);
typedef int (*fstatat_fn)(int, const char *, struct stat *, int);
typedef int (*access_fn)(const char *, int);
typedef int (*faccessat_fn)(int, const char *, int, int);
typedef DIR *(*opendir_fn)(const char *);
typedef char *(*realpath_fn)(const char *, char *);
typedef FILE *(*fopen_fn)(const char *, const char *);
typedef FILE *(*fopen64_fn)(const char *, const char *);
typedef FILE *(*freopen_fn)(const char *, const char *, FILE *);
typedef int (*rename_fn)(const char *, const char *);
typedef int (*renameat_fn)(int, const char *, int, const char *);
typedef int (*unlink_fn)(const char *);
typedef int (*unlinkat_fn)(int, const char *, int);
typedef int (*mkdir_fn)(const char *, mode_t);
typedef int (*mkdirat_fn)(int, const char *, mode_t);
typedef int (*rmdir_fn)(const char *);
typedef int (*chdir_fn)(const char *);

__attribute__((visibility("default")))
int stat(const char *pathname, struct stat *buf) {
    static stat_fn real;
    if (pathname && pathname[0] == '/') materialize_sidecar_if_complete(AT_FDCWD, pathname);
    if (!real) real = (stat_fn)dlsym(RTLD_NEXT, "stat");
    char final_guest[PATH_MAX];
    char host[PATH_MAX];
    if (sidecar_guest_exists(pathname) && pathname[0] == '/') {
        if (!sidecar_follow(pathname, final_guest, sizeof(final_guest))) return -1;
        pathname = guest_to_host_raw(final_guest, host, sizeof(host));
    } else {
        char mapped[PATH_MAX];
        pathname = remap_sys_path(pathname, mapped, sizeof(mapped));
    }
    int rc = real ? real(pathname, buf) : (syscall(SYS_newfstatat, AT_FDCWD, pathname, buf, 0) < 0 ? -1 : 0);
    if (rc == 0) fake_stat_owner(buf);
    return rc;
}

__attribute__((visibility("default")))
int lstat(const char *pathname, struct stat *buf) {
    static stat_fn real_lstat;
    if (!real_lstat) real_lstat = (stat_fn)dlsym(RTLD_NEXT, "lstat");
    char side_target[PATH_MAX];
    if (sidecar_guest_target(pathname, side_target, sizeof(side_target))) {
        memset(buf, 0, sizeof(*buf));
        buf->st_mode = S_IFLNK | 0777;
        buf->st_size = (off_t)strlen(side_target);
        buf->st_nlink = 1;
        buf->st_dev = 1;
        buf->st_ino = sidecar_inode_for(pathname);
        buf->st_uid = getuid();
        buf->st_gid = getgid();
        return 0;
    }
    char mapped[PATH_MAX];
    pathname = remap_sys_path(pathname, mapped, sizeof(mapped));
    int rc = real_lstat ? real_lstat(pathname, buf)
                        : (syscall(SYS_newfstatat, AT_FDCWD, pathname, buf, AT_SYMLINK_NOFOLLOW) < 0 ? -1 : 0);
    if (rc == 0) fake_stat_owner(buf);
    return rc;
}

__attribute__((visibility("default")))
int fstatat(int dirfd, const char *pathname, struct stat *buf, int flags) {
    static fstatat_fn real;
    if (!real) real = (fstatat_fn)dlsym(RTLD_NEXT, "fstatat");
    if (!(flags & AT_SYMLINK_NOFOLLOW)) {
        char final_guest[PATH_MAX];
        char follow_host[PATH_MAX];
        if (sidecar_guest_exists(pathname) && pathname[0] == '/') {
            if (!sidecar_follow(pathname, final_guest, sizeof(final_guest))) return -1;
            pathname = guest_to_host_raw(final_guest, follow_host, sizeof(follow_host));
        }
    }
    char host[PATH_MAX], target[PATH_MAX];
    if ((flags & AT_SYMLINK_NOFOLLOW) &&
        host_path_for_dirfd(dirfd, pathname, host, sizeof(host)) == 0 &&
        sidecar_at_host_path(host, target, sizeof(target))) {
        memset(buf, 0, sizeof(*buf));
        buf->st_mode = S_IFLNK | 0777;
        buf->st_size = (off_t)strlen(target);
        buf->st_nlink = 1;
        buf->st_dev = 1;
        buf->st_ino = sidecar_inode_for(pathname);
        return 0;
    }
    char mapped[PATH_MAX];
    if (dirfd == AT_FDCWD && pathname[0] == '/') pathname = remap_sys_path(pathname, mapped, sizeof(mapped));
    int rc = real ? real(dirfd, pathname, buf, flags)
                  : (syscall(SYS_newfstatat, dirfd, pathname, buf, flags) < 0 ? -1 : 0);
    if (rc == 0) fake_stat_owner(buf);
    return rc;
}

__attribute__((visibility("default")))
int access(const char *pathname, int mode) {
    static access_fn real;
    if (pathname && pathname[0] == '/') materialize_sidecar_if_complete(AT_FDCWD, pathname);
    if (!real) real = (access_fn)dlsym(RTLD_NEXT, "access");
    char mapped[PATH_MAX];
    pathname = remap_sys_path(pathname, mapped, sizeof(mapped));
    if (real) return real(pathname, mode);
    long rc = syscall(SYS_faccessat, AT_FDCWD, pathname, mode, 0);
    if (rc < 0) return -1;
    return 0;
}

__attribute__((visibility("default")))
int faccessat(int dirfd, const char *pathname, int mode, int flags) {
    static faccessat_fn real;
    if (dirfd == AT_FDCWD && pathname && pathname[0] == '/') materialize_sidecar_if_complete(AT_FDCWD, pathname);
    if (!real) real = (faccessat_fn)dlsym(RTLD_NEXT, "faccessat");
    char mapped[PATH_MAX];
    if (dirfd == AT_FDCWD) pathname = remap_sys_path(pathname, mapped, sizeof(mapped));
    if (real) return real(dirfd, pathname, mode, flags);
    long rc = syscall(SYS_faccessat, dirfd, pathname, mode, flags);
    if (rc < 0) return -1;
    return 0;
}

__attribute__((visibility("default")))
DIR *opendir(const char *name) {
    static opendir_fn real;
    if (!real) real = (opendir_fn)dlsym(RTLD_NEXT, "opendir");
    char mapped[PATH_MAX];
    name = remap_sys_path(name, mapped, sizeof(mapped));
    return real ? real(name) : NULL;
}

__attribute__((visibility("default")))
char *realpath(const char *path, char *resolved) {
    static realpath_fn real;
    if (!real) real = (realpath_fn)dlsym(RTLD_NEXT, "realpath");
    char mapped[PATH_MAX];
    path = remap_sys_path(path, mapped, sizeof(mapped));
    char *out = real ? real(path, resolved) : NULL;
    if (out) strip_guest_root(out);
    return out;
}

__attribute__((visibility("default")))
char *__realpath_chk(const char *path, char *resolved, size_t resolved_len) {
    (void)resolved_len;
    return realpath(path, resolved);
}

__attribute__((visibility("default")))
FILE *fopen(const char *path, const char *mode) {
    static fopen_fn real;
    if (!real) real = (fopen_fn)dlsym(RTLD_NEXT, "fopen");
    char mapped[PATH_MAX];
    path = remap_sys_path(path, mapped, sizeof(mapped));
    return real ? real(path, mode) : NULL;
}

__attribute__((visibility("default")))
FILE *fopen64(const char *path, const char *mode) {
    static fopen64_fn real;
    if (!real) real = (fopen64_fn)dlsym(RTLD_NEXT, "fopen64");
    char mapped[PATH_MAX];
    path = remap_sys_path(path, mapped, sizeof(mapped));
    return real ? real(path, mode) : NULL;
}

__attribute__((visibility("default")))
FILE *freopen(const char *path, const char *mode, FILE *stream) {
    static freopen_fn real;
    if (!real) real = (freopen_fn)dlsym(RTLD_NEXT, "freopen");
    char mapped[PATH_MAX];
    if (path) path = remap_sys_path(path, mapped, sizeof(mapped));
    return real ? real(path, mode, stream) : NULL;
}

__attribute__((visibility("default")))
int rename(const char *oldpath, const char *newpath) {
    char old_host[PATH_MAX], new_host[PATH_MAX];
    if (guest_path_to_host(oldpath, old_host, sizeof(old_host)) != 0 ||
        guest_path_to_host(newpath, new_host, sizeof(new_host)) != 0) {
        errno = ENOENT;
        return -1;
    }
    return rename_host(old_host, new_host);
}

__attribute__((visibility("default")))
int renameat(int olddirfd, const char *oldpath, int newdirfd, const char *newpath) {
    if (olddirfd == AT_FDCWD && newdirfd == AT_FDCWD) return rename(oldpath, newpath);
    char old_host[PATH_MAX], new_host[PATH_MAX];
    if (host_path_for_dirfd(olddirfd, oldpath, old_host, sizeof(old_host)) != 0 ||
        host_path_for_dirfd(newdirfd, newpath, new_host, sizeof(new_host)) != 0) {
        errno = ENOENT;
        return -1;
    }
    return rename_host(old_host, new_host);
}

__attribute__((visibility("default")))
int unlink(const char *pathname) {
    char sidecar[PATH_MAX];
    if (sidecar_guest_path(pathname, sidecar, sizeof(sidecar))) {
        long rc = syscall(SYS_unlinkat, AT_FDCWD, sidecar, 0);
        if (rc < 0) return -1;
        return 0;
    }
    static unlink_fn real;
    if (!real) real = (unlink_fn)dlsym(RTLD_NEXT, "unlink");
    char mapped[PATH_MAX];
    pathname = remap_sys_path(pathname, mapped, sizeof(mapped));
    return real ? real(pathname) : -1;
}

__attribute__((visibility("default")))
int unlinkat(int dirfd, const char *pathname, int flags) {
    static unlinkat_fn real;
    if (!real) real = (unlinkat_fn)dlsym(RTLD_NEXT, "unlinkat");
    if (dirfd == AT_FDCWD) {
        if (flags & AT_REMOVEDIR) {
            static rmdir_fn real_rmdir;
            if (!real_rmdir) real_rmdir = (rmdir_fn)dlsym(RTLD_NEXT, "rmdir");
            char mapped[PATH_MAX];
            pathname = remap_sys_path(pathname, mapped, sizeof(mapped));
            return real_rmdir ? real_rmdir(pathname) : -1;
        }
        char mapped[PATH_MAX];
        return unlink(remap_sys_path(pathname, mapped, sizeof(mapped)));
    }
    char host[PATH_MAX], target[PATH_MAX];
    if (host_path_for_dirfd(dirfd, pathname, host, sizeof(host)) == 0 &&
        sidecar_at_host_path(host, target, sizeof(target))) {
        char sidecar[PATH_MAX];
        if (make_sidecar_path(host, sidecar, sizeof(sidecar)) != 0) return -1;
        return (int)syscall(SYS_unlinkat, AT_FDCWD, sidecar, 0);
    }
    return real ? real(dirfd, pathname, flags) : -1;
}

__attribute__((visibility("default")))
int mkdir(const char *pathname, mode_t mode) {
    static mkdir_fn real;
    if (!real) real = (mkdir_fn)dlsym(RTLD_NEXT, "mkdir");
    char mapped[PATH_MAX];
    pathname = remap_sys_path(pathname, mapped, sizeof(mapped));
    return real ? real(pathname, mode) : -1;
}

__attribute__((visibility("default")))
int mkdirat(int dirfd, const char *pathname, mode_t mode) {
    static mkdirat_fn real;
    if (!real) real = (mkdirat_fn)dlsym(RTLD_NEXT, "mkdirat");
    char mapped[PATH_MAX];
    if (dirfd == AT_FDCWD) pathname = remap_sys_path(pathname, mapped, sizeof(mapped));
    return real ? real(dirfd, pathname, mode) : -1;
}

__attribute__((visibility("default")))
int rmdir(const char *pathname) {
    static rmdir_fn real;
    if (!real) real = (rmdir_fn)dlsym(RTLD_NEXT, "rmdir");
    char mapped[PATH_MAX];
    pathname = remap_sys_path(pathname, mapped, sizeof(mapped));
    return real ? real(pathname) : -1;
}

__attribute__((visibility("default")))
int chdir(const char *path) {
    static chdir_fn real;
    if (!real) real = (chdir_fn)dlsym(RTLD_NEXT, "chdir");
    char mapped[PATH_MAX];
    path = remap_sys_path(path, mapped, sizeof(mapped));
    return real ? real(path) : -1;
}

__attribute__((visibility("default")))
int isatty(int fd) {
    if (fd >= 0 && fd < SHIM_MAX_TTY_FDS && g_tty_fds[fd]) return 1;
    if (fd >= 0 && is_anon_unix_socketpair(fd)) {
        if (fd < SHIM_MAX_TTY_FDS) g_tty_fds[fd] = 1;
        return 1;
    }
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
    if (rc < 0) return -1;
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

/* SIGSYS recovery / crash logging access the kernel context through the
   architecture-specific ucontext layout. */
#if defined(__aarch64__)
#define OHOS_UC_PC(uc) ((uintptr_t)(uc)->uc_mcontext.pc)
#define OHOS_UC_LR(uc) ((uintptr_t)(uc)->uc_mcontext.regs[30])
#define OHOS_UC_SET_SYSRET(uc, v) ((uc)->uc_mcontext.regs[0] = (unsigned long long)(v))
#define OHOS_UC_SET_PC(uc, v) ((uc)->uc_mcontext.pc = (unsigned long long)(v))
#define OHOS_UC_PC_ADD(uc, v) ((uc)->uc_mcontext.pc += (v))
#define OHOS_SYSCALL_INSN_LEN 4
#elif defined(__x86_64__)
#define OHOS_UC_PC(uc) ((uintptr_t)(uc)->uc_mcontext.gregs[REG_RIP])
#define OHOS_UC_LR(uc) ((uintptr_t)(uc)->uc_mcontext.gregs[REG_RBP])
#define OHOS_UC_SET_SYSRET(uc, v) ((uc)->uc_mcontext.gregs[REG_RAX] = (long long)(v))
#define OHOS_UC_SET_PC(uc, v) ((uc)->uc_mcontext.gregs[REG_RIP] = (long long)(v))
#define OHOS_UC_PC_ADD(uc, v) ((uc)->uc_mcontext.gregs[REG_RIP] += (v))
#define OHOS_SYSCALL_INSN_LEN 2
#else
#error "fs_shim: unsupported architecture for ucontext access"
#endif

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

static void starshell_crash_handler(int sig, siginfo_t *si, void *uctx) {
    ucontext_t *uc = (ucontext_t *)uctx;
    uintptr_t pc = uc ? OHOS_UC_PC(uc) : 0;
    uintptr_t lr = uc ? OHOS_UC_LR(uc) : 0;
    struct crash_lookup cl = { .pc = pc, .lr = lr };
    dl_iterate_phdr(crash_phdr_cb, &cl);
    char buf[640];
    int len = snprintf(buf, sizeof(buf),
            "[SIG%d] code=%d addr=%p pc=0x%lx(%s+0x%lx) lr=0x%lx(%s+0x%lx)\n",
            sig, si ? si->si_code : -1, si ? si->si_addr : NULL,
            (unsigned long)pc, cl.pc_mod ? cl.pc_mod : "?", (unsigned long)cl.pc_off,
            (unsigned long)lr, cl.lr_mod ? cl.lr_mod : "?", (unsigned long)cl.lr_off);
    if (len > 0) {
        ssize_t ignored = write(STDERR_FILENO, buf, (size_t)len);
        (void)ignored;
    }
    signal(sig, SIG_DFL);
    raise(sig);
}


/* Debug-only: V8 installs its own SIGSEGV/SIGBUS handlers (wasm traps, code
   protection), hiding our crash reporter. While STARSHELL_CRASH_DBG is set,
   keep our handler so the fault pc/lr/module offset is printed. */
static void *g_own_crash_handler_ptr = NULL;

typedef int (*starshell_sigaction_fn)(int, const struct sigaction *, struct sigaction *);

__attribute__((visibility("default")))
int sigaction(int sig, const struct sigaction *act, struct sigaction *oldact) {
    static starshell_sigaction_fn real;
    if (!real) real = (starshell_sigaction_fn)dlsym(RTLD_NEXT, "sigaction");
    if (getenv("STARSHELL_CRASH_DBG") && act &&
        (void *)act->sa_sigaction != g_own_crash_handler_ptr &&
        (sig == SIGSEGV || sig == SIGBUS || sig == SIGILL || sig == SIGABRT || sig == SIGFPE)) {
        if (oldact && real) real(sig, NULL, oldact);
        return 0;
    }
    return real ? real(sig, act, oldact) : -1;
}

static char crash_alt_stack[64 * 1024];

static void starshell_install_crash_handlers(void) {
    stack_t ss;
    memset(&ss, 0, sizeof(ss));
    ss.ss_sp = crash_alt_stack;
    ss.ss_size = sizeof(crash_alt_stack);
    sigaltstack(&ss, NULL);
    static const int sigs[] = { SIGSEGV, SIGBUS, SIGILL, SIGABRT, SIGFPE };
    g_own_crash_handler_ptr = (void *)starshell_crash_handler;
    for (size_t i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++) {
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_sigaction = starshell_crash_handler;
        sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESETHAND;
        sigemptyset(&sa.sa_mask);
        sigaction(sigs[i], &sa, NULL);
    }
}

static void starshell_sigsys_handler(int sig, siginfo_t *si, void *uctx) {
    (void)sig;
    ucontext_t *uc = (ucontext_t *)uctx;
    int sysno = si ? si->si_syscall : -1;
    dprintf(STDERR_FILENO, "[SIGSYS] blocked syscall=%d -> ENOSYS\n", sysno);
    if (uc) {
        OHOS_UC_SET_SYSRET(uc, -ENOSYS);
        if (si && si->si_call_addr) {
            OHOS_UC_SET_PC(uc, (uintptr_t)si->si_call_addr + OHOS_SYSCALL_INSN_LEN);
        } else {
            OHOS_UC_PC_ADD(uc, OHOS_SYSCALL_INSN_LEN);
        }
    }
}

__attribute__((constructor))
static void starshell_crash_dbg_init(void) {
    struct sigaction sys_sa;
    memset(&sys_sa, 0, sizeof(sys_sa));
    sys_sa.sa_sigaction = starshell_sigsys_handler;
    sys_sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSYS, &sys_sa, NULL);
    if (!getenv("STARSHELL_CRASH_DBG")) return;
    starshell_install_crash_handlers();
}
#endif