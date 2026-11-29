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

