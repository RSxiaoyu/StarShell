/* StarShell QEMU sidecar syscall self-test (static aarch64, musl).
 * Exercises lstat/stat/readlink/statx/getdents64/symlink/unlink/rename/
 * mkdir/faccessat/fchmodat2/utimensat against a staged sysroot whose
 * guest symlinks are <name>.starshell_sym sidecars.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <stdint.h>

#if defined(__aarch64__)
#define SYS_statx 291
#else
#define SYS_statx 332
#endif
#define SYS_fchmodat2 452
#define SYS_faccessat2 439
#define STATX_BASIC_STATS 0x7ff

struct kstatx {
    uint32_t stx_mask;
    uint32_t stx_blksize;
    uint64_t stx_attributes;
    uint32_t stx_nlink;
    uint32_t stx_uid;
    uint32_t stx_gid;
    uint16_t stx_mode;
    uint16_t __spare0[1];
    uint64_t stx_ino;
    uint64_t stx_size;
    uint64_t stx_blocks;
    uint64_t stx_attributes_mask;
    struct { int64_t tv_sec; uint32_t tv_nsec; int32_t __reserved; } stx_atime;
    struct { int64_t tv_sec; uint32_t tv_nsec; int32_t __reserved; } stx_btime;
    struct { int64_t tv_sec; uint32_t tv_nsec; int32_t __reserved; } stx_ctime;
    struct { int64_t tv_sec; uint32_t tv_nsec; int32_t __reserved; } stx_mtime;
    uint32_t stx_rdev_major;
    uint32_t stx_rdev_minor;
    uint32_t stx_dev_major;
    uint32_t stx_dev_minor;
    uint64_t __spare2[14];
};

static int failures;
static int passes;

static void ok(int cond, const char *what)
{
    if (cond) {
        passes++;
        printf("PASS %s\n", what);
    } else {
        failures++;
        printf("FAIL %s (errno=%d %s)\n", what, errno, strerror(errno));
    }
}

static int ends_with(const char *s, const char *suf)
{
    size_t n = strlen(s), m = strlen(suf);
    return n >= m && memcmp(s + n - m, suf, m) == 0;
}

static char *join(const char *base, const char *name)
{
    static char ring[8][4096];
    static int slot;
    char *buf = ring[slot];

    slot = (slot + 1) % 8;
    snprintf(buf, 4096, "%s/%s", base, name);
    return buf;
}

static int do_statx(const char *path, int flags, struct kstatx *stx)
{
    return (int)syscall(SYS_statx, AT_FDCWD, path, flags,
                        STATX_BASIC_STATS, stx);
}

static void expect_errno1(int rc, int want, const char *what)
{
    int e = errno;
    ok(rc == -1 && e == want, what);
}

static void cleanup(const char *base)
{
    static const char *names[] = {
        "target", "linkrel", "linkabs", "dangling", "renamed",
        "dirlink", "tmpfile", "linkdfd", "linkdfd2", "subdir", NULL
    };
    char p[4096];
    int i;
    for (i = 0; names[i]; i++) {
        snprintf(p, sizeof(p), "%s/%s", base, names[i]);
        unlink(p);
    }
    snprintf(p, sizeof(p), "%s", base);
    rmdir(p);
}

int main(int argc, char **argv)
{
    const char *base = argc > 1 ? argv[1] : "/tmp/fstest";
    char p[4096], q[4096];
    char abs_target[4096];
    struct stat st;
    struct kstatx stx;
    struct dirent *de;
    DIR *d;
    int fd, rc;
    char buf[256];
    ssize_t n;
    int saw_linkrel = 0, saw_sidecar = 0, saw_link_type = 0;

    snprintf(abs_target, sizeof(abs_target), "%s/target", base);

    if (argc > 2 && strcmp(argv[2], "ls") == 0) {
        d = opendir(argv[1]);
        if (!d) {
            perror("opendir");
            return 2;
        }
        while ((de = readdir(d)) != NULL) {
            if (strcmp(de->d_name, ".") == 0 ||
                strcmp(de->d_name, "..") == 0) {
                continue;
            }
            printf("%s type=%d\n", de->d_name, (int)de->d_type);
        }
        closedir(d);
        return 0;
    }

    cleanup(base);
    printf("== base %s ==\n", base);

    rc = mkdir(base, 0755);
    ok(rc == 0, "mkdir(base)");

    fd = open(join(base, "target"), O_CREAT | O_WRONLY, 0644);
    ok(fd >= 0, "create base/target");
    if (fd >= 0) {
        n = write(fd, "hello", 5);
        ok(n == 5, "write base/target");
        close(fd);
    }

    /* 1. symlink(2) is turned into a sidecar by QEMU. */
    rc = symlink("target", join(base, "linkrel"));
    ok(rc == 0, "symlink relative -> linkrel");
    rc = symlink(abs_target, join(base, "linkabs"));
    ok(rc == 0, "symlink absolute -> linkabs");
    rc = symlink("nowhere", join(base, "dangling"));
    ok(rc == 0, "symlink dangling target");

    /* 2. lstat sees the virtual symlink. */
    memset(&st, 0, sizeof(st));
    rc = lstat(join(base, "linkrel"), &st);
    ok(rc == 0, "lstat linkrel");
    ok(S_ISLNK(st.st_mode), "lstat linkrel mode is symlink");
    ok((size_t)st.st_size == strlen("target"), "lstat linkrel size == target len");
    ok(st.st_nlink == 1, "lstat linkrel nlink == 1");
    ok(st.st_ino != 0, "lstat linkrel ino != 0");

    rc = lstat(join(base, "dangling"), &st);
    ok(rc == 0 && S_ISLNK(st.st_mode), "lstat dangling is symlink");

    /* 3. readlink returns the guest-visible target verbatim. */
    memset(buf, 0, sizeof(buf));
    n = readlink(join(base, "linkrel"), buf, sizeof(buf) - 1);
    ok(n == (ssize_t)strlen("target") && strcmp(buf, "target") == 0,
       "readlink linkrel == target");
    memset(buf, 0, sizeof(buf));
    n = readlink(join(base, "linkabs"), buf, sizeof(buf) - 1);
    ok(n == (ssize_t)strlen(abs_target) &&
       strcmp(buf, abs_target) == 0,
       "readlink linkabs == abs target");

    /* 4. stat follows the virtual symlink. */
    rc = stat(join(base, "linkrel"), &st);
    ok(rc == 0 && S_ISREG(st.st_mode) && st.st_size == 5,
       "stat linkrel -> regular target");
    rc = stat(join(base, "linkabs"), &st);
    ok(rc == 0 && S_ISREG(st.st_mode), "stat linkabs -> regular target");
    errno = 0;
    rc = stat(join(base, "dangling"), &st);
    expect_errno1(rc, ENOENT, "stat dangling -> ENOENT");

    /* 5. open(2) through the virtual symlink. */
    fd = open(join(base, "linkabs"), O_RDONLY);
    ok(fd >= 0, "open via linkabs");
    if (fd >= 0) {
        memset(buf, 0, sizeof(buf));
        n = read(fd, buf, sizeof(buf));
        ok(n == 5 && memcmp(buf, "hello", 5) == 0, "read through linkabs");
        close(fd);
    }

    /* 6. faccessat/faccessat2 honour AT_SYMLINK_NOFOLLOW. */
    rc = access(join(base, "linkrel"), F_OK);
    ok(rc == 0, "access linkrel F_OK");
    errno = 0;
    rc = access(join(base, "dangling"), F_OK);
    expect_errno1(rc, ENOENT, "access dangling -> ENOENT");
    rc = faccessat(AT_FDCWD, join(base, "dangling"), F_OK, AT_SYMLINK_NOFOLLOW);
    ok(rc == 0, "faccessat dangling NOFOLLOW -> ok");
    errno = 0;
    rc = syscall(SYS_faccessat2, AT_FDCWD, join(base, "dangling"), F_OK,
                 AT_SYMLINK_NOFOLLOW);
    ok(rc == 0, "faccessat2 dangling NOFOLLOW -> ok");

    /* 7. statx: NOFOLLOW synthesises the link, follow reports the target. */
    memset(&stx, 0, sizeof(stx));
    rc = do_statx(join(base, "linkrel"), AT_SYMLINK_NOFOLLOW, &stx);
    ok(rc == 0 && S_ISLNK(stx.stx_mode), "statx linkrel NOFOLLOW -> symlink");
    ok(stx.stx_size == strlen("target"), "statx linkrel size");
    ok(stx.stx_nlink == 1, "statx linkrel nlink");
    memset(&stx, 0, sizeof(stx));
    rc = do_statx(join(base, "linkrel"), 0, &stx);
    ok(rc == 0 && S_ISREG(stx.stx_mode) && stx.stx_size == 5,
       "statx linkrel follow -> regular");

    /* 8. getdents64: sidecars appear as links, never as *.starshell_sym. */
    d = opendir(base);
    ok(d != NULL, "opendir base");
    if (d) {
        while ((de = readdir(d)) != NULL) {
            if (strcmp(de->d_name, "linkrel") == 0) {
                saw_linkrel = 1;
                saw_link_type = (de->d_type == DT_LNK);
            }
            if (ends_with(de->d_name, ".starshell_sym")) {
                saw_sidecar = 1;
            }
        }
        closedir(d);
    }
    ok(saw_linkrel, "readdir shows virtual link name");
    ok(!saw_sidecar, "readdir hides *.starshell_sym");
    ok(saw_link_type, "readdir d_type of virtual link is DT_LNK");

    /* 9. EEXIST: link name already occupied, even for mkdir. */
    errno = 0;
    rc = symlink("target", join(base, "linkrel"));
    expect_errno1(rc, EEXIST, "symlink over existing link -> EEXIST");
    errno = 0;
    rc = mkdir(join(base, "linkrel"), 0755);
    expect_errno1(rc, EEXIST, "mkdir over virtual link -> EEXIST");
    errno = 0;
    rc = mkdir(base, 0755);
    expect_errno1(rc, EEXIST, "mkdir existing dir -> EEXIST");

    /* 10. fchmodat2/utimensat with AT_SYMLINK_NOFOLLOW are no-ops. */
    errno = 0;
    rc = (int)syscall(SYS_fchmodat2, AT_FDCWD, join(base, "linkrel"), 0777,
                      AT_SYMLINK_NOFOLLOW);
    if (rc == -1 && (errno == ENOSYS || errno == EOPNOTSUPP)) {
        printf("SKIP fchmodat2 (host lacks support)\n");
    } else {
        ok(rc == 0, "fchmodat2 linkrel NOFOLLOW -> ok");
    }
    rc = utimensat(AT_FDCWD, join(base, "linkrel"), NULL,
                   AT_SYMLINK_NOFOLLOW);
    ok(rc == 0, "utimensat linkrel NOFOLLOW -> ok");

    /* 11. rename moves the virtual link (and keeps its target). */
    rc = rename(join(base, "linkrel"), join(base, "renamed"));
    ok(rc == 0, "rename linkrel -> renamed");
    memset(buf, 0, sizeof(buf));
    n = readlink(join(base, "renamed"), buf, sizeof(buf) - 1);
    ok(n == (ssize_t)strlen("target") && strcmp(buf, "target") == 0,
       "readlink renamed keeps target");
    errno = 0;
    rc = lstat(join(base, "linkrel"), &st);
    expect_errno1(rc, ENOENT, "lstat old name after rename -> ENOENT");
    rc = lstat(join(base, "renamed"), &st);
    ok(rc == 0 && S_ISLNK(st.st_mode), "lstat renamed is symlink");

    /* replace the destination's virtual link with another one */
    rc = rename(join(base, "dangling"), join(base, "renamed"));
    ok(rc == 0, "rename dangling over renamed");
    memset(buf, 0, sizeof(buf));
    n = readlink(join(base, "renamed"), buf, sizeof(buf) - 1);
    ok(n == (ssize_t)strlen("nowhere") && strcmp(buf, "nowhere") == 0,
       "readlink after replacing rename");

    /* 12. unlink removes the virtual link. */
    rc = unlink(join(base, "renamed"));
    ok(rc == 0, "unlink renamed");
    errno = 0;
    rc = lstat(join(base, "renamed"), &st);
    expect_errno1(rc, ENOENT, "lstat after unlink -> ENOENT");

    /* 13. rmdir on a virtual symlink -> ENOTDIR. */
    rc = symlink("target", join(base, "dirlink"));
    ok(rc == 0, "symlink dirlink");
    errno = 0;
    rc = rmdir(join(base, "dirlink"));
    expect_errno1(rc, ENOTDIR, "rmdir on virtual link -> ENOTDIR");
    rc = unlink(join(base, "dirlink"));
    ok(rc == 0, "unlink dirlink");

    /* 13b. dirfd-relative paths go through the same sidecar policy. */
    {
        int dfd = open(base, O_RDONLY | O_DIRECTORY);

        ok(dfd >= 0, "open dirfd");
        if (dfd >= 0) {
            rc = fstatat(dfd, "linkabs", &st, AT_SYMLINK_NOFOLLOW);
            ok(rc == 0 && S_ISLNK(st.st_mode),
               "fstatat(dfd, linkabs) NOFOLLOW");
            memset(buf, 0, sizeof(buf));
            n = readlinkat(dfd, "linkabs", buf, sizeof(buf) - 1);
            ok(n == (ssize_t)strlen(abs_target) &&
               strcmp(buf, abs_target) == 0,
               "readlinkat(dfd, linkabs)");
            rc = faccessat(dfd, "linkabs", F_OK, 0);
            ok(rc == 0, "faccessat(dfd, linkabs)");
            rc = symlinkat("target", dfd, "linkdfd");
            ok(rc == 0, "symlinkat(dfd, linkdfd)");
            rc = renameat(dfd, "linkdfd", dfd, "linkdfd2");
            ok(rc == 0, "renameat(dfd) moves sidecar");
            memset(buf, 0, sizeof(buf));
            n = readlinkat(dfd, "linkdfd2", buf, sizeof(buf) - 1);
            ok(n == (ssize_t)strlen("target") && strcmp(buf, "target") == 0,
               "readlinkat after renameat");
            rc = unlinkat(dfd, "linkdfd2", 0);
            ok(rc == 0, "unlinkat(dfd) removes sidecar");
            errno = 0;
            rc = fstatat(dfd, "linkdfd2", &st, AT_SYMLINK_NOFOLLOW);
            ok(rc == -1 && errno == ENOENT, "fstatat after unlinkat ENOENT");
            rc = mkdirat(dfd, "subdir", 0755);
            ok(rc == 0, "mkdirat(dfd, subdir)");
            errno = 0;
            rc = symlinkat("x", dfd, "subdir");
            ok(rc == -1 && errno == EEXIST, "symlinkat over dir EEXIST");
            rc = unlinkat(dfd, "subdir", AT_REMOVEDIR);
            ok(rc == 0, "unlinkat AT_REMOVEDIR removes dir");
            close(dfd);
        }
    }

    /* 14. merged-/usr top link: /bin is a sidecar in the staged sysroot. */
    memset(&st, 0, sizeof(st));
    rc = lstat("/bin", &st);
    ok(rc == 0 && S_ISLNK(st.st_mode), "lstat /bin is symlink");
    memset(buf, 0, sizeof(buf));
    n = readlink("/bin", buf, sizeof(buf) - 1);
    ok(n == 7 && strcmp(buf, "usr/bin") == 0, "readlink /bin == usr/bin");
    rc = stat("/bin", &st);
    ok(rc == 0 && S_ISDIR(st.st_mode), "stat /bin is dir");
    rc = stat("/bin/sh", &st);
    ok(rc == 0, "stat /bin/sh via merged fold");
    saw_linkrel = saw_sidecar = 0;
    d = opendir("/");
    ok(d != NULL, "opendir /");
    if (d) {
        while ((de = readdir(d)) != NULL) {
            if (strcmp(de->d_name, "bin") == 0) {
                saw_linkrel = 1;
                saw_link_type = (de->d_type == DT_LNK);
            }
            if (ends_with(de->d_name, ".starshell_sym")) {
                saw_sidecar = 1;
            }
        }
        closedir(d);
    }
    ok(saw_linkrel, "readdir / shows bin");
    ok(!saw_sidecar, "readdir / hides sidecars");
    ok(saw_link_type, "readdir / bin d_type is DT_LNK");

    cleanup(base);
    printf("== %d passed, %d failed ==\n", passes, failures);
    return failures ? 1 : 0;
}