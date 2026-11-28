#include "fs_shim_internal.h"

#ifdef STARSHELL_GLIBC_EXEC
#include <dirent.h>
#include <stdarg.h>
#include <stddef.h>
#include <sys/socket.h>
#include <sys/statvfs.h>
#include <sys/un.h>
#include <sys/vfs.h>
#endif

const char *starshell_guest_root(void) {
    static char cached[PATH_MAX];
    static int ready = 0;
    if (!ready) {
        const char *sysroot = getenv("STARSHELL_SYSROOT");
        if (!sysroot || !*sysroot) {
            dprintf(STDERR_FILENO, "[fs_shim] error: STARSHELL_SYSROOT unset\n");
            return "";
        }
        snprintf(cached, sizeof(cached), "%s", sysroot);
        ready = 1;
    }
    return cached;
}

int starshell_make_sidecar_path(const char *linkpath, char *out, size_t cap) {
    int n = snprintf(out, cap, "%s%s", linkpath, SYM_SUFFIX);
    return (n > 0 && (size_t)n < cap) ? 0 : -ENAMETOOLONG;
}

void starshell_normalize_path(char *p) {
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

void starshell_ensure_parent_dirs(const char *host_path) {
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

int starshell_copy_file_host(const char *src, const char *dst) {
    int in = (int)syscall(SYS_openat, AT_FDCWD, src, O_RDONLY | O_CLOEXEC, 0);
    if (in < 0) return -1;
    starshell_ensure_parent_dirs(dst);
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

static int is_passthrough_prefix(const char *path) {
    static const char *const prefixes[] = {
        "/proc", "/dev", "/sys", "/data", "/storage", "/mnt", "/system", "/vendor",
    };
    for (size_t i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); i++) {
        if (strncmp(path, prefixes[i], strlen(prefixes[i])) == 0) return 1;
    }
    return 0;
}

int starshell_read_sidecar_host(const char *host_path, char *target, size_t cap) {
    char sidecar[PATH_MAX];
    if (starshell_make_sidecar_path(host_path, sidecar, sizeof(sidecar)) != 0) return -1;
    int fd = (int)syscall(SYS_openat, AT_FDCWD, sidecar, O_RDONLY | O_CLOEXEC, 0);
    if (fd < 0) return -1;
    char tmp[PATH_MAX + 32];
    ssize_t n = read(fd, tmp, sizeof(tmp) - 1);
    close(fd);
    size_t magic_len = strlen(SYM_MAGIC);
    if (n <= (ssize_t)magic_len) return -1;
    tmp[n] = '\0';
    if (strncmp(tmp, SYM_MAGIC, magic_len) != 0) return -1;
    snprintf(target, cap, "%s", tmp + magic_len);
    return 0;
}

int starshell_write_sidecar_host(const char *target, const char *host_link) {
    char sidecar[PATH_MAX];
    if (starshell_make_sidecar_path(host_link, sidecar, sizeof(sidecar)) != 0) return -1;
    starshell_ensure_parent_dirs(sidecar);
    int fd = (int)syscall(SYS_openat, AT_FDCWD, sidecar,
                          O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return -1;
    dprintf(fd, "%s%s", SYM_MAGIC, target);
    close(fd);
    return 0;
}

const char *starshell_guest_to_host_raw(const char *path, char *buf, size_t cap) {
    if (!path || path[0] != '/') return path;
    const char *root = starshell_guest_root();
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

int starshell_host_path_for_dirfd(int dirfd, const char *path, char *out, size_t cap) {
    if (!path) return -1;
    if (path[0] == '/') {
        char tmp[PATH_MAX];
        snprintf(out, cap, "%s", starshell_guest_to_host_raw(path, tmp, sizeof(tmp)));
        return 0;
    }
    if (dirfd == AT_FDCWD) {
        char cwd[PATH_MAX];
        if (syscall(SYS_getcwd, cwd, sizeof(cwd)) <= 0) return -1;
        snprintf(out, cap, "%s/%s", cwd, path);
        starshell_normalize_path(out);
        return 0;
    }
    char proc[64], dir[PATH_MAX];
    snprintf(proc, sizeof(proc), "/proc/self/fd/%d", dirfd);
    ssize_t n = syscall(SYS_readlinkat, AT_FDCWD, proc, dir, sizeof(dir) - 1);
    if (n <= 0) return -1;
    dir[n] = '\0';
    snprintf(out, cap, "%s/%s", dir, path);
    starshell_normalize_path(out);
    return 0;
}

int starshell_sidecar_exists_at(int dirfd, const char *pathname, char *target_out, size_t cap) {
    if (!pathname || !*pathname) return 0;
    char host[PATH_MAX];
    if (starshell_host_path_for_dirfd(dirfd, pathname, host, sizeof(host)) != 0) return 0;
    char tmp[PATH_MAX];
    char *dst = target_out ? target_out : tmp;
    size_t dcap = target_out ? cap : sizeof(tmp);
    return starshell_read_sidecar_host(host, dst, dcap) == 0;
}

static void guest_to_host_merged(const char *path, char *out, size_t cap) {
    const char *root = starshell_guest_root();
    size_t root_len = strlen(root);
    if (root_len > 0 && strncmp(path, root, root_len) == 0 &&
        (path[root_len] == '/' || path[root_len] == '\0')) {
        snprintf(out, cap, "%s", path);
        return;
    }
    if (is_passthrough_prefix(path)) {
        snprintf(out, cap, "%s", path);
        return;
    }
    if (strcmp(path, "/") == 0) {
        snprintf(out, cap, "%s", root[0] ? root : "/");
        return;
    }
    static const struct { const char *from; const char *to; } merged[] = {
        {"/bin/", "/usr/bin/"}, {"/sbin/", "/usr/sbin/"},
        {"/lib/", "/usr/lib/"}, {"/lib64/", "/usr/lib64/"},
    };
    for (size_t i = 0; i < sizeof(merged) / sizeof(merged[0]); i++) {
        size_t from_len = strlen(merged[i].from);
        if (strncmp(path, merged[i].from, from_len) == 0) {
            snprintf(out, cap, "%s%s%s", root, merged[i].to, path + from_len);
            return;
        }
    }
    snprintf(out, cap, "%s%s", root, path);
}

static int check_proc_self_exe(const char *path, char *out, size_t cap) {
#ifdef STARSHELL_GLIBC_EXEC
    if (!path || !out || cap == 0) return 0;
    int match = (strcmp(path, "/proc/self/exe") == 0);
    if (!match && strncmp(path, "/proc/", 6) == 0) {
        char self_proc[64];
        snprintf(self_proc, sizeof(self_proc), "/proc/%d/exe", (int)getpid());
        match = (strcmp(path, self_proc) == 0);
    }
    if (!match) return 0;
    const char *self_exe = starshell_self_exe();
    if (!self_exe || !*self_exe) return 0;
    snprintf(out, cap, "%s", self_exe);
    return 1;
#else
    (void)path; (void)out; (void)cap;
    return 0;
#endif
}

static int read_link_or_sidecar_host(const char *host_cand, char *target, size_t cap) {
    if (check_proc_self_exe(host_cand, target, cap)) return 0;
    if (starshell_read_sidecar_host(host_cand, target, cap) == 0) return 0;
    long n = syscall(SYS_readlinkat, AT_FDCWD, host_cand, target, cap - 1);
    if (n >= 0) {
        target[n] = '\0';
        starshell_strip_guest_root(target);
        return 0;
    }
    return -1;
}

static int resolve_host_path_full(const char *host_abs, char *out, size_t cap, int check_exists) {
    if (!host_abs || host_abs[0] != '/') {
        snprintf(out, cap, "%s", host_abs ? host_abs : "");
        return 0;
    }
    const char *root = starshell_guest_root();
    size_t root_len = strlen(root);

    char resolved[PATH_MAX];
    char remaining[PATH_MAX];
    resolved[0] = '\0';
    snprintf(remaining, sizeof(remaining), "%s", host_abs);

    int hops = 0;
    char *p = remaining;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        char *st = p;
        while (*p && *p != '/') p++;
        size_t len = (size_t)(p - st);
        if (len >= NAME_MAX) len = NAME_MAX - 1;
        char comp[NAME_MAX];
        memcpy(comp, st, len);
        comp[len] = '\0';

        if (strcmp(comp, ".") == 0) continue;
        if (strcmp(comp, "..") == 0) {
            size_t rlen = strlen(resolved);
            if (root_len > 0 && rlen == root_len && strncmp(resolved, root, root_len) == 0) {
                continue;
            }
            char *slash = strrchr(resolved, '/');
            if (slash) *slash = '\0';
            continue;
        }

        char cand[PATH_MAX];
        int cn = snprintf(cand, sizeof(cand), "%s/%s", resolved, comp);
        if (cn < 0 || (size_t)cn >= sizeof(cand)) { errno = ENAMETOOLONG; return -1; }

        char target[PATH_MAX];
        if (read_link_or_sidecar_host(cand, target, sizeof(target)) == 0) {
            if (++hops > 40) { errno = ELOOP; return -1; }
            char next_rem[PATH_MAX];
            if (*p) {
                if (snprintf(next_rem, sizeof(next_rem), "%s%s", target, p) >= (int)sizeof(next_rem)) {
                    errno = ENAMETOOLONG; return -1;
                }
            } else {
                snprintf(next_rem, sizeof(next_rem), "%s", target);
            }
            if (target[0] == '/') {
                char mapped_target[PATH_MAX];
                guest_to_host_merged(next_rem, mapped_target, sizeof(mapped_target));
                resolved[0] = '\0';
                snprintf(remaining, sizeof(remaining), "%s", mapped_target);
            } else {
                snprintf(remaining, sizeof(remaining), "%s", next_rem);
            }
            p = remaining;
            continue;
        }

        if (check_exists) {
            static int (*real_lstat)(const char *, struct stat *);
            if (!real_lstat) real_lstat = (int (*)(const char *, struct stat *))dlsym(RTLD_NEXT, "lstat");
            struct stat st_buf;
            if (!real_lstat || real_lstat(cand, &st_buf) != 0) {
                return -1;
            }
            if (*p && !S_ISDIR(st_buf.st_mode)) {
                errno = ENOTDIR;
                return -1;
            }
        }
        snprintf(resolved, sizeof(resolved), "%s", cand);
    }
    if (resolved[0] == '\0') snprintf(resolved, sizeof(resolved), "/");
    snprintf(out, cap, "%s", resolved);
    return 0;
}

static int resolve_components_host(const char *host_abs, char *out, size_t cap) {
    return resolve_host_path_full(host_abs, out, cap, 0);
}

static int host_path_no_follow_last(int dirfd, const char *pathname, char *host_out, size_t cap) {
    if (!pathname || !*pathname) { errno = ENOENT; return -1; }
    char raw[PATH_MAX];
    if (pathname[0] == '/') {
        guest_to_host_merged(pathname, raw, sizeof(raw));
    } else {
        if (starshell_host_path_for_dirfd(dirfd, pathname, raw, sizeof(raw)) != 0) {
            errno = EBADF;
            return -1;
        }
    }
    char *slash = strrchr(raw, '/');
    if (!slash || slash == raw) {
        snprintf(host_out, cap, "%s", raw);
        return 0;
    }
    *slash = '\0';
    const char *last = slash + 1;
    char parent_resolved[PATH_MAX];
    if (resolve_host_path_full(raw, parent_resolved, sizeof(parent_resolved), 0) != 0) {
        return -1;
    }
    if (strcmp(parent_resolved, "/") == 0) {
        snprintf(host_out, cap, "/%s", last);
    } else {
        snprintf(host_out, cap, "%s/%s", parent_resolved, last);
    }
    return 0;
}

const char *starshell_remap_sys_path(const char *path, char *buf, size_t cap) {
    if (!path || path[0] != '/') return path;
    const char *root = starshell_guest_root();
    size_t root_len = strlen(root);
    if (root_len > 0 && strncmp(path, root, root_len) == 0 &&
        (path[root_len] == '/' || path[root_len] == '\0')) {
        return resolve_components_host(path, buf, cap) == 0 ? buf : path;
    }
    if (is_passthrough_prefix(path)) return path;
    if (strcmp(path, "/") == 0) return root;
    char host[PATH_MAX];
    guest_to_host_merged(path, host, sizeof(host));
    return resolve_components_host(host, buf, cap) == 0 ? buf : path;
}

void starshell_strip_guest_root(char *path) {
    if (!path) return;
    const char *root = starshell_guest_root();
    size_t root_len = strlen(root);
    if (root_len > 0 && strncmp(path, root, root_len) == 0 &&
        (path[root_len] == '/' || path[root_len] == '\0')) {
        memmove(path, path + root_len, strlen(path + root_len) + 1);
        if (path[0] == '\0') strcpy(path, "/");
    }
}

static uint64_t sidecar_inode_for(const char *path) {
    uint64_t h = 1469598103934665603ULL;
    const char *p = path ? path : "";
    while (*p) { h ^= (uint64_t)(unsigned char)*p++; h *= 1099511628211ULL; }
    return h ? h : 1;
}

static int materialize_complete_link(int dirfd, const char *target, const char *linkpath) {
    char link_host[PATH_MAX];
    if (starshell_host_path_for_dirfd(dirfd, linkpath, link_host, sizeof(link_host)) != 0) return -1;
    if (!target) return -1;
    char target_host[PATH_MAX];
    if (target[0] == '/') {
        char tmp[PATH_MAX];
        snprintf(target_host, sizeof(target_host), "%s",
                 starshell_remap_sys_path(target, tmp, sizeof(tmp)));
    } else {
        char dir[PATH_MAX];
        snprintf(dir, sizeof(dir), "%s", link_host);
        char *slash = strrchr(dir, '/');
        if (slash) *slash = '\0';
        snprintf(target_host, sizeof(target_host), "%s/%s", dir, target);
        starshell_normalize_path(target_host);
    }
    struct stat st;
    if (syscall(SYS_newfstatat, AT_FDCWD, target_host, &st, 0) < 0) return -1;
    if (!S_ISREG(st.st_mode) || st.st_size == 0) return -1;
#if defined(__aarch64__)
    {
        const char *root = starshell_guest_root();
        size_t rlen = strlen(root);
        if (rlen > 0 && strncmp(link_host, root, rlen) == 0 &&
            strncmp(link_host + rlen, "/lib/", 5) == 0) {
            return -1;
        }
    }
#endif
    long rc = syscall(SYS_linkat, AT_FDCWD, target_host, AT_FDCWD, link_host, 0);
    if (rc == 0) return 0;
    return starshell_copy_file_host(target_host, link_host) == 0 ? 0 : -1;
}

static void materialize_sidecar_if_complete(int dirfd, const char *guest_path) {
    char mapped[PATH_MAX];
    const char *host = starshell_remap_sys_path(guest_path, mapped, sizeof(mapped));
    char target[PATH_MAX];
    if (starshell_read_sidecar_host(host, target, sizeof(target)) != 0) return;
    materialize_complete_link(dirfd, target, guest_path);
}

typedef int (*orig_symlink_fn)(const char *, const char *);
typedef int (*orig_symlinkat_fn)(const char *, int, const char *);
typedef ssize_t (*orig_readlink_fn)(const char *, char *, size_t);
typedef ssize_t (*orig_readlinkat_fn)(int, const char *, char *, size_t);

__attribute__((visibility("default")))
int symlink(const char *target, const char *linkpath) {
    orig_symlink_fn real_symlink = (orig_symlink_fn)dlsym(RTLD_NEXT, "symlink");
    if (real_symlink && real_symlink(target, linkpath) == 0) return 0;
    int sym_errno = errno;
    char host_link[PATH_MAX];
    if (starshell_host_path_for_dirfd(AT_FDCWD, linkpath, host_link, sizeof(host_link)) == 0 &&
        starshell_write_sidecar_host(target, host_link) == 0) {
        return 0;
    }
    errno = sym_errno;
    return -1;
}

__attribute__((visibility("default")))
int symlinkat(const char *target, int newdirfd, const char *linkpath) {
    orig_symlinkat_fn real_symlinkat = (orig_symlinkat_fn)dlsym(RTLD_NEXT, "symlinkat");
    if (real_symlinkat && real_symlinkat(target, newdirfd, linkpath) == 0) return 0;
    int sym_errno = errno;
    char host_link[PATH_MAX];
    if (starshell_host_path_for_dirfd(newdirfd, linkpath, host_link, sizeof(host_link)) == 0 &&
        starshell_write_sidecar_host(target, host_link) == 0) {
        return 0;
    }
    errno = sym_errno;
    return -1;
}

static ssize_t shim_readlink_impl(int dirfd, const char *pathname, char *buf, size_t bufsiz) {
    if (!pathname || !buf) { errno = EFAULT; return -1; }
    char self_target[PATH_MAX];
    if (check_proc_self_exe(pathname, self_target, sizeof(self_target))) {
        size_t slen = strlen(self_target);
        size_t copy_len = slen < bufsiz ? slen : bufsiz;
        memcpy(buf, self_target, copy_len);
        return (ssize_t)copy_len;
    }
    char host_link[PATH_MAX];
    if (host_path_no_follow_last(dirfd, pathname, host_link, sizeof(host_link)) != 0) {
        return -1;
    }
    char tmp[PATH_MAX];
    ssize_t n = (ssize_t)syscall(SYS_readlinkat, AT_FDCWD, host_link, tmp, sizeof(tmp) - 1);
    int real_errno = errno;
    if (n >= 0) {
        tmp[n] = '\0';
        starshell_strip_guest_root(tmp);
        size_t tlen = strlen(tmp);
        size_t copy_len = tlen < bufsiz ? tlen : bufsiz;
        memcpy(buf, tmp, copy_len);
        return (ssize_t)copy_len;
    }
    char target[PATH_MAX];
    if (starshell_read_sidecar_host(host_link, target, sizeof(target)) == 0) {
        size_t tlen = strlen(target);
        size_t copy_len = tlen < bufsiz ? tlen : bufsiz;
        memcpy(buf, target, copy_len);
        return (ssize_t)copy_len;
    }
    errno = real_errno ? real_errno : EINVAL;
    return -1;
}

__attribute__((visibility("default")))
ssize_t readlink(const char *pathname, char *buf, size_t bufsiz) {
    return shim_readlink_impl(AT_FDCWD, pathname, buf, bufsiz);
}

__attribute__((visibility("default")))
ssize_t readlinkat(int dirfd, const char *pathname, char *buf, size_t bufsiz) {
    return shim_readlink_impl(dirfd, pathname, buf, bufsiz);
}

__attribute__((visibility("default")))
ssize_t __readlink_chk(const char *pathname, char *buf, size_t len, size_t buflen) {
    (void)buflen;
    return shim_readlink_impl(AT_FDCWD, pathname, buf, len);
}

__attribute__((visibility("default")))
ssize_t __readlinkat_chk(int dirfd, const char *pathname, char *buf, size_t len, size_t buflen) {
    (void)buflen;
    return shim_readlink_impl(dirfd, pathname, buf, len);
}

#ifdef STARSHELL_GLIBC_EXEC

static int parse_proc_fd_path(const char *pathname, int *fd_out) {
    if (!pathname) return 0;
    const char *num = NULL;
    if (strncmp(pathname, "/dev/fd/", 8) == 0) {
        num = pathname + 8;
    } else if (strncmp(pathname, "/proc/self/fd/", 14) == 0) {
        num = pathname + 14;
    } else {
        return 0;
    }
    if (!*num) return 0;
    for (const char *p = num; *p; p++) {
        if (*p < '0' || *p > '9') return 0;
    }
    errno = 0;
    char *end = NULL;
    long val = strtol(num, &end, 10);
    if (errno != 0 || !end || *end != '\0' || val < 0 || val > INT_MAX) return 0;
    *fd_out = (int)val;
    return 1;
}

static int shim_openat_impl(int dirfd, const char *pathname, int flags, mode_t mode) {
    if (pathname && (strcmp(pathname, "/dev/tty") == 0 || strncmp(pathname, "/dev/pts/", 9) == 0)) {
        return starshell_open_dev_tty_fd();
    }
    int target_fd = -1;
    if (parse_proc_fd_path(pathname, &target_fd)) {
        if (fcntl(target_fd, F_GETFD) == -1) {
            errno = EBADF;
            return -1;
        }
        return fcntl(target_fd, (flags & O_CLOEXEC) ? F_DUPFD_CLOEXEC : F_DUPFD, 0);
    }
    char mapped[PATH_MAX];
    pathname = starshell_remap_sys_path(pathname, mapped, sizeof(mapped));
    if ((flags & O_CREAT) && pathname && pathname[0] == '/') {
        starshell_ensure_parent_dirs(pathname);
    }
    long rc = syscall(SYS_openat, dirfd, pathname, flags, mode);
    if (rc < 0) return -1;
    return (int)rc;
}

__attribute__((visibility("default")))
int open(const char *pathname, int flags, ...) {
    mode_t mode = 0;
    if (flags & O_CREAT) { va_list ap; va_start(ap, flags); mode = (mode_t)va_arg(ap, int); va_end(ap); }
    return shim_openat_impl(AT_FDCWD, pathname, flags, mode);
}

__attribute__((visibility("default")))
int open64(const char *pathname, int flags, ...) {
    mode_t mode = 0;
    if (flags & O_CREAT) { va_list ap; va_start(ap, flags); mode = (mode_t)va_arg(ap, int); va_end(ap); }
    return shim_openat_impl(AT_FDCWD, pathname, flags, mode);
}

__attribute__((visibility("default")))
int __open_2(const char *pathname, int flags) { return shim_openat_impl(AT_FDCWD, pathname, flags, 0); }

__attribute__((visibility("default")))
int __open64_2(const char *pathname, int flags) { return shim_openat_impl(AT_FDCWD, pathname, flags, 0); }

__attribute__((visibility("default")))
int openat(int dirfd, const char *pathname, int flags, ...) {
    mode_t mode = 0;
    if (flags & O_CREAT) { va_list ap; va_start(ap, flags); mode = (mode_t)va_arg(ap, int); va_end(ap); }
    return shim_openat_impl(dirfd, pathname, flags, mode);
}

__attribute__((visibility("default")))
int openat64(int dirfd, const char *pathname, int flags, ...) {
    mode_t mode = 0;
    if (flags & O_CREAT) { va_list ap; va_start(ap, flags); mode = (mode_t)va_arg(ap, int); va_end(ap); }
    return shim_openat_impl(dirfd, pathname, flags, mode);
}

__attribute__((visibility("default")))
int __openat_2(int dirfd, const char *pathname, int flags) { return shim_openat_impl(dirfd, pathname, flags, 0); }

__attribute__((visibility("default")))
int __openat64_2(int dirfd, const char *pathname, int flags) { return shim_openat_impl(dirfd, pathname, flags, 0); }

static void copy_back_template(char *guest_tmpl, const char *host_tmpl) {
    char *slash = strrchr(guest_tmpl, '/');
    const char *host_slash = strrchr(host_tmpl, '/');
    if (slash && host_slash) strcpy(slash + 1, host_slash + 1);
}

static int shim_mkostemps_impl(char *tmpl, int suffixlen, int flags) {
    char host[PATH_MAX], tmp[PATH_MAX];
    snprintf(host, sizeof(host), "%s", starshell_remap_sys_path(tmpl, tmp, sizeof(tmp)));
    static int (*real)(char *, int, int);
    if (!real) real = (int (*)(char *, int, int))dlsym(RTLD_NEXT, "mkostemps");
    int fd = real ? real(host, suffixlen, flags) : -1;
    if (fd >= 0) copy_back_template(tmpl, host);
    return fd;
}

__attribute__((visibility("default")))
int mkstemp(char *tmpl) { return shim_mkostemps_impl(tmpl, 0, 0); }

__attribute__((visibility("default")))
int mkstemp64(char *tmpl) { return shim_mkostemps_impl(tmpl, 0, 0); }

__attribute__((visibility("default")))
int mkostemp(char *tmpl, int flags) { return shim_mkostemps_impl(tmpl, 0, flags); }

__attribute__((visibility("default")))
int mkostemp64(char *tmpl, int flags) { return shim_mkostemps_impl(tmpl, 0, flags); }

__attribute__((visibility("default")))
int mkstemps(char *tmpl, int suffixlen) { return shim_mkostemps_impl(tmpl, suffixlen, 0); }

__attribute__((visibility("default")))
int mkstemps64(char *tmpl, int suffixlen) { return shim_mkostemps_impl(tmpl, suffixlen, 0); }

__attribute__((visibility("default")))
int mkostemps(char *tmpl, int suffixlen, int flags) { return shim_mkostemps_impl(tmpl, suffixlen, flags); }

__attribute__((visibility("default")))
int mkostemps64(char *tmpl, int suffixlen, int flags) { return shim_mkostemps_impl(tmpl, suffixlen, flags); }

__attribute__((visibility("default")))
char *mkdtemp(char *tmpl) {
    char host[PATH_MAX], tmp[PATH_MAX];
    snprintf(host, sizeof(host), "%s", starshell_remap_sys_path(tmpl, tmp, sizeof(tmp)));
    static char *(*real)(char *);
    if (!real) real = (char *(*)(char *))dlsym(RTLD_NEXT, "mkdtemp");
    if (!real || !real(host)) return NULL;
    copy_back_template(tmpl, host);
    return tmpl;
}

__attribute__((visibility("default")))
int statvfs(const char *path, struct statvfs *buf) {
    static int (*real)(const char *, struct statvfs *);
    if (!real) real = (int (*)(const char *, struct statvfs *))dlsym(RTLD_NEXT, "statvfs");
    char mapped[PATH_MAX];
    return real ? real(starshell_remap_sys_path(path, mapped, sizeof(mapped)), buf) : -1;
}

__attribute__((visibility("default")))
int statfs(const char *path, struct statfs *buf) {
    static int (*real)(const char *, struct statfs *);
    if (!real) real = (int (*)(const char *, struct statfs *))dlsym(RTLD_NEXT, "statfs");
    char mapped[PATH_MAX];
    return real ? real(starshell_remap_sys_path(path, mapped, sizeof(mapped)), buf) : -1;
}

static void fake_stat_owner(struct stat *st) {
    if (st && starshell_fake_root()) {
        st->st_uid = 0;
        st->st_gid = 0;
    }
}

__attribute__((visibility("default")))
int chmod(const char *pathname, mode_t mode) {
    if (starshell_sidecar_exists_at(AT_FDCWD, pathname, NULL, 0)) return 0;
    static int (*real)(const char *, mode_t);
    if (!real) real = (int (*)(const char *, mode_t))dlsym(RTLD_NEXT, "chmod");
    char mapped[PATH_MAX];
    return real ? real(starshell_remap_sys_path(pathname, mapped, sizeof(mapped)), mode) : -1;
}

__attribute__((visibility("default")))
int fchmod(int fd, mode_t mode) {
    static int (*real)(int, mode_t);
    if (!real) real = (int (*)(int, mode_t))dlsym(RTLD_NEXT, "fchmod");
    return real ? real(fd, mode) : -1;
}

__attribute__((visibility("default")))
int fchmodat(int dirfd, const char *pathname, mode_t mode, int flags) {
    if (starshell_sidecar_exists_at(dirfd, pathname, NULL, 0)) return 0;
    static int (*real)(int, const char *, mode_t, int);
    if (!real) real = (int (*)(int, const char *, mode_t, int))dlsym(RTLD_NEXT, "fchmodat");
    char mapped[PATH_MAX];
    if (dirfd == AT_FDCWD) pathname = starshell_remap_sys_path(pathname, mapped, sizeof(mapped));
    return real ? real(dirfd, pathname, mode, flags) : -1;
}

__attribute__((visibility("default")))
int utimensat(int dirfd, const char *pathname, const struct timespec times[2], int flags) {
    if (starshell_sidecar_exists_at(dirfd, pathname, NULL, 0)) return 0;
    static int (*real)(int, const char *, const struct timespec[2], int);
    if (!real) real = (int (*)(int, const char *, const struct timespec[2], int))dlsym(RTLD_NEXT, "utimensat");
    char mapped[PATH_MAX];
    if (dirfd == AT_FDCWD) pathname = starshell_remap_sys_path(pathname, mapped, sizeof(mapped));
    return real ? real(dirfd, pathname, times, flags) : -1;
}

__attribute__((visibility("default")))
int utimes(const char *pathname, const struct timeval times[2]) {
    if (starshell_sidecar_exists_at(AT_FDCWD, pathname, NULL, 0)) return 0;
    static int (*real)(const char *, const struct timeval[2]);
    if (!real) real = (int (*)(const char *, const struct timeval[2]))dlsym(RTLD_NEXT, "utimes");
    char mapped[PATH_MAX];
    return real ? real(starshell_remap_sys_path(pathname, mapped, sizeof(mapped)), times) : -1;
}

__attribute__((visibility("default")))
int lutimes(const char *pathname, const struct timeval times[2]) {
    if (starshell_sidecar_exists_at(AT_FDCWD, pathname, NULL, 0)) return 0;
    static int (*real)(const char *, const struct timeval[2]);
    if (!real) real = (int (*)(const char *, const struct timeval[2]))dlsym(RTLD_NEXT, "lutimes");
    char mapped[PATH_MAX];
    return real ? real(starshell_remap_sys_path(pathname, mapped, sizeof(mapped)), times) : -1;
}

__attribute__((visibility("default")))
int futimens(int fd, const struct timespec times[2]) {
    static int (*real)(int, const struct timespec[2]);
    if (!real) real = (int (*)(int, const struct timespec[2]))dlsym(RTLD_NEXT, "futimens");
    return real ? real(fd, times) : -1;
}

__attribute__((visibility("default")))
int linkat(int olddirfd, const char *oldpath, int newdirfd, const char *newpath, int flags) {
    if (flags != 0) {
        static int (*real_linkat)(int, const char *, int, const char *, int);
        if (!real_linkat) real_linkat = (int (*)(int, const char *, int, const char *, int))dlsym(RTLD_NEXT, "linkat");
        return real_linkat ? real_linkat(olddirfd, oldpath, newdirfd, newpath, flags) : -1;
    }
    char src[PATH_MAX], dst[PATH_MAX];
    if (starshell_host_path_for_dirfd(olddirfd, oldpath, src, sizeof(src)) != 0 ||
        starshell_host_path_for_dirfd(newdirfd, newpath, dst, sizeof(dst)) != 0) {
        errno = ENOENT;
        return -1;
    }
    char side_target[PATH_MAX];
    if (starshell_read_sidecar_host(src, side_target, sizeof(side_target)) == 0) {
        char src_sc[PATH_MAX], dst_sc[PATH_MAX];
        if (starshell_make_sidecar_path(src, src_sc, sizeof(src_sc)) != 0 ||
            starshell_make_sidecar_path(dst, dst_sc, sizeof(dst_sc)) != 0) {
            errno = ENAMETOOLONG;
            return -1;
        }
        return starshell_copy_file_host(src_sc, dst_sc);
    }
    long rc = syscall(SYS_linkat, AT_FDCWD, src, AT_FDCWD, dst, 0);
    if (rc == 0) return 0;
    int e = errno;
    if (e == EACCES || e == EPERM || e == EXDEV || e == EOPNOTSUPP || e == EMLINK || e == ENOENT) {
        if (starshell_copy_file_host(src, dst) == 0) return 0;
    }
    errno = e;
    return -1;
}

__attribute__((visibility("default")))
int link(const char *oldpath, const char *newpath) {
    return linkat(AT_FDCWD, oldpath, AT_FDCWD, newpath, 0);
}

static int sidecar_follow(const char *guest, char *final_guest, size_t cap) {
    char cur[PATH_MAX];
    snprintf(cur, sizeof(cur), "%s", guest);
    for (int depth = 0; depth < 16; depth++) {
        char host[PATH_MAX], target[PATH_MAX];
        const char *mapped = starshell_guest_to_host_raw(cur, host, sizeof(host));
        if (starshell_read_sidecar_host(mapped, target, sizeof(target)) != 0) {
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
        starshell_normalize_path(cur);
    }
    errno = ELOOP;
    return 0;
}

static int host_entry_exists(const char *host) {
    struct stat st;
    return syscall(SYS_newfstatat, AT_FDCWD, host, &st, AT_SYMLINK_NOFOLLOW) == 0;
}

static int host_is_dir(const char *host) {
    struct stat st;
    if (syscall(SYS_newfstatat, AT_FDCWD, host, &st, AT_SYMLINK_NOFOLLOW) < 0) return 0;
    return S_ISDIR(st.st_mode);
}

static int rename_host(const char *old_host, const char *new_host) {
    char old_sc[PATH_MAX], new_sc[PATH_MAX];
    int old_side = starshell_make_sidecar_path(old_host, old_sc, sizeof(old_sc)) == 0 && host_entry_exists(old_sc);
    int new_side = starshell_make_sidecar_path(new_host, new_sc, sizeof(new_sc)) == 0 && host_entry_exists(new_sc);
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
        starshell_ensure_parent_dirs(new_host);
        return syscall(SYS_renameat, AT_FDCWD, old_sc, AT_FDCWD, new_sc) < 0 ? -1 : 0;
    }
    if (new_side) {
        if (host_is_dir(old_host)) { errno = ENOTDIR; return -1; }
        syscall(SYS_unlinkat, AT_FDCWD, new_sc, 0);
    }
    return syscall(SYS_renameat, AT_FDCWD, old_host, AT_FDCWD, new_host) < 0 ? -1 : 0;
}

__attribute__((visibility("default")))
int renameat(int olddirfd, const char *oldpath, int newdirfd, const char *newpath) {
    char old_host[PATH_MAX], new_host[PATH_MAX];
    if (starshell_host_path_for_dirfd(olddirfd, oldpath, old_host, sizeof(old_host)) != 0 ||
        starshell_host_path_for_dirfd(newdirfd, newpath, new_host, sizeof(new_host)) != 0) {
        errno = ENOENT;
        return -1;
    }
    return rename_host(old_host, new_host);
}

__attribute__((visibility("default")))
int rename(const char *oldpath, const char *newpath) {
    return renameat(AT_FDCWD, oldpath, AT_FDCWD, newpath);
}

__attribute__((visibility("default")))
int renameat2(int olddirfd, const char *oldpath, int newdirfd, const char *newpath, unsigned int flags) {
    if (flags == 0) return renameat(olddirfd, oldpath, newdirfd, newpath);
    char old_host[PATH_MAX], new_host[PATH_MAX];
    if (starshell_host_path_for_dirfd(olddirfd, oldpath, old_host, sizeof(old_host)) != 0 ||
        starshell_host_path_for_dirfd(newdirfd, newpath, new_host, sizeof(new_host)) != 0) {
        errno = ENOENT;
        return -1;
    }
    if (flags == 1 /* RENAME_NOREPLACE */) {
        char sc[PATH_MAX];
        if (host_entry_exists(new_host) ||
            (starshell_make_sidecar_path(new_host, sc, sizeof(sc)) == 0 && host_entry_exists(sc))) {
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
int statx(int dirfd, const char *pathname, int flags, unsigned int mask, struct statx *buf) {
    char host_link[PATH_MAX];
    char resolved_host[PATH_MAX];
    int use_at_fdcwd = 0;

    if (!(flags & AT_EMPTY_PATH) && pathname && *pathname &&
        host_path_no_follow_last(dirfd, pathname, host_link, sizeof(host_link)) == 0) {
        char side_target[PATH_MAX];
        if (starshell_read_sidecar_host(host_link, side_target, sizeof(side_target)) == 0) {
            if (flags & AT_SYMLINK_NOFOLLOW) {
                memset(buf, 0, sizeof(*buf));
                buf->stx_mask = 0x7ff;
                buf->stx_mode = S_IFLNK | 0777;
                buf->stx_size = (uint64_t)strlen(side_target);
                buf->stx_nlink = 1;
                buf->stx_dev_major = 0;
                buf->stx_ino = sidecar_inode_for(host_link);
                return 0;
            }
            if (resolve_host_path_full(host_link, resolved_host, sizeof(resolved_host), 0) != 0) {
                return -1;
            }
            pathname = resolved_host;
            use_at_fdcwd = 1;
        } else {
            if (!(flags & AT_SYMLINK_NOFOLLOW) &&
                resolve_host_path_full(host_link, resolved_host, sizeof(resolved_host), 0) == 0) {
                pathname = resolved_host;
            } else {
                pathname = host_link;
            }
            use_at_fdcwd = 1;
        }
    }
    int call_dirfd = use_at_fdcwd ? AT_FDCWD : dirfd;
    long rc = syscall(SYS_statx, call_dirfd, pathname, flags, mask, buf);
    if (rc == 0) return 0;
    if (errno != ENOSYS) return -1;
    struct stat st;
    int fat_flags = (flags & AT_SYMLINK_NOFOLLOW) ? AT_SYMLINK_NOFOLLOW : 0;
    if (syscall(SYS_newfstatat, call_dirfd, pathname, &st, fat_flags) < 0) return -1;
    memset(buf, 0, sizeof(*buf));
    buf->stx_mask = 0x7ff;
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

__attribute__((visibility("default")))
int stat(const char *pathname, struct stat *buf) {
    static int (*real)(const char *, struct stat *);
    if (pathname && pathname[0] == '/') materialize_sidecar_if_complete(AT_FDCWD, pathname);
    if (!real) real = (int (*)(const char *, struct stat *))dlsym(RTLD_NEXT, "stat");
    char final_guest[PATH_MAX], host[PATH_MAX];
    if (pathname && pathname[0] == '/' && starshell_sidecar_exists_at(AT_FDCWD, pathname, NULL, 0)) {
        if (!sidecar_follow(pathname, final_guest, sizeof(final_guest))) return -1;
        pathname = starshell_guest_to_host_raw(final_guest, host, sizeof(host));
    } else {
        pathname = starshell_remap_sys_path(pathname, host, sizeof(host));
    }
    int rc = real ? real(pathname, buf) : (syscall(SYS_newfstatat, AT_FDCWD, pathname, buf, 0) < 0 ? -1 : 0);
    if (rc == 0) fake_stat_owner(buf);
    return rc;
}

__attribute__((visibility("default")))
int lstat(const char *pathname, struct stat *buf) {
    static int (*real_lstat)(const char *, struct stat *);
    if (!real_lstat) real_lstat = (int (*)(const char *, struct stat *))dlsym(RTLD_NEXT, "lstat");
    char side_target[PATH_MAX];
    if (starshell_sidecar_exists_at(AT_FDCWD, pathname, side_target, sizeof(side_target))) {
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
    pathname = starshell_remap_sys_path(pathname, mapped, sizeof(mapped));
    int rc = real_lstat ? real_lstat(pathname, buf)
                        : (syscall(SYS_newfstatat, AT_FDCWD, pathname, buf, AT_SYMLINK_NOFOLLOW) < 0 ? -1 : 0);
    if (rc == 0) fake_stat_owner(buf);
    return rc;
}

__attribute__((visibility("default")))
int fstatat(int dirfd, const char *pathname, struct stat *buf, int flags) {
    static int (*real)(int, const char *, struct stat *, int);
    if (!real) real = (int (*)(int, const char *, struct stat *, int))dlsym(RTLD_NEXT, "fstatat");
    if (!(flags & AT_SYMLINK_NOFOLLOW)) {
        char final_guest[PATH_MAX], follow_host[PATH_MAX];
        if (pathname && pathname[0] == '/' && starshell_sidecar_exists_at(AT_FDCWD, pathname, NULL, 0)) {
            if (!sidecar_follow(pathname, final_guest, sizeof(final_guest))) return -1;
            pathname = starshell_guest_to_host_raw(final_guest, follow_host, sizeof(follow_host));
        }
    }
    char target[PATH_MAX];
    if ((flags & AT_SYMLINK_NOFOLLOW) &&
        starshell_sidecar_exists_at(dirfd, pathname, target, sizeof(target))) {
        memset(buf, 0, sizeof(*buf));
        buf->st_mode = S_IFLNK | 0777;
        buf->st_size = (off_t)strlen(target);
        buf->st_nlink = 1;
        buf->st_dev = 1;
        buf->st_ino = sidecar_inode_for(pathname);
        return 0;
    }
    char mapped[PATH_MAX];
    if (dirfd == AT_FDCWD && pathname && pathname[0] == '/') {
        pathname = starshell_remap_sys_path(pathname, mapped, sizeof(mapped));
    }
    int rc = real ? real(dirfd, pathname, buf, flags)
                  : (syscall(SYS_newfstatat, dirfd, pathname, buf, flags) < 0 ? -1 : 0);
    if (rc == 0) fake_stat_owner(buf);
    return rc;
}

__attribute__((visibility("default")))
int stat64(const char *pathname, struct stat64 *buf) { return stat(pathname, (struct stat *)buf); }

__attribute__((visibility("default")))
int lstat64(const char *pathname, struct stat64 *buf) { return lstat(pathname, (struct stat *)buf); }

__attribute__((visibility("default")))
int fstatat64(int dirfd, const char *pathname, struct stat64 *buf, int flags) {
    return fstatat(dirfd, pathname, (struct stat *)buf, flags);
}

__attribute__((visibility("default")))
int fstat64(int fd, struct stat64 *buf) {
    static int (*real)(int, struct stat *);
    if (!real) real = (int (*)(int, struct stat *))dlsym(RTLD_NEXT, "fstat64");
    if (!real) real = (int (*)(int, struct stat *))dlsym(RTLD_NEXT, "fstat");
    return real ? real(fd, (struct stat *)buf) : -1;
}

__attribute__((visibility("default")))
int access(const char *pathname, int mode) {
    static int (*real)(const char *, int);
    if (pathname && pathname[0] == '/') materialize_sidecar_if_complete(AT_FDCWD, pathname);
    if (!real) real = (int (*)(const char *, int))dlsym(RTLD_NEXT, "access");
    char mapped[PATH_MAX];
    pathname = starshell_remap_sys_path(pathname, mapped, sizeof(mapped));
    if (real) return real(pathname, mode);
    return syscall(SYS_faccessat, AT_FDCWD, pathname, mode, 0) < 0 ? -1 : 0;
}

__attribute__((visibility("default")))
int faccessat(int dirfd, const char *pathname, int mode, int flags) {
    static int (*real)(int, const char *, int, int);
    if (dirfd == AT_FDCWD && pathname && pathname[0] == '/') {
        materialize_sidecar_if_complete(AT_FDCWD, pathname);
    }
    if (!real) real = (int (*)(int, const char *, int, int))dlsym(RTLD_NEXT, "faccessat");
    char mapped[PATH_MAX];
    if (dirfd == AT_FDCWD) pathname = starshell_remap_sys_path(pathname, mapped, sizeof(mapped));
    if (real) return real(dirfd, pathname, mode, flags);
    return syscall(SYS_faccessat, dirfd, pathname, mode, flags) < 0 ? -1 : 0;
}

__attribute__((visibility("default")))
DIR *opendir(const char *name) {
    static DIR *(*real)(const char *);
    if (!real) real = (DIR *(*)(const char *))dlsym(RTLD_NEXT, "opendir");
    char mapped[PATH_MAX];
    return real ? real(starshell_remap_sys_path(name, mapped, sizeof(mapped))) : NULL;
}

__attribute__((visibility("default")))
char *getcwd(char *buf, size_t size) {
    static char *(*real)(char *, size_t);
    if (!real) real = (char *(*)(char *, size_t))dlsym(RTLD_NEXT, "getcwd");
    char *out = real ? real(buf, size) : NULL;
    if (out) starshell_strip_guest_root(out);
    return out;
}

__attribute__((visibility("default")))
char *realpath(const char *path, char *resolved) {
    if (!path) { errno = EINVAL; return NULL; }
    if (path[0] == '\0') { errno = ENOENT; return NULL; }
    char raw_host[PATH_MAX];
    if (path[0] == '/') {
        guest_to_host_merged(path, raw_host, sizeof(raw_host));
    } else if (starshell_host_path_for_dirfd(AT_FDCWD, path, raw_host, sizeof(raw_host)) != 0) {
        errno = ENOENT;
        return NULL;
    }
    char final_host[PATH_MAX];
    if (resolve_host_path_full(raw_host, final_host, sizeof(final_host), 1) != 0) {
        return NULL;
    }
    starshell_strip_guest_root(final_host);
    if (resolved) {
        snprintf(resolved, PATH_MAX, "%s", final_host);
        return resolved;
    }
    return strdup(final_host);
}

__attribute__((visibility("default")))
char *canonicalize_file_name(const char *path) {
    return realpath(path, NULL);
}

__attribute__((visibility("default")))
char *__realpath_chk(const char *path, char *resolved, size_t resolved_len) {
    (void)resolved_len;
    return realpath(path, resolved);
}

__attribute__((visibility("default")))
FILE *fopen(const char *path, const char *mode) {
    static FILE *(*real)(const char *, const char *);
    if (!real) real = (FILE *(*)(const char *, const char *))dlsym(RTLD_NEXT, "fopen");
    char mapped[PATH_MAX];
    return real ? real(starshell_remap_sys_path(path, mapped, sizeof(mapped)), mode) : NULL;
}

__attribute__((visibility("default")))
FILE *fopen64(const char *path, const char *mode) {
    static FILE *(*real)(const char *, const char *);
    if (!real) real = (FILE *(*)(const char *, const char *))dlsym(RTLD_NEXT, "fopen64");
    char mapped[PATH_MAX];
    return real ? real(starshell_remap_sys_path(path, mapped, sizeof(mapped)), mode) : NULL;
}

__attribute__((visibility("default")))
FILE *freopen(const char *path, const char *mode, FILE *stream) {
    static FILE *(*real)(const char *, const char *, FILE *);
    if (!real) real = (FILE *(*)(const char *, const char *, FILE *))dlsym(RTLD_NEXT, "freopen");
    char mapped[PATH_MAX];
    if (path) path = starshell_remap_sys_path(path, mapped, sizeof(mapped));
    return real ? real(path, mode, stream) : NULL;
}

__attribute__((visibility("default")))
int unlink(const char *pathname) {
    char host[PATH_MAX], sidecar[PATH_MAX];
    if (starshell_host_path_for_dirfd(AT_FDCWD, pathname, host, sizeof(host)) == 0 &&
        starshell_sidecar_exists_at(AT_FDCWD, pathname, NULL, 0) &&
        starshell_make_sidecar_path(host, sidecar, sizeof(sidecar)) == 0) {
        return syscall(SYS_unlinkat, AT_FDCWD, sidecar, 0) < 0 ? -1 : 0;
    }
    static int (*real)(const char *);
    if (!real) real = (int (*)(const char *))dlsym(RTLD_NEXT, "unlink");
    char mapped[PATH_MAX];
    return real ? real(starshell_remap_sys_path(pathname, mapped, sizeof(mapped))) : -1;
}

__attribute__((visibility("default")))
int unlinkat(int dirfd, const char *pathname, int flags) {
    static int (*real)(int, const char *, int);
    if (!real) real = (int (*)(int, const char *, int))dlsym(RTLD_NEXT, "unlinkat");
    if (dirfd == AT_FDCWD) {
        if (flags & AT_REMOVEDIR) {
            static int (*real_rmdir)(const char *);
            if (!real_rmdir) real_rmdir = (int (*)(const char *))dlsym(RTLD_NEXT, "rmdir");
            char mapped[PATH_MAX];
            return real_rmdir ? real_rmdir(starshell_remap_sys_path(pathname, mapped, sizeof(mapped))) : -1;
        }
        char mapped[PATH_MAX];
        return unlink(starshell_remap_sys_path(pathname, mapped, sizeof(mapped)));
    }
    char host[PATH_MAX], sidecar[PATH_MAX];
    if (starshell_host_path_for_dirfd(dirfd, pathname, host, sizeof(host)) == 0 &&
        starshell_read_sidecar_host(host, sidecar, sizeof(sidecar)) == 0 &&
        starshell_make_sidecar_path(host, sidecar, sizeof(sidecar)) == 0) {
        return (int)syscall(SYS_unlinkat, AT_FDCWD, sidecar, 0);
    }
    return real ? real(dirfd, pathname, flags) : -1;
}

__attribute__((visibility("default")))
int mkdir(const char *pathname, mode_t mode) {
    static int (*real)(const char *, mode_t);
    if (!real) real = (int (*)(const char *, mode_t))dlsym(RTLD_NEXT, "mkdir");
    char mapped[PATH_MAX];
    return real ? real(starshell_remap_sys_path(pathname, mapped, sizeof(mapped)), mode) : -1;
}

__attribute__((visibility("default")))
int mkdirat(int dirfd, const char *pathname, mode_t mode) {
    static int (*real)(int, const char *, mode_t);
    if (!real) real = (int (*)(int, const char *, mode_t))dlsym(RTLD_NEXT, "mkdirat");
    char mapped[PATH_MAX];
    if (dirfd == AT_FDCWD) pathname = starshell_remap_sys_path(pathname, mapped, sizeof(mapped));
    return real ? real(dirfd, pathname, mode) : -1;
}

__attribute__((visibility("default")))
int rmdir(const char *pathname) {
    static int (*real)(const char *);
    if (!real) real = (int (*)(const char *))dlsym(RTLD_NEXT, "rmdir");
    char mapped[PATH_MAX];
    return real ? real(starshell_remap_sys_path(pathname, mapped, sizeof(mapped))) : -1;
}

__attribute__((visibility("default")))
int chdir(const char *path) {
    static int (*real)(const char *);
    if (!real) real = (int (*)(const char *))dlsym(RTLD_NEXT, "chdir");
    char mapped[PATH_MAX];
    return real ? real(starshell_remap_sys_path(path, mapped, sizeof(mapped))) : -1;
}

static int remap_unix_sockaddr(const struct sockaddr *addr, socklen_t addrlen,
                               struct sockaddr_un *un_out, socklen_t *len_out, int ensure_dir) {
    if (!addr || addr->sa_family != AF_UNIX ||
        addrlen <= (socklen_t)offsetof(struct sockaddr_un, sun_path)) {
        return 0;
    }
    const struct sockaddr_un *un = (const struct sockaddr_un *)addr;
    size_t cap = (size_t)addrlen - offsetof(struct sockaddr_un, sun_path);
    if (cap == 0 || un->sun_path[0] == '\0') return 0;

    size_t raw_len = strnlen(un->sun_path, cap);
    if (raw_len == 0 || raw_len >= PATH_MAX) return 0;
    char guest_path[PATH_MAX];
    memcpy(guest_path, un->sun_path, raw_len);
    guest_path[raw_len] = '\0';

    char raw_host[PATH_MAX];
    if (guest_path[0] == '/') {
        guest_to_host_merged(guest_path, raw_host, sizeof(raw_host));
    } else if (starshell_host_path_for_dirfd(AT_FDCWD, guest_path, raw_host, sizeof(raw_host)) != 0) {
        return 0;
    }
    char remapped[PATH_MAX];
    if (resolve_host_path_full(raw_host, remapped, sizeof(remapped), 0) != 0) {
        snprintf(remapped, sizeof(remapped), "%s", raw_host);
    }

    const char *use_path = remapped;
    char short_path[sizeof(un_out->sun_path)];
    if (strlen(remapped) >= sizeof(un_out->sun_path)) {
        uint64_t h = 1469598103934665603ULL;
        for (const unsigned char *s = (const unsigned char *)remapped; *s; s++) {
            h ^= *s;
            h *= 1099511628211ULL;
        }
        const char *root = starshell_guest_root();
        char files_dir[PATH_MAX];
        snprintf(files_dir, sizeof(files_dir), "%s", root);
        size_t rlen = strlen(files_dir);
        if (rlen > 8 && strcmp(files_dir + rlen - 8, "/sysroot") == 0) {
            files_dir[rlen - 8] = '\0';
        }
        int sn = snprintf(short_path, sizeof(short_path), "%s/s/%016llx",
                          files_dir, (unsigned long long)h);
        if (sn <= 0 || (size_t)sn >= sizeof(short_path)) return 0;
        if (ensure_dir) starshell_ensure_parent_dirs(short_path);
        use_path = short_path;
    } else if (ensure_dir) {
        starshell_ensure_parent_dirs(use_path);
    }

    memset(un_out, 0, sizeof(*un_out));
    un_out->sun_family = AF_UNIX;
    size_t ulen = strlen(use_path);
    memcpy(un_out->sun_path, use_path, ulen + 1);
    *len_out = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + ulen + 1);
    return 1;
}

__attribute__((visibility("default")))
int bind(int sockfd, const struct sockaddr *addr, socklen_t addrlen) {
    static int (*real)(int, const struct sockaddr *, socklen_t);
    if (!real) real = (int (*)(int, const struct sockaddr *, socklen_t))dlsym(RTLD_NEXT, "bind");
    struct sockaddr_un un_out;
    socklen_t len_out = 0;
    if (remap_unix_sockaddr(addr, addrlen, &un_out, &len_out, 1)) {
        return real ? real(sockfd, (const struct sockaddr *)&un_out, len_out) : -1;
    }
    return real ? real(sockfd, addr, addrlen) : -1;
}

__attribute__((visibility("default")))
int connect(int sockfd, const struct sockaddr *addr, socklen_t addrlen) {
    static int (*real)(int, const struct sockaddr *, socklen_t);
    if (!real) real = (int (*)(int, const struct sockaddr *, socklen_t))dlsym(RTLD_NEXT, "connect");
    struct sockaddr_un un_out;
    socklen_t len_out = 0;
    if (remap_unix_sockaddr(addr, addrlen, &un_out, &len_out, 0)) {
        return real ? real(sockfd, (const struct sockaddr *)&un_out, len_out) : -1;
    }
    return real ? real(sockfd, addr, addrlen) : -1;
}

__attribute__((visibility("default")))
void *dlopen(const char *filename, int flags) {
    static void *(*real)(const char *, int);
    if (!real) real = (void *(*)(const char *, int))dlsym(RTLD_NEXT, "dlopen");
    if (!filename || filename[0] != '/') return real ? real(filename, flags) : NULL;
    const char *glibc_dir = getenv("STARSHELL_GLIBC_DIR");
    if (glibc_dir && glibc_dir[0]) {
        const char *name = NULL;
        if (strncmp(filename, "/lib/aarch64-linux-gnu/", 23) == 0) {
            name = filename + 23;
        } else if (strncmp(filename, "/usr/lib/aarch64-linux-gnu/", 27) == 0) {
            name = filename + 27;
        } else if (strcmp(filename, "/lib/ld-linux-aarch64.so.1") == 0) {
            name = "ld-linux-aarch64.so.1";
        }
        if (name && *name && strchr(name, '/') == NULL) {
            char glibc_cand[PATH_MAX];
            snprintf(glibc_cand, sizeof(glibc_cand), "%s/%s", glibc_dir, name);
            if (syscall(SYS_faccessat, AT_FDCWD, glibc_cand, R_OK, 0) == 0) {
                return real ? real(glibc_cand, flags) : NULL;
            }
        }
    }
    char mapped[PATH_MAX];
    return real ? real(starshell_remap_sys_path(filename, mapped, sizeof(mapped)), flags) : NULL;
}
#endif
