#include "fs_shim_internal.h"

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

/* .starshell_sym sidecar lookup, used by the exec shim for ELF sidecars. */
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

static int is_passthrough_prefix(const char *path) {
    static const char *const prefixes[] = {
        "/proc", "/dev", "/sys", "/data", "/storage", "/mnt", "/system", "/vendor",
    };
    for (size_t i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); i++) {
        size_t len = strlen(prefixes[i]);
        /* Component boundary only: "/procfoo" is a guest path, not /proc. */
        if (strncmp(path, prefixes[i], len) == 0 &&
            (path[len] == '/' || path[len] == '\0'))
            return 1;
    }
    return 0;
}

/* Raw guest -> host mapping for paths that are not passthrough: the merged-/usr
   prefixes are folded so /bin/sh lands in <sysroot>/usr/bin/sh. */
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

/* Pure guest -> host mapping.  Component-wise symlink/sidecar resolution lives
   only in the glibc gate now, so this stays a single raw mapping. */
const char *starshell_remap_sys_path(const char *path, char *buf, size_t cap) {
    if (!path || path[0] != '/') return path;
    const char *root = starshell_guest_root();
    size_t root_len = strlen(root);
    if (root_len > 0 && strncmp(path, root, root_len) == 0 &&
        (path[root_len] == '/' || path[root_len] == '\0')) {
        snprintf(buf, cap, "%s", path);
        return buf;
    }
    if (is_passthrough_prefix(path)) return path;
    if (strcmp(path, "/") == 0) return root;
    guest_to_host_merged(path, buf, cap);
    return buf;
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
